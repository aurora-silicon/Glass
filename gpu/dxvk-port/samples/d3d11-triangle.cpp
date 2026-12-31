// d3d11-triangle.cpp — minimal D3D11CreateDeviceAndSwapChain triangle, for
// exercising an app-local DXVK d3d11.dll + dxgi.dll on Windows-ARM64.
//
// SPDX-License-Identifier: MIT
// Copyright (c) 2026 this project (windows-on-apple-silicon)
//
// Why this file exists instead of DXVK's own in-tree test: DXVK used to ship
// tests/d3d11/test_d3d11_triangle.cpp (confirmed present through tag v1.9.4),
// but it is gone from the tree at our pin (doitsujin/dxvk commit
// 1a5919b7edd111887648d1e8bf0c32733e2e00d3, and even the older tag v2.4.1 has
// no tests/ directory at all — VERIFIED via the GitHub trees API, both
// checked during this build). directx-layer-plan.md §6/D2 anticipates this
// exact fork in the road: "d3d11-triangle (or a ~200-line
// D3D11CreateDeviceAndSwapChain sample built with the same mingw)". This is
// that fallback: a clean-room rewrite, not derived from DXVK's old test file,
// so it carries our own MIT license rather than DXVK's zlib one.
//
// Design notes:
//  - Links against the *standard* mingw import libraries for d3d11, dxgi,
//    and d3dcompiler (libd3d11.a / libdxgi.a / libd3dcompiler.a from
//    llvm-mingw's aarch64-w64-mingw32 sysroot) — i.e. the normal ABI a game
//    would link against. The DXVK deployment model (plan §3.2) is: app-local
//    d3d11.dll + dxgi.dll sit next to the .exe and satisfy those *same*
//    import names at load time, so nothing here is DXVK-specific at the
//    source level. That's the point — this is what "does a normal D3D11 app
//    work against our drop-in DXVK" actually tests.
//  - Shaders are compiled at runtime with D3DCompile() from embedded HLSL
//    source, exactly like the classic MS D3D11 tutorials and DXVK's own old
//    test did. This is a genuine *runtime* dependency on d3dcompiler_47.dll
//    being resolvable (system-inbox on desktop Windows since Win8; NOT
//    verified present on Windows-on-ARM64 by this build — flagged in
//    BUILD-STATUS.md as an open question for the execution rung, not this
//    build rung). No attempt was made to precompile DXBC bytecode offline:
//    no dxc/fxc is available in this macOS toolchain (checked: not in
//    llvm-mingw, not in Homebrew) and hand-authoring a DXBC blob is not a
//    reliable substitute for a real compiler.
//  - No WASAPI/XInput/etc — deliberately the smallest program that opens a
//    window, gets a swapchain, clears it, and draws one triangle.

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <dxgi1_2.h>

#include <cstdio>
#include <cwchar>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")

namespace {

const char kShaderSrc[] = R"hlsl(
struct VsOut {
  float4 pos   : SV_POSITION;
  float3 color : COLOR0;
};

VsOut VSMain(float2 pos : POSITION, float3 color : COLOR0) {
  VsOut o;
  o.pos = float4(pos, 0.0, 1.0);
  o.color = color;
  return o;
}

float4 PSMain(VsOut i) : SV_TARGET {
  return float4(i.color, 1.0);
}
)hlsl";

struct Vertex {
  float x, y;
  float r, g, b;
};

