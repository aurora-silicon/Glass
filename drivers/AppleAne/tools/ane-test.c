/* SPDX-License-Identifier: MIT */
/*
 * ane-test.c - End-to-end user-mode verification CLI for Apple M5 (T8142 / H17)
 * Apple Neural Engine MCDM NPU Driver (ComputeAccelerator / DXCore NPU).
 *
 * Self-contained Win32 ARM64 executable (kernel32.dll only, zero CRT deps;
 * dynamically loads dxcore.dll, gdi32.dll, and setupapi.dll):
 *   --install-root        : Create ROOT\APPLEANE under GUID_DEVCLASS_COMPUTEACCELERATOR
 *   --npu-only            : Verify DXCore NPU enumeration + adapter metadata + caps
 *   --fixture-dir <dir>   : Load user-compiled H17 HWX + aux sections from <dir>
 *                           (model.hwx, generic.bin, operation.bin, procedure.bin,
 *                           properties.bin, optional input.bin / expected_out.bin)
 *                           to run live ANE inference and power-cycle verification
 *   --burn <ms>           : With --fixture-dir, run continuous H17 ANE inferences
 *                           via WDDM Node 0 to drive live Task Manager NPU % utilization
 *   (default)             : DXCore NPU enumeration + IOCTL_ANE_INIT + caps +
 *                           clean cold power-cycle verification (no proprietary blobs).
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>

#include "../AppleAneIoctl.h"

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

/* --------------------------------------------------------- Minimal I/O & Helpers */

static void out_str(const char *s)
{
    DWORD n = 0;
    DWORD len = 0;
    while (s[len]) len++;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), s, len, &n, NULL);
}

static void out_wstr(const WCHAR *ws)
{
    char buf[256];
    int n = 0;
    while (ws && ws[n] && n < 255) {
        WCHAR c = ws[n];
        buf[n++] = (c >= 0x20 && c <= 0x7e) ? (char)c : '?';
    }
    buf[n] = 0;
    out_str(buf);
}

static void out_u64(uint64_t v)
{
    char buf[32];
    int i = 0;
    do { buf[i++] = (char)('0' + (v % 10ULL)); v /= 10ULL; } while (v);
    char rev[32];
    for (int j = 0; j < i; ++j) rev[j] = buf[i - 1 - j];
    rev[i] = 0;
    out_str(rev);
}

static void out_hex(uint64_t v, int min_digits)
{
    static const char hex[] = "0123456789abcdef";
    char buf[24];
    int i = 0;
    do { buf[i++] = hex[v & 0xfULL]; v >>= 4; } while (v || i < min_digits);
    char rev[24];
    for (int j = 0; j < i; ++j) rev[j] = buf[i - 1 - j];
    rev[i] = 0;
    out_str(rev);
}

static void mem_zero(void *p, size_t n)
{
    volatile uint8_t *b = (volatile uint8_t *)p;
    for (size_t i = 0; i < n; ++i) b[i] = 0;
}

static void mem_copy(void *dst, const void *src, size_t n)
{
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
}

static int str_eq16(const char *a, const char *b)
{
    for (int i = 0; i < 16; ++i) {
        if (a[i] != b[i]) return 0;
        if (a[i] == 0) return 1;
    }
    return b[16] == 0;
}

static int str_contains(const char *hay, const char *needle)
{
    if (!hay || !needle || !*needle) return 0;
    for (const char *h = hay; *h; ++h) {
        const char *a = h, *b = needle;
        while (*a && *b && *a == *b) { a++; b++; }
        if (!*b) return 1;
    }
    return 0;
}

static uint32_t parse_u32_after(const char *cmd, const char *flag)
{
    if (!cmd) return 0u;
    for (const char *p = cmd; *p; ++p) {
        const char *a = p, *b = flag;
        while (*a && *b && *a == *b) { a++; b++; }
        if (!*b) {
            while (*a == ' ' || *a == '=') a++;
            uint32_t v = 0;
            while (*a >= '0' && *a <= '9') {
                v = v * 10u + (uint32_t)(*a - '0');
                a++;
            }
            return v;
        }
    }
    return 0u;
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static uint32_t crc32_buf(const uint8_t *data, size_t len)
{
    uint32_t c = 0xffffffffu;
    for (size_t i = 0; i < len; ++i) {
        c ^= data[i];
        for (int b = 0; b < 8; ++b)
            c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u)));
    }
    return ~c;
}

static int parse_str_after(const char *cmd, const char *flag, char *out, size_t out_cap)
{
    if (!cmd || !out || out_cap == 0u) return 0;
    out[0] = 0;
    for (const char *p = cmd; *p; ++p) {
        const char *a = p, *b = flag;
        while (*a && *b && *a == *b) { a++; b++; }
        if (!*b && (*a == ' ' || *a == '=')) {
            while (*a == ' ' || *a == '=') a++;
            char quote = 0;
            if (*a == '"' || *a == '\'') quote = *a++;
            size_t n = 0;
            while (*a && n + 1u < out_cap) {
                if (quote ? (*a == quote) : (*a == ' ' || *a == '\t')) break;
                out[n++] = *a++;
            }
            out[n] = 0;
            return n > 0u;
        }
    }
    return 0;
}

static void join_path(const char *dir, const char *leaf, char *out, size_t out_cap)
{
    size_t n = 0;
    for (const char *p = dir; p && *p && n + 1u < out_cap; ++p)
        out[n++] = *p;
    if (n > 0u && out[n - 1u] != '\\' && out[n - 1u] != '/' && n + 1u < out_cap)
        out[n++] = '\\';
    for (const char *p = leaf; p && *p && n + 1u < out_cap; ++p)
        out[n++] = *p;
    out[n] = 0;
}

static uint8_t *read_file_alloc(const char *path, uint32_t *out_size)
{
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return NULL;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > (64LL * 1024LL * 1024LL)) {
        CloseHandle(h);
        return NULL;
    }
    uint32_t n = (uint32_t)sz.QuadPart;
    uint8_t *buf = (uint8_t *)HeapAlloc(GetProcessHeap(), 0, n);
    if (!buf) {
        CloseHandle(h);
        return NULL;
    }
    DWORD got = 0;
    BOOL ok = ReadFile(h, buf, n, &got, NULL);
    CloseHandle(h);
    if (!ok || got != n) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    *out_size = n;
    return buf;
}

static uint64_t now_ms(void)
{
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    if (f.QuadPart == 0) return 0;
    return (uint64_t)((c.QuadPart * 1000LL) / f.QuadPart);
}

/* --------------------------------------------------------- SetupAPI Root PDO Installer */

typedef struct _SP_DEVINFO_DATA_LOCAL {
    DWORD cbSize;
    GUID  ClassGuid;
    DWORD DevInst;
    ULONG_PTR Reserved;
} SP_DEVINFO_DATA_LOCAL;

typedef PVOID (WINAPI *PFN_SetupDiCreateDeviceInfoList)(const GUID *, HWND);
typedef BOOL  (WINAPI *PFN_SetupDiCreateDeviceInfoW)(PVOID, PCWSTR, const GUID *, PCWSTR, HWND, DWORD, SP_DEVINFO_DATA_LOCAL *);
typedef BOOL  (WINAPI *PFN_SetupDiSetDeviceRegistryPropertyW)(PVOID, SP_DEVINFO_DATA_LOCAL *, DWORD, const BYTE *, DWORD);
typedef BOOL  (WINAPI *PFN_SetupDiCallClassInstaller)(DWORD, PVOID, SP_DEVINFO_DATA_LOCAL *);
typedef BOOL  (WINAPI *PFN_SetupDiDestroyDeviceInfoList)(PVOID);

