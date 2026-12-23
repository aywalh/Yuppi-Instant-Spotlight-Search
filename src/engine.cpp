#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "engine.h"
#include "engine_index.h"
#include "fuzzy.h"

#include <immintrin.h>
#include <intrin.h>
#include <winioctl.h>

#include <chrono>
#include <condition_variable>
#include <set>
#include <shared_mutex>

#ifndef FSCTL_READ_UNPRIVILEGED_USN_JOURNAL
#define FSCTL_READ_UNPRIVILEGED_USN_JOURNAL CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 234, METHOD_NEITHER, FILE_ANY_ACCESS)
#endif

namespace yuppi {

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

// ================================================================ search

namespace {

bool has_avx2() {
    int r[4];
    __cpuid(r, 0);
    if (r[0] < 7) return false;
    __cpuid(r, 1);
    if (!(r[2] & 1 << 27) || (_xgetbv(0) & 6) != 6) return false;
    __cpuidex(r, 7, 0);
    return r[1] & 1 << 5;
}

struct Needle {
    std::string s;
    u32 o1 = 0, o2 = 0;  // offsets of its two rarest bytes
};

// First occurrence that starts in [p, last]. Reads up to kPad bytes beyond.
template <bool AVX> __forceinline const char* find(const char* p, const char* last, const Needle& n) {
    const char a = n.s[n.o1], b = n.s[n.o2];
    unsigned long i;
    if constexpr (AVX) {
        const __m256i va = _mm256_set1_epi8(a), vb = _mm256_set1_epi8(b);
        for (; p <= last; p += 32) {
            __m256i x = _mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i*)(p + n.o1)), va);
            __m256i y = _mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i*)(p + n.o2)), vb);
            for (u32 m = u32(_mm256_movemask_epi8(_mm256_and_si256(x, y))); m; m &= m - 1) {
                _BitScanForward(&i, m);
                if (p + i > last) return nullptr;
                if (n.s.size() <= 2 || !memcmp(p + i, n.s.data(), n.s.size())) return p + i;
            }
        }
    } else {
        const __m128i va = _mm_set1_epi8(a), vb = _mm_set1_epi8(b);
        for (; p <= last; p += 16) {
            __m128i x = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i*)(p + n.o1)), va);
            __m128i y = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i*)(p + n.o2)), vb);
            for (u32 m = u32(_mm_movemask_epi8(_mm_and_si128(x, y))); m; m &= m - 1) {
                _BitScanForward(&i, m);
                if (p + i > last) return nullptr;
                if (n.s.size() <= 2 || !memcmp(p + i, n.s.data(), n.s.size())) return p + i;
            }
        }
    }
    return nullptr;
}

bool glob(std::string_view p, std::string_view s) {
    size_t i = 0, j = 0, star = p.npos, mark = 0;
    auto step = [&](size_t k) {  // '?' and '*' move by characters, not bytes
        for (k++; k < s.size() && (u8(s[k]) & 0xC0) == 0x80;) k++;
        return k;
    };
    while (j < s.size()) {
        if (i < p.size() && p[i] == '*') star = i++, mark = j;
        else if (i < p.size() && p[i] == '?') i++, j = step(j);
        else if (i < p.size() && p[i] == s[j]) i++, j++;
        else if (star != p.npos) i = star + 1, j = mark = step(mark);
        else return false;
    }
    while (i < p.size() && p[i] == '*') i++;
    return i == p.size();
}

struct Term {
    enum Kind { Plain, Suffix, Glob, Path, PathGlob } kind = Plain;
    std::string s;                  // folded text or pattern
    std::vector<std::string> ends;  // Suffix: any of these
    std::string_view head, tail;    // Path: around the last backslash
    bool quoted = false;            // never matched loosely
    std::vector<u8> dir;            // Path, per directory: 1 = path contains s, 2 = path ends with head
};

struct Query {
    std::vector<Term> terms;
    int want_dir = -1;  // 1 folders only, 0 files only
};

Query parse(std::wstring_view q) {
    Query r;
    q = q.substr(0, 512);
    for (size_t i = 0; i < q.size();) {
        while (i < q.size() && (q[i] == L' ' || q[i] == L'\t')) i++;
        std::wstring t;
        bool in = false, quoted = false;
        for (; i < q.size() && (in || (q[i] != L' ' && q[i] != L'\t')); i++)
            if (q[i] == L'"') in = !in, quoted = true;
            else t += q[i] == L'/' ? L'\\' : q[i];
        Folded f;
        fold(t, f);
        std::string s = std::move(f.f);
        if (s.starts_with("folder:")) r.want_dir = 1, s.erase(0, 7);
        else if (s.starts_with("file:")) r.want_dir = 0, s.erase(0, 5);
        if (s.empty()) continue;
        Term m;
        if (s.starts_with("ext:")) {
            m.kind = Term::Suffix;
            for (size_t a = 4; a <= s.size();) {
                size_t b = std::min(s.find(';', a), s.size());
                if (b > a) m.ends.push_back("." + s.substr(a, b - a));
                a = b + 1;
            }
            if (m.ends.empty()) continue;
        } else if (!quoted && s.find_first_of("*?") != s.npos) {
            if (s.find('\\') != s.npos) m.kind = Term::PathGlob;
            else if (s.starts_with("*.") && s.find_first_of("*?", 1) == s.npos && s.size() > 2)
                m.kind = Term::Suffix, m.ends.push_back(s.substr(1));
            else m.kind = Term::Glob;
        } else if (s.find('\\') != s.npos)
            m.kind = Term::Path;
        m.s = std::move(s), m.quoted = quoted;
        r.terms.push_back(std::move(m));
    }
    for (Term& t : r.terms)
        if (t.kind == Term::Path) {
            std::string_view v = t.s;
            size_t cut = v.rfind('\\');
            t.head = v.substr(0, cut), t.tail = v.substr(cut + 1);
        }
    return r;
}

// Text every matching name must contain; the longest one drives the scan.
std::string_view literal(const Term& t) {
    if (t.kind == Term::Plain) return t.s;
    if (t.kind == Term::Suffix && t.ends.size() == 1) return t.ends[0];
    std::string_view best;
    if (t.kind == Term::Glob)
        for (size_t a = 0; a < t.s.size();) {
            size_t b = std::min(t.s.find_first_of("*?", a), t.s.size());
            if (b - a > best.size()) best = std::string_view(t.s).substr(a, b - a);
            a = b + 1;
        }
    return best;
}

constexpr size_t kFew = 8;           // fewer exact matches than this: look for similar names too
constexpr size_t kFuzzyMax = 20;
constexpr int kFuzzyRankStep = 3;    // where a file lies matters less than one error
constexpr int kFuzzySpread = 450;    // similar names much worse than the best one are noise
constexpr int kFuzzyBelow = 3000;    // puts them below every exact match

constexpr int kExact = 1000, kStem = 900, kPrefix = 700, kWord = 500, kSub = 300, kWhole = 40;

bool alnum(char c) { return u8(c) >= 0x80 || u8(c - '0') < 10 || u8(c - 'a') < 26; }

class Pool {
public:
    explicit Pool(unsigned threads) : n_(threads) {
        pool_ = CreateThreadpool(nullptr);
        if (!pool_) return;
        TP_POOL_STACK_INFORMATION st{256 << 10, 16 << 10};
        SetThreadpoolStackInformation(pool_, &st);
        SetThreadpoolThreadMaximum(pool_, std::max(1u, n_ - 1));
        SetThreadpoolThreadMinimum(pool_, n_ - 1);
        InitializeThreadpoolEnvironment(&env_);
        SetThreadpoolCallbackPool(&env_, pool_);
        work_ = CreateThreadpoolWork([](PTP_CALLBACK_INSTANCE, void* c, PTP_WORK) { 
            // Someone is waiting for a few milliseconds of work; on a busy machine a
            // helper at normal priority would sit out whole time slices.
            thread_local bool raised = SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
            (void)raised;
            static_cast<Pool*>(c)->enter();
        }, this, &env_);
    }
    ~Pool() {
        if (work_) CloseThreadpoolWork(work_);
        if (pool_) CloseThreadpool(pool_);
    }
    unsigned size() const { return n_; }
    // Calls fn(worker) on several threads including this one; fn pulls its own tasks.
    template <class F> void run(size_t tasks, F&& fn) {
        slot_ = 0;
        ctx_ = &fn;
        call_ = [](void* c, unsigned i) { (*static_cast<std::remove_reference_t<F>*>(c))(i); };
        unsigned extra = work_ ? unsigned(std::min<size_t>(n_, tasks)) : 1;
        for (unsigned i = 1; i < extra; i++) SubmitThreadpoolWork(work_);
        enter();
        if (extra > 1) WaitForThreadpoolWorkCallbacks(work_, TRUE);  // drops helpers that have not started
    }

private:
    void enter() { call_(ctx_, slot_++); }
    unsigned n_;
    PTP_POOL pool_ = nullptr;
    PTP_WORK work_ = nullptr;
    TP_CALLBACK_ENVIRON env_;
    std::atomic<unsigned> slot_{0};
    void* ctx_ = nullptr;
    void (*call_)(void*, unsigned) = nullptr;
};

constexpr u32 kKeepMax = 48 << 10;  // names remembered for narrowing, 4 bytes each

// The names matched by the previous query. If every text the old query asked for
// is contained in the new one, only these can match.
struct Narrow {
    u64 generation = 0;
    std::vector<std::string> needles;
    std::vector<u32> names;
};

struct Search {
    const Index& ix;
    Query& q;
    const std::atomic<u64>& latest;
    u64 seq;
    size_t limit;
    bool avx;

