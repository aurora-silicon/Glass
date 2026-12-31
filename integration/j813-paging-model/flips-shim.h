/* SPDX-License-Identifier: MIT */
/* WDK basics for the fifth program, flips (item 178-flips): the REAL flip DDIs
 * of km/AppleAgxWddmDisplay.c (SetVidPnSourceAddress, the MPO revisions, the
 * plane-off, the quiesce, the vsync worker) compiled on the host. Only types,
 * constants and primitives; every driver type comes from the driver's own
 * headers, sliced by integration/j813-present-recopy/slicer.py (reused, not
 * changed). The kernel services with observable effects are flips-model.c.
 * Values are d3dkmddi.h's; layouts are not (nothing here crosses a binary
 * boundary). */
#ifndef J813_FLIPS_SHIM_H
#define J813_FLIPS_SHIM_H
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int32_t NTSTATUS, LONG, *PLONG, INT;
typedef uint32_t ULONG, *PULONG, UINT, UINT32, DWORD, ACCESS_MASK;
typedef int64_t LONG64, LONGLONG, *PLONG64;
typedef uint64_t ULONG64, ULONGLONG, UINT64, *PULONG64, D3DGPU_VIRTUAL_ADDRESS;
typedef uint16_t USHORT, WCHAR, UINT16;
typedef uint8_t UCHAR, BOOLEAN, *PUCHAR, UINT8, KIRQL, *PKIRQL;
typedef int8_t CHAR, CCHAR;
typedef void VOID, *PVOID, *HANDLE, **PHANDLE;
typedef uintptr_t ULONG_PTR, *PULONG_PTR, KAFFINITY;
typedef intptr_t LONG_PTR;
typedef size_t SIZE_T, *PSIZE_T;
typedef BOOLEAN *PBOOLEAN;
typedef const WCHAR *PCWSTR;
typedef WCHAR *PWSTR;
typedef ULONG D3DDDI_VIDEO_PRESENT_SOURCE_ID, D3DDDI_VIDEO_PRESENT_TARGET_ID, D3DKMT_HANDLE;
typedef union { struct { ULONG LowPart; LONG HighPart; }; LONGLONG QuadPart; } LARGE_INTEGER, *PLARGE_INTEGER,
    PHYSICAL_ADDRESS, *PPHYSICAL_ADDRESS;
typedef struct { USHORT Length, MaximumLength; WCHAR *Buffer; } UNICODE_STRING, *PUNICODE_STRING;
typedef struct { LONG left, top, right, bottom; } RECT;
typedef ULONG_PTR KSPIN_LOCK, *PKSPIN_LOCK;
typedef struct { int held; } EX_PUSH_LOCK, *PEX_PUSH_LOCK;
typedef struct { void *cookie; } KEVENT, *PKEVENT, FAST_MUTEX, *PFAST_MUTEX, EX_RUNDOWN_REF, *PEX_RUNDOWN_REF,
    KMUTEX, *PKMUTEX, KTIMER, *PKTIMER;
