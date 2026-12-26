/* SPDX-License-Identifier: MIT */
/* Keep the pinned DDI entrypoint unit intact. Its adapter GetCaps reports
 * TileBasedDeferredRenderer = FALSE, which causes Windows Direct2D on
 * D3D_FEATURE_LEVEL_11_1 to enable 16x Target-Independent Rasterization
 * (ForcedSampleCount = 4 / 16 into TIRCoverageMaskTexture normalized by 1/16).
 * Apple AGX is a TBDR GPU with max 4x MSAA and no mixed-sample RTV TIR, so
 * 16x TIR produces 1-bit coverage (1/16 = 6.25% opacity) on stroked vector
 * icons, rounded-rectangle borders, and drop shadow masks. Reporting
 * TileBasedDeferredRenderer = TRUE reflects the AGX hardware and directs
 * Direct2D onto its TBDR analytic-AA path instead of TIR. */

#include "triton.h"
#include "triton_log.h"
#include "npt_common.h"
#include "tritonBridge.h"
#include "tritonDxgi.h"
#include "tritonFirstDraw.h"
#include "tritonKif.h"
#include "tritonPresent.h"
#include "tritonVideo.h"

#pragma push_macro("__declspec")
#undef __declspec
#define __declspec(x) static
#define OpenAdapter10_2 tritonOpenAdapter10_2Vendor
#include "../vendor/triton/tritonDDI.c"
#undef OpenAdapter10_2
#pragma pop_macro("__declspec")

static HRESULT APIENTRY
tritonGetCapsAurora(D3D10DDI_HADAPTER hAdapter,
                    const D3D10_2DDIARG_GETCAPS *pArgs)
{
    HRESULT hr = tritonGetCaps(hAdapter, pArgs);
    if (SUCCEEDED(hr) && pArgs != NULL && pArgs->pData != NULL &&
        pArgs->Type == D3D11_1DDICAPS_ARCHITECTURE_INFO &&
        pArgs->DataSize >= sizeof(D3D11_1DDI_ARCHITECTURE_INFO_DATA)) {
        D3D11_1DDI_ARCHITECTURE_INFO_DATA *pCaps =
            (D3D11_1DDI_ARCHITECTURE_INFO_DATA *)pArgs->pData;
        pCaps->TileBasedDeferredRenderer = TRUE;
    }
    return hr;
}

static INIT_ONCE g_triton_dwm_perf_once = INIT_ONCE_STATIC_INIT;

typedef BOOL (WINAPI *PFN_TRITON_GetSystemCpuSetInformation)(
    PSYSTEM_CPU_SET_INFORMATION, ULONG, PULONG, HANDLE, ULONG);
typedef BOOL (WINAPI *PFN_TRITON_SetProcessDefaultCpuSets)(
    HANDLE, const ULONG *, ULONG);

static int
tritonWstrContainsCi(const WCHAR *haystack, const WCHAR *needle)
{
    size_t nlen;

    if (haystack == NULL || needle == NULL || needle[0] == L'\0')
        return 0;
    nlen = wcslen(needle);
    for (; *haystack != L'\0'; ++haystack) {
        size_t i = 0;
        while (i < nlen && haystack[i] != L'\0') {
            WCHAR a = haystack[i];
            WCHAR b = needle[i];
            if (a >= L'A' && a <= L'Z') a = (WCHAR)(a + (L'a' - L'A'));
            if (b >= L'A' && b <= L'Z') b = (WCHAR)(b + (L'a' - L'A'));
            if (a != b)
                break;
            ++i;
        }
        if (i == nlen)
            return 1;
    }
    return 0;
}