    Needle needle;
    int lead = -1;       // term that `needle` stands for completely
    bool per_entry = false;
    bool remember = true;  // collect the matching names for the next query
    bool simple = false;   // one plain term and nothing else
    u32 text_len = 0;
    std::atomic<u64> floor{0};
    std::atomic<u32> next{0};
    const std::vector<u32>* from = nullptr;

    struct Local {
        std::vector<u64> best;  // min-heap of (score, ~entry)
        std::vector<u32> names;
        u64 total = 0;
        bool too_many = false;
    };
    std::vector<Local> locals;

    bool stale() const { return latest.load(std::memory_order_relaxed) != seq; }

    // How well `t` sits in name n; `at` is a known first occurrence.
    int classify_hit(std::string_view n, std::string_view t, size_t at, size_t cased_at) const {
        if (at == 0) {
            if (n.size() == t.size()) return kExact;
            if (n[t.size()] == '.' && n.find('.', t.size() + 1) == n.npos) return kStem;
            return alnum(n[t.size()]) ? kPrefix : kPrefix + kWhole;
        }
        int best = kSub;
        for (; at != n.npos; at = n.find(t, at + 1)) {
            bool word = !alnum(n[at - 1]);
            if (!word && cased_at) {
                auto up = [&](size_t i) { return ix.cased[(cased_at + i) >> 3] >> ((cased_at + i) & 7) & 1; };
                word = up(at) && !up(at - 1);
            }
            if (!word) continue;
            size_t e = at + t.size();
            if (e == n.size() || !alnum(n[e])) return kWord + kWhole;
            best = kWord;
        }
        return best;
    }

    static bool fits(const Term& t, std::string_view n) {
        if (t.kind == Term::Plain) return n.find(t.s) != n.npos;
        if (t.kind == Term::Glob) return glob(t.s, n);
        return t.kind != Term::Suffix || std::any_of(t.ends.begin(), t.ends.end(), [&](auto& e) { return n.ends_with(e); });
    }

    // Score of a name, or -1 if a term rules it out.
    int score_name(std::string_view n, size_t lead_at, size_t cased_at) const {
        int sum = 0;
        for (size_t i = 0; i < q.terms.size(); i++) {
            const Term& t = q.terms[i];
            int s = kSub;
            if (t.kind == Term::Plain) {
                size_t at = int(i) == lead ? lead_at : n.find(t.s);
                if (at == n.npos) return -1;
                s = classify_hit(n, t.s, at, cased_at);
            } else if (!fits(t, n)) {
                return -1;
            } else if (t.kind == Term::Path && !t.tail.empty() && n.starts_with(t.tail))
                s = classify_hit(n, t.tail, 0, 0);
            sum += s;
        }
        return sum / int(q.terms.size()) - int(std::min<size_t>(150, n.size() - std::min<size_t>(n.size(), text_len)));
    }

    bool entry_ok(std::string_view n, u32 par, bool is_dir) const {
        if (q.want_dir >= 0 && q.want_dir != int(is_dir)) return false;
        for (const Term& t : q.terms)
            if (t.kind == Term::Path) {
                u8 d = t.dir[par];
                if (!(d & 1) && !((d & 2) && n.starts_with(t.tail))) return false;
            } else if (t.kind == Term::PathGlob) {
                std::string p;
                ix.path_down(par, [&](u32 x) { p.append(ix.name(ix.dir_name(x)).view()) += '\\'; });
                if (!glob(t.s, p.append(n))) return false;
            }
        return true;
    }

    // `step` is a template argument so that exact searches pay nothing for it.
    template <int step = kRankStep> void offer(Local& l, int score, u8 flags, u32 id) {
        score += (int(flags & kRankMask) - kRankBase) * step;
        u64 key = u64(score + 10000) << 32 | u32(~id);
        if (key <= floor.load(std::memory_order_relaxed)) return;
        if (l.best.size() == limit) {
            if (key <= l.best.front()) return;
            std::pop_heap(l.best.begin(), l.best.end(), std::greater<>());
            l.best.pop_back();
        }
        l.best.push_back(key);
        std::push_heap(l.best.begin(), l.best.end(), std::greater<>());
        if (l.best.size() == limit) {
            u64 f = floor.load(std::memory_order_relaxed);
            while (f < l.best.front() && !floor.compare_exchange_weak(f, l.best.front())) {}
        }
    }

    bool hopeless(int best_score) const {
        return u64(best_score + kRankMaxBonus + 10001) << 32 <= floor.load(std::memory_order_relaxed);
    }

    void on_name(Local& l, u32 u, std::string_view n, size_t lead_at) {
        const size_t cased_at = size_t(n.data() - ix.blob.data());
        if (simple) {
            if (l.names.size() < kKeepMax) l.names.push_back(u);
            else l.too_many = true;
            l.total += ix.live(u);
            // Most names cannot reach the top list; do not even look at them closely.
            int best = lead_at ? kWord + kWhole : n.size() == needle.s.size() ? kExact : kStem;
            if (hopeless(best - int(std::min<size_t>(150, n.size() - needle.s.size())))) return;
            offer_all(l, score_name(n, lead_at, cased_at), u);
            return;
        }
        int s = -1;
        if (remember || !per_entry) {
            if ((s = score_name(n, lead_at, cased_at)) < 0) return;
            if (remember) {
                if (l.names.size() < kKeepMax) l.names.push_back(u);
                else l.too_many = true;
            }
        }
        if (!per_entry) {
            l.total += ix.live(u);
            if (!hopeless(s)) offer_all(l, s, u);
            return;
        }
        const bool gone = bit(ix.dirty, u);
        for (u32 e = ix.first[u]; e < ix.first[u + 1]; e++) {
            if (!entry_ok(n, ix.parent[e], ix.flags[e] & kDir) || (gone && bit(ix.dead, e))) continue;
            if (s < 0 && (s = score_name(n, lead_at, cased_at)) < 0) return;
            l.total++;
            offer(l, s, ix.flags[e], e);
        }
    }

    void offer_all(Local& l, int s, u32 u) {
        const bool gone = bit(ix.dirty, u);
        for (u32 e = ix.first[u]; e < ix.first[u + 1]; e++)
            if (!gone || !bit(ix.dead, e)) offer(l, s, ix.flags[e], e);
    }

    // Calls f(name id, name, position) once for each name of a chunk that contains the needle.
    template <bool AVX, class F> void each_hit_isa(const Index::Chunk& c, const Needle& nd, F&& f) const {
        const Bucket& b = ix.buckets[c.bucket];
        const u32 stride = b.len + 1, n = u32(nd.s.size());
        const char* base = ix.blob.data() + b.off + size_t(c.begin - b.first_name) * stride;
        if (!n) {
            for (u32 u = c.begin; u < c.end; u++, base += stride) f(u, {base, b.len}, 0);
            return;
        }
        if (n > b.len) return;
        const char* last = base + size_t(c.end - c.begin) * stride - 1 - n;
        for (const char* p = base; (p = find<AVX>(p, last, nd));) {
            u32 k = u32(p - base) / stride;
            const char* name = base + size_t(k) * stride;
            f(c.begin + k, {name, b.len}, size_t(p - name));
            p = name + stride;
        }
    }
    template <class F> void each_hit(const Index::Chunk& c, const Needle& nd, F&& f) const {
        avx ? each_hit_isa<true>(c, nd, f) : each_hit_isa<false>(c, nd, f);
    }

    void pick_bytes(Needle& n) const {
        auto pick = [&](u32 skip) {
            u32 r = skip == 0 && n.s.size() > 1 ? 1 : 0;
            for (u32 i = 0; i < std::min<size_t>(32, n.s.size()); i++)
                if (i != skip && ix.freq[u8(n.s[i])] < ix.freq[u8(n.s[r])]) r = i;
            return r;
        };
        if (!n.s.empty()) n.o1 = pick(kNone), n.o2 = pick(n.o1);
    }

    void on_child(Local& l, u32 k) {
        u32 e = k, u;
        if (k & kDelta) {
            if (bit(ix.ddead, k & ~kDelta)) return;
            e = ix.entry_of_dir(k & ~kDelta), u = ix.dname[k & ~kDelta];
        } else
            u = ix.name_of_entry(e);
        if (e == kNone || bit(ix.dead, e)) return;
        std::string_view n = ix.name(u).view();
        int s;
        if (!entry_ok(n, ix.parent[e], k & kDelta) || (s = score_name(n, 0, size_t(n.data() - ix.blob.data()))) < 0) return;
        l.total++;
        offer(l, s, ix.flags[e], e);
    }

    // A path alone usually selects few folders: then visit just their children.
    bool pick_folders(std::vector<u32>& out) const {
        const Term* t = nullptr;
        for (const Term& x : q.terms)
            if (x.kind == Term::Path) t = &x;
        if (!t || !needle.s.empty()) return false;
        size_t children = 0;
        for (u32 d = 1; d < ix.base_dirs(); d++)
            if (t->dir[d]) {
                out.push_back(d);
                if ((children += ix.kfirst[d + 1] - ix.kfirst[d]) > ix.entries() / 16) return out.clear(), false;
            }
        return true;
    }

    void overlay(Local& l, u32 begin, u32 end) {
        for (u32 i = begin; i < end; i++) {
            if (ix.xflags[i] & kDead) continue;
            std::string_view n = ix.name(i | kDelta).view();
            size_t at = lead >= 0 ? n.find(needle.s) : 0;
            if (at == n.npos) continue;
            int s = score_name(n, at, 0);
            if (s < 0 || (per_entry && !entry_ok(n, ix.xparent[i], ix.xflags[i] & kDir))) continue;
            l.total++;
            offer(l, s, ix.xflags[i], i | kDelta);
        }
    }

