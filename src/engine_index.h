// Internal to engine.cpp: the index, its builder and its file format.
//
// Names are deduplicated and grouped into buckets of equal byte length, stored
// at a fixed stride, so a hit position maps to a name by division and there is
// no offset table. Entries (files and folders) are grouped by name and hold only
// a parent directory id and one flag byte. A search scans each distinct name
// once, however many files share it.
//
// The base is a read-only mapping of the index file: shared, reclaimable pages
// that cost no private memory. Live changes sit in a small private overlay.
#pragma once
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace yuppi {

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;

constexpr u32 kNone = 0xFFFFFFFF;
constexpr u32 kDelta = 0x80000000;  // the reference points into the overlay
constexpr size_t kPad = 64;         // SIMD loads may run past the last name
constexpr u32 kMaxRoots = 32;

// Entry flags. The low six bits are a static rank, see entry_rank().
constexpr u8 kDead = 0x80, kDir = 0x40, kRankMask = 0x3F;
constexpr int kRankBase = 40, kRankStep = 15, kRankMaxBonus = 150;

// Directory class, inherited by everything below. The low nibble is the depth.
constexpr u8 kNoise = 0x80, kProfile = 0x40, kAppData = 0x20 /* or a dot folder */, kWindows = 0x10, kDepth = 0x0F;

// ---------------------------------------------------------------- text

// A name in search form. `bits` marks bytes whose original had bit 0x20 flipped,
// which restores the case of ASCII, Latin-1 and most Greek and Cyrillic letters.
// Names that cannot be restored that way carry their original UTF-8 in `orig`.
struct Folded {
    std::string f, bits, orig;
};

inline const wchar_t* lower_table() {
    static const std::vector<wchar_t> t = [] {
        std::vector<wchar_t> v(65536);
        for (u32 i = 0; i < 65536; i++) {
            wchar_t c = wchar_t(i);
            v[i] = c;
            if (i && (i < 0xD800 || i > 0xDFFF))
                LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, &c, 1, &v[i], 1, nullptr, nullptr, 0);
        }
        return v;
    }();
    return t.data();
}

// Lone surrogates are legal in NTFS names, so they are encoded like any other unit.
inline u32 decode16(std::wstring_view s, size_t& i) {
    u32 c = s[i++];
    if (c >= 0xD800 && c < 0xDC00 && i < s.size() && s[i] >= 0xDC00 && s[i] < 0xE000)
        c = 0x10000 + ((c - 0xD800) << 10) + (s[i++] - 0xDC00);
    return c;
}

inline u32 encode8(u32 c, char* o) {
    if (c < 0x80) return o[0] = char(c), 1;
    if (c < 0x800) return o[0] = char(0xC0 | c >> 6), o[1] = char(0x80 | (c & 63)), 2;
    if (c < 0x10000)
        return o[0] = char(0xE0 | c >> 12), o[1] = char(0x80 | (c >> 6 & 63)), o[2] = char(0x80 | (c & 63)), 3;
    return o[0] = char(0xF0 | c >> 18), o[1] = char(0x80 | (c >> 12 & 63)), o[2] = char(0x80 | (c >> 6 & 63)),
           o[3] = char(0x80 | (c & 63)), 4;
}

inline std::string utf8(std::wstring_view s) {
    std::string r;
    char b[4];
    for (size_t i = 0; i < s.size();) {
        u32 n = encode8(decode16(s, i), b);
        r.append(b, n);
    }
    return r;
}

inline std::wstring utf16(std::string_view s) {
    std::wstring r;
    r.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        u8 b = u8(s[i++]);
        u32 c = b, more = b < 0xC0 ? 0 : b < 0xE0 ? 1 : b < 0xF0 ? 2 : 3;
        if (more) c = b & (0x3F >> more);
        for (; more && i < s.size(); more--) c = c << 6 | (u8(s[i++]) & 63);
        if (c >= 0x10000) {
            c -= 0x10000;
            r += wchar_t(0xD800 | (c >> 10 & 0x3FF)), r += wchar_t(0xDC00 | (c & 0x3FF));
        } else
            r += wchar_t(c);
    }
    return r;
}