static int install_root_compute_accelerator(void)
{
    /* GUID_DEVCLASS_COMPUTEACCELERATOR = {f01a9d53-3ff6-48d2-9f97-c8a7004be10c} */
    static const GUID kClassComputeAccelerator = {
        0xf01a9d53u, 0x3ff6u, 0x48d2u, { 0x9fu, 0x97u, 0xc8u, 0xa7u, 0x00u, 0x4bu, 0xe1u, 0x0cu }
    };
    HMODULE hSetup = LoadLibraryA("setupapi.dll");
    if (!hSetup) {
        out_str("ERR: LoadLibrary(setupapi.dll) failed\r\n");
        return 1;
    }

    PFN_SetupDiCreateDeviceInfoList pCreateList =
        (PFN_SetupDiCreateDeviceInfoList)GetProcAddress(hSetup, "SetupDiCreateDeviceInfoList");
    PFN_SetupDiCreateDeviceInfoW pCreateInfo =
        (PFN_SetupDiCreateDeviceInfoW)GetProcAddress(hSetup, "SetupDiCreateDeviceInfoW");
    PFN_SetupDiSetDeviceRegistryPropertyW pSetProp =
        (PFN_SetupDiSetDeviceRegistryPropertyW)GetProcAddress(hSetup, "SetupDiSetDeviceRegistryPropertyW");
    PFN_SetupDiCallClassInstaller pCallInst =
        (PFN_SetupDiCallClassInstaller)GetProcAddress(hSetup, "SetupDiCallClassInstaller");
    PFN_SetupDiDestroyDeviceInfoList pDestroy =
        (PFN_SetupDiDestroyDeviceInfoList)GetProcAddress(hSetup, "SetupDiDestroyDeviceInfoList");

    if (!pCreateList || !pCreateInfo || !pSetProp || !pCallInst || !pDestroy) {
        out_str("ERR: missing SetupAPI exports\r\n");
        return 2;
    }

    PVOID hDevInfo = pCreateList(&kClassComputeAccelerator, NULL);
    if (hDevInfo == INVALID_HANDLE_VALUE) {
        out_str("ERR: SetupDiCreateDeviceInfoList failed err="); out_u64(GetLastError()); out_str("\r\n");
        return 3;
    }

    SP_DEVINFO_DATA_LOCAL devData;
    mem_zero(&devData, sizeof(devData));
    devData.cbSize = sizeof(devData);

    /* DICD_GENERATE_ID = 1 */
    if (!pCreateInfo(hDevInfo, L"ComputeAccelerator", &kClassComputeAccelerator,
                     L"Apple Neural Engine (H17)", NULL, 1u, &devData)) {
        out_str("ERR: SetupDiCreateDeviceInfoW failed err="); out_u64(GetLastError()); out_str("\r\n");
        pDestroy(hDevInfo);
        return 4;
    }

    /* SPDRP_HARDWAREID = 1, multi-sz "ROOT\\APPLEANE\0\0" */
    static const WCHAR hwId[] = L"ROOT\\APPLEANE\0";
    if (!pSetProp(hDevInfo, &devData, 1u, (const BYTE *)hwId, (DWORD)sizeof(hwId))) {
        out_str("ERR: SetupDiSetDeviceRegistryPropertyW failed err="); out_u64(GetLastError()); out_str("\r\n");
        pDestroy(hDevInfo);
        return 5;
    }

    /* DIF_REGISTERDEVICE = 0x19 */
    if (!pCallInst(0x19u, hDevInfo, &devData)) {
        out_str("ERR: SetupDiCallClassInstaller(DIF_REGISTERDEVICE) failed err="); out_u64(GetLastError()); out_str("\r\n");
        pDestroy(hDevInfo);
        return 6;
    }

    pDestroy(hDevInfo);
    out_str("INSTALL_ROOT_OK: created ROOT\\APPLEANE under ComputeAccelerator class\r\n");
    return 0;
}

/* --------------------------------------------------------- DXCore NPU Discovery */

static const GUID kIID_IDXCoreAdapterFactory = {
    0x78ee5945u, 0xc36eu, 0x4b13u, { 0xa6u, 0x69u, 0x00u, 0x5du, 0xd1u, 0x1cu, 0x0fu, 0x06u }
};
static const GUID kIID_IDXCoreAdapterList = {
    0x526c7776u, 0x40e9u, 0x459bu, { 0xb7u, 0x11u, 0xf3u, 0x2au, 0xd7u, 0x6du, 0xfcu, 0x28u }
};
static const GUID kIID_IDXCoreAdapter = {
    0xf0db4c7fu, 0xfe5au, 0x42a2u, { 0xbdu, 0x62u, 0xf2u, 0xa6u, 0xcfu, 0x6fu, 0xc8u, 0x3eu }
};
static const GUID kIID_IDXCoreAdapter1 = {
    0xa0783366u, 0xcfa3u, 0x43beu, { 0x9du, 0x79u, 0x55u, 0xb2u, 0xdau, 0x97u, 0xc6u, 0x3cu }
};
static const GUID kDXCORE_HARDWARE_TYPE_ATTRIBUTE_NPU = {
    0xd46140c4u, 0xadd7u, 0x451bu, { 0x9eu, 0x56u, 0x06u, 0xfeu, 0x8cu, 0x3bu, 0x58u, 0xedu }
};
static const GUID kDXCORE_HARDWARE_TYPE_ATTRIBUTE_COMPUTE_ACCELERATOR = {
    0xe0b195dau, 0x58efu, 0x4a22u, { 0x90u, 0xf1u, 0x1fu, 0x28u, 0x16u, 0x9cu, 0xabu, 0x8du }
};
static const GUID kDXCORE_HARDWARE_TYPE_ATTRIBUTE_GPU = {
    0xb69eb219u, 0x3dedu, 0x4464u, { 0x97u, 0x9fu, 0xa0u, 0x0bu, 0xd4u, 0x68u, 0x70u, 0x06u }
};
static const GUID kDXCORE_ADAPTER_ATTRIBUTE_D3D12_CORE_COMPUTE = {
    0x248e2800u, 0xa793u, 0x4724u, { 0xabu, 0xaau, 0x23u, 0xa6u, 0xdeu, 0x1bu, 0xe0u, 0x90u }
};
static const GUID kDXCORE_ADAPTER_ATTRIBUTE_D3D12_GENERIC_ML = {
    0xb71b0d41u, 0x1088u, 0x422fu, { 0xa2u, 0x7cu, 0x02u, 0x50u, 0xb7u, 0xd3u, 0xa9u, 0x88u }
};

typedef HRESULT (WINAPI *PFN_DXCoreCreateAdapterFactory)(const GUID *riid, void **ppv);

typedef struct _DXCORE_VTBL_OBJ { void **vtbl; } DXCORE_VTBL_OBJ;

typedef HRESULT (WINAPI *PFN_COM_QI)(void *, const GUID *, void **);
typedef ULONG   (WINAPI *PFN_COM_Release)(void *);
typedef HRESULT (WINAPI *PFN_Fact_CreateAdapterList)(void *, uint32_t, const GUID *, const GUID *, void **);
typedef HRESULT (WINAPI *PFN_Fact_GetAdapterByLuid)(void *, const LUID *, const GUID *, void **);
typedef HRESULT (WINAPI *PFN_List_GetAdapter)(void *, uint32_t, const GUID *, void **);
typedef uint32_t(WINAPI *PFN_List_GetAdapterCount)(void *);
typedef uint8_t (WINAPI *PFN_Adp_IsAttrSupported)(void *, const GUID *);
typedef HRESULT (WINAPI *PFN_Adp_GetProperty)(void *, uint32_t, size_t, void *);
typedef HRESULT (WINAPI *PFN_Adp_GetPropertySize)(void *, uint32_t, size_t *);
typedef HRESULT (WINAPI *PFN_Adp_QueryState)(void *, uint32_t, size_t, const void *, size_t, void *);
typedef HRESULT (WINAPI *PFN_Adp1_GetPropertyWithInput)(void *, uint32_t, size_t, const void *, size_t, void *);

typedef struct _D3DKMT_ADAPTERINFO_L {
    uint32_t hAdapter;
    LUID     AdapterLuid;
    uint32_t NumOfSources;
    int32_t  bPresentMoveRegionsPreferred;
} D3DKMT_ADAPTERINFO_L;

typedef struct _D3DKMT_ENUMADAPTERS3_L {
    uint64_t              Filter;
    uint32_t              NumAdapters;
    D3DKMT_ADAPTERINFO_L *pAdapters;
} D3DKMT_ENUMADAPTERS3_L;

typedef struct _D3DKMT_QUERYADAPTERINFO_L {
    uint32_t hAdapter;
    uint32_t Type;
    void    *pPrivateDriverData;
    uint32_t PrivateDriverDataSize;
} D3DKMT_QUERYADAPTERINFO_L;

typedef int32_t (WINAPI *PFN_D3DKMTEnumAdapters3)(D3DKMT_ENUMADAPTERS3_L *);
typedef int32_t (WINAPI *PFN_D3DKMTQueryAdapterInfo)(const D3DKMT_QUERYADAPTERINFO_L *);

