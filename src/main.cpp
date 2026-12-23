// Yuppi: global hotkey -> popup -> type -> Enter.
#include <windows.h>
#include <windowsx.h>
#include <DispatcherQueue.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dwrite.h>
#include <dxgi1_3.h>
#include <propkey.h>
#include <propvarutil.h>
#include <shellapi.h>
#include <shlobj.h>
#include <windows.ui.composition.interop.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.Numerics.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Composition.Desktop.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <optional>
#include <thread>
#include "actions.h"
#include "apps.h"
#include "engine.h"
#include "fuzzy.h"
#include "update.h"
using Microsoft::WRL::ComPtr;
namespace wuc = winrt::Windows::UI::Composition;
using winrt::Windows::Foundation::Numerics::float2;
using winrt::Windows::Foundation::Numerics::float3;

// ---------------------------------------------------------------- constants

// In DIPs. The window is larger than the panel by kEdge on each side so the spring can overshoot.
constexpr float kWidth = 680, kBar = 68, kRow = 50, kHead = 30, kView = 440, kFoot = 40, kPad = 10;
constexpr float kRadius = 28, kEdge = 8, kFull = kBar + kView + kFoot;
constexpr int kPage = 8;
constexpr wchar_t kClass[] = L"YuppiLauncher";
enum : UINT { WM_RESULTS = WM_APP + 1, WM_ICON, WM_INFO, WM_INDEX, WM_UPDATE, WM_TRAY, WM_SHOWME, WM_CHANGED };
enum : UINT { ID_OPEN = 1, ID_AUTOSTART, ID_UPDATE, ID_ADMIN, ID_QUIT, ID_HOTKEY = 100 };
enum : UINT { DO_OPEN = 1, DO_ADMIN, DO_WITH, DO_REVEAL, DO_TERMINAL, DO_COPY, DO_CUT, DO_PATH, DO_RENAME, DO_RECYCLE, DO_DELETE, DO_UNINSTALL, DO_PROPERTIES };
enum : UINT_PTR { TIMER_CARET = 1, TIMER_UPDATE, TIMER_FIT, TIMER_BAR };

struct Hotkey { UINT mod; const wchar_t* de; const wchar_t* en; };
constexpr Hotkey kHotkeys[] = {
    {MOD_ALT, L"Alt+Leertaste", L"Alt+Space"},
    {MOD_CONTROL, L"Strg+Leertaste", L"Ctrl+Space"},
    {MOD_CONTROL | MOD_SHIFT, L"Strg+Umschalt+Leertaste", L"Ctrl+Shift+Space"},
    {MOD_ALT | MOD_SHIFT, L"Alt+Umschalt+Leertaste", L"Alt+Shift+Space"},
};

static const bool g_de = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_GERMAN;
static const wchar_t* T(const wchar_t* de, const wchar_t* en) { return g_de ? de : en; }

enum class Kind { App, File, Folder, Web };
struct Item {
    Kind kind;
    std::wstring title, sub, target;
    bool similar = false;  // found despite typos
};
struct Results {
    uint64_t seq = 0;
    std::vector<Item> items;
    uint64_t total = 0;
    double ms = 0;
};
struct Icon {
    std::wstring key;
    UINT size = 0;
    std::vector<BYTE> bgra;
};
struct Info { // shown at the right end of a row
    std::wstring path, date, size;
    bool fresh = false;
};

// ---------------------------------------------------------------- state

static HWND g_wnd;
static std::wstring g_data;                 // %LOCALAPPDATA%\Yuppi
static yuppi::Engine* g_engine;
static std::atomic<bool> g_index_dirty;

static std::wstring g_text;                 // query being edited
static size_t g_caret, g_anchor;
static bool g_caret_on = true;
static std::optional<Item> g_rename;       // the search bar holds its new name
static std::wstring g_before_rename;        // the query to go back to
static Results g_res;
static uint64_t g_seq;                      // last query sent
static int g_sel, g_hotkey = -1;
static std::vector<float> g_y;              // top of each row inside the list
static std::vector<std::pair<float, const wchar_t*>> g_heads;
static float g_list, g_scroll;              // list height, scroll position
static std::optional<UINT> g_enter;         // Enter pressed before its results arrived
static bool g_bar_hot;                      // mouse is over the scroll bar
static float g_bar;                         // 0 = thin, 1 = thick
static std::optional<float> g_drag;         // where on the thumb it was grabbed
static POINT g_mouse{-1, -1};
static Update g_update;
static bool g_update_ready, g_update_busy;
static bool g_pin;                          // --pin: for screenshots, neither takes focus nor hides when it is lost

static std::mutex g_mx;                     // guards the block below
static std::condition_variable g_search_cv, g_icon_cv;
static std::wstring g_job_text;
static uint64_t g_job_seq, g_job_done;
static bool g_stop, g_reload_apps = true;
static std::deque<std::pair<std::wstring, UINT>> g_icon_jobs; // "key|path" and pixels, or a path and 0 for its info
static Usage g_usage;

static ComPtr<ID2D1Factory1> g_d2d;
static ComPtr<IDWriteFactory> g_dw;
static ComPtr<ID2D1DeviceContext> g_dc;
static ComPtr<IDXGISwapChain1> g_swap;
static ComPtr<ID2D1SolidColorBrush> g_brush;
static ComPtr<ID2D1StrokeStyle1> g_round;
static ComPtr<IDWriteTextFormat> g_f_query, g_f_title, g_f_sub, g_f_head, g_f_key;
static std::unordered_map<std::wstring, ComPtr<ID2D1Bitmap>> g_icons; // null while loading
static std::unordered_map<std::wstring, Info> g_infos;

// Panel, selection and motion live in the system compositor, so animating costs this process nothing.
static struct {
    wuc::Compositor c{nullptr};
    wuc::Desktop::DesktopWindowTarget target{nullptr};
    wuc::ContainerVisual root{nullptr}, stage{nullptr}, list{nullptr};
    wuc::SpriteVisual pill{nullptr}, content{nullptr};
    wuc::CompositionRoundedRectangleGeometry shape{nullptr};
    float height = 0;
} g_ui;

static float scale() { return GetDpiForWindow(g_wnd) / 96.f; }

// ---------------------------------------------------------------- search thread

static bool same_app_shortcut(const std::wstring& path) { // already listed as an app
    std::wstring p = fold(path);
    return p.ends_with(L".lnk") && p.find(L"\\start menu\\programs\\") != p.npos;
}

static void search_loop() {
    (void)CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    std::vector<App> apps;
    for (;;) {
        std::wstring text;
        uint64_t seq;
        bool reload;
        {
            std::unique_lock lk(g_mx);
            g_search_cv.wait(lk, [] { return g_stop || g_reload_apps || g_job_seq != g_job_done; });
            if (g_stop) break;
            text = g_job_text;
            seq = g_job_seq;
            reload = apps.empty() || (g_reload_apps && g_job_seq == g_job_done);
            if (reload) g_reload_apps = false;
        }
        if (reload) apps = list_apps();

        auto res = std::make_unique<Results>();
        res->seq = seq;
        size_t b = text.find_first_not_of(L' '), e = text.find_last_not_of(L' ');
        std::wstring q = b == text.npos ? L"" : text.substr(b, e - b + 1);
        if (!q.empty()) {
            auto found = g_engine->search(q);
            res->total = found.total;
            res->ms = found.ms;

            std::wstring fq = fold(q);
            std::vector<std::pair<int, const App*>> hit;
            std::vector<Item> files, similar;
            {
                std::lock_guard lk(g_mx);
                for (auto& a : apps)
                    if (int s = match_name(a.name, a.folded, fq)) hit.push_back({s + 20 * std::min(g_usage.count(a.target), 20), &a});
                for (auto& h : found.hits)
                    if (!same_app_shortcut(h.path))
                        (h.fuzzy ? similar : files).push_back({h.is_dir ? Kind::Folder : Kind::File, h.name, std::filesystem::path(h.path).parent_path().native(), h.path, h.fuzzy});
                // ponytail: only lifts used files that made the engine's top 50
                std::ranges::stable_sort(files, std::greater{}, [](const Item& i) { return g_usage.count(i.target); });
            }
            std::ranges::stable_sort(hit, std::greater{}, [](auto& p) { return p.first; });
            res->total += hit.size();
            if (hit.size() > 6) hit.resize(6);
            for (auto& [s, a] : hit) res->items.push_back({Kind::App, a->name, L"App", a->target});
            if (hit.empty()) { // maybe a typo
                std::vector<std::pair<int, const App*>> close;
                for (auto& a : apps)
                    if (int s = yuppi::fuzzy_score(a.name, q)) close.push_back({s, &a});
                std::ranges::stable_sort(close, std::greater{}, [](auto& p) { return p.first; });
                if (close.size() > 4) close.resize(4);
                for (size_t i = close.size(); i--;) similar.insert(similar.begin(), {Kind::App, close[i].second->name, L"App", close[i].second->target, true});
            }
            std::ranges::move(files, std::back_inserter(res->items));
            std::ranges::move(similar, std::back_inserter(res->items));
            res->items.push_back({Kind::Web, T(L"Im Web suchen: ", L"Search the web: ") + q, L"google.com", q});
        }
        {
            std::lock_guard lk(g_mx);
            g_job_done = seq;
        }
        if (PostMessageW(g_wnd, WM_RESULTS, 0, LPARAM(res.get()))) res.release();
    }
    CoUninitialize();
}