inline void fold(std::wstring_view s, Folded& out) {
    static const wchar_t* lower = lower_table();
    out.f.clear(), out.orig.clear(), out.bits.assign((s.size() * 3 + 7) / 8, 0);
    bool exotic = false;
    wchar_t composed[1024];
    for (wchar_t c : s)
        if (c >= 0x300 && c < 0x370) {  // decomposed umlauts (macOS) must match typed ones
            int n = s.size() < 512 ? NormalizeString(NormalizationC, s.data(), int(s.size()), composed, 1024) : 0;
            if (n > 0) {
                out.orig = utf8(s);
                s = {composed, size_t(n)};
                out.bits.assign((s.size() * 3 + 7) / 8, 0);
            }
            break;
        }
    auto mark = [&](size_t i) { out.bits[i >> 3] |= char(1 << (i & 7)); };
    for (size_t i = 0; i < s.size();) {
        size_t at = out.f.size();
        u32 c = s[i];
        if (c < 0x80) {
            i++;
            bool up = c - 'A' < 26u;
            if (up) mark(at);
            out.f += char(up ? c | 0x20 : c);
            continue;
        }
        c = decode16(s, i);
        u32 l = c < 0x10000 ? u32(lower[c]) : c;
        char a[4], b[4];
        u32 na = encode8(c, a), nb = encode8(l, b);
        out.f.append(b, nb);
        if (na != nb) exotic = true;
        else
            for (u32 k = 0; k < na; k++) {
                u8 d = u8(a[k] ^ b[k]);
                if (d == 0x20) mark(at + k);
                else if (d) exotic = true;
            }
    }
    if (exotic && out.orig.empty()) out.orig = utf8(s);
    out.bits.resize((out.f.size() + 7) / 8);
}

inline u64 hash_bytes(const void* data, size_t n, u64 seed) {
    const u8* p = static_cast<const u8*>(data);
    constexpr u64 K = 0x9E3779B97F4A7C15ull;
    u64 a[4] = {seed ^ K, seed + K, ~seed, seed * K + 1}, w[4], h = n;
    auto mix = [&] {
        for (int i = 0; i < 4; i++) a[i] = _rotl64(a[i] ^ w[i], 29) * K;
    };
    for (; n >= 32; n -= 32, p += 32) memcpy(w, p, 32), mix();
    memset(w, 0, 32), memcpy(w, p, n), mix();
    for (u64 x : a) h = (h ^ x ^ x >> 32) * K;
    return h ^ h >> 29;
}

// ---------------------------------------------------------------- data

template <class T> struct View {
    const T* p = nullptr;
    size_t n = 0;
    const T& operator[](size_t i) const { return p[i]; }
    const T* data() const { return p; }
    const T* begin() const { return p; }
    const T* end() const { return p + n; }
    size_t size() const { return n; }
};
template <class T> using Vec = std::vector<T>;

struct Bucket {
    u32 len, count, first_name, off;
};

template <template <class> class V> struct BaseT {
    V<Bucket> buckets;
    V<char> blob;             // folded names, each followed by one 0 byte
    V<u8> cased;              // one bit per blob byte, see Folded::bits
    V<u32> first;             // name -> first entry, size names+1
    V<u32> exo_name, exo_off; // names with a separately stored original
    V<char> exo;
    V<u32> parent;            // entry -> directory id, ascending within a name
    V<u8> flags;
    // Directories. Id 0 is a virtual root, 1..n are the volumes; a parent's id
    // is always smaller than its children's.
    V<u32> dparent, dname;
    V<u8> dcls;
    V<u64> dkey;              // see dir_key()
    V<u32> dsort;             // ids 1.. ordered by dkey
    V<u32> kfirst, kids;      // children: an entry, or a directory id | kDelta

    static constexpr u32 kArrays = 16;
    template <class F> void each(F&& f) {
        f(buckets), f(blob), f(cased), f(first), f(exo_name), f(exo_off), f(exo), f(parent), f(flags);
        f(dparent), f(dname), f(dcls), f(dkey), f(dsort), f(kfirst), f(kids);
    }
};
using Arrays = BaseT<Vec>;

// NTFS record numbers use far less than 40 bits, the volume fits in between.
inline u64 dir_key(u32 root, u64 frn) { return frn | u64(root + 1) << 40; }
inline u64 key_frn(u64 key) { return key & ~(0xFFull << 40); }
inline u32 key_root(u64 key) { return u32(key >> 40 & 0xFF) - 1; }

struct Overlay {
    Vec<u64> dead, ddead, dirty;  // bits: entry gone, directory gone, name has gone entries
    // Added entries. xdir is the directory id or kNone.
    Vec<u32> xoff{0}, xooff{0}, xparent, xdir;
    Vec<u8> xflags;
    Vec<char> xblob, xorig;
    // Added directories, ids continue after the base.
    Vec<u32> yparent, yname;
    Vec<u8> ycls;
    Vec<u64> ykey;

    static constexpr u32 kArrays = 13;
    template <class F> void each(F&& f) {
        f(dead), f(ddead), f(xoff), f(xooff), f(xparent), f(xdir), f(xflags), f(xblob), f(xorig);
        f(yparent), f(yname), f(ycls), f(ykey);
    }
};

inline bool bit(const Vec<u64>& v, u32 i) { return v[i >> 6] >> (i & 63) & 1; }
inline void set_bit(Vec<u64>& v, u32 i) { v[i >> 6] |= 1ull << (i & 63); }

struct Name {
    const char* p;
    u32 len;
    std::string_view view() const { return {p, len}; }
};

// Position in a volume's change journal up to which the index is current.
struct Journal {
    u64 id = 0;
    int64_t usn = 0;
};