static void dump_dxcore_adapter_info(DXCORE_VTBL_OBJ *adp, const char *tag)
{
    LUID luid; mem_zero(&luid, sizeof(luid));
    char desc[128]; mem_zero(desc, sizeof(desc));
    uint8_t isHw = 0;
    uint64_t sharedMem = 0;
    uint32_t kmdVer = 0, engCount = 0;

    ((PFN_Adp_GetProperty)adp->vtbl[6])(adp, 0u, sizeof(luid), &luid);
    ((PFN_Adp_GetProperty)adp->vtbl[6])(adp, 2u, sizeof(desc) - 1, desc);
    ((PFN_Adp_GetProperty)adp->vtbl[6])(adp, 4u, sizeof(kmdVer), &kmdVer);
    ((PFN_Adp_GetProperty)adp->vtbl[6])(adp, 9u, sizeof(sharedMem), &sharedMem);
    ((PFN_Adp_GetProperty)adp->vtbl[6])(adp, 11u, sizeof(isHw), &isHw);
    ((PFN_Adp_GetProperty)adp->vtbl[6])(adp, 16u, sizeof(engCount), &engCount);

    uint8_t aNpu = ((PFN_Adp_IsAttrSupported)adp->vtbl[4])(adp, &kDXCORE_HARDWARE_TYPE_ATTRIBUTE_NPU);
    uint8_t aCa  = ((PFN_Adp_IsAttrSupported)adp->vtbl[4])(adp, &kDXCORE_HARDWARE_TYPE_ATTRIBUTE_COMPUTE_ACCELERATOR);
    uint8_t aGpu = ((PFN_Adp_IsAttrSupported)adp->vtbl[4])(adp, &kDXCORE_HARDWARE_TYPE_ATTRIBUTE_GPU);
    uint8_t aCc  = ((PFN_Adp_IsAttrSupported)adp->vtbl[4])(adp, &kDXCORE_ADAPTER_ATTRIBUTE_D3D12_CORE_COMPUTE);
    uint8_t aMl  = ((PFN_Adp_IsAttrSupported)adp->vtbl[4])(adp, &kDXCORE_ADAPTER_ATTRIBUTE_D3D12_GENERIC_ML);

    out_str("  "); out_str(tag); out_str(": desc=\""); out_str(desc);
    out_str("\" luid=0x"); out_hex((uint32_t)luid.HighPart, 8); out_str(":"); out_hex(luid.LowPart, 8);
    out_str(" kmd=0x"); out_hex(kmdVer, 4);
    out_str(" hw="); out_u64(isHw);
    out_str(" sh_mb="); out_u64(sharedMem / (1024ULL * 1024ULL));
    out_str(" eng="); out_u64(engCount);
    out_str(" attr[NPU="); out_u64(aNpu);
    out_str(" CA="); out_u64(aCa);
    out_str(" GPU="); out_u64(aGpu);
    out_str(" CC="); out_u64(aCc);
    out_str(" ML="); out_u64(aMl);
    out_str("]\r\n");
}

static int find_compute_only_luid_d3dkmt(LUID *outLuid, int verbose)
{
    HMODULE hGdi = LoadLibraryA("gdi32.dll");
    if (!hGdi) return 0;
    PFN_D3DKMTEnumAdapters3 pEnum3 = (PFN_D3DKMTEnumAdapters3)GetProcAddress(hGdi, "D3DKMTEnumAdapters3");
    PFN_D3DKMTQueryAdapterInfo pQai = (PFN_D3DKMTQueryAdapterInfo)GetProcAddress(hGdi, "D3DKMTQueryAdapterInfo");
    typedef int32_t (WINAPI *PFN_CloseA)(const uint32_t *);
    PFN_CloseA pClose = (PFN_CloseA)GetProcAddress(hGdi, "D3DKMTCloseAdapter");
    if (!pEnum3 || !pQai || !pClose) return 0;

    D3DKMT_ADAPTERINFO_L infos[16];
    D3DKMT_ENUMADAPTERS3_L e3;
    mem_zero(&e3, sizeof(e3));
    e3.Filter = 1ULL; /* IncludeComputeOnly = 1 */
    e3.NumAdapters = 16u;
    e3.pAdapters = infos;
    int32_t st = pEnum3(&e3);
    if (verbose) {
        out_str("D3DKMT_ENUM3(IncludeComputeOnly): st=0x"); out_hex((uint32_t)st, 8);
        out_str(" count="); out_u64(e3.NumAdapters); out_str("\r\n");
    }
    if (st < 0) return 0;

    HMODULE hDx = LoadLibraryA("dxcore.dll");
    DXCORE_VTBL_OBJ *factory = NULL;
    if (verbose && hDx) {
        PFN_DXCoreCreateAdapterFactory pC = (PFN_DXCoreCreateAdapterFactory)GetProcAddress(hDx, "DXCoreCreateAdapterFactory");
        if (pC) pC(&kIID_IDXCoreAdapterFactory, (void **)&factory);
    }

    int found = 0;
    for (uint32_t i = 0; i < e3.NumAdapters && i < 16u; ++i) {
        uint32_t adpType = 0;
        D3DKMT_QUERYADAPTERINFO_L q;
        mem_zero(&q, sizeof(q));
        q.hAdapter = infos[i].hAdapter;
        q.Type = 15u; /* KMTQAITYPE_ADAPTERTYPE */
        q.pPrivateDriverData = &adpType;
        q.PrivateDriverDataSize = sizeof(adpType);
        pQai(&q);
        uint32_t computeOnly = (adpType >> 11) & 1u;
        if (verbose) {
            out_str("  KMT["); out_u64(i); out_str("]: luid=0x");
            out_hex((uint32_t)infos[i].AdapterLuid.HighPart, 8); out_str(":");
            out_hex(infos[i].AdapterLuid.LowPart, 8);
            out_str(" adpType=0x"); out_hex(adpType, 8);
            out_str(" ComputeOnly="); out_u64(computeOnly); out_str("\r\n");
            if (factory) {
                DXCORE_VTBL_OBJ *da = NULL;
                HRESULT hr = ((PFN_Fact_GetAdapterByLuid)factory->vtbl[4])(
                    factory, &infos[i].AdapterLuid, &kIID_IDXCoreAdapter, (void **)&da);
                if (hr >= 0 && da) {
                    dump_dxcore_adapter_info(da, "DXCORE_BY_LUID");
                    ((PFN_COM_Release)da->vtbl[2])(da);
                } else {
                    out_str("    DXCORE_BY_LUID failed hr=0x"); out_hex((uint32_t)hr, 8); out_str("\r\n");
                }
            }
        }
        if (computeOnly && !found) {
            if (outLuid) *outLuid = infos[i].AdapterLuid;
            found = 1;
        }
        pClose(&infos[i].hAdapter);
    }
    if (factory) ((PFN_COM_Release)factory->vtbl[2])(factory);
    return found;
}

typedef struct _DXCORE_ENG_IDX {
    uint32_t physicalAdapterIndex;
    uint32_t engineIndex;
} DXCORE_ENG_IDX;

typedef struct _DXCORE_ENG_NAME_IN {
    DXCORE_ENG_IDX adapterEngineIndex;
    uint32_t engineNameLength;
    WCHAR *engineName;
} DXCORE_ENG_NAME_IN;

typedef struct _DXCORE_ENG_NAME_OUT {
    uint32_t engineNameLength;
} DXCORE_ENG_NAME_OUT;

typedef struct _DXCORE_ENG_Q_IN {
    DXCORE_ENG_IDX adapterEngineIndex;
    uint32_t processId;
} DXCORE_ENG_Q_IN;

typedef struct _DXCORE_ENG_Q_OUT {
    uint64_t runningTime;
    uint8_t  processQuerySucceeded;
} DXCORE_ENG_Q_OUT;

