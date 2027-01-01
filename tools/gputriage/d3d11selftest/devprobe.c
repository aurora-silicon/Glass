/* SPDX-License-Identifier: MIT */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <stdio.h>
#include <string.h>

static void print_loaded_mod(const char *name, BOOL allow_load)
{
    HMODULE h = GetModuleHandleA(name);
    if (!h && allow_load)
        h = LoadLibraryA(name);
    char path[512] = {0};
    if (h)
        GetModuleFileNameA(h, path, sizeof(path));
    printf("mod %-24s %s\n", name, h ? path : "(not loaded)");
}

static int parse_expected_backend(BOOL *expect_triton)
{
    char val[32] = {0};
    SetLastError(ERROR_SUCCESS);
    DWORD len = GetEnvironmentVariableA("AGX_WDDM_D3D11_BACKEND", val, sizeof(val));
    DWORD err = GetLastError();
    if (len == 0 && err == ERROR_ENVVAR_NOT_FOUND) {
        *expect_triton = FALSE;
        return 0;
    }
    if (len > 0 && len < sizeof(val) && _stricmp(val, "native") == 0) {
        *expect_triton = FALSE;
        return 0;
    }
    if (len > 0 && len < sizeof(val) && _stricmp(val, "triton") == 0) {
        *expect_triton = TRUE;
        return 0;
    }
    printf("FAIL AGX_WDDM_D3D11_BACKEND must be native or triton\n");
    return 2;
}

static int inspect_loaded_umd(BOOL expect_triton, BOOL have_hw_device)
{
    static const char *const umd_mods[] = {
        "AuroraD3D11.dll", "AuroraD3D11Triton.dll",
        "dxvk_d3d11.dll", "dxvk_dxgi.dll",
        "vulkan-1.dll", "vulkan_asahi.dll"
    };
    for (size_t i = 0; i < sizeof(umd_mods) / sizeof(umd_mods[0]); i++)
        print_loaded_mod(umd_mods[i], FALSE);

    if (!have_hw_device)
        return 0;

    if (!expect_triton) {
        if (!GetModuleHandleA("AuroraD3D11.dll")) {
            if (GetModuleHandleA("AuroraD3D11Triton.dll"))
                printf("umd_verdict=FAIL expected native AuroraD3D11.dll, loaded AuroraD3D11Triton.dll "
                       "(set AGX_WDDM_D3D11_BACKEND=triton for Triton)\n");
            else
                printf("umd_verdict=FAIL expected native AuroraD3D11.dll, not loaded\n");
            return 1;
        }
        static const char *const forbidden[] = {
            "AuroraD3D11Triton.dll", "dxvk_d3d11.dll", "dxvk_dxgi.dll",
            "vulkan-1.dll", "vulkan_asahi.dll"
        };
        for (size_t i = 0; i < sizeof(forbidden) / sizeof(forbidden[0]); i++) {
            if (GetModuleHandleA(forbidden[i])) {
                printf("umd_verdict=FAIL native AuroraD3D11.dll loaded alongside %s\n",
                       forbidden[i]);
                return 1;
            }
        }
        printf("umd_verdict=PASS backend=native\n");
        return 0;
    }

    if (!GetModuleHandleA("AuroraD3D11Triton.dll")) {
        if (GetModuleHandleA("AuroraD3D11.dll"))
            printf("umd_verdict=FAIL expected AuroraD3D11Triton.dll, loaded native AuroraD3D11.dll\n");
        else
            printf("umd_verdict=FAIL expected AuroraD3D11Triton.dll, not loaded\n");
        return 1;
    }
    if (GetModuleHandleA("AuroraD3D11.dll")) {
        printf("umd_verdict=FAIL AuroraD3D11Triton.dll loaded alongside native AuroraD3D11.dll\n");
        return 1;
    }
    printf("umd_verdict=PASS backend=triton\n");
    return 0;
}

