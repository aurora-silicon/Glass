/* SPDX-License-Identifier: MIT */
/* User-mode utility; not linked into the driver. Status, scan and disconnect
 * only: connecting belongs to Windows (WLAN settings and its supplicant), and
 * this tool never reads, derives or forwards network credentials. Uses only
 * the Windows user-mode SDK. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <shellapi.h>
#include "CentauriWifiIoctl.h"
static BOOL OutputFailed;
static VOID Text(const char *Value) {
    DWORD length = 0, written;
    while (Value[length]) ++length;
    while (length) {
        if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), Value, length, &written, NULL) ||
            !written || written > length) { OutputFailed = TRUE; return; }
        Value += written; length -= written;
    }
}
static VOID Number(ULONG Value, ULONG Radix) {
    char text[33]; ULONG pos = 32; text[pos] = 0;
    do { text[--pos] = "0123456789abcdef"[Value % Radix]; Value /= Radix; } while (Value);
    Text(text + pos);
}

static BOOL Control(HANDLE Device, DWORD Code, PVOID In, DWORD InLength, PVOID Out, DWORD OutLength) {
    DWORD returned = 0;
    if (!DeviceIoControl(Device, Code, In, InLength, Out, OutLength, &returned, NULL)) {
        DWORD error = GetLastError(); Text("Driver request failed: Win32 error "); Number(error, 10); Text("\n"); return FALSE;
    }
    if (returned != OutLength) { Text("Unexpected driver reply size\n"); return FALSE; }
    return TRUE;
}
static VOID PrintSsid(const UCHAR *Bytes, ULONG Length) {
    ULONG i;
    for (i = 0; i < Length; ++i) {
        char text[5] = {0};
        if (Bytes[i] >= 32 && Bytes[i] < 127 && Bytes[i] != '\\') text[0] = (char)Bytes[i];
        else { text[0] = '\\'; text[1] = 'x'; text[2] = "0123456789abcdef"[Bytes[i] >> 4]; text[3] = "0123456789abcdef"[Bytes[i] & 15]; }
        Text(text);
    }
}
static BOOL Scan(HANDLE Device, CEN_WIFI_SCAN_RESULT *Result) {
    ULONG i;
    ZeroMemory(Result, sizeof(*Result));
    if (!Control(Device, IOCTL_CEN_WIFI_SCAN, NULL, 0, Result, sizeof(*Result))) return FALSE;
    if (Result->Version != CEN_WIFI_ABI || Result->Count > CEN_BSS_LIMIT) return FALSE;
    for (i = 0; i < Result->Count; ++i)
        if (Result->Entries[i].SsidLength > 32 || Result->Entries[i].Band > 2) return FALSE;
    for (i = 0; i < Result->Count; ++i) {
        CEN_WIFI_BSS *b = &Result->Entries[i];
        if (b->SsidLength > sizeof(b->Ssid)) return FALSE;
        Number(i, 10); Text(": "); PrintSsid(b->Ssid, b->SsidLength);
        Text(" bssid=");
        for (ULONG j = 0; j < 6; ++j) {
            char hex[3] = {"0123456789abcdef"[b->Bssid[j] >> 4], "0123456789abcdef"[b->Bssid[j] & 15], 0};
            Text(hex);
        }
        Text(" channel="); Number(b->Channel, 10); Text(" signal=");
        if (b->Rssi < 0) { Text("-"); Number((ULONG)-(LONG)b->Rssi, 10); } else Number((ULONG)b->Rssi, 10);
        Text(b->Wpa2Ccmp ? " WPA2/CCMP=yes\n" : " WPA2/CCMP=no\n");
    }
    return !OutputFailed;
}

typedef DWORD (WINAPI *CEN_CM_LIST_SIZE)(PULONG, LPGUID, PWSTR, ULONG);
typedef DWORD (WINAPI *CEN_CM_LIST)(LPGUID, PWSTR, PWSTR, ULONG, ULONG);
/* Open the single present control interface (CentauriWifiIoctl.h). cfgmgr32
 * comes from System32 at run time so the import set stays unchanged; more
 * than one present Wi-Fi interface fails closed instead of choosing one. */