struct Mapping {
    HANDLE file = INVALID_HANDLE_VALUE;
    const char* p = nullptr;
    size_t size = 0;
    std::wstring path;
    bool unlink = false;  // delete the file once it is no longer mapped
    ~Mapping() {
        if (p) UnmapViewOfFile(p);
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        if (unlink) DeleteFileW(path.c_str());
    }
};

struct Index : BaseT<View>, Overlay {
    std::unique_ptr<Mapping> map;   // owner of the base arrays: a file ...
    std::unique_ptr<Arrays> owned;  // ... or, if none could be written, the heap
    u64 stamp = 0;
    Journal vols[kMaxRoots];

    struct Chunk {
        u32 bucket, begin, end;  // name range
    };
    Vec<Chunk> chunks;
    u32 freq[256] = {};     // sampled byte frequency, picks the rarest needle bytes
    u64 generation = 0;
    u64 items = 0;
    bool changed = false;   // the overlay differs from what is on disk
    std::unordered_map<u64, u32> ykeys;

    u32 names() const { return u32(first.size() - 1); }
    u32 entries() const { return u32(parent.size()); }
    u32 xcount() const { return u32(xparent.size()); }
    u32 base_dirs() const { return u32(dparent.size()); }
    u32 dirs() const { return u32(dparent.size() + yparent.size()); }

    void bind(Arrays& a) {
        View<char>* dst[Arrays::kArrays];
        u32 i = 0;
        BaseT<View>::each([&](auto& v) { dst[i++] = reinterpret_cast<View<char>*>(&v); });
        i = 0;
        a.each([&](auto& v) {
            auto* d = reinterpret_cast<View<std::remove_reference_t<decltype(v[0])>>*>(dst[i++]);
            d->p = v.data(), d->n = v.size();
        });
    }

    const Bucket& bucket_of(u32 n) const {
        size_t lo = 0, hi = buckets.size();
        while (hi - lo > 1) {
            size_t mid = (lo + hi) / 2;
            (buckets[mid].first_name <= n ? lo : hi) = mid;
        }
        return buckets[lo];
    }
    Name name(u32 ref) const {
        if (ref & kDelta) {
            ref &= ~kDelta;
            return {xblob.data() + xoff[ref], xoff[ref + 1] - xoff[ref]};
        }
        const Bucket& b = bucket_of(ref);
        return {blob.data() + b.off + size_t(ref - b.first_name) * (b.len + 1), b.len};
    }
    std::string original(u32 ref) const {  // UTF-8, as on disk
        if (ref & kDelta) {
            ref &= ~kDelta;
            return std::string(xorig.data() + xooff[ref], xooff[ref + 1] - xooff[ref]);
        }
        auto it = std::lower_bound(exo_name.begin(), exo_name.end(), ref);
        if (it != exo_name.end() && *it == ref) {
            size_t i = it - exo_name.begin();
            return std::string(exo.data() + exo_off[i], exo_off[i + 1] - exo_off[i]);
        }
        Name n = name(ref);
        std::string s(n.p, n.len);
        size_t at = n.p - blob.data();
        for (u32 i = 0; i < n.len; i++)
            if (cased[(at + i) >> 3] >> ((at + i) & 7) & 1) s[i] ^= 0x20;
        return s;
    }
    u32 name_of_entry(u32 e) const {
        return u32(std::upper_bound(first.begin(), first.end(), e) - first.begin()) - 1;
    }
    u32 entry_of_dir(u32 d) const {  // base directories only
        auto a = parent.begin() + first[dname[d]], z = parent.begin() + first[dname[d] + 1];
        auto it = std::lower_bound(a, z, dparent[d]);
        while (it != z && *it == dparent[d] && !(flags[it - parent.begin()] & kDir)) ++it;
        return it != z && *it == dparent[d] ? u32(it - parent.begin()) : kNone;
    }
    u32 live(u32 n) const {
        u32 a = first[n], z = first[n + 1], c = z - a;
        if (bit(dirty, n))
            for (; a < z; a++) c -= bit(dead, a);
        return c;
    }

    u32 dir_parent(u32 d) const { return d < base_dirs() ? dparent[d] : yparent[d - base_dirs()]; }
    u32 dir_name(u32 d) const { return d < base_dirs() ? dname[d] : yname[d - base_dirs()]; }
    u8 dir_class(u32 d) const { return d < base_dirs() ? dcls[d] : ycls[d - base_dirs()]; }
    u64 key_of(u32 d) const { return d < base_dirs() ? dkey[d] : ykey[d - base_dirs()]; }

    template <class F> void path_down(u32 d, F&& f) const {
        u32 chain[512], n = 0;
        for (; d && n < 512; d = dir_parent(d)) chain[n++] = d;
        while (n) f(chain[--n]);
    }
    std::wstring dir_path(u32 d) const {  // no trailing backslash
        std::wstring r;
        path_down(d, [&](u32 x) {
            if (!r.empty()) r += L'\\';
            r += utf16(original(dir_name(x)));
        });
        return r;
    }

