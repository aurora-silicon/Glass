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
 *   1. Enumerates all existing ROOT\* devnodes (both present and phantom) via
 *      SetupDiGetClassDevsW(NULL, L"ROOT", NULL, DIGCF_ALLCLASSES) and inspects
 *      SPDRP_HARDWAREID + SPDRP_COMPATIBLEIDS (REG_MULTI_SZ) case-insensitively.
 *   2. Only if NO existing ROOT\* devnode claims <ROOT\HardwareId>, resolves the
 *      target INF's Class + ClassGuid via SetupDiGetInfClassW, creates one root
 *      devnode, stamps SPDRP_HARDWAREID, and registers it via DIF_REGISTERDEVICE.
 *   3. Binds/updates the driver package on <ROOT\HardwareId> via
 *      UpdateDriverForPlugAndPlayDevicesW(..., INSTALLFLAG_FORCE, ...).
 */

#include <stddef.h>
#include <stdint.h>

/* =========================================================================
 * Portable pure helpers (compiled & ASan/UBSan-tested on macOS host + Win32)
 * ========================================================================= */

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
    size_t len = RootDevnodeStrLenW(hwid);
    size_t i;

    if (!hwid || !out || !outBytes || !RootDevnodeHasRootPrefixW(hwid))
        return 0;
    if (len + 2 > outCapWchars)
        return 0;

    for (i = 0; i < len; i++)
        out[i] = hwid[i];
    out[len] = 0;
    out[len + 1] = 0;
    *outBytes = (len + 2) * sizeof(uint16_t);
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

#ifndef ROOT_DEVNODE_HOST_TEST

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setupapi.h>
#include <stdarg.h>

#ifndef INSTALLFLAG_FORCE
#define INSTALLFLAG_FORCE 0x00000001
#endif

extern int __cdecl _vsnprintf(char *buf, size_t count, const char *fmt, va_list ap);
extern BOOL WINAPI UpdateDriverForPlugAndPlayDevicesW(
    HWND hwndParent,
    LPCWSTR HardwareId,
    LPCWSTR FullInfPath,
    DWORD InstallFlags,
    PBOOL bRebootRequired);

static void zero_bytes(void *ptr, size_t n)
{
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    size_t i;
    for (i = 0; i < n; i++)
        p[i] = 0;
}

static void print_fmt(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    int n;
    DWORD written = 0;

    va_start(ap, fmt);
    n = _vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof(buf))
        n = (int)(sizeof(buf) - 1);
    buf[n] = '\0';
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), buf, (DWORD)n, &written, NULL);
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

static int root_devnode_exists(const WCHAR *targetHwId)
{
    HDEVINFO devInfo = SetupDiGetClassDevsW(NULL, L"ROOT", NULL, DIGCF_ALLCLASSES);
    DWORD index = 0;
    SP_DEVINFO_DATA devData;

    if (devInfo == INVALID_HANDLE_VALUE)
        return 0;

    zero_bytes(&devData, sizeof(devData));
    devData.cbSize = sizeof(devData);

    while (SetupDiEnumDeviceInfo(devInfo, index++, &devData)) {
        static const DWORD props[2] = { SPDRP_HARDWAREID, SPDRP_COMPATIBLEIDS };
        static WCHAR propBuf[1024];
        size_t pi;
        for (pi = 0; pi < 2; pi++) {
            DWORD regType = 0;
            DWORD reqBytes = 0;
            zero_bytes(propBuf, sizeof(propBuf));
            if (SetupDiGetDeviceRegistryPropertyW(
                    devInfo,
                    &devData,
                    props[pi],
                    &regType,
                    (PBYTE)propBuf,
                    (DWORD)sizeof(propBuf),
                    &reqBytes)) {
                size_t wchars = (size_t)(reqBytes / sizeof(WCHAR));
                if (wchars > (sizeof(propBuf) / sizeof(propBuf[0])))
                    wchars = sizeof(propBuf) / sizeof(propBuf[0]);
                if (RootDevnodeMultiSzContainsHwId(
                        (const uint16_t *)propBuf,
                        wchars,
                        (const uint16_t *)targetHwId)) {
                    SetupDiDestroyDeviceInfoList(devInfo);
                    return 1;
                }
            }
        }
        zero_bytes(&devData, sizeof(devData));
        devData.cbSize = sizeof(devData);
    }

    SetupDiDestroyDeviceInfoList(devInfo);
    return 0;
}

