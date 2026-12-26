/* SPDX-License-Identifier: MIT */
/* Helper service for the driver's firmware-run handshake
 * (WifiFirmwareHandshake = 1, README.md). The N1 firmware then needs the
 * network's password, which Windows never gives a driver but keeps in the
 * saved profile. The driver names the network Windows is connecting to; this
 * service reads that one profile and answers.
 *
 * - The password of another profile is never read: every profile is first
 *   looked at with its key still encrypted, and only the one for the network
 *   in question is then read with its key.
 * - Nothing is logged, and no copy outlives the answer.
 * - The device is let go when Windows wants to remove or restart it.
 * - With the driver's default setting the service has nothing to do and sleeps.
 *
 * It runs as LocalSystem. A profile that belongs to one user only is not
 * visible to it. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <initguid.h>
#include <wlanapi.h> /* brings devpkey.h, which has no include guard */
#include <cfgmgr32.h>
#include <objbase.h>
#include <wincrypt.h>
#include <bcrypt.h>
#include "CentauriWifiIoctl.h"
#include "CentauriWifiProfile.h"

#define SERVICE_NAME L"CentauriWifiHelper"
/* Windows may save a profile a moment after it starts to connect. The driver
 * waits 4 s until its question is taken and 5 s more for the answer
 * (CentauriWifiCredential.c): give up early enough to take the next one. */
#define LOOKUP_MS 3000u
#define LOOKUP_AGAIN_MS 250u
#define OPEN_AGAIN_MS 2000u
#define LEAVE_MS 3000u
#define NO_DEVICE ERROR_NO_MORE_ITEMS /* not an error that opening a present one gives */

static const GUID InterfaceGuid = CEN_WIFI_INTERFACE_GUID;
static struct {
    CEN_WIFI_CREDENTIAL Answer;
    CEN_PROFILE_KEY Key;
} Secrets; /* the only place for a key, apart from what Windows hands over */
static CEN_WIFI_CREDENTIAL_REQUEST Question;
static GUID Adapter;
static HANDLE StopEvent, ArrivedEvent; /* the service ends; a device came */
static HANDLE LeaveEvent, LeftEvent;   /* close the device; it is closed */

/* ------------------------------------------------------------ the profile */
/* Reads one profile into Secrets.Key if it is a personal profile of this network. */
static DWORD ReadProfile(HANDLE Wlan, const WCHAR *Name, DWORD Flags) {
    WCHAR *xml = NULL;
    DWORD access = 0, length, error = WlanGetProfile(Wlan, &Adapter, Name, NULL, &xml, &Flags, &access);
    CEN_PROFILE_RESULT result;
    if (error) return error;
    if (!xml) return ERROR_INVALID_DATA;
    length = (DWORD)lstrlenW(xml);
    result = CenProfileRead(xml, length, Question.Ssid, Question.SsidLength, &Secrets.Key);
    SecureZeroMemory(xml, length * sizeof(*xml));
    WlanFreeMemory(xml);
    return result == CenProfileKey ? ERROR_SUCCESS : result == CenProfileOther ? ERROR_NOT_FOUND
        : result == CenProfileUnusable ? ERROR_NOT_SUPPORTED : ERROR_INVALID_DATA;
}
static DWORD KeyToAnswer(VOID) {
    DWORD error = ERROR_SUCCESS;
    if (Secrets.Key.Protected) { /* Windows did not hand it out plain; LocalSystem can decrypt it */
        DATA_BLOB in, out = {0, NULL};
        if (!CenProfileUnhex(&Secrets.Key)) return ERROR_INVALID_DATA;
        in.cbData = Secrets.Key.Length;
        in.pbData = Secrets.Key.Text;
        if (!CryptUnprotectData(&in, NULL, NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &out)) return GetLastError();
        if (!CenProfileSecret(out.pbData, out.cbData, &Secrets.Answer)) error = ERROR_INVALID_DATA;
        SecureZeroMemory(out.pbData, out.cbData);
        LocalFree(out.pbData);
    } else if (!CenProfileSecret(Secrets.Key.Text, Secrets.Key.Length, &Secrets.Answer)) {
        error = ERROR_INVALID_DATA;
    }
    /* WPA2 needs the 256-bit key, WPA3 the password itself. */
    if (!error && !Secrets.Answer.HavePmk) {
        if (BCryptDeriveKeyPBKDF2(BCRYPT_HMAC_SHA1_ALG_HANDLE, Secrets.Answer.Password, Secrets.Answer.PasswordLength,
                                  Question.Ssid, Question.SsidLength, 4096, Secrets.Answer.Pmk,
                                  sizeof(Secrets.Answer.Pmk), 0))
            error = ERROR_ENCRYPTION_FAILED;
        else
            Secrets.Answer.HavePmk = 1;
    }
    return error;
}
static DWORD Lookup(VOID) {
    HANDLE wlan;
    WLAN_PROFILE_INFO_LIST *list = NULL;
    DWORD version, i, one, error = WlanOpenHandle(2, NULL, &version, &wlan);
    if (error) return error;
    error = WlanGetProfileList(wlan, &Adapter, NULL, &list);
    if (!error) {
        error = ERROR_NOT_FOUND;
        for (i = 0; i < list->dwNumberOfItems; ++i) { /* in Windows' order of preference */
            const WCHAR *name = list->ProfileInfo[i].strProfileName;
            one = ReadProfile(wlan, name, 0);
            if (!one) one = ReadProfile(wlan, name, WLAN_PROFILE_GET_PLAINTEXT_KEY);
            if (!one) one = KeyToAnswer();
            SecureZeroMemory(&Secrets.Key, sizeof(Secrets.Key));
            if (one != ERROR_NOT_FOUND) error = one;
            if (!one) break;
            SecureZeroMemory(&Secrets.Answer, sizeof(Secrets.Answer));
        }
        WlanFreeMemory(list);
    }
    WlanCloseHandle(wlan, NULL);
    return error;
}