typedef struct _KDPC { void *routine; void *context; } KDPC, *PKDPC, *PRKDPC;
typedef VOID KDEFERRED_ROUTINE(PKDPC Dpc, PVOID Context, PVOID Arg1, PVOID Arg2);
typedef KDEFERRED_ROUTINE *PKDEFERRED_ROUTINE;
typedef enum { NotificationTimer = 0, SynchronizationTimer = 1 } TIMER_TYPE;
typedef enum { NotificationEvent = 0, SynchronizationEvent = 1 } EVENT_TYPE;
typedef enum { LowImportance = 0, MediumImportance = 1, HighImportance = 2 } KDPC_IMPORTANCE;
typedef LONG KPRIORITY;
#define LOW_REALTIME_PRIORITY 16
#define IO_NO_INCREMENT 0
#define IO_VIDEO_INCREMENT 1
#define ARM64_CNTFRQ_EL0 ARM64_SYSREG(3, 3, 14, 0, 0)
typedef struct _IO_WORKITEM *PIO_WORKITEM;
typedef struct _KTHREAD *PKTHREAD;
typedef struct _DEVICE_OBJECT DEVICE_OBJECT, *PDEVICE_OBJECT;
typedef struct _DRIVER_OBJECT DRIVER_OBJECT, *PDRIVER_OBJECT;
typedef struct _EX_TIMER *PEX_TIMER;
void KeInitializeSpinLock(PKSPIN_LOCK lock);
void KeAcquireSpinLock(PKSPIN_LOCK lock, PKIRQL old_irql);
void KeReleaseSpinLock(PKSPIN_LOCK lock, KIRQL old_irql);
void KeInitializeEvent(PKEVENT event, EVENT_TYPE type, BOOLEAN state);
void KeClearEvent(PKEVENT event);
LONG KeSetEvent(PKEVENT event, KPRIORITY increment, BOOLEAN wait);
void KeSetImportanceDpc(PRKDPC dpc, KDPC_IMPORTANCE importance);
BOOLEAN KeInsertQueueDpc(PRKDPC dpc, PVOID arg1, PVOID arg2);
void KeStallExecutionProcessor(ULONG microseconds);
PKTHREAD KeGetCurrentThread(void);
KPRIORITY KeSetPriorityThread(PKTHREAD thread, KPRIORITY priority);
typedef struct _MDL { void *cpu; } MDL, *PMDL;
typedef ULONG_PTR PFN_NUMBER, *PPFN_NUMBER;
typedef enum { MmNonCached = 0, MmCached = 1, MmWriteCombined = 2 } MEMORY_CACHING_TYPE;
typedef enum { CriticalWorkQueue = 0, DelayedWorkQueue = 1 } WORK_QUEUE_TYPE;
typedef struct { uint32_t Data1; uint16_t Data2, Data3; uint8_t Data4[8]; } GUID;
typedef VOID (*PINTERFACE_REFERENCE)(PVOID);
typedef VOID (*PINTERFACE_DEREFERENCE)(PVOID);
typedef struct _INTERFACE { USHORT Size; USHORT Version; PVOID Context;
    PINTERFACE_REFERENCE InterfaceReference; PINTERFACE_DEREFERENCE InterfaceDereference; } INTERFACE, *PINTERFACE;
typedef struct _QUERY_INTERFACE { const GUID *InterfaceType; USHORT Size; USHORT Version; PINTERFACE Interface;
    PVOID InterfaceSpecificData; } QUERY_INTERFACE, *PQUERY_INTERFACE;
typedef BOOLEAN (*PKSYNCHRONIZE_ROUTINE)(PVOID);
typedef VOID (*PWORKER_THREAD_ROUTINE)(PVOID);
typedef struct _WORK_QUEUE_ITEM { PWORKER_THREAD_ROUTINE WorkerRoutine; PVOID Parameter; int Queued; } WORK_QUEUE_ITEM,
    *PWORK_QUEUE_ITEM;
#define ExInitializeWorkItem(i, r, p) ((i)->WorkerRoutine = (r), (i)->Parameter = (p), (i)->Queued = 0)
void ExQueueWorkItem(PWORK_QUEUE_ITEM item, WORK_QUEUE_TYPE type);
typedef VOID (*PEXT_CALLBACK)(PEX_TIMER, PVOID);
PEX_TIMER ExAllocateTimer(PEXT_CALLBACK callback, PVOID context, ULONG attributes);
BOOLEAN ExCancelTimer(PEX_TIMER timer, PVOID parameters);
BOOLEAN ExDeleteTimer(PEX_TIMER timer, BOOLEAN cancel, BOOLEAN wait, PVOID parameters);
BOOLEAN ExSetTimer(PEX_TIMER timer, LONGLONG due, LONGLONG period, PVOID parameters);
void KeInitializeTimerEx(PKTIMER timer, TIMER_TYPE type);
BOOLEAN KeCancelTimer(PKTIMER timer);
void KeInitializeDpc(PRKDPC dpc, PKDEFERRED_ROUTINE routine, PVOID context);
void KeFlushQueuedDpcs(void);
#define EX_TIMER_HIGH_RESOLUTION 0x4u
#define MAXULONG_PTR UINTPTR_MAX
#define YieldProcessor() ((void)0)
#define ARM64_SYSREG(op0, op1, crn, crm, op2) (((op0) << 14) | ((op1) << 11) | ((crn) << 7) | ((crm) << 3) | (op2))
ULONG64 _ReadStatusReg(int reg);
typedef enum { KernelMode = 0, UserMode = 1 } KPROCESSOR_MODE;
NTSTATUS KeDelayExecutionThread(KPROCESSOR_MODE mode, BOOLEAN alertable, PLARGE_INTEGER interval);
void ExInitializeRundownProtection(PEX_RUNDOWN_REF r);
BOOLEAN ExAcquireRundownProtection(PEX_RUNDOWN_REF r);
void ExReleaseRundownProtection(PEX_RUNDOWN_REF r);
void ExWaitForRundownProtectionRelease(PEX_RUNDOWN_REF r);
void ExReInitializeRundownProtection(PEX_RUNDOWN_REF r);
typedef struct _RTL_BITMAP { ULONG SizeOfBitMap; PULONG Buffer; } RTL_BITMAP, *PRTL_BITMAP;
#define PLUGPLAY_REGKEY_DRIVER 2
#define KEY_SET_VALUE 0x0002u
#define KEY_READ 0x20019u
#define KEY_WRITE 0x20006u
#define REG_BINARY 3u
#define REG_DWORD 4u
void RtlInitUnicodeString(PUNICODE_STRING s, PCWSTR text);
NTSTATUS IoOpenDeviceRegistryKey(PDEVICE_OBJECT pdo, ULONG which, ACCESS_MASK access, PHANDLE key);
NTSTATUS ZwSetValueKey(HANDLE key, PUNICODE_STRING name, ULONG index, ULONG type, PVOID data, ULONG size);
NTSTATUS ZwFlushKey(HANDLE key);
NTSTATUS ZwClose(HANDLE h);

