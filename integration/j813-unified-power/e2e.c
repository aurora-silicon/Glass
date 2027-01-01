/* SPDX-License-Identifier: MIT */
/*
 * J813 unified owner, its ending paths (run.py lists the extracted bodies).
 *
 * Actual bodies: AddDevice, the unified backend start and the unified arm's
 * consumption, the lifecycle start-failure record, Stop (unified and the G14
 * entry: submission drain, AgxwStopGpuDevice), the retained-stop finalize,
 * Remove, SetPowerState with G17 render suspend / GPU-off (agx3_boot_gpu_off,
 * stop_confirm, AgxwG17OnPowerState IRQ silence+FIFO drain+disarm, PMGR_GFX /
 * PMGR_GPX power_off_domain) and the DMA fail-stop quiesce, AppleDisplay's
 * SetPowerState (AppleDisplayAsync.c, direct-session build), its embedded
 * remove and J813 inventory claim (file-static), the J813 owner's active /
 * panel-power / panel-on / suspend entries, and the unified preflight
 * (AgxwUnifiedPreflight + compiled AppleDisplayDirectCore.c + agxw_profile.c +
 * agxw_unified_resources.c + admission/noprod/lifecycle/tdr cores).
 *
 * Modelled here: dxgkrnl (GetDeviceInformation hands the 16-entry J813 memory
 * list + 2 G17 mailbox interrupts), the registry, the G17 ASC + PMGR_GFX /
 * PMGR_GPX hardware registers, hardware I2A FIFO drain, DCP session, and every
 * G14 entry. Every G14 ASC/RTKit/PMGR/DCP-RTKit entry AND any GFX/GFX1 MMIO
 * touch after PMGR_GFX is powered off increments `hw_touches` and names itself
 * in the trace.
 */
#include <assert.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "agxw_contract.h"
#include "agxw_diagnostics.h"
#include "agxw_profile.h"
#include "agxw_unified_admission.h"
#include "agxw_unified_resources.h"
#include "agxw_agx3_boot.h"
#include "agxw_kmd_wait.h"
#include "agxw_lifecycle.h"
#include "agxw_tdr_policy.h"
#include "../../include/AppleMemoryFloorInterface.h"

/* ---- Windows types and services ------------------------------------------------- */
typedef int32_t NTSTATUS;
typedef int32_t LONG;
typedef int64_t LONG64, LONGLONG;
typedef uint64_t ULONGLONG, ULONG_PTR, ULONG64;
typedef uint32_t ULONG, UINT, *PULONG;
typedef uint8_t BOOLEAN, UCHAR, *PBOOLEAN, *PUCHAR;
typedef void VOID, *PVOID;
typedef size_t SIZE_T;
typedef const wchar_t *PCWSTR;
typedef ULONG D3DDDI_VIDEO_PRESENT_TARGET_ID;
typedef int EX_PUSH_LOCK, KSPIN_LOCK, FAST_MUTEX, KEVENT, KTIMER, KDPC;
typedef struct { int64_t QuadPart; } LARGE_INTEGER, PHYSICAL_ADDRESS;
typedef struct _LIST_ENTRY { struct _LIST_ENTRY *Flink, *Blink; } LIST_ENTRY;
typedef struct { void (*Routine)(PVOID); PVOID Parameter; } WORK_QUEUE_ITEM;
typedef struct { int unused; } DEVICE_OBJECT, *PDEVICE_OBJECT;
typedef uint16_t USHORT;
#define CmResourceTypeInterrupt 2
#define CmResourceTypeMemory 3
/* The WDK's packed layout (20-byte descriptors after a 20-byte header): the
 * preflight's resource walk reads the list's bytes (RESOURCE-WALK-FAILURES.md). */
#pragma pack(push, 4)
typedef struct {
    UCHAR Type, ShareDisposition;
    USHORT Flags;
    union { struct { LARGE_INTEGER Start; ULONG Length; } Memory;
            struct { ULONG Level, Vector; uint64_t Affinity; } Interrupt; } u;
} CM_PARTIAL_RESOURCE_DESCRIPTOR, *PCM_PARTIAL_RESOURCE_DESCRIPTOR;
typedef struct {
    USHORT Version, Revision;
    ULONG Count;
    CM_PARTIAL_RESOURCE_DESCRIPTOR PartialDescriptors[AGXW_UNIFIED_RESOURCES + 3u];
} CM_PARTIAL_RESOURCE_LIST, *PCM_PARTIAL_RESOURCE_LIST;
typedef struct { int InterfaceType; ULONG BusNumber; CM_PARTIAL_RESOURCE_LIST PartialResourceList; }
    CM_FULL_RESOURCE_DESCRIPTOR;
typedef struct { ULONG Count; CM_FULL_RESOURCE_DESCRIPTOR List[1]; } CM_RESOURCE_LIST, *PCM_RESOURCE_LIST;
#pragma pack(pop)
_Static_assert(sizeof(CM_PARTIAL_RESOURCE_DESCRIPTOR) == 20 &&
               offsetof(CM_RESOURCE_LIST, List[0].PartialResourceList.PartialDescriptors) == 20,
               "model CM layout is the WDK's");
typedef struct { PCM_RESOURCE_LIST TranslatedResourceList; } DXGK_DEVICE_INFO;
typedef struct {
    ULONG Size;
    PVOID DeviceHandle;
    NTSTATUS (*DxgkCbGetDeviceInformation)(PVOID DeviceHandle, DXGK_DEVICE_INFO *Info);
} DXGKRNL_INTERFACE;
typedef struct { ULONG unused; } DXGK_START_INFO;
typedef struct { ULONG Width, Height, Pitch; LARGE_INTEGER PhysicAddress; } DXGK_DISPLAY_INFORMATION,
    *PDXGK_DISPLAY_INFORMATION;
typedef enum { PowerDeviceUnspecified, PowerDeviceD0, PowerDeviceD1, PowerDeviceD2, PowerDeviceD3 }
    DEVICE_POWER_STATE;
typedef enum { PowerActionNone, PowerActionReserved, PowerActionSleep, PowerActionHibernate,
               PowerActionShutdown, PowerActionShutdownReset, PowerActionShutdownOff,
               PowerActionWarmEject } POWER_ACTION;
#define TRUE 1
#define FALSE 0
#define CONST const
#define FORCEINLINE static inline
#define __forceinline inline
#define _Use_decl_annotations_
#define _In_
#define _In_opt_
#define _Inout_
#define _Out_
#define UNREFERENCED_PARAMETER(x) ((void)(x))
#define NT_SUCCESS(s) ((NTSTATUS)(s) >= 0)
#define STATUS_SUCCESS ((NTSTATUS)0x00000000)
#define STATUS_PENDING ((NTSTATUS)0x00000103)
#define STATUS_DEVICE_BUSY ((NTSTATUS)0x80000011)
#define STATUS_UNSUCCESSFUL ((NTSTATUS)0xC0000001)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xC000000D)
#define STATUS_ACCESS_DENIED ((NTSTATUS)0xC0000022)
#define STATUS_REVISION_MISMATCH ((NTSTATUS)0xC0000059)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xC000009A)
#define STATUS_DEVICE_NOT_READY ((NTSTATUS)0xC00000A3)
#define STATUS_IO_TIMEOUT ((NTSTATUS)0xC00000B5)
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xC00000BB)
#define STATUS_DEVICE_CONFIGURATION_ERROR ((NTSTATUS)0xC0000182)
#define STATUS_DRIVER_INTERNAL_ERROR ((NTSTATUS)0xC0000183)
#define STATUS_INVALID_DEVICE_STATE ((NTSTATUS)0xC0000184)
#define STATUS_PNP_REBOOT_REQUIRED ((NTSTATUS)0xC00002D2)
#define STATUS_DEVICE_HARDWARE_ERROR ((NTSTATUS)0xC0000483)
#define STATUS_GRAPHICS_INVALID_FREQUENCY ((NTSTATUS)0xC01E031EL)
#define PASSIVE_LEVEL 0
#define KernelMode 0
#define IO_NO_INCREMENT 0
#define POOL_FLAG_NON_PAGED 0x40
#define VIDEO_TDR_FAILURE 0x116
#define DISPLAY_ADAPTER_HW_ID 0xFFFFFFFFu
#define DPFLTR_IHVVIDEO_ID 0
#define DPFLTR_INFO_LEVEL 3
#define DPFLTR_ERROR_LEVEL 0
#define FIELD_OFFSET(T, F) offsetof(T, F)
#define RTL_NUMBER_OF(x) (sizeof(x) / sizeof((x)[0]))
#define RTL_SIZEOF_THROUGH_FIELD(T, F) (offsetof(T, F) + sizeof(((T *)0)->F))
#define RtlZeroMemory(p, n) memset((p), 0, (n))
#define RtlCopyMemory(p, q, n) memcpy((p), (q), (n))
#define InitializeListHead(l) ((l)->Flink = (l)->Blink = (l))
#define IsListEmpty(l) ((l)->Flink == (l))
#define _ARM64_BARRIER_SY 0
#define __dsb(x) ((void)(x))

static char events[32768];
static unsigned used, checks, failures, case_checks, case_failures;
static int irql, lock_depth, hw_touches, bugchecks, stall_us;
static unsigned allocs, frees;
static void event(const char *s)
{
    size_t n = strlen(s);
    if (used + n + 2 >= sizeof(events))
        return;
    memcpy(events + used, s, n);
    used += (unsigned)n;
    events[used++] = ' ';
    events[used] = 0;
}
static void touch(const char *what)
{
    char b[96];
    hw_touches++;
    snprintf(b, sizeof(b), "HW:%s", what);
    event(b);
}
static void check(int v, const char *s)
{
    checks++, case_checks++;
    if (!v) {
        failures++, case_failures++;
        fprintf(stderr, "FAIL %s trace=%s\n", s, events);
    }
}
static int has(const char *e) { return strstr(events, e) != NULL; }
static int ordered(const char *a, const char *b)
{
    const char *pa = strstr(events, a), *pb = strstr(events, b);
    return pa != NULL && pb != NULL && pa < pb;
}
static void clear_trace(void) { events[0] = 0, used = 0; }

static LONG InterlockedExchange(volatile LONG *p, LONG v) { LONG o = *p; *p = v; return o; }
static LONG InterlockedIncrement(volatile LONG *p) { return ++*p; }
static LONG InterlockedDecrement(volatile LONG *p) { return --*p; }
static LONG InterlockedOr(volatile LONG *p, LONG v) { LONG o = *p; *p |= v; return o; }
static LONG InterlockedCompareExchange(volatile LONG *p, LONG v, LONG c)
{ LONG o = *p; if (o == c) *p = v; return o; }
static LONG64 InterlockedExchange64(volatile LONG64 *p, LONG64 v) { LONG64 o = *p; *p = v; return o; }
static PVOID InterlockedExchangePointer(PVOID volatile *p, PVOID v) { PVOID o = *p; *p = v; return o; }
static PVOID InterlockedCompareExchangePointer(PVOID volatile *p, PVOID v, PVOID c)
{ PVOID o = *p; if (o == c) *p = v; return o; }
static int KeGetCurrentIrql(void) { return irql; }
static void KeMemoryBarrier(void) {}
static void KeEnterCriticalRegion(void) {}
static void KeLeaveCriticalRegion(void) {}
static void ExAcquirePushLockExclusive(EX_PUSH_LOCK *l) { (void)l; lock_depth++; }
static void ExReleasePushLockExclusive(EX_PUSH_LOCK *l) { (void)l; lock_depth--; }
static void ExAcquirePushLockShared(EX_PUSH_LOCK *l) { (void)l; lock_depth++; }
static void ExReleasePushLockShared(EX_PUSH_LOCK *l) { (void)l; lock_depth--; }
static void ExAcquireFastMutex(FAST_MUTEX *m) { (void)m; lock_depth++; }
static void ExReleaseFastMutex(FAST_MUTEX *m) { (void)m; lock_depth--; }
static void KeStallExecutionProcessor(ULONG us) { stall_us += (int)us; }
static void ExInitializePushLock(EX_PUSH_LOCK *l) { *l = 0; }
static void KeInitializeSpinLock(KSPIN_LOCK *l) { *l = 0; }
static void ExInitializeFastMutex(FAST_MUTEX *m) { *m = 0; }
static void ExInitializeWorkItem(WORK_QUEUE_ITEM *w, void (*r)(PVOID), PVOID p) { w->Routine = r; w->Parameter = p; }
static LONG KeSetEvent(KEVENT *e, LONG inc, BOOLEAN wait) { (void)e, (void)inc, (void)wait; return 0; }
static BOOLEAN KeSetTimer(KTIMER *t, LARGE_INTEGER due, KDPC *d) { (void)t, (void)due, (void)d; return FALSE; }
static LARGE_INTEGER KeQueryPerformanceCounter(LARGE_INTEGER *f)
{ LARGE_INTEGER r = { 0x12345678ll }; if (f) f->QuadPart = 24000000ll; return r; }
static ULONG DbgPrintEx(ULONG c, ULONG l, const char *f, ...) { (void)c, (void)l, (void)f; return 0; }
static void KeBugCheckEx(ULONG code, ULONG_PTR a, ULONG_PTR b, ULONG_PTR c, ULONG_PTR d)
{
    (void)a, (void)b, (void)c, (void)d;
    bugchecks++;
    event(code == VIDEO_TDR_FAILURE ? "BUGCHECK:VIDEO_TDR_FAILURE" : "BUGCHECK");
}

/* ---- the display device ------------------------------------------------------------ */
#define APPLE_DISPLAY_CHILD_UID 0u
#define APPLE_DISPLAY_VIDPN_TARGET_ID 0u
#define APPLE_DISPLAY_VIDPN_SOURCE_COUNT 1
#define APPLE_DISPLAY_CHILD_COUNT 1
#define APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS 0x10u
#define APPLE_DISPLAY_POOL_TAG 9
#define APPLE_DISPLAY_DCP_CLIENT_IBOOT 0u
#define APPLE_DISPLAY_DCP_CLIENT_IOMFB 1u
#define ASI_DISP_OK 0
#define ASI_DIRECT_SESSION_OK 0
#define ASI_DIRECT_S2R_DOMAINS_OFF 2
struct apple_display_runtime_telemetry_v1 { int32_t last_brightness_status; uint32_t sampled; };
typedef struct APPLE_DISPLAY_DEVICE {
    BOOLEAN Started, ScanoutQuiescing, DcpTakeoverActive, BrightnessInterfaceEnabled;
    BOOLEAN BrightnessUpdatePending, ActiveFixed120Enabled, EmbeddedResourceInventoryReady;
    BOOLEAN PostDisplayOwned, InheritedFallbackActive;
    BOOLEAN BlankedForTopologyRelease, Committed, D589CompletionProven;
    FAST_MUTEX DcpRuntimeLock;
    LIST_ENTRY ScanoutList;
    DEVICE_POWER_STATE AdapterPowerState;
    ULONG ActiveRefreshHz, ActiveDcpTimingFps16_16;
    volatile LONG RefreshResumeLastStatus, RefreshResumeRateMismatchCount,
        RefreshResumeSelectedFps16_16, RefreshResumeSuccessCount;
    struct apple_display_runtime_telemetry_v1 RuntimeTelemetry;
    int ScanoutState;
    struct { ULONG stage; } StartTelemetry;
    struct {
        BOOLEAN Present;
        struct {
            BOOLEAN IbootReady, PanelPowered, DcpepReady, BrightnessUpdatePending, Booted,
                IomfbClientOpen;
            ULONG BootStage, DcpClientMode, SelectedTimingFps16_16;
            struct { struct { BOOLEAN booted; } rtkit; } Transport;
        } Rtkit;
    } DcpPlatform;
} APPLE_DISPLAY_DEVICE, *PAPPLE_DISPLAY_DEVICE;
static PAPPLE_DISPLAY_DEVICE AppleDisplayFromContext(PVOID c) { return (PAPPLE_DISPLAY_DEVICE)c; }
/* Every G14 (J414s) DCP RTKit entry is a hardware touch on this owner. */
static BOOLEAN AppleDisplayRtkitPlatformHasCrashed(void *r) { (void)r; touch("dcp-rtkit-hascrashed"); return FALSE; }
static NTSTATUS AppleDisplayRtkitPlatformSetPanelPower(void *r, BOOLEAN on) { (void)r, (void)on; touch("dcp-rtkit-panel-power"); return STATUS_SUCCESS; }
static NTSTATUS AppleDisplayRtkitPlatformQuiesce(void *r) { (void)r; touch("dcp-rtkit-quiesce"); return STATUS_SUCCESS; }
static NTSTATUS AppleDisplayRtkitPlatformBoot(void *r, BOOLEAN f) { (void)r, (void)f; touch("dcp-rtkit-boot"); return STATUS_SUCCESS; }
static ULONG AppleDisplayDcpClientMode(PAPPLE_DISPLAY_DEVICE d) { (void)d; return 0; }
static int asi_disp_j414s_select_fixed_refresh(BOOLEAN a, BOOLEAN b, BOOLEAN c, ULONG d, ULONG *o) { (void)a, (void)b, (void)c, (void)d; *o = 0; touch("j414s-refresh"); return 0; }
static void asi_disp_scanout_state_restore_inherited(int *s) { (void)s; touch("scanout-restore-inherited"); }
static void asi_disp_scanout_state_retire_all(int *s) { (void)s; touch("scanout-retire-all"); }
static NTSTATUS AppleDisplaySetSourceVisibilityLocked(PAPPLE_DISPLAY_DEVICE d, BOOLEAN v) { (void)d, (void)v; event("source-visibility"); return STATUS_SUCCESS; }
static void AppleDisplayCursorFirmwareStateLostLocked(PAPPLE_DISPLAY_DEVICE d, BOOLEAN v) { (void)d, (void)v; touch("cursor-lost"); }
static NTSTATUS AppleDisplayReplayCursorLocked(PAPPLE_DISPLAY_DEVICE d) { (void)d; touch("cursor-replay"); return STATUS_SUCCESS; }
static void AppleDisplayBrightnessMarkPendingLocked(PAPPLE_DISPLAY_DEVICE d) { (void)d; }
static NTSTATUS AppleDisplayBrightnessApplyDesiredLocked(PAPPLE_DISPLAY_DEVICE d) { (void)d; touch("brightness-apply"); return STATUS_SUCCESS; }
static void AppleDisplayRuntimeTelemetrySnapshotLocked(PAPPLE_DISPLAY_DEVICE d, struct apple_display_runtime_telemetry_v1 *s) { (void)d, (void)s; }
static void AppleDisplayPublishRuntimeTelemetry(PAPPLE_DISPLAY_DEVICE d, struct apple_display_runtime_telemetry_v1 *s, BOOLEAN f) { (void)d, (void)s, (void)f; }
static void AppleDisplayWriteDiagValue(PAPPLE_DISPLAY_DEVICE d, const wchar_t *n, ULONG v, BOOLEAN f) { (void)d, (void)n, (void)v, (void)f; }
static void AppleDisplayDrainPresentCallbacks(PAPPLE_DISPLAY_DEVICE d) { (void)d; event("drain-present-callbacks"); }
static const struct asi_dcp_board_config *AppleDisplayDirectPlatformResolveBoard(
    const struct asi_direct_range *memory, SIZE_T count)
{
    return asi_dcp_board_detect_from_windows(memory, count);
}
static void AppleDisplayDirectSetPostOfficeMailbox(uint64_t phys, uint32_t len) { (void)phys, (void)len; }
static void AppleDisplayDirectSetFirmwareProtoOverride(uint32_t ov) { (void)ov; }
static NTSTATUS AppleDisplayDirectIrqPreparePhys(uint64_t phys, SIZE_T len, BOOLEAN po,
                                                 PVOID sync, PVOID ctx)
{ (void)phys, (void)len, (void)po, (void)sync, (void)ctx; return STATUS_SUCCESS; }
static void AppleDisplayDirectIrqAttachDpc(PVOID cb, PVOID ctx) { (void)cb, (void)ctx; }
static void AppleDisplayDirectIrqEnterRuntime(void) {}
static void AppleDisplayDirectOwnerDeliverPending(void) {}
static void AppleDisplayBrightnessRampShutdown(void) {}
/* AppleDisplayRemoveDeviceCommon's internals. On a device whose start never
 * ran (no DCP platform) none of them touches hardware; with the platform
 * present or the device started, the release and final hand-off are touches. */
