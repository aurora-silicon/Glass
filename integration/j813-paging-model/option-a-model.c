/* SPDX-License-Identifier: MIT
 *
 * Host model of the 1 GiB reserved GPU local pool, system RAM, WC/WB mapping
 * observer, UAT page-table walk, and direct-binding registry for the ninth
 * program (option-a).
 */

KIRQL model_irql = PASSIVE_LEVEL;
int model_lock_depth = 0;

#define OA_LOCAL_POOL_BASE UINT64_C(0x10394000000)
#define OA_LOCAL_POOL_SIZE UINT64_C(0x40000000)
#define OA_SIM_LOCAL_BYTES (512u * 1024u) /* 512 KiB simulated window at start of 1 GiB pool */
#define OA_SIM_SYS_BASE UINT64_C(0x20000000)
#define OA_SIM_SYS_BYTES (512u * 1024u)

static uint8_t oa_local_ram[OA_SIM_LOCAL_BYTES] __attribute__((aligned(4096)));
static uint8_t oa_sys_ram[OA_SIM_SYS_BYTES] __attribute__((aligned(4096)));
static uint8_t oa_window_slot[2];

typedef struct _OA_MAP_ENTRY {
    uint64_t va;
    uint64_t pa;
    uint8_t perms;
    enum agxw_direct_cache_class cache_class;
    HANDLE alloc;
    HANDLE proc;
    BOOLEAN in_root;
    BOOLEAN in_binding;
} OA_MAP_ENTRY;

#define OA_MAX_MAPS 128u

static struct {
    BOOLEAN g14;
    BOOLEAN diag_enabled;
    BOOLEAN has_paging_root;
    uint64_t paging_root_pa;
    unsigned io_maps;
    unsigned io_unmaps;
    unsigned io_wc_maps;
    unsigned io_wb_maps;
    unsigned locked_maps;
    unsigned reserved_window_maps;
    unsigned locked_unmaps;
    unsigned reserved_window_unmaps;
    unsigned flush_write_buffers;
    unsigned memory_barriers;
    unsigned journal_calls;
    unsigned bugchecks;
    OA_MAP_ENTRY maps[OA_MAX_MAPS];
    unsigned map_count;
} oa_env;

static void oa_env_reset(void)
{
    memset(&oa_env, 0, sizeof(oa_env));
    memset(oa_local_ram, 0, sizeof(oa_local_ram));
    memset(oa_sys_ram, 0, sizeof(oa_sys_ram));
    oa_env.diag_enabled = TRUE;
    oa_env.has_paging_root = TRUE;
    oa_env.paging_root_pa = UINT64_C(0x40000000);
    model_irql = PASSIVE_LEVEL;
    model_lock_depth = 0;
}

static void oa_note_flush_write_buffer(void) { oa_env.flush_write_buffers++; }
static void oa_note_memory_barrier(void) { oa_env.memory_barriers++; }

static void KeBugCheckEx(ULONG code, ULONG_PTR a, ULONG_PTR b, ULONG_PTR c, ULONG_PTR d)
{
    (void)code; (void)a; (void)b; (void)c; (void)d;
    oa_env.bugchecks++;
    abort();
}

static uint8_t *oa_phys_ptr(uint64_t pa, SIZE_T len)
{
    if (pa >= OA_LOCAL_POOL_BASE && pa - OA_LOCAL_POOL_BASE <= OA_SIM_LOCAL_BYTES &&
        len <= OA_SIM_LOCAL_BYTES - (SIZE_T)(pa - OA_LOCAL_POOL_BASE))
        return oa_local_ram + (SIZE_T)(pa - OA_LOCAL_POOL_BASE);
    if (pa >= OA_SIM_SYS_BASE && pa - OA_SIM_SYS_BASE <= OA_SIM_SYS_BYTES &&
        len <= OA_SIM_SYS_BYTES - (SIZE_T)(pa - OA_SIM_SYS_BASE))
        return oa_sys_ram + (SIZE_T)(pa - OA_SIM_SYS_BASE);
    return NULL;
}

