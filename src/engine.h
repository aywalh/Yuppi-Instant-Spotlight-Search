// Yuppi search engine. No UI, no dependencies beyond Win32 and the C++ standard library.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace yuppi {

struct Hit {
    std::wstring name;   // file or folder name
    std::wstring path;   // full path
    bool is_dir = false;
    int score = 0;       // higher is better; comparable across hits of one query
    bool fuzzy = false;  // only similar to the query; these always score below exact hits
};

struct Result {
    std::vector<Hit> hits;   // best first, at most `limit`
    uint64_t total = 0;      // all matches, not just the returned ones, fuzzy hits not included
    uint64_t fuzzy = 0;      // how many of `hits`, at the end, are only similar
    double ms = 0;           // time spent in the engine
    bool cancelled = false;  // a newer query superseded this one
};

struct Status {
    uint64_t items = 0;      // files + folders searchable right now
    bool ready = false;      // something is searchable (snapshot or fresh index)
    bool indexing = false;   // a scan is running in the background
    bool elevated = false;   // reading the MFT directly
};

class Engine {
public:
    // data_dir holds the snapshot; created if missing.
    explicit Engine(std::wstring data_dir);
    ~Engine();               // stops all threads, saves the snapshot
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    // Returns at once. Loads the snapshot, then refreshes in the background and
    // follows live changes. on_change may fire from any thread.
    void start(std::function<void()> on_change = {});

    // Thread-safe, blocking. A newer call cancels an older one still running.
    // Space separated terms are ANDed, case-insensitive, any order.
    // A term containing \ or / matches against the full path.
    // Also: "quoted phrase", *.ext and ? wildcards, ext:pdf, folder: / file:
    // When few names match, similar ones follow (typos, joined words); quoted,
    // wildcard and path terms are always taken literally.
    Result search(std::wstring_view query, size_t limit = 50);

    Status status() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace yuppi