    // Marks for every directory how a path term relates to its path.
    void mark_dirs(Pool& pool, Term& t) {
        const u32 D = ix.dirs(), step = 8192;
        t.dir.assign(D, 0);
        const std::string_view head_leaf = t.head.substr(t.head.rfind('\\') + 1);
        // Which names end like the last folder of `head`? Asking that per name
        // first avoids a random read into the names for every directory.
        std::vector<u64> leaf;
        Needle ln{std::string(head_leaf)};
        if (!head_leaf.empty()) {
            pick_bytes(ln);
            leaf.assign(ix.names() / 64 + 1, 0);
            next = 0;
            pool.run(ix.chunks.size(), [&](unsigned) {
                for (u32 i; !stale() && (i = next++) < ix.chunks.size();) {
                    const Index::Chunk& c = ix.chunks[i];
                    each_hit(c, ln, [&](u32 u, std::string_view n, size_t) {
                        if (n.ends_with(head_leaf)) std::atomic_ref(leaf[u >> 6]).fetch_or(1ull << (u & 63), std::memory_order_relaxed);
                    });
                }
            });
        }
        next = 0;
        pool.run(D / step + 1, [&](unsigned) {
            for (u32 a; !stale() && (a = next++ * step) < D;)
                for (u32 d = std::max(1u, a); d < std::min(D, a + step); d++) {
                    u32 n = ix.dir_name(d);
                    if ((n & kDelta || leaf.empty() || bit(leaf, n)) && ends_with(d, t.head)) t.dir[d] = 2;
                }
        });
        for (u32 d = 1; d < D; d++) {
            u32 p = ix.dir_parent(d);
            u8 up = t.dir[p];
            if (up & 1) t.dir[d] |= 1;
            else if ((up & 2) || !p) {
                std::string_view n = ix.name(ix.dir_name(d)).view();
                if (p ? n.starts_with(t.tail) : n.find(t.s) != n.npos) t.dir[d] |= 1;
            }
        }
    }

    bool ends_with(u32 d, std::string_view h) const {
        while (d) {
            std::string_view n = ix.name(ix.dir_name(d)).view();
            if (h.size() <= n.size()) return n.ends_with(h);
            if (!h.ends_with(n) || h[h.size() - n.size() - 1] != '\\') return false;
            h.remove_suffix(n.size() + 1);
            d = ix.dir_parent(d);
        }
        return false;
    }

    void run(Pool& pool, Narrow& prev) {
        bool keep = true;
        std::vector<std::string> needles;
        for (size_t i = 0; i < q.terms.size(); i++) {
            Term& t = q.terms[i];
            std::string_view lit = literal(t);
            if (lit.size() > needle.s.size()) needle.s = lit, lead = t.kind == Term::Plain ? int(i) : -1;
            text_len += u32(t.kind == Term::Plain ? t.s.size() : t.kind == Term::Path ? t.tail.size() : 0);
            if (t.kind == Term::Plain) needles.push_back(t.s);
            if (t.kind == Term::Suffix || t.kind == Term::Glob) keep = false;
            if (t.kind == Term::Path) mark_dirs(pool, t);
            per_entry |= t.kind == Term::Path || t.kind == Term::PathGlob;
        }
        per_entry |= q.want_dir >= 0;
        if (needles.empty()) keep = false;
        pick_bytes(needle);
        remember = keep;
        simple = q.terms.size() == 1 && q.terms[0].kind == Term::Plain && !per_entry;

        bool narrow = prev.generation == ix.generation && !prev.needles.empty();
        for (auto& o : prev.needles) {
            bool in = false;
            for (auto& n : needles) in |= n.find(o) != n.npos;
            narrow &= in;
        }
        constexpr u32 kStep = 1024, kOver = 4096;
        std::vector<u32> folders;
        const bool by_folder = pick_folders(folders);
        const u32 base_tasks = by_folder ? u32(folders.size() + 63) / 64 : narrow ? u32(prev.names.size() + kStep - 1) / kStep : u32(ix.chunks.size());
        const u32 tasks = base_tasks + (ix.xcount() + kOver - 1) / kOver;
        locals.resize(pool.size());
        next = 0;
        pool.run(tasks, [&](unsigned w) {
            Local& l = locals[w];
            for (u32 i; !stale() && (i = next++) < tasks;) {
                if (i >= base_tasks) {
                    u32 a = (i - base_tasks) * kOver;
                    overlay(l, a, std::min(a + kOver, ix.xcount()));
                } else if (by_folder) {
                    for (size_t k = size_t(i) * 64, e = std::min(k + 64, folders.size()); k < e; k++)
                        for (u32 c = ix.kfirst[folders[k]]; c < ix.kfirst[folders[k] + 1]; c++) on_child(l, ix.kids[c]);
                } else if (narrow) {
                    for (size_t k = size_t(i) * kStep, e = std::min(k + kStep, prev.names.size()); k < e; k++) {
                        std::string_view n = ix.name(prev.names[k]).view();
                        size_t at = needle.s.empty() ? 0 : n.find(needle.s);
                        if (at != n.npos) on_name(l, prev.names[k], n, at);
                    }
                } else
                    each_hit(ix.chunks[i], needle, [&](u32 u, std::string_view n, size_t at) { on_name(l, u, n, at); });
            }
        });

        prev.generation = 0;
        size_t n = 0;
        for (Local& l : locals) n += l.names.size(), keep &= !l.too_many;
        if (keep && n <= kKeepMax && !stale()) {
            std::vector<u32> all;
            all.reserve(n);
            for (Local& l : locals) all.insert(all.end(), l.names.begin(), l.names.end());
            std::sort(all.begin(), all.end());
            prev = {ix.generation, std::move(needles), std::move(all)};
        }
    }

    // ---- similar names, after run() found only a few exact ones

    std::vector<fuzzy::Term> loose;  // longest first
    std::vector<const Term*> literal_terms;
    std::vector<u32> exact;          // entries already found
    u8 plain[128];                   // ASCII -> symbol
    // Which letters of loose[0] does a name have? One bit each; bytes of
    // non-ASCII letters count as all of them, those names get a closer look.
    u64 letters[256] = {};
    // The same for 32 bytes at once, 8 letters per group: a byte is letter i if
    // bit i is set in both lo[low nibble] and hi[high nibble].
    struct Group {
        alignas(16) u8 lo[16] = {}, hi[16] = {};
        u8 all = 0;
    } groups[2];

    struct Batch {
        u32 k = 0, ref[4];
        std::string_view n[4];
        int len[4];
        u8 s[4][fuzzy::kMaxText];
    };

    template <bool AVX> __forceinline bool has_letters(const char* p, u32 len) const {
        const fuzzy::Term& t = loose[0];
        if constexpr (!AVX) {
            u64 have = 0;
            for (u32 i = 0; i < len; i++) have |= letters[u8(p[i])];
            return std::popcount(t.letters & ~have) <= t.k;
        } else {
            alignas(32) static constexpr struct Tail {
                u8 b[64];
                constexpr Tail() : b() { for (int i = 0; i < 32; i++) b[i] = 0xFF; }
            } tail;
            int missing = 0;
            for (const Group& g : groups) {
                if (!g.all) break;
                const __m256i lo = _mm256_broadcastsi128_si256(_mm_load_si128((const __m128i*)g.lo));
                const __m256i hi = _mm256_broadcastsi128_si256(_mm_load_si128((const __m128i*)g.hi));
                __m256i have = _mm256_setzero_si256();
                for (u32 i = 0; i < len; i += 32) {
                    const __m256i x = _mm256_loadu_si256((const __m256i*)(p + i));
                    const __m256i h = _mm256_and_si256(_mm256_srli_epi16(x, 4), _mm256_set1_epi8(15));
                    __m256i m = _mm256_and_si256(_mm256_shuffle_epi8(lo, x), _mm256_shuffle_epi8(hi, h));
                    m = _mm256_or_si256(m, _mm256_cmpgt_epi8(_mm256_setzero_si256(), x));
                    if (len - i < 32) m = _mm256_and_si256(m, _mm256_loadu_si256((const __m256i*)(tail.b + 32 - (len - i))));
                    have = _mm256_or_si256(have, m);
                }
                const __m128i r = _mm_or_si128(_mm256_castsi256_si128(have), _mm256_extracti128_si256(have, 1));
                u64 v = u64(_mm_cvtsi128_si64(_mm_or_si128(r, _mm_unpackhi_epi64(r, r))));
                v |= v >> 32, v |= v >> 16, v |= v >> 8;
                missing += int(__popcnt(g.all & ~u32(v)));
            }
            return missing <= t.k;
        }
    }

    // fuzzy::best_errors() for four names at once.
    static void best_errors4(const fuzzy::Term& t, const Batch& b, int best[4]) {
        const int n = std::max({b.len[0], b.len[1], b.len[2], b.len[3]});
        const __m256i ones = _mm256_set1_epi64x(-1), one = _mm256_set1_epi64x(1);
        const __m128i top = _mm_cvtsi32_si128(t.m - 1);
        __m256i vp = ones, vn = _mm256_setzero_si256(), d0 = vn, before = vn, d = _mm256_set1_epi64x(t.m), low = d;
        auto inv = [&](__m256i x) { return _mm256_xor_si256(x, ones); };
        for (int i = 0; i < n; i++) {
            const __m256i eq = _mm256_set_epi64x(t.eq[b.s[3][i]], t.eq[b.s[2][i]], t.eq[b.s[1][i]], t.eq[b.s[0][i]]);
            const __m256i swap = _mm256_and_si256(_mm256_slli_epi64(_mm256_andnot_si256(d0, eq), 1), before);
            const __m256i sum = _mm256_xor_si256(_mm256_add_epi64(_mm256_and_si256(eq, vp), vp), vp);
            d0 = _mm256_or_si256(_mm256_or_si256(swap, sum), _mm256_or_si256(eq, vn));
            __m256i hp = _mm256_or_si256(vn, inv(_mm256_or_si256(d0, vp))), hn = _mm256_and_si256(d0, vp);
            d = _mm256_add_epi64(d, _mm256_and_si256(_mm256_srl_epi64(hp, top), one));
            d = _mm256_sub_epi64(d, _mm256_and_si256(_mm256_srl_epi64(hn, top), one));
            low = _mm256_min_epi32(low, d);
            hp = _mm256_slli_epi64(hp, 1), hn = _mm256_slli_epi64(hn, 1);
            vp = _mm256_or_si256(hn, inv(_mm256_or_si256(d0, hp))), vn = _mm256_and_si256(hp, d0);
            before = eq;
        }
        alignas(32) long long r[4];
        _mm256_store_si256((__m256i*)r, low);
        for (int i = 0; i < 4; i++) best[i] = int(r[i]);
    }