/* ------------------------------------------------------------ the device */
static BOOL Leaving(DWORD Wait) {
    HANDLE events[2] = {StopEvent, LeaveEvent};
    return WaitForMultipleObjects(2, events, FALSE, Wait) != WAIT_TIMEOUT;
}
/* One request, given up when the service stops or the device has to go. */
static DWORD Request(HANDLE Device, HANDLE Done, DWORD Code, PVOID In, DWORD InLength, PVOID Out, DWORD OutLength) {
    HANDLE events[3] = {Done, StopEvent, LeaveEvent};
    OVERLAPPED io;
    DWORD returned = 0;
    SecureZeroMemory(&io, sizeof(io));
    io.hEvent = Done;
    ResetEvent(Done);
    if (!DeviceIoControl(Device, Code, In, InLength, Out, OutLength, NULL, &io) && GetLastError() != ERROR_IO_PENDING)
        return GetLastError();
    if (WaitForMultipleObjects(3, events, FALSE, INFINITE) != WAIT_OBJECT_0) CancelIoEx(Device, &io);
    if (!GetOverlappedResult(Device, &io, &returned, TRUE)) return GetLastError();
    return returned == OutLength ? ERROR_SUCCESS : ERROR_INVALID_DATA;
}
static VOID Answer(HANDLE Device, HANDLE Done) {
    ULONGLONG deadline = GetTickCount64() + LOOKUP_MS;
    DWORD error;
    BOOL leaving;
    do {
        error = Lookup();
        leaving = Leaving(error ? LOOKUP_AGAIN_MS : 0);
    } while (error && !leaving && GetTickCount64() < deadline);
    if (!leaving) {
        Secrets.Answer.Version = CEN_WIFI_CREDENTIAL_VERSION;
        Secrets.Answer.RequestId = Question.RequestId;
        Secrets.Answer.Status = error;
        /* Refused if the driver has stopped waiting; then there is nothing to do. */
        (void)Request(Device, Done, IOCTL_CEN_WIFI_CREDENTIAL_SET, &Secrets.Answer, sizeof(Secrets.Answer), NULL, 0);
    }
    SecureZeroMemory(&Secrets, sizeof(Secrets));
}
static DWORD CALLBACK DeviceNotice(HCMNOTIFICATION Notice, PVOID Context, CM_NOTIFY_ACTION Action,
                                   PCM_NOTIFY_EVENT_DATA Data, DWORD DataSize) {
    UNREFERENCED_PARAMETER(Notice); UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Data); UNREFERENCED_PARAMETER(DataSize);
    if (Action == CM_NOTIFY_ACTION_DEVICEQUERYREMOVE || Action == CM_NOTIFY_ACTION_DEVICEREMOVEPENDING ||
        Action == CM_NOTIFY_ACTION_DEVICEREMOVECOMPLETE) {
        SetEvent(LeaveEvent);
        /* An open handle would stop the removal: be gone before Windows goes on. */
        if (Action == CM_NOTIFY_ACTION_DEVICEQUERYREMOVE) WaitForSingleObject(LeftEvent, LEAVE_MS);
    }
    return ERROR_SUCCESS;
}
static DWORD CALLBACK InterfaceNotice(HCMNOTIFICATION Notice, PVOID Context, CM_NOTIFY_ACTION Action,
                                      PCM_NOTIFY_EVENT_DATA Data, DWORD DataSize) {
    UNREFERENCED_PARAMETER(Notice); UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Data); UNREFERENCED_PARAMETER(DataSize);
    if (Action == CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL) SetEvent(ArrivedEvent);
    return ERROR_SUCCESS;
}
/* Answers until the device goes, the service stops or a request fails. */
static DWORD Serve(HANDLE Device) {
    HANDLE done = CreateEventW(NULL, TRUE, FALSE, NULL);
    HCMNOTIFICATION notice = NULL;
    CM_NOTIFY_FILTER filter;
    DWORD error = ERROR_SUCCESS;
    ResetEvent(LeaveEvent);
    ResetEvent(LeftEvent);
    SecureZeroMemory(&filter, sizeof(filter));
    filter.cbSize = sizeof(filter);
    filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEHANDLE;
    filter.u.DeviceHandle.hTarget = Device;
    /* Without the notice the handle could block a removal: do not keep it. */
    if (!done) error = GetLastError();
    else if (CM_Register_Notification(&filter, NULL, DeviceNotice, &notice)) error = ERROR_GEN_FAILURE;
    while (!error) {
        error = Request(Device, done, IOCTL_CEN_WIFI_CREDENTIAL_WAIT, NULL, 0, &Question, sizeof(Question));
        if (!error && (Question.Version != CEN_WIFI_CREDENTIAL_VERSION || !Question.SsidLength ||
                       Question.SsidLength > sizeof(Question.Ssid)))
            error = ERROR_REVISION_MISMATCH;
        if (!error) Answer(Device, done);
        if (!error && Leaving(0)) error = ERROR_CANCELLED;
    }
    CloseHandle(Device);
    SetEvent(LeftEvent);
    if (notice) CM_Unregister_Notification(notice); /* waits for a notice that is being handled */
    if (done) CloseHandle(done);
    return error;
}
/* The saved profiles belong to a network adapter: find the one of this device. */
static DWORD FindAdapter(const WCHAR *Interface) {
    WCHAR text[MAX_DEVICE_ID_LEN];
    ULONG size = sizeof(text);
    DEVPROPTYPE type = 0;
    DEVINST node;
    HKEY key;
    DWORD error, length = sizeof(text);
    if (CM_Get_Device_Interface_PropertyW(Interface, &DEVPKEY_Device_InstanceId, &type, (BYTE *)text, &size, 0) ||
        type != DEVPROP_TYPE_STRING || CM_Locate_DevNodeW(&node, text, CM_LOCATE_DEVNODE_NORMAL) ||
        CM_Open_DevNode_Key(node, KEY_QUERY_VALUE, 0, RegDisposition_OpenExisting, &key, CM_REGISTRY_SOFTWARE))
        return ERROR_NOT_FOUND;
    error = RegGetValueW(key, NULL, L"NetCfgInstanceId", RRF_RT_REG_SZ, NULL, text, &length);
    RegCloseKey(key);
    return error ? error : CLSIDFromString(text, &Adapter) == S_OK ? ERROR_SUCCESS : ERROR_INVALID_DATA;
}
/* Opens the one present Wi-Fi device; of several none is chosen. */
static DWORD OpenDevice(HANDLE *Device) {
    static WCHAR list[512];
    ULONG length = 0, end = 0;
    DWORD error;
    if (CM_Get_Device_Interface_List_SizeW(&length, (GUID *)&InterfaceGuid, NULL, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) ||
        length > ARRAYSIZE(list) ||
        CM_Get_Device_Interface_ListW((GUID *)&InterfaceGuid, NULL, list, ARRAYSIZE(list),
                                      CM_GET_DEVICE_INTERFACE_LIST_PRESENT))
        return ERROR_GEN_FAILURE;
    while (end + 1 < ARRAYSIZE(list) && list[end]) ++end;
    if (!end) return NO_DEVICE;
    if (end + 1 == ARRAYSIZE(list) || list[end + 1]) return ERROR_TOO_MANY_NAMES;
    error = FindAdapter(list);
    if (error) return error;
    *Device = CreateFileW(list, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                          FILE_FLAG_OVERLAPPED, NULL);
    return *Device == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
}
static DWORD Run(VOID) {
    HANDLE events[2] = {StopEvent, ArrivedEvent};
    HCMNOTIFICATION notice = NULL;
    CM_NOTIFY_FILTER filter;
    DWORD wait;
    SecureZeroMemory(&filter, sizeof(filter));
    filter.cbSize = sizeof(filter);
    filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
    filter.u.DeviceInterface.ClassGuid = InterfaceGuid;
    if (CM_Register_Notification(&filter, NULL, InterfaceNotice, &notice)) return ERROR_GEN_FAILURE;
    do {
        HANDLE device;
        DWORD error = OpenDevice(&device);
        if (!error) error = Serve(device);
        /* No device, or one with the default setting: until the next one comes. */
        wait = error == NO_DEVICE || error == ERROR_INVALID_FUNCTION ? INFINITE : OPEN_AGAIN_MS;
    } while (WaitForMultipleObjects(2, events, FALSE, wait) != WAIT_OBJECT_0);
    CM_Unregister_Notification(notice);
    return ERROR_SUCCESS;
}
static BOOL CreateEvents(VOID) {
    StopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    ArrivedEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    LeaveEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    LeftEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    return StopEvent && ArrivedEvent && LeaveEvent && LeftEvent;
}