const Vertex kTriangle[3] = {
  {  0.0f,  0.5f, 1.0f, 0.0f, 0.0f },
  {  0.5f, -0.5f, 0.0f, 1.0f, 0.0f },
  { -0.5f, -0.5f, 0.0f, 0.0f, 1.0f },
};

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  if (msg == WM_DESTROY) {
    PostQuitMessage(0);
    return 0;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

bool Fail(const char *what, HRESULT hr) {
  char buf[256];
  std::snprintf(buf, sizeof(buf), "%s failed: hr=0x%08lx\n", what,
                static_cast<unsigned long>(hr));
  OutputDebugStringA(buf);
  std::fputs(buf, stderr);
  return false;
}

bool ReportModule(const wchar_t *name) {
  HMODULE module = GetModuleHandleW(name);
  wchar_t path[MAX_PATH] = {};
  char marker[2 * MAX_PATH];
  if (!module || !GetModuleFileNameW(module, path, MAX_PATH)) {
    std::snprintf(marker, sizeof(marker),
                  "Aurora D3D11 triangle: required module %ls ABSENT\n", name);
    OutputDebugStringA(marker);
    return false;
  }
  std::snprintf(marker, sizeof(marker),
                "Aurora D3D11 triangle: module %ls = %ls\n", name, path);
  OutputDebugStringA(marker);
  return true;
}

bool IsAppleAgxAdapter(const wchar_t *description) {
  // The adapter is ACPI-enumerated, so DXGI's PCI VendorId/DeviceId fields
  // are not a stable identity channel.  This executable is only a bounded
  // bring-up probe; select the same project-owned adapter name emitted by
  // AppleAgxWddm and verify the loaded module chain below.
  return description != nullptr &&
         (std::wcsstr(description, L"Apple Silicon AGX GPU") == description ||
          std::wcsstr(description, L"Apple M2") != nullptr);
}

} // namespace