static int ensure_root_devnode(const WCHAR *hwId,
                               const WCHAR *infArg,
                               const WCHAR *description)
{
    WCHAR fullInfPath[MAX_PATH];
    WCHAR multiSz[256];
    size_t multiSzBytes = 0;
    char hwUtf8[256];
    char infUtf8[512];
    BOOL reboot = FALSE;
    DWORD len;

    wide_to_utf8(hwId, hwUtf8, (int)sizeof(hwUtf8));

    if (!RootDevnodeBuildMultiSz((const uint16_t *)hwId,
                                 (uint16_t *)multiSz,
                                 sizeof(multiSz) / sizeof(multiSz[0]),
                                 &multiSzBytes)) {
        print_fmt("[aurora-rootdev] ERROR: HardwareId '%s' must start with ROOT\\ and fit 254 chars.\n",
                  hwUtf8);
        return 2;
    }

    zero_bytes(fullInfPath, sizeof(fullInfPath));
    len = GetFullPathNameW(infArg, MAX_PATH, fullInfPath, NULL);
    if (len == 0 || len >= MAX_PATH) {
        print_fmt("[aurora-rootdev] ERROR: GetFullPathNameW failed (err=%lu).\n", GetLastError());
        return 2;
    }
    wide_to_utf8(fullInfPath, infUtf8, (int)sizeof(infUtf8));

    if (GetFileAttributesW(fullInfPath) == INVALID_FILE_ATTRIBUTES) {
        print_fmt("[aurora-rootdev] ERROR: INF file not found: %s (err=%lu).\n",
                  infUtf8, GetLastError());
        return 2;
    }

    if (root_devnode_exists(hwId)) {
        print_fmt("[aurora-rootdev] Existing devnode found for %s; binding %s...\n",
                  hwUtf8, infUtf8);
    } else {
        GUID classGuid;
        WCHAR className[64];
        HDEVINFO devInfo;
        SP_DEVINFO_DATA devData;

        zero_bytes(&classGuid, sizeof(classGuid));
        zero_bytes(className, sizeof(className));
        if (!SetupDiGetINFClassW(
                fullInfPath,
                &classGuid,
                className,
                (DWORD)(sizeof(className) / sizeof(className[0])),
                NULL)) {
            print_fmt("[aurora-rootdev] ERROR: SetupDiGetINFClassW failed for %s (err=%lu).\n",
                      infUtf8, GetLastError());
            return 1;
        }

        devInfo = SetupDiCreateDeviceInfoList(&classGuid, NULL);
        if (devInfo == INVALID_HANDLE_VALUE) {
            print_fmt("[aurora-rootdev] ERROR: SetupDiCreateDeviceInfoList failed (err=%lu).\n",
                      GetLastError());
            return 1;
        }

        zero_bytes(&devData, sizeof(devData));
        devData.cbSize = sizeof(devData);
        if (!SetupDiCreateDeviceInfoW(
                devInfo,
                className,
                &classGuid,
                (description && description[0]) ? description : hwId,
                NULL,
                DICD_GENERATE_ID,
                &devData)) {
            print_fmt("[aurora-rootdev] ERROR: SetupDiCreateDeviceInfoW failed (err=%lu).\n",
                      GetLastError());
            SetupDiDestroyDeviceInfoList(devInfo);
            return 1;
        }

        if (!SetupDiSetDeviceRegistryPropertyW(
                devInfo,
                &devData,
                SPDRP_HARDWAREID,
                (const BYTE *)multiSz,
                (DWORD)multiSzBytes)) {
            print_fmt("[aurora-rootdev] ERROR: SetupDiSetDeviceRegistryPropertyW failed (err=%lu).\n",
                      GetLastError());
            SetupDiDestroyDeviceInfoList(devInfo);
            return 1;
        }

        if (!SetupDiCallClassInstaller(DIF_REGISTERDEVICE, devInfo, &devData)) {
            print_fmt("[aurora-rootdev] ERROR: DIF_REGISTERDEVICE failed (err=%lu).\n",
                      GetLastError());
            SetupDiDestroyDeviceInfoList(devInfo);
            return 1;
        }

        SetupDiDestroyDeviceInfoList(devInfo);
        print_fmt("[aurora-rootdev] Created root devnode for %s; binding %s...\n",
                  hwUtf8, infUtf8);
    }

    if (!UpdateDriverForPlugAndPlayDevicesW(NULL, hwId, fullInfPath, INSTALLFLAG_FORCE, &reboot)) {
        DWORD err = GetLastError();
        print_fmt("[aurora-rootdev] ERROR: UpdateDriverForPlugAndPlayDevicesW failed for %s (err=%lu / 0x%08lx).\n",
                  hwUtf8, err, err);
        return 1;
    }

    print_fmt("[aurora-rootdev] OK: %s bound to %s (reboot_required=%d).\n",
              hwUtf8, infUtf8, (int)reboot);
    return 0;
}

void mainCRTStartup(void)
{
    static WCHAR cmdBuf[2048];
    WCHAR *argv[8];
    int argc;
    const WCHAR *src = GetCommandLineW();
    size_t i = 0;

    zero_bytes(cmdBuf, sizeof(cmdBuf));
    while (src && src[i] != 0 && i + 1 < (sizeof(cmdBuf) / sizeof(cmdBuf[0]))) {
        cmdBuf[i] = src[i];
        i++;
    }
    cmdBuf[i] = 0;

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
