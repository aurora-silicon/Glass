/* SPDX-License-Identifier: MIT */
/*
 * aurora-ensure-root-devnode.exe
 *
 * Idempotent Windows ARM64 zero-CRT SetupAPI root-device creator & driver
 * binder (generalized from drivers/AppleUsb4Net/install-usb4net.c).
 *
 * Usage:
 *   aurora-ensure-root-devnode.exe <ROOT\HardwareId> <InfPath> [Description]
 *
 * Behavior:
 *   1. Validates the command line (failing closed without truncation if it
 *      exceeds the fixed 2047-WCHAR buffer), the ROOT\<id> prefix, and that
 *      <InfPath> resolves to an existing regular file (not a directory).
 *   2. Enumerates all existing ROOT\* devnodes (both present and phantom) via
 *      SetupDiGetClassDevsW(NULL, L"ROOT", NULL, DIGCF_ALLCLASSES) and inspects
 *      SPDRP_HARDWAREID + SPDRP_COMPATIBLEIDS (REG_MULTI_SZ) case-insensitively.
 *      Property buffers grow dynamically on ERROR_INSUFFICIENT_BUFFER (capped
 *      at 1 MiB). Any failure in SetupDiGetClassDevsW, SetupDiEnumDeviceInfo
 *      (other than ERROR_NO_MORE_ITEMS), or unexpected property query error
 *      (other than absent optional property ERROR_INVALID_DATA /
 *      ERROR_NOT_FOUND) fails closed with a non-zero exit code so duplicate
 *      ROOT\* devnodes are never created.
 *   3. Only if enumeration succeeds and NO existing ROOT\* devnode claims
 *      <ROOT\HardwareId>, resolves the target INF's Class + ClassGuid via
 *      SetupDiGetINFClassW, creates one root devnode, stamps SPDRP_HARDWAREID,
 *      and registers it via DIF_REGISTERDEVICE.
 *   4. Binds/updates the driver package on <ROOT\HardwareId> via
 *      UpdateDriverForPlugAndPlayDevicesW(..., INSTALLFLAG_FORCE, ...).
 *   5. Rollback on bind failure: if step 3 created and registered a new
 *      devnode during this invocation and step 4 subsequently fails, the newly
 *      created devnode is rolled back via
 *      SetupDiCallClassInstaller(DIF_REMOVE, devInfo, &devData) (logging any
 *      rollback failure as well) before returning a non-zero exit code. A
 *      pre-existing devnode found in step 2 is never removed on bind failure.
 */

#include <stddef.h>
#include <stdint.h>

/* =========================================================================
 * Portable pure helpers & state machines
 * (compiled & ASan/UBSan-tested on macOS host + Windows ARM64)
 * ========================================================================= */

#define ROOT_DEVNODE_PROP_BUF_INITIAL_BYTES 2048u
#define ROOT_DEVNODE_PROP_BUF_MAX_BYTES     (1024u * 1024u) /* 1 MiB fail-closed cap */
#define ROOT_DEVNODE_PROP_MAX_RETRIES       8u

/* Portable Win32 error / attribute constants verified via _Static_assert on Win32 */
#define ROOT_DEVNODE_ERR_SUCCESS              0u
#define ROOT_DEVNODE_ERR_NOT_ENOUGH_MEMORY    8u
#define ROOT_DEVNODE_ERR_INVALID_DATA         13u
#define ROOT_DEVNODE_ERR_INSUFFICIENT_BUFFER  122u
#define ROOT_DEVNODE_ERR_NO_MORE_ITEMS        259u
#define ROOT_DEVNODE_ERR_NOT_FOUND            1168u

#define ROOT_DEVNODE_INVALID_FILE_ATTRIBUTES  0xFFFFFFFFu
#define ROOT_DEVNODE_FILE_ATTRIBUTE_DIRECTORY 0x00000010u

#define ROOT_DEVNODE_PROP_HARDWAREID          0u
#define ROOT_DEVNODE_PROP_COMPATIBLEIDS       1u

static void RootDevnodeZeroBytes(void *ptr, size_t n)
{
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    size_t i;
    if (!p)
        return;
    for (i = 0; i < n; i++)
        p[i] = 0;
}

static size_t RootDevnodeBoundedStrLenA(const char *s, size_t maxLen)
{
    size_t n = 0;
    if (!s)
        return 0;
    while (n < maxLen && s[n] != '\0')
        n++;
    return n;
}

/*
 * Finalizes a pre-zeroed output buffer after ntdll!_vsnprintf(buf, bufCap - 1, ...).
 * Always NUL-terminates buf[bufCap - 1] and computes a bounded length so neither
 * truncation nor formatting errors (vsnprintfRet < 0) can emit uninitialized stack bytes.
 */