/* ---- DXGK (d3dkmddi.h; only the members the flip bodies use) ---- */
typedef struct { UINT Width, Height, Pitch; int ColorFormat; PHYSICAL_ADDRESS PhysicAddress; ULONG TargetId, AcpiId; }
    DXGK_DISPLAY_INFORMATION, *PDXGK_DISPLAY_INFORMATION;
typedef enum { D3DDDIFMT_UNKNOWN = 0, D3DDDIFMT_A8R8G8B8 = 21, D3DDDIFMT_X8R8G8B8 = 22 } D3DDDIFORMAT;
typedef enum { D3DDDI_ROTATION_IDENTITY = 1, D3DDDI_ROTATION_90 = 2, D3DDDI_ROTATION_180 = 3,
    D3DDDI_ROTATION_270 = 4 } D3DDDI_ROTATION;
typedef enum {
    D3DDDI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 = 0,
    D3DDDI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 = 1,
    D3DDDI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020 = 10,
    D3DDDI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 = 12
} D3DDDI_COLOR_SPACE_TYPE;
typedef enum { DXGK_MULTIPLANE_OVERLAY_VIDEO_FRAME_FORMAT_PROGRESSIVE = 0 } DXGK_MULTIPLANE_OVERLAY_VIDEO_FRAME_FORMAT;
typedef enum { DXGK_MULTIPLANE_OVERLAY_STEREO_FORMAT_MONO = 0 } DXGK_MULTIPLANE_OVERLAY_STEREO_FORMAT;
typedef enum { DXGK_MULTIPLANE_OVERLAY_STEREO_FLIP_NONE = 0 } DXGK_MULTIPLANE_OVERLAY_STEREO_FLIP_MODE;
typedef struct { union { struct { UINT VerticalFlip : 1; UINT HorizontalFlip : 1; UINT Reserved : 30; }; UINT Value; }; }
    DXGK_MULTIPLANE_OVERLAY_FLAGS;
typedef struct { union { struct { UINT PreMultipliedAlpha : 1; UINT Reserved : 31; }; UINT Value; }; }
    DXGK_MULTIPLANE_OVERLAY_BLEND;
typedef struct { union { struct { UINT NominalRange : 1; UINT Bt709 : 1; UINT xvYCC : 1; UINT Reserved : 29; }; UINT Value; }; }
    DXGK_MULTIPLANE_OVERLAY_YCbCr_FLAGS;