    // The name in symbols, straight from its folded UTF-8.
    int reduce(std::string_view n, u8* out) const {
        const u8* sym = fuzzy::symbols();
        int k = 0;
        u8 high = 0;
        for (char ch : n) {
            high |= u8(ch);
            out[k] = plain[ch & 0x7F];
            k += out[k] != 0;
        }
        if (high < 0x80) return k;
        k = 0;
        for (wchar_t c : utf16(n))
            if (u8 x = sym[c]) out[k++] = x;
        return k;
    }

    template <bool AVX> __forceinline void check(Local& l, Batch& b, u32 ref, const char* p, u32 len) {
        if (!has_letters<AVX>(p, len)) return;
        b.ref[b.k] = ref, b.n[b.k] = {p, len};
        b.len[b.k] = reduce(b.n[b.k], b.s[b.k]);
        if (++b.k == 4) flush<AVX>(l, b);
    }

    template <bool AVX> void flush(Local& l, Batch& b) {
        int d[4];
        if constexpr (AVX) {
            // Symbol 0 matches nothing, so it can fill up the shorter names.
            for (u32 i = b.k; i < 4; i++) b.len[i] = 0;
            const int n = std::max({b.len[0], b.len[1], b.len[2], b.len[3]});
            for (u32 i = 0; i < 4; i++) memset(b.s[i] + b.len[i], 0, size_t(n - b.len[i]));
            best_errors4(loose[0], b, d);
        } else
            for (u32 i = 0; i < b.k; i++) d[i] = fuzzy::best_errors(loose[0], b.s[i], b.len[i]);
        for (u32 i = 0; i < b.k; i++)
            if (d[i] <= loose[0].k) near_name(l, b.ref[i], b.n[i], b.s[i], b.len[i], d[i]);
        b.k = 0;
    }

    void near_name(Local& l, u32 ref, std::string_view n, const u8* s, int len, int errors) {
        for (size_t i = 1; i < loose.size(); i++) {
            const int d = fuzzy::best_errors(loose[i], s, len);
            if (d > loose[i].k) return;
            errors += d;
        }
        constexpr int kTop = 1000 + (kRankMask - kRankBase) * kFuzzyRankStep;
        if (errors > 4 || u64(kTop - errors * fuzzy::kError + 10001) << 32 <= floor.load(std::memory_order_relaxed)) return;
        for (auto* t : literal_terms)
            if (!fits(*t, n)) return;
        fuzzy::Text x;
        x.set(utf16(ix.original(ref)));  // capitals show where words start
        fuzzy::Sum sum;
        for (auto& t : loose)
            if (!sum.add(t, x)) return;
        // One name can have thousands of files; its three best places are enough.
        u64 top[3] = {};
        auto entry = [&](u32 id, u32 par, u8 flags) {
            const u64 k = u64((flags & kRankMask) + 1) << 40 | u64(flags) << 32 | u32(~id);
            if (k <= top[2] || (per_entry && !entry_ok(n, par, flags & kDir))) return;
            if (std::find(exact.begin(), exact.end(), id) != exact.end()) return;
            top[2] = k;
            if (top[2] > top[1]) std::swap(top[1], top[2]);
            if (top[1] > top[0]) std::swap(top[0], top[1]);
        };
        if (ref & kDelta) entry(ref, ix.xparent[ref & ~kDelta], ix.xflags[ref & ~kDelta]);
        else
            for (u32 e = ix.first[ref]; e < ix.first[ref + 1]; e++)
                if (!bit(ix.dead, e)) entry(e, ix.parent[e], ix.flags[e]);
        for (u64 k : top)
            if (k) offer<kFuzzyRankStep>(l, sum.score(x), u8(k >> 32), ~u32(k));
    }

    template <bool AVX> void near_chunk(Local& l, Batch& b, const Index::Chunk& c) {
        const Bucket& k = ix.buckets[c.bucket];
        if (int(k.len) < loose[0].m - loose[0].k || k.len > fuzzy::kMaxText) return;
        const char* p = ix.blob.data() + k.off + size_t(c.begin - k.first_name) * (k.len + 1);
        for (u32 u = c.begin; u < c.end; u++, p += k.len + 1) check<AVX>(l, b, u, p, k.len);
        flush<AVX>(l, b);
    }

    template <bool AVX> void near_overlay(Local& l, Batch& b, u32 begin, u32 end) {
        for (u32 i = begin; i < end; i++) {
            const Name n = ix.name(i | kDelta);
            if (!(ix.xflags[i] & kDead) && n.len <= fuzzy::kMaxText) check<AVX>(l, b, i | kDelta, n.p, n.len);
        }
        flush<AVX>(l, b);
    }

    // False if the query has nothing that could be misspelled.
    bool run_fuzzy(Pool& pool, size_t most) {
        bool worth = false;
        for (const Term& t : q.terms) {
            fuzzy::Term f;
            if (t.kind == Term::Plain && !t.quoted) {
                if (f.set(utf16(t.s))) {
                    worth |= f.k > 0;
                    loose.push_back(f);
                    continue;
                }
                if (f.m) return false;  // too long
            }
            literal_terms.push_back(&t);
        }
        if (!worth) return false;
        std::sort(loose.begin(), loose.end(), [](auto& a, auto& b) { return a.m > b.m; });
        const u8* sym = fuzzy::symbols();
        for (int c = 0; c < 256; c++) {
            if (c < 128) plain[c] = sym[c];
            letters[c] = c >= 128 ? ~0ull : sym[c] ? fuzzy::letter_bit(sym[c]) : 0;
        }
        u32 g = 0;
        u64 seen = 0;
        for (int i = 0; i < loose[0].m && g < 16; i++) {
            const u8 c = loose[0].s[i];
            if (seen & fuzzy::letter_bit(c)) continue;
            seen |= fuzzy::letter_bit(c);
            Group& to = groups[g / 8];
            const u8 one = u8(1 << g++ % 8);
            to.all |= one;
            if (c < 0x80) to.lo[c & 15] |= one, to.hi[c >> 4] |= one;
        }
        for (Local& l : locals) {
            for (u64 k : l.best) exact.push_back(~u32(k));
            l = {};
        }
        limit = most, floor = 0, next = 0;
        constexpr u32 kOver = 4096;
        const u32 base_tasks = u32(ix.chunks.size()), tasks = base_tasks + (ix.xcount() + kOver - 1) / kOver;
        pool.run(tasks, [&](unsigned w) {
            Local& l = locals[w];
            Batch b;
            for (u32 i; !stale() && (i = next++) < tasks;)
                if (i < base_tasks) avx ? near_chunk<true>(l, b, ix.chunks[i]) : near_chunk<false>(l, b, ix.chunks[i]);
                else {
                    const u32 x = (i - base_tasks) * kOver, z = std::min(x + kOver, ix.xcount());
                    avx ? near_overlay<true>(l, b, x, z) : near_overlay<false>(l, b, x, z);
                }
        });
        return true;
    }
};

// ================================================================ file system

struct Handle {
    HANDLE h = INVALID_HANDLE_VALUE;
    Handle() = default;
    explicit Handle(HANDLE x) : h(x ? x : INVALID_HANDLE_VALUE) {}
    Handle(Handle&& o) noexcept : h(std::exchange(o.h, INVALID_HANDLE_VALUE)) {}
    Handle& operator=(Handle&& o) noexcept { return std::swap(h, o.h), *this; }
    ~Handle() { if (*this) CloseHandle(h); }
    explicit operator bool() const { return h != INVALID_HANDLE_VALUE; }
};

constexpr DWORD kShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
constexpr DWORD kNameChanges = USN_REASON_FILE_CREATE | USN_REASON_FILE_DELETE | USN_REASON_RENAME_OLD_NAME |
                               USN_REASON_RENAME_NEW_NAME | USN_REASON_HARD_LINK_CHANGE;

struct Volume {
    std::wstring root;   // "C:" or, for tests, any folder; no trailing backslash
    std::wstring device; // "\\.\C:"
    u64 key = 0;
    Handle hint;         // any handle on the volume, for opening by id
    bool spinning = false;
    bool whole = false;  // root is the volume itself
    Journal pos;         // where the watcher starts; id 0 means no journal
};

u64 frn_of(HANDLE h) {
    BY_HANDLE_FILE_INFORMATION i;
    return GetFileInformationByHandle(h, &i) ? u64(i.nFileIndexHigh) << 32 | i.nFileIndexLow : 0;
}

Handle open_path(const std::wstring& p) {
    return Handle(CreateFileW((L"\\\\?\\" + p + L"\\").c_str(), FILE_READ_ATTRIBUTES, kShareAll, nullptr, OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS, nullptr));
}