static void send_query() {
    {
        std::lock_guard lk(g_mx);
        g_job_text = g_text;
        g_job_seq = ++g_seq;
    }
    g_search_cv.notify_one();
}

// ---------------------------------------------------------------- icon thread

static std::wstring icon_key(const Item& i) {
    if (i.kind == Kind::App) return i.target;
    if (i.kind == Kind::Folder) return L"<dir>";
    std::wstring ext = fold(std::filesystem::path(i.title).extension().native());
    for (auto own : {L".exe", L".lnk", L".ico", L".url", L".msc", L".cpl", L".scr"})
        if (ext == own) return i.target;
    return L"*" + ext;
}

static std::wstring when(const FILETIME& utc) {
    SYSTEMTIME t, now;
    FILETIME a, b;
    GetLocalTime(&now);
    if (!FileTimeToSystemTime(&utc, &t) || !SystemTimeToTzSpecificLocalTime(nullptr, &t, &t) || !SystemTimeToFileTime(&t, &a) || !SystemTimeToFileTime(&now, &b)) return {};
    auto day = [](const FILETIME& f) { return int64_t((uint64_t(f.dwHighDateTime) << 32 | f.dwLowDateTime) / 864000000000); };
    int64_t ago = day(b) - day(a);
    wchar_t date[64] = L"", time[64] = L"";
    GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, &t, nullptr, date, 64, nullptr);
    GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &t, nullptr, time, 64);
    return std::wstring(ago == 0 ? T(L"Heute", L"Today") : ago == 1 ? T(L"Gestern", L"Yesterday") : date) + L", " + time;
}

static void load_info(std::wstring path) {
    auto info = std::make_unique<Info>();
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) {
        info->date = when(d.ftLastWriteTime);
        wchar_t size[32] = L"";
        if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) StrFormatByteSizeW(LONGLONG(uint64_t(d.nFileSizeHigh) << 32 | d.nFileSizeLow), size, 32);
        info->size = size;
    }
    info->path = std::move(path);
    info->fresh = true;
    if (PostMessageW(g_wnd, WM_INFO, 0, LPARAM(info.get()))) info.release();
}

static void icon_loop() {
    (void)CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    for (;;) {
        std::pair<std::wstring, UINT> job;
        {
            std::unique_lock lk(g_mx);
            g_icon_cv.wait(lk, [] { return g_stop || !g_icon_jobs.empty(); });
            if (g_stop) break;
            job = std::move(g_icon_jobs.front());
            g_icon_jobs.pop_front();
        }
        if (!job.second) { load_info(std::move(job.first)); continue; }
        auto icon = std::make_unique<Icon>();
        size_t bar = job.first.find(L'|');
        icon->key = job.first.substr(0, bar);
        std::wstring path = job.first.substr(bar + 1);
        ComPtr<IShellItemImageFactory> f;
        HBITMAP bmp = nullptr;
        SIZE want{LONG(job.second), LONG(job.second)};
        if (SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&f))) &&
            SUCCEEDED(f->GetImage(want, SIIGBF_ICONONLY, &bmp))) {
            BITMAPINFO bi{};
            bi.bmiHeader = {sizeof(BITMAPINFOHEADER), want.cx, -want.cy, 1, 32, BI_RGB};
            icon->size = job.second;
            icon->bgra.resize(size_t(want.cx) * want.cy * 4);
            HDC dc = GetDC(nullptr);
            if (!GetDIBits(dc, bmp, 0, want.cy, icon->bgra.data(), &bi, DIB_RGB_COLORS)) icon->size = 0;
            ReleaseDC(nullptr, dc);
            DeleteObject(bmp);
            bool alpha = false;
            for (size_t i = 3; i < icon->bgra.size(); i += 4) alpha |= icon->bgra[i] != 0;
            if (!alpha) for (size_t i = 3; i < icon->bgra.size(); i += 4) icon->bgra[i] = 255;
        }
        if (PostMessageW(g_wnd, WM_ICON, 0, LPARAM(icon.get()))) icon.release();
    }
    CoUninitialize();
}

static ID2D1Bitmap* icon_for(const Item& i) {
    std::wstring key = icon_key(i);
    auto [it, fresh] = g_icons.try_emplace(key);
    if (fresh) {
        {
            std::lock_guard lk(g_mx);
            g_icon_jobs.push_back({key + L"|" + i.target, UINT(32 * scale() + .5f)});
        }
        g_icon_cv.notify_one();
    }
    return it->second.Get();
}

// What was known stays visible until the fresh values arrive.
static const Info& info_for(const Item& i) {
    Info& info = g_infos[i.target];
    if (!info.fresh) {
        info.fresh = true; // asked for
        {
            std::lock_guard lk(g_mx);
            g_icon_jobs.push_back({i.target, 0});
        }
        g_icon_cv.notify_one();
    }
    return info;
}

// ---------------------------------------------------------------- drawing

static void drop_device() {
    g_icons.clear();
    if (g_ui.content) g_ui.content.Brush(nullptr);
    g_brush.Reset(); g_swap.Reset(); g_dc.Reset();
}

static bool motion() {
    BOOL on = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &on, 0);
    return on;
}

static void make_scene() {
    DispatcherQueueOptions o{sizeof o, DQTYPE_THREAD_CURRENT, DQTAT_COM_NONE};
    static winrt::Windows::System::DispatcherQueueController queue{nullptr};
    winrt::check_hresult(CreateDispatcherQueueController(o, reinterpret_cast<ABI::Windows::System::IDispatcherQueueController**>(winrt::put_abi(queue))));
    auto& u = g_ui;
    u.c = wuc::Compositor();
    winrt::check_hresult(u.c.as<ABI::Windows::UI::Composition::Desktop::ICompositorDesktopInterop>()->CreateDesktopWindowTarget(
        g_wnd, TRUE, reinterpret_cast<ABI::Windows::UI::Composition::Desktop::IDesktopWindowTarget**>(winrt::put_abi(u.target))));
    u.root = u.c.CreateContainerVisual();
    u.stage = u.c.CreateContainerVisual();
    u.stage.Offset({kEdge, kEdge, 0});
    u.stage.Size({kWidth, kFull});
    u.stage.CenterPoint({kWidth / 2, kBar / 2, 0});
    u.target.Root(u.root);
    u.root.Children().InsertAtTop(u.stage);

    u.shape = u.c.CreateRoundedRectangleGeometry();
    u.shape.CornerRadius({kRadius, kRadius});
    u.shape.Size({kWidth, kBar});
    auto follow = [&](auto const& target, const wchar_t* prop, const wchar_t* how) {
        auto e = u.c.CreateExpressionAnimation(how);
        e.SetReferenceParameter(L"s", u.shape);
        target.StartAnimation(prop, e);
    };

    auto panel = u.c.CreateContainerVisual();
    panel.Size({kWidth, kFull});
    panel.Clip(u.c.CreateGeometricClip(u.shape));
    u.stage.Children().InsertAtTop(panel);
    auto layer = [&](wuc::CompositionBrush const& b) {
        auto v = u.c.CreateSpriteVisual();
        v.Size({kWidth, kFull});
        v.Brush(b);
        panel.Children().InsertAtTop(v);
        return v;
    };
    auto fill = u.c.CreateLinearGradientBrush();
    fill.EndPoint({0, 1});
    fill.ColorStops().Append(u.c.CreateColorGradientStop(0, {0xFF, 0x26, 0x26, 0x2A}));
    fill.ColorStops().Append(u.c.CreateColorGradientStop(1, {0xFF, 0x18, 0x18, 0x1B}));
    layer(fill);

    u.list = u.c.CreateContainerVisual();
    u.list.Offset({0, kBar, 0});
    u.list.Size({kWidth, kView});
    u.list.Clip(u.c.CreateInsetClip());
    panel.Children().InsertAtTop(u.list);
    u.pill = u.c.CreateSpriteVisual();
    u.pill.Size({kWidth - 2 * kPad, kRow});
    u.pill.Brush(u.c.CreateColorBrush({0x24, 255, 255, 255}));
    auto round = u.c.CreateRoundedRectangleGeometry();
    round.CornerRadius({14, 14});
    round.Size(u.pill.Size());
    u.pill.Clip(u.c.CreateGeometricClip(round));
    u.list.Children().InsertAtTop(u.pill);
    u.content = layer(nullptr);

    // A lit rim, brighter at the top, gives the panel its edge.
    auto rim = u.c.CreateShapeVisual();
    rim.Size({kWidth, kFull});
    auto edge = u.c.CreateRoundedRectangleGeometry();
    edge.Offset({.5f, .5f});
    edge.CornerRadius({kRadius - .5f, kRadius - .5f});
    follow(edge, L"Size", L"s.Size - Vector2(1, 1)");
    auto line = u.c.CreateSpriteShape(edge);
    auto light = u.c.CreateLinearGradientBrush();
    light.EndPoint({0, 1});
    light.ColorStops().Append(u.c.CreateColorGradientStop(0, {0x5C, 255, 255, 255}));
    light.ColorStops().Append(u.c.CreateColorGradientStop(1, {0x1C, 255, 255, 255}));
    line.StrokeBrush(light);
    line.StrokeThickness(1);
    rim.Shapes().Append(line);
    u.stage.Children().InsertAtTop(rim);
}

