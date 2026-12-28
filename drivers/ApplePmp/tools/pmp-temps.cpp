/* SPDX-License-Identifier: MIT */
/* Print the PMP's die temperatures. pmp-temps [INTERVAL_MS SECONDS]: one line per reading as CSV. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <initguid.h>
#include <cfgmgr32.h>
#include <stdio.h>
#include <stdlib.h>
#include "../ApplePmpIoctl.h"

static HANDLE OpenPmp(void) {
    static WCHAR list[1024];
    GUID guid = GUID_DEVINTERFACE_APPLE_PMP;
    if (CM_Get_Device_Interface_ListW(&guid, NULL, list, ARRAYSIZE(list),
                                      CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || list[0] == 0)
        return INVALID_HANDLE_VALUE;
    return CreateFileW(list, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
}

static DWORD Query(HANDLE h, APPLE_PMP_TEMPS_OUT *t) {
    DWORD br = 0;
    for (int i = 0; i < 20; i++) {
        if (DeviceIoControl(h, IOCTL_APPLE_PMP_QUERY_TEMPS, NULL, 0, t, sizeof(*t), &br, NULL))
            return t->Version == APPLE_PMP_TEMPS_VERSION ? 0 : ERROR_REVISION_MISMATCH;
        if (GetLastError() != ERROR_BUSY)
            return GetLastError();
        Sleep(1);
    }
    return ERROR_BUSY;
}

int main(int argc, char **argv) {
    const DWORD step = argc > 2 ? strtoul(argv[1], NULL, 10) : 0;
    const DWORD seconds = argc > 2 ? strtoul(argv[2], NULL, 10) : 0;
    APPLE_PMP_TEMPS_OUT t = {};
    HANDLE h = OpenPmp();
    if (h == INVALID_HANDLE_VALUE) {
        printf("ApplePmp open failed: err=%lu\n", GetLastError());
        return 1;
    }
    const ULONGLONG start = GetTickCount64();
    bool header = false;
    do {
        const DWORD err = Query(h, &t);
        if (err != 0) {
            printf("ApplePmp query failed: err=%lu\n", err);
            CloseHandle(h);
            return 2;
        }
        if (step == 0) {
            printf("%u sensors%s\n", t.Count, t.Count == 0 ? " (none on this Mac, or not found yet)" : "");
            for (UINT i = 0; i < t.Count; i++) {
                if (t.Sensor[i].Valid)
                    printf("  %-8.8s %6.1f C%s\n", t.Sensor[i].Name, t.Sensor[i].MilliC / 1000.0,
                           i == t.Hottest ? "  hottest" : "");
                else
                    printf("  %-8.8s not used\n", t.Sensor[i].Name);
            }
        } else {
            if (!header && t.Count != 0) {
                printf("ms,hottest");
                for (UINT i = 0; i < t.Count; i++)
                    printf(",%.8s", t.Sensor[i].Name);
                printf("\n");
                header = true;
            }
            printf("%llu,%.1f", GetTickCount64() - start, t.Hottest < t.Count ? t.HottestMilliC / 1000.0 : 0.0);
            for (UINT i = 0; i < t.Count; i++) {
                if (t.Sensor[i].Valid)
                    printf(",%.1f", t.Sensor[i].MilliC / 1000.0);
                else
                    printf(",");
            }
            printf("\n");
            fflush(stdout);
            Sleep(step);
        }
    } while (step != 0 && GetTickCount64() - start < seconds * 1000ULL);
    CloseHandle(h);
    return 0;
}