static size_t RootDevnodeFinalizeFormattedBuf(char *buf, size_t bufCap, int vsnprintfRet)
{
    if (!buf || bufCap == 0)
        return 0;
    buf[bufCap - 1] = '\0';
    if (vsnprintfRet < 0 || (size_t)vsnprintfRet >= bufCap)
        return RootDevnodeBoundedStrLenA(buf, bufCap - 1);
    buf[vsnprintfRet] = '\0';
    return RootDevnodeBoundedStrLenA(buf, (size_t)vsnprintfRet);
}

static uint16_t RootDevnodeAsciiLowerU16(uint16_t ch)
{
    if (ch >= (uint16_t)'A' && ch <= (uint16_t)'Z')
        return (uint16_t)(ch + ((uint16_t)'a' - (uint16_t)'A'));
    return ch;
}

static size_t RootDevnodeStrLenW(const uint16_t *s)
{
    size_t n = 0;
    if (!s)
        return 0;
    while (s[n] != 0)
        n++;
    return n;
}

static int RootDevnodeAsciiCaseEqualW(const uint16_t *a, const uint16_t *b)
{
    size_t i = 0;
    if (!a || !b)
        return 0;
    while (a[i] != 0 && b[i] != 0) {
        if (RootDevnodeAsciiLowerU16(a[i]) != RootDevnodeAsciiLowerU16(b[i]))
            return 0;
        i++;
    }
    return a[i] == 0 && b[i] == 0;
}

static int RootDevnodeHasRootPrefixW(const uint16_t *hwid)
{
    static const char prefix[] = "root\\";
    size_t i;
    if (!hwid)
        return 0;
    for (i = 0; i < 5; i++) {
        if (RootDevnodeAsciiLowerU16(hwid[i]) != (uint16_t)prefix[i])
            return 0;
    }
    return hwid[5] != 0;
}

static int RootDevnodeMultiSzContainsHwId(const uint16_t *buf,
                                          size_t wcharCount,
                                          const uint16_t *targetHwId)
{
    size_t targetLen = RootDevnodeStrLenW(targetHwId);
    size_t pos = 0;

    if (!buf || wcharCount == 0 || targetLen == 0)
        return 0;

    while (pos < wcharCount && buf[pos] != 0) {
        size_t start = pos;
        size_t entryLen;
        while (pos < wcharCount && buf[pos] != 0)
            pos++;
        entryLen = pos - start;
        if (entryLen == targetLen) {
            size_t k;
            int eq = 1;
            for (k = 0; k < targetLen; k++) {
                if (RootDevnodeAsciiLowerU16(buf[start + k]) !=
                    RootDevnodeAsciiLowerU16(targetHwId[k])) {
                    eq = 0;
                    break;
                }
            }
            if (eq)
                return 1;
        }
        if (pos < wcharCount && buf[pos] == 0)
            pos++;
    }
    return 0;
}

static int RootDevnodeBuildMultiSz(const uint16_t *hwid,
                                   uint16_t *out,
                                   size_t outCapWchars,
                                   size_t *outBytes)
{
    size_t len;
    size_t i;

    if (!hwid || !out || !outBytes || !RootDevnodeHasRootPrefixW(hwid))
        return 0;
    len = RootDevnodeStrLenW(hwid);
    if (outCapWchars < 2 || len > outCapWchars - 2 ||
        len > (SIZE_MAX / sizeof(uint16_t)) - 2)
        return 0;

    for (i = 0; i < len; i++)
        out[i] = hwid[i];
    out[len] = 0;
    out[len + 1] = 0;
    *outBytes = (len + 2) * sizeof(uint16_t);
    return 1;
}

static int RootDevnodeIsValidInfAttributes(uint32_t attrs)
{
    if (attrs == ROOT_DEVNODE_INVALID_FILE_ATTRIBUTES)
        return 0;
    if ((attrs & ROOT_DEVNODE_FILE_ATTRIBUTE_DIRECTORY) != 0)
        return 0;
    return 1;
}

