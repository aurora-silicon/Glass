/* SPDX-License-Identifier: MIT */
/* Host stand-in for the WDK when the production AppleCentauriBluetooth.c is
 * compiled for looks.c. It declares only what the driver uses, so a new kernel
 * call has to be added here. Compiled with -fshort-wchar -fms-extensions. */
#ifndef CENTAURI_BT_DRIVER_HOST_H
#define CENTAURI_BT_DRIVER_HOST_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>
typedef void VOID, *PVOID, *HANDLE;
typedef uint8_t UCHAR, *PUCHAR, BOOLEAN; typedef uint16_t USHORT; typedef uint32_t ULONG, *PULONG;
typedef int32_t LONG, NTSTATUS; typedef uint64_t UINT64, ULONGLONG; typedef int64_t LONGLONG;
typedef size_t SIZE_T; typedef uintptr_t ULONG_PTR; typedef wchar_t WCHAR; typedef UCHAR KIRQL;
typedef struct { uint32_t Data1; uint16_t Data2, Data3; uint8_t Data4[8]; } GUID; typedef const GUID *LPCGUID;
typedef struct { USHORT Length, MaximumLength; const WCHAR *Buffer; } UNICODE_STRING, *PUNICODE_STRING;
typedef const UNICODE_STRING *PCUNICODE_STRING;
typedef union { LONGLONG QuadPart; } PHYSICAL_ADDRESS;
typedef struct { USHORT Size, Version; PVOID Context; PVOID InterfaceReference, InterfaceDereference; } INTERFACE;
typedef int KSPIN_LOCK;
typedef struct HOST_OBJECT *WDFDEVICE, *WDFWAITLOCK, *WDFQUEUE, *WDFREQUEST, *WDFWORKITEM, *WDFTIMER, *WDFKEY,
    *WDFDRIVER, *WDFCMRESLIST, *PWDFDEVICE_INIT, *PDRIVER_OBJECT;
#define TRUE 1
#define FALSE 0
#define MAXULONG 0xffffffffu
#define MAXUSHORT 0xffffu
#define MAXUINT64 UINT64_MAX
#define C_ASSERT(e) _Static_assert(e, #e)
#define UNREFERENCED_PARAMETER(p) ((void)(p))
#define RTL_NUMBER_OF(a) (sizeof(a) / sizeof((a)[0]))
#define FIELD_OFFSET(t, f) ((ULONG)offsetof(t, f))
#define RTL_SIZEOF_THROUGH_FIELD(t, f) (offsetof(t, f) + sizeof(((t *)0)->f))
#define _In_
#define _Inout_opt_
#define _In_reads_bytes_(n)
#define NT_SUCCESS(s) ((s) >= 0)
#define NTS(v) ((NTSTATUS)(v))
#define STATUS_SUCCESS 0
#define STATUS_BUFFER_OVERFLOW NTS(0x80000005)
#define STATUS_INVALID_PARAMETER NTS(0xC000000D)
#define STATUS_INVALID_DEVICE_REQUEST NTS(0xC0000010)
#define STATUS_ACCESS_DENIED NTS(0xC0000022)
#define STATUS_BUFFER_TOO_SMALL NTS(0xC0000023)
#define STATUS_OBJECT_NAME_COLLISION NTS(0xC0000035)
#define STATUS_REVISION_MISMATCH NTS(0xC0000059)
#define STATUS_INSUFFICIENT_RESOURCES NTS(0xC000009A)
#define STATUS_DEVICE_NOT_READY NTS(0xC00000A3)
#define STATUS_IO_TIMEOUT NTS(0xC00000B5)
#define STATUS_NOT_SUPPORTED NTS(0xC00000BB)
#define STATUS_DEVICE_PROTOCOL_ERROR NTS(0xC0000186)
#define STATUS_INVALID_DEVICE_STATE NTS(0xC0000184)
#define STATUS_INVALID_BUFFER_SIZE NTS(0xC0000206)
#define STATUS_DEVICE_BUSY NTS(0x80000011)
#define DECLARE_CONST_UNICODE_STRING(n, s) const UNICODE_STRING n = {sizeof(s) - 2, sizeof(s), s}
#define RtlZeroMemory(p, n) memset((p), 0, (n))
#define RtlFillMemory(p, n, v) memset((p), (v), (n))
#define RtlCopyMemory(d, s, n) memcpy((d), (s), (n))
#define RtlEqualMemory(a, b, n) (!memcmp((a), (b), (n)))
VOID RtlSecureZeroMemory(PVOID P, SIZE_T Length);
static inline LONG InterlockedExchange(volatile LONG *p, LONG v) { return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST); }
static inline LONG InterlockedIncrement(volatile LONG *p) { return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }
static inline LONG InterlockedAdd(volatile LONG *p, LONG v) { return __atomic_add_fetch(p, v, __ATOMIC_SEQ_CST); }
static inline LONG InterlockedCompareExchange(volatile LONG *p, LONG v, LONG c) {
    __atomic_compare_exchange_n(p, &c, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); return c;
}
#define KeAcquireSpinLock(l, i) ((void)(l), (void)(*(i) = 0))
#define KeReleaseSpinLock(l, i) ((void)(l), (void)(i))
#define CTL_CODE(t, f, m, a) (((t) << 16) | ((a) << 14) | ((f) << 2) | (m))
#define FILE_DEVICE_UNKNOWN 0x22u
#define FILE_DEVICE_BUS_EXTENDER 0x2au
#define FILE_DEVICE_SECURE_OPEN 0x100u
#define METHOD_BUFFERED 0u
#define FILE_ANY_ACCESS 0u
#define FILE_READ_ACCESS 1u
#define KEY_READ 1u
#define KEY_WRITE 2u
#define REG_BINARY 3u
#define PLUGPLAY_REGKEY_DEVICE 1u
#define BCRYPT_USE_SYSTEM_PREFERRED_RNG 2u
NTSTATUS BCryptGenRandom(PVOID A, PUCHAR Buffer, ULONG Length, ULONG Flags);

