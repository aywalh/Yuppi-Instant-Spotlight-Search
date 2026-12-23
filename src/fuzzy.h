// Typo-tolerant matching: how close is a name to what was typed?
//
// Both sides are reduced to plain symbols: lower case, no accents, no separators.
// A term may then sit anywhere in the name with a few wrong, missing, extra or
// swapped letters. best_errors() is the fast test, term_cost() the careful one.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <string_view>
#include <vector>

namespace yuppi {
namespace fuzzy {

// UTF-16 unit -> symbol, 0 for everything that is skipped. Letters outside a-z
// keep only 7 bits; a rare mix-up between two of them costs nothing but a rank.
inline const uint8_t* symbols() {
    static const std::vector<uint8_t> t = [] {
        std::vector<wchar_t> all(65536), low(65536);
        std::vector<WORD> type(65536);
        for (uint32_t i = 0; i < 65536; i++) all[i] = i && (i < 0xD800 || i > 0xDFFF) ? wchar_t(i) : L' ';
        if (!LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, all.data(), 65536, low.data(), 65536, nullptr, nullptr, 0)) low = all;
        GetStringTypeW(CT_CTYPE1, low.data(), 65536, type.data());
        std::vector<uint8_t> v(65536);
        for (uint32_t i = 1; i < 65536; i++) {
            wchar_t c = low[i], d[8];
            if (!(type[i] & (C1_ALPHA | C1_DIGIT)) || (c >= 0x300 && c < 0x370)) continue;
            if (c >= 0x80 && (c < 0x250 || (c >= 0x1E00 && c < 0x1F00))) {
                constexpr std::wstring_view odd = L"\u00df\u00e6\u00f8\u00f0\u0111\u0142\u0131\u0153", plain = L"saoddlio";
                if (size_t k = odd.find(c); k != odd.npos) c = plain[k];
                else if (FoldStringW(MAP_COMPOSITE, &c, 1, d, 8) > 1 && d[0] < 0x80) c = d[0] | 0x20;
            }
            v[i] = uint8_t(c < 0x80 ? c : 0x80 | (c & 0x7F));
        }
        return v;
    }();
    return t.data();
}

// One bit per symbol, for asking cheaply which letters a name has at all.
constexpr uint64_t letter_bit(uint8_t s) {
    return 1ull << (s >= 0x80 ? 36 + (s & 15) : s >= 'a' ? s - 'a' : 26 + (s - '0') % 10);
}

constexpr int kMaxTerm = 64, kMaxText = 1024;
constexpr int kError = 200;  // more than all smaller penalties together

struct Term {
    uint8_t s[kMaxTerm];
    int m = 0, k = 0;      // length, allowed errors
    uint64_t letters = 0;
    uint64_t eq[256] = {}; // positions of each symbol

    // False if there is nothing to look for or it is too long.
    bool set(std::wstring_view t) {
        const uint8_t* sym = symbols();
        bool number = true;
        for (wchar_t c : t)
            if (uint8_t x = sym[c]) {
                if (m == kMaxTerm) return false;
                eq[x] |= 1ull << m, letters |= letter_bit(x), s[m++] = x;
                number &= x < 'a';
            }
        k = number || m < 4 ? 0 : m < 6 ? 1 : m < 9 ? 2 : 3;  // another year is not a typo
        return m > 0;
    }
};

// Fewest errors with which the term occurs anywhere in s[0, n), swapped
// neighbours count once (Myers / Hyyrö bit-parallel).
inline int best_errors(const Term& t, const uint8_t* s, int n) {
    uint64_t vp = ~0ull, vn = 0, d0 = 0, before = 0;
    const int top = t.m - 1;
    int d = t.m, best = d;
    for (int i = 0; i < n; i++) {
        const uint64_t eq = t.eq[s[i]];
        d0 = (((~d0 & eq) << 1) & before) | (((eq & vp) + vp) ^ vp) | eq | vn;
        uint64_t hp = vn | ~(d0 | vp), hn = d0 & vp;
        d += int(hp >> top & 1) - int(hn >> top & 1);
        best = std::min(best, d);
        hp <<= 1, hn <<= 1;
        vp = hn | ~(d0 | hp), vn = hp & d0;
        before = eq;
    }
    return best;
}

struct Text {
    uint8_t s[kMaxText];
    uint8_t word[kMaxText + 1];  // 2 = a word starts here, 1 = its second letter
    int n = 0;