std::wstring env(const wchar_t* name) {
    std::wstring s(GetEnvironmentVariableW(name, nullptr, 0), 0);
    if (!s.empty()) s.resize(GetEnvironmentVariableW(name, s.data(), DWORD(s.size())));
    return s;
}

struct Child {
    std::wstring_view name;
    u64 frn;
    bool is_dir, enter;
};

// Lists a directory by file id: no path parsing, and it works for any depth.
// Returns false if it could not be opened (gone or no access).
template <class F> bool list_dir(const Volume& v, u64 key, std::vector<char>& buf, const std::atomic<bool>& stop, F&& f) {
    FILE_ID_DESCRIPTOR id{sizeof id, FileIdType, {}};
    id.FileId.QuadPart = LONGLONG(key_frn(key));
    Handle h(OpenFileById(v.hint.h, &id, FILE_LIST_DIRECTORY, kShareAll, nullptr,
                          FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT));
    if (!h) return false;
    buf.resize(64 << 10);
    while (!stop && GetFileInformationByHandleEx(h.h, FileIdBothDirectoryInfo, buf.data(), DWORD(buf.size())))
        for (const char* p = buf.data();;) {
            auto* e = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(p);
            std::wstring_view n(e->FileName, e->FileNameLength / 2);
            if (n != L"." && n != L"..") {
                DWORD a = e->FileAttributes;
                bool dir = a & FILE_ATTRIBUTE_DIRECTORY;
                // Listing a recall-on-open folder would make a cloud provider download it.
                f(Child{n, u64(e->FileId.QuadPart), dir,
                        dir && !(a & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_RECALL_ON_OPEN))});
            }
            if (!e->NextEntryOffset) break;
            p += e->NextEntryOffset;
        }
    return true;
}

bool spinning_disk(HANDLE dev) {
    STORAGE_PROPERTY_QUERY q{StorageDeviceSeekPenaltyProperty, PropertyStandardQuery, {}};
    DEVICE_SEEK_PENALTY_DESCRIPTOR d{};
    DWORD n;
    return DeviceIoControl(dev, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, &d, sizeof d, &n, nullptr) && d.IncursSeekPenalty;
}

bool overlapped_ioctl(HANDLE h, DWORD code, void* in, DWORD nin, void* out, DWORD nout, DWORD& got, HANDLE ev, HANDLE stop) {
    OVERLAPPED o{};
    o.hEvent = ev;
    ResetEvent(ev);
    if (!DeviceIoControl(h, code, in, nin, out, nout, nullptr, &o) && GetLastError() != ERROR_IO_PENDING) return false;
    HANDLE w[2] = {stop, ev};
    if (WaitForMultipleObjects(2, w, FALSE, INFINITE) == WAIT_OBJECT_0) CancelIoEx(h, &o);
    return GetOverlappedResult(h, &o, &got, TRUE);
}

bool process_elevated() {
    HANDLE t;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return false;
    TOKEN_ELEVATION e{};
    DWORD n;
    bool ok = GetTokenInformation(t, TokenElevation, &e, sizeof e, &n) && e.TokenIsElevated;
    CloseHandle(t);
    return ok;
}

} // namespace

// ================================================================ engine

struct Engine::Impl {
    std::wstring dir;
    std::function<void()> on_change;

    // Searching
    // Memory bandwidth is the limit: four threads are nearly as fast, 16 no faster.
    Pool pool{std::clamp(std::thread::hardware_concurrency(), 1u, 8u)};
    bool avx = has_avx2() && env(L"YUPPI_NO_AVX2").empty();
    std::atomic<u64> seq{0};
    std::mutex search_m;
    Narrow narrow;
    PTP_TIMER forget = nullptr;
    std::shared_mutex ix_m;       // guards ix and its overlay; only the indexer writes
    std::shared_ptr<Index> ix;
    std::atomic<u64> items{0};
    std::atomic<bool> ready{false}, indexing{false}, elevated{false};

    // Indexing
    std::atomic<bool> stop{false};
    Handle stop_ev{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    std::vector<Volume> vols;
    u64 roots_key = 0, profile = 0, windows = 0;
    std::vector<std::thread> watchers;
    std::thread indexer, scanner;
    std::mutex slow_m;
    std::vector<Handle> slow;     // threads of the running scan
    std::atomic<u32> armed{0};    // volumes whose changes are being recorded

    struct Batch {
        u32 vol = 0;
        std::vector<u64> keys;  // directories whose content changed
        Journal pos;
        bool lost = false;      // changes were missed, the volume needs a new walk
    };
    std::mutex q_m;
    std::condition_variable q_cv;
    std::vector<Batch> queue;
    std::unique_ptr<Arrays> scanned;
    bool scan_done = false;

    // Indexer thread only
    Journal pos[kMaxRoots];
    bool scanning = false, quiet = false;
    u32 scan_mask = 0, unindexed = 0, want_scan = 0;
    Journal scan_pos[kMaxRoots];
    std::set<u64> log;            // directories that changed during the scan
    Clock::time_point scan_due{}, last_scan{}, last_save = Clock::now();
    u32 file_no = 0;
    // Added entries tolerated before the overlay is folded into a new index file.
    u32 compact_at = env(L"YUPPI_COMPACT_AT").empty() ? 40'000 : u32(_wtoi(env(L"YUPPI_COMPACT_AT").c_str()));

    explicit Impl(std::wstring d) : dir(std::move(d)) {
        while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
        forget = CreateThreadpoolTimer([](PTP_CALLBACK_INSTANCE, void* c, PTP_TIMER) {
            auto* s = static_cast<Impl*>(c);
            std::lock_guard lock(s->search_m);
            s->narrow = {};
        }, this, nullptr);
    }

    ~Impl() {
        seq++;
        {
            std::lock_guard lock(q_m);
            stop = true;
        }
        SetEvent(stop_ev.h);
        {
            // Low priority workers would take seconds to notice on a busy machine.
            std::lock_guard lock(slow_m);
            for (Handle& h : slow) SetThreadPriority(h.h, THREAD_PRIORITY_TIME_CRITICAL);
        }
        armed |= 1u << 31, armed.notify_all();
        q_cv.notify_all();
        if (indexer.joinable()) indexer.join();
        if (forget) {
            SetThreadpoolTimer(forget, nullptr, 0, 0);
            WaitForThreadpoolTimerCallbacks(forget, TRUE);
            CloseThreadpoolTimer(forget);
        }
    }

    // ------------------------------------------------------------ search

    Result search(std::wstring_view text, size_t limit) {
        auto t0 = Clock::now();
        Result r;
        u64 my = ++seq;
        std::lock_guard one(search_m);
        struct Raise {
            int old = GetThreadPriority(GetCurrentThread());
            Raise() { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST); }
            ~Raise() { SetThreadPriority(GetCurrentThread(), old); }
        } raise;
        if (seq != my) return r.cancelled = true, r;
        Query q = parse(text);
        if (!q.terms.empty() || q.want_dir >= 0) {
            std::shared_lock lock(ix_m);
            if (ix) {
                Search s{*ix, q, seq, my, std::clamp<size_t>(limit, 1, 10000), avx};
                if (q.terms.empty()) q.terms.push_back({Term::Glob, "*"});
                s.run(pool, narrow);
                if (s.stale()) r.cancelled = true;
                else {
                    collect(s, limit, r);
                    const size_t room = limit - std::min(limit, r.hits.size());
                    if (r.total < kFew && room && s.run_fuzzy(pool, std::min(room, kFuzzyMax))) {
                        if (s.stale()) r.cancelled = true;
                        else collect(s, room, r, true);
                    }
                }
            }
            if (forget) {
                LARGE_INTEGER due;
                due.QuadPart = -3 * 10'000'000LL;
                FILETIME ft{due.LowPart, DWORD(due.HighPart)};
                SetThreadpoolTimer(forget, &ft, 0, 500);
            }
        }
        r.ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        return r;
    }

    void collect(Search& s, size_t limit, Result& r, bool fuzzy = false) {
        std::vector<u64> all;
        for (auto& l : s.locals) {
            r.total += l.total;
            all.insert(all.end(), l.best.begin(), l.best.end());
        }
        std::sort(all.begin(), all.end(), std::greater<>());
        all.resize(std::min(all.size(), fuzzy ? std::min(limit, kFuzzyMax) : limit));
        // With exact matches around, only close relatives are worth showing.
        const int least = !fuzzy || all.empty() ? 0 : (r.hits.empty() ? int(all[0] >> 32) : 1000 + 10000) - kFuzzySpread;
        for (u64 k : all) {
            if (int(k >> 32) < least) break;
            u32 id = ~u32(k);
            bool x = id & kDelta;
            u32 i = id & ~kDelta, par = x ? ix->xparent[i] : ix->parent[i];
            Hit h;
            h.name = utf16(ix->original(x ? id : ix->name_of_entry(i)));
            h.path = ix->dir_path(par);
            if (par) h.path += L'\\';
            h.path += h.name;
            if (!par && h.path.size() == 2) h.path += L'\\';  // "C:" alone is not the root folder
            h.is_dir = (x ? ix->xflags[i] : ix->flags[i]) & kDir;
            h.score = int(k >> 32) - 10000 - (fuzzy ? kFuzzyBelow : 0);
            h.fuzzy = fuzzy, r.fuzzy += fuzzy;
            r.hits.push_back(std::move(h));
        }
    }

    // ------------------------------------------------------------ volumes

