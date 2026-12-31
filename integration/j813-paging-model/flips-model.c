/* SPDX-License-Identifier: MIT */
/* The fifth program, flips (item 178-flips): what the REAL flip DDIs of
 * km/AppleAgxWddmDisplay.c reach outside the bodies copied into gen-flips.c.
 * Included before those bodies (one translation unit, so the sliced
 * AGXW_ADAPTER is visible). What each stand-in records, and why it cannot
 * hide the item's failure modes (FAILURE-MODES-178-flips.md):
 * - IRQL is the case's: a DDI call runs at HARNESS_DIRQL, as dxgkrnl calls a
 *   FlipOnVSyncMmIo driver. A registry open or write above PASSIVE, or a
 *   pushlock above APC_LEVEL, is counted as a violation (F9, F26), never
 *   performed.
 * - The registry keeps every value written to the driver key, its writes and
 *   its flushes (F8): the end-of-boot read is a read of these values.
 * - Allocations count their references, so a drop that keeps one shows
 *   (F2).
 * - DxgkCbNotifyInterrupt records every report dxgkrnl received: the legacy
 *   address, the base MPO plane's address, the MPO2 PresentIds (F14-F19,
 *   F25); a report made after the case marked the adapter stopped is
 *   counted. */
#include "agx_time.h"

static struct {
    int irql;
    int lock_held, critical;
    unsigned violations;            /* registry above PASSIVE, pushlock above APC_LEVEL */
    unsigned reg_opens, reg_flushes;
    struct { char name[64]; uint8_t data[256]; ULONG size; unsigned writes; } reg[16];
    struct { int type; int64_t value; int enabled; } report[1024];
    unsigned report_n;
    unsigned notifies, notify_after_stop;
    int stopped;                    /* StopDevice has returned (the case says so) */
    unsigned queue_dpc, service_requests, completion_dpcs;
    LONG64 qpc;
    unsigned trace_writes;
    int synchronize_fails;          /* AgxwSynchronizeDxgkInterrupt answers busy */
    unsigned dcp_calls;             /* any call into the display's scan-out interface or library */
    /* 178-flipswitch. The trace's last persistence reason (any IRQL). D1: the ledger's display hold per
     * aperture page (the entries' DisplayReferenceCount, Memory.c AgxwReferenceDisplayPhysicalPagesLocked /
     * AgxwDereferenceDisplayPhysicalPagesLocked), UnmapScanout made to succeed, and the order of DART removals
     * ('U' n) and page releases ('R' n) of surface handle 0x100 + n. */
    int trace_last_reason;
    unsigned trace_calls;
    unsigned hold[32768];
    int dcp_unmap_ok;
    char dcp_log[64];
    unsigned dcp_log_len;
} M;
static void model_dcp_log(char what, unsigned n)
{
    if (M.dcp_log_len + 2u < sizeof(M.dcp_log)) {
        M.dcp_log[M.dcp_log_len++] = what;
        M.dcp_log[M.dcp_log_len++] = (char)('0' + (n % 10u));
    }
}
/* Paging.c:3557-3579 (ed4708b8): an UNMAP whose range overlaps a ledger entry the display holds
 * (DisplayReferenceCount != 0) is refused (detail UNMAP_DISPLAY) and waits up to 1 s for the flip worker's
 * removal (3800-3816); with no hold it goes through at once. TRUE: this UNMAP would wait. */
static int model_unmap_would_wait(SIZE_T first, SIZE_T pages)
{
    for (SIZE_T p = first; p < first + pages && p < 32768u; p++)
        if (M.hold[p] != 0u) return 1;
    return 0;
}

/* ---------------------------------------------------------------- IRQL, locks */
KIRQL KeGetCurrentIrql(void) { return (KIRQL)M.irql; }
void KeEnterCriticalRegion(void) { M.critical++; }
void KeLeaveCriticalRegion(void) { M.critical--; }
void ExAcquirePushLockExclusive(EX_PUSH_LOCK *lock)
{
    if (M.irql > APC_LEVEL) M.violations++;
    assert(!lock->held);
    lock->held = 1;
    M.lock_held++;
}
void ExReleasePushLockExclusive(EX_PUSH_LOCK *lock) { assert(lock->held); lock->held = 0; M.lock_held--; }
void ExAcquirePushLockShared(EX_PUSH_LOCK *lock) { ExAcquirePushLockExclusive(lock); }
void ExReleasePushLockShared(EX_PUSH_LOCK *lock) { ExReleasePushLockExclusive(lock); }

