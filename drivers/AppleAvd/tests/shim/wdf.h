/* SPDX-License-Identifier: MIT */
/* Minimal KMDF <wdf.h> host shim for compiling and E2E-testing AppleAvd.c. */
#ifndef AVD_SHIM_WDF_H_
#define AVD_SHIM_WDF_H_

#include "ntifs.h"

typedef struct _SHIM_WDF_OBJECT *WDFOBJECT;
typedef struct _SHIM_WDF_DRIVER *WDFDRIVER;
typedef struct _SHIM_WDF_DEVICE *WDFDEVICE;
typedef struct _SHIM_WDF_DEVICE_INIT *PWDFDEVICE_INIT;
typedef struct _SHIM_WDF_QUEUE *WDFQUEUE;
typedef struct _SHIM_WDF_REQUEST *WDFREQUEST;
typedef struct _SHIM_WDF_FILEOBJECT *WDFFILEOBJECT;
typedef void *WDFCMRESLIST;

#define WDF_NO_HANDLE NULL
#define WDF_NO_OBJECT_ATTRIBUTES NULL

typedef enum _WDF_TRI_STATE { WdfFalse = 0, WdfTrue = 1, WdfUseDefault = 2 } WDF_TRI_STATE;
typedef enum _WDF_DEVICE_IO_TYPE { WdfDeviceIoBuffered = 2 } WDF_DEVICE_IO_TYPE;
typedef enum _WDF_FILEOBJECT_CLASS { WdfFileObjectWdfCanUseFsContext2 = 3 } WDF_FILEOBJECT_CLASS;
typedef enum _WDF_IO_QUEUE_DISPATCH_TYPE { WdfIoQueueDispatchParallel = 2 } WDF_IO_QUEUE_DISPATCH_TYPE;
typedef enum _WDF_EXECUTION_LEVEL { WdfExecutionLevelPassive = 2 } WDF_EXECUTION_LEVEL;
typedef enum _WDF_POWER_DEVICE_STATE { WdfPowerDeviceD0 = 1, WdfPowerDeviceD3Final = 5 } WDF_POWER_DEVICE_STATE;
typedef enum _WDF_REQUEST_TYPE {
    WdfRequestTypeRead = 3,
    WdfRequestTypeDeviceControl = 14
} WDF_REQUEST_TYPE;

typedef VOID (*PFN_WDF_OBJECT_CONTEXT_CLEANUP)(WDFOBJECT Object);
typedef NTSTATUS (*PFN_WDF_DRIVER_DEVICE_ADD)(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit);
typedef NTSTATUS (*PFN_WDF_DEVICE_PREPARE_HARDWARE)(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Trans);
typedef NTSTATUS (*PFN_WDF_DEVICE_RELEASE_HARDWARE)(WDFDEVICE Device, WDFCMRESLIST Trans);
typedef NTSTATUS (*PFN_WDF_DEVICE_D0_ENTRY)(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Prev);
typedef NTSTATUS (*PFN_WDF_DEVICE_D0_EXIT)(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target);
typedef VOID (*PFN_WDF_DEVICE_FILE_CREATE)(WDFDEVICE Device, WDFREQUEST Request, WDFFILEOBJECT FileObject);
typedef VOID (*PFN_WDF_FILE_CLOSE)(WDFFILEOBJECT FileObject);
typedef VOID (*PFN_WDF_FILE_CLEANUP)(WDFFILEOBJECT FileObject);
typedef VOID (*PFN_WDF_IO_IN_CALLER_CONTEXT)(WDFDEVICE Device, WDFREQUEST Request);
typedef VOID (*PFN_WDF_IO_QUEUE_IO_DEVICE_CONTROL)(WDFQUEUE Queue, WDFREQUEST Request,
                                                    size_t OutputLen, size_t InputLen, ULONG Code);

typedef struct _WDF_OBJECT_ATTRIBUTES {
    ULONG Size;
    PFN_WDF_OBJECT_CONTEXT_CLEANUP EvtCleanupCallback;
    WDF_EXECUTION_LEVEL ExecutionLevel;
    size_t ContextSize;
} WDF_OBJECT_ATTRIBUTES, *PWDF_OBJECT_ATTRIBUTES;

#define WDF_OBJECT_ATTRIBUTES_INIT(a) do { memset((a), 0, sizeof(*(a))); (a)->Size = (ULONG)sizeof(*(a)); } while (0)
#define WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(a, t) do { WDF_OBJECT_ATTRIBUTES_INIT(a); (a)->ContextSize = sizeof(t); } while (0)

#define WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(type, fn) \
    static inline type *fn(WDFFILEOBJECT obj) { return (type *)ShimWdfGetFileContext(obj); }

PVOID ShimWdfGetFileContext(WDFFILEOBJECT FileObject);

typedef struct _WDF_PNPPOWER_EVENT_CALLBACKS {
    PFN_WDF_DEVICE_PREPARE_HARDWARE EvtDevicePrepareHardware;
    PFN_WDF_DEVICE_RELEASE_HARDWARE EvtDeviceReleaseHardware;
    PFN_WDF_DEVICE_D0_ENTRY EvtDeviceD0Entry;
    PFN_WDF_DEVICE_D0_EXIT EvtDeviceD0Exit;
} WDF_PNPPOWER_EVENT_CALLBACKS;
#define WDF_PNPPOWER_EVENT_CALLBACKS_INIT(p) memset((p), 0, sizeof(*(p)))