    void open_volumes() {
        std::vector<std::wstring> roots;
        std::wstring list = env(L"YUPPI_ROOTS");  // for tests: folders separated by ';'
        for (size_t a = 0; a < list.size();) {
            size_t b = std::min(list.find(L';', a), list.size());
            std::wstring s = list.substr(a, b - a);
            while (!s.empty() && s.back() == L'\\') s.pop_back();
            if (!s.empty()) roots.push_back(s);
            a = b + 1;
        }
        if (roots.empty())
            for (u32 i = 0, m = GetLogicalDrives(); i < 26; i++) {
                wchar_t d[] = {wchar_t(L'A' + i), L':', L'\\', 0}, fs[16] = {}, target[64] = {};
                if (!(m >> i & 1) || GetDriveTypeW(d) != DRIVE_FIXED) continue;
                if (!GetVolumeInformationW(d, nullptr, 0, nullptr, nullptr, nullptr, fs, 16) || wcscmp(fs, L"NTFS")) continue;
                std::wstring s(d, 2);
                QueryDosDeviceW(s.c_str(), target, 64);
                if (!wcsncmp(target, L"\\??\\", 4)) continue;  // subst: the files are indexed at their real place
                roots.push_back(s);
            }
        for (auto& r : roots) {
            if (vols.size() == kMaxRoots) break;
            Volume v;
            v.root = r;
            v.whole = r.size() == 2 && r[1] == L':';
            v.hint = open_path(r);
            if (!v.hint) continue;
            v.key = dir_key(u32(vols.size()), frn_of(v.hint.h));
            wchar_t mount[MAX_PATH];
            if (GetVolumePathNameW((r + L"\\").c_str(), mount, MAX_PATH)) v.device = L"\\\\.\\" + std::wstring(mount, 2);
            Handle dev(CreateFileW(v.device.c_str(), 0, kShareAll, nullptr, OPEN_EXISTING, 0, nullptr));
            v.spinning = dev && spinning_disk(dev.h);
            roots_key = hash_bytes(r.data(), r.size() * 2, roots_key + v.key);
            vols.push_back(std::move(v));
        }
        auto key_of = [&](const wchar_t* var) -> u64 {
            std::wstring p = env(var);
            for (u32 i = 0; i < vols.size() && !p.empty(); i++)
                if (vols[i].whole && !_wcsnicmp(p.c_str(), vols[i].root.c_str(), 2))
                    if (Handle h = open_path(p)) return dir_key(i, frn_of(h.h));
            return 0;
        };
        profile = key_of(L"USERPROFILE"), windows = key_of(L"SystemRoot");
    }

    // Since Windows 10 any user may read which directories changed: the journal
    // then leaves out names, but the ids are all sync_dir() needs.
    Handle open_journal(const Volume& v, HANDLE ev, USN_JOURNAL_DATA_V0& j) {
        if (!env(L"YUPPI_NO_JOURNAL").empty()) return Handle();
        Handle h(CreateFileW(v.device.c_str(), FILE_TRAVERSE | SYNCHRONIZE, kShareAll, nullptr, OPEN_EXISTING,
                             FILE_FLAG_OVERLAPPED, nullptr));
        DWORD n;
        if (h && !overlapped_ioctl(h.h, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &j, sizeof j, n, ev, stop_ev.h)) return Handle();
        return h;
    }

    void push(Batch b) {
        std::lock_guard lock(q_m);
        queue.push_back(std::move(b));
        q_cv.notify_all();
    }

    // Marks a volume as watched; the first scan waits for that. True the first time.
    bool arm(u32 i) {
        bool fresh = !(armed.fetch_or(1u << i) >> i & 1);
        armed.notify_all();
        return fresh;
    }

    void watch(u32 i) {
        Handle ev(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        Journal at = vols[i].pos;
        while (!stop) {
            USN_JOURNAL_DATA_V0 j{};
            Handle h = open_journal(vols[i], ev.h, j);
            if (h && !(j.UsnJournalID == at.id && at.usn >= j.FirstUsn && at.usn <= j.NextUsn)) {
                at = {j.UsnJournalID, j.NextUsn};
                push({i, {}, at, true});
            }
            if (h) arm(i), at = read_journal(i, h.h, at, ev.h);
            else read_directory_changes(i, ev.h), arm(i);
            if (WaitForSingleObject(stop_ev.h, 1000) == WAIT_OBJECT_0) return;  // journal reset or volume trouble
        }
    }

    Journal read_journal(u32 i, HANDLE h, Journal at, HANDLE ev) {
        std::vector<char> buf(64 << 10);
        while (!stop) {
            READ_USN_JOURNAL_DATA_V0 rd{at.usn, kNameChanges, FALSE, 0, 1, at.id};
            DWORD n = 0;
            if (!overlapped_ioctl(h, FSCTL_READ_UNPRIVILEGED_USN_JOURNAL, &rd, sizeof rd, buf.data(), DWORD(buf.size()), n, ev, stop_ev.h) || n < 8)
                return at;
            memcpy(&at.usn, buf.data(), 8);
            Batch b{i, {}, at, false};
            for (DWORD p = 8; p + sizeof(USN_RECORD_COMMON_HEADER) <= n;) {
                auto* r = reinterpret_cast<const USN_RECORD_V2*>(buf.data() + p);
                if (r->RecordLength < sizeof(USN_RECORD_COMMON_HEADER) || r->RecordLength > n - p) break;
                if (r->MajorVersion == 2 && r->RecordLength >= offsetof(USN_RECORD_V2, FileName))
                    b.keys.push_back(dir_key(i, r->ParentFileReferenceNumber));
                p += r->RecordLength;
            }
            std::sort(b.keys.begin(), b.keys.end());
            b.keys.erase(std::unique(b.keys.begin(), b.keys.end()), b.keys.end());
            push(std::move(b));
            // The journal keeps everything, so let changes pile up instead of waking for each.
            if (n < buf.size() / 2 && WaitForSingleObject(stop_ev.h, 1000) == WAIT_OBJECT_0) break;
        }
        return at;
    }

    // Fallback for volumes without a change journal.
    void read_directory_changes(u32 i, HANDLE ev) {
        const Volume& v = vols[i];
        Handle h(CreateFileW((L"\\\\?\\" + v.root + L"\\").c_str(), FILE_LIST_DIRECTORY, kShareAll, nullptr, OPEN_EXISTING,
                             FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr));
        if (!h) return;
        std::vector<DWORD> buf((512 << 10) / 4);
        for (bool first = true; !stop; first = false) {
            OVERLAPPED o{};
            o.hEvent = ev;
            ResetEvent(ev);
            if (!ReadDirectoryChangesW(h.h, buf.data(), DWORD(buf.size() * 4), TRUE,
                                       FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME, nullptr, &o, nullptr))
                return push({i, {}, {}, true});
            if (first && !arm(i)) push({i, {}, {}, true});  // not watched for a while
            HANDLE w[2] = {stop_ev.h, ev};
            if (WaitForMultipleObjects(2, w, FALSE, INFINITE) == WAIT_OBJECT_0) CancelIoEx(h.h, &o);
            DWORD n = 0;
            BOOL ok = GetOverlappedResult(h.h, &o, &n, TRUE);
            if (stop) return;
            if (!ok || !n) {  // too much happened at once
                push({i, {}, {}, true});
                continue;
            }
            std::set<std::wstring> parents;
            for (const char* p = reinterpret_cast<char*>(buf.data());;) {
                auto* e = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(p);
                std::wstring_view s(e->FileName, e->FileNameLength / 2);
                size_t cut = s.rfind(L'\\');
                parents.emplace(cut == s.npos ? std::wstring_view() : s.substr(0, cut));
                if (!e->NextEntryOffset) break;
                p += e->NextEntryOffset;
            }
            Batch b{i, {}, {}, false};
            for (auto& p : parents)
                if (Handle d = open_path(p.empty() ? v.root : v.root + L"\\" + p)) b.keys.push_back(dir_key(i, frn_of(d.h)));
            push(std::move(b));
            if (WaitForSingleObject(stop_ev.h, 20) == WAIT_OBJECT_0) return;
        }
    }

    // ------------------------------------------------------------ full scan

    void slow_down(bool background) {
        std::lock_guard lock(slow_m);
        if (stop) return;
        SetThreadPriority(GetCurrentThread(), background ? THREAD_MODE_BACKGROUND_BEGIN : THREAD_PRIORITY_BELOW_NORMAL);
        slow.emplace_back(OpenThread(THREAD_SET_INFORMATION, FALSE, GetCurrentThreadId()));
    }

    void walk(u32 vi, Builder& b, bool background) {
        const Volume& v = vols[vi];
        // Taking directories in file id order follows the MFT and saves head movement.
        std::set<std::pair<u64, u32>> todo{{v.key, vi + 1}};
        std::mutex m;
        std::condition_variable cv;
        unsigned busy = 0;
        auto worker = [&] {
            slow_down(background);
            Builder::Part& part = b.part();
            std::vector<char> buf;
            std::vector<std::pair<u64, u32>> found;
            Folded f;
            u64 last = 0;
            std::unique_lock lock(m);
            for (;;) {
                cv.wait(lock, [&] { return stop || !todo.empty() || !busy; });
                if (stop || todo.empty()) break;
                auto it = todo.lower_bound({last, 0});
                if (it == todo.end()) it = todo.begin();
                auto [key, id] = *it;
                todo.erase(it);
                last = key, busy++;
                lock.unlock();
                found.clear();
                list_dir(v, key, buf, stop, [&](const Child& c) {
                    fold(c.name, f);
                    u32 name = b.intern(f);
                    if (!c.is_dir) return part.files.push_back({id, name});
                    u32 d = b.next_dir_id();
                    u64 k = dir_key(vi, c.frn);
                    part.dirs.push_back({d, id, name, k});
                    if (c.enter) found.push_back({k, d});
                });
                lock.lock();
                busy--;
                todo.insert(found.begin(), found.end());
                if (found.size() > 1 || (!busy && todo.empty())) cv.notify_all();
                else if (!found.empty()) cv.notify_one();
            }
            cv.notify_all();
        };
        unsigned n = v.spinning ? (background ? 1 : 4) : background ? 2 : std::clamp(std::thread::hardware_concurrency(), 2u, 16u);
        std::vector<std::thread> t;
        for (unsigned i = 0; i < n; i++) t.emplace_back(worker);
        for (auto& x : t) x.join();
    }

    // Elevated only: reads the whole MFT in one sequential pass.
    bool read_mft(u32 vi, Builder& b) {
        const Volume& v = vols[vi];
        Handle h(CreateFileW(v.device.c_str(), GENERIC_READ, kShareAll, nullptr, OPEN_EXISTING, 0, nullptr));
        if (!h) return false;
        struct Rec {
            u64 frn, parent;
            u32 name, id;
        };
        std::vector<Rec> dirs, files;
        std::vector<char> buf(1 << 20);
        MFT_ENUM_DATA_V0 in{0, 0, MAXLONGLONG};
        Folded f;
        DWORD n = 0;
        while (DeviceIoControl(h.h, FSCTL_ENUM_USN_DATA, &in, sizeof in, buf.data(), DWORD(buf.size()), &n, nullptr)) {
            if (stop || n < 8) return stop;
            memcpy(&in.StartFileReferenceNumber, buf.data(), 8);
            for (DWORD p = 8; p + sizeof(USN_RECORD_COMMON_HEADER) <= n;) {
                auto* r = reinterpret_cast<const USN_RECORD_V2*>(buf.data() + p);
                if (r->RecordLength < sizeof(USN_RECORD_COMMON_HEADER) || r->RecordLength > n - p) break;
                p += r->RecordLength;
                if (r->MajorVersion != 2) return false;
                if (u32(r->FileNameOffset) + r->FileNameLength > r->RecordLength || !r->FileNameLength) continue;
                // The first 24 records are NTFS itself ($MFT, $LogFile, the root, ...).
                if ((r->FileReferenceNumber & 0xFFFFFFFFFFFFull) < 24) continue;
                fold({reinterpret_cast<const wchar_t*>(reinterpret_cast<const char*>(r) + r->FileNameOffset), r->FileNameLength / 2u}, f);
                Rec x{r->FileReferenceNumber, r->ParentFileReferenceNumber, b.intern(f), 0};
                (r->FileAttributes & FILE_ATTRIBUTE_DIRECTORY ? dirs : files).push_back(x);
            }
        }
        if (GetLastError() != ERROR_HANDLE_EOF || dirs.empty()) return false;

        std::sort(dirs.begin(), dirs.end(), [](const Rec& x, const Rec& y) { return x.frn < y.frn; });
        const u64 root = key_frn(v.key);
        auto find_rec = [&](u64 frn) -> Rec* {
            auto it = std::lower_bound(dirs.begin(), dirs.end(), frn, [](const Rec& x, u64 k) { return x.frn < k; });
            return it != dirs.end() && it->frn == frn ? &*it : nullptr;
        };
        Builder::Part& part = b.part();
        // Ids must grow from parent to child. Chains that end elsewhere ($Extend,
        // records freed while reading) or loop get kNone and are dropped.
        std::vector<Rec*> chain;
        for (Rec& d : dirs) {
            chain.clear();
            u32 id = kNone;
            for (Rec* x = &d;;) {
                if (x->id) { id = x->id; break; }
                x->id = kNone;
                chain.push_back(x);
                if (x->parent == root) { id = vi + 1; break; }
                if (!(x = find_rec(x->parent))) break;
            }
            for (; !chain.empty(); chain.pop_back()) {
                Rec* x = chain.back();
                if (id != kNone) {
                    x->id = b.next_dir_id();
                    part.dirs.push_back({x->id, id, x->name, dir_key(vi, x->frn)});
                    id = x->id;
                }
            }
        }
        for (Rec& x : files) {
            Rec* p = x.parent == root ? nullptr : find_rec(x.parent);
            u32 id = x.parent == root ? vi + 1 : p ? p->id : kNone;
            if (id != kNone) part.files.push_back({id, x.name});
        }
        return true;
    }

    // Builds a new base: volumes in `mask` are read from disk, the others are
    // copied from the current index. With an empty mask this only folds in the overlay.
    void start_scan(u32 mask) {
        auto b = std::make_shared<Builder>();
        Builder::Part& part = b->part();
        Folded f;
        for (u32 i = 0; i < vols.size(); i++) {
            fold(vols[i].root, f);
            part.dirs.push_back({b->next_dir_id(), 0, b->intern(f), vols[i].key});
        }
        scan_mask = mask, scanning = true, scan_done = false;
        log.clear();
        std::copy(std::begin(pos), std::end(pos), std::begin(scan_pos));
        bool background = quiet;
        if (mask) indexing = true;
        if (ix) {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);  // no lock held: this thread is the only writer
            copy_index(*b, part, mask);
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
        }
        if (scanner.joinable()) scanner.join();
        {
            std::lock_guard lock(slow_m);
            slow.clear();
        }
        scanner = std::thread([this, b, mask, background] {
            std::vector<std::thread> t;
            for (u32 i = 0; i < vols.size(); i++)
                if (mask >> i & 1)
                    t.emplace_back([this, b, i, background] {
                        if (elevated && vols[i].whole && read_mft(i, *b)) return;
                        walk(i, *b, background);
                    });
            for (auto& x : t) x.join();
            slow_down(background || !mask);
            auto r = stop ? nullptr : b->finish(stop, profile, windows);
            std::lock_guard lock(q_m);
            scanned = std::move(r), scan_done = true;
            q_cv.notify_all();
        });
    }