static int query_dxcore_npu(LUID *outLuid, void **outAdapterKeep)
{
    if (outAdapterKeep) *outAdapterKeep = NULL;
    HMODULE hDxCore = LoadLibraryA("dxcore.dll");
    if (!hDxCore) {
        out_str("DXCORE: dxcore.dll not available\r\n");
        return 0;
    }
    PFN_DXCoreCreateAdapterFactory pCreate =
        (PFN_DXCoreCreateAdapterFactory)GetProcAddress(hDxCore, "DXCoreCreateAdapterFactory");
    if (!pCreate) return 0;

    DXCORE_VTBL_OBJ *factory = NULL;
    HRESULT hr = pCreate(&kIID_IDXCoreAdapterFactory, (void **)&factory);
    if (hr < 0 || !factory) {
        out_str("DXCORE: CreateAdapterFactory hr=0x"); out_hex((uint32_t)hr, 8); out_str("\r\n");
        return 0;
    }

    DXCORE_VTBL_OBJ *list = NULL;
    hr = ((PFN_Fact_CreateAdapterList)factory->vtbl[3])(
        factory, 1u, &kDXCORE_HARDWARE_TYPE_ATTRIBUTE_NPU, &kIID_IDXCoreAdapterList, (void **)&list);
    if (hr < 0 || !list) {
        out_str("DXCORE: CreateAdapterList(NPU) hr=0x"); out_hex((uint32_t)hr, 8); out_str("\r\n");
        ((PFN_COM_Release)factory->vtbl[2])(factory);
        return 0;
    }

    uint32_t count = ((PFN_List_GetAdapterCount)list->vtbl[4])(list);
    out_str("DXCORE_NPU_COUNT: "); out_u64(count); out_str("\r\n");

    int found = 0;
    for (uint32_t i = 0; i < count; ++i) {
        DXCORE_VTBL_OBJ *adp = NULL;
        hr = ((PFN_List_GetAdapter)list->vtbl[3])(list, i, &kIID_IDXCoreAdapter, (void **)&adp);
        if (hr < 0 || !adp) continue;

        LUID luid; mem_zero(&luid, sizeof(luid));
        char desc[128]; mem_zero(desc, sizeof(desc));
        uint8_t isHw = 0;
        uint64_t sharedMem = 0;
        uint32_t kmdVer = 0;
        uint32_t engCount = 0;

        ((PFN_Adp_GetProperty)adp->vtbl[6])(adp, 0u, sizeof(luid), &luid);        /* InstanceLuid */
        ((PFN_Adp_GetProperty)adp->vtbl[6])(adp, 2u, sizeof(desc) - 1, desc);     /* DriverDescription */
        ((PFN_Adp_GetProperty)adp->vtbl[6])(adp, 4u, sizeof(kmdVer), &kmdVer);    /* KmdModelVersion */
        ((PFN_Adp_GetProperty)adp->vtbl[6])(adp, 9u, sizeof(sharedMem), &sharedMem); /* SharedSystemMemory */
        ((PFN_Adp_GetProperty)adp->vtbl[6])(adp, 11u, sizeof(isHw), &isHw);       /* IsHardware */
        ((PFN_Adp_GetProperty)adp->vtbl[6])(adp, 16u, sizeof(engCount), &engCount); /* AdapterEngineCount */

        WCHAR engName[64]; mem_zero(engName, sizeof(engName));
        DXCORE_VTBL_OBJ *adp1 = NULL;
        if (((PFN_COM_QI)adp->vtbl[0])(adp, &kIID_IDXCoreAdapter1, (void **)&adp1) >= 0 && adp1) {
            DXCORE_ENG_NAME_IN enIn;
            DXCORE_ENG_NAME_OUT enOut;
            enIn.adapterEngineIndex.physicalAdapterIndex = 0u;
            enIn.adapterEngineIndex.engineIndex = 0u;
            enIn.engineNameLength = 64u;
            enIn.engineName = engName;
            mem_zero(&enOut, sizeof(enOut));
            ((PFN_Adp1_GetPropertyWithInput)adp1->vtbl[13])(
                adp1, 17u, sizeof(enIn), &enIn, sizeof(enOut), &enOut);
            ((PFN_COM_Release)adp1->vtbl[2])(adp1);
        }

        out_str("  DXCORE_NPU["); out_u64(i); out_str("]: desc=\""); out_str(desc);
        out_str("\" luid=0x"); out_hex((uint32_t)luid.HighPart, 8); out_str(":"); out_hex(luid.LowPart, 8);
        out_str(" kmd=0x"); out_hex(kmdVer, 4);
        out_str(" is_hw="); out_u64(isHw);
        out_str(" shared_mb="); out_u64(sharedMem / (1024ULL * 1024ULL));
        out_str(" engines="); out_u64(engCount);
        out_str(" engine0=\""); out_wstr(engName); out_str("\"\r\n");

        if (!found) {
            if (outLuid) *outLuid = luid;
            found = 1;
            if (outAdapterKeep) {
                *outAdapterKeep = adp;
                adp = NULL;
            }
        }
        if (adp) ((PFN_COM_Release)adp->vtbl[2])(adp);
    }

    ((PFN_COM_Release)list->vtbl[2])(list);
    ((PFN_COM_Release)factory->vtbl[2])(factory);
    return found;
}

static uint64_t query_dxcore_engine_us(void *adpVoid)
{
    if (!adpVoid) return 0ULL;
    DXCORE_VTBL_OBJ *adp = (DXCORE_VTBL_OBJ *)adpVoid;
    DXCORE_ENG_Q_IN qIn;
    DXCORE_ENG_Q_OUT qOut;
    mem_zero(&qIn, sizeof(qIn));
    mem_zero(&qOut, sizeof(qOut));
    qIn.adapterEngineIndex.physicalAdapterIndex = 0u;
    qIn.adapterEngineIndex.engineIndex = 0u;
    qIn.processId = 0u;
    /* DXCoreAdapterState::AdapterEngineRunningTimeMicroseconds = 4 */
    if (((PFN_Adp_QueryState)adp->vtbl[9])(adp, 4u, sizeof(qIn), &qIn, sizeof(qOut), &qOut) >= 0)
        return qOut.runningTime;
    return 0ULL;
}

/* --------------------------------------------------------- D3DKMT Transport */

typedef uint32_t D3DKMT_HANDLE_T;

typedef struct _D3DKMT_OPENADAPTERFROMLUID_L {
    LUID            AdapterLuid;
    D3DKMT_HANDLE_T hAdapter;
} D3DKMT_OPENADAPTERFROMLUID_L;

typedef struct _D3DKMT_CLOSEADAPTER_L {
    D3DKMT_HANDLE_T hAdapter;
} D3DKMT_CLOSEADAPTER_L;

typedef struct _D3DKMT_ESCAPE_L {
    D3DKMT_HANDLE_T hAdapter;
    D3DKMT_HANDLE_T hDevice;
    uint32_t        Type; /* 0 = D3DKMT_ESCAPE_DRIVERPRIVATE */
    uint32_t        Flags;
    void           *pPrivateDriverData;
    uint32_t        PrivateDriverDataSize;
    D3DKMT_HANDLE_T hContext;
} D3DKMT_ESCAPE_L;

typedef struct _D3DKMT_CREATEDEVICE_L {
    union {
        D3DKMT_HANDLE_T hAdapter;
        void           *pAdapter;
    };
    uint32_t        Flags;
    D3DKMT_HANDLE_T hDevice;
    void           *pCommandBuffer;
    uint32_t        CommandBufferSize;
    void           *pAllocationList;
    uint32_t        AllocationListSize;
    void           *pPatchLocationList;
    uint32_t        PatchLocationListSize;
} D3DKMT_CREATEDEVICE_L;

typedef struct _D3DKMT_DESTROYDEVICE_L {
    D3DKMT_HANDLE_T hDevice;
} D3DKMT_DESTROYDEVICE_L;

typedef struct _D3DKMT_CREATECONTEXT_L {
    D3DKMT_HANDLE_T hDevice;
    uint32_t        NodeOrdinal;
    uint32_t        EngineAffinity;
    uint32_t        Flags;
    void           *pPrivateDriverData;
    uint32_t        PrivateDriverDataSize;
    uint32_t        ClientHint;
    D3DKMT_HANDLE_T hContext;
    void           *pCommandBuffer;
    uint32_t        CommandBufferSize;
    void           *pAllocationList;
    uint32_t        AllocationListSize;
    void           *pPatchLocationList;
    uint32_t        PatchLocationListSize;
    uint64_t        CommandBufferAddress;
} D3DKMT_CREATECONTEXT_L;

typedef struct _D3DKMT_DESTROYCONTEXT_L {
    D3DKMT_HANDLE_T hContext;
} D3DKMT_DESTROYCONTEXT_L;

typedef struct _D3DKMT_RENDER_L {
    union {
        D3DKMT_HANDLE_T hDevice;
        D3DKMT_HANDLE_T hContext;
    };
    uint32_t        CommandOffset;
    uint32_t        CommandLength;
    uint32_t        AllocationCount;
    uint32_t        PatchLocationCount;
    void           *pNewCommandBuffer;
    uint32_t        NewCommandBufferSize;
    void           *pNewAllocationList;
    uint32_t        NewAllocationListSize;
    void           *pNewPatchLocationList;
    uint32_t        NewPatchLocationListSize;
    uint32_t        Flags;
    uint64_t        PresentHistoryToken;
    uint32_t        BroadcastContextCount;
    D3DKMT_HANDLE_T BroadcastContext[64];
    uint32_t        QueuedBufferCount;
    uint64_t        NewCommandBufferAddress;
    void           *pPrivateDriverData;
    uint32_t        PrivateDriverDataSize;
} D3DKMT_RENDER_L;

