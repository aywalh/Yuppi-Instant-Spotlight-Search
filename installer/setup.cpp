// YuppiSetup.exe: installs, updates and removes Yuppi, with a small film while it does.
//   YuppiSetup.exe [--uninstall | --updated] [/S]
#include <windows.h>
#include <windowsx.h>
#include <d2d1_1.h>
#include <d2d1_1helper.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <dxgi1_3.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <string>
#include <thread>
#include <vector>
#include "film.h"
#include "install.h"
using Microsoft::WRL::ComPtr;

constexpr float kW = 720, kH = 636, kFilm = 440, kEdge = 40, kRadius = 28; // DIPs; kEdge is room for the shadow
constexpr D2D1_COLOR_F kBack{10 / 255.f, 10 / 255.f, 11 / 255.f, 1};
constexpr wchar_t kClass[] = L"YuppiSetup";

enum class Page { Welcome, Busy, Done, Updated, Failed, Ask, Leaving, Gone };
enum Id { NONE, MAIN, CHECK, CLOSE };

static HWND g_wnd;
static Page g_page;
static double g_since;                    // when this page appeared
static std::wstring g_title, g_sub, g_main, g_check, g_keys;
static bool g_on, g_gone, g_removing;     // check box; window is closing; this run is about removal
static bool g_by_key;                     // show the focus ring
static int g_focus = MAIN, g_hot = NONE, g_down = NONE;
static float g_lift[4];                   // hover, 0..1, eased
static double g_closing;
static std::atomic<int> g_work{-1};       // Result of the worker, -1 while it runs
static std::thread g_worker;
static Film g_film;
static Film::Frame g_frame;
static bool g_has_film, g_dirty = true;   // g_dirty: something changed, paint again

static ComPtr<ID2D1Factory1> g_d2d;
static ComPtr<IDWriteFactory> g_dw;
static ComPtr<ID2D1DeviceContext> g_dc;
static ComPtr<IDXGISwapChain1> g_swap;
static ComPtr<IDCompositionDevice> g_comp;
static ComPtr<IDCompositionTarget> g_target;
static ComPtr<IDCompositionVisual> g_visual;
static ComPtr<ID2D1SolidColorBrush> g_brush;
static ComPtr<ID2D1LinearGradientBrush> g_fade, g_warm;
static ComPtr<ID2D1Bitmap1> g_now, g_before; // picture of the film, and the one it fades from
static ComPtr<ID2D1Bitmap1> g_logo;
static ComPtr<ID2D1StrokeStyle> g_round;
static ComPtr<IDWriteTextFormat> g_f_title, g_f_text, g_f_button;
static double g_cut = -9;                 // when the film last jumped

static double now() {
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    return double(t.QuadPart) / double(f.QuadPart);
}
static bool motion() { BOOL on = TRUE; SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &on, 0); return on; }
static float ease(double t) { float x = 1 - float(std::clamp(t, 0., 1.)); return 1 - x * x * x; }

static float scale() { // smaller than the screen's own scale if the window would not fit
    MONITORINFO m{sizeof m};
    GetMonitorInfoW(MonitorFromWindow(g_wnd, MONITOR_DEFAULTTONEAREST), &m);
    return std::min(GetDpiForWindow(g_wnd) / 96.f, float(m.rcWork.bottom - m.rcWork.top) / (kH + 2 * kEdge));
}

// ---------------------------------------------------------------- pages

static void film(int first, int loop, int end) {
    if (!motion()) { first = loop >= 0 ? loop : end - 1; loop = -1; end = first + 1; }
    std::swap(g_before, g_now);
    g_cut = now();
    if (g_has_film) g_film.play(first, loop, end);
}

static std::wstring megabytes(unsigned long long n) { return std::to_wstring((n + (1 << 19)) >> 20) + L" MB"; }