    void set(std::wstring_view t) {
        const uint8_t* sym = symbols();
        n = 0;
        int last = 0;  // 0 nothing or separator, 1 digit, 2 small letter, 3 capital
        for (size_t i = 0; i < t.size() && n < kMaxText; i++) {
            const uint8_t x = sym[t[i]];
            if (!x) {
                if (t[i] < 0x300 || t[i] >= 0x370) last = 0;
                continue;
            }
            const bool digit = x < 'a', up = !digit && t[i] - L'A' < 26u;
            const int kind = digit ? 1 : up ? 3 : 2;
            const bool start = !last || (last == 1) != digit || (up && last == 2);
            word[n] = start ? 2 : n && word[n - 1] == 2 ? 1 : 0;
            s[n++] = x, last = kind;
        }
        word[n] = 2;
    }
};

// kError per error plus smaller amounts for an awkward place. Starting in the
// middle of a word counts as an error of its own. Returns -1 if too different.
inline int term_cost(const Term& t, const Text& x) {
    int rows[3][kMaxText + 1], *a = rows[0], *b = rows[1], *c = rows[2];  // rows i-2, i-1, i
    const int edit = t.k ? kError : 1 << 20;
    for (int j = 0; j <= x.n; j++) b[j] = j == 0 ? 0 : x.word[j] == 2 ? 20 : x.word[j] == 1 ? 60 : kError;
    for (int i = 1; i <= t.m; i++) {
        const int e = i == 1 ? edit + 30 : edit;  // people get the first letter right
        c[0] = b[0] + e;
        for (int j = 1; j <= x.n; j++) {
            int v = std::min({b[j - 1] + (t.s[i - 1] == x.s[j - 1] ? 0 : e), b[j] + e, c[j - 1] + edit});
            if (i > 1 && j > 1 && t.s[i - 1] == x.s[j - 2] && t.s[i - 2] == x.s[j - 1]) v = std::min(v, a[j - 2] + edit);
            c[j] = v;
        }
        std::swap(a, b), std::swap(b, c);
    }
    int best = 1 << 20;
    for (int j = 0; j <= x.n; j++) best = std::min(best, b[j] + (x.word[j] == 2 ? 0 : 25));
    // Among millions of names something always is two letters away from a random
    // string, so the last allowed error needs a match in a sensible place.
    const int errors = best / kError;
    return errors > std::max(t.k, 1) || (t.k > 1 && errors == t.k && best % kError >= 45) ? -1 : best;
}

// Adds up the terms of one query.
struct Sum {
    int errors = 0, rest = 0, len = 0, terms = 0;

    bool add(const Term& t, const Text& x) {
        const int c = term_cost(t, x);
        if (c < 0) return false;
        errors += c / kError, rest += c % kError, len += t.m, terms++;
        return errors <= 4;
    }
    int score(const Text& x) const {
        return terms ? 1000 - errors * kError - rest / terms - std::clamp((x.n - len) / 2, 0, 30) : 0;
    }
};

} // namespace fuzzy

// How close `name` is to the typed text: 0 = too different, up to 1000 = the same
// but for case, accents and separators. Every word must be found, in any order.
inline int fuzzy_score(std::wstring_view name, std::wstring_view query) {
    fuzzy::Text x;
    x.set(name);
    fuzzy::Sum sum;
    for (size_t i = 0; i < query.size();) {
        const size_t e = std::min(query.find_first_of(L" \t", i), query.size());
        fuzzy::Term t;
        if (t.set(query.substr(i, e - i))) {
            if (x.n < t.m - t.k || fuzzy::best_errors(t, x.s, x.n) > t.k || !sum.add(t, x)) return 0;
        } else if (t.m) return 0;
        i = e + 1;
    }
    return sum.score(x);
}

} // namespace yuppi