/* ---------------------------------------------------------------- time */
LARGE_INTEGER KeQueryPerformanceCounter(PLARGE_INTEGER frequency)
{
    LARGE_INTEGER v;
    if (frequency) frequency->QuadPart = 10000000;
    v.QuadPart = ++M.qpc;
    return v;
}
ULONG64 KeQueryInterruptTime(void) { return (ULONG64)M.qpc; }
ULONG64 _ReadStatusReg(int reg)
{
    if (reg == ARM64_CNTFRQ_EL0)
        return UINT64_C(24000000);
    return (ULONG64)(M.qpc * 24);
}
NTSTATUS KeDelayExecutionThread(KPROCESSOR_MODE mode, BOOLEAN alertable, PLARGE_INTEGER interval)
{
    (void)mode; (void)alertable;
    M.qpc += interval != NULL && interval->QuadPart < 0 ? -interval->QuadPart : 10000;
    return STATUS_SUCCESS;
}
struct agxw_kmd_wait_record *AgxwKmdWaitRecord(PAGXW_ADAPTER Adapter) { (void)Adapter; return NULL; }

/* ---------------------------------------------------------------- pool, timers, DPCs, work items */
void *ExAllocatePool2(ULONG64 flags, SIZE_T bytes, ULONG tag) { (void)flags; (void)tag; return calloc(1, bytes); }
void ExFreePoolWithTag(void *p, ULONG tag) { (void)tag; free(p); }
void ExFreePool(void *p) { free(p); }
void ExQueueWorkItem(PWORK_QUEUE_ITEM item, WORK_QUEUE_TYPE type) { (void)type; item->Queued = 1; }
PEX_TIMER ExAllocateTimer(PEXT_CALLBACK callback, PVOID context, ULONG attributes)
{ (void)callback; (void)context; (void)attributes; return NULL; }
BOOLEAN ExCancelTimer(PEX_TIMER timer, PVOID parameters) { (void)timer; (void)parameters; return TRUE; }
BOOLEAN ExDeleteTimer(PEX_TIMER timer, BOOLEAN cancel, BOOLEAN wait, PVOID parameters)
{ (void)timer; (void)cancel; (void)wait; (void)parameters; return TRUE; }
BOOLEAN ExSetTimer(PEX_TIMER timer, LONGLONG due, LONGLONG period, PVOID parameters)
{ (void)timer; (void)due; (void)period; (void)parameters; return TRUE; }
void KeInitializeTimerEx(PKTIMER timer, TIMER_TYPE type) { (void)timer; (void)type; }
BOOLEAN KeCancelTimer(PKTIMER timer) { (void)timer; return FALSE; }
void KeInitializeDpc(PRKDPC dpc, PKDEFERRED_ROUTINE routine, PVOID context)
{ dpc->routine = (void *)routine; dpc->context = context; }
void KeFlushQueuedDpcs(void) {}
void KeInitializeSpinLock(PKSPIN_LOCK lock) { if (lock) *lock = 0u; }
void KeAcquireSpinLock(PKSPIN_LOCK lock, PKIRQL old_irql) { (void)lock; if (old_irql) *old_irql = (KIRQL)M.irql; }
void KeReleaseSpinLock(PKSPIN_LOCK lock, KIRQL old_irql) { (void)lock; (void)old_irql; }
void KeInitializeEvent(PKEVENT event, EVENT_TYPE type, BOOLEAN state)
{ (void)type; if (event) event->cookie = (void *)(uintptr_t)state; }
void KeClearEvent(PKEVENT event) { if (event) event->cookie = NULL; }
LONG KeSetEvent(PKEVENT event, KPRIORITY increment, BOOLEAN wait)
{ (void)increment; (void)wait; LONG o = event && event->cookie ? 1 : 0; if (event) event->cookie = (void *)(uintptr_t)1u; return o; }
void KeSetImportanceDpc(PRKDPC dpc, KDPC_IMPORTANCE importance) { (void)dpc; (void)importance; }
BOOLEAN KeInsertQueueDpc(PRKDPC dpc, PVOID arg1, PVOID arg2) { (void)dpc; (void)arg1; (void)arg2; return TRUE; }
void KeStallExecutionProcessor(ULONG microseconds) { M.qpc += (LONG64)microseconds * 10; }
PKTHREAD KeGetCurrentThread(void) { return (PKTHREAD)(uintptr_t)1u; }
KPRIORITY KeSetPriorityThread(PKTHREAD thread, KPRIORITY priority) { (void)thread; return priority; }
void ExInitializeRundownProtection(PEX_RUNDOWN_REF r) { (void)r; }
BOOLEAN ExAcquireRundownProtection(PEX_RUNDOWN_REF r) { (void)r; return TRUE; }
void ExReleaseRundownProtection(PEX_RUNDOWN_REF r) { (void)r; }
void ExWaitForRundownProtectionRelease(PEX_RUNDOWN_REF r) { (void)r; }
void ExReInitializeRundownProtection(PEX_RUNDOWN_REF r) { (void)r; }

