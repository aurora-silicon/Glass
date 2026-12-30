// SPDX-License-Identifier: MIT
// Two simultaneous Windows ARM64 hardware clients. No shared GPU resources.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <cstdio>
#include <vector>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cwchar>
using Microsoft::WRL::ComPtr;
struct Shared {
    volatile LONG ready;
    ULONGLONG start[2], end[2];
};
#define HR(e)                                                                                      \
    do {                                                                                           \
        HRESULT r = (e);                                                                           \
        if (FAILED(r)) {                                                                           \
            std::printf("FAIL worker=%u line=%d hr=%08lx\n", id, __LINE__, (unsigned long)r);      \
            return 2;                                                                              \
        }                                                                                          \
    } while (0)
static int run(unsigned id, Shared *m)
{
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    HR(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                         D3D11_SDK_VERSION, &dev, nullptr, &ctx));
    HMODULE driver = GetModuleHandleW(L"AuroraD3D11.dll");
    if (!driver || !GetProcAddress(driver, "AuroraD3D11IsLinearShared") ||
        GetModuleHandleW(L"AuroraD3D11Triton.dll") || GetModuleHandleW(L"dxvk_d3d11.dll") ||
        GetModuleHandleW(L"dxvk_dxgi.dll") || GetModuleHandleW(L"d3d10warp.dll"))
        return 3;
    const auto deadline = GetTickCount64() + 10000;
    InterlockedIncrement(&m->ready);
    while (InterlockedCompareExchange(&m->ready, 0, 0) != 2) {
        if (GetTickCount64() > deadline)
            return 4;
        Sleep(1);
    }
    m->start[id] = GetTickCount64();
    uint64_t checked = 0;
    for (unsigned batch = 0; batch < 16; batch++) {
        const unsigned w = 509 + batch * 4, h = 257 + batch;
        const unsigned pitch = w + 11;
        ComPtr<ID3D11Texture2D> stage[6];
        std::vector<uint32_t> pixels[6];
        for (unsigned j = 0; j < 6; j++) {
            D3D11_TEXTURE2D_DESC d = {};
            d.Width = w;
            d.Height = h;
            d.MipLevels = 1;
            d.ArraySize = 1;
            d.SampleDesc.Count = 1;
            d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            ComPtr<ID3D11Texture2D> a, b;
            HR(dev->CreateTexture2D(&d, nullptr, &a));
            HR(dev->CreateTexture2D(&d, nullptr, &b));
            d.Usage = D3D11_USAGE_STAGING;
            d.BindFlags = 0;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            HR(dev->CreateTexture2D(&d, nullptr, &stage[j]));
            pixels[j].resize(pitch * h);
            unsigned seed = (id << 31) ^ (batch << 25) ^ (j << 20);
            for (unsigned i = 0; i < pitch * h; i++)
                pixels[j][i] = (seed ^ i) * 2654435761u;
            ctx->UpdateSubresource(a.Get(), 0, nullptr, pixels[j].data(), pitch * 4, 0);
            ctx->CopyResource(b.Get(), a.Get());
            ctx->CopyResource(stage[j].Get(), b.Get());
        }
        ctx->Flush();
        // Reverse order catches an early signal on the last copy and reuse of earlier staging data.
        for (unsigned j = 6; j-- > 0;) {
            D3D11_MAPPED_SUBRESOURCE read = {};
            HR(ctx->Map(stage[j].Get(), 0, D3D11_MAP_READ, 0, &read));
            bool ok = read.RowPitch >= 4 * w && read.pData;
            for (unsigned y = 0; ok && y < h; y++)
                ok = !memcmp((char *)read.pData + y * read.RowPitch, pixels[j].data() + y * pitch,
                             4 * w);
            ctx->Unmap(stage[j].Get(), 0);
            if (!ok) {
                std::printf("FAIL worker=%u batch=%u slot=%u\n", id, batch, j);
                return 5;
            }
            checked += uint64_t(w) * h * 4;
        }
        HR(dev->GetDeviceRemovedReason());
    }
    m->end[id] = GetTickCount64();
    std::printf("worker=%u copies=192 checked=%llu elapsed_ms=%llu\n", id,
                (unsigned long long)checked, m->end[id] - m->start[id]);
    return 0;
}
int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc == 3 && std::strcmp(argv[1], "--worker") == 0) {
        HANDLE h = (HANDLE)(uintptr_t)strtoull(argv[2], nullptr, 10);
        auto m = (Shared *)MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared));
        return m ? run(1, m) : 7;
    }
    if (argc != 1)
        return 6;
    // Only coordination is shared. The two independent devices must not see one another's data.
    SECURITY_ATTRIBUTES attr = {sizeof(attr), nullptr, TRUE};
    HANDLE h =
        CreateFileMappingW(INVALID_HANDLE_VALUE, &attr, PAGE_READWRITE, 0, sizeof(Shared), nullptr);
    auto m = (Shared *)MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared));
    if (!m)
        return 8;
    wchar_t exe[1024], cmd[1200];
    DWORD n = GetModuleFileNameW(nullptr, exe, 1024);
    if (!n || n >= 1024)
        return 9;
    swprintf(cmd, 1200, L"\"%ls\" --worker %llu", exe, (unsigned long long)(uintptr_t)h);
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(exe, cmd, nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi))
        return 10;
    const int rc = run(0, m);
    if (WaitForSingleObject(pi.hProcess, 18000) != WAIT_OBJECT_0)
        return 11;
    DWORD second = 1;
    if (!GetExitCodeProcess(pi.hProcess, &second) || rc || second)
        return 12;
    ULONGLONG firstEnd = m->end[0] < m->end[1] ? m->end[0] : m->end[1];
    ULONGLONG lastStart = m->start[0] > m->start[1] ? m->start[0] : m->start[1];
    if (firstEnd <= lastStart)
        return 13;
    printf("PASS overlap_ms=%llu\n", firstEnd - lastStart);
    return 0;
}