template <class A> static A spring(A a, int ms) {
    a.DampingRatio(.86f);
    a.Period(std::chrono::milliseconds(ms));
    return a;
}

static void place_pill(bool glide) {
    bool on = g_sel < int(g_y.size());
    g_ui.pill.IsVisible(on);
    if (!on) return;
    float3 to{kPad, g_y[g_sel] - g_scroll, 0};
    g_ui.pill.StopAnimation(L"Offset");
    if (!glide || !motion()) { g_ui.pill.Offset(to); return; }
    auto a = spring(g_ui.c.CreateSpringVector3Animation(), 32);
    a.FinalValue(to);
    g_ui.pill.StartAnimation(L"Offset", a);
}

static ComPtr<IDWriteTextFormat> font(float size, DWRITE_FONT_WEIGHT w, const wchar_t* face) {
    ComPtr<IDWriteTextFormat> f;
    g_dw->CreateTextFormat(face, nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"", &f);
    if (!f) return f;
    f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    return f;
}

static bool make_device() {
    if (g_dc) return true;
    ComPtr<ID3D11Device> d3d;
    HRESULT hr = E_FAIL;
    for (auto type : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP})
        if (SUCCEEDED(hr = D3D11CreateDevice(nullptr, type, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &d3d, nullptr, nullptr))) break;
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<ID2D1Device> dev;
    ComPtr<IDXGIFactory2> fac;
    if (FAILED(hr) || FAILED(d3d.As(&dxgi)) || FAILED(g_d2d->CreateDevice(dxgi.Get(), &dev)) ||
        FAILED(dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &g_dc)) ||
        FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&fac)))) { drop_device(); return false; }
    // Always full height; the panel shape clips it, so results appear without a buffer resize.
    float s = scale();
    winrt::com_ptr<ABI::Windows::UI::Composition::ICompositionSurface> surf;
    DXGI_SWAP_CHAIN_DESC1 d{};
    d.Width = UINT(kWidth * s + .5f);
    d.Height = UINT(kFull * s + .5f);
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 2;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    d.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    if (FAILED(fac->CreateSwapChainForComposition(d3d.Get(), &d, nullptr, &g_swap)) ||
        FAILED(g_ui.c.as<ABI::Windows::UI::Composition::ICompositorInterop>()->CreateCompositionSurfaceForSwapChain(g_swap.Get(), surf.put())) ||
        FAILED(g_dc->CreateSolidColorBrush({1, 1, 1, 1}, &g_brush))) { drop_device(); return false; }
    auto brush = g_ui.c.CreateSurfaceBrush(surf.as<wuc::ICompositionSurface>());
    brush.Stretch(wuc::CompositionStretch::Fill);
    g_ui.content.Brush(brush);
    g_ui.root.Scale({s, s, 1});
    g_dc->SetDpi(96 * s, 96 * s);
    g_dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE); // ClearType needs an opaque target
    return true;
}

static ComPtr<IDWriteTextLayout> layout(std::wstring_view s, IDWriteTextFormat* f, float w, float h, bool path = false) {
    ComPtr<IDWriteTextLayout> l;
    g_dw->CreateTextLayout(s.data(), UINT32(s.size()), f, std::max(w, 0.f), h, &l);
    if (l) {
        ComPtr<IDWriteInlineObject> dots;
        g_dw->CreateEllipsisTrimmingSign(f, &dots);
        // Paths lose their middle, never the folder the file is in.
        DWRITE_TRIMMING t{DWRITE_TRIMMING_GRANULARITY_CHARACTER, path ? UINT32(L'\\') : 0, path ? 1u : 0u};
        l->SetTrimming(&t, dots.Get());
    }
    return l;
}

static void text(std::wstring_view s, IDWriteTextFormat* f, float x, float y, float w, float h, D2D1_COLOR_F c, bool path = false, const std::wstring& mark = {}) {
    auto l = layout(s, f, w, h, path);
    if (!l) return;
    if (!mark.empty()) { // heavier where the query matches
        std::wstring in = fold(s);
        for (size_t i = 0; i < mark.size();) {
            size_t e = std::min(mark.find(L' ', i), mark.size());
            size_t at = e > i ? in.find(mark.substr(i, e - i)) : in.npos;
            if (at != in.npos) l->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, {UINT32(at), UINT32(e - i)});
            i = e + 1;
        }
    }
    g_brush->SetColor(c);
    g_dc->DrawTextLayout({x, y}, l.Get(), g_brush.Get(), D2D1_DRAW_TEXT_OPTIONS(D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT | D2D1_DRAW_TEXT_OPTIONS_CLIP));
}

static std::wstring number(uint64_t n) {
    std::wstring s = std::to_wstring(n);
    for (int i = int(s.size()) - 3; i > 0; i -= 3) s.insert(size_t(i), 1, g_de ? L'.' : L',');
    return s;
}

static std::wstring footer() {
    if (g_rename) return T(L"Neuen Namen eingeben", L"Type the new name");
    if (g_update_busy) return T(L"Update wird geladen…", L"Downloading update…");
    if (g_update_ready) return T(L"Update ", L"Update ") + g_update.version + T(L" ist da, hier klicken", L" is ready, click here");
    auto st = g_engine->status();
    if (!st.ready) return T(L"Index wird aufgebaut… ", L"Building index… ") + number(st.items);
    wchar_t ms[32];
    swprintf_s(ms, L"%.1f ms", g_res.ms);
    if (g_de) std::replace(ms, ms + wcslen(ms), L'.', L',');
    auto similar = std::ranges::count_if(g_res.items, [](auto& i) { return i.similar; });
    return (g_res.total || !similar ? number(g_res.total) + T(L" Treffer · ", L" results · ") : T(L"Ähnliche Treffer: ", L"Similar results: ") + number(uint64_t(similar)) + L" · ") + ms + (st.indexing ? T(L" · Index wird ergänzt", L" · still indexing") : L"");
}

static bool any() { return !g_res.items.empty(); }
static float view() { return std::min(g_list, kView); }
static float height() { return any() ? kBar + view() + kFoot : kBar; }

struct Thumb { float top, len; }; // below the bar, in DIPs
static Thumb thumb() {
    float room = view() - 16, len = std::max(28.f, room * view() / g_list);
    return {kBar + 8 + (room - len) * g_scroll / std::max(1.f, g_list - view()), len};
}

static void arrange() {
    g_y.clear();
    g_heads.clear();
    float y = 0;
    int last = -1;
    for (auto& i : g_res.items) {
        int group = i.kind == Kind::Web ? 3 : i.similar ? 2 : i.kind == Kind::App ? 0 : 1;
        if (group != last) {
            const wchar_t* names[] = {L"Apps", T(L"Dateien und Ordner", L"Files and folders"), T(L"Ähnliche Treffer", L"Similar results"), L"Web"};
            g_heads.push_back({y, names[group]});
            y += kHead;
            last = group;
        }
        g_y.push_back(y);
        y += kRow;
    }
    g_list = y + kPad;
}

// Draws "Label [key]" ending at x and returns where the next one ends.
static float hint(float x, float y, const wchar_t* label, const wchar_t* key) {
    auto l = layout(label, g_f_sub.Get(), 300, kFoot), k = layout(key, g_f_key.Get(), 300, 20);
    if (!l || !k) return x;
    DWRITE_TEXT_METRICS lm, km;
    l->GetMetrics(&lm);
    k->GetMetrics(&km);
    float w = std::max(22.f, std::ceil(km.width) + 12);
    g_brush->SetColor({1, 1, 1, .10f});
    g_dc->FillRoundedRectangle({{x - w, y + 10, x, y + 30}, 6, 6}, g_brush.Get());
    g_brush->SetColor({1, 1, 1, .72f});
    g_dc->DrawTextLayout({x - w + (w - km.width) / 2, y + 10}, k.Get(), g_brush.Get());
    g_brush->SetColor({1, 1, 1, .64f});
    g_dc->DrawTextLayout({x - w - 7 - lm.width, y}, l.Get(), g_brush.Get());
    return x - w - 7 - lm.width - 18;
}