/* ---------------------------------------------------------------- registry (the driver key) */
void RtlInitUnicodeString(PUNICODE_STRING s, PCWSTR text)
{
    size_t n = 0;
    while (text[n]) n++;
    s->Buffer = (WCHAR *)text; s->Length = (USHORT)(n * 2); s->MaximumLength = (USHORT)(n * 2 + 2);
}
NTSTATUS IoOpenDeviceRegistryKey(PDEVICE_OBJECT pdo, ULONG which, ACCESS_MASK access, PHANDLE key)
{
    (void)access;
    if (M.irql != PASSIVE_LEVEL) { M.violations++; return STATUS_INVALID_DEVICE_STATE; }
    assert(which == PLUGPLAY_REGKEY_DRIVER && pdo != NULL);
    *key = (HANDLE)(uintptr_t)(0x4b450000u + ++M.reg_opens);
    return STATUS_SUCCESS;
}
NTSTATUS ZwSetValueKey(HANDLE key, PUNICODE_STRING name, ULONG index, ULONG type, PVOID data, ULONG size)
{
    char n[64];
    size_t i;
    (void)key; (void)index; (void)type;
    if (M.irql != PASSIVE_LEVEL) { M.violations++; return STATUS_INVALID_DEVICE_STATE; }
    for (i = 0; i < name->Length / 2u && i + 1 < sizeof(n); i++) n[i] = (char)name->Buffer[i];
    n[i] = 0;
    for (unsigned k = 0; k < 16u; k++) {
        if (M.reg[k].name[0] == 0 || !strcmp(M.reg[k].name, n)) {
            snprintf(M.reg[k].name, sizeof(M.reg[k].name), "%s", n);
            M.reg[k].size = size < sizeof(M.reg[k].data) ? size : (ULONG)sizeof(M.reg[k].data);
            memcpy(M.reg[k].data, data, M.reg[k].size);
            M.reg[k].writes++;
            return STATUS_SUCCESS;
        }
    }
    return STATUS_INSUFFICIENT_RESOURCES;
}
NTSTATUS ZwFlushKey(HANDLE key) { (void)key; if (M.irql != PASSIVE_LEVEL) M.violations++; M.reg_flushes++; return STATUS_SUCCESS; }
NTSTATUS ZwClose(HANDLE h) { (void)h; return STATUS_SUCCESS; }
static const uint8_t *model_reg(const char *name, ULONG *size, unsigned *writes)
{
    for (unsigned k = 0; k < 16u; k++)
        if (!strcmp(M.reg[k].name, name)) { *size = M.reg[k].size; if (writes) *writes = M.reg[k].writes; return M.reg[k].data; }
    *size = 0;
    if (writes) *writes = 0;
    return NULL;
}