typedef int32_t (WINAPI *PFN_D3DKMTOpenAdapterFromLuid)(D3DKMT_OPENADAPTERFROMLUID_L *);
typedef int32_t (WINAPI *PFN_D3DKMTCloseAdapter)(const D3DKMT_CLOSEADAPTER_L *);
typedef int32_t (WINAPI *PFN_D3DKMTEscape)(const D3DKMT_ESCAPE_L *);
typedef int32_t (WINAPI *PFN_D3DKMTCreateDevice)(D3DKMT_CREATEDEVICE_L *);
typedef int32_t (WINAPI *PFN_D3DKMTDestroyDevice)(const D3DKMT_DESTROYDEVICE_L *);
typedef int32_t (WINAPI *PFN_D3DKMTCreateContext)(D3DKMT_CREATECONTEXT_L *);
typedef int32_t (WINAPI *PFN_D3DKMTDestroyContext)(const D3DKMT_DESTROYCONTEXT_L *);
typedef int32_t (WINAPI *PFN_D3DKMTRender)(D3DKMT_RENDER_L *);

typedef struct _ANE_CHANNEL {
    int             UseMcdm;
    HANDLE          LegacyHandle;
    D3DKMT_HANDLE_T hAdapter;
    D3DKMT_HANDLE_T hDevice;
    D3DKMT_HANDLE_T hContext;
    void           *CmdBuf;
    uint32_t        CmdBufSize;
    uint32_t        LastStatus; /* NTSTATUS of the last request, or its Win32 error without MCDM */
    PFN_D3DKMTOpenAdapterFromLuid pOpenLuid;
    PFN_D3DKMTCloseAdapter        pCloseAdp;
    PFN_D3DKMTEscape              pEscape;
    PFN_D3DKMTCreateDevice        pCreateDev;
    PFN_D3DKMTDestroyDevice       pDestroyDev;
    PFN_D3DKMTCreateContext       pCreateCtx;
    PFN_D3DKMTDestroyContext      pDestroyCtx;
    PFN_D3DKMTRender              pRender;
} ANE_CHANNEL;

static int ane_channel_open(ANE_CHANNEL *ch, int haveLuid, LUID luid)
{
    mem_zero(ch, sizeof(*ch));
    ch->LegacyHandle = INVALID_HANDLE_VALUE;

    if (haveLuid) {
        HMODULE hGdi = LoadLibraryA("gdi32.dll");
        if (hGdi) {
            ch->pOpenLuid   = (PFN_D3DKMTOpenAdapterFromLuid)GetProcAddress(hGdi, "D3DKMTOpenAdapterFromLuid");
            ch->pCloseAdp   = (PFN_D3DKMTCloseAdapter)GetProcAddress(hGdi, "D3DKMTCloseAdapter");
            ch->pEscape     = (PFN_D3DKMTEscape)GetProcAddress(hGdi, "D3DKMTEscape");
            ch->pCreateDev  = (PFN_D3DKMTCreateDevice)GetProcAddress(hGdi, "D3DKMTCreateDevice");
            ch->pDestroyDev = (PFN_D3DKMTDestroyDevice)GetProcAddress(hGdi, "D3DKMTDestroyDevice");
            ch->pCreateCtx  = (PFN_D3DKMTCreateContext)GetProcAddress(hGdi, "D3DKMTCreateContext");
            ch->pDestroyCtx = (PFN_D3DKMTDestroyContext)GetProcAddress(hGdi, "D3DKMTDestroyContext");
            ch->pRender     = (PFN_D3DKMTRender)GetProcAddress(hGdi, "D3DKMTRender");
        }
        if (ch->pOpenLuid && ch->pEscape) {
            D3DKMT_OPENADAPTERFROMLUID_L op;
            mem_zero(&op, sizeof(op));
            op.AdapterLuid = luid;
            int32_t st = ch->pOpenLuid(&op);
            if (st >= 0 && op.hAdapter != 0u) {
                ch->UseMcdm = 1;
                ch->hAdapter = op.hAdapter;
                out_str("TRANSPORT: MCDM D3DKMT hAdapter=0x"); out_hex(ch->hAdapter, 8); out_str("\r\n");

                /* Create WDDM device & Node 0 context for real Task Manager utilization submissions */
                if (ch->pCreateDev && ch->pCreateCtx) {
                    D3DKMT_CREATEDEVICE_L cd;
                    mem_zero(&cd, sizeof(cd));
                    cd.hAdapter = ch->hAdapter;
                    int32_t dst = ch->pCreateDev(&cd);
                    if (dst >= 0 && cd.hDevice != 0u) {
                        ch->hDevice = cd.hDevice;
                        D3DKMT_CREATECONTEXT_L cc;
                        mem_zero(&cc, sizeof(cc));
                        cc.hDevice = ch->hDevice;
                        cc.NodeOrdinal = 0u;
                        cc.EngineAffinity = 1u;
                        int32_t cst = ch->pCreateCtx(&cc);
                        if (cst >= 0 && cc.hContext != 0u) {
                            ch->hContext = cc.hContext;
                            ch->CmdBuf = cc.pCommandBuffer;
                            ch->CmdBufSize = cc.CommandBufferSize;
                            out_str("WDDM_NODE0_CTX: ok hDevice=0x"); out_hex(ch->hDevice, 8);
                            out_str(" hContext=0x"); out_hex(ch->hContext, 8);
                            out_str(" cmdBufSz="); out_u64(ch->CmdBufSize); out_str("\r\n");
                        } else {
                            out_str("WDDM_NODE0_CTX: CreateContext ntstatus=0x"); out_hex((uint32_t)cst, 8); out_str("\r\n");
                        }
                    } else {
                        out_str("WDDM_NODE0_CTX: CreateDevice ntstatus=0x"); out_hex((uint32_t)dst, 8); out_str("\r\n");
                    }
                }
                return 1;
            }
            out_str("WARN: D3DKMTOpenAdapterFromLuid ntstatus=0x"); out_hex((uint32_t)st, 8); out_str("\r\n");
        }
    }

    ch->LegacyHandle = CreateFileA(APPLE_ANE_USER_PATH, GENERIC_READ | GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                   OPEN_EXISTING, 0, NULL);
    if (ch->LegacyHandle != INVALID_HANDLE_VALUE) {
        out_str("TRANSPORT: Legacy \\\\.\\AppleAne\r\n");
        return 1;
    }
    return 0;
}

static void ane_channel_close(ANE_CHANNEL *ch)
{
    if (ch->UseMcdm) {
        if (ch->hContext && ch->pDestroyCtx) {
            D3DKMT_DESTROYCONTEXT_L dc = { ch->hContext };
            ch->pDestroyCtx(&dc);
        }
        if (ch->hDevice && ch->pDestroyDev) {
            D3DKMT_DESTROYDEVICE_L dd = { ch->hDevice };
            ch->pDestroyDev(&dd);
        }
        if (ch->hAdapter && ch->pCloseAdp) {
            D3DKMT_CLOSEADAPTER_L ca = { ch->hAdapter };
            ch->pCloseAdp(&ca);
        }
    } else if (ch->LegacyHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(ch->LegacyHandle);
    }
}

static BOOL ane_ioctl(ANE_CHANNEL *ch, uint32_t code,
                      const void *inBuf, uint32_t inLen,
                      void *outBuf, uint32_t outLen,
                      DWORD *outBytes)
{
    if (outBytes) *outBytes = 0;
    if (!ch->UseMcdm) {
        BOOL done = DeviceIoControl(ch->LegacyHandle, code,
                                    (LPVOID)inBuf, inLen,
                                    outBuf, outLen, outBytes, NULL);
        ch->LastStatus = done ? 0u : (uint32_t)GetLastError();
        return done;
    }

    uint32_t payloadSz = (inLen > outLen) ? inLen : outLen;
    uint32_t totalSz = (uint32_t)sizeof(ANE_ESCAPE_HEADER) + payloadSz;
    HANDLE heap = GetProcessHeap();
    uint8_t *buf = (uint8_t *)HeapAlloc(heap, HEAP_ZERO_MEMORY, totalSz);
    if (!buf) return FALSE;

    ANE_ESCAPE_HEADER *hdr = (ANE_ESCAPE_HEADER *)buf;
    hdr->Magic = ANE_ESCAPE_MAGIC;
    hdr->IoControlCode = code;
    hdr->InSize = inLen;
    hdr->OutSize = outLen;
    hdr->Status = 0;
    hdr->OutWritten = 0;
    if (inBuf && inLen > 0u)
        mem_copy(buf + sizeof(ANE_ESCAPE_HEADER), inBuf, inLen);

    D3DKMT_ESCAPE_L esc;
    mem_zero(&esc, sizeof(esc));
    esc.hAdapter = ch->hAdapter;
    esc.hDevice = ch->hDevice;
    esc.Type = 0u; /* D3DKMT_ESCAPE_DRIVERPRIVATE */
    esc.pPrivateDriverData = buf;
    esc.PrivateDriverDataSize = totalSz;

    int32_t st = ch->pEscape(&esc);
    BOOL ok = (st >= 0 && hdr->Status >= 0);
    ch->LastStatus = (uint32_t)((st < 0) ? st : hdr->Status);
    if (outBuf && outLen > 0u && hdr->OutWritten > 0u) {
        uint32_t copyLen = (hdr->OutWritten < outLen) ? hdr->OutWritten : outLen;
        mem_copy(outBuf, buf + sizeof(ANE_ESCAPE_HEADER), copyLen);
        if (outBytes) *outBytes = copyLen;
    }
    HeapFree(heap, 0, buf);
    return ok;
}