static int RootDevnodeCopyCommandLineW(const uint16_t *src,
                                       uint16_t *dst,
                                       size_t dstCapWchars)
{
    size_t i = 0;

    if (!src || !dst || dstCapWchars == 0)
        return 0;

    while (src[i] != 0) {
        if (i + 1 >= dstCapWchars) {
            dst[0] = 0;
            return 0;
        }
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
    return 1;
}

static int RootDevnodeSplitCommandLineW(uint16_t *cmdLine,
                                        uint16_t **argv,
                                        int maxArgs)
{
    int argc = 0;
    uint16_t *p = cmdLine;

    if (!p || !argv || maxArgs <= 0)
        return 0;

    while (*p != 0 && argc < maxArgs) {
        while (*p == (uint16_t)' ' || *p == (uint16_t)'\t')
            p++;
        if (*p == 0)
            break;
        if (*p == (uint16_t)'"') {
            p++;
            argv[argc++] = p;
            while (*p != 0 && *p != (uint16_t)'"')
                p++;
            if (*p == (uint16_t)'"')
                *p++ = 0;
        } else {
            argv[argc++] = p;
            while (*p != 0 && *p != (uint16_t)' ' && *p != (uint16_t)'\t')
                p++;
            if (*p != 0)
                *p++ = 0;
        }
    }
    return argc;
}

typedef struct RootDevnodeEnumOps {
    void *ctx;
    void *(*open_list)(void *ctx, uint32_t *outErr);
    void (*close_list)(void *ctx, void *listHandle);
    int (*enum_device)(void *ctx, void *listHandle, uint32_t index, uint32_t *outErr);
    int (*query_prop)(void *ctx,
                      void *listHandle,
                      uint32_t propKind,
                      uint8_t *buf,
                      uint32_t bufBytes,
                      uint32_t *outReqBytes,
                      uint32_t *outErr);
    void *(*heap_alloc)(void *ctx, size_t bytes);
    void *(*heap_realloc)(void *ctx, void *ptr, size_t bytes);
    void (*heap_free)(void *ctx, void *ptr);
} RootDevnodeEnumOps;

/*
 * Returns:
 *   1  if an existing ROOT\* devnode claims targetHwId
 *   0  if enumeration completed cleanly and no matching devnode exists
 *  -1  on any enumeration, property-query, allocation, or cap error (fail closed)
 */
static int RootDevnodeExistsWithOps(const RootDevnodeEnumOps *ops,
                                    const uint16_t *targetHwId,
                                    uint32_t *outErr,
                                    const char **outStage)
{
    void *listHandle;
    uint8_t *propBuf;
    size_t propCap = ROOT_DEVNODE_PROP_BUF_INITIAL_BYTES;
    uint32_t index;
    uint32_t err = 0;
    int result = -1;

    if (outErr)
        *outErr = 0;
    if (outStage)
        *outStage = NULL;

    if (!ops || !targetHwId ||
        !ops->open_list || !ops->close_list || !ops->enum_device ||
        !ops->query_prop || !ops->heap_alloc || !ops->heap_realloc || !ops->heap_free) {
        if (outStage)
            *outStage = "invalid_enum_ops";
        return -1;
    }

    listHandle = ops->open_list(ops->ctx, &err);
    if (!listHandle) {
        if (outErr)
            *outErr = err;
        if (outStage)
            *outStage = "SetupDiGetClassDevsW";
        return -1;
    }

    propBuf = (uint8_t *)ops->heap_alloc(ops->ctx, propCap);
    if (!propBuf) {
        ops->close_list(ops->ctx, listHandle);
        if (outErr)
            *outErr = ROOT_DEVNODE_ERR_NOT_ENOUGH_MEMORY;
        if (outStage)
            *outStage = "HeapAlloc";
        return -1;
    }

    for (index = 0; ; index++) {
        static const uint32_t props[2] = {
            ROOT_DEVNODE_PROP_HARDWAREID,
            ROOT_DEVNODE_PROP_COMPATIBLEIDS
        };
        uint32_t enumErr = 0;
        size_t pi;

        if (!ops->enum_device(ops->ctx, listHandle, index, &enumErr)) {
            if (enumErr == ROOT_DEVNODE_ERR_NO_MORE_ITEMS) {
                result = 0;
            } else {
                if (outErr)
                    *outErr = enumErr;
                if (outStage)
                    *outStage = "SetupDiEnumDeviceInfo";
                result = -1;
            }
            goto cleanup;
        }

        for (pi = 0; pi < 2; pi++) {
            uint32_t attempt;
            int propDone = 0;

            for (attempt = 0; attempt < ROOT_DEVNODE_PROP_MAX_RETRIES; attempt++) {
                uint32_t reqBytes = 0;
                uint32_t propErr = 0;

                RootDevnodeZeroBytes(propBuf, propCap);
                if (ops->query_prop(ops->ctx,
                                    listHandle,
                                    props[pi],
                                    propBuf,
                                    (uint32_t)propCap,
                                    &reqBytes,
                                    &propErr)) {
                    size_t validBytes = ((size_t)reqBytes <= propCap)
                        ? (size_t)reqBytes
                        : propCap;
                    size_t wchars = validBytes / sizeof(uint16_t);
                    if (RootDevnodeMultiSzContainsHwId(
                            (const uint16_t *)propBuf,
                            wchars,
                            targetHwId)) {
                        result = 1;
                        goto cleanup;
                    }
                    propDone = 1;
                    break;
                }

                /* Absent optional property (e.g. SPDRP_COMPATIBLEIDS not set) */
                if (propErr == ROOT_DEVNODE_ERR_INVALID_DATA ||
                    propErr == ROOT_DEVNODE_ERR_NOT_FOUND) {
                    propDone = 1;
                    break;
                }

                if (propErr == ROOT_DEVNODE_ERR_INSUFFICIENT_BUFFER) {
                    size_t nextCap;
                    uint8_t *grown;

                    if ((size_t)reqBytes > propCap) {
                        nextCap = (size_t)reqBytes;
                    } else if (propCap < ROOT_DEVNODE_PROP_BUF_MAX_BYTES) {
                        nextCap = (propCap <= (ROOT_DEVNODE_PROP_BUF_MAX_BYTES / 2u))
                            ? (propCap * 2u)
                            : ROOT_DEVNODE_PROP_BUF_MAX_BYTES;
                    } else {
                        nextCap = ROOT_DEVNODE_PROP_BUF_MAX_BYTES + 1u;
                    }

                    if ((nextCap & 1u) != 0 && nextCap < ROOT_DEVNODE_PROP_BUF_MAX_BYTES)
                        nextCap += 1u;

                    if (nextCap == 0 || nextCap > ROOT_DEVNODE_PROP_BUF_MAX_BYTES) {
                        if (outErr)
                            *outErr = ROOT_DEVNODE_ERR_INSUFFICIENT_BUFFER;
                        if (outStage)
                            *outStage = "SetupDiGetDeviceRegistryPropertyW(cap)";
                        result = -1;
                        goto cleanup;
                    }

                    grown = (uint8_t *)ops->heap_realloc(ops->ctx, propBuf, nextCap);
                    if (!grown) {
                        if (outErr)
                            *outErr = ROOT_DEVNODE_ERR_NOT_ENOUGH_MEMORY;
                        if (outStage)
                            *outStage = "HeapReAlloc";
                        result = -1;
                        goto cleanup;
                    }
                    propBuf = grown;
                    propCap = nextCap;
                    continue;
                }

                if (outErr)
                    *outErr = propErr;
                if (outStage)
                    *outStage = "SetupDiGetDeviceRegistryPropertyW";
                result = -1;
                goto cleanup;
            }

            if (!propDone) {
                if (outErr)
                    *outErr = ROOT_DEVNODE_ERR_INSUFFICIENT_BUFFER;
                if (outStage)
                    *outStage = "SetupDiGetDeviceRegistryPropertyW(retries)";
                result = -1;
                goto cleanup;
            }
        }

        if (index == UINT32_MAX) {
            if (outErr)
                *outErr = ROOT_DEVNODE_ERR_INVALID_DATA;
            if (outStage)
                *outStage = "SetupDiEnumDeviceInfo(overflow)";
            result = -1;
            goto cleanup;
        }
    }

cleanup:
    ops->heap_free(ops->ctx, propBuf);
    ops->close_list(ops->ctx, listHandle);
    return result;
}

typedef struct RootDevnodeEnsureOps {
    void *ctx;
    int (*exists)(void *ctx, uint32_t *outErr, const char **outStage);
    void *(*create_and_register)(void *ctx, uint32_t *outErr, const char **outStage);
    int (*bind_driver)(void *ctx, int *outReboot, uint32_t *outErr);
    int (*rollback_remove)(void *ctx, void *createdHandle, uint32_t *outErr);
    void (*destroy_created)(void *ctx, void *createdHandle);
} RootDevnodeEnsureOps;

typedef struct RootDevnodeEnsureResult {
    int exitCode;
    int existedBefore;
    int createdNew;
    int bindSucceeded;
    int rollbackAttempted;
    int rollbackSucceeded;
    int rebootRequired;
    uint32_t primaryErr;
    uint32_t rollbackErr;
    const char *failedStage;
} RootDevnodeEnsureResult;

static void RootDevnodeEnsureWithOps(const RootDevnodeEnsureOps *ops,
                                     RootDevnodeEnsureResult *res)
{
    int exists;
    void *createdHandle = NULL;
    uint32_t err = 0;
    const char *stage = NULL;
    int reboot = 0;

    if (!res)
        return;
    RootDevnodeZeroBytes(res, sizeof(*res));
    res->exitCode = 1;

    if (!ops || !ops->exists || !ops->create_and_register ||
        !ops->bind_driver || !ops->rollback_remove || !ops->destroy_created) {
        res->failedStage = "invalid_ensure_ops";
        return;
    }

    exists = ops->exists(ops->ctx, &err, &stage);
    if (exists < 0) {
        res->primaryErr = err;
        res->failedStage = stage ? stage : "root_devnode_exists";
        return;
    }

    if (exists > 0) {
        res->existedBefore = 1;
    } else {
        createdHandle = ops->create_and_register(ops->ctx, &err, &stage);
        if (!createdHandle) {
            res->primaryErr = err;
            res->failedStage = stage ? stage : "create_and_register";
            return;
        }
        res->createdNew = 1;
    }

    if (!ops->bind_driver(ops->ctx, &reboot, &err)) {
        res->primaryErr = err;
        res->failedStage = "UpdateDriverForPlugAndPlayDevicesW";
        if (createdHandle) {
            uint32_t rbErr = 0;
            res->rollbackAttempted = 1;
            if (ops->rollback_remove(ops->ctx, createdHandle, &rbErr)) {
                res->rollbackSucceeded = 1;
            } else {
                res->rollbackErr = rbErr;
            }
            ops->destroy_created(ops->ctx, createdHandle);
        }
        return;
    }

    if (createdHandle)
        ops->destroy_created(ops->ctx, createdHandle);

    res->bindSucceeded = 1;
    res->rebootRequired = reboot ? 1 : 0;
    res->exitCode = 0;
}

#ifndef ROOT_DEVNODE_HOST_TEST

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setupapi.h>
#include <stdarg.h>

#ifndef INSTALLFLAG_FORCE
#define INSTALLFLAG_FORCE 0x00000001
#endif

_Static_assert(ROOT_DEVNODE_ERR_NOT_ENOUGH_MEMORY == ERROR_NOT_ENOUGH_MEMORY,
               "ERROR_NOT_ENOUGH_MEMORY mismatch");
_Static_assert(ROOT_DEVNODE_ERR_INVALID_DATA == ERROR_INVALID_DATA,
               "ERROR_INVALID_DATA mismatch");
_Static_assert(ROOT_DEVNODE_ERR_INSUFFICIENT_BUFFER == ERROR_INSUFFICIENT_BUFFER,
               "ERROR_INSUFFICIENT_BUFFER mismatch");
_Static_assert(ROOT_DEVNODE_ERR_NO_MORE_ITEMS == ERROR_NO_MORE_ITEMS,
               "ERROR_NO_MORE_ITEMS mismatch");
_Static_assert(ROOT_DEVNODE_ERR_NOT_FOUND == ERROR_NOT_FOUND,
               "ERROR_NOT_FOUND mismatch");
_Static_assert(ROOT_DEVNODE_INVALID_FILE_ATTRIBUTES == INVALID_FILE_ATTRIBUTES,
               "INVALID_FILE_ATTRIBUTES mismatch");
_Static_assert(ROOT_DEVNODE_FILE_ATTRIBUTE_DIRECTORY == FILE_ATTRIBUTE_DIRECTORY,
               "FILE_ATTRIBUTE_DIRECTORY mismatch");

extern int __cdecl _vsnprintf(char *buf, size_t count, const char *fmt, va_list ap);
extern BOOL WINAPI UpdateDriverForPlugAndPlayDevicesW(
    HWND hwndParent,
    LPCWSTR HardwareId,
    LPCWSTR FullInfPath,
    DWORD InstallFlags,
    PBOOL bRebootRequired);

static void print_fmt(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    int n;
    size_t outLen;
    DWORD written = 0;
    HANDLE hOut;

    RootDevnodeZeroBytes(buf, sizeof(buf));
    va_start(ap, fmt);
    n = _vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);

    outLen = RootDevnodeFinalizeFormattedBuf(buf, sizeof(buf), n);
    if (outLen == 0)
        return;

    hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hOut != NULL && hOut != INVALID_HANDLE_VALUE)
        WriteFile(hOut, buf, (DWORD)outLen, &written, NULL);
}

