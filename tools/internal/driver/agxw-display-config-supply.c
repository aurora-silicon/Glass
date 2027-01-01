/* SPDX-License-Identifier: MIT */
/*
 * Bounded supplied-path SetDisplayConfig probe for ARM64 WDDM bring-up.
 *
 * This is intentionally a diagnostic, not a topology policy daemon.  It
 * discovers the Aurora adapter through the KMD's private identity query and
 * asks CCD to validate/apply one internal-panel path.  The first attempt lets
 * CCD choose the modes; the second carries the J414s boot-panel timing so a
 * failure can be localized on either side of mode synthesis.
 */
#include <windows.h>
#include <d3dkmthk.h>

#include "agxw_contract.h"

#define AGXW_NATIVE_WIDTH 3024u
#define AGXW_NATIVE_HEIGHT 1964u
#define AGXW_NATIVE_HTOTAL 3104u
#define AGXW_NATIVE_VTOTAL 1988u
#define AGXW_NATIVE_PIXEL_RATE UINT64_C(370240000)
#define AGXW_NATIVE_HSYNC_NUMERATOR UINT64_C(11570000)
#define AGXW_NATIVE_HSYNC_DENOMINATOR 97u
#define AGXW_NATIVE_VSYNC_NUMERATOR UINT64_C(2892500)
#define AGXW_NATIVE_VSYNC_DENOMINATOR 48209u
#ifndef AGXW_FORCED_ADAPTER_LUID_LOW
#define AGXW_FORCED_ADAPTER_LUID_LOW 0u
#endif
#ifndef AGXW_FORCED_ADAPTER_LUID_HIGH
#define AGXW_FORCED_ADAPTER_LUID_HIGH 0
#endif

#ifndef AGXW_DISPLAY_CONFIG_OUTPUT_PATH
#if defined(AGXW_VALIDATE_ONLY)
#define AGXW_DISPLAY_CONFIG_OUTPUT_PATH \
    "C:\\NTASI\\agxw-display-config-validate.txt"
#elif defined(AGXW_APPLY_INTERNAL_ONLY)
#define AGXW_DISPLAY_CONFIG_OUTPUT_PATH \
    "C:\\NTASI\\agxw-display-config-apply-internal.txt"
#else
#define AGXW_DISPLAY_CONFIG_OUTPUT_PATH \
    "C:\\NTASI\\agxw-display-config-supply.txt"
#endif
#endif

static HANDLE output_file = INVALID_HANDLE_VALUE;

static LONG last_ntstatus(void)
{
    typedef LONG(WINAPI * rtl_get_last_ntstatus_fn)(void);
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    rtl_get_last_ntstatus_fn get_status;

    if (ntdll == NULL)
        return 0;
    get_status = (rtl_get_last_ntstatus_fn)(ULONG_PTR)GetProcAddress(
        ntdll, "RtlGetLastNtStatus");
    return get_status != NULL ? get_status() : 0;
}

static void out(const char *text)
{
    DWORD written;
    HANDLE console = GetStdHandle(STD_OUTPUT_HANDLE);

    if (console != NULL && console != INVALID_HANDLE_VALUE)
        (void)WriteFile(console, text, lstrlenA(text), &written, NULL);
    if (output_file != INVALID_HANDLE_VALUE)
        (void)WriteFile(output_file, text, lstrlenA(text), &written, NULL);
}

static BOOL identity_is_ours(const struct agxw_adapter_identity *identity)
{
    return identity != NULL &&
           identity->magic == AGXW_ADAPTER_IDENTITY_MAGIC &&
           identity->version == AGXW_ADAPTER_IDENTITY_VERSION &&
           identity->struct_size == sizeof(*identity) &&
           identity->contract_version == AGXW_CONTRACT_VERSION &&
           (identity->params_blob_size == AGXW_PARAMS_GLOBAL_SIZE ||
            identity->params_blob_size == AGXW_PARAMS_GLOBAL_G17_SIZE) &&
           identity->submit_private_max_version >= AGXW_SUBMIT_PRIVATE_VERSION_V3;
}

