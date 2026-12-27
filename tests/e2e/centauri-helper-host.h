/* SPDX-License-Identifier: MIT */
/* Host stand-in for the Windows headers when the production
 * CentauriWifiHelper.c, including its service entry point, is compiled for
 * the host replay (centauri-helper.py). It declares only what the helper
 * uses, so a new Windows call has to be added here with its checks. Compiled
 * with -fshort-wchar: WCHAR is 16 bits wide, as on Windows, and no wide
 * function of the host's C library may be used. */
#ifndef CENTAURI_HELPER_HOST_H
#define CENTAURI_HELPER_HOST_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>
typedef void VOID, *PVOID, *HANDLE, *HLOCAL, *HKEY, *HCMNOTIFICATION, *SERVICE_STATUS_HANDLE;
typedef uint8_t UCHAR, BYTE, BOOLEAN; typedef char CHAR; typedef uint16_t USHORT;
typedef uint32_t ULONG, DWORD, DEVINST, DEVPROPTYPE; typedef int32_t LONG; typedef int BOOL;
typedef unsigned int UINT; typedef size_t SIZE_T; typedef uint64_t ULONGLONG;
typedef uintptr_t ULONG_PTR; typedef wchar_t WCHAR;
_Static_assert(sizeof(WCHAR) == 2, "compile with -fshort-wchar");
typedef struct { uint32_t Data1; uint16_t Data2, Data3; uint8_t Data4[8]; } GUID;
typedef struct { GUID fmtid; ULONG pid; } DEVPROPKEY;
typedef struct { ULONG_PTR Internal, InternalHigh; DWORD Offset, OffsetHigh; HANDLE hEvent; } OVERLAPPED;
#define TRUE 1
#define FALSE 0
#define WINAPI
#define CALLBACK
#define __cdecl
#define UNREFERENCED_PARAMETER(p) ((void)(p))
#define ARRAYSIZE(a) (sizeof(a) / sizeof((a)[0]))
#define ERROR_SUCCESS 0
#define NO_ERROR 0
#define ERROR_INVALID_FUNCTION 1
#define ERROR_FILE_NOT_FOUND 2
#define ERROR_ACCESS_DENIED 5
#define ERROR_INVALID_DATA 13
#define ERROR_BAD_COMMAND 22
#define ERROR_GEN_FAILURE 31
#define ERROR_NOT_SUPPORTED 50
#define ERROR_TOO_MANY_NAMES 68
#define ERROR_CALL_NOT_IMPLEMENTED 120
#define ERROR_NO_MORE_ITEMS 259
#define ERROR_OPERATION_ABORTED 995
#define ERROR_IO_PENDING 997
#define ERROR_SERVICE_NOT_ACTIVE 1062
#define ERROR_FAILED_SERVICE_CONTROLLER_CONNECT 1063
#define ERROR_DEVICE_NOT_CONNECTED 1167
#define ERROR_NOT_FOUND 1168
#define ERROR_CANCELLED 1223
#define ERROR_REVISION_MISMATCH 1306
#define ERROR_ENCRYPTION_FAILED 6000
#define INFINITE 0xffffffffu
#define WAIT_OBJECT_0 0u
#define WAIT_TIMEOUT 258u
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define GENERIC_READ 0x80000000u
#define GENERIC_WRITE 0x40000000u
#define FILE_SHARE_READ 1u
#define FILE_SHARE_WRITE 2u
#define OPEN_EXISTING 3u
#define FILE_FLAG_OVERLAPPED 0x40000000u
#define FILE_DEVICE_UNKNOWN 0x22
#define METHOD_BUFFERED 0
#define FILE_READ_ACCESS 1
#define FILE_WRITE_ACCESS 2
#define CTL_CODE(d, f, m, a) (((d) << 16) | ((a) << 14) | ((f) << 2) | (m))
#define SecureZeroMemory(p, n) HostWipe(p, n)
static inline void HostWipe(void *p, size_t n) { volatile uint8_t *b = p; while (n--) *b++ = 0; }
DWORD GetLastError(void);
ULONGLONG GetTickCount64(void);
int lstrlenW(const WCHAR *);
HANDLE CreateEventW(void *, BOOL, BOOL, const WCHAR *);
BOOL SetEvent(HANDLE);
BOOL ResetEvent(HANDLE);
DWORD WaitForSingleObject(HANDLE, DWORD);
DWORD WaitForMultipleObjects(DWORD, const HANDLE *, BOOL, DWORD);
HANDLE CreateFileW(const WCHAR *, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
BOOL CloseHandle(HANDLE);
BOOL DeviceIoControl(HANDLE, DWORD, void *, DWORD, void *, DWORD, DWORD *, OVERLAPPED *);
BOOL CancelIoEx(HANDLE, OVERLAPPED *);
BOOL GetOverlappedResult(HANDLE, OVERLAPPED *, DWORD *, BOOL);
HLOCAL LocalFree(HLOCAL);
BOOL VirtualLock(void *, SIZE_T);
void ExitProcess(UINT);
/* registry */
#define KEY_QUERY_VALUE 1u
#define RRF_RT_REG_SZ 2u
LONG RegGetValueW(HKEY, const WCHAR *, const WCHAR *, DWORD, DWORD *, void *, DWORD *);
LONG RegCloseKey(HKEY);
/* service control */
#define SERVICE_WIN32_OWN_PROCESS 0x10u
#define SERVICE_STOPPED 1u
#define SERVICE_STOP_PENDING 3u
#define SERVICE_RUNNING 4u
#define SERVICE_ACCEPT_STOP 1u
#define SERVICE_ACCEPT_SHUTDOWN 4u
#define SERVICE_CONTROL_STOP 1u
#define SERVICE_CONTROL_PAUSE 2u
#define SERVICE_CONTROL_INTERROGATE 4u
#define SERVICE_CONTROL_SHUTDOWN 5u
typedef struct {
    DWORD dwServiceType, dwCurrentState, dwControlsAccepted, dwWin32ExitCode;
    DWORD dwServiceSpecificExitCode, dwCheckPoint, dwWaitHint;
} SERVICE_STATUS;
typedef struct { const WCHAR *lpServiceName; VOID (*lpServiceProc)(DWORD, WCHAR **); } SERVICE_TABLE_ENTRYW;
typedef DWORD (*LPHANDLER_FUNCTION_EX)(DWORD, DWORD, PVOID, PVOID);
BOOL SetServiceStatus(SERVICE_STATUS_HANDLE, SERVICE_STATUS *);
SERVICE_STATUS_HANDLE RegisterServiceCtrlHandlerExW(const WCHAR *, LPHANDLER_FUNCTION_EX, PVOID);
BOOL StartServiceCtrlDispatcherW(const SERVICE_TABLE_ENTRYW *);
/* wlanapi */
#define WLAN_MAX_NAME_LENGTH 256
#define WLAN_PROFILE_GET_PLAINTEXT_KEY 4u
typedef struct { WCHAR strProfileName[WLAN_MAX_NAME_LENGTH]; DWORD dwFlags; } WLAN_PROFILE_INFO;
typedef struct { DWORD dwNumberOfItems, dwIndex; WLAN_PROFILE_INFO ProfileInfo[1]; } WLAN_PROFILE_INFO_LIST;
DWORD WlanOpenHandle(DWORD, void *, DWORD *, HANDLE *);
DWORD WlanCloseHandle(HANDLE, void *);
DWORD WlanGetProfileList(HANDLE, const GUID *, void *, WLAN_PROFILE_INFO_LIST **);
DWORD WlanGetProfile(HANDLE, const GUID *, const WCHAR *, void *, WCHAR **, DWORD *, DWORD *);
VOID WlanFreeMemory(void *);
/* cfgmgr32 */
#define MAX_DEVICE_ID_LEN 200
#define DEVPROP_TYPE_STRING 0x12u
#define CM_GET_DEVICE_INTERFACE_LIST_PRESENT 0u
#define CM_LOCATE_DEVNODE_NORMAL 0u
#define CM_REGISTRY_SOFTWARE 1u
#define RegDisposition_OpenExisting 1u
#define CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE 0
#define CM_NOTIFY_FILTER_TYPE_DEVICEHANDLE 1
typedef enum {
    CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL, CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL,
    CM_NOTIFY_ACTION_DEVICEQUERYREMOVE, CM_NOTIFY_ACTION_DEVICEQUERYREMOVEFAILED,
    CM_NOTIFY_ACTION_DEVICEREMOVEPENDING, CM_NOTIFY_ACTION_DEVICEREMOVECOMPLETE
} CM_NOTIFY_ACTION;
typedef void *PCM_NOTIFY_EVENT_DATA;
typedef struct {
    DWORD cbSize, Flags; int FilterType; DWORD Reserved;
    union { struct { GUID ClassGuid; } DeviceInterface; struct { HANDLE hTarget; } DeviceHandle; } u;
} CM_NOTIFY_FILTER;
typedef DWORD (*PCM_NOTIFY_CALLBACK)(HCMNOTIFICATION, PVOID, CM_NOTIFY_ACTION, PCM_NOTIFY_EVENT_DATA, DWORD);
static const DEVPROPKEY DEVPKEY_Device_InstanceId = {
    {0x78c34fc8, 0x104a, 0x4aca, {0x9e, 0xa4, 0x52, 0x4d, 0x52, 0x99, 0x6e, 0x57}}, 256};
DWORD CM_Register_Notification(CM_NOTIFY_FILTER *, PVOID, PCM_NOTIFY_CALLBACK, HCMNOTIFICATION *);
DWORD CM_Unregister_Notification(HCMNOTIFICATION);
DWORD CM_Get_Device_Interface_List_SizeW(ULONG *, GUID *, WCHAR *, ULONG);
DWORD CM_Get_Device_Interface_ListW(GUID *, WCHAR *, WCHAR *, ULONG, ULONG);
DWORD CM_Get_Device_Interface_PropertyW(const WCHAR *, const DEVPROPKEY *, DEVPROPTYPE *, BYTE *, ULONG *, ULONG);
DWORD CM_Locate_DevNodeW(DEVINST *, WCHAR *, ULONG);
DWORD CM_Open_DevNode_Key(DEVINST, ULONG, ULONG, ULONG, HKEY *, ULONG);
/* ole32, crypt32, bcrypt */
#define S_OK 0
LONG CLSIDFromString(const WCHAR *, GUID *);
#define CRYPTPROTECT_UI_FORBIDDEN 1u
typedef struct { DWORD cbData; BYTE *pbData; } DATA_BLOB;
BOOL CryptUnprotectData(DATA_BLOB *, WCHAR **, DATA_BLOB *, void *, void *, DWORD, DATA_BLOB *);
#define BCRYPT_HMAC_SHA1_ALG_HANDLE ((HANDLE)0xa1)
LONG BCryptDeriveKeyPBKDF2(HANDLE, UCHAR *, ULONG, UCHAR *, ULONG, ULONGLONG, UCHAR *, ULONG, ULONG);
#endif