static void wide_to_utf8(const WCHAR *ws, char *out, int outCap)
{
    int n;
    if (!out || outCap <= 0)
        return;
    if (!ws) {
        out[0] = '\0';
        return;
    }
    n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, out, outCap, NULL, NULL);
    if (n <= 0)
        out[0] = '\0';
    else
        out[outCap - 1] = '\0';
}

typedef struct Win32EnumCtx {
    SP_DEVINFO_DATA devData;
} Win32EnumCtx;

static void *win32_open_list(void *vctx, uint32_t *outErr)
{
    HDEVINFO h;
    (void)vctx;
    h = SetupDiGetClassDevsW(NULL, L"ROOT", NULL, DIGCF_ALLCLASSES);
    if (h == INVALID_HANDLE_VALUE || h == NULL) {
        if (outErr)
            *outErr = (uint32_t)GetLastError();
        return NULL;
    }
    return (void *)h;
}

static void win32_close_list(void *vctx, void *listHandle)
{
    (void)vctx;
    if (listHandle)
        SetupDiDestroyDeviceInfoList((HDEVINFO)listHandle);
}

static int win32_enum_device(void *vctx, void *listHandle, uint32_t index, uint32_t *outErr)
{
    Win32EnumCtx *c = (Win32EnumCtx *)vctx;
    RootDevnodeZeroBytes(&c->devData, sizeof(c->devData));
    c->devData.cbSize = sizeof(c->devData);
    if (!SetupDiEnumDeviceInfo((HDEVINFO)listHandle, (DWORD)index, &c->devData)) {
        if (outErr)
            *outErr = (uint32_t)GetLastError();
        return 0;
    }
    return 1;
}