static void go(Page p) {
    g_page = p;
    g_since = now();
    g_focus = MAIN;
    g_sub.clear(); g_main.clear(); g_check.clear(); g_keys.clear();
    auto have = installed(), mine = inside();
    switch (p) {
    case Page::Welcome:
        g_check = T(L"Mit Windows starten", L"Start with Windows");
        g_on = autostart(!have.there);
        if (!have.there) {
            g_title = T(L"Hallo, ich bin Yuppi.", L"Hi, I'm Yuppi.");
            g_sub = T(L"Ich finde jede App und jede Datei auf deinem PC.", L"I find every app and every file on your PC.");
            g_main = T(L"Installieren", L"Install");
        } else if (have.version < mine.version) {
            g_title = T(L"Ich hab was Neues für dich.", L"I've got something new for you.");
            g_sub = T(L"Von Version ", L"From version ") + have.name + T(L" auf ", L" to ") + mine.name + T(L". Deine Einstellungen bleiben.", L". Your settings stay.");
            g_main = T(L"Aktualisieren", L"Update");
        } else if (have.version == mine.version) {
            g_title = T(L"Ich bin schon da.", L"I'm already here.");
            g_sub = T(L"Version ", L"Version ") + have.name + T(L" ist installiert.", L" is installed.");
            g_main = T(L"Neu installieren", L"Reinstall");
        } else {
            g_title = T(L"Du hast schon eine neuere Version.", L"You already have a newer version.");
            g_sub = T(L"Installiert ist ", L"Installed is ") + have.name + T(L", hier drin steckt ", L", this one brings ") + mine.name + L".";
            g_main = T(L"Trotzdem installieren", L"Install anyway");
        }
        break;
    case Page::Busy: g_title = T(L"Moment, ich richte mich ein.", L"One moment, I'm settling in."); break;
    case Page::Done:
        g_title = L"Yuppi!";
        g_keys = hotkey();
        g_main = T(L"Yuppi öffnen", L"Open Yuppi");
        break;
    case Page::Updated:
        g_title = L"Yuppi!";
        g_sub = T(L"Version ", L"Version ") + have.name + T(L" ist da. Drück, wenn du so weit bist.", L" is here. Press when you're ready.");
        g_main = T(L"Yuppi öffnen", L"Open Yuppi");
        break;
    case Page::Failed:
        g_title = T(L"Das hat nicht geklappt.", L"That didn't work.");
        g_sub = Result(g_work.load()) == Result::Running
            ? T(L"Yuppi läuft noch. Beende es über das Symbol unten rechts.", L"Yuppi is still running. Quit it from its tray icon.")
            : T(L"Windows lässt mich nicht an den Ordner. Vielleicht blockt ein Virenscanner.", L"Windows won't let me into the folder. A virus scanner may be blocking it.");
        g_main = T(L"Nochmal versuchen", L"Try again");
        break;
    case Page::Ask:
        g_title = T(L"Soll ich gehen?", L"Should I go?");
        g_sub = T(L"Yuppi wird von deinem PC entfernt.", L"Yuppi will be removed from your PC.");
        g_main = T(L"Entfernen", L"Remove");
        g_on = false;
        if (auto n = data_size()) g_check = std::wstring(T(L"Auch Suchindex und Einstellungen löschen (", L"Also delete search index and settings (")) + megabytes(n) + L")";
        break;
    case Page::Leaving: g_title = T(L"Mach's gut.", L"Take care."); break;
    case Page::Gone:
        g_title = T(L"Mach's gut.", L"Take care.");
        g_sub = T(L"Yuppi ist entfernt.", L"Yuppi is removed.");
        if (data_size()) g_sub += T(L" Suchindex und Einstellungen sind noch da.", L" Search index and settings are still there.");
        g_main = T(L"Schließen", L"Close");
        break;
    }
    SetWindowTextW(g_wnd, (L"Yuppi: " + g_title).c_str()); // read out by screen readers
}

static void work() {
    if (g_worker.joinable()) g_worker.join();
    g_work = -1;
    g_worker = std::thread([on = g_on, away = g_removing] {
        (void)CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        g_work = int(away ? uninstall(on) : install(on));
        CoUninitialize();
    });
    if (g_removing) { go(Page::Leaving); film(BYE, -1, END); }
    else { go(Page::Busy); film(BUILD, DONE, SAD); }
}

static void close() { if (!g_closing && !(g_worker.joinable() && g_work < 0)) g_closing = now(); }