typedef struct {
    DXGK_MULTIPLANE_OVERLAY_FLAGS Flags;
    RECT SrcRect, DstRect, ClipRect;
    D3DDDI_ROTATION Rotation;
    DXGK_MULTIPLANE_OVERLAY_BLEND Blend;
    UINT NumFilters;
    PVOID pFilters;
    DXGK_MULTIPLANE_OVERLAY_VIDEO_FRAME_FORMAT VideoFrameFormat;
    DXGK_MULTIPLANE_OVERLAY_YCbCr_FLAGS YCbCrFlags;
    DXGK_MULTIPLANE_OVERLAY_STEREO_FORMAT StereoFormat;
    BOOLEAN StereoLeftViewFrame0, StereoBaseViewFrame0;
    DXGK_MULTIPLANE_OVERLAY_STEREO_FLIP_MODE StereoFlipMode;
    UINT StretchQuality;
} DXGK_MULTIPLANE_OVERLAY_ATTRIBUTES;
typedef struct {
    DXGK_MULTIPLANE_OVERLAY_FLAGS Flags;
    RECT SrcRect, DstRect, ClipRect;
    D3DDDI_ROTATION Rotation;
    DXGK_MULTIPLANE_OVERLAY_BLEND Blend;
    UINT DirtyRectCount;
    RECT *pDirtyRects;
    D3DDDI_COLOR_SPACE_TYPE ColorSpaceType;
    UINT StretchQuality;
    UINT SDRWhiteLevel;
} DXGK_MULTIPLANE_OVERLAY_ATTRIBUTES3;
typedef enum { DXGK_INTERRUPT_CRTC_VSYNC = 3, DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY = 7,
    DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2 = 10 } DXGK_INTERRUPT_TYPE;
typedef struct { union { struct { UINT PostPresentNeeded : 1; UINT Reserved : 31; }; UINT Value; }; }
    DXGKCB_NOTIFY_MPO_VSYNC_FLAGS;
typedef struct { DWORD LayerIndex; ULONGLONG PresentId; DXGKCB_NOTIFY_MPO_VSYNC_FLAGS Flags; }
    DXGK_MULTIPLANE_OVERLAY_VSYNC_INFO2;
typedef struct { DWORD LayerIndex; BOOLEAN Enabled; PHYSICAL_ADDRESS PhysicalAddress;
    DXGK_MULTIPLANE_OVERLAY_ATTRIBUTES PlaneAttributes; } DXGK_MULTIPLANE_OVERLAY_VSYNC_INFO;
typedef struct _DXGKARGCB_NOTIFY_INTERRUPT_DATA {
    DXGK_INTERRUPT_TYPE InterruptType;
    union {
        struct { D3DDDI_VIDEO_PRESENT_TARGET_ID VidPnTargetId; PHYSICAL_ADDRESS PhysicalAddress;
                 UINT PhysicalAdapterMask; } CrtcVsync;
        struct { D3DDDI_VIDEO_PRESENT_TARGET_ID VidPnTargetId; UINT PhysicalAdapterMask;
                 UINT MultiPlaneOverlayVsyncInfoCount; DXGK_MULTIPLANE_OVERLAY_VSYNC_INFO *pMultiPlaneOverlayVsyncInfo; }
            CrtcVsyncWithMultiPlaneOverlay;
        struct { D3DDDI_VIDEO_PRESENT_TARGET_ID VidPnTargetId; UINT PhysicalAdapterMask;
                 UINT MultiPlaneOverlayVsyncInfoCount; DXGK_MULTIPLANE_OVERLAY_VSYNC_INFO2 *pMultiPlaneOverlayVsyncInfo;
                 ULONGLONG GpuFrequency; ULONGLONG GpuClockCounter; } CrtcVsyncWithMultiPlaneOverlay2;
    };
    struct { UINT ValidPhysicalAdapterMask : 1; UINT Reserved : 31; } Flags;
} DXGKARGCB_NOTIFY_INTERRUPT_DATA;
typedef struct _DXGKRNL_INTERFACE {
    ULONG Size; ULONG Version; HANDLE DeviceHandle;
    VOID (*DxgkCbNotifyInterrupt)(HANDLE, const DXGKARGCB_NOTIFY_INTERRUPT_DATA *);
    BOOLEAN (*DxgkCbQueueDpc)(HANDLE);
    NTSTATUS (*DxgkCbSynchronizeExecution)(HANDLE, PKSYNCHRONIZE_ROUTINE, PVOID, ULONG, PBOOLEAN);
} DXGKRNL_INTERFACE, *PDXGKRNL_INTERFACE;
typedef struct { union { struct { UINT ModeChange : 1; UINT FlipImmediate : 1; UINT FlipOnNextVSync : 1;
    UINT FlipStereo : 1; UINT FlipStereoTemporaryMono : 1; UINT FlipStereoPreferRight : 1;
    UINT SharedPrimaryTransition : 1; UINT IndependentFlipExclusive : 1; UINT MoveFlip : 1; UINT Reserved : 23; };
    UINT Value; }; } DXGK_SETVIDPNSOURCEADDRESS_FLAGS;