static int win32_query_prop(void *vctx,
                            void *listHandle,
                            uint32_t propKind,
                            uint8_t *buf,
                            uint32_t bufBytes,
                            uint32_t *outReqBytes,
                            uint32_t *outErr)
{
    Win32EnumCtx *c = (Win32EnumCtx *)vctx;
    DWORD prop = (propKind == ROOT_DEVNODE_PROP_HARDWAREID)
        ? SPDRP_HARDWAREID
        : SPDRP_COMPATIBLEIDS;
    DWORD regType = 0;
    DWORD reqBytes = 0;

    if (!SetupDiGetDeviceRegistryPropertyW(
            (HDEVINFO)listHandle,
            &c->devData,
            prop,
            &regType,
            (PBYTE)buf,
            (DWORD)bufBytes,
            &reqBytes)) {
        DWORD err = GetLastError();
        if (outReqBytes)
            *outReqBytes = (uint32_t)reqBytes;
        if (outErr)
            *outErr = (uint32_t)err;
        return 0;
    }

    if (outReqBytes)
        *outReqBytes = (uint32_t)reqBytes;
    if (outErr)
        *outErr = 0;
    return 1;
}

static void *win32_heap_alloc(void *vctx, size_t bytes)
{
    HANDLE hHeap;
    (void)vctx;
    hHeap = GetProcessHeap();
    if (!hHeap)
        return NULL;
    return HeapAlloc(hHeap, HEAP_ZERO_MEMORY, bytes);
}