static PVOID MmMapIoSpaceEx(PHYSICAL_ADDRESS PhysicalAddress, SIZE_T NumberOfBytes, ULONG Protect)
{
    uint8_t *p = oa_phys_ptr((uint64_t)PhysicalAddress.QuadPart, NumberOfBytes);
    oa_env.io_maps++;
    if (Protect == (PAGE_READWRITE | PAGE_WRITECOMBINE))
        oa_env.io_wc_maps++;
    else if (Protect == PAGE_READWRITE)
        oa_env.io_wb_maps++;
    return p;
}

static VOID MmUnmapIoSpace(PVOID BaseAddress, SIZE_T NumberOfBytes)
{
    (void)BaseAddress; (void)NumberOfBytes;
    oa_env.io_unmaps++;
}

static PVOID MmMapLockedPagesSpecifyCache(PMDL Mdl, KPROCESSOR_MODE Mode, MEMORY_CACHING_TYPE Cache,
                                          PVOID Requested, ULONG BugCheck, ULONG Priority)
{
    (void)Mode; (void)Cache; (void)Requested; (void)BugCheck; (void)Priority;
    uint64_t pa = (uint64_t)Mdl->Pfn[0] << PAGE_SHIFT;
    uint8_t *p = oa_phys_ptr(pa, Mdl->ByteCount);
    if (p != NULL) oa_env.locked_maps++;
    return p;
}

static PVOID MmMapLockedPagesWithReservedMapping(PVOID Window, ULONG Tag, PMDL Mdl, MEMORY_CACHING_TYPE Cache)
{
    (void)Window; (void)Tag; (void)Cache;
    uint64_t pa = (uint64_t)Mdl->Pfn[0] << PAGE_SHIFT;
    uint8_t *p = oa_phys_ptr(pa, Mdl->ByteCount);
    if (p != NULL) oa_env.reserved_window_maps++;
    return p;
}

static VOID MmUnmapLockedPages(PVOID Base, PMDL Mdl)
{
    (void)Base; (void)Mdl;
    oa_env.locked_unmaps++;
}

static VOID MmUnmapReservedMapping(PVOID Window, ULONG Tag, PMDL Mdl)
{
    (void)Window; (void)Tag; (void)Mdl;
    oa_env.reserved_window_unmaps++;
}

BOOLEAN AgxwUsesAgx3Backend(const AGXW_ADAPTER *Adapter) { (void)Adapter; return !oa_env.g14; }
BOOLEAN AgxwIsUnifiedOwner(const AGXW_ADAPTER *Adapter) { (void)Adapter; return !oa_env.g14; }
BOOLEAN AgxwDiagnosticsCountersEnabled(const AGXW_ADAPTER *Adapter) { (void)Adapter; return oa_env.diag_enabled; }
const struct agxw_hardware_profile *AgxwHardwareProfile(PAGXW_ADAPTER Adapter)
{
    (void)Adapter;
    return agxw_profile_lookup(oa_env.g14 ? AGXW_PROFILE_G14 : AGXW_PROFILE_J813);
}
VOID AgxwG17RenderJournal(PAGXW_ADAPTER Adapter, USHORT Ddi, USHORT Reason, LONG Status, ULONG Where, ULONGLONG Detail)
{
    (void)Adapter; (void)Ddi; (void)Reason; (void)Status; (void)Where; (void)Detail;
    oa_env.journal_calls++;
}

static PAGXW_ALLOCATION AgxwAllocationFromDriverHandle(HANDLE Handle, PAGXW_ADAPTER Adapter)
{
    PAGXW_ALLOCATION a = (PAGXW_ALLOCATION)Handle;
    if (a == NULL || a->Magic != AGXW_ALLOCATION_MAGIC || a->Adapter != Adapter)
        return NULL;
    return a;
}

