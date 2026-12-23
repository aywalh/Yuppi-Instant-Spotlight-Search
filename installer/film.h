// Plays film.mp4 from the exe, frame by frame, with Windows' own decoder.
#pragma once
#include <windows.h>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

// First frame of each part, as in scene.py. INTRO runs into IDLE, BUILD into DONE.
enum Part : int { INTRO = 0, IDLE = 150, BUILD = 390, DONE = 690, SAD = 930, BYE = 1110, END = 1224 };
constexpr int kFilmW = 1440, kFilmH = 880;
constexpr size_t kFilmBytes = size_t(kFilmW) * kFilmH * 4;

class Film {
public:
    struct Frame { int id = -1; std::vector<BYTE> bgra; };
    ~Film();
    bool open();
    void play(int first, int loop, int end);      // loop < 0: stay on the last frame
    bool next(double now, Frame& out);            // true if out is a new picture, false to keep the last one

private:
    void decode();
    std::thread worker_;
    std::mutex mx_;
    std::condition_variable cv_;
    std::deque<Frame> ready_, spare_;
    int first_ = 0, loop_ = -1, end_ = 0;
    unsigned order_ = 0;                          // counts play() calls
    bool stop_ = false, wait_ = true, rest_ = true; // rest_: nothing left to decode
    double start_ = 0;                            // when frame 0 of this order was due
    long long shown_ = 0;
};