static void *win32_heap_realloc(void *vctx, void *ptr, size_t bytes)
{
    HANDLE hHeap;
    (void)vctx;
    hHeap = GetProcessHeap();
    if (!hHeap)
        return NULL;
    return HeapReAlloc(hHeap, HEAP_ZERO_MEMORY, ptr, bytes);
}

static void win32_heap_free(void *vctx, void *ptr)
{
    HANDLE hHeap;
    (void)vctx;
    if (!ptr)
        return;
    hHeap = GetProcessHeap();
    if (hHeap)
        HeapFree(hHeap, 0, ptr);
}

static int root_devnode_exists(const WCHAR *targetHwId,
                               uint32_t *outErr,
                               const char **outStage)
{
    Win32EnumCtx ctx;
    RootDevnodeEnumOps ops;

    RootDevnodeZeroBytes(&ctx, sizeof(ctx));
    ops.ctx = &ctx;
    ops.open_list = win32_open_list;
    ops.close_list = win32_close_list;
    ops.enum_device = win32_enum_device;
    ops.query_prop = win32_query_prop;
    ops.heap_alloc = win32_heap_alloc;
    ops.heap_realloc = win32_heap_realloc;
    ops.heap_free = win32_heap_free;

    return RootDevnodeExistsWithOps(&ops, (const uint16_t *)targetHwId, outErr, outStage);
}

typedef struct Win32EnsureCtx {
    const WCHAR *hwId;
    const WCHAR *fullInfPath;
    const WCHAR *description;
    const WCHAR *multiSz;
    size_t multiSzBytes;
    const char *hwUtf8;
    const char *infUtf8;
    SP_DEVINFO_DATA createdDevData;
} Win32EnsureCtx;

static int win32_ensure_exists(void *vctx, uint32_t *outErr, const char **outStage)
{
    Win32EnsureCtx *c = (Win32EnsureCtx *)vctx;
    int rc = root_devnode_exists(c->hwId, outErr, outStage);
    if (rc > 0) {
        print_fmt("[aurora-rootdev] Existing devnode found for %s; binding %s...\n",
                  c->hwUtf8, c->infUtf8);
    }
    return rc;
}