static HKEY
tritonOpenActiveDisplayClassKey(void)
{
    static const WCHAR kDisplayClassPath[] =
        L"SYSTEM\\CurrentControlSet\\Control\\Class\\"
        L"{4d36e968-e325-11ce-bfc1-08002be10318}";
    HKEY cls = NULL;
    HKEY fallback = NULL;
    DWORD idx;

    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kDisplayClassPath, 0,
                      KEY_ENUMERATE_SUB_KEYS | KEY_QUERY_VALUE,
                      &cls) != ERROR_SUCCESS) {
        return NULL;
    }

    for (idx = 0; idx < 64u; ++idx) {
        WCHAR subname[32];
        DWORD sublen = (DWORD)(sizeof(subname) / sizeof(subname[0]));
        HKEY sub = NULL;
        DWORD val = 0, type = 0, sz = sizeof(val);
        WCHAR match_id[128];
        DWORD msz;

        if (RegEnumKeyExW(cls, idx, subname, &sublen, NULL, NULL, NULL,
                          NULL) != ERROR_SUCCESS) {
            break;
        }
        if (sublen != 4u || subname[0] < L'0' || subname[0] > L'9')
            continue;
        if (RegOpenKeyExW(cls, subname, 0, KEY_QUERY_VALUE, &sub) != ERROR_SUCCESS)
            continue;

        if ((RegQueryValueExW(sub, L"AgxwFirstDrawUmd", NULL, &type,
                              (BYTE *)&val, &sz) == ERROR_SUCCESS &&
             type == REG_DWORD && sz == 4u && val != 0u) ||
            (sz = sizeof(val),
             RegQueryValueExW(sub, L"AgxwFirstDrawAll", NULL, &type,
                              (BYTE *)&val, &sz) == ERROR_SUCCESS &&
             type == REG_DWORD && sz == 4u && val != 0u) ||
            (sz = sizeof(val),
             RegQueryValueExW(sub, L"AgxwFirstDrawTest", NULL, &type,
                              (BYTE *)&val, &sz) == ERROR_SUCCESS &&
             type == REG_DWORD && sz == 4u && val != 0u)) {
            if (fallback != NULL)
                RegCloseKey(fallback);
            RegCloseKey(cls);
            return sub;
        }

        if (fallback == NULL) {
            memset(match_id, 0, sizeof(match_id));
            msz = sizeof(match_id);
            if (RegGetValueW(sub, NULL, L"MatchingDeviceId", RRF_RT_REG_SZ,
                             NULL, match_id, &msz) == ERROR_SUCCESS &&
                (tritonWstrContainsCi(match_id, L"acpi\\aura") ||
                 tritonWstrContainsCi(match_id, L"acpi\\ntas0024"))) {
                fallback = sub;
                continue;
            }
        }
        RegCloseKey(sub);
    }

    RegCloseKey(cls);
    return fallback;
}

static DWORD
tritonReadDwmPerfCoresSetting(void)
{
    WCHAR env_buf[32];
    DWORD env_len;
    HKEY key;
    DWORD val = 1u, type = 0, sz = sizeof(val);

    env_len = GetEnvironmentVariableW(
        L"AURORA_D3D11_DWM_PERF_CORES", env_buf,
        (DWORD)(sizeof(env_buf) / sizeof(env_buf[0])));
    if (env_len > 0u &&
        env_len < (DWORD)(sizeof(env_buf) / sizeof(env_buf[0]))) {
        WCHAR *end = NULL;
        unsigned long parsed = wcstoul(env_buf, &end, 0);
        if (end != env_buf)
            return (DWORD)parsed;
    }

    key = tritonOpenActiveDisplayClassKey();
    if (key == NULL)
        return 1u;
    if (RegQueryValueExW(key, L"AuroraD3D11DwmPerfCores", NULL, &type,
                         (BYTE *)&val, &sz) != ERROR_SUCCESS ||
        type != REG_DWORD || sz != 4u) {
        val = 1u;
    }
    RegCloseKey(key);
    return val;
}

/* On heterogeneous Apple Silicon SoCs, Windows' scheduler frequently places
 * dwm.exe's composition thread on lower-frequency efficiency cores, causing
 * 80 Hz VSync drops and multi-millisecond DWM render stalls under desktop drag
 * and 120 Hz fullscreen presentation. Inside dwm.exe only, pin to the highest
 * EfficiencyClass CPU sets (matching Gallium AuroraD3D11's apply_dwm_perf_cores).
 * Homogeneous machines are left untouched.
 * Switch: AURORA_D3D11_DWM_PERF_CORES / AuroraD3D11DwmPerfCores:
 *   0 = off, 1 = P-core affinity mask (default), 2 = default CPU sets. */