static BOOLEAN AgxwStandardPrimary(const AGXW_ALLOCATION *a)
{
    return a != NULL && a->Plan.primary != 0u;
}
static BOOLEAN AgxwG17RenderCpuAccessReadyLocked(PAGXW_ADAPTER Adapter) { (void)Adapter; return TRUE; }
static PAGXW_ALLOCATION_FALLBACK_RECORD AgxwMemoryFallbackAtLocked(PAGXW_ALLOCATION a, SIZE_T idx)
{
    return (a != NULL && a->FallbackRecords != NULL && idx < a->ShadowPageCount) ? &a->FallbackRecords[idx] : NULL;
}
static PAGXW_KERNEL_ALLOCATION AgxwMemoryShadowBackingAt(PAGXW_ALLOCATION a, SIZE_T idx)
{
    PAGXW_ALLOCATION_FALLBACK_RECORD r = AgxwMemoryFallbackAtLocked(a, idx);
    return (r != NULL && r->State == 2u) ? &r->Backing : NULL;
}
static NTSTATUS AgxwMemoryCopyShadowToSourcePageLocked(PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION a, SIZE_T idx)
{ (void)Adapter; (void)a; (void)idx; return STATUS_SUCCESS; }
static NTSTATUS AgxwMemoryCopySourceToShadowPageLocked(PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION a, SIZE_T idx)
{ (void)Adapter; (void)a; (void)idx; return STATUS_SUCCESS; }
static NTSTATUS AgxwMemoryCopyShadowBytesToSourcePageLocked(PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION a, SIZE_T idx)
{ (void)Adapter; (void)a; (void)idx; return STATUS_SUCCESS; }
static NTSTATUS AgxwMemoryCopySourceIntoShadowLocked(PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION_SOURCE_ALIAS *Alias,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES], const AGXW_KERNEL_ALLOCATION *Backing,
    uint64_t OutDigest[2])
{ (void)Adapter; (void)Alias; (void)SourcePa; (void)Backing; (void)OutDigest; return STATUS_SUCCESS; }
static VOID AgxwFlushShadowBackingForCpu(PAGXW_ADAPTER Adapter, const AGXW_KERNEL_ALLOCATION *Backing, BOOLEAN Invalidate)
{ (void)Adapter; (void)Backing; (void)Invalidate; }
static BOOLEAN AgxwAllocationSourcePagesMapped(const AGXW_ADAPTER *Adapter, const AGXW_ALLOCATION *Allocation,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES])
{ (void)Adapter; (void)Allocation; (void)SourcePa; return TRUE; }
static BOOLEAN AgxwMemorySourceAliasMatches(const AGXW_ALLOCATION_SOURCE_ALIAS *Alias,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES])
{ (void)Alias; (void)SourcePa; return TRUE; }
static VOID AgxwPagingLock(PAGXW_ADAPTER Adapter)
{
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
}
static VOID AgxwPagingUnlock(PAGXW_ADAPTER Adapter)
{
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
}
static BOOLEAN AgxwPagingAdapterReady(const PAGXW_ADAPTER Adapter)
{
    return Adapter != NULL && Adapter->Started && !Adapter->Stopping;
}

static NTSTATUS AgxwCddMapSpanLocked(PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Allocation,
    uint64_t ApertureOffset, uint64_t AllocationOffset, SIZE_T RequestedBytes,
    PAGXW_CDD_ALIAS_MDL Storage, PAGXW_CDD_MAPPED_SPAN Span)
{
    (void)Adapter; (void)Allocation; (void)ApertureOffset; (void)AllocationOffset;
    (void)RequestedBytes; (void)Storage; (void)Span;
    return STATUS_NOT_SUPPORTED;
}