static void paint() {
    if (!make_device()) return;
    constexpr D2D1_COLOR_F white{1, 1, 1, .95f}, dim{1, 1, 1, .64f}, faint{1, 1, 1, .08f}, accent{1, .50f, .36f, 1};
    ComPtr<IDXGISurface> surf;
    ComPtr<ID2D1Bitmap1> target;
    if (FAILED(g_swap->GetBuffer(0, IID_PPV_ARGS(&surf)))) return drop_device();
    float s = scale();
    auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, {DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED}, 96 * s, 96 * s);
    if (FAILED(g_dc->CreateBitmapFromDxgiSurface(surf.Get(), &props, &target))) return drop_device();
    g_dc->SetTarget(target.Get());
    g_dc->BeginDraw();
    g_dc->Clear({0, 0, 0, 0});

    auto glass = [&](float x, float y, float r, float w, D2D1_COLOR_F c) {
        g_brush->SetColor(c);
        g_dc->DrawEllipse({{x, y}, r, r}, g_brush.Get(), w);
        float a = r * .72f, b = r * 1.55f;
        g_dc->DrawLine({x + a, y + a}, {x + b, y + b}, g_brush.Get(), w, g_round.Get());
    };
    glass(33, kBar / 2 - 2, 8.5f, 2.4f, {1, 1, 1, .7f});

    // query with selection and caret, scrolled so the caret stays visible
    constexpr float qx = 62, qw = kWidth - qx - 28;
    if (g_text.empty()) text(T(L"Apps, Dateien und Ordner suchen", L"Search apps, files and folders"), g_f_query.Get(), qx, 0, qw, kBar, {1, 1, 1, .5f});
    ComPtr<IDWriteTextLayout> ql;
    g_dw->CreateTextLayout(g_text.data(), UINT32(g_text.size()), g_f_query.Get(), 100000, kBar, &ql);
    if (ql) {
        auto at = [&](size_t i) {
            float x = 0, y = 0;
            DWRITE_HIT_TEST_METRICS m;
            ql->HitTestTextPosition(UINT32(i), FALSE, &x, &y, &m);
            return x;
        };
        float cx = at(g_caret), off = std::max(0.f, cx - qw + 2);
        g_dc->PushAxisAlignedClip({qx - 1, 0, qx + qw + 2, kBar}, D2D1_ANTIALIAS_MODE_ALIASED);
        if (g_caret != g_anchor) {
            float a = at(std::min(g_caret, g_anchor)), b = at(std::max(g_caret, g_anchor));
            g_brush->SetColor({1, .50f, .36f, .32f});
            g_dc->FillRoundedRectangle({{qx + a - off - 1, 17, qx + b - off + 1, kBar - 17}, 5, 5}, g_brush.Get());
        }
        g_brush->SetColor(white);
        g_dc->DrawTextLayout({qx - off, 0}, ql.Get(), g_brush.Get(), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        if (g_caret_on && g_caret == g_anchor) {
            g_brush->SetColor(accent);
            g_dc->FillRoundedRectangle({{qx + cx - off, 20, qx + cx - off + 2, kBar - 20}, 1, 1}, g_brush.Get());
        }
        g_dc->PopAxisAlignedClip();
    }

    if (g_text.empty() && g_hotkey >= 0) hint(kWidth - 24, (kBar - kFoot) / 2, L"", T(kHotkeys[g_hotkey].de, kHotkeys[g_hotkey].en));

    if (any()) {
        std::wstring mark = fold(g_rename ? g_before_rename : g_text);
        g_brush->SetColor(faint);
        g_dc->FillRectangle({kPad * 2, kBar - 1, kWidth - kPad * 2, kBar}, g_brush.Get());
        g_dc->PushAxisAlignedClip({0, kBar, kWidth, kBar + view()}, D2D1_ANTIALIAS_MODE_ALIASED);
        for (auto& [hy, name] : g_heads)
            text(name, g_f_head.Get(), 24, kBar + hy - g_scroll + 4, 300, kHead - 4, dim);
        for (size_t i = 0; i < g_y.size(); i++) {
            float y = kBar + g_y[i] - g_scroll;
            if (y + kRow < kBar || y > kBar + view()) continue;
            const Item& it = g_res.items[i];
            if (it.kind == Kind::Web) glass(37, y + 23, 7.5f, 2.2f, accent);
            else if (auto* bmp = icon_for(it)) g_dc->DrawBitmap(bmp, {24, y + 9, 56, y + 41}, 1, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            else { // still loading
                g_brush->SetColor({1, 1, 1, .07f});
                g_dc->FillRoundedRectangle({{27, y + 12, 53, y + 38}, 7, 7}, g_brush.Get());
            }
            constexpr float tx = 70, tw = kWidth - tx - 28;
            if (it.kind == Kind::App || it.kind == Kind::Web) {
                text(it.title, g_f_title.Get(), tx, y, tw, kRow, white, false, it.kind == Kind::App ? mark : std::wstring());
            } else {
                constexpr float iw = 118, lw = tw - iw - 16;
                text(it.title, g_f_title.Get(), tx, y + 5, lw, 22, white, false, mark);
                text(it.sub, g_f_sub.Get(), tx, y + 26, lw, 18, dim, true);
                const Info& info = info_for(it);
                g_brush->SetColor(dim);
                for (auto& [line, ly] : {std::pair(&info.date, y + 7), std::pair(&info.size, y + 26)})
                    if (auto l = layout(*line, g_f_sub.Get(), iw, 18)) {
                        l->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                        g_dc->DrawTextLayout({tx + tw - iw, ly}, l.Get(), g_brush.Get());
                    }
            }
        }
        if (g_list > view()) {
            auto [y, len] = thumb();
            float thick = 3 + 4 * g_bar, right = kWidth - 4;
            g_brush->SetColor({1, 1, 1, .06f * g_bar});
            g_dc->FillRoundedRectangle({{right - thick, kBar + 8, right, kBar + view() - 8}, thick / 2, thick / 2}, g_brush.Get());
            g_brush->SetColor({1, 1, 1, .25f + (g_drag ? .35f : .2f) * g_bar});
            g_dc->FillRoundedRectangle({{right - thick, y, right, y + len}, thick / 2, thick / 2}, g_brush.Get());
        }
        g_dc->PopAxisAlignedClip();
        float fy = kBar + view();
        g_brush->SetColor(faint);
        g_dc->FillRectangle({kPad * 2, fy, kWidth - kPad * 2, fy + 1}, g_brush.Get());
        text(footer(), g_f_sub.Get(), 24, fy, 330, kFoot, g_update_ready || g_rename ? accent : dim);
        float x = hint(kWidth - 22, fy, g_rename ? T(L"Umbenennen", L"Rename") : T(L"Öffnen", L"Open"), L"Enter");
        if (g_rename) hint(x, fy, T(L"Abbrechen", L"Cancel"), L"Esc");
        else if (g_res.items[g_sel].kind != Kind::Web) hint(x, fy, T(L"Im Ordner zeigen", L"Show in folder"), T(L"Strg Enter", L"Ctrl Enter"));
    }
    HRESULT hr = g_dc->EndDraw();
    g_dc->SetTarget(nullptr);
    if (SUCCEEDED(hr)) hr = g_swap->Present(0, 0);
    if (FAILED(hr)) {
        drop_device();
        InvalidateRect(g_wnd, nullptr, FALSE);
    }
}

static void redraw() { InvalidateRect(g_wnd, nullptr, FALSE); }

static void size_window() {
    RECT r;
    GetWindowRect(g_wnd, &r);
    int h = int((g_ui.height + 2 * kEdge) * scale() + .5f);
    if (r.bottom - r.top != h) SetWindowPos(g_wnd, nullptr, 0, 0, r.right - r.left, h, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

static void fit(bool glide) {
    float h = height();
    if (h == g_ui.height) return;
    bool grows = h > g_ui.height;
    g_ui.height = h;
    g_ui.shape.StopAnimation(L"Size");
    if (glide && motion()) {
        auto a = spring(g_ui.c.CreateSpringVector2Animation(), 38);
        a.FinalValue(float2{kWidth, h});
        g_ui.shape.StartAnimation(L"Size", a);
    } else
        g_ui.shape.Size({kWidth, h});
    // The window must cover the panel during the whole animation.
    if (grows || !glide) KillTimer(g_wnd, TIMER_FIT), size_window();
    else SetTimer(g_wnd, TIMER_FIT, 400, nullptr);
}

static void appear() {
    if (!motion()) return;
    using namespace std::chrono_literals;
    auto ease = g_ui.c.CreateCubicBezierEasingFunction({.16f, 1}, {.3f, 1});
    auto fade = g_ui.c.CreateScalarKeyFrameAnimation();
    fade.InsertKeyFrame(0, 0);
    fade.InsertKeyFrame(1, 1, ease);
    fade.Duration(130ms);
    auto grow = g_ui.c.CreateVector3KeyFrameAnimation();
    grow.InsertKeyFrame(0, {.965f, .965f, 1});
    grow.InsertKeyFrame(1, {1, 1, 1}, ease);
    grow.Duration(220ms);
    g_ui.stage.StartAnimation(L"Opacity", fade);
    g_ui.stage.StartAnimation(L"Scale", grow);
}

// ---------------------------------------------------------------- actions

static void end_rename() {
    if (!g_rename) return;
    g_rename.reset();
    g_text = g_before_rename;
    g_anchor = g_caret = g_text.size();
    if (g_res.seq != g_seq) send_query(); // results that came in meanwhile were dropped
    redraw();
}

static void hide() {
    end_rename();
    EndMenu();
    if (g_drag) ReleaseCapture();
    g_bar_hot = false;
    g_bar = 0;
    ShowWindow(g_wnd, SW_HIDE);
    KillTimer(g_wnd, TIMER_CARET);
}

static void show() {
    POINT p;
    GetCursorPos(&p);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST), &mi);
    RECT a = mi.rcWork;
    // First move picks up the monitor's DPI, the second one uses it.
    SetWindowPos(g_wnd, HWND_TOPMOST, a.left, a.top, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
    fit(false);
    int w = int((kWidth + 2 * kEdge) * scale() + .5f), h = int((g_ui.height + 2 * kEdge) * scale() + .5f);
    SetWindowPos(g_wnd, HWND_TOPMOST, a.left + (a.right - a.left - w) / 2, a.top + (a.bottom - a.top) / 5 - int(kEdge * scale()), w, h, SWP_NOACTIVATE);
    g_anchor = 0;              // keep the last query, selected, like Spotlight
    g_caret = g_text.size();
    g_caret_on = true;
    GetCursorPos(&g_mouse);
    paint();
    appear();
    ShowWindow(g_wnd, g_pin ? SW_SHOWNOACTIVATE : SW_SHOW);
    if (!g_pin) SetForegroundWindow(g_wnd);
    SetTimer(g_wnd, TIMER_CARET, std::min(GetCaretBlinkTime(), 60000u), nullptr);
    {
        std::lock_guard lk(g_mx);
        g_reload_apps = true;  // picks up freshly installed apps
    }
    send_query();
}

static std::wstring link_target(const std::wstring& app) { // file behind an app entry, if any
    ComPtr<IShellItem2> it;
    PWSTR s = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHCreateItemFromParsingName(app.c_str(), nullptr, IID_PPV_ARGS(&it))) &&
        SUCCEEDED(it->GetString(PKEY_Link_TargetParsingPath, &s))) out = s;
    CoTaskMemFree(s);
    return out;
}

