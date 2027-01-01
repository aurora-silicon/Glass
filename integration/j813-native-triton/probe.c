/* SPDX-License-Identifier: MIT
 * Native-only J813 qualification client derived from the source-pinned
 * app-local numerical client. All six identity/path options are mandatory;
 * legacy mode branches below are unreachable through this parser.
 *
 * Load exact System32 DXGI/D3D11/compiler, select the exact nonsoftware LUID,
 * verify its KMT DX11 DriverStore name, then create FL11.0 with UNKNOWN.
 * Require the selected constrained Triton/private DXVK/corrected ICD modules
 * and the actual live ABI4 runtime provider. Private DXVK interop must NOT
 * be exposed by the outer native D3D11 device.
 *
 * Preserve the donor's 64-word compute and 64x64 raster/readback workloads.
 * Export all numerical/shader bytes, release every application COM object,
 * and require provider revocation before success. External authenticated
 * child completion, GPU journal and registration restoration remain required.
 * A successful CreateDevice or app-local fallback is not qualification.
 *
 * Exit codes: 0 capture success, 2 DLL load, 3 missing export,
 * 4 identity/API/lifetime failure, 5 numerical mismatch.
 */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <initguid.h>
#include <d3d11_1.h>
#include <dxgi1_3.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "native_bound.h"

#define NUM_ELEMS 64
#define RT_DIM    64

/* DXVK's Vulkan interop device interface. Only DXVK implements it. */
DEFINE_GUID(IID_IDXGIVkInteropDevice_,
            0xe2ef5fa5, 0xdc21, 0x4af7, 0x90, 0xc4, 0xf6, 0x7e, 0xf6, 0xa0, 0x93, 0x23);

typedef HRESULT (WINAPI *PFN_CreateDXGIFactory1_)(REFIID, void **);

static int fail_hr(const char *what, HRESULT hr)
{
    printf("FAIL %s hr=0x%08lx\n", what, (unsigned long)hr);
    fflush(stdout);
    return 4;
}

