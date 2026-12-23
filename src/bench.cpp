// Measures and checks the engine: bench [--compare | --selftest | --query] [data dir]
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "engine.h"
#include "fuzzy.h"

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "user32")

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

static double ms_since(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

static std::string u8s(const std::wstring& s) {
    std::string r(WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0, nullptr, nullptr), 0);
    WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), r.data(), int(r.size()), nullptr, nullptr);
    return r;
}

// ---------------------------------------------------------------- process numbers

static double cpu_ms() {
    FILETIME a, b, k, u;
    GetProcessTimes(GetCurrentProcess(), &a, &b, &k, &u);
    auto v = [](FILETIME f) { return (uint64_t(f.dwHighDateTime) << 32 | f.dwLowDateTime) / 1e4; };
    return v(k) + v(u);
}

static void print_memory(const char* when) {
    PROCESS_MEMORY_COUNTERS_EX2 m{};
    m.cb = sizeof m;
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&m), sizeof m);
    printf("  %-28s private working set %6.1f MB | private bytes %6.1f MB | working set incl. mapped file %6.1f MB\n", when,
           m.PrivateWorkingSetSize / 1048576.0, m.PrivateUsage / 1048576.0, m.WorkingSetSize / 1048576.0);
}

// ---------------------------------------------------------------- Everything IPC (documented WM_COPYDATA protocol)

#pragma pack(push, 1)
struct EvQuery {
    DWORD reply_hwnd, reply_msg, flags, offset, max;
};
struct EvList {
    DWORD totfolders, totfiles, totitems, numfolders, numfiles, numitems, offset;
};
#pragma pack(pop)

static uint64_t ev_total;
static bool ev_got;

static LRESULT CALLBACK ev_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_COPYDATA) {
        auto* c = reinterpret_cast<COPYDATASTRUCT*>(l);
        if (c->dwData == 1 && c->cbData >= sizeof(EvList)) ev_total = static_cast<EvList*>(c->lpData)->totitems, ev_got = true;
        return TRUE;
    }
    return DefWindowProcW(h, m, w, l);
}

static HWND ev_window() {
    WNDCLASSW c{};
    c.lpfnWndProc = ev_proc, c.lpszClassName = L"yuppi-bench";
    RegisterClassW(&c);
    return CreateWindowW(c.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
}

static double ev_search(HWND me, const std::wstring& q) {
    HWND ev = FindWindowW(L"EVERYTHING_TASKBAR_NOTIFICATION", nullptr);
    if (!ev) return -1;
    std::vector<char> b(sizeof(EvQuery) + (q.size() + 1) * 2);
    EvQuery h{DWORD(reinterpret_cast<uintptr_t>(me)), 1, 0, 0, 50};
    memcpy(b.data(), &h, sizeof h);
    memcpy(b.data() + sizeof h, q.c_str(), (q.size() + 1) * 2);
    COPYDATASTRUCT c{2 /* EVERYTHING_IPC_COPYDATAQUERYW */, DWORD(b.size()), b.data()};
    ev_got = false;
    auto t = Clock::now();
    if (!SendMessageW(ev, WM_COPYDATA, reinterpret_cast<WPARAM>(me), reinterpret_cast<LPARAM>(&c))) return -1;
    for (MSG m; !ev_got;) {
        if (ms_since(t) > 10000) return -1;
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 1000, QS_ALLINPUT);
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
    }
    return ms_since(t);
}

// ---------------------------------------------------------------- benchmark

struct Row {
    const char* what;
    std::wstring q;
    std::vector<double> yuppi, ev;
    uint64_t n = 0, en = 0, fuzzy = 0;
};

static double pick(std::vector<double> v, double p) {
    if (v.empty()) return -1;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, size_t(p * v.size()))];
}

static bool wait_ready(yuppi::Engine& e, double limit_s, bool full) {
    auto t = Clock::now();
    while (ms_since(t) < limit_s * 1000) {
        auto s = e.status();
        if (s.ready && (!full || !s.indexing)) return true;
        Sleep(1);
    }
    return false;
}