    void copy_index(Builder& b, Builder::Part& p, u32 skip) {
        const Index& x = *ix;
        Folded f;
        auto intern = [&](u32 ref) {
            fold(utf16(x.original(ref)), f);
            return b.intern(f);
        };
        std::vector<u32> ids(x.dirs(), 0);
        for (u32 d = 1; d < x.dirs() && !stop; d++) {
            if (bit(x.ddead, d) || skip >> key_root(x.key_of(d)) & 1) continue;
            if (d <= vols.size()) { ids[d] = d; continue; }
            ids[d] = b.next_dir_id();
            p.dirs.push_back({ids[d], ids[x.dir_parent(d)], intern(x.dir_name(d)), x.key_of(d)});
        }
        for (u32 n = 0; n < x.names() && !stop; n++) {
            u32 ref = kNone;
            for (u32 e = x.first[n]; e < x.first[n + 1]; e++)
                if (u32 par = ids[x.parent[e]]; par && !bit(x.dead, e) && !(x.flags[e] & kDir)) {
                    if (ref == kNone) ref = intern(n);
                    p.files.push_back({par, ref});
                }
        }
        for (u32 i = 0; i < x.xcount() && !stop; i++)
            if (u32 par = ids[x.xparent[i]]; par && !(x.xflags[i] & (kDead | kDir))) p.files.push_back({par, intern(i | kDelta)});
    }

    // ------------------------------------------------------------ following changes