static HMODULE load_sibling(const char *dll)
{
    char path[MAX_PATH] = {0};
    DWORD n = GetModuleFileNameA(NULL, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return NULL;
    char *slash = strrchr(path, '\\');
    if (!slash) return NULL;
    slash[1] = '\0';
    strncat(path, dll, MAX_PATH - strlen(path) - 1);
    printf("  loading %s\n", path);
    return LoadLibraryA(path);
}

static HMODULE load_from_dir(const char *dir, const char *dll)
{
    char path[MAX_PATH * 2] = {0};
    size_t length;

    if (!dir || !dir[0]) return NULL;
    length = strlen(dir);
    if (length + 1 + strlen(dll) + 1 > sizeof(path)) return NULL;
    memcpy(path, dir, length);
    if (length != 0 && path[length - 1] != '\\' && path[length - 1] != '/')
        path[length++] = '\\';
    strcpy(path + length, dll);
    printf("  loading %s\n", path);
    return LoadLibraryExA(path, NULL, j813_enabled
        ? LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32
        : LOAD_WITH_ALTERED_SEARCH_PATH);
}

static void report_module(const char *name)
{
    HMODULE m = GetModuleHandleA(name);
    char path[MAX_PATH] = {0};
    if (!m) { printf("  module %-20s NOT LOADED\n", name); return; }
    if (GetModuleFileNameA(m, path, MAX_PATH))
        printf("  module %-20s %s\n", name, path);
    else
        printf("  module %-20s <path unavailable>\n", name);
}

/* ---------------------------------------------------------------- shaders */

static const char kComputeHlsl[] =
    "StructuredBuffer<uint>   A   : register(t0);\n"
    "StructuredBuffer<uint>   B   : register(t1);\n"
    "RWStructuredBuffer<uint> Out : register(u0);\n"
    "[numthreads(64,1,1)]\n"
    "void main(uint3 tid : SV_DispatchThreadID) {\n"
    "  Out[tid.x] = A[tid.x] + B[tid.x];\n"
    "}\n";

/* Fullscreen triangle from SV_VertexID; no vertex buffer, no input layout. */
static const char kGraphicsHlsl[] =
    "struct VSOut { float4 pos : SV_POSITION; };\n"
    "VSOut vs_main(uint vid : SV_VertexID) {\n"
    "  VSOut o;\n"
    "  float2 p = float2(float((vid << 1) & 2), float(vid & 2));\n"
    "  o.pos = float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
    "  return o;\n"
    "}\n"
    /* Derive the colour from SV_Position (exactly x+0.5, y+0.5 at pixel
     * centres) so the UNORM8 result is an exact integer, independent of any
     * interpolation-precision differences between implementations. */
    "float4 ps_main(float4 pos : SV_POSITION) : SV_TARGET {\n"
    "  uint x = (uint)pos.x;\n"
    "  uint y = (uint)pos.y;\n"
    "  return float4(float(x * 4) / 255.0, float(y * 4) / 255.0,\n"
    "                64.0 / 255.0, 1.0);\n"
    "}\n";

static pD3DCompile g_compile;

static ID3DBlob *compile(const char *src, const char *entry, const char *profile)
{
    ID3DBlob *code = NULL, *err = NULL;
    HRESULT hr = g_compile(src, strlen(src), "d3d11probe.hlsl", NULL, NULL,
                           entry, profile, 0, 0, &code, &err);
    if (FAILED(hr)) {
        printf("FAIL D3DCompile(%s,%s) hr=0x%08lx\n", entry, profile,
               (unsigned long)hr);
        if (err) {
            printf("%s\n", (const char *)ID3D10Blob_GetBufferPointer(err));
            ID3D10Blob_Release(err);
        }
        return NULL;
    }
    if (err) ID3D10Blob_Release(err);
    printf("  compiled %-8s %-8s %u bytes DXBC\n", entry, profile,
           (unsigned)ID3D10Blob_GetBufferSize(code));
    return code;
}

/* ---------------------------------------------------------------- helpers */

static HRESULT make_structured(ID3D11Device *dev, UINT count, UINT bind,
                               const void *init, ID3D11Buffer **out)
{
    D3D11_BUFFER_DESC bd;
    D3D11_SUBRESOURCE_DATA sd;
    memset(&bd, 0, sizeof bd);
    bd.ByteWidth = count * 4;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = bind;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = 4;
    memset(&sd, 0, sizeof sd);
    sd.pSysMem = init;
    return ID3D11Device_CreateBuffer(dev, &bd, init ? &sd : NULL, out);
}

/* ------------------------------------------------------------------- main */

/* Alternate modes load Microsoft's System32 runtime by base name.  The WARP
 * control validates the oracle itself.  The system-hardware mode is the real
 * WDDM/UMD acceptance path: DXGI selects AppleAgxWddm, the runtime loads the
 * registered AuroraD3D11Triton.dll, and the same numerical workload must pass.
 * Put the exe in a directory without sibling d3d11.dll/dxgi.dll for either.
 * Workload options are parsed independently so the hardware ladder can run a
 * fresh-device compute-only or graphics-only probe before the combined path. */
static int g_control;
static int g_system_hardware;
static const char *g_direct_dxvk_dir;
static const char *g_preload_icd_path;
static int g_run_compute;
static int g_run_graphics;
static int g_create_only;
static int g_setup_only;
static DWORD g_inter_rung_delay_ms;

static int parse_mode(int argc, char **argv)
{
    if (argc != 13) return 0;
    for (int i=1;i<argc;i+=2) {
        const char *k=argv[i], *v=argv[i+1];
        if (!strcmp(k,"--j813-luid")) { if (j813_enabled || !j813_parse_luid(v)) return 0; }
        else if (!strcmp(k,"--j813-output")) { if (j813_output) return 0; j813_output=v; }
        else if (!strcmp(k,"--runtime-dir")) { if (j813_runtime_dir) return 0; j813_runtime_dir=v; }
        else if (!strcmp(k,"--compiler-sha256")) { if (j813_compiler_sha) return 0; j813_compiler_sha=v; }
        else if (!strcmp(k,"--system-dxgi-sha256")) { if (j813_dxgi_sha) return 0; j813_dxgi_sha=v; }
        else if (!strcmp(k,"--system-d3d11-sha256")) { if (j813_d3d11_sha) return 0; j813_d3d11_sha=v; }
        else return 0;
    }
    if (!j813_enabled || !j813_output || !j813_runtime_dir || !j813_compiler_sha ||
        !j813_hex(j813_dxgi_sha,64) || !j813_hex(j813_d3d11_sha,64)) return 0;
    g_system_hardware=1; g_run_compute=1; g_run_graphics=1;
    return 1;
}

int main(int argc, char **argv)
{
    HMODULE hDxgi, hD3d11, hCompiler, hPreloadedIcd = NULL;
    PFN_CreateDXGIFactory1_ pCreateDXGIFactory1;
    PFN_D3D11_CREATE_DEVICE pD3D11CreateDevice;
    IDXGIFactory1 *factory = NULL;
    IDXGIAdapter1 *adapter = NULL;
    DXGI_ADAPTER_DESC1 ad;
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;
    IUnknown *interop = NULL;
    D3D_FEATURE_LEVEL got = 0;
    HRESULT hr;
    UINT i;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (!parse_mode(argc, argv))
        return 4;
    if (j813_enabled) {
        if (!j813_hold_modules(j813_runtime_dir)) { printf("FAIL J813 file/config admission\n"); return 4; }
        if (!SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)) {
            printf("FAIL J813 DLL search policy\n"); return 4;
        }
        if (!LoadLibraryExA(j813_modules[3].path, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
            printf("FAIL J813 system loader\n"); return 4;
        }
        printf("J813_BEGIN luid=%08lx:%08lx profile=compute-graphics64 bridge=runtime registry_icd=required\n",
               (unsigned long)(ULONG)j813_luid.HighPart, (unsigned long)j813_luid.LowPart);
    }
    printf("== d3d11probe: %s ==\n", g_control
           ? "CONTROL RUN, Microsoft System32 D3D11 on WARP"
           : (g_direct_dxvk_dir
              ? "DIRECT renamed DXVK + Honeykrisp on AGX (no Triton)"
           : (g_system_hardware
              ? "SYSTEM D3D11 runtime + registered Aurora UMD on AGX"
              : "app-local DXVK D3D11 on AGX")));
    printf("  workload: %s\n", g_create_only
           ? "device creation only (no resource or GPU workload)"
           : (g_run_compute && g_run_graphics
           ? "compute then graphics"
           : (g_run_compute ? "compute only" : "graphics only")));

    /* Elevated Vulkan loader sessions intentionally ignore VK_DRIVER_FILES.
     * Preloading by exact absolute path gives an app-local diagnostic A/B:
     * the loader's later LoadLibrary of the registered same-basename ICD
     * resolves to this already-loaded module without mutating DriverStore or
     * the Vulkan registry. The module-path report below is the proof gate. */
    if (g_preload_icd_path) {
        printf("  preloading ICD %s\n", g_preload_icd_path);
        hPreloadedIcd = LoadLibraryExA(g_preload_icd_path, NULL,
                                      LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!hPreloadedIcd) {
            printf("FAIL preload ICD GetLastError=%lu\n",
                   (unsigned long)GetLastError());
            return 2;
        }
    }

    /* ---- rung 1: load the sibling DLLs, not System32's ---- */
    if (g_control || g_system_hardware) {
        printf("  loading dxgi.dll / d3d11.dll by base name (System32)\n");
        hDxgi = LoadLibraryExA(j813_modules[7].path, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        hD3d11 = LoadLibraryExA(j813_modules[8].path, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    } else if (g_direct_dxvk_dir) {
        hDxgi = load_from_dir(g_direct_dxvk_dir, "dxvk_dxgi.dll");
        hD3d11 = load_from_dir(g_direct_dxvk_dir, "dxvk_d3d11.dll");
    } else {
        hDxgi = load_sibling("dxgi.dll");
        hD3d11 = load_sibling("d3d11.dll");
    }
    if (!hDxgi) { printf("FAIL LoadLibrary(dxgi.dll) err=%lu\n", GetLastError()); return 2; }
    if (!hD3d11) { printf("FAIL LoadLibrary(d3d11.dll) err=%lu\n", GetLastError()); return 2; }
    hCompiler = j813_enabled
        ? LoadLibraryExA(j813_modules[4].path, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32)
        : LoadLibraryA("d3dcompiler_47.dll");
    if (!hCompiler) {
        printf("FAIL LoadLibrary(d3dcompiler_47.dll) err=%lu\n", GetLastError());
        return 2;
    }

    pCreateDXGIFactory1 = (PFN_CreateDXGIFactory1_)(void *)
        GetProcAddress(hDxgi, "CreateDXGIFactory1");
    pD3D11CreateDevice = (PFN_D3D11_CREATE_DEVICE)(void *)
        GetProcAddress(hD3d11, "D3D11CreateDevice");
    g_compile = (pD3DCompile)(void *)GetProcAddress(hCompiler, "D3DCompile");
    if (!pCreateDXGIFactory1 || !pD3D11CreateDevice || !g_compile) {
        printf("FAIL missing export\n");
        return 3;
    }

    printf("-- loaded modules --\n");
    report_module("dxgi.dll");
    report_module("d3d11.dll");
    report_module("d3dcompiler_47.dll");

    /* ---- rung 2: enumerate adapters through DXVK's DXGI ---- */
    hr = pCreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&factory);
    if (FAILED(hr)) return fail_hr("CreateDXGIFactory1", hr);
    if (j813_enabled && !j813_modules_loaded(0)) {
        printf("FAIL J813 factory module identity\n"); return 4;
    }

    for (i = 0; ; i++) {
        IDXGIAdapter1 *candidate = NULL;
        BOOL select;

        hr = IDXGIFactory1_EnumAdapters1(factory, i, &candidate);
        if (hr != S_OK) {
            if (j813_enabled && hr != DXGI_ERROR_NOT_FOUND) return fail_hr("EnumAdapters1", hr);
            break;
        }
        memset(&ad, 0, sizeof ad);
        hr = IDXGIAdapter1_GetDesc1(candidate, &ad);
        if (j813_enabled && FAILED(hr)) return fail_hr("GetDesc1", hr);
        printf("adapter %u: %ls  vendor=0x%04x device=0x%04x vram=%llu MiB flags=0x%x\n",
               i, ad.Description, (unsigned)ad.VendorId, (unsigned)ad.DeviceId,
               (unsigned long long)(ad.DedicatedVideoMemory >> 20),
               (unsigned)ad.Flags);
        select = j813_enabled ? (j813_same_luid(ad.AdapterLuid) && !(ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
            : g_system_hardware
            ? ((ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0 &&
               (ad.VendorId == 0x10005 ||
                wcsstr(ad.Description, L"Apple Silicon AGX GPU") == ad.Description ||
                wcsstr(ad.Description, L"Apple M2") != NULL))
            : (i == 0);
        if (j813_enabled && select && adapter != NULL) { printf("FAIL J813 duplicate LUID\n"); return 4; }
        if (select && adapter == NULL) {
            adapter = candidate;
            if (!g_system_hardware && !j813_enabled)
                break;
        } else {
            IDXGIAdapter1_Release(candidate);
        }
    }
    if (!adapter) {
        printf(g_system_hardware
               ? "FAIL no Apple AGX WDDM DXGI adapter\n"
               : "FAIL no DXGI adapter\n");
        return 4;
    }

    if (!j813_kmt_umd_name()) { printf("FAIL J813 KMT DX11 filename\n"); return 4; }
    /* ---- rung 3: create the D3D11 device on that adapter ---- */
    {
        const D3D_FEATURE_LEVEL want[] = {
            D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
        };
        const D3D_FEATURE_LEVEL want_system[] = {
            D3D_FEATURE_LEVEL_11_0,
        };
        if (g_control)
            hr = pD3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0,
                                    want, 4, D3D11_SDK_VERSION, &dev, &got, &ctx);
        else if (g_system_hardware)
            hr = pD3D11CreateDevice((IDXGIAdapter *)adapter,
                                    D3D_DRIVER_TYPE_UNKNOWN, NULL, 0,
                                    want_system, 1, D3D11_SDK_VERSION,
                                    &dev, &got, &ctx);
        else
            hr = pD3D11CreateDevice((IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN,
                                    NULL, 0, want, 4, D3D11_SDK_VERSION,
                                    &dev, &got, &ctx);
    }
    if (FAILED(hr)) {
        report_module("AuroraD3D11Triton.dll");
        report_module("dxvk_d3d11.dll");
        report_module("dxvk_dxgi.dll");
        report_module("vulkan-1.dll");
        report_module("vulkan_asahi.dll");
        return fail_hr("D3D11CreateDevice", hr);
    }
    if (got != D3D_FEATURE_LEVEL_11_0 || !dev || !ctx) { printf("FAIL native feature/device\n"); return 4; }
    if (j813_enabled) {
        IDXGIDevice *identity = NULL; IDXGIAdapter *actual = NULL; DXGI_ADAPTER_DESC desc;
        hr = ID3D11Device_QueryInterface(dev, &IID_IDXGIDevice, (void **)&identity);
        if (FAILED(hr)) return fail_hr("QueryInterface(IDXGIDevice)", hr);
        hr = IDXGIDevice_GetAdapter(identity, &actual);
        if (FAILED(hr)) return fail_hr("GetAdapter", hr);
        hr = IDXGIAdapter_GetDesc(actual, &desc);
        if (FAILED(hr) || !j813_same_luid(desc.AdapterLuid)) { printf("FAIL J813 created device LUID\n"); return 4; }
        IDXGIAdapter_Release(actual); IDXGIDevice_Release(identity);
        if (!j813_modules_loaded(1)) { printf("FAIL J813 loaded modules\n"); return 4; }
        if (!j813_bridge_begin()) { printf("FAIL runtime bridge admission\n"); return 4; }
        printf("J813_DEVICE luid=%08lx:%08lx exact=1\n", (unsigned long)(ULONG)j813_luid.HighPart, (unsigned long)j813_luid.LowPart);
    }
    printf("device created, feature level %u.%u\n", (unsigned)(got >> 12) & 0xf,
           (unsigned)(got >> 8) & 0xf);
    report_module("vulkan-1.dll");
    report_module("vulkan_asahi.dll");
    report_module("AuroraD3D11Triton.dll");
    report_module("dxvk_d3d11.dll");
    report_module("dxvk_dxgi.dll");

    if (g_create_only) {
        printf("J414S_D3D11_CREATE_ONLY_PASS\n");
        return 0;
    }

    hr = ID3D11Device_QueryInterface(dev, &IID_IDXGIVkInteropDevice_, (void **)&interop);
    if (SUCCEEDED(hr)) {
        printf("IDXGIVkInteropDevice: PRESENT  (this device is DXVK, on Vulkan)\n");
        IUnknown_Release(interop);
        printf("FAIL native device exposes private DXVK interface\n"); return 4;
    } else {
        printf("IDXGIVkInteropDevice: ABSENT hr=0x%08lx  (NOT a DXVK device)\n",
               (unsigned long)hr);
        if (!g_control && !g_system_hardware)
            return 4;   /* expected absent through the Microsoft runtime */
    }

    /* ---- rung 4: compute + numerically verified readback ---- */
    if (g_run_compute) {
        ID3DBlob *cs_blob;
        ID3D11ComputeShader *cs = NULL;
        ID3D11Buffer *bufA = NULL, *bufB = NULL, *bufOut = NULL, *bufStage = NULL;
        ID3D11ShaderResourceView *srvA = NULL, *srvB = NULL;
        ID3D11UnorderedAccessView *uav = NULL;
        ID3D11ShaderResourceView *srvs[2];
        D3D11_SHADER_RESOURCE_VIEW_DESC srvd;
        D3D11_UNORDERED_ACCESS_VIEW_DESC uavd;
        D3D11_BUFFER_DESC sbd;
        D3D11_MAPPED_SUBRESOURCE map;
        UINT a[NUM_ELEMS], b[NUM_ELEMS];
        const UINT *outp;
        UINT bad = 0;

        printf("-- rung 4: compute --\n");
        cs_blob = compile(kComputeHlsl, "main", "cs_5_0");
        if (!cs_blob) return 4;
        hr = ID3D11Device_CreateComputeShader(dev,
                ID3D10Blob_GetBufferPointer(cs_blob),
                ID3D10Blob_GetBufferSize(cs_blob), NULL, &cs);
        if (FAILED(hr)) return fail_hr("CreateComputeShader", hr);

        for (i = 0; i < NUM_ELEMS; i++) { a[i] = i; b[i] = 2 * i; }
        hr = make_structured(dev, NUM_ELEMS, D3D11_BIND_SHADER_RESOURCE, a, &bufA);
        if (FAILED(hr)) return fail_hr("CreateBuffer(A)", hr);
        hr = make_structured(dev, NUM_ELEMS, D3D11_BIND_SHADER_RESOURCE, b, &bufB);
        if (FAILED(hr)) return fail_hr("CreateBuffer(B)", hr);
        hr = make_structured(dev, NUM_ELEMS, D3D11_BIND_UNORDERED_ACCESS, NULL, &bufOut);
        if (FAILED(hr)) return fail_hr("CreateBuffer(Out)", hr);

        memset(&sbd, 0, sizeof sbd);
        sbd.ByteWidth = NUM_ELEMS * 4;
        sbd.Usage = D3D11_USAGE_STAGING;
        sbd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sbd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        sbd.StructureByteStride = 4;
        hr = ID3D11Device_CreateBuffer(dev, &sbd, NULL, &bufStage);
        if (FAILED(hr)) return fail_hr("CreateBuffer(staging)", hr);

        memset(&srvd, 0, sizeof srvd);
        srvd.Format = DXGI_FORMAT_UNKNOWN;
        srvd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        srvd.Buffer.FirstElement = 0;
        srvd.Buffer.NumElements = NUM_ELEMS;
        hr = ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)bufA, &srvd, &srvA);
        if (FAILED(hr)) return fail_hr("CreateSRV(A)", hr);
        hr = ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)bufB, &srvd, &srvB);
        if (FAILED(hr)) return fail_hr("CreateSRV(B)", hr);

        memset(&uavd, 0, sizeof uavd);
        uavd.Format = DXGI_FORMAT_UNKNOWN;
        uavd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        uavd.Buffer.FirstElement = 0;
        uavd.Buffer.NumElements = NUM_ELEMS;
        hr = ID3D11Device_CreateUnorderedAccessView(dev, (ID3D11Resource *)bufOut, &uavd, &uav);
        if (FAILED(hr)) return fail_hr("CreateUAV(Out)", hr);

        if (g_setup_only) {
            printf("J414S_D3D11_COMPUTE_SETUP_ONLY_PASS\n");
            return 0;
        }

        srvs[0] = srvA; srvs[1] = srvB;
        ID3D11DeviceContext_CSSetShader(ctx, cs, NULL, 0);
        ID3D11DeviceContext_CSSetShaderResources(ctx, 0, 2, srvs);
        ID3D11DeviceContext_CSSetUnorderedAccessViews(ctx, 0, 1, &uav, NULL);
        ID3D11DeviceContext_Dispatch(ctx, 1, 1, 1);
        ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)bufStage,
                                              (ID3D11Resource *)bufOut);
        ID3D11DeviceContext_Flush(ctx);

        hr = ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)bufStage, 0,
                                     D3D11_MAP_READ, 0, &map);
        if (FAILED(hr)) return fail_hr("Map(staging)", hr);
        hr = ID3D11Device_GetDeviceRemovedReason(dev);
        printf("  device status after compute Map: 0x%08lx\n",
               (unsigned long)hr);
        if (FAILED(hr)) return fail_hr("GetDeviceRemovedReason(compute)", hr);
        outp = (const UINT *)map.pData;
        printf("  Out[0..7]  =");
        for (i = 0; i < 8; i++) printf(" %u", outp[i]);
        printf("\n  Out[56..63]=");
        for (i = 56; i < 64; i++) printf(" %u", outp[i]);
        printf("\n");
        for (i = 0; i < NUM_ELEMS; i++) {
            if (outp[i] != 3 * i) {
                if (bad < 4)
                    printf("  MISMATCH Out[%u] = %u, expected %u\n", i, outp[i], 3 * i);
                bad++;
            }
        }
        if (j813_enabled && !j813_dump("compute.bin", outp, NUM_ELEMS * 4)) return 4;
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)bufStage, 0);
        if (bad) { printf("FAIL compute: %u/%u wrong\n", bad, NUM_ELEMS); return 5; }
        printf("  VERIFIED Out[i] == 3i for all %u elements\n", NUM_ELEMS);
        if (j813_enabled) {
            if (!j813_dump("compute.dxbc", ID3D10Blob_GetBufferPointer(cs_blob), (DWORD)ID3D10Blob_GetBufferSize(cs_blob))) return 4;
            ID3D11DeviceContext_ClearState(ctx);
            ID3D11UnorderedAccessView_Release(uav); ID3D11ShaderResourceView_Release(srvB); ID3D11ShaderResourceView_Release(srvA);
            ID3D11Buffer_Release(bufStage); ID3D11Buffer_Release(bufOut); ID3D11Buffer_Release(bufB); ID3D11Buffer_Release(bufA);
            ID3D11ComputeShader_Release(cs);
            printf("J813_COMPUTE words=64 wrong=0 resources_released=1\n");
        }
        ID3D10Blob_Release(cs_blob);

        if (g_run_graphics && g_inter_rung_delay_ms != 0) {
            printf("  cross-pipe diagnostic delay: %lu ms after verified compute Map\n",
                   (unsigned long)g_inter_rung_delay_ms);
            Sleep(g_inter_rung_delay_ms);
            printf("J414S_D3D11_INTER_RUNG_DELAY_COMPLETE ms=%lu\n",
                   (unsigned long)g_inter_rung_delay_ms);
        }
    }

    /* ---- rung 5: rasterise + numerically verified texel readback ---- */
    if (g_run_graphics) {
        ID3DBlob *vs_blob, *ps_blob;
        ID3D11VertexShader *vs = NULL;
        ID3D11PixelShader *ps = NULL;
        ID3D11Texture2D *rt = NULL, *stage = NULL;
        ID3D11RenderTargetView *rtv = NULL;
        D3D11_TEXTURE2D_DESC td;
        D3D11_VIEWPORT vp;
        D3D11_MAPPED_SUBRESOURCE map;
        const float clear[4] = { 16.0f/255.0f, 32.0f/255.0f, 48.0f/255.0f, 1.0f };
        const unsigned char *rows;
        UINT bad = 0;
        struct { UINT x, y, r, g, b; } expect[] = {
            {  0,  0,   0,   0, 64 },      /* drawn: x*4, y*4, 64 */
            { 31,  0, 124,   0, 64 },
            {  0, 63,   0, 252, 64 },
            { 31, 63, 124, 252, 64 },
            { 17, 40,  68, 160, 64 },
            { 32,  0,  16,  32, 48 },      /* outside the viewport: clear colour */
            { 63, 63,  16,  32, 48 },
            { 40, 20,  16,  32, 48 },
        };
        UINT e;

        printf("-- rung 5: graphics --\n");
        vs_blob = compile(kGraphicsHlsl, "vs_main", "vs_5_0");
        if (!vs_blob) return 4;
        ps_blob = compile(kGraphicsHlsl, "ps_main", "ps_5_0");
        if (!ps_blob) return 4;
        hr = ID3D11Device_CreateVertexShader(dev, ID3D10Blob_GetBufferPointer(vs_blob),
                ID3D10Blob_GetBufferSize(vs_blob), NULL, &vs);
        if (FAILED(hr)) return fail_hr("CreateVertexShader", hr);
        hr = ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(ps_blob),
                ID3D10Blob_GetBufferSize(ps_blob), NULL, &ps);
        if (FAILED(hr)) return fail_hr("CreatePixelShader", hr);

        memset(&td, 0, sizeof td);
        td.Width = RT_DIM; td.Height = RT_DIM;
        td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &rt);
        if (FAILED(hr)) return fail_hr("CreateTexture2D(rt)", hr);

        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &stage);
        if (FAILED(hr)) return fail_hr("CreateTexture2D(stage)", hr);

        hr = ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)rt, NULL, &rtv);
        if (FAILED(hr)) return fail_hr("CreateRenderTargetView", hr);

        if (g_setup_only) {
            printf("J414S_D3D11_GRAPHICS_SETUP_ONLY_PASS\n");
            return 0;
        }

        ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, clear);
        ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, NULL);
        memset(&vp, 0, sizeof vp);
        vp.TopLeftX = 0.0f; vp.TopLeftY = 0.0f;
        vp.Width = (float)(RT_DIM / 2); vp.Height = (float)RT_DIM;
        vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
        ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
        ID3D11DeviceContext_IASetPrimitiveTopology(ctx,
            D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11DeviceContext_IASetInputLayout(ctx, NULL);
        ID3D11DeviceContext_VSSetShader(ctx, vs, NULL, 0);
        ID3D11DeviceContext_PSSetShader(ctx, ps, NULL, 0);
        ID3D11DeviceContext_Draw(ctx, 3, 0);
        ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)stage,
                                              (ID3D11Resource *)rt);
        ID3D11DeviceContext_Flush(ctx);

        hr = ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)stage, 0,
                                     D3D11_MAP_READ, 0, &map);
        if (FAILED(hr)) return fail_hr("Map(rt staging)", hr);
        hr = ID3D11Device_GetDeviceRemovedReason(dev);
        printf("  device status after graphics Map: 0x%08lx\n",
               (unsigned long)hr);
        if (FAILED(hr)) return fail_hr("GetDeviceRemovedReason(graphics)", hr);
        rows = (const unsigned char *)map.pData;
        for (e = 0; e < sizeof expect / sizeof expect[0]; e++) {
            const unsigned char *px = rows + expect[e].y * map.RowPitch + expect[e].x * 4;
            printf("  texel(%2u,%2u) = %3u %3u %3u %3u   expect %3u %3u %3u 255\n",
                   expect[e].x, expect[e].y, px[0], px[1], px[2], px[3],
                   expect[e].r, expect[e].g, expect[e].b);
            if (px[0] != expect[e].r || px[1] != expect[e].g ||
                px[2] != expect[e].b || px[3] != 255)
                bad++;
        }
        if (j813_enabled) {
            unsigned char pixels[RT_DIM * RT_DIM * 4];
            if (map.RowPitch < RT_DIM * 4) { printf("FAIL J813 row pitch\n"); return 4; }
            for (UINT y = 0; y < RT_DIM; y++) for (UINT x = 0; x < RT_DIM; x++) {
                const unsigned char *px = rows + y * map.RowPitch + x * 4;
                unsigned char *dst = pixels + (y * RT_DIM + x) * 4;
                memcpy(dst, px, 4);
                if (px[0] != (x < 32 ? x*4 : 16) || px[1] != (x < 32 ? y*4 : 32) ||
                    px[2] != (x < 32 ? 64 : 48) || px[3] != 255) bad++;
            }
            if (!j813_dump("graphics.rgba", pixels, sizeof pixels)) return 4;
        }
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)stage, 0);
        if (bad) { printf("FAIL graphics: %u/%u texels wrong\n",
                          bad, (UINT)(sizeof expect / sizeof expect[0])); return 5; }
        printf("  VERIFIED all %u sampled texels exact\n",
               (UINT)(sizeof expect / sizeof expect[0]));
        if (j813_enabled) {
            if (!j813_dump("vertex.dxbc", ID3D10Blob_GetBufferPointer(vs_blob), (DWORD)ID3D10Blob_GetBufferSize(vs_blob)) ||
                !j813_dump("pixel.dxbc", ID3D10Blob_GetBufferPointer(ps_blob), (DWORD)ID3D10Blob_GetBufferSize(ps_blob))) return 4;
            ID3D11DeviceContext_ClearState(ctx);
            ID3D11RenderTargetView_Release(rtv); ID3D11Texture2D_Release(stage); ID3D11Texture2D_Release(rt);
            ID3D11PixelShader_Release(ps); ID3D11VertexShader_Release(vs);
            printf("J813_GRAPHICS pixels=4096 wrong=0 resources_released=1\n");
        }
        ID3D10Blob_Release(vs_blob);
        ID3D10Blob_Release(ps_blob);
    }

    if (j813_enabled) {
        ID3D11DeviceContext_ClearState(ctx); ID3D11DeviceContext_Flush(ctx);
        hr = ID3D11Device_GetDeviceRemovedReason(dev);
        if (FAILED(hr)) return fail_hr("GetDeviceRemovedReason(cleanup)", hr);
        printf("J813_RELEASE_BEGIN\n");
        ID3D11DeviceContext_Release(ctx); ID3D11Device_Release(dev);
        IDXGIAdapter1_Release(adapter); IDXGIFactory1_Release(factory);
        if (!j813_bridge_end() || !j813_modules_loaded(1) || !j813_close_files()) { printf("FAIL J813 final module/files\n"); return 4; }
        printf("J813_RELEASE_END\nJ813_D3D11_NATIVE_TRITON_PASS compute_words=64 graphics_pixels=4096 bridge=1 dwm=0\n");
        return 0;
    }
    if (g_run_compute && !g_run_graphics)
        printf("J414S_D3D11_COMPUTE_ONLY_PASS\n");
    else if (!g_run_compute && g_run_graphics)
        printf("J414S_D3D11_GRAPHICS_ONLY_PASS\n");
    else
        printf(g_control ? "J414S_D3D11_CONTROL_PASS\n"
               : (g_system_hardware ? "J414S_D3D11_SYSTEM_UMD_PASS\n"
                                    : "J414S_D3D11_SMOKE_PASS\n"));
    return 0;
}