// bench --query [data dir]: answers the lines of standard input, to look at the ranking.
static int answer(const std::wstring& dir) {
    yuppi::Engine e(dir);
    e.start();
    if (!wait_ready(e, 7200, true)) return puts("index did not complete"), 1;
    for (char line[512]; fgets(line, sizeof line, stdin);) {
        wchar_t q[512];
        q[MultiByteToWideChar(CP_UTF8, 0, line, int(strcspn(line, "\r\n")), q, 511)] = 0;
        auto r = e.search(q);
        printf("\n== %s: %llu exact, %llu similar, %.2f ms\n", u8s(q).c_str(), (unsigned long long)r.total, (unsigned long long)r.fuzzy, r.ms);
        for (size_t i = r.hits.size() - std::min<size_t>(r.hits.size(), size_t(r.fuzzy) + 3); i < r.hits.size(); i++)
            printf("%c %6d  %s\n", r.hits[i].fuzzy ? '~' : '=', r.hits[i].score, u8s(r.hits[i].path).c_str());
    }
    return 0;
}

static int bench(const std::wstring& dir, bool compare) {
    HWND me = compare ? ev_window() : nullptr;
    auto t0 = Clock::now();
    yuppi::Engine e(dir);
    std::atomic<int> fired{0};
    e.start([&] { fired++; });
    if (!wait_ready(e, 7200, false)) return puts("nothing became searchable"), 1;
    double first = ms_since(t0);
    bool from_file = first < 5000;
    printf("%s after %.0f ms, %llu items\n", from_file ? "index file loaded and searchable" : "first volumes searchable", first,
           (unsigned long long)e.status().items);
    auto q0 = e.search(L"readme");
    printf("very first query: %.2f ms\n", q0.ms);
    if (!wait_ready(e, 7200, true)) return puts("index did not complete"), 1;
    printf("complete after %.1f s, %llu items, elevated: %d\n", ms_since(t0) / 1000, (unsigned long long)e.status().items, e.status().elevated);
    PROCESS_MEMORY_COUNTERS m{};
    GetProcessMemoryInfo(GetCurrentProcess(), &m, sizeof m);
    printf("peak while starting: working set %.0f MB, private bytes %.0f MB\n", m.PeakWorkingSetSize / 1048576.0, m.PeakPagefileUsage / 1048576.0);

    std::vector<Row> rows = {
        {"1 character", L"e"},       {"1 character, rarer", L"q"}, {"2 characters", L"co"},
        {"common word", L"config"},  {"rare word", L"notepad"},    {"no match", L"zqxjvkwpt"},
        {"two terms", L"visual studio"}, {"extension", L"*.pdf"},  {"path term", L"windows\\system32"},
        {"typo, 6 letters", L"notpad"}, {"typo, 7 letters", L"ntoepda"}, {"typo, 10 letters", L"screnshoot"},
        {"typo, two terms", L"vaccation fotos"}, {"joined words", L"rechnungjanaur"}, {"typo, 5 letters", L"blnde"},
        {"typo with filter", L"file: setingz *.json"}, {"no match, 8 letters", L"qzxvwkjh"}, {"long", L"visualstudioinstalerservcie"},
        {"umlaut", L"\u00fcber"},    {"umlaut, upper case", L"\u00c4"},
    };
    const std::wstring typed = L"screenshot";
    size_t typing = rows.size();
    std::vector<std::string> labels;
    for (size_t i = 1; i <= typed.size(); i++) labels.push_back("typing \"" + u8s(typed.substr(0, i)) + "\"");
    for (size_t i = 1; i <= typed.size(); i++) rows.push_back({labels[i - 1].c_str(), typed.substr(0, i)});

    // Shuffled rounds: the same query never follows itself, so neither side answers from a cached result.
    std::mt19937 rng(7);
    std::vector<size_t> order(typing);
    for (size_t i = 0; i < typing; i++) order[i] = i;
    auto run = [&](Row& r, bool everything) {
        if (everything) {
            double t = ev_search(me, r.q);
            if (t >= 0) r.ev.push_back(t), r.en = ev_total;
        } else {
            auto t = Clock::now();
            auto x = e.search(r.q, 50);
            r.yuppi.push_back(ms_since(t)), r.n = x.total, r.fuzzy = x.fuzzy;
        }
    };
    for (int round = 0; round < 50; round++)
        for (int side = 0; side < (compare ? 2 : 1); side++) {
            std::shuffle(order.begin(), order.end(), rng);
            for (size_t i : order) run(rows[i], side == 1), Sleep(2);
            for (size_t i = typing; i < rows.size(); i++) run(rows[i], side == 1), Sleep(2);
        }
    print_memory("right after searching");

    printf("\n%-24s %-18s %9s %9s %9s %10s %7s", "", "query", "median ms", "p95 ms", "worst ms", "matches", "similar");
    if (compare) printf(" | Everything: %7s %9s %10s", "median", "p99", "matches");
    puts("");
    for (auto& r : rows) {
        printf("%-24s %-18s %9.3f %9.3f %9.3f %10llu %7llu", r.what, u8s(r.q).c_str(), pick(r.yuppi, .5), pick(r.yuppi, .95), pick(r.yuppi, 1), (unsigned long long)r.n, (unsigned long long)r.fuzzy);
        if (compare) printf(" |             %7.3f %9.3f %10llu", pick(r.ev, .5), pick(r.ev, .99), (unsigned long long)r.en);
        puts("");
    }
    // A newer query must not wait for a similar-names pass that is still running.
    std::vector<double> waits;
    int cancelled = 0;
    for (int i = 0; i < 100; i++) {
        std::atomic<bool> entered{false};
        bool stopped = false;
        std::thread old([&] { entered = true, stopped = e.search(L"screnshoot").cancelled; });
        while (!entered) std::this_thread::yield();
        for (auto t = Clock::now(); ms_since(t) < 4;) {}
        auto t = Clock::now();
        auto x = e.search(L"readme");
        double wait = ms_since(t) - x.ms;
        old.join();
        if (stopped) cancelled++, waits.push_back(wait);  // otherwise a busy machine held this thread back too long
    }
    printf("\nnewer query waited for a running old one: median %.3f ms, worst %.3f ms (%d of 100 overlapped)\n\n", pick(waits, .5), pick(waits, 1), cancelled);
    Sleep(6000);
    print_memory("idle");
    fired = 0;
    double c = cpu_ms();
    Sleep(10000);
    printf("  CPU in 10 s idle: %.1f ms, change notifications: %d\n", cpu_ms() - c, fired.load());
    return 0;
}