/* ---------------------------------------------------------------- allocations */
typedef struct flips_alloc { int live; LONG refs; UINT width, height; D3DDDIFORMAT format; } FLIPS_ALLOC;
static FLIPS_ALLOC FA[16];
static FLIPS_ALLOC *fa_of(HANDLE h)
{
    for (unsigned k = 0; k < 16u; k++)
        if (h == (HANDLE)&FA[k]) return &FA[k];
    return NULL;
}
BOOLEAN AgxwReferenceDisplayAllocation(PAGXW_ADAPTER Adapter, HANDLE AllocationHandle, PAGXW_DISPLAY_ALLOCATION_VIEW View)
{
    FLIPS_ALLOC *a = fa_of(AllocationHandle);
    (void)Adapter;
    if (a == NULL || !a->live) return FALSE;
    a->refs++;
    memset(View, 0, sizeof(*View));
    View->Allocation = AllocationHandle;
    View->Width = a->width;
    View->Height = a->height;
    View->Format = a->format;
    View->Size = (uint64_t)a->width * a->height * 4u;
    return TRUE;
}
VOID AgxwDereferenceDisplayAllocation(PAGXW_ADAPTER Adapter, HANDLE AllocationHandle)
{
    FLIPS_ALLOC *a = fa_of(AllocationHandle);
    (void)Adapter;
    if (a != NULL) a->refs--;
}
VOID AgxwDisplaySetAllocationScanoutActive(PAGXW_ADAPTER Adapter, HANDLE AllocationHandle, BOOLEAN Active)
{ (void)Adapter; (void)AllocationHandle; (void)Active; }
BOOLEAN AgxwDisplayAllocationIsPrimary(PAGXW_ADAPTER Adapter, HANDLE AllocationHandle)
{
    FLIPS_ALLOC *a = fa_of(AllocationHandle);
    (void)Adapter;
    return a != NULL && a->live;
}
VOID AgxwDisplayQuiesceSnapshotTelemetry(PAGXW_ADAPTER Adapter, BOOLEAN FreeState)
{
    if (Adapter != NULL && FreeState && Adapter->DisplaySnapshotTelemetry != NULL) {
        free(Adapter->DisplaySnapshotTelemetry);
        Adapter->DisplaySnapshotTelemetry = NULL;
    }
}
VOID AgxwDisplayStopThread(PAGXW_ADAPTER Adapter, BOOLEAN FreeState)
{
    if (Adapter != NULL && FreeState && Adapter->DisplayFlipThread != NULL) {
        free(Adapter->DisplayFlipThread);
        Adapter->DisplayFlipThread = NULL;
    }
}
/* The real one (Memory.c:15001-15071) ends an APERTURE reference's hold on its ledger entry and zeroes every
 * retained reference; a snapshot slot's reference holds no aperture entry. */
VOID AgxwDereferenceDisplayPhysicalPagesLocked(PAGXW_ADAPTER Adapter, PAGXW_DISPLAY_PHYSICAL_REFERENCE References,
                                               SIZE_T ReferenceCount)
{
    (void)Adapter;
    if (References == NULL) return;
    for (unsigned n = 0; n < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT; n++)
        if (References == Adapter->DisplayScanoutSurfaces[n].PhysicalReferences) { model_dcp_log('R', n); break; }
    for (SIZE_T i = 0; i < ReferenceCount; i++) {
        if (References[i].Retained == 0u) continue;
        if (References[i].Fallback == AGXW_DISPLAY_REFERENCE_APERTURE && References[i].AperturePage < 32768u &&
            M.hold[References[i].AperturePage] != 0u)
            M.hold[References[i].AperturePage]--;
        memset(&References[i], 0, sizeof(References[i]));
    }
}

/* ---------------------------------------------------------------- the display's other halves */
NTSTATUS AppleDisplayLibraryBeginScanoutQuiesce(PAPPLE_DISPLAY_DEVICE Device) { (void)Device; M.dcp_calls++; return STATUS_SUCCESS; }
/* The DCP scan-out interface: every call counted (a vblank for a dropped
 * flip must touch no device, FAILURE-MODES F29). */