static void AppleDisplayCursorCloseAdmissionLocked(PAPPLE_DISPLAY_DEVICE d) { (void)d; }
static NTSTATUS AppleDisplayInterfaceCloseAdmission(PAPPLE_DISPLAY_DEVICE d) { (void)d; return STATUS_SUCCESS; }
static void AppleDisplayClosePresentCallback(PAPPLE_DISPLAY_DEVICE d) { (void)d; }
static LONG AppleDisplayInterfaceReferenceCount(PAPPLE_DISPLAY_DEVICE d) { (void)d; return 0; }
static NTSTATUS AppleDisplayPrepareFinalHandoffLocked(PAPPLE_DISPLAY_DEVICE d, BOOLEAN a, BOOLEAN b)
{ (void)a, (void)b; if (d->DcpPlatform.Present || d->Started) touch("display-final-handoff"); return STATUS_SUCCESS; }
static NTSTATUS AppleDisplayStopAsyncConsumers(PAPPLE_DISPLAY_DEVICE d) { (void)d; return STATUS_SUCCESS; }
static NTSTATUS AppleDisplayDcpPlatformRelease(void *p)
{ if (*(BOOLEAN *)p) touch("display-dcp-release"); return STATUS_SUCCESS; }
static void AppleDisplayQuiesceChildConnect(PAPPLE_DISPLAY_DEVICE d) { (void)d; }
static void AppleDisplayUnmapFrameBuffer(PAPPLE_DISPLAY_DEVICE d) { (void)d; }
static BOOLEAN AppleDisplayReleaseAsyncOwner(PAPPLE_DISPLAY_DEVICE d) { (void)d; return TRUE; }

/* The J813 owner (AppleDisplayDirectSessionPlatform.c): its run record and
 * session are modelled; Active/SetPanelPower/PanelOn/Suspend are actual. */
struct asi_direct_owner { int panel_on; };
struct asi_direct_session { int s2r_state; };
struct asi_direct_gate { int unused; };
struct asi_direct_external { int active, pending, cursor_pending; };
typedef struct _DIRECT_SESSION_CONTEXT {
    int S2rEnabled;
    int S2rSavedIrqArmed;
} DIRECT_SESSION_CONTEXT, *PDIRECT_SESSION_CONTEXT;
typedef struct _DIRECT_SESSION_RUN {
    DIRECT_SESSION_CONTEXT C;
    struct asi_direct_gate *Gate;
    struct asi_direct_session *Session;
    BOOLEAN Stopped, Quiescing, Suspended;
    struct asi_direct_owner Owner;
    struct asi_direct_external External;
    struct { int PendingValid; } Cursor;
    volatile LONG Dirty, PendingSwap;
    KEVENT ServiceWakeEvent;
} J813S_RUN, *PDIRECT_SESSION_RUN;
static struct { volatile LONG Armed; } J813sIrq;
static J813S_RUN owner_run;
static struct asi_direct_session owner_session;
static struct asi_direct_gate owner_gate;
static PDIRECT_SESSION_RUN J813sOwner;
static int swaps, ext_swaps;
static void J813sLock(PDIRECT_SESSION_RUN r) { (void)r; lock_depth++; }
static void J813sUnlock(PDIRECT_SESSION_RUN r) { (void)r; lock_depth--; }
static void J813sCursorOnPanelPowerLocked(PDIRECT_SESSION_RUN r, BOOLEAN on) { (void)r, (void)on; }
static void J813sCursorOnSwapCompleteLocked(PDIRECT_SESSION_RUN r) { (void)r; }
static void J813sWriteS2rTelemetry(struct asi_direct_session *s, PDIRECT_SESSION_CONTEXT c) { (void)s, (void)c; }
static int asi_direct_external_settle_cursor(struct asi_direct_external *e) { e->cursor_pending = 0; return 0; }
static int asi_direct_external_panel_power(struct asi_direct_external *e, struct asi_direct_owner *o,
                                           struct asi_direct_gate *g, int on)
{
    (void)e, (void)g;
    ext_swaps++;
    event(on ? "DCP-EXT-SWAP:restore" : "DCP-EXT-SWAP:blank");
    o->panel_on = on;
    return ASI_DIRECT_SESSION_OK;
}
static int asi_direct_owner_panel_power(struct asi_direct_owner *o, struct asi_direct_session *s,
                                      struct asi_direct_gate *g, int on)
{
    (void)s, (void)g;
    swaps++;
    event(on ? "DCP-SWAP:restore" : "DCP-SWAP:blank");
    o->panel_on = on;
    return ASI_DIRECT_SESSION_OK;
}
static NTSTATUS AppleDisplayDirectOwnerResume(void)
{
    if (J813sOwner != NULL) {
        J813sOwner->Suspended = FALSE;
        event("DCP-OWNER:resume");
    }
    return STATUS_SUCCESS;
}
static NTSTATUS AppleDisplayDirectOwnerTryStop(void)
{ if (J813sOwner != NULL) event("owner-trystop"); return STATUS_SUCCESS; }

/* ---- the adapter ------------------------------------------------------------------- */
struct ntasi_asc_message { uint64_t words[2]; };
struct live_table { uint32_t live_count; };
#define AGXW_POOL_TAG 1
#define AGXW_MAILBOX_RING_TAG 2
#define AGXW_APPLICATION_RING_TAG 3
#define AGXW_MAILBOX_RING_CAPACITY 8193u
#define AGXW_APPLICATION_RING_CAPACITY 1025u
#define AGXW_MAILBOX_WORK_ACTIVE 0x1L
#define AGXW_MAILBOX_WORK_CLOSED 0x4L
#define AGXW_DMA_STOP_POLL_LIMIT 2000u
#define AGXW_DMA_STOP_POLL_STALL_US 50u
#define AGXW_START_MODE_FULL 2
#define AGXW_START_MODE_G17_RENDER 4
#define AGXW_ADMISSION_DISPLAY_START 1
#define AGXW_DIAG_PERSIST_LIFECYCLE 1
#define AGXW_SUBMIT_DRAIN_POLL_MS 5
#define AGXW_HW_OK 0
#define NTASI_AGX_QUEUE_FAULT_RESET 4
#define AGXW_J414S_CHIP_ID 0x6020u
#define AGXW_J414S_GPU_GENERATION 14u
#define AGXW_UNIFIED_FIRST_DRAW_LIFT 0x4631334Au
typedef PVOID PEX_TIMER;
typedef struct _AGXW_ADAPTER {
    PDEVICE_OBJECT PhysicalDeviceObject;
    SIZE_T ApertureSegmentSize, UmaDedicatedVramSize;
    uint64_t UserBltAuthSecret;
    volatile LONG TunableDiagnosticsLevel;
    LIST_ENTRY BackingPoolElasticList;
    struct ntasi_asc_message *MailboxRing, *ApplicationRing;
    WORK_QUEUE_ITEM MailboxWorkItem;
    EX_PUSH_LOCK DeviceLock;
    KSPIN_LOCK LegacySchedulerLock;
    FAST_MUTEX DxgkInterruptSynchronizeMutex;
    volatile LONG DxgkInterruptSynchronizeOwner;
    int CompletionStore, HardwareOps;
    struct live_table ContextTable, VmTable, UserUat;
    struct { uint32_t acquired_mask; } HardwareState;
    struct agxw_lifecycle_state Lifecycle;
    struct agxw_adapter_identity Identity;
    APPLE_DISPLAY_DEVICE Display;
    struct agxw_unified_inventory J813UnifiedResources;
    struct agxw_j804_extra_resources J804ExtraResources;
    struct agxw_unified_resource J813LocalPool;
    uint32_t UnifiedProfileId, J813HasLocalPool;
    ULONG J813InterruptCount, J813InterruptLevel[2], J813InterruptVector[2];
    ULONG J813SyncMessageNumber, J813SyncProbeIrqlMask;
    volatile LONG J813IsrIrqlMask, J813SyncProbed;
    volatile LONG G17IrqArmed, G17IrqInBoot, G17GpuOff;
    PUCHAR G17IrqWindows[2];
    BOOLEAN DisplayInitialized, DisplayStarted, J813UnifiedResourcesReady, J813NoGpuProducer;
    BOOLEAN J813UnifiedArmConsumed, J813UnifiedShown, J813UnifiedKept;
    BOOLEAN J813FirstDrawLift, RuntimePmEnabled;
    BOOLEAN TopoBlankInit;
    volatile LONG TopoBlankStopping, TopoBlankExpectedSeq, TopoBlankSeq;
    KTIMER TopoBlankTimer;
    KDPC TopoBlankDpc;
    volatile LONG DisplayVsyncEnabled, DisplayVsyncLegacyEnabled, DisplayVsyncMpoEnabled,
        DisplayVsyncMpo2Enabled;
    PVOID DisplayVsyncTimer;
    PEX_TIMER SchedulerCompletionExTimer, HardwareCompletionPollExTimer;
    volatile LONG DisplayScanoutCallbackRegistered, DisplayVsyncRundownCompleted;
    int DisplayVsyncRundown; /* EX_RUNDOWN_REF */
    struct {
        NTSTATUS (*RegisterPresentCompletion)(PVOID Context, PVOID Callback, PVOID CallbackContext);
        struct { PVOID Context; } InterfaceHeader;
    } DisplayScanoutInterface;
    BOOLEAN Started, Stopping, HardwarePrepared, FirmwareBooted, G17PrimaryWriteContract;
    BOOLEAN PnpRetainedStop, PowerDomainsAcquired, AscCpuStarted, RtkitInitialized,
        InitdataPublished;
    PVOID G17Session, G17PrimaryPool, G17Render;
    int StartMode, StartPolicy;
    const struct agxw_hardware_profile *HardwareProfile;
    struct { ULONG reported_va_bits; } Probe;
    DXGKRNL_INTERFACE DxgkInterface;
    ULONG DxgkInterfaceSize;
    DXGK_START_INFO DxgkStartInfo;
    struct { BOOLEAN active; } GpuPower;
    struct { uint32_t recovery_required; } FirmwareState;
    struct { struct { BOOLEAN booted; } rtkit; } RtkitTransportState;
    int AscTransport;
    volatile LONG SubmitStopping, SubmitInFlight, SubmitDrainRemaining, TdrDeferredAbandon,
        TdrDmaQuiesced, TdrFirmwareHalted, TdrInPlaceRecoveryPrepared, TdrInPlaceRecoveryReady,
        CompletionPoisoned, MailboxPoisoned, PagingPoisoned, MailboxQuiescing,
        MailboxWorkQueued, LifecycleRestartStage, LifecycleRestartStatus, LifecycleOwnerMask,
        LifecycleOwnerPolls, J813UnifiedStopBusy, FirmwareDownCount, FirmwareDownFirstSite,
        AcceptedSubmissionCount, MailboxRingHead, MailboxRingTail, ApplicationRingHead,
        ApplicationRingTail, HardwareCompletionPollWorkQueued,
        HardwareCompletionPollWorkActive, SchedulerDpcActive, SubmissionPublicationInFlight,
        CompletionNotificationDrainOwner, ApplicationCompletionDrainOwner,
        LegacySchedulerDrainOwner, PreemptNotificationDrainOwner, PnpStopAttempts,
        PnpStopSuccesses;
    ULONG J813UnifiedStopStage;
    struct agxw_kmd_wait_record KmdWaits;
    uint32_t UnifiedChipId;
    struct _AGXW_HANDOVER_RECORD *Handover;
    volatile LONG G17HandoverHold;
} AGXW_ADAPTER, *PAGXW_ADAPTER;
#define AGXW_CONTEXT_MAGIC 0x54584347u
typedef struct { ULONG Magic; PAGXW_ADAPTER Adapter; } AGXW_CONTEXT, *PAGXW_CONTEXT;
typedef struct { int unused; } DXGKARG_COMMITVIDPN, DXGKARG_PRESENT, DXGKARG_SETVIDPNSOURCEADDRESS,
    DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY, DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY3;

/* ---- G17 session + render + hardware register model ------------------------------ */
typedef struct _AGXW_G17_SYNC_RX_CTX {
    PAGXW_ADAPTER Adapter;
    uint32_t Role;
    uint64_t Low;
    uint64_t High;
} AGXW_G17_SYNC_RX_CTX;

struct agxw_g17_platform {
    PAGXW_ADAPTER adapter;
    struct agxw_g17_boot boot;
    struct { int raised; } pmc;
    const APPLE_MEMORY_FLOOR_INTERFACE *memory_floor;
};

typedef struct _AGXW_G17R_STATE {
    volatile LONG Lost;
    volatile LONG Outstanding;
    volatile LONG PowerSuspended;
    uint32_t InflightSlot;
    uint32_t PendingCount;
    struct agxw_g17_boot *Boot;
} AGXW_G17R_STATE;

static struct agxw_g17_platform g17_plat;
static AGXW_G17R_STATE g17_render;
static int pmgr_gfx_off, pmgr_gpx_off, pmgr_gpx_pinned_on, pmgr_gfx_refuse_off;
static uint32_t pmgr_gfx_reg, pmgr_gpx_reg;
static int pmgr_writes, irq_syncs, irq_hw_drains[2], irq_cold_disarms, thermal_stops, display_off_calls;
static int thermal_stuck; /* a temperature or PMP worker does not end */
static int pmc_restores, render_poll_pauses, render_resumes;

/* AppleCpuFreqPep's side of the memory speed floor: the GPU's last report. */
static int floor_gpu_works;
static void floor_report(APPLE_MEMORY_FLOOR_UNIT unit, bool working)
{
    check(unit == AppleMemoryFloorGpu, "the graphics driver reports for the GPU only");
    floor_gpu_works = working;
    event(working ? "FLOOR:gpu-works" : "FLOOR:gpu-done");
}
static const APPLE_MEMORY_FLOOR_INTERFACE floor_interface = {
    .Version = APPLE_MEMORY_FLOOR_VERSION, .Size = sizeof(floor_interface), .Report = floor_report };