// Present() sync interval. 1 (the default) throttles the app to one present
// per composition vblank, which means the number this harness reports is the
// COMPOSITOR's cadence, not what the app or the GPU could sustain. --sync=0
// removes that throttle, so the two runs together separate "we are vsync
// paced" from "we are latency bound". Without both numbers a low fps here is
// unattributable.
static unsigned g_syncInterval = 1;
static unsigned g_bufferCount = 3;
// --submits=N issues N extra draw+Flush pairs per frame. A Flush is what turns
// queued work into an actual kernel submission, so this is the only way to put
// the submit path under the load a real game creates. The plain triangle issues
// about one submit per frame, which is ~39/s -- far too few for submit cost to
// show up at all, let alone dominate.
static unsigned g_submitsPerFrame = 0;
// --borderless makes the window cover the whole panel with no frame. That is
// the shape DWM can hand straight to the display hardware as an overlay plane
// instead of compositing, so it is the only configuration in which MPO can
// engage at all. A small windowed surface always needs composition.
static bool g_borderless = false;
static unsigned g_width = 800;
static unsigned g_height = 600;
static DXGI_FRAME_STATISTICS g_statsWarm = {};
static bool g_statsWarmValid = false;
static long long g_presentTicks = 0;
static long long g_outsideTicks = 0;
static LARGE_INTEGER g_lastFrameEnd = {};
static unsigned g_timedFrames = 0;

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
  unsigned frameLimit = 0;
  const wchar_t *syncArg = std::wcsstr(GetCommandLineW(), L"--sync=");
  if (syncArg) {
    wchar_t *syncEnd = nullptr;
    const unsigned long parsedSync = std::wcstoul(syncArg + 7, &syncEnd, 10);
    if (syncEnd != syncArg + 7 && parsedSync <= 4ul)
      g_syncInterval = static_cast<unsigned>(parsedSync);
  }
  if (std::wcsstr(GetCommandLineW(), L"--borderless") != nullptr) {
    g_borderless = true;
    g_width = (unsigned)GetSystemMetrics(SM_CXSCREEN);
    g_height = (unsigned)GetSystemMetrics(SM_CYSCREEN);
    if (g_width == 0u || g_height == 0u) { g_width = 800; g_height = 600; }
  }
  const wchar_t *submitsArg = std::wcsstr(GetCommandLineW(), L"--submits=");
  if (submitsArg) {
    wchar_t *subEnd = nullptr;
    const unsigned long parsedSub = std::wcstoul(submitsArg + 10, &subEnd, 10);
    if (subEnd != submitsArg + 10 && parsedSub <= 256ul)
      g_submitsPerFrame = static_cast<unsigned>(parsedSub);
  }
  const wchar_t *buffersArg = std::wcsstr(GetCommandLineW(), L"--buffers=");
  if (buffersArg) {
    wchar_t *bufEnd = nullptr;
    const unsigned long parsedBuf = std::wcstoul(buffersArg + 10, &bufEnd, 10);
    if (bufEnd != buffersArg + 10 && parsedBuf >= 2ul && parsedBuf <= 16ul)
      g_bufferCount = static_cast<unsigned>(parsedBuf);
  }
  const wchar_t *framesArg = std::wcsstr(GetCommandLineW(), L"--frames=");
  if (framesArg) {
    wchar_t *end = nullptr;
    const unsigned long parsed = std::wcstoul(framesArg + 9, &end, 10);
    if (end != framesArg + 9 && parsed <= 1000000ul)
      frameLimit = static_cast<unsigned>(parsed);
  }

  wchar_t station[64] = {};
  DWORD stationBytes = 0;
  if (GetUserObjectInformationW(GetProcessWindowStation(), UOI_NAME,
                                station, sizeof(station), &stationBytes)) {
    char marker[192];
    DWORD session = 0xffffffffu;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    std::snprintf(marker, sizeof(marker),
                  "Aurora D3D11 triangle: window station=%ls session=%lu\n",
                  station, session);
    OutputDebugStringA(marker);
  }

  WNDCLASSW wc = {};
  wc.lpfnWndProc = WndProc;
  wc.hInstance = hInstance;
  wc.lpszClassName = L"DxvkD3D11TriangleWndClass";
  RegisterClassW(&wc);

  HWND hwnd = CreateWindowExW(
      0, wc.lpszClassName, L"DXVK D3D11 triangle (aarch64-w64-mingw32)",
      g_borderless ? WS_POPUP : WS_OVERLAPPEDWINDOW,
      g_borderless ? 0 : CW_USEDEFAULT, g_borderless ? 0 : CW_USEDEFAULT,
      (int)g_width, (int)g_height,
      nullptr, nullptr, hInstance, nullptr);
  if (!hwnd) {
    return Fail("CreateWindowExW", HRESULT_FROM_WIN32(GetLastError())) ? 0 : 1;
  }
  ShowWindow(hwnd, nCmdShow);

  /* FLIP_DISCARD, not DISCARD.
   *
   * The legacy blt swap effect made this sample useless as a measurement: the
   * driver refuses blt presents on a normal context (FLIP_PRESENT reject_reason
   * 2, NOT_FLIP), so every frame this app "presented" was rejected, it rendered
   * a black window, and the panel numbers it produced described the rejection
   * path rather than the desktop. Measured on 0.1.755: 600 of 627 flip-present
   * entries in one run were this sample's rejected blts.
   *
   * FLIP_DISCARD is also what DWM and every modern app actually use, which is
   * the entire point of measuring with it. BufferCount goes to 3 because the
   * flip model requires at least 2 and a third lets the app keep drawing while
   * one buffer is queued and one is on the panel -- without it the app blocks
   * on the swapchain and measures our present latency twice over.
   *
   * FLIP_DISCARD requires a flip-model-legal format: R8G8B8A8_UNORM qualifies,
   * and the driver already reports it display-capable (support 0x13def3f3). */
  DXGI_SWAP_CHAIN_DESC scd = {};
  // --buffers=N. If Present is blocking because the compositor has not handed a
  // back buffer back yet, more buffers buy the app more frames of slack and fps
  // rises until it meets the real limit. If fps does not move at all, the app is
  // not buffer starved and the wait is something else.
  scd.BufferCount = g_bufferCount;
  scd.BufferDesc.Width = g_width;
  scd.BufferDesc.Height = g_height;
  scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  scd.BufferDesc.RefreshRate.Numerator = 60;
  scd.BufferDesc.RefreshRate.Denominator = 1;
  scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  scd.OutputWindow = hwnd;
  scd.SampleDesc.Count = 1;
  scd.Windowed = TRUE;
  scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

  D3D_FEATURE_LEVEL requested[] = { D3D_FEATURE_LEVEL_11_0 };
  D3D_FEATURE_LEVEL obtained;

  ID3D11Device *device = nullptr;
  ID3D11DeviceContext *context = nullptr;
  IDXGISwapChain *swapchain = nullptr;
  IDXGIFactory1 *factory = nullptr;
  IDXGIAdapter1 *agxAdapter = nullptr;
  HRESULT hr;

  hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1),
                          reinterpret_cast<void **>(&factory));
  if (FAILED(hr)) return Fail("CreateDXGIFactory1", hr) ? 0 : 1;
  for (UINT adapterIndex = 0; ; ++adapterIndex) {
    IDXGIAdapter1 *candidate = nullptr;
    DXGI_ADAPTER_DESC1 candidateDesc = {};
    if (factory->EnumAdapters1(adapterIndex, &candidate) != S_OK)
      break;
    if (SUCCEEDED(candidate->GetDesc1(&candidateDesc))) {
      char marker[512];
      std::snprintf(marker, sizeof(marker),
                    "Aurora D3D11 triangle: enum[%u]=%ls vendor=0x%04x "
                    "device=0x%04x flags=0x%x\n",
                    adapterIndex, candidateDesc.Description,
                    candidateDesc.VendorId, candidateDesc.DeviceId,
                    candidateDesc.Flags);
      OutputDebugStringA(marker);
      if (IsAppleAgxAdapter(candidateDesc.Description)) {
        agxAdapter = candidate;
        break;
      }
    }
    candidate->Release();
  }
  factory->Release();
  if (!agxAdapter) {
    OutputDebugStringA("Aurora D3D11 triangle: Apple AGX adapter absent\n");
    return 1;
  }

  UINT flags = 0;