static NTSTATUS DcpCaps(PVOID c, struct apple_display_scanout_caps_v3 *o) { (void)c; (void)o; M.dcp_calls++; return STATUS_UNSUCCESSFUL; }
static NTSTATUS DcpMap(PVOID c, const uint64_t *p, uint32_t n, uint32_t w, uint32_t h, uint32_t s, uint32_t f,
                       APPLE_DISPLAY_SCANOUT_HANDLE *oh, uint64_t *od)
{ (void)c; (void)p; (void)n; (void)w; (void)h; (void)s; (void)f; (void)oh; (void)od; M.dcp_calls++; return STATUS_UNSUCCESSFUL; }
static NTSTATUS DcpPresent(PVOID c, APPLE_DISPLAY_SCANOUT_HANDLE h, uint32_t *sw) { (void)c; (void)h; (void)sw; M.dcp_calls++; return STATUS_UNSUCCESSFUL; }
static NTSTATUS DcpUnmap(PVOID c, APPLE_DISPLAY_SCANOUT_HANDLE h)
{
    (void)c;
    M.dcp_calls++;
    if (!M.dcp_unmap_ok) return STATUS_UNSUCCESSFUL;
    model_dcp_log('U', (unsigned)((uintptr_t)h - 0x100u));
    return STATUS_SUCCESS;
}
static NTSTATUS DcpRegister(PVOID c, APPLE_DISPLAY_PRESENT_COMPLETION_CALLBACK cb, PVOID cc)
{ (void)c; (void)cb; (void)cc; M.dcp_calls++; return STATUS_SUCCESS; }
static NTSTATUS DcpRetired(PVOID c, APPLE_DISPLAY_SCANOUT_HANDLE h, uint32_t *r) { (void)c; (void)h; if (r) *r = 1u; M.dcp_calls++; return STATUS_SUCCESS; }
/* Static in Display.c, not under test here: the flip worker, the resync
 * worker and the park DPC are only named (work items, the DPC). */
static VOID AgxwDisplayFlipWorker(PVOID Context) { (void)Context; }
static VOID AgxwDisplayResyncWorker(PVOID Context) { (void)Context; }
static VOID AgxwDisplaySnapshotTelemetryWorker(PVOID Context) { (void)Context; }
static VOID AgxwDisplayParkDpc(PKDPC Dpc, PVOID Context, PVOID A1, PVOID A2) { (void)Dpc; (void)Context; (void)A1; (void)A2; }
static volatile LONG64 g_AgxwVsyncNextDueQpc;
static KSPIN_LOCK g_AgxwVsyncScheduleLock;
static VOID AgxwDisplayVsyncArmFromNow(PAGXW_ADAPTER Adapter, LONG Period100ns) { (void)Adapter; (void)Period100ns; }
/* What the worker asks for a video frame. The case says how the map ends: it
 * fails, it makes the surface and takes the picture's reference over, or the
 * surface was there already and the reference stays with the flip. */
static enum { VIDEO_MAP_FAILS, VIDEO_MAP_NEW, VIDEO_MAP_CACHED } model_video_map;
static NTSTATUS AgxwDisplayGetOrMapVideo(PAGXW_ADAPTER Adapter, PAGXW_DISPLAY_VIDEO_FLIP Video, ULONG64 Generation,
                                         PAGXW_DISPLAY_SCANOUT_SURFACE *SurfaceOut)
{
    (void)Generation;
    if (model_video_map == VIDEO_MAP_FAILS) return STATUS_UNSUCCESSFUL;
    if (model_video_map == VIDEO_MAP_NEW) Video->View.Allocation = NULL;
    *SurfaceOut = &Adapter->DisplayScanoutSurfaces[0];
    return STATUS_SUCCESS;
}
static NTSTATUS AgxwDisplaySurfaceSetColor(PAGXW_ADAPTER Adapter, PAGXW_DISPLAY_SCANOUT_SURFACE Surface, UCHAR Colorspace,
                                           UCHAR Transfer, ULONG Nits)
{ (void)Adapter; (void)Surface; (void)Colorspace; (void)Transfer; (void)Nits; return STATUS_SUCCESS; }
/* The DDI cases show the desktop alone: no video layer is offered. */
BOOLEAN AppleDisplayDirectScanoutVideoSupported(VOID) { return FALSE; }
ULONG AgxwG17PrimaryPoolVideoShare(PAGXW_ADAPTER Adapter, struct agxw_video_record_v1 *Record)
{ (void)Adapter; (void)Record; return 0u; }
BOOLEAN AgxwDisplayAllocationIsVideo(PAGXW_ADAPTER Adapter, HANDLE AllocationHandle)
{ (void)Adapter; (void)AllocationHandle; return FALSE; }
static BOOLEAN AgxwDisplayLive(const AGXW_ADAPTER *Adapter) { return Adapter != NULL && Adapter->Started && !Adapter->Stopping; }
VOID AppleDisplayLibraryGetActiveSourceMode(const APPLE_DISPLAY_DEVICE *Device, uint32_t *WidthOut, uint32_t *HeightOut)
{ (void)Device; if (WidthOut) *WidthOut = 0u; if (HeightOut) *HeightOut = 0u; }
BOOLEAN AgxwCompletionQueueServiceDpc(PAGXW_ADAPTER Adapter) { (void)Adapter; M.service_requests++; return TRUE; }
BOOLEAN AgxwCompletionQueueDpc(PAGXW_ADAPTER Adapter) { (void)Adapter; M.completion_dpcs++; return TRUE; }
VOID AgxwWriteSetAddressTrace(PAGXW_ADAPTER Adapter, enum agxw_diagnostics_persistence_reason Reason)
{
    (void)Adapter;
    M.trace_calls++;
    M.trace_last_reason = (int)Reason;
    if (M.irql == PASSIVE_LEVEL) M.trace_writes++;
}