static LONG supplied_call(DISPLAYCONFIG_PATH_INFO *path,
                          UINT32 mode_count,
                          DISPLAYCONFIG_MODE_INFO *modes,
                          UINT32 operation,
                          const char *label)
{
    const UINT32 flags = operation | SDC_USE_SUPPLIED_DISPLAY_CONFIG |
                         SDC_ALLOW_CHANGES;
    LONG result = SetDisplayConfig(1u, path, mode_count, modes, flags);
    LONG ntstatus = last_ntstatus();
    char line[192];

    wsprintfA(line,
              "%s flags=0x%08lx modes=%lu rc=%ld ntstatus=0x%08lx\r\n",
              label, flags, mode_count, result, (ULONG)ntstatus);
    out(line);
    return result;
}

static void query_names(const LUID *adapter_luid)
{
    DISPLAYCONFIG_SOURCE_DEVICE_NAME source;
    DISPLAYCONFIG_TARGET_DEVICE_NAME target;
    DISPLAYCONFIG_ADAPTER_NAME adapter;
    LONG source_result;
    LONG target_result;
    LONG adapter_result;
    char line[512];

    ZeroMemory(&source, sizeof(source));
    source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
    source.header.size = sizeof(source);
    source.header.adapterId = *adapter_luid;
    source.header.id = 0u;
    source_result = DisplayConfigGetDeviceInfo(&source.header);

    ZeroMemory(&target, sizeof(target));
    target.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    target.header.size = sizeof(target);
    target.header.adapterId = *adapter_luid;
    target.header.id = 0u;
    target_result = DisplayConfigGetDeviceInfo(&target.header);

    ZeroMemory(&adapter, sizeof(adapter));
    adapter.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME;
    adapter.header.size = sizeof(adapter);
    adapter.header.adapterId = *adapter_luid;
    adapter_result = DisplayConfigGetDeviceInfo(&adapter.header);

    wsprintfA(line,
              "NAMES source_rc=%ld source=%ls target_rc=%ld available=%lu "
              "tech=%u monitor=%ls path=%ls adapter_rc=%ld path=%ls\r\n",
              source_result,
              source_result == ERROR_SUCCESS ? source.viewGdiDeviceName : L"",
              target_result,
              target_result == ERROR_SUCCESS ? target.flags.friendlyNameFromEdid : 0ul,
              target_result == ERROR_SUCCESS ? (UINT)target.outputTechnology : 0u,
              target_result == ERROR_SUCCESS ? target.monitorFriendlyDeviceName : L"",
              target_result == ERROR_SUCCESS ? target.monitorDevicePath : L"",
              adapter_result,
              adapter_result == ERROR_SUCCESS ? adapter.adapterDevicePath : L"");
    out(line);
}

