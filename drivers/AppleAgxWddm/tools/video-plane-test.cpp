// SPDX-License-Identifier: MIT
// Does Windows give a video its own display layer, and when not?
//
// Plays generated NV12 and P010 pictures through a flip-model composition swap
// chain, the way a browser or a player does, in a number of window situations.
// For each one Windows itself says how the frames were shown: by the display
// ("overlay") or drawn into the desktop by the GPU ("composed").
//
//   video-plane-test.exe [--seconds N] [--scene NAME] [--expect overlay|composed]
//                        [--composed 1] [--probe 1]
//
// --composed 1 makes the picture 99% opaque, which the display cannot do: the
// same frames then go through the GPU, to compare the power both ways need.
//
// --probe 1 only asks which swap chains Windows makes, and plays nothing.
//
// Exit code 0: every scene played, and with --expect every scene that can use
// the layer did (or did not). The kernel driver's own record is the value
// AgxwVideoPlaneV1 in the registry key of the device's driver.
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <dcomp.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <vector>

template <class T> struct Ref {
    T *p = nullptr;
    ~Ref() { if (p) p->Release(); }
    T **operator&() { if (p) { p->Release(); p = nullptr; } return &p; }
    T *operator->() const { return p; }
    operator T *() const { return p; }
};

static const int SOURCES = 8;

struct Scene {
    const char *name;
    DXGI_FORMAT format;
    int w, h;           // of the picture
    int x, y, out_w, out_h; // on the screen, out_w 0: as large as the screen allows
    bool move;          // the window moves with each frame
    bool cover;         // another window lies over a part of the picture
    bool can_overlay;
};

static const Scene scenes[] = {
    {"plain-1x", DXGI_FORMAT_NV12, 1280, 720, 300, 200, 1280, 720, false, false, true},
    {"larger", DXGI_FORMAT_NV12, 1280, 720, 200, 160, 1920, 1080, false, false, true},
    {"smaller", DXGI_FORMAT_NV12, 3840, 2160, 200, 160, 2112, 1188, false, false, true},
    {"ten-bit", DXGI_FORMAT_P010, 1920, 1080, 200, 160, 1920, 1080, false, false, true},
    {"covered", DXGI_FORMAT_NV12, 1920, 1080, 200, 160, 1920, 1080, false, true, true},
    {"moving", DXGI_FORMAT_NV12, 1280, 720, 100, 100, 1280, 720, true, false, true},
    {"off-screen", DXGI_FORMAT_NV12, 1280, 720, -400, -200, 1280, 720, false, false, true},
    {"whole-screen", DXGI_FORMAT_NV12, 3840, 2160, 0, 0, 0, 0, false, false, true},
    {"tiny", DXGI_FORMAT_NV12, 640, 360, 300, 200, 128, 72, false, false, false},
};

static HRESULT fail(const char *what, HRESULT hr)
{
    printf("  FAILED %s: 0x%08lx\n", what, (unsigned long)hr);
    return hr;
}

static LRESULT CALLBACK proc(HWND w, UINT m, WPARAM a, LPARAM b)
{
    return DefWindowProcW(w, m, a, b);
}

static HWND make_window(int x, int y, int w, int h, COLORREF color)
{
    static bool done;
    if (!done) {
        WNDCLASSW c = {};
        c.lpfnWndProc = proc;
        c.hInstance = GetModuleHandleW(nullptr);
        c.lpszClassName = L"VideoPlaneTest";
        RegisterClassW(&c);
        done = true;
    }
    HWND win = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE |
                                   (color == CLR_INVALID ? WS_EX_NOREDIRECTIONBITMAP : 0),
                               L"VideoPlaneTest", L"video plane test", WS_POPUP, x, y, w, h,
                               nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!win)
        return nullptr;
    ShowWindow(win, SW_SHOWNOACTIVATE);
    if (color != CLR_INVALID) {
        HDC dc = GetDC(win);
        RECT r = {0, 0, w, h};
        HBRUSH b = CreateSolidBrush(color);
        FillRect(dc, &r, b);
        DeleteObject(b);
        ReleaseDC(win, dc);
    }
    return win;
}