    u32 find_dir(u64 key) const {  // living directory or kNone
        if (auto it = ykeys.find(key); it != ykeys.end() && !bit(ddead, it->second)) return it->second;
        auto it = std::lower_bound(dsort.begin(), dsort.end(), key, [&](u32 d, u64 k) { return dkey[d] < k; });
        return it != dsort.end() && dkey[*it] == key && !bit(ddead, *it) ? *it : kNone;
    }

    void derive();
    bool valid() const;

    // Mutations, indexer thread only. Those that touch what searches read are
    // called with the exclusive lock held.
    u32 add_entry(u32 par, const Folded& f, std::wstring_view nm, bool is_dir, u64 key);
    void revive(u32 e) {
        dead[e >> 6] &= ~(1ull << (e & 63));
        items++, changed = true;
    }
    void kill_entry(u32 e) {
        if (bit(dead, e)) return;
        set_bit(dead, e), set_bit(dirty, name_of_entry(e));
        items--, changed = true;
    }
    void kill_dirs(Vec<u32> stack);  // with everything below
};

// ---------------------------------------------------------------- ranking input

inline bool one_of(std::string_view s, std::initializer_list<std::string_view> list) {
    return std::find(list.begin(), list.end(), s) != list.end();
}

inline u8 classify(u8 par, std::string_view n) {
    u8 c = u8((par & 0xF0) | std::min(15, (par & kDepth) + 1));
    if (n.starts_with('.') || ((c & kProfile) && n == "appdata")) c |= kAppData;
    if (one_of(n, {"node_modules", "$recycle.bin", "system volume information", "winsxs", ".git", ".svn", ".hg",
                   "__pycache__", ".cache", ".pnpm-store", ".npm", "cache", "caches", "site-packages", ".venv", "venv"}) ||
        ((c & kWindows) && one_of(n, {"servicing", "assembly", "installer", "softwaredistribution", "prefetch"})) ||
        ((c & kAppData) && (n == "temp" || n.find("cache") != n.npos)))
        c |= kNoise;
    return c;
}

inline u8 entry_rank(u8 cls, std::string_view n, bool is_dir) {
    int r = kRankBase - std::min(10, cls & kDepth) / 2;
    if (is_dir) r += 2;
    else if (n.ends_with(".exe") || n.ends_with(".lnk")) r += 8;
    if (cls & kProfile) r += 2;
    if (cls & kWindows) r -= 4;
    if (cls & kAppData) r -= 3;
    if (cls & kNoise) r -= 36;  // an exact name here loses to a word match elsewhere
    return u8(std::max(0, r));
}

// ---------------------------------------------------------------- index

inline void Index::derive() {
    static std::atomic<u64> gen{0};
    generation = ++gen;
    chunks.clear();
    for (u32 b = 0; b < buckets.size(); b++) {
        const Bucket& k = buckets[b];
        u32 step = std::max(1u, (96u << 10) / (k.len + 1));
        for (u32 i = 0; i < k.count; i += std::min(step, k.count - i))
            chunks.push_back({b, k.first_name + i, k.first_name + i + std::min(step, k.count - i)});
    }
    std::fill(std::begin(freq), std::end(freq), 0);
    for (size_t i = 0; i < blob.size(); i += 509) freq[u8(blob[i])]++;
    if (xblob.empty()) xblob.assign(kPad, 0);
    dead.resize(entries() / 64 + 1), ddead.resize(dirs() / 64 + 1);
    dirty.assign(names() / 64 + 1, 0);
    items = entries();
    for (u32 w = 0; w < dead.size(); w++)
        for (u64 m = dead[w]; m; m &= m - 1) {
            unsigned long i;
            _BitScanForward64(&i, m);
            if (w * 64 + i < entries()) items--, set_bit(dirty, name_of_entry(w * 64 + i));
        }
    for (u8 f : xflags) items += !(f & kDead);
    ykeys.clear();
    for (u32 i = 0; i < yparent.size(); i++)
        if (!bit(ddead, base_dirs() + i)) ykeys[ykey[i]] = base_dirs() + i;
}