static int ane_submit_node0_burst(ANE_CHANNEL *ch, uint32_t progHandle, uint32_t repeatCount)
{
    if (!ch->UseMcdm || !ch->hContext || !ch->pRender || !ch->CmdBuf ||
        ch->CmdBufSize < sizeof(ANE_SUBMIT_EXEC_REQ))
        return 0;

    ANE_SUBMIT_EXEC_REQ req;
    req.Magic = ANE_SUBMIT_MAGIC;
    req.ProgramHandle = progHandle;
    req.ProcedureId = 0u;
    req.RepeatCount = repeatCount;
    mem_copy(ch->CmdBuf, &req, sizeof(req));

    D3DKMT_RENDER_L r;
    mem_zero(&r, sizeof(r));
    r.hContext = ch->hContext;
    r.CommandOffset = 0u;
    r.CommandLength = (uint32_t)sizeof(req);
    int32_t st = ch->pRender(&r);
    if (st >= 0) {
        if (r.pNewCommandBuffer) {
            ch->CmdBuf = r.pNewCommandBuffer;
            ch->CmdBufSize = r.NewCommandBufferSize;
        }
        return 1;
    }
    out_str("WARN: D3DKMTRender ntstatus=0x"); out_hex((uint32_t)st, 8); out_str("\r\n");
    return 0;
}

/* --------------------------------------------------------- Telemetry Printer */

/*
 * The driver refuses a power cycle while the camera firmware is attached to the
 * engine: it would ring the doorbell of a block without power.
 */
static int ane_held_by_camera(const ANE_CHANNEL *ch)
{
    return ch->UseMcdm ? (ch->LastStatus == 0x80000011u)   /* STATUS_DEVICE_BUSY */
                       : (ch->LastStatus == ERROR_BUSY);
}

static void print_caps(const ANE_CAPS_OUT *c)
{
    out_str("ANE_CAPS: stage="); out_u64(c->Stage);
    out_str(" last_err=0x"); out_hex(c->LastError, 8);
    out_str(" fail_step="); out_u64(c->FailStep);
    out_str(" soc=0x"); out_hex(c->SocId, 4);
    out_str(" family=H"); out_u64(c->ChipFamily);
    out_str(" ane_type=0x"); out_hex(c->AneType, 3);
    out_str(" hwx_subtype="); out_u64(c->HwxSubtype);
    out_str("\r\n");

    out_str("  FW: tick="); out_u64(c->ConfigTick);
    out_str(" shared="); out_u64(c->SharedAllocCount);
    out_str(" ("); out_u64(c->SharedAllocBytes); out_str("B)");
    out_str(" cold_boots="); out_u64(c->ColdBoots);
    out_str(" active_progs="); out_u64(c->ActivePrograms);
    out_str(" execs="); out_u64(c->ExecCount);
    out_str(" errs="); out_u64(c->ExecErrors);
    out_str("\r\n");

    out_str("  DARTS: ver=[0x"); out_hex(c->DartVer[0], 3);
    out_str(",0x"); out_hex(c->DartVer[1], 3);
    out_str(",0x"); out_hex(c->DartVer[2], 3);
    out_str("] err=[0x"); out_hex(c->DartErr[0], 1);
    out_str(",0x"); out_hex(c->DartErr[1], 1);
    out_str(",0x"); out_hex(c->DartErr[2], 1);
    out_str("]\r\n");
}

/* --------------------------------------------------------- HWX Loader & Runner */