static BOOLEAN AgxwProcessPagingRootLocked(PAGXW_ADAPTER Adapter, HANDLE ProcessHandle, uint64_t *RootPhysical)
{
    (void)Adapter; (void)ProcessHandle;
    if (!oa_env.has_paging_root) return FALSE;
    *RootPhysical = oa_env.paging_root_pa;
    return TRUE;
}

static NTSTATUS AgxwMemoryPagingVirtualWalkLocked(PAGXW_ADAPTER Adapter, uint32_t VmId,
    uint64_t VirtualAddress, uint8_t RequiredPermissions,
    struct ntasi_agx_uat_walk_cache *WalkCache, uint64_t *PhysicalAddress, int *WalkResult)
{
    (void)Adapter; (void)VmId; (void)WalkCache;
    if (WalkResult) *WalkResult = NTASI_AGX_UAT_ERR_UNMAPPED;
    for (unsigned i = 0; i < oa_env.map_count; i++) {
        if (oa_env.maps[i].in_root && oa_env.maps[i].va == VirtualAddress) {
            if (WalkResult) *WalkResult = NTASI_AGX_UAT_OK;
            if ((oa_env.maps[i].perms & RequiredPermissions) != RequiredPermissions)
                return STATUS_ACCESS_DENIED;
            *PhysicalAddress = oa_env.maps[i].pa;
            return STATUS_SUCCESS;
        }
    }
    return STATUS_INVALID_ADDRESS;
}

static NTSTATUS AgxwMemoryPagingVirtualWalkRootLocked(PAGXW_ADAPTER Adapter, uint64_t RootPhysical,
    uint64_t VirtualAddress, uint8_t RequiredPermissions, uint64_t *PhysicalAddress, int *WalkResult)
{
    (void)Adapter;
    if (WalkResult) *WalkResult = NTASI_AGX_UAT_ERR_ARGUMENT;
    if (RootPhysical == 0u || RootPhysical != oa_env.paging_root_pa)
        return STATUS_INVALID_ADDRESS;
    return AgxwMemoryPagingVirtualWalkLocked(Adapter, 0u, VirtualAddress, RequiredPermissions, NULL, PhysicalAddress, WalkResult);
}

static NTSTATUS AgxwDirectBindingResolveAllocationLocked(PAGXW_ADAPTER Adapter, HANDLE ProcessHandle,
    HANDLE AllocationHandle, uint64_t VirtualAddress, uint64_t *PhysicalAddress,
    enum agxw_direct_cache_class *CacheClass)
{
    (void)Adapter;
    for (unsigned i = 0; i < oa_env.map_count; i++) {
        if (oa_env.maps[i].in_binding && oa_env.maps[i].proc == ProcessHandle &&
            oa_env.maps[i].alloc == AllocationHandle && oa_env.maps[i].va == VirtualAddress) {
            *PhysicalAddress = oa_env.maps[i].pa;
            *CacheClass = oa_env.maps[i].cache_class;
            return STATUS_SUCCESS;
        }
    }
    return STATUS_NOT_FOUND;
}

static NTSTATUS AgxwFindAllocationShadowPhysicalLocked(PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
    PAGXW_ALLOCATION *Allocation, SIZE_T *PageIndex)
{
    (void)Adapter; (void)PhysicalAddress; (void)Allocation; (void)PageIndex;
    return STATUS_NOT_FOUND;
}

static void oa_add_page_map(HANDLE proc, HANDLE alloc, uint64_t va, uint64_t pa,
                            uint8_t perms, enum agxw_direct_cache_class cache_class,
                            BOOLEAN in_root, BOOLEAN in_binding)
{
    if (oa_env.map_count < OA_MAX_MAPS) {
        OA_MAP_ENTRY *e = &oa_env.maps[oa_env.map_count++];
        e->proc = proc;
        e->alloc = alloc;
        e->va = va;
        e->pa = pa;
        e->perms = perms;
        e->cache_class = cache_class;
        e->in_root = in_root;
        e->in_binding = in_binding;
    }
}