static void pump()
{
    MSG m;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE))
        DispatchMessageW(&m);
}

// Eight colour bars and a bright column that moves from picture to picture.
static void picture(std::vector<uint8_t> &out, int w, int h, bool ten, int step)
{
    static const uint8_t bars[8][3] = {{180, 128, 128}, {162, 44, 142}, {131, 156, 44},
                                       {112, 72, 58}, {84, 184, 198}, {65, 100, 212},
                                       {35, 212, 114}, {16, 128, 128}};
    const int bpp = ten ? 2 : 1;
    const size_t pitch = (size_t)w * bpp;
    out.resize(pitch * h * 3 / 2);
    const int left = w * step / SOURCES, right = left + w / 32;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const uint8_t v = x >= left && x < right ? 235 : bars[x * 8 / w][0];
            if (ten)
                ((uint16_t *)(out.data() + pitch * y))[x] = (uint16_t)(v << 8);
            else
                out[pitch * y + x] = v;
        }
    uint8_t *uv = out.data() + pitch * h;
    for (int y = 0; y < h / 2; y++)
        for (int x = 0; x < w / 2; x++) {
            const uint8_t *b = bars[x * 2 * 8 / w];
            const bool bright = x * 2 >= left && x * 2 < right;
            for (int c = 0; c < 2; c++) {
                const uint8_t v = bright ? 128 : b[1 + c];
                if (ten)
                    ((uint16_t *)(uv + pitch * y))[x * 2 + c] = (uint16_t)(v << 8);
                else
                    uv[pitch * y + x * 2 + c] = v;
            }
        }
}

struct Result { int frames, overlay, composed, other; };

// A video swap chain is made for a surface handle, as browsers and players do;
// CreateSwapChainForComposition takes RGB formats only.
static HRESULT make_chain(ID3D11Device *dev, IDXGIFactory2 *factory, IDCompositionDevice *dcomp,
                          const DXGI_SWAP_CHAIN_DESC1 &d, IDXGISwapChain1 **chain,
                          IUnknown **content)
{
    Ref<IDXGIFactoryMedia> media;
    HANDLE surface = nullptr;
    HRESULT hr;

    if (FAILED(hr = factory->QueryInterface(__uuidof(IDXGIFactoryMedia), (void **)&media)))
        return fail("IDXGIFactoryMedia", hr);
    if (FAILED(hr = DCompositionCreateSurfaceHandle(COMPOSITIONOBJECT_ALL_ACCESS, nullptr, &surface)))
        return fail("DCompositionCreateSurfaceHandle", hr);
    hr = media->CreateSwapChainForCompositionSurfaceHandle(dev, surface, &d, nullptr, chain);
    if (SUCCEEDED(hr) && FAILED(hr = dcomp->CreateSurfaceFromHandle(surface, content)))
        fail("CreateSurfaceFromHandle", hr);
    CloseHandle(surface);
    return hr;
}