static std::wstring url_encode(const std::wstring& s) {
    char u[4096];
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), u, sizeof u, nullptr, nullptr);
    std::wstring out;
    for (int i = 0; i < n; i++) {
        BYTE c = BYTE(u[i]);
        if (c < 128 && isalnum(c)) out += wchar_t(c);
        else { wchar_t h[4]; swprintf_s(h, L"%%%02X", c); out += h; }
    }
    return out;
}

static void run(Item it, bool reveal, bool admin) { // own thread: the shell can block for seconds
    (void)CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (reveal && it.kind == Kind::App) it.target = link_target(it.target);
    if (reveal && it.kind != Kind::Web && !it.target.empty()) {
        PIDLIST_ABSOLUTE id = nullptr;
        if (SUCCEEDED(SHParseDisplayName(it.target.c_str(), nullptr, &id, 0, nullptr))) SHOpenFolderAndSelectItems(id, 0, nullptr, 0);
        CoTaskMemFree(id);
    } else if (!reveal) {
        std::wstring file = it.kind == Kind::Web ? L"https://www.google.com/search?q=" + url_encode(it.target) : it.target, args, dir;
        if (it.kind == Kind::File) dir = std::filesystem::path(file).parent_path().native();
        if (g_engine->status().elevated && !admin) { // hand over to Explorer so the app does not inherit admin rights
            args = L"\"" + file + L"\"";
            file = L"explorer.exe";
        }
        SHELLEXECUTEINFOW x{sizeof x};
        x.fMask = SEE_MASK_NOASYNC;
        x.lpVerb = admin ? L"runas" : nullptr;
        x.lpFile = file.c_str();
        x.lpParameters = args.empty() ? nullptr : args.c_str();
        x.lpDirectory = dir.empty() ? nullptr : dir.c_str();
        x.nShow = SW_SHOWNORMAL;
        ShellExecuteExW(&x);
    }
    CoUninitialize();
}

enum : UINT { OPEN = 0, REVEAL = 1, ADMIN = 2 };

static void activate(Item it, UINT how, bool count = true) {
    if (count && it.kind != Kind::Web && how != REVEAL) {
        std::lock_guard lk(g_mx);
        g_usage.bump(it.target);
    }
    AllowSetForegroundWindow(ASFW_ANY);
    hide();
    std::thread(run, std::move(it), how == REVEAL, how == ADMIN).detach();
}

static void activate(UINT how) {
    if (g_res.seq != g_seq) { g_enter = how; return; } // results still belong to an older query
    if (g_sel < int(g_res.items.size())) activate(g_res.items[g_sel], how);
}

static void copy(const std::wstring& s) {
    if (s.empty() || !OpenClipboard(g_wnd)) return;
    EmptyClipboard();
    if (HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, (s.size() + 1) * 2)) {
        memcpy(GlobalLock(h), s.c_str(), (s.size() + 1) * 2);
        GlobalUnlock(h);
        if (!SetClipboardData(CF_UNICODETEXT, h)) GlobalFree(h);
    }
    CloseClipboard();
}

static std::wstring pasted() {
    std::wstring out;
    if (!OpenClipboard(g_wnd)) return out;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT))
        if (auto* p = static_cast<const wchar_t*>(GlobalLock(h))) {
            out.assign(p, wcsnlen(p, std::min<size_t>(GlobalSize(h) / 2, 1000)));
            GlobalUnlock(h);
        }
    CloseClipboard();
    std::erase_if(out, [](wchar_t c) { return c < 32; });
    return out;
}

// ---------------------------------------------------------------- editing

static void edited() {
    g_caret_on = true;
    if (g_rename) return redraw();
    g_enter.reset();
    send_query();
    redraw();
}

static void start_rename(const Item& it) {
    g_rename = it;
    g_before_rename = g_text;
    g_text = it.title;
    size_t dot = it.kind == Kind::File ? it.title.rfind(L'.') : it.title.npos;
    g_anchor = 0;
    g_caret = dot == it.title.npos || !dot ? it.title.size() : dot; // typing keeps the extension
    g_caret_on = true;
    redraw();
}

// Runs in a thread because the shell can show dialogs or wait for a disk, and tells the window what changed.
static void change(const std::wstring& path, std::optional<std::wstring> name, bool for_good = false) {
    std::thread([path, name, for_good] {
        (void)CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        auto what = std::make_unique<std::pair<std::wstring, std::wstring>>(path, L"");
        bool ok = name ? !(what->second = rename_item(g_wnd, path, *name)).empty() : delete_item(g_wnd, path, for_good);
        if (ok && PostMessageW(g_wnd, WM_CHANGED, 0, LPARAM(what.get()))) what.release();
        CoUninitialize();
    }).detach();
}

static void finish_rename() {
    std::wstring path = g_rename->target, was = g_rename->title, name = g_text;
    while (!name.empty() && (name.back() == L' ' || name.back() == L'.')) name.pop_back(); // Windows drops these anyway
    if (name.empty() || name.find_first_of(L"\\/:*?\"<>|") != name.npos) { MessageBeep(MB_ICONWARNING); return; }
    end_rename();
    if (name != was) change(path, name);
}

static bool erase_selection() {
    if (g_caret == g_anchor) return false;
    auto [a, b] = std::minmax(g_caret, g_anchor);
    g_text.erase(a, b - a);
    g_caret = g_anchor = a;
    return true;
}

static void insert(std::wstring_view s) {
    erase_selection();
    if (g_text.size() + s.size() > 1000) return;
    g_text.insert(g_caret, s);
    g_anchor = g_caret += s.size();
    edited();
}

static size_t step(size_t i, int dir, bool word) {
    auto one = [&] {
        i += dir;
        if (i > 0 && i < g_text.size() && IS_LOW_SURROGATE(g_text[i])) i += dir; // never split a pair
    };
    auto more = [&] { return dir < 0 ? i > 0 : i < g_text.size(); };
    auto next = [&] { return g_text[dir < 0 ? i - 1 : i]; };
    if (!more()) return i;
    if (!word) { one(); return i; }
    while (more() && next() == L' ') one();
    while (more() && next() != L' ') one();
    return i;
}

static void select(int i, bool glide = true) {
    int n = int(g_res.items.size());
    if (!n) return;
    g_sel = std::clamp(i, 0, n - 1);
    float was = g_scroll, y = g_y[g_sel];
    bool first = std::ranges::any_of(g_heads, [&](auto& h) { return h.first + kHead == y; });
    g_scroll = std::clamp(g_scroll, y + kRow + kPad - view(), first ? y - kHead : y);
    g_scroll = std::clamp(g_scroll, 0.f, g_list - view());
    place_pill(glide && was == g_scroll);
    SetWindowTextW(g_wnd, (g_res.items[g_sel].title + L", " + g_res.items[g_sel].sub).c_str()); // read out by screen readers
    redraw();
}

static bool key(WPARAM k) {
    bool ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0;
    auto move = [&](size_t to) {
        g_caret = to;
        if (!shift) g_anchor = to;
        g_caret_on = true;
        redraw();
    };
    if (g_rename && (k == VK_DOWN || k == VK_UP || k == VK_NEXT || k == VK_PRIOR)) return true;
    switch (k) {
    case VK_F2:
        if (!g_rename && g_sel < int(g_res.items.size()) && (g_res.items[g_sel].kind == Kind::File || g_res.items[g_sel].kind == Kind::Folder)) start_rename(g_res.items[g_sel]);
        return true;
    case VK_ESCAPE:
        if (g_rename) end_rename();
        else if (g_text.empty()) hide();
        else { g_text.clear(); g_caret = g_anchor = 0; edited(); }
        return true;
    case VK_RETURN: if (g_rename) finish_rename(); else activate(ctrl && shift ? ADMIN : ctrl ? REVEAL : OPEN); return true;
    case VK_DOWN: select(g_sel + 1 < int(g_res.items.size()) ? g_sel + 1 : 0); return true;
    case VK_UP: select(g_sel ? g_sel - 1 : int(g_res.items.size()) - 1); return true;
    case VK_NEXT: select(g_sel + kPage); return true;
    case VK_PRIOR: select(g_sel - kPage); return true;
    case VK_LEFT: move(!shift && g_caret != g_anchor ? std::min(g_caret, g_anchor) : step(g_caret, -1, ctrl)); return true;
    case VK_RIGHT: move(!shift && g_caret != g_anchor ? std::max(g_caret, g_anchor) : step(g_caret, 1, ctrl)); return true;
    case VK_HOME: move(0); return true;
    case VK_END: move(g_text.size()); return true;
    case VK_BACK:
    case VK_DELETE:
        if (!erase_selection()) {
            size_t to = step(g_caret, k == VK_BACK ? -1 : 1, ctrl);
            auto [a, b] = std::minmax(to, g_caret);
            if (a == b) return true;
            g_text.erase(a, b - a);
            g_caret = g_anchor = a;
        }
        edited();
        return true;
    }
    if (!ctrl || GetKeyState(VK_MENU) < 0) return false; // AltGr reports Ctrl+Alt
    switch (k) {
    case 'A': g_anchor = 0; g_caret = g_text.size(); redraw(); return true;
    case 'V': insert(pasted()); return true;
    case 'C':
    case 'X': {
        auto [a, b] = std::minmax(g_caret, g_anchor);
        // The whole query is preselected on open, so Ctrl+C copies the hit unless text was picked by hand.
        if (k == 'C' && !g_rename && b - a == g_text.size() && g_sel < int(g_res.items.size())) copy(g_res.items[g_sel].kind == Kind::App ? g_res.items[g_sel].title : g_res.items[g_sel].target);
        else copy(g_text.substr(a, b - a));
        if (k == 'X' && erase_selection()) edited();
        return true;
    }
    }
    return false;
}