static BOOL CALLBACK
tritonApplyDwmPerfCoresOnce(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    WCHAR path[MAX_PATH];
    DWORD n, i, mode;
    const WCHAR *base;
    HMODULE k32;
    PFN_TRITON_GetSystemCpuSetInformation get_info;
    PFN_TRITON_SetProcessDefaultCpuSets set_default;
    ULONG len = 0u;
    uint8_t *buf;
    ULONG ids[256];
    unsigned total = 0u, count = 0u;
    BYTE best = 0u;
    DWORD_PTR mask = 0u;
    int pass;

    (void)once;
    (void)param;
    (void)ctx;

    n = GetModuleFileNameW(NULL, path,
                           (DWORD)(sizeof(path) / sizeof(path[0])));
    if (n == 0u || n >= (DWORD)(sizeof(path) / sizeof(path[0])))
        return TRUE;
    base = path;
    for (i = 0u; i < n; ++i) {
        if (path[i] == L'\\' || path[i] == L'/')
            base = &path[i + 1u];
    }
    if (_wcsicmp(base, L"dwm.exe") != 0)
        return TRUE;

    mode = tritonReadDwmPerfCoresSetting();
    if (mode == 0u) {
        tritonFdLog("dwm perf cores: off by switch");
        return TRUE;
    }

    k32 = GetModuleHandleW(L"kernel32.dll");
    get_info = k32 != NULL
        ? (PFN_TRITON_GetSystemCpuSetInformation)(void *)GetProcAddress(
              k32, "GetSystemCpuSetInformation")
        : NULL;
    set_default = k32 != NULL
        ? (PFN_TRITON_SetProcessDefaultCpuSets)(void *)GetProcAddress(
              k32, "SetProcessDefaultCpuSets")
        : NULL;
    if (get_info == NULL)
        return TRUE;

    get_info(NULL, 0u, &len, GetCurrentProcess(), 0u);
    if (len == 0u || len > 64u * 1024u)
        return TRUE;
    buf = (uint8_t *)malloc(len);
    if (buf == NULL)
        return TRUE;
    if (!get_info((PSYSTEM_CPU_SET_INFORMATION)buf, len, &len,
                  GetCurrentProcess(), 0u)) {
        free(buf);
        return TRUE;
    }

    for (pass = 0; pass < 2; ++pass) {
        ULONG off = 0u;
        while (off + sizeof(DWORD) * 2u <= len) {
            const SYSTEM_CPU_SET_INFORMATION *e =
                (const SYSTEM_CPU_SET_INFORMATION *)(buf + off);
            if (e->Size == 0u || off + e->Size > len)
                break;
            if (e->Type == CpuSetInformation) {
                if (pass == 0) {
                    total++;
                    if (e->CpuSet.EfficiencyClass > best)
                        best = e->CpuSet.EfficiencyClass;
                } else if (e->CpuSet.EfficiencyClass == best &&
                           count < (unsigned)(sizeof(ids) / sizeof(ids[0]))) {
                    ids[count++] = e->CpuSet.Id;
                    if (e->CpuSet.Group == 0u &&
                        e->CpuSet.LogicalProcessorIndex <
                            sizeof(DWORD_PTR) * 8u) {
                        mask |= ((DWORD_PTR)1u <<
                                 e->CpuSet.LogicalProcessorIndex);
                    }
                }
            }
            off += e->Size;
        }
    }
    free(buf);

    if (count == 0u || count >= total) {
        tritonFdLog("dwm perf cores: homogeneous (%u sets), unchanged", total);
        return TRUE;
    }
    if (mode == 2u) {
        BOOL ok = set_default != NULL &&
                  set_default(GetCurrentProcess(), ids, count);
        tritonFdLog("dwm perf cores: cpu sets %s, %u of %u (class %u)",
                    ok ? "applied" : "refused", count, total, (unsigned)best);
        return TRUE;
    }
    if (mask != 0u) {
        BOOL ok = SetProcessAffinityMask(GetCurrentProcess(), mask);
        tritonFdLog("dwm perf cores: affinity 0x%llx %s, %u of %u (class %u)",
                    (unsigned long long)mask, ok ? "applied" : "refused",
                    count, total, (unsigned)best);
    }
    return TRUE;
}

__declspec(dllexport)
HRESULT APIENTRY
OpenAdapter10_2(D3D10DDIARG_OPENADAPTER *pOpenData)
{
    HRESULT hr = tritonOpenAdapter10_2Vendor(pOpenData);
    if (SUCCEEDED(hr) && pOpenData != NULL &&
        pOpenData->pAdapterFuncs_2 != NULL) {
        InitOnceExecuteOnce(&g_triton_dwm_perf_once,
                            tritonApplyDwmPerfCoresOnce, NULL, NULL);
        pOpenData->pAdapterFuncs_2->pfnGetCaps = tritonGetCapsAurora;
    }
    return hr;
}
