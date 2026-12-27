/* SPDX-License-Identifier: MIT
 *
 * What the CPU users of km/AppleAgxWddmMemory.c reach in other functions:
 * the row writers (they count what they write; a case may set the revoked
 * mark after so many rows, as an unmap's revoke between rows would), the
 * aperture readiness, the display reference. Included before the copied
 * functions.
 */
static struct {
    unsigned rows;                  /* rows (or linear copies) the writers wrote */
    unsigned revoke_after;          /* set the destination's mark after this many rows (0: never) */
    PAGXW_ALLOCATION revoke_target;
    unsigned references;            /* display references taken */
} um;

static void um_row(void)
{
    um.rows++;
    if (um.revoke_after != 0u && um.rows == um.revoke_after && um.revoke_target != NULL)
        um.revoke_target->BackingRevoked = 1;
}
static AGXW_ALLOCATION *AgxwAllocationFromDriverHandle(HANDLE AllocationHandle, PAGXW_ADAPTER Adapter)
{
    AGXW_ALLOCATION *a = (AGXW_ALLOCATION *)AllocationHandle;
    return a != NULL && a->Magic == AGXW_ALLOCATION_MAGIC && a->Adapter == Adapter ? a : NULL;
}
static NTSTATUS AgxwCddAllocationReadyLocked(PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    BOOLEAN RequirePrimary, uint64_t *ApertureOffset, NTSTATUS *ResolverStatus,
    struct agxw_aperture_resolve_diag *Diag)
{
    (void)Adapter; (void)RequirePrimary; (void)Diag;
    if (ApertureOffset != NULL) *ApertureOffset = (uint64_t)(uintptr_t)Allocation & 0xfff0000u;
    if (ResolverStatus != NULL) *ResolverStatus = STATUS_SUCCESS;
    return STATUS_SUCCESS;
}
static NTSTATUS AgxwCddFillRowLocked(PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Destination,
    uint64_t DestinationApertureOffset, uint64_t DestinationOffset, SIZE_T PixelCount, UINT Color)
{
    (void)Adapter; (void)Destination; (void)DestinationApertureOffset; (void)DestinationOffset;
    (void)PixelCount; (void)Color;
    um_row();
    return STATUS_SUCCESS;
}
static NTSTATUS AgxwCddCopyRowLocked(PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Source,
    uint64_t SourceApertureOffset, uint64_t SourceOffset, const AGXW_ALLOCATION *Destination,
    uint64_t DestinationApertureOffset, uint64_t DestinationOffset, SIZE_T ByteCount)
{
    (void)Adapter; (void)Source; (void)SourceApertureOffset; (void)SourceOffset; (void)Destination;
    (void)DestinationApertureOffset; (void)DestinationOffset; (void)ByteCount;
    um_row();
    return STATUS_SUCCESS;
}
static NTSTATUS AgxwCddCopyLinearApertureLocked(PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Source,
    uint64_t SourceApertureOffset, const AGXW_ALLOCATION *Destination, uint64_t DestinationApertureOffset,
    SIZE_T ByteCount)
{
    (void)Adapter; (void)Source; (void)SourceApertureOffset; (void)Destination;
    (void)DestinationApertureOffset; (void)ByteCount;
    um_row();
    return STATUS_SUCCESS;
}
BOOLEAN AgxwReferenceDisplayAllocation(PAGXW_ADAPTER Adapter, HANDLE AllocationHandle,
                                       PAGXW_DISPLAY_ALLOCATION_VIEW View)
{
    (void)Adapter;
    um.references++;
    View->Allocation = AllocationHandle;
    return TRUE;
}
BOOLEAN AgxwG17RenderCpuAccessReadyLocked(PAGXW_ADAPTER Adapter) { (void)Adapter; return TRUE; }
/* The old binding's identity checks (the shadow lookup, the source pages,
 * the alias): all answer that the binding is the allocation's own. */
static PAGXW_ALLOCATION um_shadow_owner;
static SIZE_T um_shadow_page;
static NTSTATUS AgxwFindAllocationShadowPhysicalLocked(PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
                                                       AGXW_ALLOCATION **AllocationOut, SIZE_T *PageIndexOut)
{
    (void)Adapter; (void)PhysicalAddress;
    *AllocationOut = um_shadow_owner;
    *PageIndexOut = um_shadow_page;
    return STATUS_SUCCESS;
}
static BOOLEAN AgxwAllocationSourcePagesMapped(const AGXW_ADAPTER *Adapter, const AGXW_ALLOCATION *Allocation,
                                               const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES])
{ (void)Adapter; (void)Allocation; (void)SourcePa; return TRUE; }
static BOOLEAN AgxwMemorySourceAliasMatches(const AGXW_ALLOCATION_SOURCE_ALIAS *Alias,
                                            const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES])
{ (void)Alias; (void)SourcePa; return TRUE; }
static BOOLEAN AgxwMemoryShadowLookupContainsRecordLocked(PAGXW_ADAPTER Adapter,
                                                          PAGXW_ALLOCATION_FALLBACK_RECORD Record)
{ (void)Adapter; return Record != NULL; }
static BOOLEAN AgxwAllocationShadowSourceLiveLocked(PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Allocation,
                                                    const AGXW_ALLOCATION_FALLBACK_RECORD *Record)
{ (void)Adapter; (void)Allocation; (void)Record; return TRUE; }
/* The completion's writeback goes through the record's source alias: each
 * mapping of an alias is counted as a write into the source pages. */
static uint8_t um_alias_bytes[4][16384];
static unsigned um_alias_writes, um_alias_releases, um_backing_releases;
static PVOID AgxwMemorySourceAliasMapLocked(PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION_SOURCE_ALIAS *Alias, ULONG Slot)
{ (void)Adapter; (void)Alias; um_alias_writes++; return um_alias_bytes[Slot & 3u]; }
static VOID AgxwMemorySourceAliasUnmapLocked(PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION_SOURCE_ALIAS *Alias,
                                             PVOID Mapping, ULONG Slot)
{ (void)Adapter; (void)Alias; (void)Mapping; (void)Slot; }
static VOID AgxwMemorySourceAliasRelease(PAGXW_ALLOCATION_SOURCE_ALIAS Alias) { Alias->Mdl = NULL; um_alias_releases++; }
static VOID AgxwMemoryFallbackReleaseSparseBackingLocked(PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION_FALLBACK_RECORD Record,
                                                         enum agxw_shadow_backing_event Event)
{ (void)Adapter; (void)Record; (void)Event; um_backing_releases++; }
static BOOLEAN AgxwDiagnosticsCaptureEnabled(const AGXW_ADAPTER *Adapter) { (void)Adapter; return FALSE; }
const struct agxw_hardware_profile *AgxwHardwareProfile(PAGXW_ADAPTER Adapter)
{ (void)Adapter; return agxw_profile_lookup(AGXW_PROFILE_J813); }