int main(void)
{
    BOOL expect_triton = FALSE;
    int rc = parse_expected_backend(&expect_triton);
    if (rc != 0)
        return rc;

    DWORD sess = 0xffffffff;
    ProcessIdToSessionId(GetCurrentProcessId(), &sess);
    HWINSTA ws = GetProcessWindowStation();
    char wsname[128] = {0};
    DWORD wsn = 0;
    if (ws) GetUserObjectInformationA(ws, UOI_NAME, wsname, sizeof(wsname), &wsn);
    printf("pid=%lu session=%lu winsta=%s d3d11_backend_expected=%s\n",
           (unsigned long)GetCurrentProcessId(), (unsigned long)sess, wsname,
           expect_triton ? "triton" : "native");
    /* Which runtime binaries are we actually talking to? Never LoadLibraryA
     * UMD or Vulkan DLLs before D3D11CreateDevice -- measure what D3D11 loads. */
    print_loaded_mod("d3d11.dll", TRUE);
    print_loaded_mod("dxgi.dll", TRUE);
    IDXGIFactory2 *f = NULL; IDXGIAdapter1 *a0 = NULL;
    CreateDXGIFactory1(&IID_IDXGIFactory2, (void **)&f);
    if (f) IDXGIFactory2_EnumAdapters1(f, 0, &a0);
    if (a0) {
        DXGI_ADAPTER_DESC1 ad;
        IDXGIAdapter1_GetDesc1(a0, &ad);
        /* An adapter that reports zero of every memory pool is a shape the
         * runtime can legitimately refuse; distinguish that from a driver
         * fault before blaming device creation. */
        printf("adapter0 dedvid=%lluMiB dedsys=%lluMiB sharedsys=%lluMiB flags=0x%x\n",
               (unsigned long long)(ad.DedicatedVideoMemory >> 20),
               (unsigned long long)(ad.DedicatedSystemMemory >> 20),
               (unsigned long long)(ad.SharedSystemMemory >> 20),
               (unsigned)ad.Flags);
    }
    struct { const char *n; D3D_FEATURE_LEVEL fl; UINT flags; } t[] = {
        {"11_1 flags=0",        D3D_FEATURE_LEVEL_11_1, 0},
        {"11_0 flags=0",        D3D_FEATURE_LEVEL_11_0, 0},
        {"10_1 flags=0",        D3D_FEATURE_LEVEL_10_1, 0},
        {"10_0 flags=0",        D3D_FEATURE_LEVEL_10_0, 0},
        {"11_0 BGRA",           D3D_FEATURE_LEVEL_11_0, D3D11_CREATE_DEVICE_BGRA_SUPPORT},
        {"11_0 SINGLETHREADED", D3D_FEATURE_LEVEL_11_0, D3D11_CREATE_DEVICE_SINGLETHREADED},
    };
    BOOL checked_umd = FALSE;
    for (int i = 0; i < 6; i++) {
        ID3D11Device *d = NULL; ID3D11DeviceContext *c = NULL;
        D3D_FEATURE_LEVEL got = 0;
        HRESULT hr = D3D11CreateDevice((IDXGIAdapter *)a0, D3D_DRIVER_TYPE_UNKNOWN,
                                       NULL, t[i].flags, &t[i].fl, 1,
                                       D3D11_SDK_VERSION, &d, &got, &c);
        printf("%-22s hr=0x%08lx got=0x%x\n", t[i].n, (unsigned long)hr, (unsigned)got);
        if (SUCCEEDED(hr) && d && !checked_umd) {
            checked_umd = TRUE;
            rc = inspect_loaded_umd(expect_triton, TRUE);
        }
        if (d) ID3D11Device_Release(d);
        if (c) ID3D11DeviceContext_Release(c);
    }
    if (!checked_umd)
        rc = inspect_loaded_umd(expect_triton, FALSE);
    ID3D11Device *d = NULL; D3D_FEATURE_LEVEL got = 0;
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0,
                                   D3D11_SDK_VERSION, &d, &got, NULL);
    printf("%-22s hr=0x%08lx got=0x%x\n", "WARP", (unsigned long)hr, (unsigned)got);
    if (d) ID3D11Device_Release(d);
    if (a0) IDXGIAdapter1_Release(a0);
    if (f) IDXGIFactory2_Release(f);
    return rc;
}
