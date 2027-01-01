// SPDX-License-Identifier: MIT
// Run in the interactive Windows session with no application-local DLLs.
// Exercise private RT allocation and both command-list implementations.
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;

#define CHECK(call) do { \
    HRESULT result = (call); \
    if (FAILED(result)) { std::printf("FAIL %s hr=%08lx\n", #call, result); return 1; } \
} while (0)

int main(int argc, char **argv)
{
    const bool native = argc == 2 && std::strcmp(argv[1], "--native-lists") == 0;
    if (argc != 1 && !native) {
        std::puts("Usage: readback.exe [--native-lists]");
        return 2;
    }
    // Set the opt-in before D3D11 queries the adapter. Never persist it on the desktop.
    if (native && !SetEnvironmentVariableW(L"AURORA_D3D11_NATIVE_COMMAND_LISTS", L"1")) {
        std::puts("FAIL could not request native command lists");
        return 1;
    }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> immediate, deferred;
    D3D_FEATURE_LEVEL level;
    CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                            D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                            D3D11_SDK_VERSION, &device, &level, &immediate));
    D3D11_FEATURE_DATA_THREADING threading = {};
    CHECK(device->CheckFeatureSupport(D3D11_FEATURE_THREADING, &threading, sizeof(threading)));
    std::printf("feature_level=%04x concurrent_creates=%d driver_command_lists=%d\n",
                unsigned(level), threading.DriverConcurrentCreates, threading.DriverCommandLists);
    if (level < D3D_FEATURE_LEVEL_11_0 || !!threading.DriverCommandLists != native) {
        std::printf("FAIL expected D3D11 with %s command lists\n", native ? "driver" : "runtime");
        return 1;
    }

    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = 257;
    desc.Height = 129;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> target, staging;
    CHECK(device->CreateTexture2D(&desc, nullptr, &target));
    ComPtr<ID3D11RenderTargetView> view;
    CHECK(device->CreateRenderTargetView(target.Get(), nullptr, &view));
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    CHECK(device->CreateTexture2D(&desc, nullptr, &staging));
    CHECK(device->CreateDeferredContext(0, &deferred));

    auto verify = [&](const char *phase, UINT expected) -> int {
        immediate->CopyResource(staging.Get(), target.Get());
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        CHECK(immediate->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped));
        unsigned mismatches = 0;
        for (UINT y = 0; y < desc.Height; ++y) {
            const auto *row = static_cast<const BYTE *>(mapped.pData) + y * mapped.RowPitch;
            for (UINT x = 0; x < desc.Width; ++x)
                mismatches += reinterpret_cast<const UINT *>(row)[x] != expected;
        }
        immediate->Unmap(staging.Get(), 0);
        std::printf("%s pixels=%u expected=%08x mismatches=%u\n",
                    phase, desc.Width * desc.Height, expected, mismatches);
        return mismatches != 0;
    };

    const FLOAT red[] = {1, 0, 0, 1}, blue[] = {0, 0, 1, 1};
    immediate->ClearRenderTargetView(view.Get(), red);
    if (verify("immediate", 0xffff0000u)) return 1;

    deferred->ClearRenderTargetView(view.Get(), blue);
    ComPtr<ID3D11CommandList> list;
    CHECK(deferred->FinishCommandList(FALSE, &list));
    if (verify("before_execute", 0xffff0000u)) return 1;
    immediate->ExecuteCommandList(list.Get(), TRUE);
    if (verify("after_execute", 0xff0000ffu)) return 1;
    CHECK(device->GetDeviceRemovedReason());

    HMODULE umd = GetModuleHandleW(L"AuroraD3D11.dll");
    if (!umd || !GetProcAddress(umd, "AuroraD3D11IsLinearShared") ||
        GetModuleHandleW(L"AuroraD3D11Triton.dll") || GetModuleHandleW(L"dxvk_d3d11.dll") ||
        GetModuleHandleW(L"dxvk_dxgi.dll") || GetModuleHandleW(L"d3d10warp.dll")) {
        std::puts("FAIL unexpected renderer");
        return 1;
    }
    std::puts("PASS native D3D11 immediate and deferred readback");
    return 0;
}