typedef struct { D3DDDI_VIDEO_PRESENT_SOURCE_ID VidPnSourceId; UINT PrimarySegment; PHYSICAL_ADDRESS PrimaryAddress;
    HANDLE hAllocation; UINT ContextCount; HANDLE Context[7]; DXGK_SETVIDPNSOURCEADDRESS_FLAGS Flags; UINT Duration;
    UINT DriverPrivateDataSize; PVOID pDriverPrivateData; } DXGKARG_SETVIDPNSOURCEADDRESS;
/* The base revision (WDDM 2.1-visible) and MPO3. */
typedef struct { UINT LayerIndex; BOOLEAN Enabled; HANDLE hAllocation; UINT AllocationSegment;
    PHYSICAL_ADDRESS AllocationAddress; DXGK_MULTIPLANE_OVERLAY_ATTRIBUTES PlaneAttributes; }
    DXGK_MULTIPLANE_OVERLAY_PLANE;
typedef struct { D3DDDI_VIDEO_PRESENT_SOURCE_ID VidPnSourceId; DXGK_SETVIDPNSOURCEADDRESS_FLAGS Flags; UINT PlaneCount;
    const DXGK_MULTIPLANE_OVERLAY_PLANE *pPlanes; UINT Duration; } DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY;
typedef struct { union { struct { UINT Enabled : 1; UINT FlipImmediate : 1; UINT FlipOnNextVSync : 1;
    UINT SharedPrimaryTransition : 1; UINT IndependentFlipExclusive : 1; UINT FlipImmediateNoTearing : 1;
    UINT Reserved : 26; }; UINT Value; }; } DXGK_PLANE_SPECIFIC_INPUT_FLAGS;
typedef struct { union { struct { UINT FlipConvertedToImmediate : 1; UINT Reserved : 31; }; UINT Value; }; }
    DXGK_PLANE_SPECIFIC_OUTPUT_FLAGS;
typedef struct { union { struct { UINT FlipStereo : 1; UINT FlipStereoTemporaryMono : 1; UINT FlipStereoPreferRight : 1;
    UINT RetryAtLowerIrql : 1; UINT Reserved : 28; }; UINT Value; }; } DXGK_SETVIDPNSOURCEADDRESS_INPUT_FLAGS;
typedef struct { union { struct { UINT PrePresentNeeded : 1; UINT HwFlipQueueDrainNeeded : 1; UINT Reserved : 30; };
    UINT Value; }; } DXGK_SETVIDPNSOURCEADDRESS_OUTPUT_FLAGS;
typedef struct { HANDLE hContext; UINT SegmentId; PHYSICAL_ADDRESS SegmentAddress; HANDLE hAllocation; }
    DXGK_PRIMARYCONTEXTDATA;
typedef struct { UINT LayerIndex; ULONGLONG PresentId; DXGK_PLANE_SPECIFIC_INPUT_FLAGS InputFlags;
    DXGK_PLANE_SPECIFIC_OUTPUT_FLAGS OutputFlags; LONG MaxImmediateFlipLine; UINT ContextCount;
    DXGK_PRIMARYCONTEXTDATA **ppContextData; UINT DriverPrivateDataSize; PVOID pDriverPrivateData;
    DXGK_MULTIPLANE_OVERLAY_ATTRIBUTES3 PlaneAttributes; } DXGK_MULTIPLANE_OVERLAY_PLANE3;
typedef struct { UINT Reserved; } DXGK_MULTIPLANE_OVERLAY_POST_COMPOSITION, DXGK_HDR_METADATA;
typedef struct { D3DDDI_VIDEO_PRESENT_SOURCE_ID VidPnSourceId; DXGK_SETVIDPNSOURCEADDRESS_INPUT_FLAGS InputFlags;
    DXGK_SETVIDPNSOURCEADDRESS_OUTPUT_FLAGS OutputFlags; UINT PlaneCount; DXGK_MULTIPLANE_OVERLAY_PLANE3 **ppPlanes;
    DXGK_MULTIPLANE_OVERLAY_POST_COMPOSITION *pPostComposition; UINT Duration; DXGK_HDR_METADATA *pHDRMetaData;
    ULONGLONG TargetFlipTime; } DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY3;