static HANDLE OpenDevice(DWORD *Error) {
    GUID guid = CEN_WIFI_INTERFACE_GUID; WCHAR list[512]; ULONG length = 0, end = 0;
    HMODULE module = LoadLibraryExW(L"cfgmgr32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    CEN_CM_LIST_SIZE size; CEN_CM_LIST get; HANDLE device = INVALID_HANDLE_VALUE;
    if (!module) { *Error = GetLastError(); return device; }
    size = (CEN_CM_LIST_SIZE)(void (*)(void))GetProcAddress(module, "CM_Get_Device_Interface_List_SizeW");
    get = (CEN_CM_LIST)(void (*)(void))GetProcAddress(module, "CM_Get_Device_Interface_ListW");
    *Error = ERROR_FILE_NOT_FOUND;
    if (size && get && !size(&length, &guid, NULL, 0) && length >= 2 && length <= ARRAYSIZE(list) &&
        !get(&guid, NULL, list, (ULONG)ARRAYSIZE(list), 0)) {
        while (end + 1 < ARRAYSIZE(list) && list[end]) ++end;
        if (end && end + 1 < ARRAYSIZE(list) && !list[end + 1]) {
            device = CreateFileW(list, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL, NULL);
            *Error = device == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
        } else if (end) *Error = ERROR_TOO_MANY_NAMES;
    }
    FreeLibrary(module);
    return device;
}

int main(int argc, char **argv) {
    HANDLE device; BOOL ok = FALSE; DWORD error;
    if (argc != 2 || (lstrcmpA(argv[1], "status") && lstrcmpA(argv[1], "scan") &&
        lstrcmpA(argv[1], "disconnect"))) {
        Text("Usage: CentauriWifiControl status|scan|disconnect\n"); return 2;
    }
    device = OpenDevice(&error);
    if (device == INVALID_HANDLE_VALUE) {
        Text("Cannot open the driver: Win32 error "); Number(error, 10); Text("\n"); return 1;
    }
    if (!lstrcmpA(argv[1], "status")) {
        CEN_WIFI_STATUS status;
        ok = Control(device, IOCTL_CEN_WIFI_STATUS, NULL, 0, &status, sizeof(status));
        if (ok && status.Version != CEN_WIFI_ABI) ok = FALSE;
        if (ok) {
            Text("ready="); Number(status.Ready, 10); Text(" connected="); Number(status.Connected, 10);
            Text(" faulted="); Number(status.Faulted, 10); Text(" last=0x"); Number((ULONG)status.LastStatus, 16);
            Text(" TX="); Number(status.TxSubmitted, 10); Text("/"); Number(status.TxCompleted, 10);
            Text(" failed="); Number(status.TxFailed, 10); Text(" RX="); Number(status.RxDelivered, 10);
            Text(" dropped="); Number(status.RxDropped, 10); Text("\n");
        }
    } else if (!lstrcmpA(argv[1], "scan")) {
        CEN_WIFI_SCAN_RESULT scan; ok = Scan(device, &scan);
    } else ok = Control(device, IOCTL_CEN_WIFI_DISCONNECT, NULL, 0, NULL, 0);
    CloseHandle(device);
    return ok && !OutputFailed ? 0 : 1;
}
#ifndef CEN_CONTROL_TEST
void __cdecl __security_init_cookie(void);
/* No CRT initialization is needed: all I/O and parsing use Win32. */
VOID WINAPI CentauriWifiControlEntry(VOID) {
    WCHAR **wide; int argc = 0, result; char *args[2] = {"CentauriWifiControl", "invalid"};
    __security_init_cookie();
    wide = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (wide && argc == 2) {
        if (!lstrcmpW(wide[1], L"status")) args[1] = "status";
        else if (!lstrcmpW(wide[1], L"scan")) args[1] = "scan";
        else if (!lstrcmpW(wide[1], L"disconnect")) args[1] = "disconnect";
    }
    result = main(argc == 2 ? 2 : 0, args);
    if (wide) LocalFree(wide);
    ExitProcess((UINT)result);
}
#endif
