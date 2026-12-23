#include "film.h"
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <propvarutil.h>
#include <emmintrin.h>
#include <shlwapi.h>
#include <wrl/client.h>
using Microsoft::WRL::ComPtr;
constexpr double kFps = 60;

// NV12 as film.cmd writes it (BT.601, full range): a byte of light per pixel, then colour at half size.
// Converted here because Media Foundation takes longer for it than for decoding.
static void to_bgra(const BYTE* in, BYTE* out) {
    const __m128i zero = _mm_setzero_si128(), mid = _mm_set1_epi16(128), half = _mm_set1_epi16(8), solid = _mm_set1_epi16(255);
    for (int y = 0; y < kFilmH; y++) {
        const BYTE* light = in + size_t(y) * kFilmW;
        const BYTE* colour = in + size_t(kFilmH + y / 2) * kFilmW;
        for (int x = 0; x < kFilmW; x += 8, out += 32) {
            __m128i l = _mm_add_epi16(_mm_slli_epi16(_mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(light + x)), zero), 4), half);
            __m128i c = _mm_slli_epi16(_mm_sub_epi16(_mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(colour + x)), zero), mid), 8);
            __m128i u = _mm_shufflehi_epi16(_mm_shufflelo_epi16(c, _MM_SHUFFLE(2, 2, 0, 0)), _MM_SHUFFLE(2, 2, 0, 0));
            __m128i v = _mm_shufflehi_epi16(_mm_shufflelo_epi16(c, _MM_SHUFFLE(3, 3, 1, 1)), _MM_SHUFFLE(3, 3, 1, 1));
            __m128i r = _mm_srai_epi16(_mm_add_epi16(l, _mm_mulhi_epi16(v, _mm_set1_epi16(5743))), 4);
            __m128i b = _mm_srai_epi16(_mm_add_epi16(l, _mm_mulhi_epi16(u, _mm_set1_epi16(7258))), 4);
            __m128i g = _mm_srai_epi16(_mm_sub_epi16(_mm_sub_epi16(l, _mm_mulhi_epi16(u, _mm_set1_epi16(1410))), _mm_mulhi_epi16(v, _mm_set1_epi16(2925))), 4);
            __m128i bg = _mm_unpacklo_epi8(_mm_packus_epi16(b, b), _mm_packus_epi16(g, g)), ra = _mm_unpacklo_epi8(_mm_packus_epi16(r, r), _mm_packus_epi16(solid, solid));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out), _mm_unpacklo_epi16(bg, ra));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 16), _mm_unpackhi_epi16(bg, ra));
        }
    }
}

Film::~Film() {
    { std::lock_guard lk(mx_); stop_ = true; }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

bool Film::open() {
    // Delay-loaded: the N editions of Windows come without it.
    for (auto dll : {L"mfplat.dll", L"mfreadwrite.dll"}) if (!LoadLibraryExW(dll, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) return false;
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) return false;
    spare_.resize(10);
    for (auto& f : spare_) f.bgra.resize(kFilmBytes);
    worker_ = std::thread([this] { decode(); });
    return true;
}

void Film::play(int first, int loop, int end) {
    {
        std::lock_guard lk(mx_);
        first_ = first, loop_ = loop, end_ = end;
        order_++;
        wait_ = true;
        while (!ready_.empty()) { spare_.push_back(std::move(ready_.front())); ready_.pop_front(); }
    }
    cv_.notify_all();
}

bool Film::next(double now, Frame& out) {
    std::lock_guard lk(mx_);
    if (ready_.empty() || (wait_ && !rest_ && ready_.size() < 6)) return false; // a small head start
    if (wait_) { wait_ = false; start_ = now - .5 / kFps; shown_ = 0; }
    double at = (now - start_) * kFps;
    // Keep the clock half a frame away from the next picture, so a 60 Hz screen never doubles or skips one.
    start_ += (at - std::floor(at) - .5) * .04 / kFps;
    bool got = false;
    while (!ready_.empty() && shown_ <= at) {
        std::swap(out, ready_.front());
        spare_.push_back(std::move(ready_.front()));
        ready_.pop_front();
        shown_++;
        got = true;
    }
    if (ready_.empty() && at - double(shown_) > 3) start_ = now - double(shown_) / kFps; // fell behind: slow down, don't jump
    if (got) cv_.notify_all();
    return got;
}

void Film::decode() {
    (void)CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL); // the picture keeps its pace on a busy PC
    ComPtr<IMFSourceReader> rd;
    [&] {
        HRSRC r = FindResourceW(nullptr, L"FILM", RT_RCDATA);
        if (!r) return;
        ComPtr<IStream> mem;
        mem.Attach(SHCreateMemStream(static_cast<BYTE*>(LockResource(LoadResource(nullptr, r))), SizeofResource(nullptr, r)));
        ComPtr<IMFByteStream> bytes;
        ComPtr<IMFMediaType> t;
        if (!mem || FAILED(MFCreateMFByteStreamOnStream(mem.Get(), &bytes))) return;
        ComPtr<IMFSourceReader> x;
        if (FAILED(MFCreateSourceReaderFromByteStream(bytes.Get(), nullptr, &x)) || FAILED(MFCreateMediaType(&t))) return;
        t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        if (SUCCEEDED(x->SetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, t.Get()))) rd = x;
    }();
    unsigned order = 0;
    int want = 0;                                 // next frame to hand out
    auto seek = [&](int f) {
        PROPVARIANT p;
        InitPropVariantFromInt64(LONGLONG(f) * 10000000 / 60, &p);
        if (rd) rd->SetCurrentPosition(GUID_NULL, p);
        want = f;
    };
    for (;;) {
        Frame f;
        int first, loop, end;
        {
            std::unique_lock lk(mx_);
            cv_.wait(lk, [&] { return stop_ || order != order_ || (!rest_ && !spare_.empty()); });
            if (stop_) break;
            first = first_, loop = loop_, end = end_;
            bool fresh = order != order_;
            order = order_;
            if (fresh) { rest_ = false; lk.unlock(); seek(first); continue; }
            f = std::move(spare_.front());
            spare_.pop_front();
        }
        f.bgra.resize(kFilmBytes); // the first swap brings an empty one
        bool ok = false;
        while (rd && !ok) {
            DWORD flags = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> s;
            if (FAILED(rd->ReadSample(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, nullptr, &flags, &ts, &s)) || (flags & (MF_SOURCE_READERF_ENDOFSTREAM | MF_SOURCE_READERF_ERROR))) break;
            int id = int((ts * 60 + 5000000) / 10000000);
            if (!s || id < want) continue;        // on the way from the key frame
            ComPtr<IMFMediaBuffer> b;
            BYTE* p = nullptr;
            DWORD size = 0;
            if (FAILED(s->GetBufferByIndex(0, &b)) || FAILED(b->Lock(&p, nullptr, &size))) break;
            if (size < kFilmBytes * 3 / 8) { b->Unlock(); break; }
            to_bgra(p, f.bgra.data());
            b->Unlock();
            want = f.id = id;
            ok = true;
        }
        want++;
        bool again = ok && want >= end && loop >= 0;
        {
            std::lock_guard lk(mx_);
            if (order == order_ && ok) ready_.push_back(std::move(f));
            else spare_.push_back(std::move(f));
            if (order == order_ && !again) rest_ = !ok || want >= end; // broken or over: keep the last picture
        }
        if (again) seek(loop);
    }
    rd.Reset();
    CoUninitialize();
}