/* bthxddi.h */
enum { ScoSupportNone, ScoSupportHCI, ScoSupportHCIBypass };
enum { HciPacketCommand = 1, HciPacketAclData = 2, HciPacketScoData = 3, HciPacketEvent = 4 };
#define BTHX_DDI_VERSION_1 0x0100u
typedef struct { ULONG Version; } BTHX_VERSION, *PBTHX_VERSION;
typedef struct { ULONG MaxAclTransferInSize, ScoSupport, MaxScoChannels; BOOLEAN IsDeviceIdleCapable, IsDeviceWakeCapable; } BTHX_CAPABILITIES, *PBTHX_CAPABILITIES;
typedef struct { ULONG DataLen; UCHAR Type; UCHAR Data[1]; } BTHX_HCI_READ_WRITE_CONTEXT, *PBTHX_HCI_READ_WRITE_CONTEXT;
#define IOCTL_BTHX_GET_VERSION 1u
#define IOCTL_BTHX_SET_VERSION 2u
#define IOCTL_BTHX_QUERY_CAPABILITIES 3u
#define IOCTL_BTHX_WRITE_HCI 4u
#define IOCTL_BTHX_READ_HCI 5u

/* wdf.h */
typedef enum { WdfPowerDeviceD0 = 1, WdfPowerDeviceD3 = 4 } WDF_POWER_DEVICE_STATE;
typedef enum { PowerActionNone, PowerActionSleep, PowerActionHibernate, PowerActionShutdownOff } POWER_ACTION;
enum { WdfFalse, WdfTrue }; enum { KernelMode, UserMode }; enum { WdfExecutionLevelPassive = 1 };
enum { WdfIoQueueDispatchSequential = 1, WdfIoQueueDispatchManual = 3 };
typedef NTSTATUS DRIVER_INITIALIZE(PDRIVER_OBJECT, PUNICODE_STRING);
typedef NTSTATUS EVT_WDF_DRIVER_DEVICE_ADD(WDFDRIVER, PWDFDEVICE_INIT);
typedef NTSTATUS EVT_WDF_DEVICE_PREPARE_HARDWARE(WDFDEVICE, WDFCMRESLIST, WDFCMRESLIST);
typedef NTSTATUS EVT_WDF_DEVICE_RELEASE_HARDWARE(WDFDEVICE, WDFCMRESLIST);
typedef NTSTATUS EVT_WDF_DEVICE_D0_ENTRY(WDFDEVICE, WDF_POWER_DEVICE_STATE);
typedef NTSTATUS EVT_WDF_DEVICE_D0_EXIT(WDFDEVICE, WDF_POWER_DEVICE_STATE);
typedef VOID EVT_WDF_TIMER(WDFTIMER);
typedef VOID EVT_WDF_WORKITEM(WDFWORKITEM);
typedef VOID EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL(WDFQUEUE, WDFREQUEST, size_t, size_t, ULONG);
typedef EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL;
typedef struct { ULONG ExecutionLevel; PVOID ParentObject; } WDF_OBJECT_ATTRIBUTES;
typedef struct { EVT_WDF_TIMER *Fn; ULONG Period; BOOLEAN AutomaticSerialization, UseHighResolutionTimer; ULONG TolerableDelay; } WDF_TIMER_CONFIG;
typedef struct { EVT_WDF_WORKITEM *Fn; BOOLEAN AutomaticSerialization; } WDF_WORKITEM_CONFIG;
typedef struct { ULONG Dispatch, PowerManaged; EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL *EvtIoDeviceControl, *EvtIoInternalDeviceControl; } WDF_IO_QUEUE_CONFIG;
typedef struct {
    EVT_WDF_DEVICE_PREPARE_HARDWARE *EvtDevicePrepareHardware; EVT_WDF_DEVICE_RELEASE_HARDWARE *EvtDeviceReleaseHardware;
    EVT_WDF_DEVICE_D0_ENTRY *EvtDeviceD0Entry; EVT_WDF_DEVICE_D0_EXIT *EvtDeviceD0Exit;
} WDF_PNPPOWER_EVENT_CALLBACKS;
typedef struct { EVT_WDF_DRIVER_DEVICE_ADD *Add; } WDF_DRIVER_CONFIG;
#define WDF_NO_OBJECT_ATTRIBUTES NULL
#define WDF_NO_HANDLE NULL
#define WDF_REL_TIMEOUT_IN_MS(ms) (-(LONGLONG)(ms) * 10000)
#define WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(T, F) static T *F(WDFDEVICE D);
#define WDF_OBJECT_ATTRIBUTES_INIT(a) memset((a), 0, sizeof(*(a)))
#define WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(a, T) memset((a), 0, sizeof(*(a)))
#define WDF_PNPPOWER_EVENT_CALLBACKS_INIT(c) memset((c), 0, sizeof(*(c)))
#define WDF_TIMER_CONFIG_INIT(c, f) (memset((c), 0, sizeof(*(c))), (c)->Fn = (f))
#define WDF_WORKITEM_CONFIG_INIT(c, f) (memset((c), 0, sizeof(*(c))), (c)->Fn = (f))
#define WDF_IO_QUEUE_CONFIG_INIT(c, d) (memset((c), 0, sizeof(*(c))), (c)->Dispatch = (d))
#define WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE WDF_IO_QUEUE_CONFIG_INIT
#define WDF_DRIVER_CONFIG_INIT(c, f) ((c)->Add = (f))
NTSTATUS WdfDriverCreate(PDRIVER_OBJECT D, PUNICODE_STRING R, PVOID A, WDF_DRIVER_CONFIG *C, PVOID H);
NTSTATUS WdfDeviceCreate(PWDFDEVICE_INIT *Init, WDF_OBJECT_ATTRIBUTES *A, WDFDEVICE *Device);
NTSTATUS WdfTimerCreate(WDF_TIMER_CONFIG *C, WDF_OBJECT_ATTRIBUTES *A, WDFTIMER *Timer);
BOOLEAN WdfTimerStart(WDFTIMER T, LONGLONG Due); BOOLEAN WdfTimerStop(WDFTIMER T, BOOLEAN Wait);
NTSTATUS WdfWorkItemCreate(WDF_WORKITEM_CONFIG *C, WDF_OBJECT_ATTRIBUTES *A, WDFWORKITEM *W);
VOID WdfWorkItemEnqueue(WDFWORKITEM W); VOID WdfWorkItemFlush(WDFWORKITEM W);
NTSTATUS WdfWaitLockAcquire(WDFWAITLOCK L, PVOID Timeout); VOID WdfWaitLockRelease(WDFWAITLOCK L);
NTSTATUS WdfIoQueueCreate(WDFDEVICE D, WDF_IO_QUEUE_CONFIG *C, PVOID A, WDFQUEUE *Q);
NTSTATUS WdfIoQueueRetrieveNextRequest(WDFQUEUE Q, WDFREQUEST *R);
NTSTATUS WdfRequestForwardToIoQueue(WDFREQUEST R, WDFQUEUE Q);
NTSTATUS WdfRequestRetrieveInputBuffer(WDFREQUEST R, SIZE_T Min, PVOID *P, SIZE_T *Length);
NTSTATUS WdfRequestRetrieveOutputBuffer(WDFREQUEST R, SIZE_T Min, PVOID *P, SIZE_T *Length);
VOID WdfRequestCompleteWithInformation(WDFREQUEST R, NTSTATUS S, ULONG_PTR Information);
VOID WdfIoQueuePurge(WDFQUEUE Q, PVOID F, PVOID C); VOID WdfIoQueuePurgeSynchronously(WDFQUEUE Q);
#define WdfRequestComplete(r, s) WdfRequestCompleteWithInformation((r), (s), 0)
#define WdfRequestGetRequestorMode(r) ((void)(r), KernelMode)
extern WDFDEVICE HostDevice;
#define WdfTimerGetParentObject(t) ((void)(t), HostDevice)
#define WdfWorkItemGetParentObject(w) ((void)(w), HostDevice)
#define WdfIoQueueGetDevice(q) ((void)(q), HostDevice)
#define WdfPdoGetParent(d) (d)
#define WdfPdoInitAllocate(d) ((PWDFDEVICE_INIT)(d))
#define WdfDeviceWdmGetDeviceObject(d) (d)
extern POWER_ACTION systemAction;
#define WdfDeviceGetSystemPowerAction(d) ((void)(d), systemAction)
#define WdfIoQueueStart(q) ((void)(q))
#define WdfIoQueueStopSynchronously(q) ((void)(q))
#define HOST_OK(...) (HostUse(__VA_ARGS__), STATUS_SUCCESS)
static inline void HostUse(const void *A, ...) { (void)A; }
#define WdfPdoInitAssignDeviceID(i, s) HOST_OK(i, s)
#define WdfPdoInitAddHardwareID(i, s) HOST_OK(i, s)
#define WdfPdoInitAddCompatibleID(i, s) HOST_OK(i, s)
#define WdfPdoInitAssignInstanceID(i, s) HOST_OK(i, s)
#define WdfFdoAddStaticChild(d, c) HOST_OK(d, c)
#define WdfDeviceInitAssignSDDLString(i, s) HOST_OK(i, s)
#define WdfDeviceInitAssignName(i, s) HOST_OK(i, s)
#define WdfDeviceCreateSymbolicLink(d, s) HOST_OK(d, s)
#define WdfDeviceInitSetDeviceType(i, t) HostUse(i, t)
#define WdfDeviceInitSetCharacteristics(i, c, r) HostUse(i, c, r)
#define WdfDeviceInitSetPnpPowerEventCallbacks(i, c) HostUse(i, c)
#define WdfDeviceInitFree(i) HostUse(i)
#define WdfObjectDelete(o) HostUse(o)
#define WdfDeviceOpenRegistryKey(d, t, a, o, k) (*(k) = NULL, HostUse(d, t, a, o), STATUS_NOT_SUPPORTED)
#define WdfRegistryAssignValue(k, n, t, l, v) HOST_OK(k, n, t, l, v)
#define WdfRegistryClose(k) HostUse(k)
typedef NTSTATUS HOST_POWER_CALLBACK(LPCGUID, PVOID, ULONG, PVOID);
NTSTATUS PoRegisterPowerSettingCallback(PVOID D, LPCGUID G, HOST_POWER_CALLBACK *F, PVOID C, PVOID *H);
static inline NTSTATUS PoUnregisterPowerSettingCallback(PVOID H) { (void)H; return STATUS_SUCCESS; }
#endif