#define TRUE 1
#define FALSE 0
#define CONST const
#define NTAPI
#define FORCEINLINE static inline
#define __forceinline inline
#define _Use_decl_annotations_
#define _In_
#define _In_opt_
#define _Out_
#define _Out_opt_
#define _Inout_
#define _Inout_opt_
#define _Outptr_
#define _Outptr_result_maybenull_
#define _In_reads_(x)
#define _Out_writes_(x)
#define _In_reads_bytes_(x)
#define _Out_writes_bytes_(x)
#define _Out_writes_to_(x, y)
#define _Inout_updates_(x)
#define _Inout_updates_opt_(x)
#define _Out_writes_opt_(x)
#define _In_reads_opt_(x)
#define _Out_writes_all_(x)
#define _Inout_updates_bytes_(x)
#define _Out_writes_bytes_opt_(x)
#define _In_range_(a, b)
#define _Out_range_(a, b)
#define _Ret_maybenull_
#define _Post_satisfies_(x)
#define _Requires_lock_held_(x)
#define _Acquires_lock_(x)
#define _Releases_lock_(x)
#define _IRQL_requires_(x)
#define _IRQL_requires_max_(x)
#define _Must_inspect_result_
#define _Function_class_(x)
#define _When_(x, y)
#define _Success_(x)
#define _Field_size_(x)
#define _Field_size_bytes_(x)
#define _Interlocked_operand_
#define DECLSPEC_ALIGN(x) __attribute__((aligned(x)))
#define UNREFERENCED_PARAMETER(x) ((void)(x))
#define NT_SUCCESS(s) ((NTSTATUS)(s) >= 0)
#define FIELD_OFFSET(t, f) ((LONG)offsetof(t, f))
#define RTL_NUMBER_OF(a) (sizeof(a) / sizeof((a)[0]))
#define ARRAYSIZE(a) RTL_NUMBER_OF(a)
#define RTL_SIZEOF_THROUGH_FIELD(t, f) (offsetof(t, f) + sizeof(((t *)0)->f))
#define RtlZeroMemory(p, n) memset((p), 0, (n))
#define RtlCopyMemory memcpy
#define RtlFillMemory(p, n, v) memset((p), (v), (n))
#define PASSIVE_LEVEL 0
#define APC_LEVEL 1
#define DISPATCH_LEVEL 2
#define HARNESS_DIRQL 12
#define POOL_FLAG_NON_PAGED 0x40ull
#define POOL_FLAG_PAGED 0x100ull
#define MAXLONG 0x7fffffffL
#define MAXULONG 0xffffffffUL
#define MAXLONG64 INT64_MAX

#define STATUS_SUCCESS ((NTSTATUS)0x00000000L)
#define STATUS_PENDING ((NTSTATUS)0x00000103L)
#define STATUS_TIMEOUT ((NTSTATUS)0x00000102L)
#define STATUS_DEVICE_BUSY ((NTSTATUS)0x80000011L)
#define STATUS_UNSUCCESSFUL ((NTSTATUS)0xC0000001L)
#define STATUS_DEVICE_REMOVED ((NTSTATUS)0xC00002B6L)
#define STATUS_NOT_IMPLEMENTED ((NTSTATUS)0xC0000002L)
#define STATUS_INVALID_HANDLE ((NTSTATUS)0xC0000008L)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xC000000DL)
#define STATUS_NO_MEMORY ((NTSTATUS)0xC0000017L)
#define STATUS_ACCESS_DENIED ((NTSTATUS)0xC0000022L)
#define STATUS_BUFFER_TOO_SMALL ((NTSTATUS)0xC0000023L)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xC000009AL)
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xC00000BBL)
#define STATUS_INTERNAL_ERROR ((NTSTATUS)0xC00000E5L)
#define STATUS_INVALID_DEVICE_STATE ((NTSTATUS)0xC0000184L)
#define STATUS_DEVICE_NOT_READY ((NTSTATUS)0xC00000A3L)
#define STATUS_DEVICE_HARDWARE_ERROR ((NTSTATUS)0xC0000483L)
#define STATUS_DEVICE_PROTOCOL_ERROR ((NTSTATUS)0xC0000186L)
#define STATUS_DRIVER_INTERNAL_ERROR ((NTSTATUS)0xC0000183L)
#define STATUS_RETRY ((NTSTATUS)0xC000022DL)
#define STATUS_GRAPHICS_PRESENT_OCCLUDED ((NTSTATUS)0xC01E0006L)
#define STATUS_GRAPHICS_GPU_EXCEPTION_ON_DEVICE ((NTSTATUS)0xC01E0200L)
#define STATUS_GRAPHICS_INVALID_FREQUENCY ((NTSTATUS)0xC01E0315L)
#define STATUS_DEVICE_CONFIGURATION_ERROR ((NTSTATUS)0xC0000182L)