static struct agxw_g17_platform *AgxwG17SessionPlatform(PAGXW_ADAPTER a)
{ return a != NULL ? (struct agxw_g17_platform *)a->G17Session : NULL; }
static struct agxw_g17_boot *AgxwG17SessionBoot(PAGXW_ADAPTER a)
{ struct agxw_g17_platform *p = AgxwG17SessionPlatform(a); return p != NULL ? &p->boot : NULL; }
static AGXW_G17R_STATE *AgxwG17rState(PAGXW_ADAPTER a)
{ return a != NULL ? (AGXW_G17R_STATE *)a->G17Render : NULL; }
static BOOLEAN AgxwIsSingleAscUnifiedOwner(const AGXW_ADAPTER *a)
{ (void)a; return FALSE; /* J813 is dual-ASC (GFX + GFX1) */ }
static int agxw_g17_pmc_restore(void *pmc) { (void)pmc; pmc_restores++; event("PMC:restore"); return 0; }
static ULONG AgxwG17SessionSocReleaseLocked(PAGXW_ADAPTER a) { (void)a; return 0u; }
static ULONG AgxwG17rSocReleaseLocked(AGXW_G17R_STATE *st) { (void)st; return 0u; }
static void AgxwG17rCancelThermalTimer(AGXW_G17R_STATE *st) { (void)st; event("G17:cancel-thermal-timer"); }
static void AgxwG17RenderService(PAGXW_ADAPTER a) { (void)a; }
int agxw_g17_boot_set_effort(struct agxw_g17_boot *b, uint32_t eff)
{
    if (pmgr_gfx_off) touch("g17-effort-after-pmgr-off");
    b->current_effort = eff;
    event("G17:effort-0");
    return 0;
}
static void AgxwG17rPollLocked(AGXW_G17R_STATE *st) { (void)st; }
static void AgxwG17rNotifyPmpBusy(AGXW_G17R_STATE *st, BOOLEAN busy) { (void)st, (void)busy; }
static void AgxwCompletionPausePollForSuspend(PAGXW_ADAPTER a)
{ (void)a; render_poll_pauses++; event("G17:pause-poll"); }
static NTSTATUS AgxwG17RenderResume(PAGXW_ADAPTER a)
{ (void)a; render_resumes++; event("G17:render-resume"); return STATUS_SUCCESS; }
static BOOLEAN AgxwG17RenderStopThermal(PAGXW_ADAPTER a)
{ (void)a; thermal_stops++; event("G17:stop-thermal"); return !thermal_stuck; }
static void AgxwG17RenderSetDisplayOff(PAGXW_ADAPTER a, BOOLEAN off)
{ (void)a; display_off_calls++; event(off ? "G17:display-off" : "G17:display-on"); }
static void AgxwG17IrqRestart(PAGXW_ADAPTER a)
{ (void)InterlockedExchange(&a->G17IrqArmed, 0); event("IRQ:restart"); }
static void AgxwG17DisarmIrqCold(PAGXW_ADAPTER a)
{ (void)InterlockedExchange(&a->G17IrqArmed, 0); irq_cold_disarms++; event("IRQ:cold-disarm"); }
static void AgxwG17SyncAllMessages(PAGXW_ADAPTER a)
{
    irq_syncs++;
    if (a->G17IrqArmed == 2) event("IRQ:silence-2");
    else if (a->G17IrqArmed == 0) event("IRQ:disarm-0");
    else event("IRQ:sync");
}
/* Last deliveries can still be in the two hardware FIFOs when the power
 * callback returns to dxgkrnl. Model the register side of the real drain,
 * including that the high word consumes the message. */
static uint64_t irq_window[2][0x8840u / 8u];
static unsigned final_rx[2], rx_low[2], sync_busy, sync_closed, sync_attempts;
static int in_sync;
static unsigned rx_role(const volatile void *p, unsigned offset)
{
    for (unsigned r = 0; r < 2; ++r)
        if (p == (const UCHAR *)irq_window[r] + offset) return r;
    touch("wrong-i2a-register");
    return 0;
}
static ULONG READ_REGISTER_ULONG(volatile ULONG *p)
{
    unsigned r = rx_role(p, 0x8114u);
    if (pmgr_gfx_off || !in_sync || g17_plat.boot.retained_stop != 2u)
        touch("illegal-i2a-status-read");
    return final_rx[r] ? 0u : (1u << 17);
}
static ULONG64 READ_REGISTER_ULONG64(volatile ULONG64 *p)
{
    int high = p == &irq_window[0][0x8838 / 8] || p == &irq_window[1][0x8838 / 8];
    unsigned r = rx_role(p, high ? 0x8838u : 0x8830u);
    if (pmgr_gfx_off || !in_sync || !final_rx[r] || rx_low[r] != (unsigned)high)
        touch("illegal-i2a-pop");
    if (high && final_rx[r]) final_rx[r]--;
    rx_low[r] = !high;
    return high ? 0x20 : 0x0042000000000000ULL;
}
static BOOLEAN AgxwIsG18gAdapter(PAGXW_ADAPTER a) { (void)a; return FALSE; }
static void AgxwG17RawRead128(PUCHAR base, uint64_t *low, uint64_t *high)
{ (void)base; (void)low; (void)high; touch("unexpected-g18-read"); }
static BOOLEAN AgxwG17SynchronizedDrainHwOnly(PVOID Context);
static NTSTATUS AgxwSynchronizeDxgkInterrupt(PAGXW_ADAPTER a, BOOLEAN (*cb)(PVOID), PVOID ctx,
                                             ULONG msg, PBOOLEAN ret)
{
    if (cb == AgxwG17SynchronizedDrainHwOnly) {
        AGXW_G17_SYNC_RX_CTX *rx = ctx;
        sync_attempts++;
        if (sync_closed) return STATUS_INVALID_DEVICE_STATE;
        if (sync_busy) { sync_busy--; return STATUS_DEVICE_BUSY; }
        if (rx->Adapter != a || rx->Role >= 2 || msg != a->J813SyncMessageNumber ||
            a->G17IrqArmed != 2) {
            touch("invalid-drain-context");
            return STATUS_INVALID_DEVICE_STATE;
        }
        irq_hw_drains[rx->Role]++;
        event(rx->Role == 0u ? "IRQ:hw-drain-role0" : "IRQ:hw-drain-role1");
    }
    in_sync = 1;
    *ret = cb(ctx);
    in_sync = 0;
    return STATUS_SUCCESS;
}
static void AppleDisplayDirectIrqSilence(void) { event("DCP:silence"); }
static LONG AgxwG17IrqArmedNow(PAGXW_ADAPTER a)
{ (void)a; touch("unexpected-SoC-hold"); return 0; }

/* What can call back into dxgkrnl after a kept exit, modelled as armed
 * producers: the 2 ms completion poll (armed by the start), the scheduler
 * completion timer, the synthesized vsync ExTimer (ControlInterrupt), the
 * display's child-connect timer (QueryChildStatus). */
static int poll_armed, sched_armed, vsync_armed, child_armed, dpc_flushes;
static int vsync_timer_object;
static int present_cb_registered, d590_dxgkcb, vsync_worker_past_gate, notify_after_remove;
static NTSTATUS register_present_completion(PVOID ctx, PVOID cb, PVOID cbctx)
{
    (void)ctx;
    if (cb == NULL && cbctx == NULL) {
        present_cb_registered = 0;
        event("UNREGISTER:present-completion");
    }
    return STATUS_SUCCESS;
}
static void deliver_d590(void)
{ if (present_cb_registered) { d590_dxgkcb++; event("DXGKCB:QueueDpc-from-D590"); } }
static BOOLEAN ExDeleteTimer(PVOID t, BOOLEAN cancel, BOOLEAN wait, PVOID p)
{ (void)cancel, (void)wait, (void)p; if (t == &vsync_timer_object) vsync_armed = 0; event("DELETE:vsync-timer"); return TRUE; }
static void ExWaitForRundownProtectionRelease(int *r)
{
    (void)r;
    if (vsync_worker_past_gate) { vsync_worker_past_gate = 0; event("vsync-worker-notified-before-return"); }
    event("WAIT:vsync-rundown");
}

/* ---- pool: the adapter's last state is kept when it is freed ---------------------- */
static struct {
    int freed;
    uint32_t phase, epoch;
    LONG pnp_stop_attempts, submit_stopping;
    BOOLEAN resources_ready, arm_consumed;
} freed_adapter;
static PVOID ExAllocatePool2(ULONG f, SIZE_T n, ULONG tag) { (void)f, (void)tag; allocs++; return calloc(1, n); }
static void ExFreePoolWithTag(PVOID p, ULONG tag)
{
    if (tag == AGXW_POOL_TAG && p != NULL) {
        PAGXW_ADAPTER a = p;
        freed_adapter.freed = 1;
        freed_adapter.phase = a->Lifecycle.phase, freed_adapter.epoch = a->Lifecycle.epoch;
        freed_adapter.pnp_stop_attempts = a->PnpStopAttempts;
        freed_adapter.submit_stopping = a->SubmitStopping;
        freed_adapter.resources_ready = a->J813UnifiedResourcesReady;
        freed_adapter.arm_consumed = a->J813UnifiedArmConsumed;
        event("FREE:adapter");
    }
    frees++;
    free(p);
}

/* ---- the registry: the driver key's values and the arms --------------------------- */
typedef PVOID HANDLE;
typedef wchar_t WCHAR;
typedef struct { USHORT Length, MaximumLength; const wchar_t *Buffer; } UNICODE_STRING;
typedef struct { HANDLE RootDirectory; UNICODE_STRING *ObjectName; ULONG Attributes; } OBJECT_ATTRIBUTES;
#define InitializeObjectAttributes(p, n, a, r, s) \
    ((p)->ObjectName = (n), (p)->Attributes = (a), (p)->RootDirectory = (r), (void)(s))
typedef struct { ULONG TitleIndex, Type, DataLength; UCHAR Data[1]; } KEY_VALUE_PARTIAL_INFORMATION,
    *PKEY_VALUE_PARTIAL_INFORMATION;