#ifndef NDEBUG
  flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif

  hr = D3D11CreateDeviceAndSwapChain(
      agxAdapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
      requested, 1, D3D11_SDK_VERSION, &scd, &swapchain, &device,
      &obtained, &context);
  // The guest has no D3D11 debug layer installed, so a debug-flagged create
  // returns DXGI_ERROR_SDK_COMPONENT_MISSING and no device is made at all.
  // This sample is a benchmark harness: a run that creates no device still
  // spins its frame loop and reports a large fps that measures nothing, which
  // is worse than failing. Drop the flag and retry.
  if (hr == 0x887A002D /* DXGI_ERROR_SDK_COMPONENT_MISSING */ &&
      (flags & D3D11_CREATE_DEVICE_DEBUG) != 0) {
    flags &= ~(UINT)D3D11_CREATE_DEVICE_DEBUG;
    hr = D3D11CreateDeviceAndSwapChain(
        agxAdapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
        requested, 1, D3D11_SDK_VERSION, &scd, &swapchain, &device,
        &obtained, &context);
  }
  agxAdapter->Release();
  if (FAILED(hr)) {
    return Fail("D3D11CreateDeviceAndSwapChain", hr) ? 0 : 1;
  }
  {
    IDXGIDevice *dxgiDevice = nullptr;
    IDXGIAdapter *selectedAdapter = nullptr;
    DXGI_ADAPTER_DESC desc = {};
    char marker[512];
    hr = device->QueryInterface(__uuidof(IDXGIDevice),
                                reinterpret_cast<void **>(&dxgiDevice));
    if (FAILED(hr)) return Fail("QueryInterface(IDXGIDevice)", hr) ? 0 : 1;
    hr = dxgiDevice->GetAdapter(&selectedAdapter);
    dxgiDevice->Release();
    if (FAILED(hr)) return Fail("IDXGIDevice::GetAdapter", hr) ? 0 : 1;
    hr = selectedAdapter->GetDesc(&desc);
    selectedAdapter->Release();
    if (FAILED(hr)) return Fail("IDXGIAdapter::GetDesc", hr) ? 0 : 1;
    std::snprintf(marker, sizeof(marker),
                  "Aurora D3D11 triangle: adapter=%ls vendor=0x%04x "
                  "device=0x%04x feature=0x%04x\n",
                  desc.Description, desc.VendorId, desc.DeviceId,
                  static_cast<unsigned>(obtained));
    OutputDebugStringA(marker);
    const bool tritonLoaded =
        ReportModule(L"AuroraD3D11Triton.dll") ||
        ReportModule(L"AuroraD3D11Triton-next.dll");
    if (!IsAppleAgxAdapter(desc.Description) ||
        !tritonLoaded ||
        !ReportModule(L"dxvk_d3d11.dll") ||
        !ReportModule(L"vulkan_asahi.dll")) {
      OutputDebugStringA("Aurora D3D11 triangle: registered AGX stack absent\n");
      return 1;
    }
  }

  ID3D11Texture2D *backbuffer = nullptr;
  hr = swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                             reinterpret_cast<void **>(&backbuffer));
  if (FAILED(hr)) return Fail("GetBuffer", hr) ? 0 : 1;

  ID3D11RenderTargetView *rtv = nullptr;
  hr = device->CreateRenderTargetView(backbuffer, nullptr, &rtv);
  backbuffer->Release();
  if (FAILED(hr)) return Fail("CreateRenderTargetView", hr) ? 0 : 1;

  ID3DBlob *vsBlob = nullptr, *psBlob = nullptr, *errBlob = nullptr;
  hr = D3DCompile(kShaderSrc, sizeof(kShaderSrc) - 1, "triangle.hlsl",
                   nullptr, nullptr, "VSMain", "vs_4_0", 0, 0, &vsBlob,
                   &errBlob);
  if (FAILED(hr)) {
    if (errBlob) {
      std::fputs(static_cast<const char *>(errBlob->GetBufferPointer()),
                 stderr);
      errBlob->Release();
    }
    return Fail("D3DCompile(VSMain)", hr) ? 0 : 1;
  }

  hr = D3DCompile(kShaderSrc, sizeof(kShaderSrc) - 1, "triangle.hlsl",
                   nullptr, nullptr, "PSMain", "ps_4_0", 0, 0, &psBlob,
                   &errBlob);
  if (FAILED(hr)) {
    if (errBlob) {
      std::fputs(static_cast<const char *>(errBlob->GetBufferPointer()),
                 stderr);
      errBlob->Release();
    }
    return Fail("D3DCompile(PSMain)", hr) ? 0 : 1;
  }

  ID3D11VertexShader *vs = nullptr;
  ID3D11PixelShader *ps = nullptr;
  device->CreateVertexShader(vsBlob->GetBufferPointer(),
                              vsBlob->GetBufferSize(), nullptr, &vs);
  device->CreatePixelShader(psBlob->GetBufferPointer(),
                             psBlob->GetBufferSize(), nullptr, &ps);

  D3D11_INPUT_ELEMENT_DESC layoutDesc[] = {
    { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0,
      D3D11_INPUT_PER_VERTEX_DATA, 0 },
    { "COLOR", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 8,
      D3D11_INPUT_PER_VERTEX_DATA, 0 },
  };
  ID3D11InputLayout *inputLayout = nullptr;
  device->CreateInputLayout(layoutDesc, 2, vsBlob->GetBufferPointer(),
                             vsBlob->GetBufferSize(), &inputLayout);
  vsBlob->Release();
  psBlob->Release();

  D3D11_BUFFER_DESC vbd = {};
  vbd.ByteWidth = sizeof(kTriangle);
  vbd.Usage = D3D11_USAGE_IMMUTABLE;
  vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
  D3D11_SUBRESOURCE_DATA vinit = {};
  vinit.pSysMem = kTriangle;
  ID3D11Buffer *vbuf = nullptr;
  device->CreateBuffer(&vbd, &vinit, &vbuf);

  D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)g_width, (float)g_height, 0.0f, 1.0f };

  bool running = true;
  unsigned framesPresented = 0;
  while (running) {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      if (msg.message == WM_QUIT) running = false;
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    if (!running) break;

    const float clear[4] = { 0.05f, 0.05f, 0.08f, 1.0f };
    context->OMSetRenderTargets(1, &rtv, nullptr);
    context->ClearRenderTargetView(rtv, clear);
    context->RSSetViewports(1, &vp);

    UINT stride = sizeof(Vertex), offset = 0;
    context->IASetInputLayout(inputLayout);
    context->IASetVertexBuffers(0, 1, &vbuf, &stride, &offset);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(vs, nullptr, 0);
    context->PSSetShader(ps, nullptr, 0);
    context->Draw(3, 0);

    for (unsigned extra = 0; extra < g_submitsPerFrame; ++extra) {
      context->Draw(3, 0);
      context->Flush();
    }

    // Split the frame into "time inside Present" and "time everywhere else".
    // The driver has already proved its own present cost is ~10 ms and that the
    // GPU retires a submit in ~1.9 ms, yet a frame takes ~45 ms. Whoever owns
    // the missing ~35 ms is either blocking this thread inside Present or is
    // not this thread at all, and only this split can tell them apart.
    LARGE_INTEGER presentBegin;
    QueryPerformanceCounter(&presentBegin);
    hr = swapchain->Present(g_syncInterval, 0);
    {
      LARGE_INTEGER presentEnd;
      QueryPerformanceCounter(&presentEnd);
      g_presentTicks += presentEnd.QuadPart - presentBegin.QuadPart;
      if (g_lastFrameEnd.QuadPart != 0)
        g_outsideTicks += presentBegin.QuadPart - g_lastFrameEnd.QuadPart;
      g_lastFrameEnd = presentEnd;
      ++g_timedFrames;
    }
    if (FAILED(hr)) {
      Fail("Present", hr);
      running = false;
      framesPresented = 0;
      break;
    }
    ++framesPresented;
    if (framesPresented == 30u) {
      // Warm sample. Taken after the swapchain has settled so the delta below
      // measures steady state rather than startup.
      (void)swapchain->GetFrameStatistics(&g_statsWarm);
      g_statsWarmValid = true;
    }
    if (frameLimit != 0 && framesPresented >= frameLimit)
      running = false;
  }

  IDXGISwapChain *statsSwapchain = swapchain;
  {
    DXGI_FRAME_STATISTICS fsEarly = {};
    (void)statsSwapchain->GetFrameStatistics(&fsEarly);
  }
  vbuf->Release();
  inputLayout->Release();
  vs->Release();
  ps->Release();
  rtv->Release();
  context->Release();
  device->Release();
  DestroyWindow(hwnd);
  if (framesPresented == 0) {
    statsSwapchain->Release();
    return 1;
  }
  {
    char marker[128];
    std::snprintf(marker, sizeof(marker),
                  "J414S_D3D11_WINDOWED_PRESENT_PASS frames=%u\n",
                  framesPresented);
    OutputDebugStringA(marker);
  }
  // DXGI's own accounting of the same run. PresentRefreshCount vs PresentCount
  // says how many panel refreshes the compositor burned per present: at 120 Hz
  // a healthy flip is ~1, and anything near 5-6 means vblanks are being missed
  // rather than the work being slow. This is the compositor's view, which is
  // the one thing the kernel driver's own counters cannot see.
  if (statsSwapchain != nullptr) {
    DXGI_FRAME_STATISTICS fs = {};
    const HRESULT fsHr = statsSwapchain->GetFrameStatistics(&fs);
    if (SUCCEEDED(fsHr)) {
      std::fprintf(stderr,
                   "FRAME_STATS present=%u present_refresh=%u sync_refresh=%u\n",
                   fs.PresentCount, fs.PresentRefreshCount,
                   fs.SyncRefreshCount);
      if (g_statsWarmValid && fs.PresentCount > g_statsWarm.PresentCount) {
        const unsigned dp = fs.PresentCount - g_statsWarm.PresentCount;
        const unsigned dr =
            fs.PresentRefreshCount - g_statsWarm.PresentRefreshCount;
        std::fprintf(stderr,
                     "FRAME_DELTA presents=%u refreshes=%u "
                     "refreshes_per_present=%.2f\n",
                     dp, dr, dp ? (double)dr / dp : 0.0);
      }
    } else {
      std::fprintf(stderr, "FRAME_STATS unavailable hr=0x%08lx\n",
                   (unsigned long)fsHr);
    }
    std::fflush(stderr);
  }
  if (g_timedFrames != 0) {
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    const double toMs = 1000.0 / static_cast<double>(freq.QuadPart);
    std::fprintf(stderr,
                 "FRAME_SPLIT frames=%u present_ms=%.3f outside_ms=%.3f\n",
                 g_timedFrames,
                 static_cast<double>(g_presentTicks) / g_timedFrames * toMs,
                 static_cast<double>(g_outsideTicks) /
                     (g_timedFrames > 1 ? g_timedFrames - 1 : 1) * toMs);
    std::fflush(stderr);
  }
  statsSwapchain->Release();
  return 0;
}