static void press(int id) {
    if (id == CLOSE) return close();
    if (id == CHECK) { g_on = !g_on; return; }
    if (id != MAIN) return;
    switch (g_page) {
    case Page::Welcome: case Page::Ask: case Page::Failed: work(); break;
    case Page::Done: case Page::Updated: open_yuppi(); close(); break;
    case Page::Gone: close(); break;
    default: break;
    }
}

// The film sets the pace: the page changes when the figure lands, or has left.
static void advance() {
    if (g_page == Page::Busy || g_page == Page::Leaving) {
        int r = g_work;
        if (r > 0) { go(Page::Failed); g_removing ? film(SAD, SAD, BYE) : film(IDLE, IDLE, BUILD); return; }
        double t = now() - g_since;
        double beat = !g_has_film || !motion() ? .4 : g_page == Page::Busy ? 3.65 : 1.75;
        if (r == 0 && t > beat) go(g_page == Page::Busy ? Page::Done : Page::Gone);
    }
}

// ---------------------------------------------------------------- drawing

static ComPtr<IDWriteTextFormat> font(float size, DWRITE_FONT_WEIGHT w, const wchar_t* face) {
    ComPtr<IDWriteTextFormat> f;
    g_dw->CreateTextFormat(face, nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"", &f);
    if (f) { f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP); f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER); }
    return f;
}

static float width(const std::wstring& s, IDWriteTextFormat* f) {
    ComPtr<IDWriteTextLayout> l;
    DWRITE_TEXT_METRICS m{};
    if (SUCCEEDED(g_dw->CreateTextLayout(s.data(), UINT32(s.size()), f, 9999, 40, &l))) l->GetMetrics(&m);
    return m.widthIncludingTrailingWhitespace;
}

static void text(const std::wstring& s, IDWriteTextFormat* f, float x, float cy, float shade, float a) {
    g_brush->SetColor({shade, shade, shade, a});
    g_dc->DrawText(s.data(), UINT32(s.size()), f, {x, cy - 20, x + 9999, cy + 20}, g_brush.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
}

static D2D1_RECT_F rect(int id) { // in panel coordinates
    if (id == CLOSE) return {kW - 52, 16, kW - 16, 52};
    if (id == MAIN && !g_main.empty()) { float w = std::max(190.f, width(g_main, g_f_button.Get()) + 64); return {(kW - w) / 2, 516, (kW + w) / 2, 562}; }
    if (id == CHECK && !g_check.empty()) { float w = width(g_check, g_f_text.Get()) + 30; return {(kW - w) / 2 - 8, 580, (kW + w) / 2 + 8, 610}; }
    return {};
}

static int hit(float x, float y) {
    for (int id : {MAIN, CHECK, CLOSE}) { auto r = rect(id); if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) return id; }
    return NONE;
}

static void fill(D2D1_RECT_F r, float rad, D2D1_COLOR_F c) { g_brush->SetColor(c); g_dc->FillRoundedRectangle({r, rad, rad}, g_brush.Get()); }
static D2D1_RECT_F grow(D2D1_RECT_F r, float d) { return {r.left - d, r.top - d, r.right + d, r.bottom + d}; }

static void drop_device() {
    g_now.Reset(); g_before.Reset(); g_logo.Reset(); g_fade.Reset(); g_warm.Reset(); g_brush.Reset();
    g_visual.Reset(); g_target.Reset(); g_comp.Reset(); g_swap.Reset(); g_dc.Reset();
}