/* 178-flipswitch: the fresh reader's interleaving hook (its scratch patch, taken as it was): another thread's
 * steps run once, just before one interlocked compare-exchange on hk_addr (after hk_skip such operations on it).
 * hk_fn is cleared before it runs, so a step may re-arm it. Unarmed (hk_fn NULL) it changes nothing. */
static volatile const void *hk_addr;
static int hk_skip;
static void (*hk_fn)(void);
static int hk_fired;
static inline void hk(volatile const void *p)
{
    if (hk_fn != NULL && p == hk_addr) {
        if (hk_skip > 0) { hk_skip--; return; }
        void (*f)(void) = hk_fn;
        hk_fn = NULL;
        hk_fired++;
        f();
    }
}
/* Interlocked primitives: the model is single-threaded, the semantics exact. */
static inline LONG InterlockedExchange(volatile LONG *p, LONG v) { LONG o = *p; *p = v; return o; }
static inline LONG InterlockedIncrement(volatile LONG *p) { return ++*p; }
static inline LONG InterlockedDecrement(volatile LONG *p) { return --*p; }
static inline LONG InterlockedAdd(volatile LONG *p, LONG v) { return *p += v; }
static inline LONG InterlockedExchangeAdd(volatile LONG *p, LONG v) { LONG o = *p; *p += v; return o; }
static inline LONG InterlockedCompareExchange(volatile LONG *p, LONG v, LONG c) { hk(p); LONG o = *p; if (o == c) *p = v; return o; }
static inline LONG InterlockedOr(volatile LONG *p, LONG v) { LONG o = *p; *p |= v; return o; }
static inline LONG InterlockedAnd(volatile LONG *p, LONG v) { LONG o = *p; *p &= v; return o; }
static inline LONG64 InterlockedExchange64(volatile LONG64 *p, LONG64 v) { LONG64 o = *p; *p = v; return o; }
static inline LONG64 InterlockedIncrement64(volatile LONG64 *p) { return ++*p; }
static inline LONG64 InterlockedDecrement64(volatile LONG64 *p) { return --*p; }
static inline LONG64 InterlockedAdd64(volatile LONG64 *p, LONG64 v) { return *p += v; }
static inline LONG64 InterlockedExchangeAdd64(volatile LONG64 *p, LONG64 v) { LONG64 o = *p; *p += v; return o; }
static inline LONG64 InterlockedCompareExchange64(volatile LONG64 *p, LONG64 v, LONG64 c) { hk(p); LONG64 o = *p; if (o == c) *p = v; return o; }
static inline PVOID InterlockedExchangePointer(PVOID volatile *p, PVOID v) { PVOID o = *p; *p = v; return o; }
static inline PVOID InterlockedCompareExchangePointer(PVOID volatile *p, PVOID v, PVOID c) { PVOID o = *p; if (o == c) *p = v; return o; }
#define KeMemoryBarrier() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#define ReadNoFence(p) (*(volatile LONG *)(p))
#define ReadNoFence64(p) (*(volatile LONG64 *)(p))

/* Kernel services with observable effects: flips-model.c. */
void KeEnterCriticalRegion(void);
void KeLeaveCriticalRegion(void);
void ExAcquirePushLockExclusive(EX_PUSH_LOCK *lock);
void ExReleasePushLockExclusive(EX_PUSH_LOCK *lock);
void ExAcquirePushLockShared(EX_PUSH_LOCK *lock);
void ExReleasePushLockShared(EX_PUSH_LOCK *lock);
KIRQL KeGetCurrentIrql(void);
LARGE_INTEGER KeQueryPerformanceCounter(PLARGE_INTEGER frequency);
ULONG64 KeQueryInterruptTime(void);
void *ExAllocatePool2(ULONG64 flags, SIZE_T bytes, ULONG tag);
void ExFreePoolWithTag(void *p, ULONG tag);
void ExFreePool(void *p);
#endif