// Every value that is later used as an offset or index is checked here, so even
// a file that passes the checksum cannot cause an out-of-range access.
inline bool Index::valid() const {
    size_t N = parent.size(), D = dparent.size(), X = xparent.size(), Y = yparent.size();
    if (!first.size() || !D || N >= kDelta || X >= kDelta || D + Y >= kDelta) return false;
    size_t U = first.size() - 1, off = 0, cnt = 0;
    if (U >= kDelta) return false;
    u32 prev = 0;
    for (const Bucket& b : buckets) {
        if (b.len <= prev || b.len > 0xFFFF || !b.count || b.off != off || b.first_name != cnt) return false;
        prev = b.len, off += size_t(b.count) * (size_t(b.len) + 1), cnt += b.count;
        if (off + kPad > blob.size()) return false;
        for (size_t i = b.off + b.len; i < off; i += b.len + 1)
            if (blob[i]) return false;
    }
    if (cnt != U || blob.size() != off + kPad || cased.size() != blob.size() / 8 + 1) return false;
    if (first[0] || first[U] != N || flags.size() != N) return false;
    for (size_t i = 0; i < U; i++)
        if (first[i] > first[i + 1]) return false;
    for (u32 p : parent)
        if (p >= D) return false;
    if (dname.size() != D || dcls.size() != D || dkey.size() != D || dsort.size() != D - 1 || kfirst.size() != D + 1) return false;
    for (size_t d = 1; d < D; d++)
        if (dparent[d] >= d || dname[d] >= U || key_root(dkey[d]) >= kMaxRoots) return false;
    for (u32 d : dsort)
        if (d >= D) return false;
    if (kfirst[0] || kfirst[D] != kids.size()) return false;
    for (size_t d = 0; d < D; d++)
        if (kfirst[d] > kfirst[d + 1]) return false;
        else
            for (u32 i = kfirst[d]; i < std::min<size_t>(kfirst[d + 1], kids.size()); i++)
                if (kids[i] & kDelta ? (kids[i] & ~kDelta) >= D || (kids[i] & ~kDelta) <= d : kids[i] >= N) return false;
    if (exo_off.size() != exo_name.size() + 1 || exo_off[0] || exo_off[exo_name.size()] != exo.size()) return false;
    for (size_t i = 0; i < exo_name.size(); i++)
        if (exo_off[i] > exo_off[i + 1]) return false;
    // Overlay
    if (xoff.size() != X + 1 || xooff.size() != X + 1 || xflags.size() != X || xdir.size() != X || xoff[0] || xooff[0]) return false;
    for (size_t i = 0; i < X; i++)
        if (xoff[i] >= xoff[i + 1] || xooff[i] > xooff[i + 1] || xparent[i] >= D + Y || (xdir[i] != kNone && xdir[i] >= D + Y)) return false;
    if (xblob.size() != size_t(xoff[X]) + kPad || xooff[X] != xorig.size()) return false;
    if (yname.size() != Y || ycls.size() != Y || ykey.size() != Y) return false;
    for (size_t i = 0; i < Y; i++)
        if (yparent[i] >= D + i || !(yname[i] & kDelta) || (yname[i] & ~kDelta) >= X || key_root(ykey[i]) >= kMaxRoots) return false;
    return dead.size() == N / 64 + 1 && ddead.size() == (D + Y) / 64 + 1;
}

inline u32 Index::add_entry(u32 par, const Folded& f, std::wstring_view nm, bool is_dir, u64 key) {
    u32 i = xcount(), d = kNone;
    xblob.resize(xblob.size() - kPad);
    xblob.insert(xblob.end(), f.f.begin(), f.f.end());
    xoff.push_back(u32(xblob.size()));
    xblob.resize(xblob.size() + kPad);
    std::string o = f.orig.empty() ? utf8(nm) : f.orig;
    xorig.insert(xorig.end(), o.begin(), o.end());
    xooff.push_back(u32(xorig.size()));
    xparent.push_back(par);
    xflags.push_back(u8((is_dir ? kDir : 0) | entry_rank(dir_class(par), f.f, is_dir)));
    if (is_dir) {
        d = dirs();
        yparent.push_back(par), yname.push_back(i | kDelta), ykey.push_back(key);
        ycls.push_back(classify(dir_class(par), f.f));
        if (d / 64 >= ddead.size()) ddead.push_back(0);
        ykeys[key] = d;
    }
    xdir.push_back(d);
    items++, changed = true;
    return d;
}

inline void Index::kill_dirs(Vec<u32> stack) {
    if (stack.empty()) return;
    while (!stack.empty()) {
        u32 d = stack.back();
        stack.pop_back();
        if (bit(ddead, d)) continue;
        set_bit(ddead, d);
        if (d < base_dirs()) {
            if (u32 e = entry_of_dir(d); e != kNone) kill_entry(e);
            for (u32 i = kfirst[d]; i < kfirst[d + 1]; i++)
                if (kids[i] & kDelta) stack.push_back(kids[i] & ~kDelta);
                else kill_entry(kids[i]);
        }
    }
    // Overlay parents precede their children, one ascending pass is enough.
    for (u32 i = 0; i < xcount(); i++) {
        if (xdir[i] != kNone && bit(ddead, xparent[i])) set_bit(ddead, xdir[i]);
        if (!(xflags[i] & kDead) && (bit(ddead, xparent[i]) || (xdir[i] != kNone && bit(ddead, xdir[i]))))
            xflags[i] |= kDead, items--, changed = true;
    }
}

// ---------------------------------------------------------------- file format

struct FileHeader {
    char magic[8];
    u32 version, arrays;
    u64 roots;  // hash of the indexed roots
    u64 stamp;  // unique per base; an overlay carries the stamp of its base
    Journal vols[kMaxRoots];
    u64 counts[24];
    u64 body_hash, head_hash;
};
constexpr u32 kFormat = 1;
constexpr char kBaseMagic[8] = {'Y', 'U', 'P', 'I', 'b', 'a', 's', 'e'}, kOverMagic[8] = {'Y', 'U', 'P', 'I', 'o', 'v', 'e', 'r'};
constexpr size_t pad8(size_t n) { return (n + 7) & ~size_t(7); }