/* ------------------------------------------------------------ the service */
static SERVICE_STATUS_HANDLE StatusHandle;
static VOID Report(DWORD State, DWORD Error) {
    SERVICE_STATUS status;
    SecureZeroMemory(&status, sizeof(status));
    status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    status.dwCurrentState = State;
    status.dwControlsAccepted = State == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN : 0;
    status.dwWin32ExitCode = Error;
    status.dwWaitHint = State == SERVICE_STOP_PENDING ? 5000 : 0;
    SetServiceStatus(StatusHandle, &status);
}
static DWORD WINAPI Control(DWORD Code, DWORD Type, PVOID Data, PVOID Context) {
    UNREFERENCED_PARAMETER(Type); UNREFERENCED_PARAMETER(Data); UNREFERENCED_PARAMETER(Context);
    if (Code == SERVICE_CONTROL_INTERROGATE) return NO_ERROR;
    if (Code != SERVICE_CONTROL_STOP && Code != SERVICE_CONTROL_SHUTDOWN) return ERROR_CALL_NOT_IMPLEMENTED;
    Report(SERVICE_STOP_PENDING, NO_ERROR);
    SetEvent(StopEvent);
    return NO_ERROR;
}
static VOID WINAPI ServiceMain(DWORD Count, WCHAR **Arguments) {
    DWORD error;
    UNREFERENCED_PARAMETER(Count); UNREFERENCED_PARAMETER(Arguments);
    StatusHandle = RegisterServiceCtrlHandlerExW(SERVICE_NAME, Control, NULL);
    if (!StatusHandle) return;
    if (CreateEvents()) {
        VirtualLock(&Secrets, sizeof(Secrets)); /* keep keys out of the page file */
        Report(SERVICE_RUNNING, NO_ERROR);
        error = Run();
    } else {
        error = GetLastError();
    }
    Report(SERVICE_STOPPED, error);
}
void __cdecl __security_init_cookie(void);
VOID WINAPI CentauriWifiHelperEntry(VOID) {
    SERVICE_TABLE_ENTRYW table[2] = {{SERVICE_NAME, ServiceMain}, {NULL, NULL}};
    __security_init_cookie();
    /* Started by hand it ends with ERROR_FAILED_SERVICE_CONTROLLER_CONNECT (1063). */
    ExitProcess(StartServiceCtrlDispatcherW(table) ? 0 : GetLastError());
}