// ---------------------------------------------------------------- self test

static int failures;
#define CHECK(x) ((x) ? (void)0 : (void)(failures++, printf("FAILED line %d: %s\n", __LINE__, #x)))

static void touch(const fs::path& p) {
    fs::create_directories(p.parent_path());
    std::ofstream(p) << "x";
}
static std::vector<std::wstring> names(yuppi::Engine& e, const wchar_t* q) {
    std::vector<std::wstring> r;
    for (auto& h : e.search(q).hits)
        if (!h.fuzzy) r.push_back(h.name);
    return r;
}
static bool eventually(const std::function<bool()>& f) {
    for (auto t = Clock::now(); ms_since(t) < 15000; Sleep(20))
        if (f()) return true;
    return false;
}

static void selftest(const fs::path& base) {
    fs::path root = base / L"tree", data = base / L"data";
    SetEnvironmentVariableW(L"YUPPI_ROOTS", root.c_str());
    for (auto* f : {L"report.txt", L"report", L"reporting.txt", L"my report.txt", L"MyReport.txt", L"xreportx.txt",
                    L"node_modules\\pkg\\report.txt", L"docs\\\u00dcbung \u00c4\u00d6.txt", L"docs\\u\u0308ben.txt", L"docs\\a.PDF",
                    L"docs\\b.pdf.bak", L"docs\\deep\\er\\file one.txt", L"docs\\\u0130stanbul.txt", L"docs\\\u041f\u0440\u0438\u0432\u0435\u0442.txt",
                    L"docs\\\U0001F600 smile.txt", L"docs\\100%.txt"})
        touch(root / f);
    fs::create_directories(root / L"reports");
    std::wstring rp = root.wstring();
    {
        yuppi::Engine e(data);
        CHECK(e.search(L"report").total == 0);  // before start
        std::atomic<int> fired{0};
        e.start([&] { fired++; });
        e.search(L"report");
        CHECK(wait_ready(e, 30, true));
        auto count = [&](const wchar_t* q) { return e.search(q).total; };

        auto r = names(e, L"report");
        CHECK(r.size() == 8);
        if (r.size() == 8) {
            CHECK(r[0] == L"report");
            CHECK(r[1] == L"report.txt");
            CHECK(r[2] == L"reports");
            CHECK(r[3] == L"reporting.txt");
            CHECK(r[4] == L"MyReport.txt");
            CHECK(r[5] == L"my report.txt");
            // node_modules is penalised: an exact stem there loses to a word elsewhere
            CHECK(e.search(L"report").hits[6].path == rp + L"\\node_modules\\pkg\\report.txt");
        }
        CHECK(count(L"REPORT") == 8);
        CHECK(e.search(L"report", 3).hits.size() == 3 && e.search(L"report", 3).total == 8);
        CHECK(count(L"\u00fcbung") == 1 && count(L"\u00dcBUNG") == 1 && count(L"\u00e4\u00f6") == 1);
        CHECK(names(e, L"\u00fcbung") == std::vector<std::wstring>{L"\u00dcbung \u00c4\u00d6.txt"});
        CHECK(names(e, L"\u00fcben") == std::vector<std::wstring>{L"u\u0308ben.txt"});  // decomposed on disk
        CHECK(names(e, L"stanbul") == std::vector<std::wstring>{L"\u0130stanbul.txt"});
        CHECK(names(e, L"\u043f\u0420\u0438\u0432\u0415\u0442") == std::vector<std::wstring>{L"\u041f\u0440\u0438\u0432\u0435\u0442.txt"});
        CHECK(names(e, L"smile") == std::vector<std::wstring>{L"\U0001F600 smile.txt"});
        CHECK(count(L"*.pdf") == 1 && count(L"ext:pdf") == 1 && count(L"ext:pdf;bak") == 2);
        CHECK(count(L"re?ort") == 1 && count(L"report*") == 5 && count(L"*report*") == 8 && count(L"?bung*") == 1);
        CHECK(count(L"one file") == 1 && count(L"\"file one\"") == 1 && count(L"\"one file\"") == 0);
        CHECK(count(L"deep\\er\\file") == 1 && count(L"deep/er") == 2 && count(L"docs\\ smile") == 1);
        CHECK(count(L"eep\\e") == 2 && count(L"docs\\*one*") == 0 && count(L"*docs\\*one*") == 1);
        CHECK(count(L"folder:report") == 1 && count(L"file:report") == 7 && count(L"folder: docs") == 1);
        CHECK(count(L"100%") == 1 && count(L"") == 0 && count(L"   ") == 0 && count(L"\"") == 0);
        CHECK(count((rp + L"\\report").c_str()) == 4);
        // Narrowing must give the same answer as a fresh search.
        for (auto* q : {L"r", L"re", L"rep", L"report", L"report t", L"report txt", L"report tx", L"report"}) {
            auto a = names(e, q);
            e.search(L"zz");
            CHECK(a == names(e, q));
        }
        CHECK(e.search(L"file one").hits.at(0).path == rp + L"\\docs\\deep\\er\\file one.txt");
        CHECK(e.search(L"deep").hits.at(0).is_dir);

        // Live changes
        fired = 0;
        touch(root / L"docs\\newborn.txt");
        CHECK(eventually([&] { return count(L"newborn") == 1; }));
        CHECK(eventually([&] { return fired > 0; }));
        fs::rename(root / L"docs\\newborn.txt", root / L"docs\\Renamed.txt");
        CHECK(eventually([&] { return count(L"newborn") == 0 && count(L"renamed") == 1; }));
        fs::remove(root / L"docs\\Renamed.txt");
        fs::remove(root / L"docs\\a.PDF");
        CHECK(eventually([&] { return count(L"renamed") == 0 && count(L"*.pdf") == 0; }));
        touch(root / L"docs\\a.PDF");  // same entry comes back
        CHECK(eventually([&] { return count(L"*.pdf") == 1; }));
        fs::rename(root / L"docs\\deep", root / L"moved");  // a folder with content
        CHECK(eventually([&] { return count(L"deep") == 0 && count(L"moved\\er\\file") == 1 && count(L"file one") == 1; }));
        touch(root / L"moved\\er\\later.txt");
        CHECK(eventually([&] { return count(L"moved\\er\\later") == 1; }));
        fs::rename(root / L"moved\\er\\later.txt", root / L"moved\\er\\LATER.txt");  // case only
        CHECK(eventually([&] { return names(e, L"later") == std::vector<std::wstring>{L"LATER.txt"}; }));
        fs::remove_all(root / L"moved");
        CHECK(eventually([&] { return count(L"file one") == 0 && count(L"later") == 0 && count(L"moved") == 0; }));

        // Hammer it from several threads while files come and go.
        std::atomic<bool> done{false};
        std::vector<std::thread> t;
        for (int i = 0; i < 4; i++)
            t.emplace_back([&, i] { for (int k = 0; !done; k++) e.search(k % 3 ? L"rep" : i % 2 ? L"docs\\" : L"bulk"); });
        for (int i = 0; i < 3000; i++) touch(root / L"bulk" / std::to_wstring(i % 30) / (L"bulk" + std::to_wstring(i) + L".dat"));
        Sleep(200);
        done = true;
        for (auto& x : t) x.join();
        CHECK(eventually([&] { return count(L"*.dat") == 3000; }));
        touch(root / L"kept in overlay.txt");
        CHECK(eventually([&] { return count(L"overlay") == 1; }));
    }
    const bool journal = GetEnvironmentVariableW(L"YUPPI_NO_JOURNAL", nullptr, 0) == 0;
    touch(root / L"made while closed.txt");
    fs::remove(root / L"report.txt");
    fs::path file;
    for (auto& f : fs::directory_iterator(data))
        if (f.path().filename().wstring().starts_with(L"index-")) CHECK(file.empty()), file = f.path();
    CHECK(!file.empty());
    {
        yuppi::Engine e(data);
        e.start();
        CHECK(wait_ready(e, 5, false));
        if (journal) CHECK(e.search(L"overlay").total == 1);
        CHECK(eventually([&] { return e.search(L"closed").total == 1 && e.search(L"report.txt").total == 3 && e.search(L"*.dat").total == 3000; }));
    }
    file.clear();
    for (auto& f : fs::directory_iterator(data))
        if (f.path().filename().wstring().starts_with(L"index-")) file = f.path();

    // Damaged files must be thrown away, never crash or give wrong answers.
    std::ifstream in(file, std::ios::binary);
    const std::string good((std::istreambuf_iterator<char>(in)), {});
    in.close();
    std::mt19937 rng(1);
    for (int k = 0; k < 40; k++) {
        for (auto& f : fs::directory_iterator(data)) fs::remove(f.path());
        std::string bad = good;
        if (k == 0) bad.clear();
        else if (k == 1) bad.resize(100);
        else if (k == 2) bad.resize(bad.size() - 1);
        else if (k == 3) bad.append(4096, 'x');
        else if (k == 4) bad.assign(bad.size(), '\xff');
        else bad[k < 20 ? rng() % 1200 : rng() % bad.size()] ^= char(1 + rng() % 255);
        std::ofstream(file, std::ios::binary) << bad;
        std::ofstream(data / L"changes.yuppi", std::ios::binary) << bad.substr(0, 5000);
        yuppi::Engine e(data);
        e.start();
        CHECK(wait_ready(e, 30, true));
        // A flipped padding byte is harmless, then the journal has to catch up first.
        CHECK(eventually([&] { return e.search(L"*.dat").total == 3000 && e.search(L"closed").total == 1; }));
    }
    // Quick shutdown in every phase
    for (int d : {0, 1, 5, 20, 100}) {
        auto e = std::make_unique<yuppi::Engine>(data);
        e->start();
        Sleep(d);
        e->search(L"r");
        auto t = Clock::now();
        e.reset();
        CHECK(ms_since(t) < 1000);
    }
}