// Writes to a temporary name first, so a crash never leaves a half-written index.
template <class A> bool save_arrays(A& a, const std::wstring& path, const char* magic, FileHeader h) {
    std::wstring tmp = path + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    auto write = [&](const void* p, size_t n) {
        for (const char* c = static_cast<const char*>(p); ok && n;) {
            DWORD k = DWORD(std::min<size_t>(n, 8 << 20)), w = 0;
            ok = WriteFile(f, c, k, &w, nullptr) && w == k;
            c += k, n -= k;
        }
    };
    memcpy(h.magic, magic, 8);
    h.version = kFormat, h.arrays = A::kArrays, h.body_hash = 0;
    memset(h.counts, 0, sizeof h.counts);
    write(&h, sizeof h);
    u32 i = 0;
    a.each([&](auto& v) {
        size_t n = v.size() * sizeof v[0];
        h.counts[i++] = v.size();
        h.body_hash = hash_bytes(v.data(), n, h.body_hash);
        write(v.data(), n);
        write("\0\0\0\0\0\0\0", pad8(n) - n);
    });
    h.head_hash = hash_bytes(&h, offsetof(FileHeader, head_hash), 0);
    LARGE_INTEGER zero = {};
    ok = ok && SetFilePointerEx(f, zero, nullptr, FILE_BEGIN);
    write(&h, sizeof h);
    CloseHandle(f);
    ok = ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
    if (!ok) DeleteFileW(tmp.c_str());
    return ok;
}

// Maps a file and hands out its arrays, or returns null if anything is off.
// The handle stays open without write sharing, so the content cannot change later.
template <class A, class Take>
std::unique_ptr<Mapping> load_arrays(const std::wstring& path, const char* magic, u64 roots, FileHeader& h, Take&& take) {
    auto m = std::make_unique<Mapping>();
    m->path = path;
    m->file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    LARGE_INTEGER size;
    if (m->file == INVALID_HANDLE_VALUE || !GetFileSizeEx(m->file, &size) || size.QuadPart < LONGLONG(sizeof h)) return nullptr;
    HANDLE s = CreateFileMappingW(m->file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!s) return nullptr;
    m->p = static_cast<const char*>(MapViewOfFile(s, FILE_MAP_READ, 0, 0, 0));
    m->size = size_t(size.QuadPart);
    CloseHandle(s);
    if (!m->p) return nullptr;
    memcpy(&h, m->p, sizeof h);
    if (memcmp(h.magic, magic, 8) || h.version != kFormat || h.arrays != A::kArrays || h.roots != roots ||
        h.head_hash != hash_bytes(&h, offsetof(FileHeader, head_hash), 0))
        return nullptr;
    WIN32_MEMORY_RANGE_ENTRY all{const_cast<char*>(m->p), m->size};
    PrefetchVirtualMemory(GetCurrentProcess(), 1, &all, 0);
    size_t at = sizeof h;
    u64 sum = 0;
    u32 i = 0;
    bool ok = true;
    take([&](auto elem) {
        using T = decltype(elem);
        u64 c = h.counts[i++];
        if (!ok || c > (m->size - at) / sizeof(T) || pad8(c * sizeof(T)) > m->size - at) return ok = false, View<T>{};
        View<T> v{reinterpret_cast<const T*>(m->p + at), size_t(c)};
        sum = hash_bytes(v.p, v.n * sizeof(T), sum);
        at += pad8(v.n * sizeof(T));
        return v;
    });
    return ok && at == m->size && sum == h.body_hash ? std::move(m) : nullptr;
}

inline std::unique_ptr<Index> load_index(const std::wstring& base, const std::wstring& over, u64 roots) {
    auto ix = std::make_unique<Index>();
    FileHeader h;
    ix->map = load_arrays<BaseT<View>>(base, kBaseMagic, roots, h, [&](auto&& get) {
        ix->BaseT<View>::each([&](auto& v) { v = get(std::remove_cvref_t<decltype(v[0])>()); });
    });
    if (!ix->map) return nullptr;
    ix->stamp = h.stamp;
    memcpy(ix->vols, h.vols, sizeof h.vols);
    size_t N = ix->parent.size(), D = ix->dparent.size();
    if (!over.empty()) {
        FileHeader o;
        auto m = load_arrays<Overlay>(over, kOverMagic, roots, o, [&](auto&& get) {
            ix->Overlay::each([&](auto& v) {
                auto w = get(std::remove_cvref_t<decltype(v[0])>());
                v.assign(w.begin(), w.end());
            });
        });
        // A bad or foreign overlay costs nothing but a longer journal catch-up.
        if (m && o.stamp == h.stamp && ix->valid()) {
            memcpy(ix->vols, o.vols, sizeof o.vols);
            ix->derive();
            return ix;
        }
        static_cast<Overlay&>(*ix) = Overlay();
    }
    ix->xblob.assign(kPad, 0);
    ix->dead.assign(N / 64 + 1, 0), ix->ddead.assign(D / 64 + 1, 0);
    if (!ix->valid()) return nullptr;
    ix->derive();
    return ix;
}