typedef struct { LARGE_INTEGER BaseAddress, NumberOfBytes; } PHYSICAL_MEMORY_RANGE, *PPHYSICAL_MEMORY_RANGE;
#define UNALIGNED
#define PLUGPLAY_REGKEY_DRIVER 2
#define KEY_READ 0x20019
#define KEY_WRITE 0x20006
#define KEY_QUERY_VALUE 0x1
#define OBJ_KERNEL_HANDLE 0x200
#define OBJ_CASE_INSENSITIVE 0x40
#define REG_DWORD 4
#define REG_BINARY 3
#define KeyValuePartialInformation 2
#define DevicePropertyHardwareID 1
#define STATUS_OBJECT_NAME_NOT_FOUND ((NTSTATUS)0xC0000034)
#define KEY_SET_VALUE 0x2
#define REG_OPTION_NON_VOLATILE 0
#define REG_OPTION_VOLATILE 1
#define REG_CREATED_NEW_KEY 1
#define REG_OPENED_EXISTING_KEY 2
static int driver_key_handle, parameters_key_handle, remove_key_handle;
static int remove_key_volatile, remove_key_creates;
static NTSTATUS ZwCreateKey(HANDLE *k, ULONG access, OBJECT_ATTRIBUTES *o, ULONG title, PVOID cls,
                            ULONG options, ULONG *disposition)
{
    (void)access, (void)title, (void)cls;
    if (o->RootDirectory != NULL ||
        wcscmp(o->ObjectName->Buffer,
               L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Control\\AppleAgxWddmUnifiedRemove") != 0)
        return STATUS_INVALID_PARAMETER;
    remove_key_creates++;
    remove_key_volatile = options == REG_OPTION_VOLATILE;
    *disposition = remove_key_creates == 1 ? REG_CREATED_NEW_KEY : REG_OPENED_EXISTING_KEY;
    *k = &remove_key_handle;
    return STATUS_SUCCESS;
}
/* The driver object, the PDO and their references: the pin keeps the image
 * and the device object the DCP owner's service thread uses. */
static int driver_object_refs, pdo_refs, other_refs;
static DEVICE_OBJECT driver_object_storage;
static PVOID AgxwDriverObject = &driver_object_storage;
static void ob_reference(PVOID o);
#define ObReferenceObject(o) ob_reference((PVOID)(o))
static ULONG reg_unified_arm, reg_dcp_session_arm;
static unsigned v1_writes, get_info_calls;
static ULONG v1_blocked;
static LONG v1_status;
static BOOLEAN RtlEqualUnicodeString(const UNICODE_STRING *a, const UNICODE_STRING *b, BOOLEAN ci)
{ (void)ci; return a->Length == b->Length && wcsncmp(a->Buffer, b->Buffer, a->Length / sizeof(wchar_t)) == 0; }
static NTSTATUS IoGetDeviceProperty(PDEVICE_OBJECT p, int which, ULONG cap, PVOID out, ULONG *bytes)
{   /* the unified device's hardware IDs: ACPI\AURA8171 */
    static const WCHAR ids[] = L"ACPI\\AURA8171\0";
    (void)p, (void)which;
    *bytes = sizeof(ids);
    if (cap < sizeof(ids)) return STATUS_INSUFFICIENT_RESOURCES;
    memcpy(out, ids, sizeof(ids));
    return STATUS_SUCCESS;
}
static int AgxwReadStartMode(PDEVICE_OBJECT p) { (void)p; return 2; /* AGXW_START_MODE_FULL */ }
static BOOLEAN AgxwReadDriverKeyDword(PDEVICE_OBJECT p, const wchar_t *name, ULONG *v)
{
    (void)p;
    if (wcscmp(name, L"AgxwUnifiedArm") != 0 || reg_unified_arm == 0) return FALSE;
    *v = reg_unified_arm;
    return TRUE;
}
static NTSTATUS ZwOpenKey(HANDLE *k, ULONG access, OBJECT_ATTRIBUTES *o)
{ (void)access; if (wcscmp(o->ObjectName->Buffer, L"Parameters") != 0) return STATUS_OBJECT_NAME_NOT_FOUND; *k = &parameters_key_handle; return STATUS_SUCCESS; }
static NTSTATUS ZwQueryValueKey(HANDLE k, UNICODE_STRING *n, int cls, PVOID out, ULONG cap, ULONG *bytes)
{
    PKEY_VALUE_PARTIAL_INFORMATION i = out;
    (void)cls;
    if (k != &parameters_key_handle || wcscmp(n->Buffer, L"DcpSessionArm") != 0 || reg_dcp_session_arm == 0)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    *bytes = (ULONG)(offsetof(KEY_VALUE_PARTIAL_INFORMATION, Data) + sizeof(ULONG));
    if (cap < *bytes) return STATUS_INSUFFICIENT_RESOURCES;
    i->Type = REG_DWORD, i->DataLength = sizeof(ULONG);
    memcpy(i->Data, &reg_dcp_session_arm, sizeof(ULONG));
    return STATUS_SUCCESS;
}
static PPHYSICAL_MEMORY_RANGE MmGetPhysicalMemoryRanges(void)
{   /* OS RAM, away from the G17 memory ranges; zero-terminated */
    PPHYSICAL_MEMORY_RANGE r = calloc(2, sizeof(*r));
    r[0].BaseAddress.QuadPart = 0x800000000ll, r[0].NumberOfBytes.QuadPart = 0x200000000ll;
    return r;
}
static void ExFreePool(PVOID p) { free(p); }
static struct { int writes, in_volatile_key; wchar_t name[64]; uint8_t data[64]; ULONG bytes; } remove_record;
static void RtlInitUnicodeString(UNICODE_STRING *u, const wchar_t *s)
{ u->Buffer = s; u->Length = u->MaximumLength = (USHORT)(wcslen(s) * sizeof(wchar_t)); }
static NTSTATUS IoOpenDeviceRegistryKey(PDEVICE_OBJECT p, ULONG which, ULONG access, HANDLE *key)
{ (void)p, (void)which, (void)access; *key = &driver_key_handle; return STATUS_SUCCESS; }
static NTSTATUS ZwSetValueKey(HANDLE k, UNICODE_STRING *n, ULONG t, ULONG type, PVOID d, ULONG bytes)
{
    (void)k, (void)t;
    if (type == REG_BINARY && wcscmp(n->Buffer, L"AgxwUnifiedAdmissionV1") == 0 && bytes >= 20) {
        v1_writes++;
        memcpy(&v1_blocked, (uint8_t *)d + 12, 4);
        memcpy(&v1_status, (uint8_t *)d + 16, 4);
        event("REG:AdmissionV1");
    }
    if (type == REG_BINARY && wcscmp(n->Buffer, L"AgxwUnifiedRemoveV1") == 0 &&
        bytes <= sizeof(remove_record.data)) {
        remove_record.writes++;
        remove_record.in_volatile_key = k == &remove_key_handle && remove_key_volatile;
        wcsncpy(remove_record.name, n->Buffer, 63);
        memcpy(remove_record.data, d, bytes);
        remove_record.bytes = bytes;
        event("REG:AgxwUnifiedRemoveV1");
    }
    return STATUS_SUCCESS;
}
static NTSTATUS ZwFlushKey(HANDLE k) { (void)k; return STATUS_SUCCESS; }
static NTSTATUS ZwClose(HANDLE k) { (void)k; return STATUS_SUCCESS; }
static int arm_stuck, arm_reads, arm_deletes, dcp_arm_deletes;
#define J813_UNIFIED_ARM_VALUE AGXW_UNIFIED_ARM
#define J813_DCP_SESSION_ARM_VALUE 0x44313344u /* an accepted session arm (agxw_unified_admission.c) */
static void AgxwUnifiedDeleteDcpArms(PAGXW_ADAPTER a) { (void)a; dcp_arm_deletes++; reg_dcp_session_arm = 0; event("dcp-arms-deleted"); }
/* AppleAgxWddmUnifiedGpu.c AgxwG17ConsumeStartArm, modelled below the include. */
static NTSTATUS AgxwG17ConsumeStartArm(PAGXW_ADAPTER a, PCWSTR name, ULONG expected);

/* ---- modelled environment of the extracted bodies -------------------------------- */
static int fail_stage, start_marker_claimed, owner_external_on_flip;
static int cpu_writes, display_stops;
static uint32_t control[2], cpu_status[2];
/* Delay only GFX1's RUNNING -> IDLE readback, never the STOP writes. */
static uint32_t gfx1_halt_delay_us;
static int effect(int n, const char *s) { event(s); return fail_stage == n ? STATUS_DEVICE_BUSY : STATUS_SUCCESS; }
static NTSTATUS AgxwSelectHardwareProfile(PAGXW_ADAPTER a)
{
    NTSTATUS s = effect(1, "profile");
    if (NT_SUCCESS(s)) a->HardwareProfile = agxw_profile_lookup(AGXW_PROFILE_J813);
    return s;
}
static const struct agxw_hardware_profile *AgxwHardwareProfile(PAGXW_ADAPTER a) { return a->HardwareProfile; }
static int agxw_start_policy_for_mode(int m, int *p) { *p = m; return 0; }
static NTSTATUS AgxwG17ConsumeRenderArm(PAGXW_ADAPTER a) { (void)a; return STATUS_SUCCESS; }
static LONG AgxwLiveRestartRefusedCount;
static BOOLEAN AgxwClaimStartDeviceMarker(void)
{   /* the once-per-boot static marker, claimed after the arm */
    event("marker");
    if (start_marker_claimed) return TRUE;
    start_marker_claimed = 1;
    return FALSE;
}
static void AgxwLoadTunables(PAGXW_ADAPTER a) { (void)a; }
static void AgxwUnifiedRecordFirstDrawState(PAGXW_ADAPTER a) { (void)a; }
static BOOLEAN AgxwHasDcpInterrupt(const AGXW_ADAPTER *a) { (void)a; return FALSE; }
static NTSTATUS AgxwUnifiedDcpSyncExec(PVOID ctx, BOOLEAN (*cb)(PVOID), PVOID cbctx)
{ (void)ctx, (void)cb, (void)cbctx; return STATUS_SUCCESS; }
static uint32_t AgxwG17GetDetectedDcpProtoOverride(PAGXW_ADAPTER a) { (void)a; return 0u; }
static NTSTATUS AgxwG17InitializeLocalPool(PAGXW_ADAPTER a) { (void)a; return STATUS_SUCCESS; }
static void AgxwCompletionStartThread(PAGXW_ADAPTER a) { (void)a; }
static void AgxwCompletionStopThread(PAGXW_ADAPTER a, BOOLEAN f) { (void)a, (void)f; }
static void AgxwDisplayStopThread(PAGXW_ADAPTER a, BOOLEAN f) { (void)a, (void)f; }
static void AgxwG17StopPrimaryPoolHelpers(PAGXW_ADAPTER a) { (void)a; }
static void AgxwCloseDxgkBoundary(PAGXW_ADAPTER a) { (void)a; event("CLOSE:dxgk-boundary"); }
static void AgxwTopoBlankInit(PAGXW_ADAPTER a) { (void)a; }
static void AgxwTopoBlankCancel(PAGXW_ADAPTER a, BOOLEAN perm) { (void)a, (void)perm; }
static void AgxwDisplayCancelPark(PAGXW_ADAPTER a) { (void)a; }
static void AgxwG17SocSleepStop(PAGXW_ADAPTER a) { (void)a; }
static void AgxwG17SocSleepStart(PAGXW_ADAPTER a) { (void)a; }
static void AgxwDisplayQuiesceSnapshotTelemetry(PAGXW_ADAPTER a, BOOLEAN f) { (void)a, (void)f; }
static void AgxwVideoNodesInitialize(PAGXW_ADAPTER a) { (void)a; }
static void AgxwVideoNodesStart(PAGXW_ADAPTER a) { (void)a; }
static void AgxwVideoNodesStop(PAGXW_ADAPTER a) { (void)a; }
static void AgxwPublishHardwareInformation(PAGXW_ADAPTER a) { (void)a; }
static void AgxwWakeAllocationShadowWaiters(PAGXW_ADAPTER a) { (void)a; }
static BOOLEAN AgxwResolveProfileFromLiveAdt(uint32_t *out, uint32_t *chip) { (void)out; (void)chip; return FALSE; }
static BOOLEAN AgxwG17IrqRingHasPending(PAGXW_ADAPTER a) { (void)a; return FALSE; }
static BOOLEAN AgxwCompletionWakeFromG17Irq(PAGXW_ADAPTER a) { (void)a; return FALSE; }
static SIZE_T AgxwComputeDynamicApertureSize(PDEVICE_OBJECT p) { (void)p; return 1024ull * 1024 * 1024; }
static SIZE_T AgxwComputeUmaDedicatedVramSize(PDEVICE_OBJECT p, SIZE_T ap) { (void)p, (void)ap; return 0; }
static void agxw_probe_init(void *p, int m) { (void)p, (void)m; }
static NTSTATUS AgxwG17InitializePrimaryPool(PAGXW_ADAPTER a)
{ NTSTATUS s = effect(3, "pool"); if (NT_SUCCESS(s)) a->G17PrimaryPool = a; return s; }

/* ---- the next driver (AppleAgxWddmHandover.c, modelled) ---------------------------- */
typedef struct _AGXW_HANDOVER_RECORD { int Gpu; uint32_t HasDisplay; int Display; } AGXW_HANDOVER_RECORD;
static enum { PLAN_NONE, PLAN_ACCEPTED, PLAN_HELD } plan; /* what the query agreed to */
static AGXW_HANDOVER_RECORD record_left;
static int record_there, record_saved, hold_refused, plan_has_display = 1;
static BOOLEAN AgxwHandoverHold(PAGXW_ADAPTER a)
{
    (void)a;
    if (plan == PLAN_ACCEPTED) {
        plan = hold_refused ? PLAN_NONE : PLAN_HELD;
        event(hold_refused ? "HANDOVER:hold-refused" : "HANDOVER:hold");
    }
    return plan == PLAN_HELD;
}
static void AgxwHandoverAbandon(PAGXW_ADAPTER a)
{ (void)a; if (plan != PLAN_NONE) event("HANDOVER:abandon"); plan = PLAN_NONE; }
/* Remove, after everything has stopped: the record for the next driver. */
static void AgxwHandoverSave(PAGXW_ADAPTER a)
{
    if (plan != PLAN_HELD) return;
    check(!a->Started && !a->DisplayStarted, "saved when the driver no longer uses anything");
    record_left.HasDisplay = plan_has_display ? 1u : 0u;
    record_saved++;
    event("HANDOVER:save");
}
static void AgxwHandoverClaim(PAGXW_ADAPTER a)
{ if (record_there) { record_there = 0; a->Handover = &record_left; event("HANDOVER:claim"); } }
static NTSTATUS AgxwG17SessionAdopt(PAGXW_ADAPTER a, int *gpu)
{
    NTSTATUS s;
    check(gpu == &record_left.Gpu, "the record's GPU half");
    s = effect(4, "gpu-adopt");
    if (NT_SUCCESS(s)) {
        g17_plat.adapter = a, a->G17Session = &g17_plat;
        a->G17IrqArmed = 1;
    }
    return s;
}
static NTSTATUS AgxwG17RenderHandoverAdopt(PAGXW_ADAPTER a, int *gpu)
{ (void)a; check(gpu == &record_left.Gpu, "the record's GPU half"); return effect(9, "job-adopt"); }
static void AppleDisplayLibraryHandoverAccept(int *display)
{ check(display == &record_left.Display, "the record's display half"); event("HANDOVER:display"); }

/* Forward declaration of extracted AgxwG17OnPowerState (called by agx3_boot_gpu_off). */
static void AgxwG17OnPowerState(void *Context, uint32_t PoweredOn);

/* Modelled G17 MMIO windows:
 *  - SGX window: PMGR_GPX (0xe80000) and PMGR_GFX (0xe80110) power-state regs
 *  - GFX / GFX1 wrapper windows: CPU_CONTROL (0x44) and CPU_STATUS (0x48)
 * Any GFX / GFX1 wrapper read or write AFTER PMGR_GFX is powered off is a
 * physical SError hazard and increments hw_touches immediately! */
static uint32_t rd(void *c, uint32_t w, uint32_t off)
{
    (void)c;
    if (w == AGXW_G17_WINDOW_SGX) {
        if (off == 0xe80110u) return pmgr_gfx_reg;
        if (off == 0xe80000u) return pmgr_gpx_reg;
        return 0u;
    }
    if (pmgr_gfx_off) {
        touch("g17-wrapper-read-after-pmgr-off");
        return 0u;
    }
    unsigned r = w == AGXW_G17_WINDOW_GFX1 ? 1 : 0;
    return off == 0x44 ? control[r] : cpu_status[r];
}
static void wr(void *c, uint32_t w, uint32_t off, uint32_t v)
{
    (void)c;
    if (w == AGXW_G17_WINDOW_SGX) {
        pmgr_writes++;
        if (off == 0xe80110u) {
            if ((v & 0xfu) == 0u && !pmgr_gfx_refuse_off) {
                pmgr_gfx_reg = (v & ~0xffu); /* TARGET=0, ACTUAL=0 (PS_PWRGATE) */
                pmgr_gfx_off = 1;
                event("PMGR:gfx-off");
            } else {
                event("PMGR:gfx-write");
            }
            return;
        }
        if (off == 0xe80000u) {
            if ((v & 0xfu) == 0u && !pmgr_gpx_pinned_on) {
                pmgr_gpx_reg = (v & ~0xffu); /* TARGET=0, ACTUAL=0 (PS_PWRGATE) */
                pmgr_gpx_off = 1;
                event("PMGR:gpx-off");
            } else {
                event("PMGR:gpx-pinned-active");
            }
            return;
        }
        return;
    }
    if (pmgr_gfx_off) {
        touch("g17-wrapper-write-after-pmgr-off");
        return;
    }
    unsigned r = w == AGXW_G17_WINDOW_GFX1 ? 1 : 0;
    control[r] = v;
    cpu_status[r] = r == 1 && gfx1_halt_delay_us ? 0x11 : 0x22;
    cpu_writes++;
    event("STOP:g17-asc-write");
}
static uint64_t vticks;
static uint32_t model_tpu(void){static uint32_t v;if(!v){const char*e=getenv("J813_MODEL_TICKS_PER_US");v=e?(uint32_t)strtoul(e,NULL,10):1000u;if(!v)v=1000u;}return v;}
static void sl(void *c, uint32_t us)
{
    (void)c;
    vticks += (uint64_t)us * model_tpu();
    if (gfx1_halt_delay_us && g17_plat.boot.retained_stop == 1u) {
        gfx1_halt_delay_us = gfx1_halt_delay_us > us ? gfx1_halt_delay_us - us : 0;
        if (gfx1_halt_delay_us == 0)
            cpu_status[1] = 0x20;
    }
}
static uint64_t ctr(void *c) { (void)c; return vticks; }
static NTSTATUS AgxwG17BootSession(PAGXW_ADAPTER a, DXGKRNL_INTERFACE *d)
{
    NTSTATUS s;
    (void)d;
    s = effect(4, "gpu-boot");
    memset(&g17_plat, 0, sizeof(g17_plat));
    g17_plat.adapter = a;
    a->G17Session = &g17_plat;
    g17_plat.memory_floor = &floor_interface;
    floor_gpu_works = 1; /* the last work's end was not reported yet */
    g17_plat.boot.attempted = 1;
    g17_plat.boot.running = NT_SUCCESS(s);
    g17_plat.boot.ticks_per_us = model_tpu();
    g17_plat.boot.ops.context = &g17_plat;
    g17_plat.boot.ops.read32 = rd;
    g17_plat.boot.ops.write32 = wr;
    g17_plat.boot.ops.sleep_us = sl;
    g17_plat.boot.ops.stall_us = sl;
    g17_plat.boot.ops.counter = ctr;
    g17_plat.boot.ops.on_power_state = AgxwG17OnPowerState;
    /* Cold-boot PMGR_GPX=ACTIVE, PMGR_GFX=PWRGATE (exact T8142 M5 boot state). */
    g17_plat.boot.trace.power_before[0] = 0x1f0023ffu; /* PS_ACTUAL == PS_ACTIVE */
    g17_plat.boot.trace.power_before[1] = 0x0f002300u; /* PS_ACTUAL == PS_PWRGATE */
    pmgr_gpx_reg = 0x1f0023ffu;
    pmgr_gfx_reg = 0x1f0023ffu;
    pmgr_gfx_off = 0;
    pmgr_gpx_off = 0;
    for (unsigned r = 0; r < 2; r++) {
        g17_plat.boot.roles[r].cpu_started = 1;
        g17_plat.boot.roles[r].window = r ? AGXW_G17_WINDOW_GFX1 : AGXW_G17_WINDOW_GFX;
        control[r] = 0x30;
        cpu_status[r] = 0x11;
    }
    if (NT_SUCCESS(s) && a->J813InterruptCount != 0u) {
        a->G17IrqArmed = 1;
        for (unsigned r = 0; r < 2; ++r) a->G17IrqWindows[r] = (PUCHAR)irq_window[r];
    }
    return s;
}
static void AgxwG17PublishParams(PAGXW_ADAPTER a) { (void)a; event("params"); }
static NTSTATUS AgxwG17RenderInitialize(PAGXW_ADAPTER a)
{
    NTSTATUS s = effect(5, "queues");
    if (NT_SUCCESS(s)) {
        memset(&g17_render, 0, sizeof(g17_render));
        g17_render.Boot = &g17_plat.boot;
        a->G17Render = &g17_render;
    }
    return s;
}
static void AgxwMailboxOpen(PAGXW_ADAPTER a) { a->MailboxWorkQueued &= ~AGXW_MAILBOX_WORK_CLOSED; a->MailboxQuiescing = 0; event("mailbox-open"); }
static void AgxwMailboxClose(PAGXW_ADAPTER a) { a->MailboxWorkQueued |= AGXW_MAILBOX_WORK_CLOSED; event("mailbox-close"); }
static NTSTATUS AppleDisplayLibraryStartDevice(APPLE_DISPLAY_DEVICE *d, DXGK_START_INFO *s,
                                               DXGKRNL_INTERFACE *i, PULONG sources, PULONG children)
{
    NTSTATUS r;
    (void)s, (void)i;
    r = effect(6, "dcp-start");
    if (NT_SUCCESS(r)) {
        memset(&owner_run, 0, sizeof(owner_run));
        owner_run.Session = &owner_session, owner_run.Gate = &owner_gate;
        owner_run.Owner.panel_on = 1;
        J813sOwner = &owner_run;
        d->Started = 1;
        *sources = fail_stage == 7 ? 0 : 1;
        *children = 1;
    }
    return r;
}
static void AgxwWriteAdmissionTrace(PAGXW_ADAPTER a, int b, ULONG c, NTSTATUS d, ULONG e, ULONG f, ULONG g, int h)
{ (void)a, (void)b, (void)c, (void)d, (void)e, (void)f, (void)g, (void)h; }
static NTSTATUS AgxwStartDisplayFlip(PAGXW_ADAPTER a)
{
    NTSTATUS s;
    s = effect(8, "flip-start");
    if (NT_SUCCESS(s) && owner_external_on_flip)
        owner_run.External.active = 1;
    if (NT_SUCCESS(s)) {
        a->DisplayScanoutInterface.RegisterPresentCompletion = register_present_completion;
        a->DisplayScanoutCallbackRegistered = 1, present_cb_registered = 1;
    }
    return s;
}
static BOOLEAN AgxwCompletionArmPoll(PAGXW_ADAPTER a)
{
    if (a->Stopping || a->PnpRetainedStop || !a->Started || a->MailboxQuiescing ||
        (a->MailboxWorkQueued & AGXW_MAILBOX_WORK_CLOSED))
        return FALSE;
    poll_armed = 1;
    event("poll");
    return TRUE;
}
static void AgxwG17SessionStartPrewarm(PAGXW_ADAPTER a) { (void)a; event("prewarm"); }
/* Stop: the unified transaction's and the G14 entry's internals. */
static BOOLEAN AgxwSubmitFenceDependencyAbort(PAGXW_ADAPTER a) { (void)a; event("STOP:fence-dependency-abort"); return TRUE; }
static uint64_t clock100, work_until, report_owed_until, report_lost;
static BOOLEAN AgxwG17RenderCpuAccessReadyLocked(PAGXW_ADAPTER a)
{ (void)a; if (clock100 < work_until) return FALSE; event("STOP:queue-proof"); return TRUE; }
static BOOLEAN AgxwG17RenderFencesOutstanding(PAGXW_ADAPTER a) { (void)a; return clock100 < report_owed_until; }
static ULONGLONG KeQueryInterruptTime(void) { return clock100; }
#define MODEL_BOOT_INSTANT 0x01DC5A0000000000ull /* SystemTime at InterruptTime 0 */
static void KeQuerySystemTime(LARGE_INTEGER *t) { t->QuadPart = (int64_t)(MODEL_BOOT_INSTANT + clock100); }
static void KeDelayExecutionThread(int mode, int alert, LARGE_INTEGER *d) { (void)mode, (void)alert; clock100 += (uint64_t)(-d->QuadPart); }
static void AgxwG17PersistKmdWaits(PAGXW_ADAPTER a) { (void)a; }
static struct agxw_kmd_wait_record *AgxwKmdWaitRecord(PAGXW_ADAPTER a) { return &a->KmdWaits; }
static NTSTATUS AgxwQuiesceDisplayFlip(PAGXW_ADAPTER a)
{
    NTSTATUS s = effect(10, "STOP:flip-quiesce");
    if (NT_SUCCESS(s) && InterlockedExchange(&a->DisplayScanoutCallbackRegistered, 0) != 0)
        present_cb_registered = 0;
    return s;
}
static BOOLEAN AgxwG17SessionPrewarmQuiesce(PAGXW_ADAPTER a) { (void)a; event("prewarm-quiesce"); return TRUE; }
static BOOLEAN AgxwCompletionCloseDeferredForPnpSleep(PAGXW_ADAPTER a)
{ report_lost = AgxwG17RenderFencesOutstanding(a); event("STOP:workers-drain"); return TRUE; }
static NTSTATUS AppleDisplayLibraryStopDevice(APPLE_DISPLAY_DEVICE *d) { display_stops++; event("STOP:display-stop"); d->Started = 0; return STATUS_SUCCESS; }
static NTSTATUS AppleDisplayLibraryStopDeviceAndReleasePostDisplayOwnership(APPLE_DISPLAY_DEVICE *d, ULONG t, PDXGK_DISPLAY_INFORMATION p)
{ (void)t; NTSTATUS s = AppleDisplayLibraryStopDevice(d); p->Width = 2560, p->Height = 1664, p->Pitch = 10240, p->PhysicAddress.QuadPart = 0x100000; return s; }
static void AppleDisplayLibraryArmIsrRing(APPLE_DISPLAY_DEVICE *d, BOOLEAN on) { (void)d, (void)on; event("STOP:isr-ring"); }
static void AgxwReopenSubmissionsAfterReversibleStopFailure(PAGXW_ADAPTER a) { (void)a; event("reopen-submissions"); }
/* G14 stop internals: a hardware touch whenever reached. */
static BOOLEAN AgxwCompletionQuiesceDeferred(PAGXW_ADAPTER a) { (void)a; touch("g14-stop:completion-quiesce"); return TRUE; }
static NTSTATUS AgxwRollbackPrePhysicalStop(PAGXW_ADAPTER a, NTSTATUS s) { (void)a; touch("g14-stop:rollback"); return s; }
static NTSTATUS AgxwFinishFailClosedPnpStop(PAGXW_ADAPTER a) { (void)a; touch("g14-stop:fail-closed"); return STATUS_SUCCESS; }
static NTSTATUS AgxwSleepPnpRetainedFirmware(PAGXW_ADAPTER a) { (void)a; touch("g14-stop:sleep-firmware"); return STATUS_SUCCESS; }
static int agxw_hardware_stop(void *s, int *ops) { (void)s, (void)ops; touch("g14-hardware-stop"); return AGXW_HW_OK; }
static NTSTATUS AgxwHardwareStatusToNtStatus(int r, const void *s) { (void)s; return r == AGXW_HW_OK ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL; }
/* Remove's tail and AddDevice's services. */
static NTSTATUS AgxwValidateAllocationRemoveReadyLocked(PAGXW_ADAPTER a) { (void)a; return STATUS_SUCCESS; }
static BOOLEAN AgxwCompletionCancelDeferred(PAGXW_ADAPTER a)
{
    (void)a;
    poll_armed = sched_armed = 0;
    dpc_flushes++;
    event("CANCEL:completion");
    return TRUE;
}
static BOOLEAN ExCancelTimer(PVOID t, PVOID p)
{ (void)p; if (t == &vsync_timer_object) vsync_armed = 0; event("CANCEL:vsync"); return TRUE; }
static void AppleDisplayLibraryQuiesceChildConnect(PAPPLE_DISPLAY_DEVICE d)
{ (void)d; child_armed = 0; event("CANCEL:child-connect"); }
static NTSTATUS AppleDisplayLibraryCommitVidPn(PAPPLE_DISPLAY_DEVICE d, const DXGKARG_COMMITVIDPN *a)
{ (void)d, (void)a; d->Committed = TRUE; event("commit"); return STATUS_SUCCESS; }
static NTSTATUS AgxwPresent(HANDLE h, DXGKARG_PRESENT *p) { (void)h, (void)p; event("present"); return STATUS_SUCCESS; }
static NTSTATUS AgxwSetVidPnSourceAddress(const HANDLE h, const DXGKARG_SETVIDPNSOURCEADDRESS *a)
{ (void)h, (void)a; event("flip"); return STATUS_SUCCESS; }
static NTSTATUS AgxwSetVidPnSourceAddressWithMultiPlaneOverlay(
    const HANDLE h, const DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY *a)
{ (void)h, (void)a; event("flip-mpo"); return STATUS_SUCCESS; }
static NTSTATUS AgxwSetVidPnSourceAddressWithMultiPlaneOverlay3(
    const HANDLE h, const DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY3 *a)
{ (void)h, (void)a; event("flip-mpo3"); return STATUS_SUCCESS; }
static void AgxwFinalizeDisplayFlip(PAGXW_ADAPTER a) { (void)a; event("REMOVE:flip-finalize"); }
static void AgxwDestroyAllocationFallbackPool(PAGXW_ADAPTER a) { (void)a; event("REMOVE:fallback-pool"); }
static NTSTATUS AgxwDestroyBackingPool(PAGXW_ADAPTER a) { (void)a; event("REMOVE:backing-pool"); return STATUS_SUCCESS; }
static void AgxwDestroyQueueBackend(PAGXW_ADAPTER a) { (void)a; event("REMOVE:queues"); }
static void AgxwDestroyPagingState(PAGXW_ADAPTER a) { (void)a; event("REMOVE:paging"); }
static void AgxwDirectBindingRelease(PAGXW_ADAPTER a) { (void)a; event("REMOVE:bindings"); }
static NTSTATUS AppleDisplayLibraryInitializeEmbedded(APPLE_DISPLAY_DEVICE *d, SIZE_T n, SIZE_T a, SIZE_T b, PDEVICE_OBJECT p)
{
    (void)n, (void)a, (void)b, (void)p;
    ExInitializeFastMutex(&d->DcpRuntimeLock);
    InitializeListHead(&d->ScanoutList);
    event("ADD:display-init");
    return STATUS_SUCCESS;
}
static void AgxwMailboxWorker(PVOID p) { (void)p; }
static void AgxwInitializeDisplayFlip(PAGXW_ADAPTER a) { (void)a; }
static void AgxwInitializeDisplayAllocationTrace(PAGXW_ADAPTER a) { (void)a; }
static void AgxwCompletionInitializeDeferred(PAGXW_ADAPTER a) { (void)a; }
static void AgxwSubmitFenceDependencyInitialize(PAGXW_ADAPTER a) { (void)a; }
static void agxw_completion_store_init(int *p) { *p = 0; }
static void agxw_hardware_state_init(void *p) { (void)p; }
static void agxw_vm_table_init(struct live_table *p) { p->live_count = 0; }
static void agxw_context_table_init(struct live_table *p) { p->live_count = 0; }
static NTSTATUS AgxwInitializePagingState(PAGXW_ADAPTER a) { (void)a; return STATUS_SUCCESS; }
static NTSTATUS AgxwInitializeQueueBackend(PAGXW_ADAPTER a) { (void)a; return STATUS_SUCCESS; }
static void AgxwInitializeUserUat(PAGXW_ADAPTER a) { (void)a; }
static void AgxwInitializeContext0(PAGXW_ADAPTER a) { (void)a; }
static void AgxwInitializeFirmwareHandoff(PAGXW_ADAPTER a) { (void)a; }
static void AgxwInitializeHardwareBackend(PAGXW_ADAPTER a) { (void)a; }
/* Quiesce internals: the G14 ASC/RTKit entries are hardware touches. */
static void AgxwQueueCompletionFailAllLocked(PAGXW_ADAPTER a, int f) { (void)a, (void)f; event("queue-fail-all"); }
static uint32_t AgxwSubmitPreemptAdmissionReferenceCount(PAGXW_ADAPTER a) { (void)a; return 0; }
static void ntasi_rtkit_runtime_quiesce(void *r) { (void)r; touch("g14-rtkit-quiesce"); }
static BOOLEAN AgxwAscMailboxA2iEmpty(PAGXW_ADAPTER a) { (void)a; touch("g14-a2i-empty"); return TRUE; }
static BOOLEAN AgxwPmgrGfxIsClockedActive(PAGXW_ADAPTER a) { (void)a; touch("g14-pmgr-clocked"); return FALSE; }
static void ntasi_asc_cpu_stop(int *t) { (void)t; touch("g14-asc-stop"); }
static BOOLEAN ntasi_asc_cpu_running(int *t) { (void)t; touch("g14-asc-status"); return FALSE; }
static void ntasi_agx_rtkit_transport_mark_firmware_quiesced(void *t) { (void)t; touch("g14-rtkit-mark"); }
static NTSTATUS AgxwSubmitCaptureLastRenderTdrLocked(PAGXW_ADAPTER a) { (void)a; event("tdr-capture"); return STATUS_SUCCESS; }
static NTSTATUS AgxwCompletionAbandonAfterDmaStopLocked(PAGXW_ADAPTER a, BOOLEAN r) { (void)a, (void)r; event("abandon-g14-ledger"); return STATUS_SUCCESS; }
/* SetPowerState's display wake helpers (AppleAgxWddmDisplay.c), recorded. */
static int wake_promote = -1;
static NTSTATUS AgxwBeginDisplayPowerWakeTransition(PAGXW_ADAPTER a) { (void)a; event("wake-begin"); return STATUS_SUCCESS; }
static NTSTATUS AgxwEndDisplayPowerWakeTransition(PAGXW_ADAPTER a, BOOLEAN promote)
{ (void)a; wake_promote = promote; event(promote ? "wake-end:promote" : "wake-end:no-promote"); return STATUS_SUCCESS; }
NTSTATUS AppleDisplayLibrarySetPowerState(const PVOID c, ULONG uid, DEVICE_POWER_STATE s, POWER_ACTION a);

#include "e2e.inc"

/* AppleDisplay.c's forwarder (APPLE_DISPLAY_LIBRARY_FORWARD_STATUS). */
NTSTATUS AppleDisplayLibrarySetPowerState(const PVOID c, ULONG uid, DEVICE_POWER_STATE s, POWER_ACTION a)
{ return AppleDisplaySetPowerState(c, uid, s, a); }

static NTSTATUS AgxwG17ConsumeStartArm(PAGXW_ADAPTER a, PCWSTR name, ULONG expected)
{
    (void)name;
    if (a == NULL) return STATUS_INVALID_PARAMETER;
    arm_reads++;
    if (reg_unified_arm != expected) return AGXW_G17_STATUS_NOT_ARMED;
    if (arm_stuck) { event("arm-stuck"); return AGXW_G17_STATUS_ARM_STUCK; }
    reg_unified_arm = 0;
    arm_deletes++;
    event("arm-consumed");
    return STATUS_SUCCESS;
}

/* ---- the preflight: actual (AgxwUnifiedPreflight) ----------------------------
 * dxgkrnl's GetDeviceInformation hands the unified device's 16 translated
 * memory resources in contract order + 2 G17 mailbox interrupts (GSIV 998/999). */
static CM_RESOURCE_LIST j813_resources;
static void build_resources(void)
{
    static const uint64_t base[AGXW_UNIFIED_RESOURCES] = {
        AGXW_G17_SGX_BASE, AGXW_G17_GFX_WRAPPER_BASE, AGXW_G17_GFX1_WRAPPER_BASE,
        0x20000000000ull, 0x20000100000ull, 0x20000200000ull, 0x20000300000ull,
        0x20000400000ull, 0x20000600000ull,
        ASI_J813_DISP_0_BASE, ASI_J813_DISP_1_BASE, ASI_J813_DISP0_DART_BASE,
        ASI_J813_DCP_DART_BASE, ASI_J813_DISP_2_BASE, ASI_J813_DISP_3_BASE, ASI_J813_DISP_4_BASE };
    static const uint64_t size[AGXW_UNIFIED_RESOURCES] = {
        AGXW_G17_SGX_SIZE, AGXW_G17_WRAPPER_SIZE, AGXW_G17_WRAPPER_SIZE,
        0x4000, 0x4000, AGXW_G17_PAGETABLES_MIN, 0x4000, AGXW_G17_DATA_SIZE_GFX,
        AGXW_G17_DATA_SIZE_GFX1,
        ASI_J813_DISP_0_LENGTH, ASI_J813_DISP_1_LENGTH, ASI_J813_DISP0_DART_LENGTH,
        ASI_J813_DCP_DART_LENGTH, ASI_J813_DISP_2_LENGTH, ASI_J813_DISP_3_LENGTH,
        ASI_J813_DISP_4_LENGTH };
    PCM_PARTIAL_RESOURCE_LIST l = &j813_resources.List[0].PartialResourceList;
    memset(&j813_resources, 0, sizeof(j813_resources));
    j813_resources.Count = 1;
    l->Count = AGXW_UNIFIED_RESOURCES + 2u;
    for (unsigned i = 0; i < AGXW_UNIFIED_RESOURCES; i++) {
        l->PartialDescriptors[i].Type = CmResourceTypeMemory;
        l->PartialDescriptors[i].Flags = i >= 3 && i < 9 ? AGXW_UNIFIED_MEMORY_CACHEABLE : 0;
        l->PartialDescriptors[i].u.Memory.Start.QuadPart = (int64_t)base[i];
        l->PartialDescriptors[i].u.Memory.Length = (ULONG)size[i];
    }
    /* GSIV 998 (AIC 1126 GFX) and GSIV 999 (AIC 1130 GFX1). */
    for (unsigned k = 0; k < 2u; k++) {
        CM_PARTIAL_RESOURCE_DESCRIPTOR *pd = &l->PartialDescriptors[AGXW_UNIFIED_RESOURCES + k];
        pd->Type = CmResourceTypeInterrupt;
        pd->u.Interrupt.Level = 5u + k;
        pd->u.Interrupt.Vector = 998u + k;
    }
}
static NTSTATUS get_device_information(PVOID handle, DXGK_DEVICE_INFO *info)
{
    (void)handle;
    get_info_calls++;
    info->TranslatedResourceList = &j813_resources;
    return STATUS_SUCCESS;
}
static NTSTATUS preflight(PAGXW_ADAPTER a)
{
    DXGKRNL_INTERFACE i = { sizeof(i), a, get_device_information };
    BOOLEAN handled = FALSE;
    NTSTATUS s;
    event("PREFLIGHT");
    s = AgxwUnifiedPreflight(a, &i, &handled);
    check(handled, "the preflight handles the unified identity");
    return s;
}
/* AgxwStartDevice's FULL dispatch (AppleAgxWddm.c, the J813 identity). */
static NTSTATUS start_device(PAGXW_ADAPTER a)
{
    DXGKRNL_INTERFACE i = { sizeof(i), a, get_device_information };
    DXGK_START_INFO s = { 0 };
    ULONG ns = 99, nc = 99;
    NTSTATUS st = preflight(a);
    if (!NT_SUCCESS(st)) return st;
    return AgxwG17BackendStart(a, &s, &i, &ns, &nc, TRUE);
}
static DEVICE_OBJECT pdo;
static void ob_reference(PVOID o)
{
    if (o == AgxwDriverObject) driver_object_refs++;
    else if (o == (PVOID)&pdo) pdo_refs++;
    else other_refs++;
}
static PAGXW_ADAPTER add_device(void)
{
    PVOID ctx = NULL;
    NTSTATUS s = AgxwAddDevice(&pdo, &ctx);
    check(NT_SUCCESS(s) && ctx != NULL, "AddDevice succeeds");
    return (PAGXW_ADAPTER)ctx;
}
static int remove_record_ok(void)
{
    struct { ULONG magic, version, bytes, claim; ULONGLONG st, it; } r;
    const char *reg = strstr(events, "REG:AgxwUnifiedRemoveV1");
    const char *fin = strstr(events, "REMOVE:flip-finalize"), *fr = strstr(events, "FREE:adapter");
    if (remove_record.writes != 1 || !remove_record.in_volatile_key || remove_record.bytes != sizeof(r) ||
        !reg || !fin || !fr || !(fin < reg && reg < fr))
        return 0;
    memcpy(&r, remove_record.data, sizeof(r));
    return r.magic == 0x5233314au && r.version == 1u && r.bytes == 32u && r.claim == 1u &&
           r.st - r.it == MODEL_BOOT_INSTANT && r.it != 0u;
}
static int claim_free(void) { return AppleDisplayDirectEmbeddedDevice == NULL && AppleDisplayDirectEmbeddedClaimed == 0; }

static void reset_world(void)
{
    clear_trace();
    case_checks = case_failures = 0;
    fail_stage = 0, start_marker_claimed = 0, owner_external_on_flip = 1;
    reg_unified_arm = J813_UNIFIED_ARM_VALUE, reg_dcp_session_arm = J813_DCP_SESSION_ARM_VALUE;
    v1_writes = get_info_calls = 0, v1_blocked = 0, v1_status = 0;
    build_resources();
    arm_stuck = arm_reads = arm_deletes = dcp_arm_deletes = 0;
    cpu_writes = display_stops = swaps = ext_swaps = hw_touches = bugchecks = 0;
    stall_us = 0, wake_promote = -1;
    pmgr_gfx_off = pmgr_gpx_off = pmgr_gpx_pinned_on = pmgr_gfx_refuse_off = 0;
    pmgr_gfx_reg = pmgr_gpx_reg = 0;
    final_rx[0] = final_rx[1] = rx_low[0] = rx_low[1] = 0;
    sync_busy = sync_closed = sync_attempts = in_sync = 0;
    plan = PLAN_NONE, record_there = record_saved = hold_refused = thermal_stuck = 0, plan_has_display = 1;
    pmgr_writes = irq_syncs = irq_hw_drains[0] = irq_hw_drains[1] = irq_cold_disarms = 0;
    thermal_stops = display_off_calls = pmc_restores = render_poll_pauses = render_resumes = 0;
    memset(&g17_plat, 0, sizeof(g17_plat));
    floor_gpu_works = 0;
    memset(&g17_render, 0, sizeof(g17_render));
    memset(&freed_adapter, 0, sizeof(freed_adapter));
    memset(&J813sIrq, 0, sizeof(J813sIrq));
    gfx1_halt_delay_us = 0;
    vticks = 0, clock100 = 1000000u, work_until = 0, report_owed_until = 0, report_lost = 0;
    J813sOwner = NULL;
    memset(&remove_record, 0, sizeof(remove_record));
    AgxwUnifiedImagePinned = 0, driver_object_refs = pdo_refs = other_refs = 0;
    AgxwRunningPdo = NULL;
    poll_armed = sched_armed = vsync_armed = child_armed = dpc_flushes = 0;
    present_cb_registered = d590_dxgkcb = vsync_worker_past_gate = notify_after_remove = 0;
    remove_key_creates = remove_key_volatile = 0;
    AppleDisplayDirectEmbeddedDevice = NULL;
    AppleDisplayDirectEmbeddedClaimed = 0;
}
static void save(const char *dir, const char *name, const char *extra)
{
    char p[1024];
    snprintf(p, sizeof(p), "%s/%s.json", dir, name);
    FILE *f = fopen(p, "w");
    assert(f);
    fprintf(f, "{\"case\":\"%s\",\"checks\":%u,\"failures\":%u,\"hw_touches\":%d,\"bugchecks\":%d,"
               "\"swaps\":%d,\"ext_swaps\":%d%s%s,\"trace\":\"%s\"}\n",
            name, case_checks, case_failures, hw_touches, bugchecks, swaps, ext_swaps,
            extra ? "," : "", extra ? extra : "", events);
    fclose(f);
}

/* ---- M2: SetPowerState on a started unified owner --------------------------------- */
static PAGXW_ADAPTER started_owner(void)
{
    PAGXW_ADAPTER a = add_device();
    check(start_device(a) == STATUS_SUCCESS, "armed unified start succeeds");
    check(a->Started && a->DisplayStarted && J813sOwner != NULL && a->Lifecycle.epoch == 1u,
          "owner live, display started, lifecycle epoch 1");
    check(a->J813InterruptCount == 2u && a->G17IrqArmed == 1 && g17_plat.boot.running,
          "G17 firmware running and both mailbox IRQs armed");
    check(!a->PowerDomainsAcquired && !a->GpuPower.active && !a->AscCpuStarted &&
              !a->RtkitInitialized && !a->InitdataPublished,
          "the five G14 fields stay FALSE after the unified start");
    return a;
}

/* Exercise the full restart path when the first retained halt cannot
 * prove idle. The normal GPU-off fallback also gets a readback attempt. */
static void restart_halt_readback(const char *dir)
{
    static const struct {
        const char *name;
        uint32_t delay_us;
        int faulted;
        int confirmed;
    } cases[] = {
        { "restart_late_idle", STOP_WAIT_US + STOP_STEP_US, 0, 1 },
        { "restart_already_faulted", 0, 1, 1 },
        { "restart_still_running", 3u * STOP_WAIT_US, 0, 0 },
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        reset_world();
        PAGXW_ADAPTER a = started_owner();
        pmgr_gpx_pinned_on = 1;
        clear_trace();
        NTSTATUS child = AgxwSetPowerState(a, APPLE_DISPLAY_CHILD_UID, PowerDeviceD3,
                                           PowerActionShutdownReset);
        gfx1_halt_delay_us = cases[i].delay_us;
        if (cases[i].faulted) {
            /* The fault path already issued STOP before adapter D3. */
            g17_plat.boot.faulted = 1;
            cpu_stop_all(&g17_plat.boot);
        }
        uint64_t start = vticks;
        NTSTATUS adapter = AgxwSetPowerState(a, DISPLAY_ADAPTER_HW_ID, PowerDeviceD3,
                                             PowerActionShutdownReset);
        uint64_t elapsed = (vticks - start) / model_tpu();
        check(child == STATUS_SUCCESS && adapter == STATUS_SUCCESS && !bugchecks &&
                  !hw_touches && !lock_depth, "shutdown completes without illegal hardware access");
        check(cpu_writes == 4 && !g17_plat.boot.running && g17_render.PowerSuspended,
              "each firmware CPU receives exactly one STOP sequence");
        check(!pmgr_writes && !g17_plat.boot.powered_off && !g17_plat.boot.suspended_off,
              "restart keeps the mailbox powered across the second proof");
        if (cases[i].confirmed) {
            check(g17_plat.boot.retained_stop == 2 && a->G17IrqArmed == 2 &&
                      irq_hw_drains[0] == 1 && irq_hw_drains[1] == 1,
                  "only a proven halt permits the synchronous hardware drain");
            check(elapsed == cases[i].delay_us, "the retry stops waiting at the late idle response");
        } else {
            check(g17_plat.boot.retained_stop == 1 && a->G17IrqArmed == 2 && !sync_attempts &&
                      ordered("IRQ:silence-2", "mailbox-close") &&
                      elapsed == 2u * STOP_WAIT_US,
                  "a failed halt keeps the ISR discarding without a synchronous read");
        }
        check(thermal_stops == 1 && a->PagingPoisoned && a->CompletionPoisoned &&
                  a->MailboxPoisoned && a->TdrDmaQuiesced,
              "restart retains the final DMA and thermal safeguards");
        char detail[192];
        snprintf(detail, sizeof(detail), "\"elapsed_us\":%llu,\"halt\":%u,\"armed\":%d,\"power_writes\":%d",
                 (unsigned long long)elapsed, g17_plat.boot.retained_stop, (int)a->G17IrqArmed, pmgr_writes);
        save(dir, cases[i].name, detail);
    }
}

/* A final level can be asserted before Windows disconnects its ISR.
 * A software consumer alone cannot clear it if no other ISR runs. */
static void restart_pending_receive(const char *dir)
{
    static const char *names[] = {"restart_pending_rx", "restart_busy_rx", "restart_closed_rx"};
    for (unsigned i = 0; i < 3; ++i) {
        reset_world();
        PAGXW_ADAPTER a = started_owner();
        pmgr_gpx_pinned_on = 1;
        clear_trace();
        check(AgxwSetPowerState(a, APPLE_DISPLAY_CHILD_UID, PowerDeviceD3,
                                PowerActionShutdownReset) == STATUS_SUCCESS, "blank child");
        a->J813SyncMessageNumber = 1u;
        final_rx[0] = 3;
        final_rx[1] = 2;
        sync_busy = i == 1 ? 2u : 0u;
        sync_closed = i == 2;
        check(AgxwSetPowerState(a, DISPLAY_ADAPTER_HW_ID, PowerDeviceD3,
                                PowerActionShutdownReset) == STATUS_SUCCESS,
              "terminal restart reaches final DMA quiescence");
        check(!pmgr_writes && !hw_touches && !bugchecks && !lock_depth &&
                  g17_plat.boot.retained_stop == 2 && a->G17IrqArmed == 2 &&
                  a->TdrDmaQuiesced && a->MailboxPoisoned,
              "keep a powered late receiver without touching unavailable registers");
        if (sync_closed) {
            check(!irq_hw_drains[0] && !irq_hw_drains[1] && sync_attempts <= 2 &&
                      final_rx[0] == 3 && final_rx[1] == 2,
                  "closed callback boundary never authorizes a direct register read");
        } else {
            check(!final_rx[0] && !final_rx[1] && !rx_low[0] && !rx_low[1] &&
                      ordered("IRQ:silence-2", "IRQ:hw-drain-role0") &&
                      ordered("IRQ:hw-drain-role1", "mailbox-close"),
                  "no final receive left to assert either line after the ISR goes away");
            check(!sync_busy && sync_attempts == (i == 1 ? 4u : 2u),
                  "a busy callback is retried without repeating a completed drain");
        }
        char detail[160];
        snprintf(detail, sizeof(detail), "\"pending\":[%u,%u],\"attempts\":%u,\"armed\":%d",
                 final_rx[0], final_rx[1], sync_attempts, (int)a->G17IrqArmed);
        save(dir, names[i], detail);
    }
}

static void shutdown_d3(const char *dir)
{
    static const struct {
        POWER_ACTION action;
        const char *name;
        uint32_t profile;
        uint32_t gpx_before;
        uint32_t gfx_before;
        int retain;
    } cases[] = {
        { PowerActionShutdown, "shutdown", AGXW_PROFILE_J813, 0x1f0023ffu, 0x0f002300u, 0 },
        { PowerActionShutdownReset, "shutdown_reset", AGXW_PROFILE_J813, 0x1f0023ffu, 0x0f002300u, 1 },
        { PowerActionShutdownOff, "shutdown_off", AGXW_PROFILE_J813, 0x1f0023ffu, 0x0f002300u, 0 },
        { PowerActionShutdownReset, "reset_j704", AGXW_PROFILE_J704, 0x1f0023ffu, 0x0f002300u, 1 },
        { PowerActionShutdownReset, "reset_t6050", AGXW_PROFILE_T6050_C, 0x0f002300u, 0x0f002300u, 0 },
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        PAGXW_ADAPTER a;
        NTSTATUS child, adapter;
        char name[64], extra[768];
        int is_hard = (cases[i].action == PowerActionShutdown ||
                       cases[i].action == PowerActionShutdownReset);

        reset_world();
        a = started_owner();
        /* Drive retained-mailbox vs full GPU-off selection via hardware-observed
         * boot power_before (GPX ACTIVE + GFX PWRGATE vs GPX PWRGATE). */
        a->UnifiedProfileId = cases[i].profile;
        a->HardwareProfile = agxw_profile_lookup(a->UnifiedProfileId);
        check(AgxwIsUnifiedOwner(a), "shutdown profile owns the unified adapter");
        g17_plat.boot.trace.power_before[0] = cases[i].gpx_before;
        g17_plat.boot.trace.power_before[1] = cases[i].gfx_before;
        if (cases[i].retain)
            pmgr_gpx_pinned_on = 1;
        swaps = ext_swaps = 0;
        clear_trace();
        /* dxgkrnl at shutdown: the monitor (child) to D3, then the adapter. */
        child = AgxwSetPowerState(a, APPLE_DISPLAY_CHILD_UID, PowerDeviceD3, cases[i].action);
        adapter = AgxwSetPowerState(a, DISPLAY_ADAPTER_HW_ID, PowerDeviceD3, cases[i].action);
        check(child == STATUS_SUCCESS && adapter == STATUS_SUCCESS, "both D3 requests succeed");
        check(bugchecks == 0, "no VIDEO_TDR_FAILURE bugcheck");
        check(hw_touches == 0,
              "no G14 hardware entry and zero GFX/GFX1 MMIO accesses after PMGR_GFX power-off");
        check(ext_swaps == 1 && swaps == 0 && owner_run.External.active &&
                  !owner_run.Owner.panel_on && owner_run.Suspended,
              "child D3 blanks via external direct owner and adapter D3 suspends direct owner");
        if (cases[i].retain) {
            /* A final receive after disarm left GSIV 998 asserted on J813.
             * A pending level must still have a powered discard consumer. */
            check(cpu_writes >= 2 && g17_plat.boot.retained_stop == 2 &&
                      !g17_plat.boot.running && g17_render.PowerSuspended == 1,
                  "reset waits for both firmware CPUs to halt");
            check(!g17_plat.boot.powered_off && !g17_plat.boot.suspended_off &&
                      !pmgr_writes && !pmgr_gfx_off && !pmgr_gpx_off,
                  "reset leaves mailbox MMIO live until platform reset");
            check(a->G17IrqArmed == 2 && ordered("STOP:g17-asc-write", "IRQ:silence-2") &&
                      irq_hw_drains[0] == 1 && irq_hw_drains[1] == 1,
                  "late receive still has a discard consumer after halt");
            check(!floor_gpu_works, "the memory speed floor no longer waits for the GPU");
        } else {
            check(cpu_writes >= 2 && !g17_plat.boot.running && g17_plat.boot.powered_off &&
                      g17_plat.boot.suspended_off && g17_render.PowerSuspended == 1,
                  "G17 firmware halted, powered_off and suspended_off recorded");
            check(!floor_gpu_works, "the memory speed floor no longer waits for the GPU");
            check(a->G17IrqArmed == 0 && irq_hw_drains[0] == 1 && irq_hw_drains[1] == 1,
                  "both hardware I2A FIFOs drained and G17IrqArmed disarmed before PMGR_GFX off");
            check(pmgr_gfx_off == 1 && (pmgr_gpx_pinned_on ? pmgr_gpx_off == 0 : pmgr_gpx_off == 1),
                  "PMGR_GFX and PMGR_GPX powered off");
            check(ordered("STOP:g17-asc-write", "IRQ:silence-2") &&
                      ordered("IRQ:silence-2", "IRQ:hw-drain-role0") &&
                      ordered("IRQ:hw-drain-role0", "IRQ:hw-drain-role1") &&
                      ordered("IRQ:hw-drain-role1", "IRQ:disarm-0") &&
                      ordered("IRQ:disarm-0", "PMGR:gfx-off"),
                  "strict SError-safe order: ASC halt -> IRQ silence -> HW FIFO drain -> disarm -> PMGR_GFX off");
        }
        if (is_hard) {
            /* FM-P1 / FM-P5: hard shutdown also stops thermal and runs fail-stop poison. */
            check(thermal_stops == 1 &&
                      a->PagingPoisoned == 1 && a->CompletionPoisoned == 1 && a->MailboxPoisoned == 1 &&
                      (a->MailboxWorkQueued & AGXW_MAILBOX_WORK_CLOSED) && !a->FirmwareBooted &&
                      a->TdrDmaQuiesced == 1 && a->TdrDeferredAbandon == 0,
                  "hard shutdown stops thermal and poisons paging/completion/mailbox");
        } else {
            /* FM-P5: Fast Startup (ShutdownOff) powers GPU off cleanly WITHOUT poisoning
             * so D0 resume can cold-restart the GPU. */
            check(thermal_stops == 0 &&
                      a->PagingPoisoned == 0 && a->CompletionPoisoned == 0 && a->MailboxPoisoned == 0 &&
                      a->FirmwareBooted && a->TdrDmaQuiesced == 0,
                  "Fast Startup powers off GPU without poisoning the adapter");
        }
        if (!cases[i].retain) {
            /* Cold re-invocation of on_power_state(0) after powered_off must NOT touch HW I2A MMIO (FM-P2). */
            AgxwG17OnPowerState(&g17_plat, AGXW_G17_POWER_HOOK_OFF);
            check(irq_cold_disarms == 1 && irq_hw_drains[0] == 1 && irq_hw_drains[1] == 1 && hw_touches == 0,
                  "cold on_power_state(0) after powered_off skips HW FIFO MMIO");
        }
        check(a->Display.AdapterPowerState == PowerDeviceD3 && a->Started && a->DisplayStarted,
              "display adapter D3 recorded; nothing unpublished");
        check(lock_depth == 0, "no lock held on return");
        snprintf(name, sizeof(name), "shutdown_d3_%s", cases[i].name);
        snprintf(extra, sizeof(extra),
                 "\"action\":%d,\"child_status\":%d,\"adapter_status\":%d,\"left\":{\"PagingPoisoned\":%d,"
                 "\"CompletionPoisoned\":%d,\"MailboxPoisoned\":%d,\"MailboxClosed\":%d,\"FirmwareBooted\":%d,"
                 "\"TdrDmaQuiesced\":%d,\"G17IrqArmed\":%d,\"pmgr_gfx_off\":%d,\"pmgr_gpx_off\":%d,"
                 "\"pmgr_gpx_pinned_on\":%d,\"g17_firmware_running\":%d,\"g17_powered_off\":%d,"
                 "\"irq_drains\":[%d,%d],\"owner_suspended\":%d}",
                 (int)cases[i].action, (int)child, (int)adapter, a->PagingPoisoned, a->CompletionPoisoned,
                 a->MailboxPoisoned, (a->MailboxWorkQueued & AGXW_MAILBOX_WORK_CLOSED) != 0,
                 a->FirmwareBooted, a->TdrDmaQuiesced, a->G17IrqArmed, pmgr_gfx_off, pmgr_gpx_off,
                 pmgr_gpx_pinned_on, g17_plat.boot.running, g17_plat.boot.powered_off,
                 irq_hw_drains[0], irq_hw_drains[1], owner_run.Suspended);
        save(dir, name, extra);
    }
}

/* FM-P5: Hibernate / Sleep power off G17 GPU cleanly without poisoning; warm runtime D3
 * (PowerActionNone) suspends render without halting ASC, disarming IRQs, or cutting PMGR_GFX. */
static void sleep_and_warm_d3(const char *dir)
{
    PAGXW_ADAPTER a;
    NTSTATUS s;

    /* Hibernate */
    reset_world();
    a = started_owner();
    pmgr_gpx_pinned_on = 1;
    clear_trace();
    s = AgxwSetPowerState(a, DISPLAY_ADAPTER_HW_ID, PowerDeviceD3, PowerActionHibernate);
    check(s == STATUS_SUCCESS && bugchecks == 0 && hw_touches == 0,
          "Hibernate D3 succeeds with no bugcheck and no unexpected hardware touch");
    check(!g17_plat.boot.running && g17_plat.boot.powered_off && g17_plat.boot.suspended_off &&
              a->G17IrqArmed == 0 && pmgr_gfx_off == 1 && irq_hw_drains[0] == 1 && irq_hw_drains[1] == 1,
          "Hibernate halts ASC, drains/disarms IRQs, and powers off PMGR_GFX");
    check(!floor_gpu_works, "the memory speed floor no longer waits for the GPU");
    check(a->PagingPoisoned == 0 && a->CompletionPoisoned == 0 && a->MailboxPoisoned == 0,
          "Hibernate leaves adapter unpoisoned for D0 cold restart");
    save(dir, "sleep_d3_hibernate", NULL);

    /* Warm runtime D3 (PowerActionNone) */
    reset_world();
    a = started_owner();
    clear_trace();
    s = AgxwSetPowerState(a, DISPLAY_ADAPTER_HW_ID, PowerDeviceD3, PowerActionNone);
    check(s == STATUS_SUCCESS && bugchecks == 0 && hw_touches == 0,
          "warm runtime D3 succeeds with no bugcheck and no unexpected hardware touch");
    check(g17_render.PowerSuspended == 1 && render_poll_pauses == 1 &&
              g17_plat.boot.running && !g17_plat.boot.powered_off &&
              cpu_writes == 0 && pmgr_gfx_off == 0 && a->G17IrqArmed == 1,
          "warm runtime D3 suspends render without halting ASC, disarming IRQs, or cutting PMGR_GFX");
    check(a->PagingPoisoned == 0 && a->CompletionPoisoned == 0 && a->MailboxPoisoned == 0,
          "warm runtime D3 leaves adapter unpoisoned");
    save(dir, "warm_d3_none", NULL);

    /* Fast Startup GPU-off failure fallback (PMGR_GFX refuses PS_PWRGATE) */
    reset_world();
    a = started_owner();
    pmgr_gfx_refuse_off = 1;
    clear_trace();
    s = AgxwSetPowerState(a, DISPLAY_ADAPTER_HW_ID, PowerDeviceD3, PowerActionShutdownOff);
    check(s == STATUS_DEVICE_HARDWARE_ERROR && bugchecks == 0 && hw_touches == 0,
          "ShutdownOff GPU-off failure returns error without bugcheck or G14 hardware touch");
    check(thermal_stops == 1 && a->PagingPoisoned == 1 && a->CompletionPoisoned == 1 &&
              a->MailboxPoisoned == 1 && a->TdrDmaQuiesced == 1 && a->G17IrqArmed == 0,
          "ShutdownOff GPU-off failure disarms IRQs and falls back to thermal stop + fail-stop poison");
    save(dir, "shutdown_off_gpu_off_fails", NULL);
}

/* The same with a transient owner still busy (the 2 ms poll worker). */
static void shutdown_d3_owner_busy(const char *dir)
{
    PAGXW_ADAPTER a;
    NTSTATUS s;
    reset_world();
    a = started_owner();
    clear_trace();
    a->HardwareCompletionPollWorkActive = 1;
    s = AgxwSetPowerState(a, DISPLAY_ADAPTER_HW_ID, PowerDeviceD3, PowerActionShutdown);
    check(s == STATUS_SUCCESS && bugchecks == 0 && hw_touches == 0,
          "a busy poll worker: success, no bugcheck, no hardware");
    check(a->TdrDeferredAbandon == 1 && a->TdrDmaQuiesced == 1 &&
              g17_plat.boot.powered_off && a->G17IrqArmed == 0,
          "G17 powers off cleanly and quiesce returns TRUE with abandon deferred");
    save(dir, "shutdown_d3_owner_busy", NULL);
}

/* FM-P4: hard shutdown when render work stays stuck (2 s drain timeout in AgxwG17RenderSuspend). */
static void shutdown_d3_render_busy(const char *dir)
{
    PAGXW_ADAPTER a;
    NTSTATUS s;
    reset_world();
    a = started_owner();
    g17_render.Outstanding = 1;
    clear_trace();
    s = AgxwSetPowerState(a, DISPLAY_ADAPTER_HW_ID, PowerDeviceD3, PowerActionShutdownReset);
    check(s == STATUS_SUCCESS && bugchecks == 0 && hw_touches == 0,
          "busy-render hard shutdown still succeeds cleanly with no bugcheck or G14 touch");
    check(g17_render.PowerSuspended == 1 && !g17_plat.boot.powered_off && pmgr_gfx_off == 0,
          "busy-render timeout marks PowerSuspended without cutting power mid-DMA");
    check(thermal_stops == 1 && a->PagingPoisoned == 1 && a->CompletionPoisoned == 1 &&
              a->MailboxPoisoned == 1 && a->TdrDmaQuiesced == 1,
          "hard shutdown still runs thermal stop and fail-stop poison after bounded drain timeout");
    check(g17_plat.boot.running && !cpu_writes && !pmgr_writes &&
              !sync_attempts && !g17_plat.boot.retained_stop,
          "a busy renderer never grants permission to stop firmware or drain hardware");
    check(a->G17IrqArmed == 2 && render_poll_pauses &&
              ordered("IRQ:silence-2", "mailbox-close") &&
              ordered("G17:pause-poll", "mailbox-close"),
          "late interrupts and timer ticks must not wake the poisoned renderer");
    save(dir, "shutdown_d3_render_busy", NULL);
}

/* A prior fault can leave the renderer lost and the window unavailable. */
static void restart_lost_off(const char *dir)
{
    reset_world();
    PAGXW_ADAPTER a = started_owner();
    g17_render.Lost = 1;
    a->G17IrqArmed = 0;
    a->G17GpuOff = pmgr_gfx_off = 1;
    clear_trace();
    check(AgxwSetPowerState(a, DISPLAY_ADAPTER_HW_ID, PowerDeviceD3,
                            PowerActionShutdownReset) == STATUS_SUCCESS,
          "restart after a prior forced GPU power cut");
    check(!a->G17IrqArmed && !cpu_writes && !pmgr_writes && !hw_touches &&
              !sync_attempts && !bugchecks && a->TdrDmaQuiesced,
          "lost GPU stays disarmed and inaccessible");
    save(dir, "restart_lost_off", NULL);
}

/* Monitor off, then wake, on the started owner (no adapter D3). */
static void monitor_off_on(const char *dir)
{
    PAGXW_ADAPTER a;
    NTSTATUS off, on;
    reset_world();
    a = started_owner();
    swaps = ext_swaps = 0;
    clear_trace();
    off = AgxwSetPowerState(a, APPLE_DISPLAY_CHILD_UID, PowerDeviceD3, PowerActionNone);
    on = AgxwSetPowerState(a, APPLE_DISPLAY_CHILD_UID, PowerDeviceD0, PowerActionNone);
    check(off == STATUS_SUCCESS && on == STATUS_SUCCESS, "monitor off and on succeed");
    check(ext_swaps == 2 && swaps == 0 && has("DCP-EXT-SWAP:blank") && has("DCP-EXT-SWAP:restore"),
          "active external scanout routes panel power through asi_direct_external_panel_power");
    check(display_off_calls == 2 && has("G17:display-off") && has("G17:display-on"),
          "child D3/D0 notifies G17 render display-off state");
    check(hw_touches == 0 && bugchecks == 0 && a->PagingPoisoned == 0 && cpu_writes == 0,
          "no GPU quiesce, no ASC write, no G14 hardware touch");
    check(wake_promote == 1 && owner_run.Owner.panel_on,
          "wake promotes deferred presents once AppleDisplayDirectOwnerPanelOn is TRUE");
    save(dir, "monitor_off_on", NULL);
    /* Control: without the external scanout held, the same requests blank and
     * restore through asi_direct_owner_panel_power. */
    reset_world();
    owner_external_on_flip = 0;
    a = started_owner();
    swaps = ext_swaps = 0;
    clear_trace();
    (void)AgxwSetPowerState(a, APPLE_DISPLAY_CHILD_UID, PowerDeviceD3, PowerActionNone);
    (void)AgxwSetPowerState(a, APPLE_DISPLAY_CHILD_UID, PowerDeviceD0, PowerActionNone);
    check(swaps == 2 && ext_swaps == 0 && has("DCP-SWAP:blank") && has("DCP-SWAP:restore") &&
              hw_touches == 0,
          "control: without external scanout the direct owner blanks and restores");
    save(dir, "monitor_off_on_control_no_external", NULL);
}

/* ---- M1: Remove ----------------------------------------------------------------------- */
static int unified_stop_ran(void)
{ return has("STOP:flip-quiesce") || has("STOP:queue-proof") || cpu_writes != 0 || display_stops != 0; }
static int any_stop_ran(void) { return has("STOP:") || cpu_writes != 0 || display_stops != 0; }

static void armed_boot_flow(const char *dir, const char *name, int first_armed, int first_admitted)
{
    PAGXW_ADAPTER a, b;
    NTSTATUS s1, r, s2;
    char extra[512];
    reset_world();
    if (!first_armed) reg_unified_arm = 0, reg_dcp_session_arm = 0;
    if (!first_admitted) reg_dcp_session_arm = 0;
    a = add_device();
    s1 = start_device(a);
    check(s1 == STATUS_NOT_SUPPORTED && get_info_calls == 1 && v1_writes == 1 && v1_blocked == 7u &&
              v1_status == 0,
          "the boot-time start is refused by the admission (V1 blocked 7, resources admitted)");
    check(a->J813UnifiedResourcesReady && AppleDisplayDirectEmbeddedDevice == &a->Display &&
              AppleDisplayDirectEmbeddedClaimed == 1,
          "the refused preflight holds the inventory claim (the display core's file-statics)");
    check(!a->J813UnifiedArmConsumed && arm_reads == 0 && a->StartMode == 0 && !a->J813NoGpuProducer,
          "the refusal consumed no arm, set no StartMode and no NoGpuProducer");
    check(!start_marker_claimed, "the refusal did not claim the once-per-boot marker");
    clear_trace();
    r = AgxwRemoveDevice(a);
    check(r == STATUS_SUCCESS, "Remove after the refusal succeeds (as today)");
    check(has("STOP:fence-dependency-abort") && freed_adapter.pnp_stop_attempts == 0 &&
              freed_adapter.epoch == 0u,
          "Stop's G14 entry ran: submissions drained, AgxwStopGpuDevice returned at ALREADY "
          "(COLD lifecycle: no stop attempt counted)");
    check(hw_touches == 0, "no hardware: the G14 branch on a never-started adapter touches nothing");
    check(has("REMOVE:flip-finalize") && claim_free(),
          "the inventory claim is released (RemoveEmbedded -> EmbeddedRemoveComplete)");
    check(freed_adapter.freed && has("FREE:adapter"), "the context is freed");
    check(driver_object_refs == 0 && pdo_refs == 0, "no pin: no arm was consumed");
    check(remove_record_ok(),
          "the runner's proof: AgxwUnifiedRemoveV1 written once, after the claim release, "
          "before the free, stamped with this boot's start");
    reg_unified_arm = J813_UNIFIED_ARM_VALUE, reg_dcp_session_arm = J813_DCP_SESSION_ARM_VALUE;
    clear_trace();
    b = add_device();
    check(b != NULL && !b->J813UnifiedResourcesReady && !b->J813UnifiedArmConsumed &&
              !b->J813NoGpuProducer && b->StartMode == 0 && b->Lifecycle.epoch == 0u &&
              !b->Display.EmbeddedResourceInventoryReady,
          "the restart's context is fresh: no flag of the refused start");
    s2 = start_device(b);
    check(s2 == STATUS_SUCCESS && b->Started && AppleDisplayDirectEmbeddedDevice == &b->Display,
          "the armed start claims the inventory and starts");
    check(get_info_calls == 2 && v1_writes == 2 && v1_blocked == 0u && v1_status == 0,
          "no refusal: past the top of the preflight, the claim succeeded, admitted (V1 blocked 0)");
    check(driver_object_refs == 1 && pdo_refs == 1 && other_refs == 0,
          "the armed start's arm consumption pinned the driver object and the PDO, once");
    check(remove_record.writes == 1, "the armed start writes no Remove record");
    snprintf(extra, sizeof(extra),
             "\"first_status\":%d,\"remove_status\":%d,\"armed_status\":%d,\"armed_arm_consumed\":%d",
             (int)s1, (int)r, (int)s2, b->J813UnifiedArmConsumed);
    save(dir, name, extra);
}

static void same_context_restart(const char *dir)
{
    PAGXW_ADAPTER a;
    NTSTATUS s1, s2;
    char extra[256];
    reset_world();
    reg_unified_arm = 0, reg_dcp_session_arm = 0;
    a = add_device();
    s1 = start_device(a);
    reg_unified_arm = J813_UNIFIED_ARM_VALUE, reg_dcp_session_arm = J813_DCP_SESSION_ARM_VALUE;
    clear_trace();
    s2 = start_device(a);
    check(s1 == STATUS_NOT_SUPPORTED && s2 == STATUS_INVALID_DEVICE_STATE && get_info_calls == 1 &&
              v1_writes == 1,
          "a same-context restart is refused at the top of the preflight (no device query, no record)");
    check(arm_reads == 0 && reg_unified_arm == J813_UNIFIED_ARM_VALUE && hw_touches == 0,
          "fail-safe: the arm is not consumed; no hardware");
    check(remove_record.writes == 0,
          "no AgxwUnifiedRemoveV1 this boot: the runner can tell the context was reused");
    snprintf(extra, sizeof(extra), "\"first_status\":%d,\"restart_status\":%d", (int)s1, (int)s2);
    save(dir, "same_context_restart_refused", extra);
}

static void failed_start_remove(const char *dir)
{
    static const struct { int stage; const char *name; } st[] = {
        { 2, "arm_stuck" }, { -1, "marker" }, { 3, "pool" }, { 4, "gpu_boot" }, { 5, "queues" },
        { 6, "dcp_start" }, { 7, "source_count" }, { 8, "flip_start" },
    };
    for (unsigned i = 0; i < sizeof(st) / sizeof(st[0]); i++) {
        PAGXW_ADAPTER a;
        NTSTATUS s, r;
        unsigned frees_before;
        char name[64], extra[256];
        reset_world();
        a = add_device();
        if (st[i].stage == 2) arm_stuck = 1;
        else if (st[i].stage == -1) start_marker_claimed = 1;
        else fail_stage = st[i].stage;
        s = start_device(a);
        check(!NT_SUCCESS(s) && !a->Started && a->Lifecycle.epoch == 0u, "the start fails");
        check(a->J813UnifiedArmConsumed, "the arm was consumed (SUCCESS or ARM_STUCK): flag set");
        clear_trace();
        frees_before = frees;
        r = AgxwRemoveDevice(a);
        check(r == STATUS_SUCCESS, "Remove returns STATUS_SUCCESS (no failing status on this path)");
        check(!any_stop_ran(), "no stop stage runs (no submit drain, flip quiesce, firmware stop, display stop)");
        check(!freed_adapter.freed && frees == frees_before && !has("REMOVE:"), "nothing is freed or released");
        check(!claim_free() && AppleDisplayDirectEmbeddedDevice == &a->Display,
              "the inventory claim is kept until reboot");
        check(hw_touches == 0 && cpu_writes == 0, "no hardware is touched");
        check(remove_record.writes == 0, "no Remove record");
        check(driver_object_refs == 1 && pdo_refs == 1 && other_refs == 0,
              "pinned once per boot: one reference on the driver object, one on the PDO, never released");
        snprintf(name, sizeof(name), "failed_start_remove_%s", st[i].name);
        snprintf(extra, sizeof(extra), "\"start_status\":%d,\"remove_status\":%d,\"lifecycle_phase\":%u",
                 (int)s, (int)r, freed_adapter.freed ? freed_adapter.phase : a->Lifecycle.phase);
        save(dir, name, extra);
    }
}

static void before_arm_remove(const char *dir)
{
    static const char *names[] = { "profile_failure", "arm_gone_at_consumption" };
    for (unsigned i = 0; i < 2; i++) {
        PAGXW_ADAPTER a;
        NTSTATUS s, r;
        char name[64], extra[256];
        DXGKRNL_INTERFACE di;
        DXGK_START_INFO si = { 0 };
        ULONG ns, nc;
        reset_world();
        a = add_device();
        if (i == 0) fail_stage = 1;
        s = preflight(a);
        check(s == STATUS_SUCCESS, "admitted");
        if (i == 1) reg_unified_arm = 0;
        di.Size = sizeof(di), di.DeviceHandle = a;
        s = AgxwG17BackendStart(a, &si, &di, &ns, &nc, TRUE);
        check(!NT_SUCCESS(s) && a->StartMode == AGXW_START_MODE_FULL && !a->J813UnifiedArmConsumed,
              "StartMode FULL was set, the arm was not consumed");
        check(i == 0 || AgxwIsUnifiedOwner(a), "the owner predicate already holds before the arm");
        clear_trace();
        r = AgxwRemoveDevice(a);
        check(r == STATUS_SUCCESS && claim_free() && freed_adapter.freed && hw_touches == 0,
              "Remove as today: the claim released, the context freed, no hardware");
        check(remove_record_ok(), "the Remove record is written (never-armed context removed)");
        check(driver_object_refs == 0 && pdo_refs == 0, "no pin: the arm was not consumed");
        snprintf(extra, sizeof(extra), "\"start_status\":%d,\"remove_status\":%d", (int)s, (int)r);
        snprintf(name, sizeof(name), "before_arm_remove_%s", names[i]);
        save(dir, name, extra);
    }
}

static int callbacks_left(PAGXW_ADAPTER a);
static void arm_callbacks(PAGXW_ADAPTER a);
static void stop_stage1_busy_keeps_pin(const char *dir)
{
    PAGXW_ADAPTER a;
    NTSTATUS st, r, c;
    char extra[128];
    DXGKARG_COMMITVIDPN args = { 0 };
    const char *first;
    reset_world();
    a = started_owner();
    check(driver_object_refs == 1 && pdo_refs == 1, "pinned at the arm's consumption");
    c = AgxwCommitVidPn(a, &args);
    arm_callbacks(a);
    fail_stage = 10;
    clear_trace();
    st = AgxwStopDevice(a);
    r = AgxwRemoveDevice(a);
    first = strstr(events, "STOP:flip-quiesce");
    check(c == STATUS_SUCCESS && st == STATUS_SUCCESS && r == STATUS_SUCCESS && first != NULL &&
              strstr(first + 1, "STOP:flip-quiesce") == NULL && !freed_adapter.freed,
          "the failed unified stop is a kept exit: SUCCESS from Stop and Remove, no retry, nothing freed");
    check(callbacks_left(a) == 0 && a->J813UnifiedKept, "the kept exit ran the software-only cancel");
    check(driver_object_refs == 1 && pdo_refs == 1 && other_refs == 0,
          "both references still held, taken once, never released");
    snprintf(extra, sizeof(extra), "\"stop_status\":%d,\"remove_status\":%d", (int)st, (int)r);
    save(dir, "stop_stage1_busy_keeps_pin", extra);
}

static void remove_after_success(const char *dir)
{
    PAGXW_ADAPTER a;
    NTSTATUS r;
    DXGKARG_COMMITVIDPN args = { 0 };
    reset_world();
    a = started_owner();
    check(AgxwCommitVidPn(a, &args) == STATUS_SUCCESS, "one commit");
    clear_trace();
    r = AgxwRemoveDevice(a);
    check(r == STATUS_SUCCESS, "Remove after success: STATUS_SUCCESS after the unified stop");
    check(unified_stop_ran() && cpu_writes > 0 && display_stops == 1 && a->PnpRetainedStop,
          "the unified stop ran first, as before (submissions, flip quiesce, firmware stop, display stop)");
    check(hw_touches == 0 && !freed_adapter.freed, "no G14 entry; nothing freed");
    check(remove_record.writes == 0, "no Remove record");
    save(dir, "remove_after_success_unchanged", NULL);
}

/* ---- M1 rulings 4, 5, 11: the A5 sequence ------------------------------------------ */
static void arm_callbacks(PAGXW_ADAPTER a)
{
    child_armed = 1;
    a->DisplayVsyncEnabled = 1, a->DisplayVsyncTimer = &vsync_timer_object, vsync_armed = 1;
    sched_armed = 1;
}
static int callbacks_left(PAGXW_ADAPTER a)
{
    (void)AgxwCompletionArmPoll(a);
    return poll_armed + sched_armed + vsync_armed + child_armed;
}

static void a5_sequence(const char *dir, const char *name, int release_post_first)
{
    PAGXW_ADAPTER a, b;
    NTSTATUS rp = STATUS_SUCCESS, st, r, s2;
    DXGK_DISPLAY_INFORMATION info;
    unsigned frees_before;
    char extra[256];
    int left;
    reset_world();
    a = started_owner();
    check(a->Lifecycle.epoch == 1u && poll_armed, "the start succeeded (epoch 1) and armed the 2 ms poll");
    arm_callbacks(a);
    frees_before = frees;
    clear_trace();
    if (release_post_first) {
        memset(&info, 0xA5, sizeof(info));
        rp = AgxwStopDeviceAndReleasePostDisplayOwnership(a, APPLE_DISPLAY_VIDPN_TARGET_ID, &info);
        check(rp == AGXW_UNIFIED_KEPT_RELEASE_POST_STATUS, "the POST-ownership DDI returns the named status");
        check(((unsigned char *)&info)[0] == 0xA5 && ((unsigned char *)&info)[sizeof(info) - 1] == 0xA5,
              "no DisplayInfo is filled");
        if (!NT_SUCCESS(rp))
            check(used == 0 && callbacks_left(a) == 4, "a failing status: the DDI touches nothing");
        else
            check(has("CANCEL:completion") && !any_stop_ran(), "a success status: the DDI only cancels");
    }
    st = AgxwStopDevice(a);
    check(st == STATUS_SUCCESS, "Stop returns STATUS_SUCCESS");
    check(cpu_writes == 0 && display_stops == 0 && hw_touches == 0 && !any_stop_ran() &&
              g17_plat.boot.running,
          "zero G17 ASC writes, zero DCP calls, no stop stage, the G17 firmware untouched");
    left = callbacks_left(a);
    check(left == 0 && dpc_flushes > 0 && a->J813UnifiedKept,
          "Stop cancelled the poll, the scheduler timer, the vsync timer and the child-connect timer; DPCs flushed");
    check(J813sOwner != NULL && !owner_run.Stopped && !has("owner-trystop"),
          "the DCP owner's service thread still runs");
    r = AgxwRemoveDevice(a);
    AgxwUnload();
    check(r == STATUS_SUCCESS && !freed_adapter.freed && frees == frees_before && !has("REMOVE:") &&
              !has("FREE:"),
          "Remove returns STATUS_SUCCESS: no unmap, no free; Unload does nothing");
    check(has("CLOSE:dxgk-boundary"), "Remove closes the dxgkrnl boundary");
    check(callbacks_left(a) == 0 && hw_touches == 0 && cpu_writes == 0,
          "after Stop returned: no producer left to call a DxgkCb, no hardware access");
    check(driver_object_refs == 1 && pdo_refs == 1 && other_refs == 0, "both references held, taken once");
    check(!claim_free() && remove_record.writes == 0, "the claim is held; no Remove record");
    clear_trace();
    b = add_device();
    s2 = start_device(b);
    check(!NT_SUCCESS(s2) && !b->J813UnifiedResourcesReady && !b->J813UnifiedArmConsumed &&
              AppleDisplayDirectEmbeddedDevice == &a->Display && hw_touches == 0 && cpu_writes == 0,
          "a re-AddDevice in the same boot fails closed on the held claim");
    snprintf(extra, sizeof(extra),
             "\"release_post_status\":%d,\"stop_status\":%d,\"remove_status\":%d,\"readd_status\":%d",
             (int)rp, (int)st, (int)r, (int)s2);
    save(dir, name, extra);
}

static void a5_after_shown(const char *dir, const char *name, int how)
{
    PAGXW_ADAPTER a;
    NTSTATUS s = STATUS_UNSUCCESSFUL, st, r;
    DXGKARG_COMMITVIDPN commit = { 0 };
    DXGKARG_PRESENT present = { 0 };
    DXGKARG_SETVIDPNSOURCEADDRESS flip = { 0 };
    AGXW_CONTEXT context;
    reset_world();
    a = started_owner();
    context.Magic = AGXW_CONTEXT_MAGIC, context.Adapter = a;
    if (how == 0) s = AgxwCommitVidPn(a, &commit);
    else if (how == 1) s = AgxwPresentDdi(&context, &present);
    else s = AgxwSetVidPnSourceAddressDdi(a, &flip);
    check(s == STATUS_SUCCESS, "one commit, present or flip accepted");
    clear_trace();
    st = AgxwStopDevice(a);
    r = AgxwRemoveDevice(a);
    check(st == STATUS_SUCCESS && unified_stop_ran() && cpu_writes > 0 && display_stops == 1,
          "the unified stop runs (flip quiesce, G17 CPU stop, display stop), as before");
    check(r == STATUS_SUCCESS && !freed_adapter.freed && hw_touches == 0, "Remove keeps the retained owner");
    save(dir, name, NULL);
}

/* ---- reviewer's cases on commit B --------------------------------------------------- */
static void kept_present_pending_d590(const char *dir)
{
    PAGXW_ADAPTER a;
    NTSTATUS st, r;
    DXGKARG_COMMITVIDPN args = { 0 };
    reset_world();
    a = started_owner();
    check(present_cb_registered && a->DisplayScanoutCallbackRegistered, "the flip start registered the completion");
    (void)AgxwCommitVidPn(a, &args);
    fail_stage = 10;
    clear_trace();
    st = AgxwStopDevice(a);
    deliver_d590();
    r = AgxwRemoveDevice(a);
    deliver_d590();
    AgxwUnload();
    check(st == STATUS_SUCCESS && r == STATUS_SUCCESS && a->J813UnifiedKept, "kept, SUCCESS");
    check(d590_dxgkcb == 0 && !present_cb_registered && has("UNREGISTER:present-completion"),
          "the D590s after Stop and after Remove reach no DxgkCb: the completion was unregistered");
    save(dir, "kept_present_pending_d590", NULL);
}

static void kept_vsync_worker_in_flight(const char *dir)
{
    PAGXW_ADAPTER a;
    NTSTATUS st, r;
    reset_world();
    a = started_owner();
    arm_callbacks(a);
    vsync_worker_past_gate = 1;
    clear_trace();
    st = AgxwStopDevice(a);
    r = AgxwRemoveDevice(a);
    if (vsync_worker_past_gate) notify_after_remove++;
    AgxwUnload();
    check(st == STATUS_SUCCESS && r == STATUS_SUCCESS, "kept, SUCCESS");
    check(notify_after_remove == 0 && has("WAIT:vsync-rundown") && has("DELETE:vsync-timer") &&
              a->DisplayVsyncTimer == NULL,
          "Remove deleted the timer with wait and waited the rundown: no NotifyInterrupt after it returns");
    save(dir, "kept_vsync_worker_in_flight", NULL);
}

static void kept_set_power_state(const char *dir)
{
    PAGXW_ADAPTER a;
    NTSTATUS s[4];
    reset_world();
    a = started_owner();
    (void)AgxwStopDevice(a);
    (void)AgxwRemoveDevice(a);
    check(a->J813UnifiedKept, "kept");
    clear_trace();
    s[0] = AgxwSetPowerState(a, APPLE_DISPLAY_CHILD_UID, PowerDeviceD3, PowerActionShutdown);
    s[1] = AgxwSetPowerState(a, DISPLAY_ADAPTER_HW_ID, PowerDeviceD3, PowerActionShutdown);
    s[2] = AgxwSetPowerState(a, DISPLAY_ADAPTER_HW_ID, PowerDeviceD0, PowerActionNone);
    s[3] = AgxwSetPowerState(a, APPLE_DISPLAY_CHILD_UID, PowerDeviceD0, PowerActionNone);
    check(s[0] == STATUS_SUCCESS && s[1] == STATUS_SUCCESS && s[2] == STATUS_SUCCESS && s[3] == STATUS_SUCCESS,
          "D3 and D0 return STATUS_SUCCESS");
    check(used == 0 && bugchecks == 0 && hw_touches == 0 && a->PagingPoisoned == 0 &&
              swaps == 0 && ext_swaps == 0 && cpu_writes == 0 && pmgr_writes == 0 &&
              irq_hw_drains[0] == 0 && irq_hw_drains[1] == 0,
          "nothing is touched: no G17 suspend/GPU-off, no quiesce, no display call, no bugcheck");
    save(dir, "kept_set_power_state", NULL);
}

/* ---- a driver update without a restart (FAILURE-MODES-live-update.md) --------------- */
/* The next driver's image: its own statics, and the arms its INF wrote. The registry
 * marker of the firmware's start stays. */
static PAGXW_ADAPTER next_driver(void)
{
    AppleDisplayDirectEmbeddedDevice = NULL, AppleDisplayDirectEmbeddedClaimed = 0;
    AgxwUnifiedImagePinned = 0, AgxwRunningPdo = NULL, J813sOwner = NULL;
    reg_unified_arm = J813_UNIFIED_ARM_VALUE, reg_dcp_session_arm = J813_DCP_SESSION_ARM_VALUE;
    memset(&freed_adapter, 0, sizeof(freed_adapter));
    record_there = record_saved, record_saved = 0;
    plan = PLAN_NONE;
    plan_has_display = 1;
    clear_trace();
    return add_device();
}
static NTSTATUS leave(PAGXW_ADAPTER a)
{
    DXGKARG_COMMITVIDPN args = { 0 };
    NTSTATUS st;
    check(AgxwCommitVidPn(a, &args) == STATUS_SUCCESS, "the desktop was shown");
    cpu_writes = display_stops = 0;
    clear_trace();
    plan = PLAN_ACCEPTED;
    st = AgxwStopDevice(a);
    check(AgxwRemoveDevice(a) == STATUS_SUCCESS && !freed_adapter.freed && hw_touches == 0,
          "Remove keeps the old context and touches nothing");
    return st;
}

static void handover_twice(const char *dir)
{
    PAGXW_ADAPTER a, b;
    int i;
    reset_world();
    a = started_owner();
    for (i = 0; i < 2; i++) {
        check(leave(a) == STATUS_SUCCESS && plan == PLAN_HELD && has("HANDOVER:hold") && record_saved == 1,
              "stopped, held, and one record left");
        check(cpu_writes == 0 && g17_plat.boot.running && a->G17IrqArmed == 1 && !pmgr_gfx_off,
              "the GPU firmware runs on and its interrupts stay");
        check(display_stops == 1, "the display was stopped once");
        b = next_driver();
        check(b->Handover == &record_left, "the next driver finds the record");
        check(start_device(b) == STATUS_SUCCESS && b->Started && b->DisplayStarted, "it starts");
        check(has("gpu-adopt") && has("job-adopt") && has("HANDOVER:display") && !has("gpu-boot"),
              "from what it was given: no second start of the firmware");
        check(cpu_writes == 0 && hw_touches == 0 && g17_plat.boot.running, "nothing was restarted");
        b->Handover = NULL; /* AgxwHandoverStarted */
        a = b;
    }
    save(dir, "handover_twice", NULL);
}

static void handover_not_possible(const char *dir)
{
    static const char *names[] = { "handover_worker_stuck", "handover_hold_refused", "handover_flip_busy" };
    unsigned i;
    for (i = 0; i < 3; i++) {
        PAGXW_ADAPTER a;
        reset_world();
        a = started_owner();
        thermal_stuck = i == 0, hold_refused = i == 1, fail_stage = i == 2 ? 10 : 0;
        check(leave(a) == STATUS_SUCCESS && plan == PLAN_NONE && record_saved == 0,
              "nothing is left for the next driver");
        if (i < 2)
            check(cpu_writes > 0 && !has("HANDOVER:hold ") && display_stops == 1,
                  "the driver stops the firmware as without an update");
        else
            check(has("HANDOVER:abandon") && a->J813UnifiedKept, "kept, as without an update");
        fail_stage = 0, start_marker_claimed = 1;
        a = next_driver();
        check(start_device(a) == STATUS_PNP_REBOOT_REQUIRED && !has("gpu-boot") && !has("gpu-adopt"),
              "the next driver asks for a restart and does not start the firmware again");
        save(dir, names[i], NULL);
    }
}

/* U24: a finished frame is not reported yet when the stop comes; soon, or never. Times in ms:
 * the GPU's work ends, its report is out, the stop goes on. */
static void handover_report_owed(const char *dir)
{
    static const struct { const char *name; unsigned work, report, stop; } at[] = {
        { "handover_report_owed", 0, 40, 40 },
        { "handover_report_never", 0, UINT32_MAX, 1000 },
        { "handover_report_after_long_work", 2000, 2040, 2040 },
        { "handover_report_never_at_the_limit", 9900, UINT32_MAX, 10900 } };
    unsigned i;
    for (i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
        int never = at[i].report == UINT32_MAX;
        PAGXW_ADAPTER a;
        uint64_t start, took;
        reset_world();
        a = started_owner();
        start = clock100;
        work_until = start + at[i].work * 10000u;
        report_owed_until = never ? UINT64_MAX : start + at[i].report * 10000u;
        hold_refused = never; /* U9: the hold has its own limit */
        check(leave(a) == STATUS_SUCCESS, "the driver stops");
        took = (clock100 - start) / 10000u;
        check(took >= at[i].stop && took < at[i].stop + 20u, "it waits as long as it has to");
        if (!never)
            check(!report_lost && plan == PLAN_HELD && record_saved == 1,
                  "nothing goes unreported, and the next driver gets its record");
        else
            check(report_lost && plan == PLAN_NONE && record_saved == 0 && cpu_writes > 0 && display_stops == 1,
                  "then the stop goes on as without an update");
        save(dir, at[i].name, NULL);
    }
}

static void handover_desktop_no_display(const char *dir)
{
    PAGXW_ADAPTER a, b;
    reset_world();
    a = started_owner();
    plan_has_display = 0;
    check(leave(a) == STATUS_SUCCESS && plan == PLAN_HELD && has("HANDOVER:hold") && record_saved == 1,
          "desktop stopped, held, and one GPU-only record left");
    check(record_left.HasDisplay == 0u, "HasDisplay=0 recorded for DisplayExt/desktop Mac");
    b = next_driver();
    check(b->Handover == &record_left && b->Handover->HasDisplay == 0u,
          "next driver claims GPU-only handover record");
    check(start_device(b) == STATUS_SUCCESS && b->Started && b->DisplayStarted,
          "desktop start succeeds from GPU-only handover");
    check(has("gpu-adopt") && has("job-adopt") && !has("HANDOVER:display") && !has("gpu-boot"),
          "adopts GPU without Direct DCP accept and without second GPU boot");
    check(cpu_writes == 0 && hw_touches == 0 && g17_plat.boot.running, "nothing restarted");
    b->Handover = NULL;
    save(dir, "handover_desktop_no_display", NULL);
}

static void handover_start_fails(const char *dir)
{
    static const struct { const char *name; int stage; } at[] = {
        { "handover_start_refused", 0 }, { "handover_gpu_fails", 4 }, { "handover_queues_fail", 5 },
        { "handover_job_fails", 9 }, { "handover_display_fails", 6 } };
    unsigned i;
    for (i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
        PAGXW_ADAPTER a, b;
        reset_world();
        a = started_owner();
        check(leave(a) == STATUS_SUCCESS && plan == PLAN_HELD, "held");
        b = next_driver();
        fail_stage = at[i].stage;
        if (at[i].stage == 0) reg_unified_arm = 0;
        check(!NT_SUCCESS(start_device(b)) && !has("gpu-boot"), "the start fails and starts nothing");
        check(AgxwStopDevice(b) == STATUS_SUCCESS && AgxwRemoveDevice(b) == STATUS_SUCCESS, "it leaves");
        check(!freed_adapter.freed && cpu_writes == 0 && hw_touches == 0 && g17_plat.boot.running,
              "and keeps what the interrupt routines still use");
        save(dir, at[i].name, NULL);
    }
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    shutdown_d3(argv[1]);
    restart_halt_readback(argv[1]);
    restart_pending_receive(argv[1]);
    sleep_and_warm_d3(argv[1]);
    shutdown_d3_owner_busy(argv[1]);
    shutdown_d3_render_busy(argv[1]);
    restart_lost_off(argv[1]);
    monitor_off_on(argv[1]);
    armed_boot_flow(argv[1], "boot157_unarmed_then_armed", 0, 1);
    armed_boot_flow(argv[1], "boundary_armed_admission_refused", 1, 0);
    same_context_restart(argv[1]);
    failed_start_remove(argv[1]);
    before_arm_remove(argv[1]);
    remove_after_success(argv[1]);
    stop_stage1_busy_keeps_pin(argv[1]);
    a5_sequence(argv[1], "a5_stop_remove_unload", 0);
    a5_sequence(argv[1], "a5_release_post_stop_remove_unload", 1);
    a5_after_shown(argv[1], "a5_after_commit_runs_unified_stop", 0);
    a5_after_shown(argv[1], "a5_after_present_runs_unified_stop", 1);
    a5_after_shown(argv[1], "a5_after_flip_runs_unified_stop", 2);
    kept_present_pending_d590(argv[1]);
    kept_vsync_worker_in_flight(argv[1]);
    kept_set_power_state(argv[1]);
    handover_twice(argv[1]);
    handover_desktop_no_display(argv[1]);
    handover_not_possible(argv[1]);
    handover_report_owed(argv[1]);
    handover_start_fails(argv[1]);
    printf("{\"result\":\"%s\",\"checks\":%u,\"failures\":%u}\n", failures ? "FAIL" : "PASS", checks,
           failures);
    return failures != 0;
}
