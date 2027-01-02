/* SPDX-License-Identifier: MIT */
/* panel10 [sdr|pq|bgra8]: no argument reports the Windows output only. bgra8 is
 * the same test with an ordinary 8-bit swapchain, as a control. The optional
 * 8-second native-size flip test never changes the desktop mode or HDR switch.
 * Match the internal monitor ID, not an adapter index or the default screen.
 * Build with aarch64-w64-mingw32-clang panel10.c -ld3d11 -ldxgi -luser32 */
#ifdef _WIN32
#define WINVER 0x0A00
#endif
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned pq_code(double nits)
{
    const double y = pow(nits / 10000.0, 2610.0 / 16384.0);
    return (unsigned)lround(1023.0 * pow((3424.0 + 2413.0 * 32.0 * y) /
        (4096.0 + 2392.0 * 32.0 * y), 2523.0 / 32.0));
}

static uint32_t rgb(unsigned r, unsigned g, unsigned b)
{
    return UINT32_C(0xc0000000) | r | (g << 10) | (b << 20);
}

/* Compare the full ramp with an intentionally quantized reference. The
 * channel patches are red/green/blue from left to right. In HDR keep all
 * highlights within a short strip, not a full-screen flash. */
static void pattern(uint32_t *pixels, unsigned w, unsigned h, int pq)
{
    static const unsigned nits[] = {1, 5, 10, 25, 50, 100, 200, 400, 800, 1600};
    unsigned code[10];
    for (unsigned i = 0; i < 10; ++i)
        code[i] = pq_code(nits[i]);
    for (unsigned y = 0; y < h; ++y) {
        for (unsigned x = 0; x < w; ++x) {
            unsigned v = x * 1024 / w;
            if (pq)
                v = y >= h / 3 && y < h / 2 ? code[x * 10 / w] : 0;
            else if (y >= h / 3)
                v = ((v * 255 + 511) / 1023 * 1023 + 127) / 255;
            uint32_t p = rgb(v, v, v);
            if (y >= 2 * h / 3) {
                unsigned c = pq ? code[4] : 640;
                p = rgb(x < w / 3 ? c : 0, x >= w / 3 && x < 2 * w / 3 ? c : 0,
                        x >= 2 * w / 3 ? c : 0);
            }
            pixels[y * w + x] = p;
        }
    }
}