// ---------------------------------------------------------------- builder

// Unlike `v = {}` this really gives the memory back.
template <class T> void release(Vec<T>& v) { Vec<T>().swap(v); }

// Collects entries from many threads and turns them into base arrays.
class Builder {
public:
    struct Ent {
        u32 parent, name;
    };
    struct Dir {
        u32 id, parent, name;
        u64 key;
    };
    struct Part {  // one per thread
        Vec<Ent> files;
        Vec<Dir> dirs;
    };

    Part& part() {
        std::lock_guard lock(m_);
        parts_.push_back(std::make_unique<Part>());
        return *parts_.back();
    }
    u32 next_dir_id() { return dir_ids_++; }
    u32 intern(const Folded& f);
    // Null when stop became true. special: keys of the profile and Windows folders.
    std::unique_ptr<Arrays> finish(const std::atomic<bool>& stop, u64 profile, u64 windows);

private:
    static constexpr u32 kShards = 16;
    struct Shard {
        std::mutex m;
        Vec<std::unique_ptr<char[]>> arenas;
        size_t used = 0, cap = 0;
        Vec<const char*> recs;  // u16 len, u16 orig_len, folded, bits, orig
        Vec<u32> hashes, table;
    };
    Shard shards_[kShards];
    std::mutex m_;
    Vec<std::unique_ptr<Part>> parts_;
    std::atomic<u32> dir_ids_{1};
};

inline u16 rec_u16(const char* r, int i) {
    u16 v;
    memcpy(&v, r + i * 2, 2);
    return v;
}

inline u32 Builder::intern(const Folded& f) {
    thread_local std::string r;
    u16 len[2] = {u16(f.f.size()), u16(f.orig.size())};
    r.assign(reinterpret_cast<const char*>(len), 4).append(f.f).append(f.bits).append(f.orig);
    u64 h = hash_bytes(r.data(), r.size(), 0);
    u32 h32 = u32(h >> 8), sh = h % kShards;
    Shard& s = shards_[sh];
    std::lock_guard lock(s.m);
    if (s.recs.size() * 2 >= s.table.size()) {
        s.table.assign(std::max<size_t>(1024, s.table.size() * 2), 0);
        size_t mask = s.table.size() - 1;
        for (u32 i = 0; i < s.recs.size(); i++) {
            size_t k = s.hashes[i] & mask;
            while (s.table[k]) k = (k + 1) & mask;
            s.table[k] = i + 1;
        }
    }
    size_t mask = s.table.size() - 1, k = h32 & mask;
    for (; s.table[k]; k = (k + 1) & mask) {
        u32 i = s.table[k] - 1;
        const char* q = s.recs[i];
        if (s.hashes[i] == h32 && !memcmp(q, r.data(), 4) && !memcmp(q, r.data(), r.size())) return i * kShards + sh;
    }
    if (s.used + r.size() > s.cap) {
        s.cap = std::max<size_t>(1 << 20, r.size());
        s.arenas.push_back(std::make_unique_for_overwrite<char[]>(s.cap));
        s.used = 0;
    }
    char* at = s.arenas.back().get() + s.used;
    memcpy(at, r.data(), r.size());
    s.used += r.size();
    s.recs.push_back(at), s.hashes.push_back(h32);
    s.table[k] = u32(s.recs.size());
    return u32(s.recs.size() - 1) * kShards + sh;
}