static ComPtr<ID2D1LinearGradientBrush> gradient(D2D1_POINT_2F a, D2D1_POINT_2F b, D2D1_COLOR_F from, D2D1_COLOR_F to) {
    D2D1_GRADIENT_STOP s[]{{0, from}, {1, to}};
    ComPtr<ID2D1GradientStopCollection> c;
    ComPtr<ID2D1LinearGradientBrush> out;
    if (SUCCEEDED(g_dc->CreateGradientStopCollection(s, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &c)))
        g_dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(a, b), c.Get(), &out);
    return out;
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
    ComPtr<IDXGISurface> back;
    ComPtr<ID2D1Bitmap1> target;
    float s = scale();
    DXGI_SWAP_CHAIN_DESC1 d{};
    d.Width = UINT((kW + 2 * kEdge) * s + .5f);
    d.Height = UINT((kH + 2 * kEdge) * s + .5f);
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 2;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    d.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, {DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED}, 96 * s, 96 * s);
    if (FAILED(hr) || FAILED(d3d.As(&dxgi)) || FAILED(g_d2d->CreateDevice(dxgi.Get(), &dev)) ||
        FAILED(dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &g_dc)) || FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&fac))) ||
        FAILED(fac->CreateSwapChainForComposition(d3d.Get(), &d, nullptr, &g_swap)) ||
        FAILED(DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(&g_comp))) || FAILED(g_comp->CreateTargetForHwnd(g_wnd, TRUE, &g_target)) ||
        FAILED(g_comp->CreateVisual(&g_visual)) || FAILED(g_visual->SetContent(g_swap.Get())) || FAILED(g_target->SetRoot(g_visual.Get())) || FAILED(g_comp->Commit()) ||
        FAILED(g_swap->GetBuffer(0, IID_PPV_ARGS(&back))) || FAILED(g_dc->CreateBitmapFromDxgiSurface(back.Get(), &props, &target)) ||
        FAILED(g_dc->CreateSolidColorBrush({1, 1, 1, 1}, &g_brush))) { drop_device(); return false; }
    g_dc->SetTarget(target.Get());
    g_dc->SetDpi(96 * s, 96 * s);
    g_dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    g_fade = gradient({0, kFilm - 70}, {0, kFilm}, {kBack.r, kBack.g, kBack.b, 0}, kBack);
    g_warm = gradient({0, 0}, {20, 20}, {1, .416f, .208f, 1}, {.933f, .184f, .525f, 1});
    // Shown until the first picture is decoded, and on PCs without a video decoder.
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICBitmap> pic;
    ComPtr<IWICFormatConverter> conv;
    if (!g_has_film && SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))))
        if (auto ico = HICON(LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON, 256, 256, 0))) {
            if (SUCCEEDED(wic->CreateBitmapFromHICON(ico, &pic)) && SUCCEEDED(wic->CreateFormatConverter(&conv)) &&
                SUCCEEDED(conv->Initialize(pic.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
                g_dc->CreateBitmapFromWicBitmap(conv.Get(), nullptr, &g_logo);
            DestroyIcon(ico);
        }
    return true;
}

static void upload() {
    if (g_now) { g_now->CopyFromMemory(nullptr, g_frame.bgra.data(), kFilmW * 4); return; }
    auto p = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, {DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE}, 96, 96);
    g_dc->CreateBitmap({kFilmW, kFilmH}, g_frame.bgra.data(), kFilmW * 4, &p, &g_now);
}

static void show(ID2D1Bitmap1* b, float alpha) {
    if (b) g_dc->DrawBitmap(b, D2D1_RECT_F{0, 0, kW, kFilm}, alpha, D2D1_INTERPOLATION_MODE_MULTI_SAMPLE_LINEAR);
}

static void paint(double t) {
    float in = ease(g_closing ? 1 - (t - g_closing) / .16 : (t - g_since) / .3);
    static bool opened;
    if (!g_closing) { if (opened) in = 1; else if (in >= 1) opened = true; }
    g_dc->BeginDraw();
    g_dc->Clear({0, 0, 0, 0});
    D2D1_LAYER_PARAMETERS1 all = D2D1::LayerParameters1();
    all.opacity = in;
    if (in < 1) g_dc->PushLayer(&all, nullptr);
    D2D1_RECT_F panel{0, 0, kW, kH};
    float z = .96f + .04f * in;
    g_dc->SetTransform(D2D1::Matrix3x2F::Scale(z, z, {kW / 2, kH / 2}) * D2D1::Matrix3x2F::Translation(kEdge, kEdge));
    for (float d = 32; d > 0; d -= 2) { auto r = grow(panel, d); r.top += 12; r.bottom += 8; fill(r, kRadius + d, {0, 0, 0, .022f}); }

    ComPtr<ID2D1RoundedRectangleGeometry> shape;
    g_d2d->CreateRoundedRectangleGeometry(D2D1::RoundedRect(panel, kRadius, kRadius), &shape);
    D2D1_LAYER_PARAMETERS1 cut = D2D1::LayerParameters1(panel, shape.Get());
    g_dc->PushLayer(&cut, nullptr);
    g_dc->Clear(kBack);
    float mix = float(std::clamp((t - g_cut) / .18, 0., 1.));
    if (mix < 1 || !g_now) show(g_before.Get(), 1);
    show(g_now.Get(), g_before ? mix : ease((t - g_cut) / .4));
    if (g_logo) g_dc->DrawBitmap(g_logo.Get(), D2D1_RECT_F{kW / 2 - 100, 130, kW / 2 + 100, 330}, 1, D2D1_INTERPOLATION_MODE_MULTI_SAMPLE_LINEAR);
    g_dc->FillRectangle({0, kFilm - 70, kW, kFilm + 1}, g_fade.Get());

    // words rise into place, one after the other
    auto rise = [&](double after) { return motion() ? ease((t - g_since - after) / .45) : 1.f; };
    float a = rise(.02);
    text(g_title, g_f_title.Get(), (kW - width(g_title, g_f_title.Get())) / 2, 446 + 10 * (1 - a), .98f, a);
    a = rise(.09);
    float y = 484 + 10 * (1 - a);
    if (!g_keys.empty()) { // "Press [Alt+Space]" with real key caps
        std::vector<std::wstring> caps;
        for (size_t i = 0; i <= g_keys.size();) { size_t e = std::min(g_keys.find(L'+', i), g_keys.size()); caps.push_back(g_keys.substr(i, e - i)); i = e + 1; }
        std::wstring pre = T(L"Drück jederzeit", L"Press"), post = T(L"und tipp los.", L"any time and start typing.");
        auto w = [&](auto& s) { return width(s, g_f_text.Get()); };
        float total = w(pre) + 8 + w(post);
        for (auto& c : caps) total += w(c) + 20 + 6;
        float x = (kW - total) / 2;
        text(pre, g_f_text.Get(), x, y, .66f, a);
        x += w(pre) + 8;
        for (auto& c : caps) {
            float cw = w(c) + 20;
            fill({x, y - 12, x + cw, y + 14}, 7, {1, 1, 1, .10f * a});
            fill({x, y - 13, x + cw, y + 11}, 7, {.20f, .20f, .22f, a});
            text(c, g_f_text.Get(), x + 10, y - 1, .95f, a);
            x += cw + 6;
        }
        text(post, g_f_text.Get(), x + 2, y, .66f, a);
    } else text(g_sub, g_f_text.Get(), (kW - width(g_sub, g_f_text.Get())) / 2, y, .66f, a);

    for (int id : {MAIN, CHECK, CLOSE}) {
        auto r = rect(id);
        if (r.right <= 0) continue;
        float h = g_lift[id];
        if (id == MAIN) {
            a = rise(.16);
            r.top += 10 * (1 - a), r.bottom += 10 * (1 - a);
            r = grow(r, (g_down == id ? -1.5f : 2 * h));
            fill(r, (r.bottom - r.top) / 2, {.94f + .06f * h, .93f + .07f * h, .93f + .07f * h, a});
            text(g_main, g_f_button.Get(), (kW - width(g_main, g_f_button.Get())) / 2, (r.top + r.bottom) / 2, .05f, a);
        } else if (id == CHECK) {
            a = rise(.22);
            float bx = r.left + 8, by = r.top + 6;
            D2D1_ROUNDED_RECT box{{bx, by, bx + 18, by + 18}, 5.5f, 5.5f};
            if (g_on) {
                g_warm->SetTransform(D2D1::Matrix3x2F::Translation(bx, by));
                g_warm->SetOpacity(a);
                g_dc->FillRoundedRectangle(box, g_warm.Get());
                g_brush->SetColor({1, 1, 1, a});
                g_dc->DrawLine({bx + 4.6f, by + 9.4f}, {bx + 7.8f, by + 12.6f}, g_brush.Get(), 1.9f, g_round.Get());
                g_dc->DrawLine({bx + 7.8f, by + 12.6f}, {bx + 13.6f, by + 5.8f}, g_brush.Get(), 1.9f, g_round.Get());
            } else {
                g_brush->SetColor({1, 1, 1, (.38f + .3f * h) * a});
                box.rect = grow(box.rect, -.75f);
                g_dc->DrawRoundedRectangle(box, g_brush.Get(), 1.5f);
            }
            text(g_check, g_f_text.Get(), bx + 28, by + 9, .66f + .25f * h, a);
        } else {
            fill(r, 18, {1, 1, 1, .10f * h});
            g_brush->SetColor({1, 1, 1, .5f + .5f * h});
            float cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
            g_dc->DrawLine({cx - 5, cy - 5}, {cx + 5, cy + 5}, g_brush.Get(), 1.6f, g_round.Get());
            g_dc->DrawLine({cx + 5, cy - 5}, {cx - 5, cy + 5}, g_brush.Get(), 1.6f, g_round.Get());
        }
        if (g_by_key && g_focus == id) {
            auto f = grow(r, 4);
            g_brush->SetColor({1, .55f, .35f, 1});
            g_dc->DrawRoundedRectangle({f, id == CHECK ? 10.f : (f.bottom - f.top) / 2, id == CHECK ? 10.f : (f.bottom - f.top) / 2}, g_brush.Get(), 2);
        }
    }
    g_dc->PopLayer();
    g_brush->SetColor({1, 1, 1, .11f});
    g_dc->DrawRoundedRectangle({grow(panel, -.5f), kRadius - .5f, kRadius - .5f}, g_brush.Get(), 1);
    g_dc->SetTransform(D2D1::Matrix3x2F::Identity());
    if (in < 1) g_dc->PopLayer();
    HRESULT hr = g_dc->EndDraw();
    if (SUCCEEDED(hr)) hr = g_swap->Present(1, 0);
    if (FAILED(hr)) drop_device();        // made again on the next turn
}

// ---------------------------------------------------------------- window

static void place(bool center) {
    float s = scale();
    int w = int((kW + 2 * kEdge) * s + .5f), h = int((kH + 2 * kEdge) * s + .5f);
    MONITORINFO m{sizeof m};
    GetMonitorInfoW(MonitorFromWindow(g_wnd, MONITOR_DEFAULTTONEAREST), &m);
    auto& r = m.rcWork;
    SetWindowPos(g_wnd, nullptr, (r.left + r.right - w) / 2, (r.top + r.bottom - h) / 2, w, h, SWP_NOZORDER | SWP_NOACTIVATE | (center ? 0 : SWP_NOMOVE));
}

static int under(POINT p) { // p on the screen; -1 outside the panel
    ScreenToClient(g_wnd, &p);
    float s = scale(), x = p.x / s - kEdge, y = p.y / s - kEdge;
    return x < 0 || y < 0 || x >= kW || y >= kH ? -1 : hit(x, y);
}

static LRESULT CALLBACK proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    if (m != WM_NCHITTEST && m != WM_SETCURSOR && m != WM_MOUSEMOVE) g_dirty = true;
    switch (m) {
    case WM_NCHITTEST: { int h = under({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}); return h < 0 ? HTTRANSPARENT : h ? HTCLIENT : HTCAPTION; }
    case WM_NCLBUTTONDBLCLK: return 0;
    case WM_LBUTTONDOWN: g_by_key = false; g_down = g_hot; SetCapture(w); return 0;
    case WM_LBUTTONUP: {
        ReleaseCapture();
        POINT p;
        GetCursorPos(&p);
        int d = g_down;
        g_down = NONE;
        if (d && under(p) == d) press(d);
        return 0;
    }
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) close();
        if (wp == VK_TAB) {
            if (g_by_key) do g_focus = GetKeyState(VK_SHIFT) < 0 ? (g_focus + 1) % 3 + 1 : g_focus % 3 + 1; while (rect(g_focus).right <= 0);
            g_by_key = true;
        }
        if ((wp == VK_RETURN || wp == VK_SPACE) && !(lp & 1 << 30)) press(g_focus);
        return 0;
    case WM_DPICHANGED: drop_device(); place(false); return 0;
    case WM_CLOSE: close(); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR args, int) {
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32); // nothing next to a downloaded setup gets loaded
    wchar_t tmp[MAX_PATH];
    if (GetTempPathW(MAX_PATH, tmp)) SetCurrentDirectoryW(tmp); // or the folder could not be removed
    std::wstring a = std::wstring(L" ") + args + L" ";
    auto has = [&](const wchar_t* x) { return a.find(x) != a.npos; };
    g_removing = has(L" --uninstall ");
    bool updated = has(L" --updated ") && installed().there;
    if (updated) note_version();
    (void)CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    HANDLE only = CreateMutexW(nullptr, FALSE, L"YuppiSetupInstance");
    if (!only || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND other = FindWindowW(kClass, nullptr)) SetForegroundWindow(other);
        return 1;
    }
    if (has(L" /S ") || has(L" /s ")) {
        Result r = g_removing ? uninstall(false) : install(autostart(!installed().there));
        if (g_removing) remove_self();
        return int(r);
    }

    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, g_d2d.GetAddressOf())) ||
        FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(g_dw.GetAddressOf())))) return 1;
    g_f_title = font(27, DWRITE_FONT_WEIGHT_SEMI_BOLD, L"Segoe UI Variable Display");
    g_f_text = font(14.5f, DWRITE_FONT_WEIGHT_NORMAL, L"Segoe UI Variable Text");
    g_f_button = font(15.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, L"Segoe UI Variable Text");
    if (!g_f_title || !g_f_text || !g_f_button) return 1;
    g_d2d->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND), nullptr, 0, &g_round);
    g_has_film = g_film.open();

    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = proc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);
    POINT mouse;
    GetCursorPos(&mouse);                 // opens on the screen the user is looking at
    g_wnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_APPWINDOW, kClass, L"Yuppi", WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX, mouse.x, mouse.y, 1, 1, nullptr, nullptr, inst, nullptr);
    if (!g_wnd) return 1;
    place(true);
    if (g_removing) { go(Page::Ask); film(SAD, SAD, BYE); }
    else if (updated) { go(Page::Busy); g_title = T(L"Moment, ich zieh mich um.", L"One moment, I'm changing."); g_work = 0; film(BUILD, DONE, SAD); }
    else { go(Page::Welcome); film(INTRO, IDLE, BUILD); }
    if (!make_device()) return 1;
    ShowWindow(g_wnd, SW_SHOW);
    SetForegroundWindow(g_wnd);

    for (MSG msg;;) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) goto end;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        double t = now();
        if (g_closing && t - g_closing > .17) { DestroyWindow(g_wnd); continue; }
        if (IsIconic(g_wnd)) { MsgWaitForMultipleObjects(0, nullptr, FALSE, 100, QS_ALLINPUT); continue; }
        POINT p;
        GetCursorPos(&p);
        HWND top = WindowFromPoint(p);
        g_hot = top == g_wnd ? std::max(under(p), 0) : NONE;
        if (updated && g_page == Page::Busy && t - g_since > (motion() && g_has_film ? 3.65 : .4)) go(Page::Updated);
        else if (!updated) advance();
        if (!make_device()) { Sleep(100); continue; }
        static double last = t;
        for (int id : {MAIN, CHECK, CLOSE}) {
            float to = g_hot == id ? 1.f : 0.f, gap = to - g_lift[id];
            if (std::abs(gap) > .004f) { g_lift[id] += gap * float(1 - std::exp((last - t) * 18)); g_dirty = true; }
        }
        last = t;
        if (g_has_film && g_film.next(t, g_frame)) { upload(); g_dirty = true; }
        else if (!g_now && !g_before && g_frame.id >= 0) upload(); // after a lost device
        if (g_dirty || g_closing || t - g_since < 1 || t - g_cut < .5) { g_dirty = false; paint(t); }
        if (FAILED(DwmFlush())) Sleep(8); // Present alone does not wait for the screen here
    }
end:
    if (g_worker.joinable()) g_worker.join();
    remove_self();
    return 0;
}