    // Compares one directory with the index and applies the difference.
    // Returns false when so much is new that a scan is the better way.
    bool sync_dir(Index& x, u64 key, bool shared, std::vector<char>& buf, u32& added) {
        u32 d = x.find_dir(key);
        const u32 vi = key_root(key);
        if (d == kNone || vi >= vols.size()) return true;
        struct New {
            std::wstring name;
            u64 key;
            bool is_dir, enter;
        };
        std::vector<New> fresh;
        std::unordered_map<std::string, u32> have;  // living children: entry, overlay entry | kDelta
        std::unordered_map<std::string, u32> dead_files;
        std::unordered_map<std::string, u32> have_dirs;
        if (d < x.base_dirs())
            for (u32 i = x.kfirst[d]; i < x.kfirst[d + 1]; i++) {
                u32 k = x.kids[i];
                if (k & kDelta) {
                    if (!bit(x.ddead, k & ~kDelta)) have_dirs.emplace(x.original(x.dname[k & ~kDelta]), k & ~kDelta);
                } else
                    (bit(x.dead, k) ? dead_files : have).emplace(x.original(x.name_of_entry(k)), k);
            }
        for (u32 i = 0; i < x.xcount(); i++)
            if (x.xparent[i] == d && !(x.xflags[i] & kDead)) {
                if (x.xdir[i] != kNone) have_dirs.emplace(x.original(i | kDelta), x.xdir[i]);
                else have.emplace(x.original(i | kDelta), i | kDelta);
            }
        std::vector<u32> back;
        bool ok = list_dir(vols[vi], key, buf, stop, [&](const Child& c) {
            std::string n = utf8(c.name);
            u64 k = dir_key(vi, c.frn);
            if (c.is_dir) {
                if (auto it = have_dirs.find(n); it != have_dirs.end() && x.key_of(it->second) == k) return void(have_dirs.erase(it));
            } else {
                if (have.erase(n)) return;
                if (auto it = dead_files.find(n); it != dead_files.end()) return back.push_back(it->second);
            }
            fresh.push_back({std::wstring(c.name), k, c.is_dir, c.enter});
        });
        if (!ok || stop || (fresh.empty() && back.empty() && have.empty() && have_dirs.empty())) return true;

        std::vector<std::pair<u64, u32>> todo;
        auto lock = [&] { return shared ? std::unique_lock(ix_m) : std::unique_lock<std::shared_mutex>(); };
        auto add = [&](u32 par, const New& n) {
            Folded f;
            fold(n.name, f);
            u32 id = x.add_entry(par, f, n.name, n.is_dir, n.key);
            if (n.enter) todo.push_back({n.key, id});
            added++;
        };
        {
            auto l = lock();
            std::vector<u32> gone;
            for (auto& [n, k] : have_dirs) gone.push_back(k);
            x.kill_dirs(std::move(gone));
            for (auto& [n, e] : have)
                if (e & kDelta) x.xflags[e & ~kDelta] |= kDead, x.items--, x.changed = true;
                else x.kill_entry(e);
            for (u32 e : back) x.revive(e);
            for (auto& n : fresh) add(d, n);
        }
        while (!todo.empty() && !stop) {
            if (added > 100'000) return false;
            auto [k, id] = todo.back();
            todo.pop_back();
            fresh.clear();
            list_dir(vols[vi], k, buf, stop, [&](const Child& c) { fresh.push_back({std::wstring(c.name), dir_key(vi, c.frn), c.is_dir, c.enter}); });
            if (fresh.empty()) continue;
            auto l = lock();
            for (auto& n : fresh) add(id, n);
        }
        return true;
    }

    // True if anything searchable changed.
    bool apply(Index& x, const std::set<u64>& keys, bool shared) {
        std::vector<char> buf;
        u32 added = 0;
        bool before = std::exchange(x.changed, false);
        for (u64 k : keys) {
            if (stop) break;
            if (unindexed >> key_root(k) & 1) continue;
            if (!sync_dir(x, k, shared, buf, added)) {
                request_scan(1u << key_root(k), milliseconds(0));
                break;
            }
        }
        bool any = x.changed;
        x.changed |= before;
        return any;
    }

    void request_scan(u32 mask, milliseconds delay) {
        if (!want_scan) scan_due = Clock::now() + delay;
        want_scan |= mask;
    }

    std::wstring overlay_file() const { return dir + L"\\changes.yuppi"; }
    std::wstring base_file(u32 n) const { return dir + L"\\index-" + std::to_wstring(n) + L".yuppi"; }

    // A volume without a position is walked again on the next start.
    static void forget_positions(FileHeader& h, u32 mask) {
        for (u32 i = 0; i < kMaxRoots; i++)
            if (mask >> i & 1) h.vols[i] = {};
    }

    void save_overlay() {
        last_save = Clock::now();
        if (!ix || !ix->map) return;
        FileHeader h{};
        h.roots = roots_key, h.stamp = ix->stamp;
        std::copy(std::begin(pos), std::end(pos), h.vols);
        forget_positions(h, unindexed | want_scan | (scanning ? scan_mask : 0));
        if (save_arrays(static_cast<Overlay&>(*ix), overlay_file(), kOverMagic, h)) ix->changed = false;
    }

    void swap_in(std::shared_ptr<Index> n) {
        items = n->items;
        {
            std::unique_lock lock(ix_m);
            ix.swap(n);
        }
        ready = true;
        if (n && n->map) n->map->unlink = true;  // the old file goes away with its mapping
    }

    void publish(std::unique_ptr<Arrays> a) {
        std::shared_ptr<Index> n;
        FileHeader h{};
        LARGE_INTEGER c;
        QueryPerformanceCounter(&c);
        h.roots = roots_key, h.stamp = hash_bytes(&c, sizeof c, GetTickCount64() ^ GetCurrentProcessId());
        std::copy(std::begin(scan_pos), std::end(scan_pos), h.vols);
        forget_positions(h, (unindexed & ~scan_mask) | want_scan);
        std::wstring file = base_file(++file_no);
        if (save_arrays(*a, file, kBaseMagic, h))
            if (auto m = load_index(file, L"", roots_key)) a.reset(), n = std::move(m);
        if (!n) {  // disk full or folder not writable: keep it in memory
            n = std::make_shared<Index>();
            n->owned = std::move(a);
            n->bind(*n->owned);
            n->derive();
        }
        unindexed &= ~scan_mask;
        apply(*n, log, false);
        log.clear();
        swap_in(std::move(n));
        HeapCompact(GetProcessHeap(), 0);
    }

    bool load() {
        std::vector<u32> found;
        WIN32_FIND_DATAW fd;
        HANDLE f = FindFirstFileW((dir + L"\\index-*.yuppi*").c_str(), &fd);
        if (f != INVALID_HANDLE_VALUE) {
            do found.push_back(u32(wcstoul(fd.cFileName + 6, nullptr, 10)));
            while (FindNextFileW(f, &fd));
            FindClose(f);
        }
        std::sort(found.begin(), found.end(), std::greater<>());
        std::shared_ptr<Index> n;
        for (u32 i : found) {
            file_no = std::max(file_no, i);
            if (!n && (n = load_index(base_file(i), overlay_file(), roots_key))) continue;
            DeleteFileW(base_file(i).c_str());
            DeleteFileW((base_file(i) + L".tmp").c_str());
        }
        if (!n) return false;
        std::copy(std::begin(n->vols), std::end(n->vols), std::begin(pos));
        swap_in(std::move(n));
        return true;
    }

    void index_loop() {
        CreateDirectoryW(dir.c_str(), nullptr);
        open_volumes();
        elevated = process_elevated() && std::any_of(vols.begin(), vols.end(), [](const Volume& v) { return v.whole; });
        bool had = load();
        u32 todo = 0;
        {
            Handle ev(CreateEventW(nullptr, TRUE, FALSE, nullptr));
            for (u32 i = 0; i < vols.size(); i++) {
                USN_JOURNAL_DATA_V0 j{};
                bool on = bool(open_journal(vols[i], ev.h, j));
                bool current = on && had && pos[i].id == j.UsnJournalID && pos[i].usn >= j.FirstUsn && pos[i].usn <= j.NextUsn;
                if (!current) {
                    todo |= 1u << i;
                    if (!had || !pos[i].id) unindexed |= 1u << i;
                    pos[i] = on ? Journal{j.UsnJournalID, j.NextUsn} : Journal{};
                }
                vols[i].pos = pos[i];
            }
        }
        quiet = had;
        if (had) fire();
        for (u32 i = 0; i < vols.size(); i++) watchers.emplace_back(&Impl::watch, this, i);
        for (u32 a, all = u32((1ull << vols.size()) - 1); (a = armed) != all && !stop;) armed.wait(a);
        if (todo) {
            // Solid-state volumes first: they are searchable long before a hard disk is through.
            u32 disks = 0;
            for (u32 i = 0; i < vols.size(); i++) disks |= u32(vols[i].spinning && !elevated) << i;
            u32 now = todo & ~disks ? todo & ~disks : todo;
            if (todo & ~now) request_scan(todo & ~now, milliseconds(0));
            start_scan(now);
        } else
            indexing = false;
        run_loop();

        for (auto& w : watchers) w.join();
        if (scanner.joinable()) scanner.join();
        save_overlay();
    }

    void run_loop() {
        Clock::time_point next_batch{}, next_fire{};
        bool tell = false;
        std::unique_lock lock(q_m);
        while (!stop) {
            auto now = Clock::now();
            auto wake = Clock::time_point::max();
            if (!queue.empty()) wake = std::min(wake, next_batch);
            if (scan_done) wake = now;
            if (want_scan && !scanning) wake = std::min(wake, scan_due);
            if (tell) wake = std::min(wake, next_fire);
            if (wake > now) {
                if (wake == Clock::time_point::max()) q_cv.wait(lock);
                else q_cv.wait_until(lock, wake);
                continue;
            }
            std::vector<Batch> work;
            if (!queue.empty() && next_batch <= now) work.swap(queue);
            bool done = std::exchange(scan_done, false);
            auto arrays = std::move(scanned);
            lock.unlock();

            if (!work.empty()) {
                std::set<u64> keys;
                for (Batch& b : work) {
                    keys.insert(b.keys.begin(), b.keys.end());
                    if (b.pos.id) pos[b.vol] = b.pos;
                    if (b.lost) {
                        auto quiet_until = last_scan + std::chrono::minutes(2);
                        request_scan(1u << b.vol, std::max(milliseconds(2000), std::chrono::duration_cast<milliseconds>(quiet_until - now)));
                    }
                }
                if (scanning) log.insert(keys.begin(), keys.end());
                if (ix && apply(*ix, keys, true)) items = ix->items, tell = true;
                // About 2 % of one core however busy the disk is. Capped, because cost is
                // wall time: on a loaded machine new files would otherwise show up very late.
                auto cost = Clock::now() - now;
                next_batch = Clock::now() + std::clamp<Clock::duration>(cost * 50, milliseconds(700), milliseconds(3000));
                if (ix && ix->changed && Clock::now() - last_save > std::chrono::minutes(15)) save_overlay();
            }
            if (done) {
                scanning = false;
                if (arrays) publish(std::move(arrays)), tell = true;
                if (scan_mask) last_scan = Clock::now();
                if (!want_scan) quiet = true;
                indexing = want_scan != 0;
            }
            if (!scanning && !stop) {
                if (want_scan && scan_due <= Clock::now()) start_scan(std::exchange(want_scan, 0));
                else if (!want_scan && ix && ix->xcount() > compact_at) start_scan(0);
            }
            if (tell && Clock::now() >= next_fire) fire(), tell = false, next_fire = Clock::now() + milliseconds(300);
            lock.lock();
        }
    }

    void fire() {
        if (on_change && !stop) on_change();
    }
};

Engine::Engine(std::wstring data_dir) : impl_(std::make_unique<Impl>(std::move(data_dir))) {}
Engine::~Engine() = default;

void Engine::start(std::function<void()> on_change) {
    if (impl_->indexer.joinable()) return;
    impl_->on_change = std::move(on_change);
    impl_->indexing = true;
    impl_->indexer = std::thread([p = impl_.get()] { p->index_loop(); });
}

Result Engine::search(std::wstring_view query, size_t limit) { return impl_->search(query, limit); }

Status Engine::status() const { return {impl_->items, impl_->ready, impl_->indexing, impl_->elevated}; }

} // namespace yuppi