typedef struct _WDF_FILEOBJECT_CONFIG {
    PFN_WDF_DEVICE_FILE_CREATE EvtDeviceFileCreate;
    PFN_WDF_FILE_CLOSE EvtFileClose;
    PFN_WDF_FILE_CLEANUP EvtFileCleanup;
    WDF_FILEOBJECT_CLASS FileObjectClass;
    WDF_TRI_STATE AutoForwardCleanupClose;
} WDF_FILEOBJECT_CONFIG;
#define WDF_FILEOBJECT_CONFIG_INIT(c, cr, cl, cu) do { \
    memset((c), 0, sizeof(*(c))); \
    (c)->EvtDeviceFileCreate = (cr); \
    (c)->EvtFileClose = (cl); \
    (c)->EvtFileCleanup = (cu); \
} while (0)

typedef struct _WDF_IO_QUEUE_CONFIG {
    WDF_IO_QUEUE_DISPATCH_TYPE DispatchType;
    WDF_TRI_STATE PowerManaged;
    PFN_WDF_IO_QUEUE_IO_DEVICE_CONTROL EvtIoDeviceControl;
} WDF_IO_QUEUE_CONFIG;
#define WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(q, d) do { memset((q), 0, sizeof(*(q))); (q)->DispatchType = (d); } while (0)

typedef struct _WDF_DRIVER_CONFIG {
    PFN_WDF_DRIVER_DEVICE_ADD EvtDriverDeviceAdd;
} WDF_DRIVER_CONFIG;
#define WDF_DRIVER_CONFIG_INIT(c, fn) do { memset((c), 0, sizeof(*(c))); (c)->EvtDriverDeviceAdd = (fn); } while (0)

typedef struct _WDF_REQUEST_PARAMETERS {
    WDF_REQUEST_TYPE Type;
    struct {
        struct {
            size_t OutputBufferLength;
            size_t InputBufferLength;
            ULONG IoControlCode;
        } DeviceIoControl;
    } Parameters;
} WDF_REQUEST_PARAMETERS;
#define WDF_REQUEST_PARAMETERS_INIT(p) memset((p), 0, sizeof(*(p)))

NTSTATUS WdfDriverCreate(PDRIVER_OBJECT Drv, PCUNICODE_STRING Reg, PWDF_OBJECT_ATTRIBUTES Attrs,
                         WDF_DRIVER_CONFIG *Cfg, WDFDRIVER *Out);
NTSTATUS WdfDeviceInitAssignName(PWDFDEVICE_INIT Init, PCUNICODE_STRING Name);
void WdfDeviceInitSetDeviceType(PWDFDEVICE_INIT Init, ULONG Type);
void WdfDeviceInitSetDeviceClass(PWDFDEVICE_INIT Init, const GUID *Guid);
void WdfDeviceInitSetCharacteristics(PWDFDEVICE_INIT Init, ULONG Chars, BOOLEAN AndOr);
void WdfDeviceInitSetIoType(PWDFDEVICE_INIT Init, WDF_DEVICE_IO_TYPE IoType);
NTSTATUS WdfDeviceInitAssignSDDLString(PWDFDEVICE_INIT Init, PCUNICODE_STRING Sddl);
void WdfDeviceInitSetPnpPowerEventCallbacks(PWDFDEVICE_INIT Init, WDF_PNPPOWER_EVENT_CALLBACKS *Cb);
void WdfDeviceInitSetFileObjectConfig(PWDFDEVICE_INIT Init, WDF_FILEOBJECT_CONFIG *Cfg, PWDF_OBJECT_ATTRIBUTES Attrs);
void WdfDeviceInitSetIoInCallerContextCallback(PWDFDEVICE_INIT Init, PFN_WDF_IO_IN_CALLER_CONTEXT Cb);
NTSTATUS WdfDeviceCreate(PWDFDEVICE_INIT *Init, PWDF_OBJECT_ATTRIBUTES Attrs, WDFDEVICE *Out);
PDEVICE_OBJECT WdfDeviceWdmGetDeviceObject(WDFDEVICE Dev);
PDEVICE_OBJECT WdfDeviceWdmGetPhysicalDevice(WDFDEVICE Dev);
NTSTATUS WdfDeviceCreateSymbolicLink(WDFDEVICE Dev, PCUNICODE_STRING Link);
NTSTATUS WdfDeviceCreateDeviceInterface(WDFDEVICE Dev, const GUID *IfaceGuid, PCUNICODE_STRING RefStr);
NTSTATUS WdfIoQueueCreate(WDFDEVICE Dev, WDF_IO_QUEUE_CONFIG *Cfg, PWDF_OBJECT_ATTRIBUTES Attrs, WDFQUEUE *Out);

void WdfRequestGetParameters(WDFREQUEST Req, WDF_REQUEST_PARAMETERS *Out);
KPROCESSOR_MODE WdfRequestGetRequestorMode(WDFREQUEST Req);
WDFFILEOBJECT WdfRequestGetFileObject(WDFREQUEST Req);
NTSTATUS WdfRequestRetrieveInputBuffer(WDFREQUEST Req, size_t MinLen, PVOID *Buf, size_t *Len);
NTSTATUS WdfRequestRetrieveOutputBuffer(WDFREQUEST Req, size_t MinLen, PVOID *Buf, size_t *Len);
NTSTATUS WdfDeviceEnqueueRequest(WDFDEVICE Dev, WDFREQUEST Req);
void WdfRequestComplete(WDFREQUEST Req, NTSTATUS Status);
void WdfRequestCompleteWithInformation(WDFREQUEST Req, NTSTATUS Status, ULONG_PTR Info);

#endif