#ifndef _WIN32
int main(void)
{
    uint32_t p[1024 * 6];
    pattern(p, 1024, 6, 0);
    unsigned levels = 1;
    for (unsigned i = 0; i < 1024; ++i) {
        if (p[i] != 0xc0000000u + i * 0x100401u) return 1;
        if (i && p[2048 + i] != p[2047 + i]) ++levels;
    }
    if (levels != 256 || p[4096] != 0xc0000280u || p[5119] != 0xe8000000u)
        return 2;
    pattern(p, 1024, 6, 1);
    if ((p[2048] & 1023) != 153 || (p[2560] & 1023) != 520 ||
        (p[3071] & 1023) != 822 || p[0] != 0xc0000000u) return 3;
    puts("RGB10: 1024/256 levels, channel order and 1/100/1600 nit PQ codes OK");
    return 0;
}
#else
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#define TRY(expr) do { HRESULT hr_ = (expr); if (hr_ != S_OK) { \
    fprintf(stderr, "%s: %08lx\n", #expr, (unsigned long)hr_); return 1; } } while (0)

int main(int argc, char **argv)
{
    int pq = argc == 2 && !strcmp(argv[1], "pq");
    int bgra8 = argc == 2 && !strcmp(argv[1], "bgra8");
    if (argc > 2 || (argc == 2 && !pq && !bgra8 && strcmp(argv[1], "sdr"))) return 2;
    setvbuf(stdout, NULL, _IONBF, 0);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    IDXGIFactory2 *factory;
    IDXGIAdapter1 *adapter;
    IDXGIOutput *output;
    IDXGIOutput6 *output6;
    DXGI_OUTPUT_DESC1 info;
    TRY(CreateDXGIFactory1(&IID_IDXGIFactory2, (void **)&factory));
    for (UINT a = 0; ; ++a) {
        HRESULT hr = IDXGIFactory2_EnumAdapters1(factory, a, &adapter);
        if (hr == DXGI_ERROR_NOT_FOUND) {
            fputs("No active APP1414 panel found.\n", stderr);
            return 3;
        }
        TRY(hr);
        for (UINT i = 0; ; ++i) {
            hr = IDXGIAdapter1_EnumOutputs(adapter, i, &output);
            if (hr == DXGI_ERROR_NOT_FOUND) break;
            TRY(hr);
            DXGI_OUTPUT_DESC desc;
            TRY(IDXGIOutput_GetDesc(output, &desc));
            DISPLAY_DEVICEW monitor = {.cb = sizeof(monitor)};
            if (desc.AttachedToDesktop &&
                EnumDisplayDevicesW(desc.DeviceName, 0, &monitor, 0)) {
                printf("%ls %ls\n", desc.DeviceName, monitor.DeviceID);
                if (!_wcsnicmp(monitor.DeviceID, L"MONITOR\\APP1414\\", 16))
                    goto panel;
            }
            IDXGIOutput_Release(output);
        }
        IDXGIAdapter1_Release(adapter);
    }
panel:
    TRY(IDXGIOutput_QueryInterface(output, &IID_IDXGIOutput6, (void **)&output6));
    TRY(IDXGIOutput6_GetDesc1(output6, &info));
    RECT r = info.DesktopCoordinates;
    UINT w = r.right - r.left, h = r.bottom - r.top;
    printf("%ls %ux%u bpc=%u space=%u max=%.1f full=%.1f nits\n", info.DeviceName,
           w, h, info.BitsPerColor, info.ColorSpace, info.MaxLuminance,
           info.MaxFullFrameLuminance);
    if (argc == 1) return 0;
    DXGI_COLOR_SPACE_TYPE space = pq ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 :
                                      DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    if (!info.AttachedToDesktop ||
        w != 3456 || (h != 2160 && h != 2234) || info.ColorSpace != space) {
        fputs("Need the internal panel at native size and the requested Windows color space.\n", stderr);
        return 3;
    }
    if (info.BitsPerColor != 10 && !bgra8)
        printf("Windows reports %u bits per color; RGB10 presents go ahead.\n",
               info.BitsPerColor);
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    TRY(D3D11CreateDevice((IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN,
        NULL, 0, NULL, 0, D3D11_SDK_VERSION, &dev, NULL, &ctx));
    HWND window = CreateWindowExW(0, L"STATIC", L"Panel RGB10", WS_POPUP,
        r.left, r.top, w, h, NULL, NULL, GetModuleHandleW(NULL), NULL);
    if (!window) return 4;
    DXGI_SWAP_CHAIN_DESC1 d = {.Width = w, .Height = h,
        .Format = bgra8 ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R10G10B10A2_UNORM,
        .SampleDesc = {1, 0},
        .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, .BufferCount = 2,
        .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD, .AlphaMode = DXGI_ALPHA_MODE_IGNORE};
    IDXGISwapChain1 *base;
    IDXGISwapChain3 *chain;
    TRY(IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)dev, window,
                                             &d, NULL, NULL, &base));
    TRY(IDXGISwapChain1_QueryInterface(base, &IID_IDXGISwapChain3, (void **)&chain));
    UINT flags = 0;
    TRY(IDXGISwapChain3_CheckColorSpaceSupport(chain, space, &flags));
    if (!(flags & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT)) return 5;
    TRY(IDXGISwapChain3_SetColorSpace1(chain, space));
    ID3D11Texture2D *buffer, *source;
    TRY(IDXGISwapChain3_GetBuffer(chain, 0, &IID_ID3D11Texture2D, (void **)&buffer));
    uint32_t *pixels = malloc(w * h * sizeof(*pixels));
    if (!pixels) return 6;
    pattern(pixels, w, h, pq);
    for (size_t i = 0; bgra8 && i < (size_t)w * h; ++i) {
        uint32_t p = pixels[i];
        pixels[i] = UINT32_C(0xff000000) | ((p >> 2) & 0xff) << 16 |
                    ((p >> 12) & 0xff) << 8 | ((p >> 22) & 0xff);
    }
    D3D11_SUBRESOURCE_DATA data = {pixels, w * 4, 0};
    D3D11_TEXTURE2D_DESC t = {.Width = w, .Height = h, .MipLevels = 1,
        .ArraySize = 1, .Format = d.Format, .SampleDesc = {1, 0},
        .Usage = D3D11_USAGE_IMMUTABLE, .BindFlags = D3D11_BIND_SHADER_RESOURCE};
    TRY(ID3D11Device_CreateTexture2D(dev, &t, &data, &source));
    /* The back buffer may store its channels in another order than the
     * source. Every copy has to convert, so a round trip returns the same
     * 10-bit values. */
    ID3D11Texture2D *staging;
    D3D11_MAPPED_SUBRESOURCE map;
    t.Usage = D3D11_USAGE_STAGING;
    t.BindFlags = 0;
    t.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    TRY(ID3D11Device_CreateTexture2D(dev, &t, NULL, &staging));
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)buffer, (ID3D11Resource *)source);
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)staging, (ID3D11Resource *)buffer);
    TRY(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &map));
    size_t wrong = 0;
    for (UINT y = 0; y < h; ++y) {
        const uint32_t *row = (const uint32_t *)((const char *)map.pData + (size_t)y * map.RowPitch);
        for (UINT x = 0; x < w; ++x)
            if (row[x] != pixels[(size_t)y * w + x] && !wrong++)
                printf("readback differs at %u,%u: %08x, drew %08x\n", x, y,
                       (unsigned)row[x], (unsigned)pixels[(size_t)y * w + x]);
    }
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)staging, 0);
    ID3D11Texture2D_Release(staging);
    printf("readback: %zu of %zu pixels differ\n", wrong, (size_t)w * h);
    free(pixels);
    ShowWindow(window, SW_SHOW);
    ULONGLONG end = GetTickCount64() + 8000;
    unsigned frames = 0;
    while (GetTickCount64() < end && !(GetAsyncKeyState(VK_ESCAPE) & 0x8000)) {
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        if (!IsWindow(window)) break;
        ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)buffer, (ID3D11Resource *)source);
        TRY(IDXGISwapChain3_Present(chain, 1, 0));
        ++frames;
    }
    DestroyWindow(window);
    printf("%s: %u DXGI presents (not proof of physical scanout)\n", argv[1], frames);
    return frames ? 0 : 7;
}
#endif