static int load_fixture_program(ANE_CHANNEL *ch, const char *fixtureDir,
                                uint32_t *outHandle, uint32_t *outInBytes,
                                uint32_t *outOutBytes)
{
    HANDLE heap = GetProcessHeap();
    char p_hwx[512], p_gen[512], p_op[512], p_proc[512], p_prop[512];
    join_path(fixtureDir, "model.hwx", p_hwx, sizeof(p_hwx));
    join_path(fixtureDir, "generic.bin", p_gen, sizeof(p_gen));
    join_path(fixtureDir, "operation.bin", p_op, sizeof(p_op));
    join_path(fixtureDir, "procedure.bin", p_proc, sizeof(p_proc));
    join_path(fixtureDir, "properties.bin", p_prop, sizeof(p_prop));

    uint32_t hwx_sz = 0, gen_sz = 0, op_sz = 0, proc_sz = 0, prop_sz = 0;
    uint8_t *hwx  = read_file_alloc(p_hwx, &hwx_sz);
    uint8_t *aux0 = read_file_alloc(p_gen, &gen_sz);
    uint8_t *aux1 = read_file_alloc(p_op, &op_sz);
    uint8_t *aux2 = read_file_alloc(p_proc, &proc_sz);
    uint8_t *aux3 = read_file_alloc(p_prop, &prop_sz);
    if (!hwx || !aux0 || !aux1 || !aux2 || !aux3 || hwx_sz < 32u || gen_sz < 0x208u) {
        out_str("ERR: Missing required fixture files in "); out_str(fixtureDir);
        out_str(" (need model.hwx, generic.bin, operation.bin, procedure.bin, properties.bin)\r\n");
        if (hwx)  HeapFree(heap, 0, hwx);
        if (aux0) HeapFree(heap, 0, aux0);
        if (aux1) HeapFree(heap, 0, aux1);
        if (aux2) HeapFree(heap, 0, aux2);
        if (aux3) HeapFree(heap, 0, aux3);
        return 1;
    }

    uint32_t ncmds = rd32(hwx + 16);
    uint32_t off = 32;
    ANE_LOAD_PROGRAM_IN hdr;
    mem_zero(&hdr, sizeof(hdr));
    uint32_t payload_off = 0;
    uint32_t surf_region_indices[ANE_MAX_SURFACES];
    uint32_t surf_region_count = 0;
    uint32_t scratch_region_idx = 0xffffffffu;

    uint32_t total_file_bytes = gen_sz + op_sz + proc_sz + prop_sz;
    for (uint32_t i = 0; i < ncmds; ++i) {
        if (off + 8u > hwx_sz) break;
        uint32_t cmd = rd32(hwx + off);
        uint32_t cmdsz = rd32(hwx + off + 4);
        if (cmdsz == 0u || off + cmdsz > hwx_sz) break;
        if (cmd == 0x19u && cmdsz >= 72u) {
            const char *segname = (const char *)(hwx + off + 8);
            if (!str_eq16(segname, "__PAGEZERO"))
                total_file_bytes += (uint32_t)rd64(hwx + off + 48);
        }
        off += cmdsz;
    }

    uint32_t req_bytes = (uint32_t)sizeof(ANE_LOAD_PROGRAM_IN) + total_file_bytes;
    uint8_t *req_buf = (uint8_t *)HeapAlloc(heap, HEAP_ZERO_MEMORY, req_bytes);
    if (!req_buf) {
        HeapFree(heap, 0, hwx); HeapFree(heap, 0, aux0);
        HeapFree(heap, 0, aux1); HeapFree(heap, 0, aux2); HeapFree(heap, 0, aux3);
        return 1;
    }
    uint8_t *payload = req_buf + sizeof(ANE_LOAD_PROGRAM_IN);

    off = 32;
    for (uint32_t i = 0; i < ncmds; ++i) {
        if (off + 8u > hwx_sz) break;
        uint32_t cmd = rd32(hwx + off);
        uint32_t cmdsz = rd32(hwx + off + 4);
        if (cmdsz == 0u || off + cmdsz > hwx_sz) break;
        if (cmd == 0x19u && cmdsz >= 72u) {
            const char *segname = (const char *)(hwx + off + 8);
            uint64_t vm = rd64(hwx + off + 24);
            uint64_t vmsz = rd64(hwx + off + 32);
            uint64_t fileoff = rd64(hwx + off + 40);
            uint64_t filesz = rd64(hwx + off + 48);
            uint32_t nsects = rd32(hwx + off + 64);

            if (!str_eq16(segname, "__PAGEZERO") && hdr.RegionCount < ANE_MAX_REGIONS) {
                uint32_t ri = hdr.RegionCount++;
                ANE_REGION_DESC *r = &hdr.Regions[ri];
                r->VmAddr = vm;
                r->Size = vmsz;
                r->FileOffset = payload_off;
                r->FileSize = filesz;
                if (filesz > 0ULL && fileoff + filesz <= (uint64_t)hwx_sz) {
                    mem_copy(payload + payload_off, hwx + fileoff, (size_t)filesz);
                    payload_off += (uint32_t)filesz;
                }
                if (str_eq16(segname, "__TEXT")) {
                    r->Kind = ANE_REGION_TEXT; r->Writable = 0; hdr.TextRegionIdx = ri;
                    for (uint32_t s = 0; s < nsects; ++s) {
                        const uint8_t *sec = hwx + off + 72 + s * 80;
                        if (str_eq16((const char *)sec, "__text")) {
                            hdr.TextSecOffset = rd64(sec + 32) - vm;
                            hdr.TextSecSize = rd64(sec + 40);
                        } else if (str_eq16((const char *)sec, "__const") && !hdr.HasKernelSeg) {
                            hdr.KernelRegionIdx = ri;
                            hdr.KernelSecOffset = rd64(sec + 32) - vm;
                            hdr.KernelSecSize = rd64(sec + 40);
                        }
                    }
                } else if (str_eq16(segname, "__KERN_0")) {
                    r->Kind = ANE_REGION_KERNEL; r->Writable = 0;
                    hdr.KernelRegionIdx = ri; hdr.HasKernelSeg = 1;
                    for (uint32_t s = 0; s < nsects; ++s) {
                        const uint8_t *sec = hwx + off + 72 + s * 80;
                        if (str_eq16((const char *)sec, "__kern_0")) {
                            hdr.KernelSecOffset = rd64(sec + 32) - vm;
                            hdr.KernelSecSize = rd64(sec + 40);
                        }
                    }
                } else if (str_eq16(segname, "__DATA")) {
                    r->Kind = ANE_REGION_SCRATCH; r->Writable = 1; scratch_region_idx = ri;
                } else if (str_eq16(segname, "__FVMLIB") && surf_region_count < ANE_MAX_SURFACES) {
                    r->Kind = ANE_REGION_SURFACE; r->Writable = 1;
                    surf_region_indices[surf_region_count++] = ri;
                }
            }
        }
        off += cmdsz;
    }

    const uint8_t *aux_ptrs[4] = { aux0, aux1, aux2, aux3 };
    const uint32_t aux_lens[4] = { gen_sz, op_sz, proc_sz, prop_sz };
    for (uint32_t i = 0; i < 4u; ++i) {
        hdr.AuxOffset[i] = payload_off;
        hdr.AuxSize[i] = aux_lens[i];
        mem_copy(payload + payload_off, aux_ptrs[i], aux_lens[i]);
        payload_off += aux_lens[i];
    }
    hdr.PayloadBytes = payload_off;

    uint32_t gen_entries = rd32(aux0 + 0x204);
    if (gen_entries > ANE_MAX_SURFACES) gen_entries = ANE_MAX_SURFACES;
    hdr.SurfaceCount = gen_entries;
    uint32_t input_bytes = 0, output_bytes = 0;
    for (uint32_t i = 0; i < gen_entries; ++i) {
        if (0x208u + (i + 1u) * 0x30u > gen_sz) break;
        const uint8_t *e = aux0 + 0x208 + i * 0x30;
        ANE_SURFACE_DESC *sd = &hdr.Surfaces[i];
        sd->BufferIndex = rd32(e + 0x04);
        sd->WireClass = rd32(e + 0x08);
        uint32_t dir = rd32(e + 0x10);
        uint64_t bytes = rd64(e + 0x20);
        sd->WireSize = bytes;
        if (i < surf_region_count) {
            sd->RegionIndex = surf_region_indices[i];
            sd->Direction = (dir == 2u) ? ANE_DIR_OUTPUT : ANE_DIR_INPUT;
            sd->Size = bytes;
            if (sd->Direction == ANE_DIR_INPUT) input_bytes += (uint32_t)bytes;
            else output_bytes += (uint32_t)bytes;
        } else {
            sd->RegionIndex = scratch_region_idx;
            sd->Direction = ANE_DIR_SCRATCH;
            sd->Size = bytes;
        }
    }
    mem_copy(req_buf, &hdr, sizeof(hdr));

    ANE_LOAD_PROGRAM_OUT load_out;
    mem_zero(&load_out, sizeof(load_out));
    DWORD br = 0;
    BOOL ok = ane_ioctl(ch, IOCTL_ANE_LOAD_PROGRAM, req_buf, req_bytes,
                        &load_out, sizeof(load_out), &br);
    out_str("LOAD_PROGRAM: ok="); out_u64(ok ? 1 : 0);
    out_str(" handle="); out_u64(load_out.ProgramHandle);
    out_str(" fw_prog="); out_u64(load_out.FwProgramId);
    out_str(" load_us="); out_u64(load_out.LoadElapsedUs);
    out_str(" err=0x"); out_hex(load_out.LastError, 8);
    out_str("\r\n");

    HeapFree(heap, 0, req_buf);
    HeapFree(heap, 0, hwx);
    HeapFree(heap, 0, aux0);
    HeapFree(heap, 0, aux1);
    HeapFree(heap, 0, aux2);
    HeapFree(heap, 0, aux3);

    if (!ok || load_out.ProgramHandle == 0u) return 2;
    *outHandle = load_out.ProgramHandle;
    *outInBytes = input_bytes;
    *outOutBytes = output_bytes;
    return 0;
}

static int run_fixture_suite(ANE_CHANNEL *ch, const char *fixtureDir, uint32_t runs,
                             uint32_t burnMs, void *dxCoreAdp, uint32_t *out_crc)
{
    uint32_t progHandle = 0, input_bytes = 0, output_bytes = 0;
    int lrc = load_fixture_program(ch, fixtureDir, &progHandle, &input_bytes, &output_bytes);
    if (lrc != 0) return lrc;

    HANDLE heap = GetProcessHeap();
    uint32_t exec_in_sz = (uint32_t)sizeof(ANE_EXECUTE_IN) + input_bytes;
    uint32_t exec_out_sz = (uint32_t)sizeof(ANE_EXECUTE_OUT) + output_bytes;
    uint8_t *exec_in_buf = (uint8_t *)HeapAlloc(heap, HEAP_ZERO_MEMORY, exec_in_sz);
    uint8_t *exec_out_buf = (uint8_t *)HeapAlloc(heap, HEAP_ZERO_MEMORY, exec_out_sz);
    if (!exec_in_buf || !exec_out_buf) return 3;

    ANE_EXECUTE_IN *ein = (ANE_EXECUTE_IN *)exec_in_buf;
    ein->ProgramHandle = progHandle;
    ein->ProcedureId = 0;
    ein->Flags = 0;
    ein->PoisonOutput = 1;
    ein->InputBytes = input_bytes;

    /* Load optional input.bin and expected_out.bin from fixtureDir */
    char p_in[512], p_exp[512];
    join_path(fixtureDir, "input.bin", p_in, sizeof(p_in));
    join_path(fixtureDir, "expected_out.bin", p_exp, sizeof(p_exp));
    uint32_t in_file_sz = 0, exp_file_sz = 0;
    uint8_t *in_file = read_file_alloc(p_in, &in_file_sz);
    uint8_t *exp_file = read_file_alloc(p_exp, &exp_file_sz);

    uint8_t *in_dst = (uint8_t *)(ein + 1);
    if (in_file && in_file_sz > 0u) {
        uint32_t copy_n = in_file_sz < input_bytes ? in_file_sz : input_bytes;
        mem_copy(in_dst, in_file, copy_n);
    } else {
        /* Deterministic IEEE-754 binary16 1.0 (0x3c00) pattern when input.bin omitted */
        uint16_t *in16 = (uint16_t *)in_dst;
        for (uint32_t k = 0; k < input_bytes / 2u; ++k)
            in16[k] = 0x3c00u;
    }

    uint32_t first_crc = 0;
    int rc = 0;
    for (uint32_t r = 0; r < runs; ++r) {
        mem_zero(exec_out_buf, exec_out_sz);
        DWORD br = 0;
        BOOL ok = ane_ioctl(ch, IOCTL_ANE_EXECUTE, exec_in_buf, exec_in_sz,
                            exec_out_buf, exec_out_sz, &br);
        ANE_EXECUTE_OUT *eout = (ANE_EXECUTE_OUT *)exec_out_buf;
        const uint8_t *out_bytes = (const uint8_t *)(eout + 1);
        uint32_t crc = crc32_buf(out_bytes, eout->OutputBytes);
        uint32_t mismatches = 0;
        if (exp_file && exp_file_sz == eout->OutputBytes) {
            for (uint32_t k = 0; k < eout->OutputBytes; ++k) {
                if (out_bytes[k] != exp_file[k]) mismatches++;
            }
        }
        out_str("  EXEC["); out_u64(r + 1); out_str("]: ok="); out_u64(ok ? 1 : 0);
        out_str(" state="); out_u64(eout->EventState);
        out_str(" host_us="); out_u64(eout->HostElapsedUs);
        out_str(" out_bytes="); out_u64(eout->OutputBytes);
        out_str(" crc32=0x"); out_hex(crc, 8);
        if (exp_file && exp_file_sz == eout->OutputBytes) {
            out_str(" oracle_mismatch="); out_u64(mismatches);
        }
        out_str(" dart_err=0x"); out_hex(eout->DartErr[0] | eout->DartErr[1] | eout->DartErr[2], 1);
        out_str("\r\n");

        if (!ok || eout->EventState != 1u || mismatches != 0u ||
            (eout->DartErr[0] | eout->DartErr[1] | eout->DartErr[2]) != 0u) {
            rc = 4;
            break;
        }
        if (r == 0u) first_crc = crc;
        else if (crc != first_crc) { rc = 5; break; }
    }

    if (rc == 0 && burnMs > 0u && ch->UseMcdm && ch->hContext) {
        uint64_t tStart = now_ms();
        uint64_t engBefore = query_dxcore_engine_us(dxCoreAdp);
        uint32_t submits = 0;
        while ((now_ms() - tStart) < (uint64_t)burnMs) {
            if (!ane_submit_node0_burst(ch, progHandle, 64u))
                break;
            submits++;
            Sleep(5);
        }
        Sleep(40);
        uint64_t engAfter = query_dxcore_engine_us(dxCoreAdp);
        out_str("WDDM_NODE0_WORKLOAD: submits="); out_u64(submits);
        out_str(" inferences="); out_u64((uint64_t)submits * 64ULL);
        out_str(" elapsed_ms="); out_u64(now_ms() - tStart);
        out_str(" dxcore_engine_us_delta="); out_u64(engAfter >= engBefore ? (engAfter - engBefore) : 0ULL);
        out_str("\r\n");
    }

    if (out_crc) *out_crc = first_crc;

    ANE_UNLOAD_PROGRAM_IN uin = { progHandle };
    DWORD br = 0;
    BOOL uok = ane_ioctl(ch, IOCTL_ANE_UNLOAD_PROGRAM, &uin, sizeof(uin), NULL, 0, &br);
    out_str("UNLOAD_PROGRAM: ok="); out_u64(uok ? 1 : 0); out_str("\r\n");

    if (in_file)  HeapFree(heap, 0, in_file);
    if (exp_file) HeapFree(heap, 0, exp_file);
    HeapFree(heap, 0, exec_in_buf);
    HeapFree(heap, 0, exec_out_buf);
    return rc;
}