// Which swap chains does Windows make here? Tells a wrong call apart from a
// driver that does not take the format.
static void probe(ID3D11Device *dev, IDXGIFactory2 *factory, IDCompositionDevice *dcomp)
{
    static const struct { const char *name; DXGI_FORMAT format; } formats[] = {
        {"BGRA8", DXGI_FORMAT_B8G8R8A8_UNORM}, {"NV12", DXGI_FORMAT_NV12},
        {"P010", DXGI_FORMAT_P010}, {"YUY2", DXGI_FORMAT_YUY2}};
    static const struct { const char *name; UINT flags; } kinds[] = {
        {"no flag", 0}, {"YUV_VIDEO", DXGI_SWAP_CHAIN_FLAG_YUV_VIDEO},
        {"YUV_VIDEO|FULLSCREEN_VIDEO",
         DXGI_SWAP_CHAIN_FLAG_YUV_VIDEO | DXGI_SWAP_CHAIN_FLAG_FULLSCREEN_VIDEO}};

    for (const auto &f : formats) {
        UINT support = 0;
        const HRESULT hs = dev->CheckFormatSupport(f.format, &support);
        printf("probe %-5s format support 0x%08x (0x%08lx), decoder output %d, video processor in %d out %d, display %d\n",
               f.name, support, (unsigned long)hs, !!(support & D3D11_FORMAT_SUPPORT_DECODER_OUTPUT),
               !!(support & D3D11_FORMAT_SUPPORT_VIDEO_PROCESSOR_INPUT),
               !!(support & D3D11_FORMAT_SUPPORT_VIDEO_PROCESSOR_OUTPUT),
               !!(support & D3D11_FORMAT_SUPPORT_DISPLAY));
        for (const auto &k : kinds)
            for (UINT buffers = 2; buffers <= 3; buffers++) {
                DXGI_SWAP_CHAIN_DESC1 d = {};
                d.Width = 1280; d.Height = 720; d.Format = f.format; d.SampleDesc.Count = 1;
                d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = buffers;
                d.Scaling = DXGI_SCALING_STRETCH; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
                d.AlphaMode = DXGI_ALPHA_MODE_IGNORE; d.Flags = k.flags;
                Ref<IDXGISwapChain1> a, b;
                Ref<IUnknown> content;
                const HRESULT h1 = factory->CreateSwapChainForComposition(dev, &d, nullptr, &a);
                const HRESULT h2 = make_chain(dev, factory, dcomp, d, &b, &content);
                printf("probe %-5s %u buffers, %-26s plain 0x%08lx, surface handle 0x%08lx\n", f.name,
                       buffers, k.name, (unsigned long)h1, (unsigned long)h2);
            }
    }
}