static void *win32_create_and_register(void *vctx, uint32_t *outErr, const char **outStage)
{
    Win32EnsureCtx *c = (Win32EnsureCtx *)vctx;
    GUID classGuid;
    WCHAR className[64];
    HDEVINFO devInfo;
    DWORD err;

    RootDevnodeZeroBytes(&classGuid, sizeof(classGuid));
    RootDevnodeZeroBytes(className, sizeof(className));
    if (!SetupDiGetINFClassW(
            c->fullInfPath,
            &classGuid,
            className,
            (DWORD)(sizeof(className) / sizeof(className[0])),
            NULL)) {
        if (outErr)
            *outErr = (uint32_t)GetLastError();
        if (outStage)
            *outStage = "SetupDiGetINFClassW";
        return NULL;
    }

    devInfo = SetupDiCreateDeviceInfoList(&classGuid, NULL);
    if (devInfo == INVALID_HANDLE_VALUE || devInfo == NULL) {
        if (outErr)
            *outErr = (uint32_t)GetLastError();
        if (outStage)
            *outStage = "SetupDiCreateDeviceInfoList";
        return NULL;
    }

    RootDevnodeZeroBytes(&c->createdDevData, sizeof(c->createdDevData));
    c->createdDevData.cbSize = sizeof(c->createdDevData);
    if (!SetupDiCreateDeviceInfoW(
            devInfo,
            className,
            &classGuid,
            (c->description && c->description[0]) ? c->description : c->hwId,
            NULL,
            DICD_GENERATE_ID,
            &c->createdDevData)) {
        err = GetLastError();
        SetupDiDestroyDeviceInfoList(devInfo);
        if (outErr)
            *outErr = (uint32_t)err;
        if (outStage)
            *outStage = "SetupDiCreateDeviceInfoW";
        return NULL;
    }

    if (!SetupDiSetDeviceRegistryPropertyW(
            devInfo,
            &c->createdDevData,
            SPDRP_HARDWAREID,
            (const BYTE *)c->multiSz,
            (DWORD)c->multiSzBytes)) {
        err = GetLastError();
        SetupDiDestroyDeviceInfoList(devInfo);
        if (outErr)
            *outErr = (uint32_t)err;
        if (outStage)
            *outStage = "SetupDiSetDeviceRegistryPropertyW";
        return NULL;
    }

    if (!SetupDiCallClassInstaller(DIF_REGISTERDEVICE, devInfo, &c->createdDevData)) {
        err = GetLastError();
        SetupDiDestroyDeviceInfoList(devInfo);
        if (outErr)
            *outErr = (uint32_t)err;
        if (outStage)
            *outStage = "DIF_REGISTERDEVICE";
        return NULL;
    }

    print_fmt("[aurora-rootdev] Created root devnode for %s; binding %s...\n",
              c->hwUtf8, c->infUtf8);
    return (void *)devInfo;
}

static int win32_bind_driver(void *vctx, int *outReboot, uint32_t *outErr)
{
    Win32EnsureCtx *c = (Win32EnsureCtx *)vctx;
    BOOL reboot = FALSE;

    if (!UpdateDriverForPlugAndPlayDevicesW(
            NULL,
            c->hwId,
            c->fullInfPath,
            INSTALLFLAG_FORCE,
            &reboot)) {
        if (outErr)
            *outErr = (uint32_t)GetLastError();
        return 0;
    }

    if (outReboot)
        *outReboot = reboot ? 1 : 0;
    return 1;
}

static int win32_rollback_remove(void *vctx, void *createdHandle, uint32_t *outErr)
{
    Win32EnsureCtx *c = (Win32EnsureCtx *)vctx;
    if (!SetupDiCallClassInstaller(DIF_REMOVE, (HDEVINFO)createdHandle, &c->createdDevData)) {
        if (outErr)
            *outErr = (uint32_t)GetLastError();
        return 0;
    }
    return 1;
}

static void win32_destroy_created(void *vctx, void *createdHandle)
{
    (void)vctx;
    if (createdHandle)
        SetupDiDestroyDeviceInfoList((HDEVINFO)createdHandle);
}