// ---------------------------------------------------------------- settings, tray, update

static std::wstring ini() { return g_data + L"\\settings.ini"; }

static bool set_hotkey(int i) {
    if (!RegisterHotKey(g_wnd, 2, kHotkeys[i].mod | MOD_NOREPEAT, VK_SPACE)) return false;
    // Slot 1 is the live one; the second registration above only proved the combination is free.
    UnregisterHotKey(g_wnd, 2);
    UnregisterHotKey(g_wnd, 1);
    if (!RegisterHotKey(g_wnd, 1, kHotkeys[i].mod | MOD_NOREPEAT, VK_SPACE)) return false;
    g_hotkey = i;
    return true;
}

static void tray(DWORD msg, const wchar_t* balloon = nullptr) {
    NOTIFYICONDATAW n{sizeof n};
    n.hWnd = g_wnd;
    n.uID = 1;
    n.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | (balloon ? NIF_INFO : 0);
    n.uCallbackMessage = WM_TRAY;
    n.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
    std::wstring tip = std::wstring(L"Yuppi") + (g_hotkey >= 0 ? std::wstring(L" (") + T(kHotkeys[g_hotkey].de, kHotkeys[g_hotkey].en) + L")" : L"");
    wcscpy_s(n.szTip, tip.c_str());
    if (balloon) { wcscpy_s(n.szInfoTitle, L"Yuppi"); wcsncpy_s(n.szInfo, balloon, _TRUNCATE); }
    Shell_NotifyIconW(msg, &n);
}

constexpr wchar_t kRun[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static bool autostart() { return RegGetValueW(HKEY_CURRENT_USER, kRun, L"Yuppi", RRF_RT_REG_SZ, nullptr, nullptr, nullptr) == ERROR_SUCCESS; }
static void toggle_autostart() {
    if (autostart()) { RegDeleteKeyValueW(HKEY_CURRENT_USER, kRun, L"Yuppi"); return; }
    std::wstring cmd = L"\"" + exe_path() + L"\" --background";
    RegSetKeyValueW(HKEY_CURRENT_USER, kRun, L"Yuppi", REG_SZ, cmd.c_str(), DWORD((cmd.size() + 1) * 2));
}

static void look_for_update(bool loud) {
    if (g_update_busy) return;
    std::thread([loud] {
        (void)CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        auto u = std::make_unique<Update>();
        Check c = check_update(*u);
        if (PostMessageW(g_wnd, WM_UPDATE, WPARAM(c) | (loud ? 16 : 0), LPARAM(u.get()))) u.release();
    }).detach();
}

static void apply_update() {
    if (g_update_busy) return;
    g_update_busy = true;
    redraw();
    std::thread([u = g_update] { PostMessageW(g_wnd, WM_UPDATE, install_update(u) ? 32 : 33, 0); }).detach();
}

static void restart(const wchar_t* verb) {
    std::wstring exe = exe_path();
    SHELLEXECUTEINFOW x{sizeof x};
    x.lpVerb = verb;
    x.lpFile = exe.c_str();
    x.lpParameters = L"--restarted";
    x.nShow = SW_SHOWNORMAL;
    if (ShellExecuteExW(&x)) DestroyWindow(g_wnd); // stays open if the UAC prompt was declined
}

// The installer that stayed next to an installed Yuppi shows the update and opens Yuppi when asked to.
static bool present_update() {
    std::wstring setup = exe_path();
    setup.replace(setup.rfind(L'\\') + 1, setup.npos, L"YuppiSetup.exe");
    if (GetFileAttributesW(setup.c_str()) == INVALID_FILE_ATTRIBUTES) return false; // portable
    SHELLEXECUTEINFOW x{sizeof x};
    x.lpFile = setup.c_str();
    x.lpParameters = L"--updated";
    x.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&x)) return false;
    DestroyWindow(g_wnd);
    return true;
}

static void menu() {
    HMENU m = CreatePopupMenu(), keys = CreatePopupMenu();
    for (int i = 0; i < int(std::size(kHotkeys)); i++)
        AppendMenuW(keys, MF_STRING | (i == g_hotkey ? MF_CHECKED : 0), ID_HOTKEY + i, T(kHotkeys[i].de, kHotkeys[i].en));
    AppendMenuW(m, MF_STRING, ID_OPEN, T(L"Suche öffnen", L"Open search"));
    AppendMenuW(m, MF_POPUP, UINT_PTR(keys), T(L"Tastenkombination", L"Hotkey"));
    AppendMenuW(m, MF_STRING | (autostart() ? MF_CHECKED : 0), ID_AUTOSTART, T(L"Mit Windows starten", L"Start with Windows"));
    if (!g_engine->status().elevated) AppendMenuW(m, MF_STRING, ID_ADMIN, T(L"Als Admin neu starten (schnellerer Index)", L"Restart as admin (faster index)"));
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_UPDATE, g_update_ready ? T(L"Update installieren", L"Install update") : T(L"Nach Updates suchen", L"Check for updates"));
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, L"Yuppi " TEXT(YUPPI_VERSION));
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_QUIT, T(L"Beenden", L"Quit"));
    POINT p;
    GetCursorPos(&p);
    SetForegroundWindow(g_wnd); // otherwise the menu would not close on an outside click
    UINT cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, g_wnd, nullptr);
    DestroyMenu(m);
    switch (cmd) {
    case ID_OPEN: show(); break;
    case ID_AUTOSTART: toggle_autostart(); break;
    case ID_ADMIN: restart(L"runas"); break;
    case ID_UPDATE: g_update_ready ? apply_update() : look_for_update(true); break;
    case ID_QUIT: DestroyWindow(g_wnd); break;
    default:
        if (cmd >= ID_HOTKEY) {
            int i = int(cmd - ID_HOTKEY);
            if (i == g_hotkey) break;
            if (set_hotkey(i)) {
                WritePrivateProfileStringW(L"yuppi", L"hotkey", std::to_wstring(i).c_str(), ini().c_str());
                tray(NIM_MODIFY);
            } else tray(NIM_MODIFY, T(L"Diese Tastenkombination benutzt schon ein anderes Programm.", L"Another program already uses this hotkey."));
        }
    }
}