static HRESULT play(ID3D11Device *dev, ID3D11DeviceContext *ctx, IDXGIFactory2 *factory,
                    IDCompositionDevice *dcomp, const Scene &s, int seconds, bool composed,
                    Result *out)
{
    const bool ten = s.format == DXGI_FORMAT_P010;
    const int screen_w = GetSystemMetrics(SM_CXSCREEN), screen_h = GetSystemMetrics(SM_CYSCREEN);
    int out_w = s.out_w, out_h = s.out_h, x = s.x, y = s.y, win_w, win_h;
    HRESULT hr;

    if (out_w == 0) { // the whole screen, black around the picture
        out_w = screen_w;
        out_h = (int)((int64_t)screen_w * s.h / s.w) & ~1;
        if (out_h > screen_h) {
            out_h = screen_h;
            out_w = (int)((int64_t)screen_h * s.w / s.h) & ~1;
        }
        win_w = screen_w;
        win_h = screen_h;
    } else {
        win_w = out_w;
        win_h = out_h;
    }

    Ref<ID3D11Texture2D> source[SOURCES];
    std::vector<uint8_t> bytes;
    for (int i = 0; i < SOURCES; i++) {
        picture(bytes, s.w, s.h, ten, i);
        D3D11_TEXTURE2D_DESC d = {};
        d.Width = s.w; d.Height = s.h; d.MipLevels = 1; d.ArraySize = 1;
        d.Format = s.format; d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        const D3D11_SUBRESOURCE_DATA data = {bytes.data(), (UINT)(s.w * (ten ? 2 : 1)), 0};
        if (FAILED(hr = dev->CreateTexture2D(&d, &data, &source[i])))
            return fail("CreateTexture2D", hr);
    }

    DXGI_SWAP_CHAIN_DESC1 d = {};
    d.Width = s.w; d.Height = s.h; d.Format = s.format; d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 3;
    d.Scaling = DXGI_SCALING_STRETCH; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    d.AlphaMode = DXGI_ALPHA_MODE_IGNORE; d.Flags = DXGI_SWAP_CHAIN_FLAG_YUV_VIDEO;
    Ref<IDXGISwapChain1> chain;
    Ref<IUnknown> content;
    if (FAILED(hr = make_chain(dev, factory, dcomp, d, &chain, &content)))
        return fail("CreateSwapChainForCompositionSurfaceHandle", hr);
    Ref<IDXGISwapChain3> chain3;
    if (SUCCEEDED(chain->QueryInterface(__uuidof(IDXGISwapChain3), (void **)&chain3)) &&
        FAILED(hr = chain3->SetColorSpace1(DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709)))
        fail("SetColorSpace1", hr);
    Ref<IDXGISwapChainMedia> media;
    if (FAILED(hr = chain->QueryInterface(__uuidof(IDXGISwapChainMedia), (void **)&media)))
        return fail("IDXGISwapChainMedia", hr);

    HWND win = make_window(x, y, win_w, win_h, CLR_INVALID);
    HWND cover = s.cover ? make_window(x + win_w / 4, y + win_h / 3, win_w / 3, win_h / 4,
                                       RGB(40, 120, 60)) : nullptr;
    if (!win)
        return fail("CreateWindow", HRESULT_FROM_WIN32(GetLastError()));
    Ref<IDCompositionTarget> target;
    Ref<IDCompositionVisual> visual;
    if (FAILED(hr = dcomp->CreateTargetForHwnd(win, TRUE, &target)) ||
        FAILED(hr = dcomp->CreateVisual(&visual))) {
        DestroyWindow(win);
        return fail("DirectComposition", hr);
    }
    const D2D_MATRIX_3X2_F scale = {{{(float)out_w / s.w, 0.0f, 0.0f, (float)out_h / s.h,
                                      (float)((win_w - out_w) / 2), (float)((win_h - out_h) / 2)}}};
    visual->SetContent(content);
    visual->SetTransform(scale);
    visual->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
    Ref<IDCompositionEffectGroup> effect;
    if (composed) {
        if (FAILED(hr = dcomp->CreateEffectGroup(&effect)) ||
            FAILED(hr = effect->SetOpacity(0.99f)) || FAILED(hr = visual->SetEffect(effect)))
            fail("SetOpacity", hr);
    }
    target->SetRoot(visual);

    const ULONGLONG end = GetTickCount64() + (ULONGLONG)seconds * 1000;
    int moved = 0, step = 5;
    *out = {};
    while (GetTickCount64() < end) {
        Ref<ID3D11Texture2D> back;
        if (FAILED(hr = chain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&back))) {
            fail("GetBuffer", hr);
            break;
        }
        ctx->CopyResource(back, source[out->frames / 6 % SOURCES]);
        if (FAILED(hr = chain->Present(1, 0))) {
            fail("Present", hr);
            break;
        }
        if (out->frames++ == 0 && FAILED(hr = dcomp->Commit())) {
            fail("Commit", hr);
            break;
        }
        if (s.move) {
            moved += step;
            if (moved > 600 || moved <= 0)
                step = -step;
            SetWindowPos(win, nullptr, x + moved, y + moved / 2, 0, 0,
                         SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
        pump();
        DXGI_FRAME_STATISTICS_MEDIA st = {};
        if (SUCCEEDED(media->GetFrameStatisticsMedia(&st))) {
            if (st.CompositionMode == DXGI_FRAME_PRESENTATION_MODE_OVERLAY)
                out->overlay++;
            else if (st.CompositionMode == DXGI_FRAME_PRESENTATION_MODE_COMPOSED)
                out->composed++;
            else
                out->other++;
        }
    }
    target->SetRoot(nullptr);
    dcomp->Commit();
    if (cover)
        DestroyWindow(cover);
    DestroyWindow(win);
    pump();
    ctx->ClearState();
    ctx->Flush();
    return hr;
}

static void outputs(IDXGIAdapter *adapter, ID3D11Device *dev)
{
    Ref<IDXGIOutput> o;
    for (UINT i = 0; adapter->EnumOutputs(i, &o) == S_OK; i++) {
        Ref<IDXGIOutput2> o2;
        Ref<IDXGIOutput4> o4;
        printf("output %u: SupportsOverlays %d\n", i,
               SUCCEEDED(o->QueryInterface(__uuidof(IDXGIOutput2), (void **)&o2)) ? o2->SupportsOverlays() : -1);
        if (FAILED(o->QueryInterface(__uuidof(IDXGIOutput4), (void **)&o4)))
            continue;
        const struct { const char *n; DXGI_FORMAT f; DXGI_COLOR_SPACE_TYPE c; } q[] = {
            {"BGRA8", DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709},
            {"NV12", DXGI_FORMAT_NV12, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709},
            {"P010", DXGI_FORMAT_P010, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709},
            {"P010 HDR", DXGI_FORMAT_P010, DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020}};
        for (const auto &e : q) {
            UINT a = 0, b = 0;
            const HRESULT h1 = o4->CheckOverlaySupport(e.f, dev, &a);
            const HRESULT h2 = o4->CheckOverlayColorSpaceSupport(e.f, e.c, dev, &b);
            printf("  %-8s overlay support 0x%x (0x%08lx), colour 0x%x (0x%08lx)\n", e.n, a,
                   (unsigned long)h1, b, (unsigned long)h2);
        }
    }
}

int main(int argc, char **argv)
{
    int seconds = 6, bad = 0;
    bool composed = false, only_probe = false;
    const char *only = nullptr, *expect = nullptr;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--seconds")) seconds = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "--scene")) only = argv[i + 1];
        else if (!strcmp(argv[i], "--expect")) expect = argv[i + 1];
        else if (!strcmp(argv[i], "--composed")) composed = atoi(argv[i + 1]) != 0;
        else if (!strcmp(argv[i], "--probe")) only_probe = atoi(argv[i + 1]) != 0;
    }
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    Ref<ID3D11Device> dev;
    Ref<ID3D11DeviceContext> ctx;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                   nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr))
        return fail("D3D11CreateDevice", hr), 2;
    Ref<IDXGIDevice> dxgi;
    Ref<IDXGIAdapter> adapter;
    Ref<IDXGIFactory2> factory;
    Ref<IDCompositionDevice> dcomp;
    if (FAILED(hr = dev->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi)) ||
        FAILED(hr = dxgi->GetAdapter(&adapter)) ||
        FAILED(hr = adapter->GetParent(__uuidof(IDXGIFactory2), (void **)&factory)) ||
        FAILED(hr = DCompositionCreateDevice(dxgi, __uuidof(IDCompositionDevice), (void **)&dcomp)))
        return fail("DXGI or DirectComposition", hr), 2;
    DXGI_ADAPTER_DESC ad = {};
    adapter->GetDesc(&ad);
    printf("adapter: %ls\n", ad.Description);
    outputs(adapter, dev);
    if (only_probe) {
        probe(dev, factory, dcomp);
        return 0;
    }

    for (const Scene &s : scenes) {
        if (only && strcmp(only, s.name))
            continue;
        Result r;
        hr = play(dev, ctx, factory, dcomp, s, seconds, composed, &r);
        const int seen = r.overlay + r.composed + r.other;
        const int percent = seen ? r.overlay * 100 / seen : 0;
        // The first frames of a scene are composed until Windows moves them over.
        const bool in_overlay = percent >= 60;
        const bool wrong = FAILED(hr) || r.frames < seconds * 20 ||
                           (expect && !strcmp(expect, "overlay") && s.can_overlay && !in_overlay) ||
                           (expect && !strcmp(expect, "composed") && r.overlay != 0);
        printf("scene %-12s frames %4d, %5.1f/s, overlay %3d%%, composed %d, other %d: %s\n",
               s.name, r.frames, (double)r.frames / seconds, percent, r.composed, r.other,
               wrong ? "WRONG" : "ok");
        bad += wrong;
        Sleep(500);
    }
    hr = dev->GetDeviceRemovedReason();
    if (hr != S_OK) {
        fail("the device was removed", hr);
        bad++;
    }
    printf("video plane test: %s\n", bad ? "FAIL" : "PASS");
    return bad ? 1 : 0;
}