inline std::unique_ptr<Arrays> Builder::finish(const std::atomic<bool>& stop, u64 profile, u64 windows) {
    auto out = std::make_unique<Arrays>();
    Arrays& a = *out;
    u32 base[kShards + 1] = {};
    for (u32 s = 0; s < kShards; s++) {
        base[s + 1] = base[s] + u32(shards_[s].recs.size());
        release(shards_[s].table), release(shards_[s].hashes);
    }
    u32 U = base[kShards], cnt = 0;
    size_t off = 0;
    Vec<u32> pos(65536), newid(U);
    for (Shard& s : shards_)
        for (const char* r : s.recs) pos[rec_u16(r, 0)]++;
    for (u32 l = 1; l < 65536; l++)
        if (u32 c = pos[l]) {
            if (off + size_t(c) * (l + 1) > 0xF0000000ull) return nullptr;
            a.buckets.push_back({l, c, cnt, u32(off)});
            pos[l] = u32(a.buckets.size() - 1);
            off += size_t(c) * (l + 1), cnt += c;
        }
    Vec<u32> fill(a.buckets.size());
    a.blob.assign(off + kPad, 0), a.cased.assign(a.blob.size() / 8 + 1, 0);
    struct Exo {
        u32 name;
        const char* p;
        u32 n;
    };
    Vec<Exo> exo;
    for (u32 s = 0; s < kShards; s++) {
        if (stop) return nullptr;
        for (u32 i = 0; i < shards_[s].recs.size(); i++) {
            const char* r = shards_[s].recs[i];
            u32 bi = pos[rec_u16(r, 0)], k = fill[bi]++;
            const Bucket& b = a.buckets[bi];
            size_t at = b.off + size_t(k) * (b.len + 1);
            newid[base[s] + i] = b.first_name + k;
            memcpy(&a.blob[at], r + 4, b.len);
            const char* bits = r + 4 + b.len;
            for (u32 j = 0; j < b.len; j++)
                if (bits[j >> 3] >> (j & 7) & 1) a.cased[(at + j) >> 3] |= u8(1 << ((at + j) & 7));
            if (u16 o = rec_u16(r, 1)) exo.push_back({b.first_name + k, bits + (b.len + 7) / 8, o});
        }
    }
    std::sort(exo.begin(), exo.end(), [](const Exo& x, const Exo& y) { return x.name < y.name; });
    a.exo_off.push_back(0);
    for (const Exo& e : exo) {
        a.exo_name.push_back(e.name);
        a.exo.insert(a.exo.end(), e.p, e.p + e.n);
        a.exo_off.push_back(u32(a.exo.size()));
    }
    release(exo);
    for (Shard& s : shards_) release(s.arenas), release(s.recs);
    auto name_id = [&](u32 ref) { return newid[base[ref % kShards] + ref / kShards]; };

    // Directories
    u32 D = dir_ids_;
    a.dparent.assign(D, 0), a.dname.assign(D, 0), a.dcls.assign(D, 0), a.dkey.assign(D, dir_key(0, 0));
    for (auto& p : parts_) {
        for (Dir& d : p->dirs) a.dparent[d.id] = d.parent, a.dname[d.id] = name_id(d.name), a.dkey[d.id] = d.key;
        release(p->dirs);
    }
    a.dsort.resize(D - 1);
    for (u32 d = 1; d < D; d++) a.dsort[d - 1] = d;
    std::sort(a.dsort.begin(), a.dsort.end(), [&](u32 x, u32 y) { return a.dkey[x] < a.dkey[y]; });
    if (stop) return nullptr;
    Index ix;
    ix.bind(a);
    for (u32 d = 1; d < D; d++) {
        a.dcls[d] = classify(a.dcls[a.dparent[d]], ix.name(a.dname[d]).view());
        if (a.dkey[d] == profile) a.dcls[d] |= kProfile;
        if (a.dkey[d] == windows) a.dcls[d] |= kWindows;
    }

    // Entries, grouped by name. Filling in ascending parent order leaves every
    // group sorted by parent, so sort by parent first; that order also is `kids`.
    a.kfirst.assign(size_t(D) + 1, 0);
    a.first.assign(size_t(U) + 1, 0);
    size_t N = D - 1;
    for (u32 d = 1; d < D; d++) a.kfirst[a.dparent[d] + 1]++, a.first[a.dname[d] + 1]++;
    for (auto& p : parts_) {
        N += p->files.size();
        for (Ent& e : p->files) e.name = name_id(e.name), a.kfirst[e.parent + 1]++, a.first[e.name + 1]++;
    }
    release(newid);
    for (u32 d = 0; d < D; d++) a.kfirst[d + 1] += a.kfirst[d];
    for (u32 u = 0; u < U; u++) a.first[u + 1] += a.first[u];
    a.kids.resize(N);
    {
        Vec<u32> cur(a.kfirst.begin(), a.kfirst.end() - 1);
        for (u32 d = 1; d < D; d++) a.kids[cur[a.dparent[d]]++] = d | kDelta;
        for (auto& p : parts_) {
            for (Ent& e : p->files) a.kids[cur[e.parent]++] = e.name;
            release(p->files);
        }
    }
    if (stop) return nullptr;
    a.parent.resize(N), a.flags.resize(N);
    Vec<u32> cur(a.first.begin(), a.first.end() - 1);
    for (u32 d = 0; d < D; d++)
        for (u32 i = a.kfirst[d]; i < a.kfirst[d + 1]; i++) {
            bool is_dir = a.kids[i] & kDelta;
            u32 n = is_dir ? a.dname[a.kids[i] & ~kDelta] : a.kids[i], e = cur[n]++;
            a.parent[e] = d, a.flags[e] = is_dir ? kDir : 0;
            if (!is_dir) a.kids[i] = e;
        }
    if (stop) return nullptr;
    for (const Bucket& b : a.buckets)
        for (u32 k = 0; k < b.count; k++) {
            std::string_view n(&a.blob[b.off + size_t(k) * (b.len + 1)], b.len);
            for (u32 e = a.first[b.first_name + k]; e < a.first[b.first_name + k + 1]; e++)
                a.flags[e] |= entry_rank(a.dcls[a.parent[e]], n, a.flags[e] & kDir);
        }
    return out;
}

} // namespace yuppi