static void item_menu(POINT at) {
    if (g_sel >= int(g_res.items.size())) return;
    const Item it = g_res.items[g_sel]; // results may change while the menu is open
    bool admin = g_engine->status().elevated, app = it.kind == Kind::App, web = it.kind == Kind::Web, dir = it.kind == Kind::Folder;
    std::wstring file = app ? link_target(it.target) : web ? L"" : it.target; // Store apps have none
    std::wstring ext = fold(std::filesystem::path(file).extension().native());
    bool runs = !dir && (app || ext == L".exe" || ext == L".bat" || ext == L".cmd" || ext == L".msc" || ext == L".lnk");

    HMENU m = CreatePopupMenu();
    auto add = [&](UINT id, const wchar_t* de, const wchar_t* en) { AppendMenuW(m, MF_STRING, id, T(de, en)); };
    auto line = [&] { AppendMenuW(m, MF_SEPARATOR, 0, nullptr); };
    add(DO_OPEN, L"Öffnen\tEnter", L"Open\tEnter");
    SetMenuDefaultItem(m, DO_OPEN, FALSE);
    if (runs) add(DO_ADMIN, L"Als Administrator ausführen\tStrg+Umschalt+Enter", L"Run as administrator\tCtrl+Shift+Enter");
    if (it.kind == Kind::File && !admin) add(DO_WITH, L"Öffnen mit…", L"Open with…"); // would pass our admin rights on
    if (!file.empty()) add(DO_REVEAL, L"Im Ordner zeigen\tStrg+Enter", L"Show in folder\tCtrl+Enter");
    if (dir && !admin) add(DO_TERMINAL, L"Im Terminal öffnen", L"Open in Terminal");
    if (!app && !web) {
        line();
        add(DO_COPY, L"Kopieren", L"Copy");
        add(DO_CUT, L"Ausschneiden", L"Cut");
    }
    if (!file.empty()) add(DO_PATH, L"Pfad kopieren", L"Copy path");
    if (!app && !web) {
        line();
        add(DO_RENAME, L"Umbenennen\tF2", L"Rename\tF2");
        add(DO_RECYCLE, L"In den Papierkorb", L"Move to Recycle Bin");
        add(DO_DELETE, L"Endgültig löschen…", L"Delete permanently…");
    }
    if (app) {
        line();
        add(DO_UNINSTALL, L"Deinstallieren…", L"Uninstall…");
    }
    if (!file.empty()) {
        line();
        add(DO_PROPERTIES, L"Eigenschaften\tAlt+Enter", L"Properties\tAlt+Enter");
    }
    UINT cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, at.x, at.y, 0, g_wnd, nullptr);
    DestroyMenu(m);

    auto away = [&](auto job) { // leaves the search and works in a thread
        AllowSetForegroundWindow(ASFW_ANY);
        hide();
        std::thread([job] {
            (void)CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            job();
            CoUninitialize();
        }).detach();
    };
    switch (cmd) {
    case DO_OPEN: activate(it, OPEN); break;
    case DO_ADMIN: activate(it, ADMIN); break;
    case DO_REVEAL: activate(it, REVEAL); break;
    case DO_WITH: away([=] { open_with(nullptr, file); }); break;
    case DO_TERMINAL: away([=] { open_terminal(file); }); break;
    case DO_COPY: copy_file(g_wnd, file, false); break;
    case DO_CUT: copy_file(g_wnd, file, true); break;
    case DO_PATH: copy(file); break;
    case DO_RENAME: start_rename(it); break;
    case DO_RECYCLE: change(file, {}); break;
    case DO_DELETE: change(file, {}, true); break;
    case DO_UNINSTALL: activate({Kind::Folder, L"", L"", L"ms-settings:appsfeatures"}, OPEN, false); break;
    case DO_PROPERTIES: hide(); show_properties(file); break;
    }
}

// ---------------------------------------------------------------- window

static D2D1_POINT_2F point(LPARAM l) { return {GET_X_LPARAM(l) / scale() - kEdge, GET_Y_LPARAM(l) / scale() - kEdge}; }
static bool inside(D2D1_POINT_2F p) { return p.x >= 0 && p.x < kWidth && p.y >= 0 && p.y < g_ui.height; }

static int row_at(D2D1_POINT_2F p) {
    if (!inside(p) || p.y < kBar || p.y >= kBar + view()) return -1;
    float y = p.y - kBar + g_scroll;
    for (size_t i = 0; i < g_y.size(); i++)
        if (y >= g_y[i] && y < g_y[i] + kRow) return int(i);
    return -1;
}

static bool on_bar(D2D1_POINT_2F p) { return inside(p) && any() && g_list > view() && p.x >= kWidth - 18 && p.y >= kBar && p.y < kBar + view(); }

static void heat_bar(bool hot) {
    if (hot == g_bar_hot) return;
    g_bar_hot = hot;
    SetTimer(g_wnd, TIMER_BAR, USER_TIMER_MINIMUM, nullptr); // stops itself once the bar has its size
}

static void drag_bar(float y) {
    float len = thumb().len, room = view() - 16 - len;
    g_scroll = std::clamp((y - *g_drag - kBar - 8) / std::max(1.f, room), 0.f, 1.f) * (g_list - view());
    if (!g_rename) // Enter must never open a row that is out of sight
        while (g_y[g_sel] < g_scroll && g_sel + 1 < int(g_y.size())) g_sel++;
    if (!g_rename)
        while (g_y[g_sel] + kRow > g_scroll + view() && g_sel) g_sel--;
    place_pill(false);
    redraw();
}

static LRESULT CALLBACK proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    static const UINT taskbar = RegisterWindowMessageW(L"TaskbarCreated");
    if (m == taskbar) { tray(NIM_ADD); return 0; }
    switch (m) {
    case WM_NCHITTEST: return HTCLIENT;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: paint(); ValidateRect(w, nullptr); return 0;
    case WM_GETMINMAXINFO: reinterpret_cast<MINMAXINFO*>(lp)->ptMinTrackSize = {1, 1}; return 0;
    case WM_DPICHANGED: drop_device(); redraw(); return 0; // show() sets the size
    case WM_ACTIVATE: if (LOWORD(wp) == WA_INACTIVE && !g_pin) hide(); return 0;
    case WM_TIMER:
        if (wp == TIMER_CARET) { g_caret_on = !g_caret_on; redraw(); }
        if (wp == TIMER_UPDATE) look_for_update(false);
        if (wp == TIMER_BAR) {
            float to = g_bar_hot ? 1.f : 0.f;
            g_bar = motion() && std::abs(to - g_bar) > .04f ? g_bar + (to - g_bar) * .28f : to;
            if (g_bar == to) KillTimer(w, TIMER_BAR);
            redraw();
        }
        if (wp == TIMER_FIT) KillTimer(w, TIMER_FIT), size_window();
        return 0;
    case WM_HOTKEY: {
        QUERY_USER_NOTIFICATION_STATE s;
        if (SUCCEEDED(SHQueryUserNotificationState(&s)) && s == QUNS_RUNNING_D3D_FULL_SCREEN) return 0; // never minimise a game
        IsWindowVisible(w) ? hide() : show();
        return 0;
    }
    case WM_SHOWME: show(); return 0;
    case WM_CHAR:
        if (wp >= 32 && wp != 127) { wchar_t c = wchar_t(wp); insert({&c, 1}); }
        return 0;
    case WM_KEYDOWN: if (key(wp)) return 0; break;
    case WM_SYSKEYDOWN:
        if (wp == VK_F4) { hide(); return 0; }
        if (wp == VK_RETURN && !g_rename && g_sel < int(g_res.items.size())) {
            const Item it = g_res.items[g_sel];
            if (std::wstring file = it.kind == Kind::App ? link_target(it.target) : it.kind == Kind::Web ? L"" : it.target; !file.empty()) hide(), show_properties(file);
            return 0;
        }
        break;
    case WM_CONTEXTMENU: {
        if (g_rename || !any()) return 0;
        POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        if (lp == -1) p = {LONG((kEdge + 70) * scale()), LONG((kEdge + kBar + g_y[g_sel] - g_scroll + kRow - 8) * scale())}; // from the keyboard
        else ScreenToClient(w, &p);
        int row = row_at(point(MAKELPARAM(p.x, p.y)));
        if (row < 0) return 0;
        select(row);
        ClientToScreen(w, &p);
        item_menu(p);
        return 0;
    }
    case WM_SYSCHAR: return 0;                  // no beep, no system menu
    case WM_MOUSEMOVE: {
        POINT p;
        GetCursorPos(&p);
        if (p.x == g_mouse.x && p.y == g_mouse.y) return 0; // window moved, not the mouse
        g_mouse = p;
        if (g_drag) { drag_bar(point(lp).y); return 0; }
        TRACKMOUSEEVENT leave{sizeof leave, TME_LEAVE, w, 0};
        TrackMouseEvent(&leave);
        heat_bar(on_bar(point(lp)));
        if (g_bar_hot) return 0;
        if (int r = row_at(point(lp)); r >= 0 && r != g_sel && !g_rename) select(r);
        return 0;
    }
    case WM_MOUSELEAVE: if (!g_drag) heat_bar(false); return 0;
    case WM_LBUTTONDOWN:
        if (auto p = point(lp); on_bar(p)) {
            auto [top, len] = thumb();
            g_drag = p.y >= top && p.y < top + len ? p.y - top : len / 2; // beside the thumb: jump there
            SetCapture(w);
            heat_bar(true);
            drag_bar(p.y);
        }
        return 0;
    case WM_CAPTURECHANGED:
        g_drag.reset();
        redraw();
        return 0;
    case WM_LBUTTONUP:
        if (g_drag) { ReleaseCapture(); heat_bar(on_bar(point(lp))); }
        else if (on_bar(point(lp))) {}
        else if (g_rename) end_rename();             // a click elsewhere only cancels
        else if (int r = row_at(point(lp)); r >= 0) { g_sel = r; activate(GetKeyState(VK_CONTROL) < 0 ? REVEAL : OPEN); }
        else if (!inside(point(lp))) hide();    // clicked beside the panel
        else if (g_update_ready && any() && point(lp).y > g_ui.height - kFoot) apply_update();
        return 0;
    case WM_MOUSEWHEEL: {
        g_scroll = std::clamp(g_scroll - GET_WHEEL_DELTA_WPARAM(wp) * kRow * 2 / WHEEL_DELTA, 0.f, std::max(0.f, g_list - view()));
        POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        ScreenToClient(w, &p);
        if (int r = row_at(point(MAKELPARAM(p.x, p.y))); r >= 0 && !g_rename) g_sel = r;
        place_pill(false);
        redraw();
        return 0;
    }
    case WM_RESULTS: {
        std::unique_ptr<Results> r(reinterpret_cast<Results*>(lp));
        if (r->seq != g_seq || g_rename) return 0;
        static std::wstring last;
        bool same = last == g_text;             // index refresh: keep the user's place
        std::wstring keep = same && g_sel < int(g_res.items.size()) ? g_res.items[g_sel].target : L"";
        last = g_text;
        g_res = std::move(*r);
        int sel = 0;
        if (same && g_sel) for (int i = 0; i < int(g_res.items.size()); i++) if (g_res.items[i].target == keep) { sel = i; break; }
        arrange();
        if (!same) g_scroll = 0;
        g_sel = 0;
        place_pill(false);
        select(sel, false);
        {
            std::lock_guard lk(g_mx);
            g_icon_jobs.clear();                // rows of an older query must not delay the visible ones
        }
        if (g_icons.size() > 3000) g_icons.clear();
        std::erase_if(g_icons, [](auto& i) { return !i.second; }); // ask again for the ones just dropped
        if (g_infos.size() > 3000) g_infos.clear();
        for (auto& [path, info] : g_infos) info.fresh = false; // files change, look again
        paint();                                // before growing, so no empty rows flash up
        fit(IsWindowVisible(w));
        if (g_enter) { UINT how = *g_enter; g_enter.reset(); activate(how); }
        return 0;
    }
    case WM_ICON: {
        std::unique_ptr<Icon> i(reinterpret_cast<Icon*>(lp));
        if (i->size && g_dc) {
            ComPtr<ID2D1Bitmap> b;
            g_dc->CreateBitmap({i->size, i->size}, i->bgra.data(), i->size * 4, {{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED}, 96, 96}, &b);
            g_icons[i->key] = b;
            redraw();
        }
        return 0;
    }
    case WM_INFO: {
        std::unique_ptr<Info> i(reinterpret_cast<Info*>(lp));
        std::wstring path = i->path;
        g_infos[path] = std::move(*i);
        redraw();
        return 0;
    }
    case WM_CHANGED: { // show it at once, the index follows on its own
        std::unique_ptr<std::pair<std::wstring, std::wstring>> c(reinterpret_cast<std::pair<std::wstring, std::wstring>*>(lp));
        auto& [from, to] = *c;
        if (to.empty()) g_res.total -= std::min<uint64_t>(g_res.total, std::erase_if(g_res.items, [&](const Item& i) { return i.kind != Kind::App && (i.target == from || i.target.starts_with(from + L"\\")); }));
        else for (auto& i : g_res.items) if (i.target == from) i.target = to, i.title = std::filesystem::path(to).filename().native();
        arrange();
        select(g_sel, false);
        fit(IsWindowVisible(w));
        return 0;
    }
    case WM_INDEX:
        g_index_dirty = false;
        if (g_rename) { g_res.seq = 0; return 0; } // end_rename() asks again
        if (IsWindowVisible(w) && !g_text.empty()) send_query();
        return 0;
    case WM_UPDATE: {
        std::unique_ptr<Update> u(reinterpret_cast<Update*>(lp));
        if (wp == 32) { if (!present_update()) restart(nullptr); return 0; }
        if (wp == 33) {
            g_update_busy = false;
            redraw();
            tray(NIM_MODIFY, T(L"Das Update konnte nicht installiert werden.", L"The update could not be installed."));
            return 0;
        }
        bool loud = wp & 16;
        Check c = Check(wp & 15);
        if (c == Check::Newer) {
            g_update = *u;
            bool first = !g_update_ready;
            g_update_ready = true;
            redraw();
            if (first || loud) tray(NIM_MODIFY, (T(L"Update verfügbar: ", L"Update available: ") + u->version).c_str());
        } else if (loud) tray(NIM_MODIFY, c == Check::Current ? T(L"Yuppi ist aktuell.", L"Yuppi is up to date.") : T(L"GitHub ist nicht erreichbar oder hat noch kein Release.", L"GitHub is unreachable or has no release yet."));
        return 0;
    }
    case WM_TRAY:
        if (LOWORD(lp) == WM_LBUTTONUP) show();
        if (LOWORD(lp) == WM_RBUTTONUP) menu();
        return 0;
    case WM_ENDSESSION: if (wp) DestroyWindow(w); return 0;
    case WM_DESTROY: tray(NIM_DELETE); PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}