static int ensure_root_devnode(const WCHAR *hwId,
                               const WCHAR *infArg,
                               const WCHAR *description)
{
    WCHAR fullInfPath[MAX_PATH];
    WCHAR multiSz[256];
    size_t multiSzBytes = 0;
    char hwUtf8[256];
    char infUtf8[784];
    DWORD len;
    DWORD attrs;
    Win32EnsureCtx ctx;
    RootDevnodeEnsureOps ops;
    RootDevnodeEnsureResult res;

    wide_to_utf8(hwId, hwUtf8, (int)sizeof(hwUtf8));

    if (!RootDevnodeBuildMultiSz((const uint16_t *)hwId,
                                 (uint16_t *)multiSz,
                                 sizeof(multiSz) / sizeof(multiSz[0]),
                                 &multiSzBytes)) {
        print_fmt("[aurora-rootdev] ERROR: HardwareId '%s' must start with ROOT\\ and fit 254 chars.\n",
                  hwUtf8);
        return 2;
    }

    RootDevnodeZeroBytes(fullInfPath, sizeof(fullInfPath));
    len = GetFullPathNameW(infArg, MAX_PATH, fullInfPath, NULL);
    if (len == 0 || len >= MAX_PATH) {
        print_fmt("[aurora-rootdev] ERROR: GetFullPathNameW failed (err=%lu).\n", GetLastError());
        return 2;
    }
    wide_to_utf8(fullInfPath, infUtf8, (int)sizeof(infUtf8));

    attrs = GetFileAttributesW(fullInfPath);
    if (!RootDevnodeIsValidInfAttributes((uint32_t)attrs)) {
        if (attrs == INVALID_FILE_ATTRIBUTES) {
            print_fmt("[aurora-rootdev] ERROR: INF file not found: %s (err=%lu).\n",
                      infUtf8, GetLastError());
        } else {
            print_fmt("[aurora-rootdev] ERROR: INF path is a directory, not a file: %s.\n",
                      infUtf8);
        }
        return 2;
    }

    RootDevnodeZeroBytes(&ctx, sizeof(ctx));
    ctx.hwId = hwId;
    ctx.fullInfPath = fullInfPath;
    ctx.description = description;
    ctx.multiSz = multiSz;
    ctx.multiSzBytes = multiSzBytes;
    ctx.hwUtf8 = hwUtf8;
    ctx.infUtf8 = infUtf8;

    ops.ctx = &ctx;
    ops.exists = win32_ensure_exists;
    ops.create_and_register = win32_create_and_register;
    ops.bind_driver = win32_bind_driver;
    ops.rollback_remove = win32_rollback_remove;
    ops.destroy_created = win32_destroy_created;

    RootDevnodeEnsureWithOps(&ops, &res);

    if (res.exitCode == 0) {
        print_fmt("[aurora-rootdev] OK: %s bound to %s (reboot_required=%d).\n",
                  hwUtf8, infUtf8, res.rebootRequired);
        return 0;
    }

    if (res.rollbackAttempted) {
        print_fmt("[aurora-rootdev] ERROR: UpdateDriverForPlugAndPlayDevicesW failed for %s (err=%lu / 0x%08lx).\n",
                  hwUtf8, (unsigned long)res.primaryErr, (unsigned long)res.primaryErr);
        if (res.rollbackSucceeded) {
            print_fmt("[aurora-rootdev] Rolled back newly created devnode for %s via DIF_REMOVE.\n",
                      hwUtf8);
        } else {
            print_fmt("[aurora-rootdev] ERROR: Rollback DIF_REMOVE failed for %s (err=%lu / 0x%08lx).\n",
                      hwUtf8, (unsigned long)res.rollbackErr, (unsigned long)res.rollbackErr);
        }
        return 1;
    }

    print_fmt("[aurora-rootdev] ERROR: %s failed for %s (err=%lu / 0x%08lx).\n",
              res.failedStage ? res.failedStage : "ensure_root_devnode",
              hwUtf8,
              (unsigned long)res.primaryErr,
              (unsigned long)res.primaryErr);
    return 1;
}

void mainCRTStartup(void)
{
    static WCHAR cmdBuf[2048];
    WCHAR *argv[8];
    int argc;
    const WCHAR *src = GetCommandLineW();

    RootDevnodeZeroBytes(cmdBuf, sizeof(cmdBuf));
    if (!RootDevnodeCopyCommandLineW(
            (const uint16_t *)src,
            (uint16_t *)cmdBuf,
            sizeof(cmdBuf) / sizeof(cmdBuf[0]))) {
        print_fmt("[aurora-rootdev] ERROR: Command line exceeds maximum supported length (%lu UTF-16 code units).\n",
                  (unsigned long)((sizeof(cmdBuf) / sizeof(cmdBuf[0])) - 1));
        ExitProcess(2);
    }

    argc = RootDevnodeSplitCommandLineW(
        (uint16_t *)cmdBuf,
        (uint16_t **)argv,
        (int)(sizeof(argv) / sizeof(argv[0])));

    if (argc < 3 || RootDevnodeStrLenW((const uint16_t *)argv[1]) == 0 ||
        RootDevnodeStrLenW((const uint16_t *)argv[2]) == 0) {
        print_fmt("Usage: aurora-ensure-root-devnode.exe <ROOT\\HardwareId> <InfPath> [Description]\n");
        ExitProcess(2);
    }

    ExitProcess((UINT)ensure_root_devnode(
        argv[1],
        argv[2],
        (argc >= 4) ? argv[3] : NULL));
}

#endif /* !ROOT_DEVNODE_HOST_TEST */
