/* SPDX-License-Identifier: MIT
 *
 * The third program: what the display's removal pass (the REAL code of
 * km/AppleAgxWddmDisplay.c) reaches elsewhere. A stand-in DART: each surface
 * handle is mapped in the display's translation until UnmapScanout removes
 * it (which a case can make fail); QuerySurfaceRetired says whether it is on
 * screen; the ledger's hold on each aperture page is a count, ended by
 * AgxwDereferenceDisplayPhysicalPagesLocked. Every DART removal and every
 * release is logged in order. Part 3, step 5.
 */
#include "agxw_video_plane.h"

KIRQL model_irql = PASSIVE_LEVEL;
int model_lock_depth;

#define DM_SURFACES AGXW_DISPLAY_SCANOUT_SURFACE_COUNT
static struct {
    BOOLEAN dart[DM_SURFACES];          /* the surface is in the display's translation */
    BOOLEAN on_screen[DM_SURFACES];
    BOOLEAN unmap_fails[DM_SURFACES];
    unsigned hold[262144];              /* the ledger's display hold per aperture page */
    unsigned worker_queued, alloc_derefs;
    char log[256];                      /* 'U' n: DART removal of surface n; 'R' n: its pages released */
    unsigned log_len;
    int released_while_mapped;          /* a release of pages the DART still mapped */
    unsigned presents;
    APPLE_DISPLAY_SCANOUT_HANDLE presented; /* by the last swap */
    NTSTATUS present_status;
    unsigned pushes;
    PAGXW_DISPLAY_SCANOUT_SURFACE pushed;
} dm;

static AGXW_DISPLAY_PHYSICAL_REFERENCE dm_refs[DM_SURFACES][4];   /* each surface's references */
static unsigned dm_index(APPLE_DISPLAY_SCANOUT_HANDLE h) { return (unsigned)((uintptr_t)h - 0x100u); }
static void dm_log(char what, unsigned n)
{
    if (dm.log_len + 2u < sizeof(dm.log)) { dm.log[dm.log_len++] = what; dm.log[dm.log_len++] = (char)('0' + n); }
}
static NTSTATUS dm_unmap_scanout(PVOID Context, APPLE_DISPLAY_SCANOUT_HANDLE Handle)
{
    unsigned n = dm_index(Handle);
    (void)Context;
    if (n >= DM_SURFACES) return STATUS_INVALID_PARAMETER;
    if (dm.unmap_fails[n]) return STATUS_DEVICE_HARDWARE_ERROR;
    dm.dart[n] = FALSE;
    dm_log('U', n);
    return STATUS_SUCCESS;
}
static NTSTATUS dm_query_retired(PVOID Context, APPLE_DISPLAY_SCANOUT_HANDLE Handle, uint32_t *OutRetired)
{
    unsigned n = dm_index(Handle);
    (void)Context;
    if (n >= DM_SURFACES || OutRetired == NULL) return STATUS_INVALID_PARAMETER;
    *OutRetired = dm.on_screen[n] ? 0u : 1u;
    return STATUS_SUCCESS;
}
static NTSTATUS dm_present_scanout(PVOID Context, APPLE_DISPLAY_SCANOUT_HANDLE Handle, uint32_t *SwapId)
{
    (void)Context;
    dm.presents++;
    dm.presented = Handle;
    *SwapId = NT_SUCCESS(dm.present_status) ? dm.presents : 0u;
    return dm.present_status;
}
VOID AgxwQueueDisplayFlipWorker(PAGXW_ADAPTER Adapter) { (void)Adapter; dm.worker_queued++; }
VOID AgxwDereferenceDisplayPhysicalPagesLocked(PAGXW_ADAPTER Adapter, PAGXW_DISPLAY_PHYSICAL_REFERENCE References,
                                               SIZE_T Count)
{
    (void)Adapter;
    if (References >= &dm_refs[0][0] && References < &dm_refs[0][0] + DM_SURFACES * 4u) {
        unsigned n = (unsigned)((References - &dm_refs[0][0]) / 4);
        if (dm.dart[n]) dm.released_while_mapped++;
        dm_log('R', n);
    }
    for (SIZE_T i = 0; i < Count; i++) {
        SIZE_T page = References[i].AperturePage;
        if (References[i].Retained != 0u && References[i].Fallback == AGXW_DISPLAY_REFERENCE_APERTURE &&
            page < 262144u && dm.hold[page] != 0u)
            dm.hold[page]--;
        References[i].Retained = 0u;
    }
}
VOID AgxwDereferenceDisplayAllocation(PAGXW_ADAPTER Adapter, HANDLE Allocation)
{ (void)Adapter; (void)Allocation; dm.alloc_derefs++; }
static BOOLEAN AgxwDisplayPendingSurfaceInFlight(PAGXW_ADAPTER Adapter,
                                                 const AGXW_DISPLAY_SCANOUT_SURFACE *Surface)
{
    return Adapter != NULL && Surface != NULL &&
           InterlockedCompareExchange(&Adapter->DisplayPendingPresent.InUse, 0, 0) != 0 &&
           Adapter->DisplayPendingPresent.Surface == Surface;
}
static LONG AgxwDisplayPendingCount(PAGXW_ADAPTER Adapter)
{
    return Adapter != NULL &&
           InterlockedCompareExchange(&Adapter->DisplayPendingPresent.InUse, 0, 0) != 0 ? 1 : 0;
}
static BOOLEAN AgxwDisplayPendingPush(PAGXW_ADAPTER Adapter, uint32_t SwapId,
                                      PAGXW_DISPLAY_SCANOUT_SURFACE Surface, PHYSICAL_ADDRESS PrimaryAddress,
                                      ULONG64 Generation, ULONG SetAddressFlags, uint64_t ScanoutBasePa,
                                      const void *MpoState)
{
    (void)Adapter; (void)SwapId; (void)PrimaryAddress;
    dm.pushes++;
    dm.pushed = Surface;
    (void)Generation; (void)SetAddressFlags; (void)ScanoutBasePa; (void)MpoState;
    return FALSE;
}