static int selftest() {
    auto s = [](const wchar_t* n, const wchar_t* q) { return match_name(n, fold(n), fold(q)); };
    int bad = 0;
    auto check = [&](bool ok, int id) { if (!ok && !bad) bad = id; };
    check(s(L"Discord", L"disc") > s(L"My Discord", L"disc"), 1);
    check(s(L"My Discord", L"disc") > s(L"Mydiscord", L"disc"), 2);
    check(s(L"Visual Studio Code", L"vsc") > 0, 3);
    check(s(L"Visual Studio Code", L"code visual") > 0, 4);
    check(s(L"Übersicht", L"über") > 0, 5);
    check(s(L"Discord", L"xyz") == 0, 6);
    check(version_newer(L"0.10.0", L"0.9.9") && !version_newer(L"1.0.0", L"1.0.0") && !version_newer(L"junk", L"0.1.0"), 7);
    check(sha256_hex("abc") == L"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", 8);
    check(url_encode(L"ä b&c") == L"%C3%A4%20b%26c", 9);
    return bad;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR args, int) {
    std::wstring_view a = args;
    if (a == L"--selftest") return selftest();
    bool restarted = a == L"--restarted";
    g_pin = a == L"--pin";
    HANDLE only = CreateMutexW(nullptr, FALSE, L"YuppiLauncherInstance");
    if (!only) return 1;
    DWORD got = WaitForSingleObject(only, restarted ? 10000 : 0); // after an update the old one may still be saving
    if (got != WAIT_OBJECT_0 && got != WAIT_ABANDONED) {
        if (HWND other = FindWindowW(kClass, nullptr)) {
            DWORD pid = 0;
            GetWindowThreadProcessId(other, &pid);
            AllowSetForegroundWindow(pid);
            PostMessageW(other, a == L"--quit" ? WM_CLOSE : WM_SHOWME, 0, 0);
        }
        return 0;
    }
    if (a == L"--quit") return 0;
    (void)CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    clean_old_update();

    PWSTR local = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) return 1;
    g_data = std::wstring(local) + L"\\Yuppi";
    CoTaskMemFree(local);
    CreateDirectoryW(g_data.c_str(), nullptr);
    g_usage.load(g_data + L"\\usage.tsv");

    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, g_d2d.GetAddressOf())) ||
        FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(g_dw.GetAddressOf())))) return 1;
    g_f_query = font(25, DWRITE_FONT_WEIGHT_NORMAL, L"Segoe UI Variable Display");
    g_f_title = font(15, DWRITE_FONT_WEIGHT_NORMAL, L"Segoe UI Variable Text");
    g_f_sub = font(12, DWRITE_FONT_WEIGHT_NORMAL, L"Segoe UI Variable Text");
    g_f_head = font(12, DWRITE_FONT_WEIGHT_SEMI_BOLD, L"Segoe UI Variable Text");
    g_f_key = font(11, DWRITE_FONT_WEIGHT_SEMI_BOLD, L"Segoe UI Variable Text");
    if (!g_f_query || !g_f_title || !g_f_sub || !g_f_head || !g_f_key) return 1;
    g_d2d->CreateStrokeStyle(D2D1::StrokeStyleProperties1(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND), nullptr, 0, &g_round);

    yuppi::Engine engine(g_data);
    g_engine = &engine;

    dark_menus();
    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = proc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);
    g_wnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOREDIRECTIONBITMAP, kClass, L"Yuppi", WS_POPUP, 0, 0, int(kWidth), int(kBar), nullptr, nullptr, inst, nullptr);
    if (!g_wnd) return 1;
    try { make_scene(); } catch (const winrt::hresult_error&) { return 1; }
    fit(false);
    ChangeWindowMessageFilterEx(g_wnd, WM_SHOWME, MSGFLT_ALLOW, nullptr); // second start while running as admin
    ChangeWindowMessageFilterEx(g_wnd, WM_CLOSE, MSGFLT_ALLOW, nullptr);  // --quit and the installer, likewise

    int want = std::clamp(int(GetPrivateProfileIntW(L"yuppi", L"hotkey", 0, ini().c_str())), 0, int(std::size(kHotkeys)) - 1);
    if (!set_hotkey(want)) for (int i = 0; i < int(std::size(kHotkeys)) && g_hotkey < 0; i++) set_hotkey(i);
    std::wstring hello = g_hotkey < 0 ? std::wstring(T(L"Alle Tastenkombinationen sind belegt. Klick auf das Symbol öffnet die Suche.", L"All hotkeys are taken. Click the icon to search."))
                       : g_hotkey != want ? std::wstring(T(L"Tastenkombination belegt, stattdessen gilt: ", L"Hotkey taken, using instead: ")) + T(kHotkeys[g_hotkey].de, kHotkeys[g_hotkey].en) : L"";
    tray(NIM_ADD, hello.empty() ? nullptr : hello.c_str());

    engine.start([] { if (!g_index_dirty.exchange(true)) PostMessageW(g_wnd, WM_INDEX, 0, 0); });
    std::thread search(search_loop), icons(icon_loop);
    make_device();
    if (a != L"--background") show();
    look_for_update(false);
    SetTimer(g_wnd, TIMER_UPDATE, 24 * 60 * 60 * 1000, nullptr);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    {
        std::lock_guard lk(g_mx);
        g_stop = true;
    }
    g_search_cv.notify_all();
    g_icon_cv.notify_all();
    search.join();
    icons.join();
    drop_device();
    return 0;
}