/* ---------------------------------------------------------------- dxgkrnl */
#define REPORT_LEGACY 1
#define REPORT_MPO 2
#define REPORT_MPO2 3
static VOID ModelNotifyInterrupt(HANDLE device, const DXGKARGCB_NOTIFY_INTERRUPT_DATA *data)
{
    (void)device;
    M.notifies++;
    if (M.stopped) M.notify_after_stop++;
    if (M.report_n >= 1024u) return;
    if (data->InterruptType == DXGK_INTERRUPT_CRTC_VSYNC) {
        M.report[M.report_n].type = REPORT_LEGACY;
        M.report[M.report_n++].value = data->CrtcVsync.PhysicalAddress.QuadPart;
    } else if (data->InterruptType == DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY) {
        M.report[M.report_n].type = REPORT_MPO;
        M.report[M.report_n].enabled = data->CrtcVsyncWithMultiPlaneOverlay.MultiPlaneOverlayVsyncInfoCount ?
            (int)data->CrtcVsyncWithMultiPlaneOverlay.pMultiPlaneOverlayVsyncInfo[0].Enabled : -1;
        M.report[M.report_n++].value = data->CrtcVsyncWithMultiPlaneOverlay.MultiPlaneOverlayVsyncInfoCount ?
            data->CrtcVsyncWithMultiPlaneOverlay.pMultiPlaneOverlayVsyncInfo[0].PhysicalAddress.QuadPart : -1;
    } else if (data->InterruptType == DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2) {
        for (UINT i = 0; i < data->CrtcVsyncWithMultiPlaneOverlay2.MultiPlaneOverlayVsyncInfoCount && M.report_n < 1024u; i++) {
            M.report[M.report_n].type = REPORT_MPO2;
            M.report[M.report_n++].value = (int64_t)data->CrtcVsyncWithMultiPlaneOverlay2.pMultiPlaneOverlayVsyncInfo[i].PresentId;
        }
    }
}
static BOOLEAN ModelQueueDpc(HANDLE device) { (void)device; M.queue_dpc++; return TRUE; }
static NTSTATUS ModelSynchronize(HANDLE device, PKSYNCHRONIZE_ROUTINE routine, PVOID context, ULONG message,
                                 PBOOLEAN result)
{
    int was = M.irql;
    (void)device; (void)message;
    M.irql = HARNESS_DIRQL;
    BOOLEAN r = routine(context);
    M.irql = was;
    if (result) *result = r;
    return STATUS_SUCCESS;
}
NTSTATUS AgxwSynchronizeDxgkInterrupt(PAGXW_ADAPTER Adapter, PKSYNCHRONIZE_ROUTINE SynchronizeRoutine, PVOID Context,
                                      ULONG MessageNumber, PBOOLEAN ReturnValue)
{
    (void)Adapter;
    if (M.synchronize_fails) { if (ReturnValue) *ReturnValue = FALSE; return STATUS_DEVICE_BUSY; }
    return ModelSynchronize(NULL, SynchronizeRoutine, Context, MessageNumber, ReturnValue);
}