static void selftest_fuzzy(const fs::path& base) {
    using yuppi::fuzzy_score;
    CHECK(fuzzy_score(L"Vacation Photos", L"vacationphotos") == 1000 && fuzzy_score(L"NotePad", L"note-pad") == 1000);
    CHECK(fuzzy_score(L"M\u00fcnchen", L"munchen") == 1000 && fuzzy_score(L"\u00c4rger", L"arger") == 1000 && fuzzy_score(L"\u0130zmir", L"izmir") == 1000);
    CHECK(fuzzy_score(L"\u041f\u0440\u0438\u0432\u0435\u0442", L"\u043f\u0440\u0435\u0432\u0435\u0442") > 700);
    CHECK(fuzzy_score(L"notepad", L"ntoepad") == fuzzy_score(L"notepad", L"notxpad"));  // a swap is one error
    CHECK(fuzzy_score(L"notepad", L"notxpad") > fuzzy_score(L"notepad", L"xotepad"));   // first letter
    CHECK(fuzzy_score(L"notepad", L"notpad") > fuzzy_score(L"notepad", L"notpax") && fuzzy_score(L"notepad", L"notpax") > 0);
    CHECK(fuzzy_score(L"screenshot", L"scrxxnshxt") > 0 && !fuzzy_score(L"screenshot", L"xcrxxnshxt"));  // 3 of 10, not 4
    CHECK(fuzzy_score(L"abcd", L"abxd") > 0 && !fuzzy_score(L"abcd", L"axyd") && !fuzzy_score(L"abc", L"abx") && fuzzy_score(L"abc", L"abc") == 1000);
    CHECK(fuzzy_score(L"Visual Studio Code", L"code vsual") > 0 && !fuzzy_score(L"Visual Studio Code", L"code qqqq"));
    CHECK(!fuzzy_score(L"43wtzyqwbr7embd.o", L"wrtzpq"));
    CHECK(!fuzzy_score(L"Rechnung 2023", L"2024") && !fuzzy_score(L"", L"abcd") && !fuzzy_score(L"abcd", L"") && !fuzzy_score(L"abcd", L"-- .") && !fuzzy_score(std::wstring(3000, L'a'), std::wstring(80, L'a')));
    // The bit-parallel test and the careful one must agree on the number of errors.
    std::mt19937 rng(3);
    for (int i = 0; i < 20000; i++) {
        std::wstring a, b;
        for (int n = 4 + rng() % 12; n--;) a += wchar_t(L'a' + rng() % 4);
        for (int n = rng() % 40; n--;) b += wchar_t(L'a' + rng() % 4);
        yuppi::fuzzy::Term t;
        yuppi::fuzzy::Text x;
        t.set(a), x.set(b);
        std::fill(std::begin(x.word), std::end(x.word), uint8_t(2));
        const int d = yuppi::fuzzy::best_errors(t, x.s, x.n), c = yuppi::fuzzy::term_cost(t, x);
        if (c >= 0 ? c / yuppi::fuzzy::kError != d : d < t.k) { CHECK(!"error counts differ"); break; }
    }
    {
        std::vector<std::wstring> apps;
        for (int i = 0; i < 500; i++) apps.push_back(L"Application " + std::to_wstring(i * 7919) + L" Notpad Studio");
        int sum = 0;
        auto t = Clock::now();
        for (auto& a : apps) sum += fuzzy_score(a, L"notepad");
        printf("  500 app names that all match: %.3f ms\n", ms_since(t));
        t = Clock::now();
        for (auto& a : apps) sum += fuzzy_score(a, L"blender");
        printf("  500 app names, none matches: %.3f ms\n", ms_since(t));
        CHECK(sum > 0);
    }

    fs::path root = base / L"tree", data = base / L"data";
    SetEnvironmentVariableW(L"YUPPI_ROOTS", root.c_str());
    for (auto* f : {L"notepad.exe", L"Blender\\readme.md", L"vacation_photos.zip", L"Rechnung Januar 2025.pdf", L"st\u00e4dte\\M\u00fcnchen.txt",
                    L"The Complete Project Documentation Draft.docx", L"QuarterlyReportFinal.xlsx", L"screenshot.png", L"screenshat.png",
                    L"scre\u00e4nshxx.png", L"a9f3c1e07b2d.bin", L"hotpad.txt", L"mein-tagebuch.txt"})
        touch(root / f);
    for (int i = 0; i < 8; i++) touch(root / (L"many" + std::to_wstring(i)) / L"template.txt");
    touch(root / L"tempalte.txt");
    fs::create_directories(root / L"Vacation Photos 2024");
    fs::create_directories(root / L"Vacation Photos");
    yuppi::Engine e(data);
    e.start();
    CHECK(wait_ready(e, 30, true));
    auto similar = [&](const wchar_t* q) {
        std::vector<std::wstring> r;
        auto x = e.search(q);
        uint64_t n = 0;
        for (size_t i = 0; i < x.hits.size(); i++) {
            if (x.hits[i].fuzzy) n++, r.push_back(x.hits[i].name);
            CHECK(!i || (x.hits[i - 1].score >= x.hits[i].score && x.hits[i - 1].fuzzy <= x.hits[i].fuzzy));
            for (size_t k = 0; k < i; k++) CHECK(x.hits[k].path != x.hits[i].path);
        }
        CHECK(n == x.fuzzy && n <= 20 && x.total == x.hits.size() - n);
        return r;
    };
    auto first = [&](const wchar_t* q) { auto r = similar(q); return r.empty() ? std::wstring() : r[0]; };
    auto has = [&](const wchar_t* q, const wchar_t* name) { auto r = similar(q); return std::find(r.begin(), r.end(), name) != r.end(); };

    for (auto* q : {L"notpad", L"ntoepad", L"noteapd", L"NOTPAD", L"note-pad", L"notpad.exe"}) CHECK(first(q) == L"notepad.exe");
    CHECK(first(L"vaccation fotos").starts_with(L"Vacation Photos") && has(L"vaccation fotos", L"Vacation Photos 2024"));
    for (auto* q : {L"vacationphotos", L"vacation-photos", L"vacatoinphotos"})
        CHECK(first(q) == L"Vacation Photos" && has(q, L"vacation_photos.zip") && has(q, L"Vacation Photos 2024"));
    CHECK(e.search(L"VACATION photos").total == 3 && similar(L"VACATION photos").empty());
    CHECK(first(L"blener") == L"Blender" && first(L"rechnungjanaur") == L"Rechnung Januar 2025.pdf");
    for (auto* q : {L"munchen", L"muenchen", L"M\u00fcnchne"}) CHECK(first(q) == L"M\u00fcnchen.txt");
    CHECK(first(L"documentaton") == L"The Complete Project Documentation Draft.docx" && first(L"projcet documentation") == first(L"documentaton"));
    CHECK(first(L"reprotfinal") == L"QuarterlyReportFinal.xlsx" && first(L"tagebcuh") == L"mein-tagebuch.txt");
    // Ranking: exact, then fewer errors first; the first letter counts more.
    auto r = e.search(L"screenshot").hits;
    CHECK(r.size() == 2 && r[0].name == L"screenshot.png" && !r[0].fuzzy && r[1].name == L"screenshat.png" && r[1].fuzzy);  // 3 errors: too far next to an exact one
    r = e.search(L"screenshut").hits;
    CHECK(r.size() == 3 && r[0].name != r[1].name && r[2].name == L"scre\u00e4nshxx.png" && r[1].score - r[2].score > 300);
    CHECK(similar(L"notpad").size() == 2 && similar(L"notpad")[1] == L"hotpad.txt");
    CHECK(e.search(L"template").total == 8 && similar(L"template").empty());         // enough exact ones
    CHECK(e.search(L"tempalte").total == 1 && similar(L"tempalte").size() == 3);     // at most three of one name
    CHECK(e.search(L"notpad", 1).hits.size() == 1 && e.search(L"tempalte", 1).fuzzy == 0 && e.search(L"tempalte", 2).fuzzy == 1);
    // Filters hold, literal terms stay literal.
    CHECK(similar(L"folder: vacatoin") == similar(L"vacatoin folder:") && similar(L"folder: vacatoin").size() == 2);
    CHECK(similar(L"file: vacatoin") == std::vector<std::wstring>{L"vacation_photos.zip"} && first(L"vacatoin *.zip") == L"vacation_photos.zip");
    CHECK(similar(L"vacatoin ext:pdf").empty() && first(L"rechnugn ext:pdf") == L"Rechnung Januar 2025.pdf");
    CHECK(similar(L"\"notpad\"").empty() && similar(L"notpa*").empty() && similar(L"notpad.?xe").empty() && similar(L"tree\\notpad").empty());
    CHECK(first(L"vacatoin \"2024\"") == L"Vacation Photos 2024" && similar(L"vacatoin \"2023\"").empty());
    CHECK(first(L"tree\\ notpad") == L"notepad.exe" && similar(L"many1\\ notpad").empty());
    // No junk
    for (auto* q : {L"qzxvwkjh", L"qzxv", L"xy", L"a", L"notxyz", L"2026", L"zzzzzzzzzzzz", L"kfjdhg qwrt", L"---", L"\u4f60\u597d\u4e16\u754c"}) CHECK(similar(q).empty());
    CHECK(similar(std::wstring(100, L'n').c_str()).empty());

    // Live changes: added, renamed, deleted
    touch(root / L"Kalender Ma\u00dfnahmen.txt");
    CHECK(eventually([&] { return first(L"kalendre") == L"Kalender Ma\u00dfnahmen.txt"; }));
    CHECK(first(L"massnahmen") == L"Kalender Ma\u00dfnahmen.txt" && similar(L"folder: kalendre").empty());
    fs::rename(root / L"notepad.exe", root / L"wordpad.exe");
    CHECK(eventually([&] { return first(L"wrodpad") == L"wordpad.exe" && !has(L"ntoepad", L"notepad.exe"); }));
    fs::remove(root / L"Kalender Ma\u00dfnahmen.txt");
    CHECK(eventually([&] { return similar(L"kalendre").empty(); }));
}

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    setvbuf(stdout, nullptr, _IONBF, 0);
    std::wstring mode, dir;
    for (int i = 1; i < argc; i++) (argv[i][0] == L'-' ? mode : dir) = argv[i];
    if (dir.empty()) dir = (fs::temp_directory_path() / L"yuppi-bench").wstring();
    if (mode == L"--query") return answer(dir);
    if (mode != L"--selftest") return bench(dir, mode == L"--compare");

    fs::path base = fs::temp_directory_path() / (L"yuppi-selftest-" + std::to_wstring(GetCurrentProcessId()));
    try {
        for (auto* no_journal : {L"", L"1"}) {
            SetEnvironmentVariableW(L"YUPPI_NO_JOURNAL", *no_journal ? no_journal : nullptr);
            SetEnvironmentVariableW(L"YUPPI_NO_AVX2", *no_journal ? no_journal : nullptr);
            SetEnvironmentVariableW(L"YUPPI_COMPACT_AT", L"1000");
            printf("%s\n", *no_journal ? "directory notifications, SSE2" : "change journal, AVX2");
            selftest_fuzzy(base);
            fs::remove_all(base);
            selftest(base);
            fs::remove_all(base);
        }
    } catch (const std::exception& x) {
        printf("exception: %s\n", x.what()), failures++;
    }
    std::error_code ec;
    fs::remove_all(base, ec);
    printf(failures ? "%d checks failed\n" : "selftest passed\n", failures);
    return failures != 0;
}