int main(void)
{
    D3DKMT_ENUMADAPTERS2 enumeration = {0};
    D3DKMT_ADAPTERINFO *adapters = NULL;
    LUID adapter_luid = {0};
    DISPLAYCONFIG_PATH_INFO path;
    DISPLAYCONFIG_MODE_INFO modes[2];
    UINT32 paths = 0;
    UINT32 mode_count = 0;
    NTSTATUS status;
    LONG validate_auto = ERROR_CALL_NOT_IMPLEMENTED;
    LONG apply_internal = ERROR_CALL_NOT_IMPLEMENTED;
    LONG apply_auto = ERROR_CALL_NOT_IMPLEMENTED;
    LONG validate_exact = ERROR_CALL_NOT_IMPLEMENTED;
    LONG apply_exact = ERROR_CALL_NOT_IMPLEMENTED;
    LONG query_status;
    char line[256];
    UINT32 i;
    UINT exit_code = ERROR_NOT_FOUND;

    output_file = CreateFileA(AGXW_DISPLAY_CONFIG_OUTPUT_PATH,
                              GENERIC_WRITE, FILE_SHARE_READ, NULL,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);

    status = D3DKMTEnumAdapters2(&enumeration);
    if (status < 0 || enumeration.NumAdapters == 0u) {
        wsprintfA(line, "ENUM_COUNT status=0x%08lx count=%lu\r\n",
                  (ULONG)status, enumeration.NumAdapters);
        out(line);
        goto done;
    }
    adapters = (D3DKMT_ADAPTERINFO *)HeapAlloc(
        GetProcessHeap(), HEAP_ZERO_MEMORY,
        (SIZE_T)enumeration.NumAdapters * sizeof(*adapters));
    if (adapters == NULL) {
        out("ENUM_ALLOC rc=8\r\n");
        exit_code = ERROR_NOT_ENOUGH_MEMORY;
        goto done;
    }
    enumeration.pAdapters = adapters;
    status = D3DKMTEnumAdapters2(&enumeration);
    if (status < 0) {
        wsprintfA(line, "ENUM_FILL status=0x%08lx\r\n", (ULONG)status);
        out(line);
        goto done;
    }
    for (i = 0u; i < enumeration.NumAdapters; ++i) {
        struct agxw_adapter_identity identity = {0};
        D3DKMT_QUERYADAPTERINFO query = {0};

        query.hAdapter = adapters[i].hAdapter;
        query.Type = KMTQAITYPE_UMDRIVERPRIVATE;
        query.pPrivateDriverData = &identity;
        query.PrivateDriverDataSize = sizeof(identity);
        status = D3DKMTQueryAdapterInfo(&query);
        if (status >= 0 && identity_is_ours(&identity)) {
            if (adapter_luid.HighPart != 0 || adapter_luid.LowPart != 0) {
                out("IDENTITY rc=87 reason=multiple\r\n");
                exit_code = ERROR_INVALID_PARAMETER;
                goto done;
            }
            adapter_luid = adapters[i].AdapterLuid;
        }
    }
    if (adapter_luid.HighPart == 0 && adapter_luid.LowPart == 0) {
#if AGXW_FORCED_ADAPTER_LUID_LOW != 0u || \
    AGXW_FORCED_ADAPTER_LUID_HIGH != 0
        /* One-boot recovery diagnostic only. The launcher is fixed-command,
         * and the value is compiled from the same boot's read-only KMD
         * identity probe when console policy hides UMDRIVERPRIVATE. */
        adapter_luid.HighPart = AGXW_FORCED_ADAPTER_LUID_HIGH;
        adapter_luid.LowPart = AGXW_FORCED_ADAPTER_LUID_LOW;
        out("IDENTITY reason=forced_current_boot\r\n");
#else
        out("IDENTITY rc=1168 reason=not_found\r\n");
        goto done;
#endif
    }
    wsprintfA(line, "IDENTITY luid=%08lx:%08lx\r\n",
              (ULONG)adapter_luid.HighPart, adapter_luid.LowPart);
    out(line);
#if !defined(AGXW_SKIP_NAMES)
    query_names(&adapter_luid);
#endif

    /* Exercise the same CCD topology request used by DisplaySwitch /internal
     * before constructing a private supplied path.  This is the canonical
     * one-internal-panel request and lets CCD choose every path and mode
     * field from the driver's VidPN callbacks. */
#if !defined(AGXW_VALIDATE_ONLY)
    apply_internal = SetDisplayConfig(
        0u, NULL, 0u, NULL,
        SDC_APPLY | SDC_TOPOLOGY_INTERNAL);
    wsprintfA(line,
              "APPLY_INTERNAL flags=0x%08lx rc=%ld ntstatus=0x%08lx\r\n",
              (ULONG)(SDC_APPLY | SDC_TOPOLOGY_INTERNAL),
              apply_internal, (ULONG)last_ntstatus());
    out(line);
#if defined(AGXW_APPLY_INTERNAL_ONLY)
    exit_code = (UINT)apply_internal;
    goto done;
#endif
#endif

    ZeroMemory(&path, sizeof(path));
    path.sourceInfo.adapterId = adapter_luid;
    path.sourceInfo.id = 0u;
    path.sourceInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
    path.targetInfo.adapterId = adapter_luid;
    path.targetInfo.id = 0u;
    path.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
    path.targetInfo.outputTechnology = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL;
    path.targetInfo.rotation = DISPLAYCONFIG_ROTATION_IDENTITY;
    path.targetInfo.scaling = DISPLAYCONFIG_SCALING_PREFERRED;
    path.targetInfo.refreshRate.Numerator =
        (UINT32)AGXW_NATIVE_VSYNC_NUMERATOR;
    path.targetInfo.refreshRate.Denominator =
        AGXW_NATIVE_VSYNC_DENOMINATOR;
    path.targetInfo.scanLineOrdering =
        DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
    path.targetInfo.targetAvailable = TRUE;
    path.flags = DISPLAYCONFIG_PATH_ACTIVE;

    validate_auto = supplied_call(&path, 0u, NULL, SDC_VALIDATE,
                                  "VALIDATE_AUTO");
#if !defined(AGXW_VALIDATE_ONLY)
    apply_auto = supplied_call(&path, 0u, NULL, SDC_APPLY,
                               "APPLY_AUTO");
#endif

    ZeroMemory(modes, sizeof(modes));
    modes[0].infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
    modes[0].id = 0u;
    modes[0].adapterId = adapter_luid;
    modes[0].sourceMode.width = AGXW_NATIVE_WIDTH;
    modes[0].sourceMode.height = AGXW_NATIVE_HEIGHT;
    modes[0].sourceMode.pixelFormat = DISPLAYCONFIG_PIXELFORMAT_32BPP;
    modes[0].sourceMode.position.x = 0;
    modes[0].sourceMode.position.y = 0;

    modes[1].infoType = DISPLAYCONFIG_MODE_INFO_TYPE_TARGET;
    modes[1].id = 0u;
    modes[1].adapterId = adapter_luid;
    modes[1].targetMode.targetVideoSignalInfo.pixelRate =
        AGXW_NATIVE_PIXEL_RATE;
    modes[1].targetMode.targetVideoSignalInfo.hSyncFreq.Numerator =
        AGXW_NATIVE_HSYNC_NUMERATOR;
    modes[1].targetMode.targetVideoSignalInfo.hSyncFreq.Denominator =
        AGXW_NATIVE_HSYNC_DENOMINATOR;
    modes[1].targetMode.targetVideoSignalInfo.vSyncFreq.Numerator =
        AGXW_NATIVE_VSYNC_NUMERATOR;
    modes[1].targetMode.targetVideoSignalInfo.vSyncFreq.Denominator =
        AGXW_NATIVE_VSYNC_DENOMINATOR;
    modes[1].targetMode.targetVideoSignalInfo.activeSize.cx =
        AGXW_NATIVE_WIDTH;
    modes[1].targetMode.targetVideoSignalInfo.activeSize.cy =
        AGXW_NATIVE_HEIGHT;
    modes[1].targetMode.targetVideoSignalInfo.totalSize.cx =
        AGXW_NATIVE_HTOTAL;
    modes[1].targetMode.targetVideoSignalInfo.totalSize.cy =
        AGXW_NATIVE_VTOTAL;
    modes[1].targetMode.targetVideoSignalInfo.videoStandard =
        D3DKMDT_VSS_OTHER;
    modes[1].targetMode.targetVideoSignalInfo.scanLineOrdering =
        DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
    path.sourceInfo.modeInfoIdx = 0u;
    path.targetInfo.modeInfoIdx = 1u;

    validate_exact = supplied_call(&path, 2u, modes, SDC_VALIDATE,
                                   "VALIDATE_EXACT");
#if !defined(AGXW_VALIDATE_ONLY)
    apply_exact = supplied_call(&path, 2u, modes, SDC_APPLY,
                                "APPLY_EXACT");
#endif

    query_status = GetDisplayConfigBufferSizes(QDC_ALL_PATHS,
                                               &paths, &mode_count);
    wsprintfA(line, "ALL_PATHS rc=%ld paths=%lu modes=%lu\r\n",
              query_status, paths, mode_count);
    out(line);
#if defined(AGXW_VALIDATE_ONLY)
    if (validate_auto == ERROR_SUCCESS || validate_exact == ERROR_SUCCESS)
        exit_code = ERROR_SUCCESS;
    else if (validate_exact != ERROR_CALL_NOT_IMPLEMENTED)
        exit_code = (UINT)validate_exact;
    else
        exit_code = (UINT)validate_auto;
#else
    if (apply_internal == ERROR_SUCCESS || apply_auto == ERROR_SUCCESS ||
        apply_exact == ERROR_SUCCESS)
        exit_code = ERROR_SUCCESS;
    else if (validate_exact != ERROR_SUCCESS)
        exit_code = (UINT)validate_exact;
    else
        exit_code = (UINT)apply_exact;
#endif

done:
    if (adapters != NULL)
        (void)HeapFree(GetProcessHeap(), 0, adapters);
    if (output_file != INVALID_HANDLE_VALUE) {
        (void)FlushFileBuffers(output_file);
        (void)CloseHandle(output_file);
    }
    ExitProcess(exit_code);
}

#if defined(AGXW_STANDALONE_NO_CRT)
void mainCRTStartup(void)
{
    (void)main();
    ExitProcess(ERROR_GEN_FAILURE);
}
#endif