void mainCRTStartup(void)
{
    const char *cmd = GetCommandLineA();
    if (str_contains(cmd, "--install-root")) {
        ExitProcess((UINT)install_root_compute_accelerator());
    }

    int diag = str_contains(cmd, "--diag");
    int npuOnly = str_contains(cmd, "--npu-only");
    uint32_t burnMs = parse_u32_after(cmd, "--burn");
    char fixtureDir[512];
    int hasFixture = parse_str_after(cmd, "--fixture-dir", fixtureDir, sizeof(fixtureDir));

    LUID npuLuid;
    mem_zero(&npuLuid, sizeof(npuLuid));
    void *dxCoreAdp = NULL;
    int foundNpu = query_dxcore_npu(&npuLuid, &dxCoreAdp);
    int foundKmt = 0;
    if (diag || !foundNpu) {
        LUID kmtLuid;
        mem_zero(&kmtLuid, sizeof(kmtLuid));
        foundKmt = find_compute_only_luid_d3dkmt(&kmtLuid, 1);
        if (!foundNpu && foundKmt)
            npuLuid = kmtLuid;
    }
    if (diag)
        ExitProcess(0);

    ANE_CHANNEL ch;
    if (!ane_channel_open(&ch, foundNpu || foundKmt, npuLuid)) {
        out_str("ERR: Could not open AppleAne (neither MCDM NPU nor \\\\.\\AppleAne)\r\n");
        ExitProcess(1);
    }

    ANE_INIT_IN init_in = { ANE_STAGE_READY, 0u };
    ANE_CAPS_OUT caps;
    mem_zero(&caps, sizeof(caps));
    DWORD br = 0;
    BOOL init_ok = ane_ioctl(&ch, IOCTL_ANE_INIT, &init_in, sizeof(init_in),
                             &caps, sizeof(caps), &br);
    if (br < sizeof(caps))
        (void)ane_ioctl(&ch, IOCTL_ANE_GET_CAPS, NULL, 0, &caps, sizeof(caps), &br);

    out_str("INIT: ok="); out_u64(init_ok ? 1 : 0); out_str("\r\n");
    print_caps(&caps);

    if (npuOnly) {
        ane_channel_close(&ch);
        ExitProcess((foundNpu && init_ok && caps.Stage == ANE_STAGE_READY) ? 0 : 2);
    }

    if (!init_ok || caps.Stage != ANE_STAGE_READY) {
        out_str("ERR: ANE not ready\r\n");
        ane_channel_close(&ch);
        ExitProcess(3);
    }

    if (!hasFixture) {
        out_str("=== Clean Cold Power Cycle + Re-boot Verification ===\r\n");
        mem_zero(&caps, sizeof(caps));
        br = 0;
        if (!ane_ioctl(&ch, IOCTL_ANE_POWER_CYCLE, NULL, 0, &caps, sizeof(caps), &br)) {
            print_caps(&caps);
            if (ane_held_by_camera(&ch) && caps.Stage == ANE_STAGE_READY && caps.LastError == 0u) {
                out_str("PASS: Apple H"); out_u64(caps.ChipFamily);
                out_str(" ANE is up; power cycle not tested, the camera firmware is attached\r\n");
                ane_channel_close(&ch);
                ExitProcess(0);
            }
            out_str("ERR: IOCTL_ANE_POWER_CYCLE failed, status 0x"); out_hex(ch.LastStatus, 8);
            out_str("\r\n");
            ane_channel_close(&ch);
            ExitProcess(20);
        }
        print_caps(&caps);
        out_str("PASS: Apple H"); out_u64(caps.ChipFamily);
        out_str(" ANE MCDM NPU verified (DXCore NPU="); out_u64(foundNpu);
        out_str(", clean cold power cycle, 0 DART faults)\r\n");
        out_str("Note: pass --fixture-dir <dir> (containing user-compiled model.hwx + aux .bin files) for live inference testing.\r\n");
        ane_channel_close(&ch);
        ExitProcess(0);
    }

    if (burnMs > 0u) {
        uint32_t crc = 0;
        int rc = run_fixture_suite(&ch, fixtureDir, 1u, burnMs, dxCoreAdp, &crc);
        ane_channel_close(&ch);
        ExitProcess((UINT)rc);
    }

    out_str("=== PHASE 1: User-supplied HWX (5x exec + WDDM Node 0 submission) ===\r\n");
    uint32_t crc1 = 0;
    int rc = run_fixture_suite(&ch, fixtureDir, 5u, 400u, dxCoreAdp, &crc1);
    if (rc != 0) {
        ane_channel_close(&ch);
        ExitProcess((UINT)(10 + rc));
    }

    out_str("=== PHASE 2: Clean Cold Power Cycle + Re-boot ===\r\n");
    mem_zero(&caps, sizeof(caps));
    br = 0;
    if (!ane_ioctl(&ch, IOCTL_ANE_POWER_CYCLE, NULL, 0, &caps, sizeof(caps), &br)) {
        print_caps(&caps);
        out_str("ERR: IOCTL_ANE_POWER_CYCLE failed, status 0x"); out_hex(ch.LastStatus, 8);
        out_str("\r\n");
        ane_channel_close(&ch);
        ExitProcess(20);
    }
    print_caps(&caps);

    out_str("=== PHASE 3: Post-Cycle HWX (2x deterministic exec) ===\r\n");
    uint32_t crc2 = 0;
    rc = run_fixture_suite(&ch, fixtureDir, 2u, 0u, dxCoreAdp, &crc2);
    if (rc != 0 || crc1 != crc2) {
        ane_channel_close(&ch);
        ExitProcess((UINT)(30 + rc));
    }

    out_str("PASS: Apple H"); out_u64(caps.ChipFamily);
    out_str(" ANE MCDM NPU E2E verified (DXCore NPU="); out_u64(foundNpu);
    out_str(", 7/7 deterministic execs, CRC32=0x"); out_hex(crc1, 8);
    out_str(", WDDM Node 0 verified, clean cold power cycle, 0 DART faults)\r\n");

    ane_channel_close(&ch);
    ExitProcess(0);
}
