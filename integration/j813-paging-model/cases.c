/* SPDX-License-Identifier: MIT
 *
 * The cases: sequences Windows' video memory manager (VidMm) can legally
 * issue, against the REAL paging code (copied into this translation unit
 * before this file). VidMm's own view of the aperture is kept here (win_*),
 * and the driver's ledger and PFN snapshot are compared with it.
 *
 * Output: one line per check, "PASS|FAIL <rule> <case>: <what>", rule A, B
 * or C of FAILURE-MODES.md; "NOTE ..." lines are recorded facts, not
 * verdicts; "PAGING-MODEL END" last.
 */

/* Rule B's purpose argument (ruling 7, 2026-11-21). Against a tree from
 * before it (run.py --tree), the same cases call the old forms, and what
 * needs a function that tree lacks reports FAIL. */
#ifdef AGXW_RESOLVE_TABLE
#define RULE_B_TREE 1
#define RESOLVE(ad, len, purpose, pa) \
    AgxwResolveGpuPhysicalAddressLocked(&A, (ad), (len), &proc, (purpose), (pa))
#define PREPARE_TABLE(tx, up, staged, n, inv) \
    AgxwPrepareTableEntries(&A, (tx), (up), FALSE, (staged), (n), (inv))
#else
#define RULE_B_TREE 0
#define AGXW_RESOLVE_LEAF 1u
#define AGXW_RESOLVE_TABLE 2u
#define AGXW_RULE_B_DETAIL_TABLE_ENTRY 25u
#define AGXW_RULE_B_DETAIL_ROOT_NO_TWIN 26u
#define AGXW_SET_ROOT_DETAIL_SUCCESS_EMPTY_TWIN 37u
#define AGXW_SET_ROOT_DETAIL_NO_TWIN_PROCESS_ERROR 38u
#define RESOLVE(ad, len, purpose, pa) \
    ((void)(purpose), AgxwResolveGpuPhysicalAddressLocked(&A, (ad), (len), &proc, (pa)))
#define PREPARE_TABLE(tx, up, staged, n, inv) \
    (*(inv) = 0u, AgxwPrepareTableEntries(&A, (tx), (up), FALSE, (staged), (n)))
#endif
/* The explicit root ownership record (the security review of c5fb2fd). */
#ifdef AGXW_RESOLVE_ROOT
#define RULE_B_OWNERSHIP 1
#define ROOT_OWNER_IS(sh, p) ((sh)->RootOwner == (HANDLE)(p))
#else
#define RULE_B_OWNERSHIP 0
#define ROOT_OWNER_IS(sh, p) 0
#endif

#define AP_PAGES ((SIZE_T)(AGXW_APERTURE_SEGMENT_SIZE / PAGE_SIZE))
#define SHADOWS 16u
#define DUMMY_PAGE 0x7f000000ll
#define RESERVE 8u                       /* the twin reserve: 4,096 in the kernel */
#define RESERVE_PA 0x50000000ll

static AGXW_ADAPTER A;
static AGXW_APERTURE_MAPPING ledger[AGXW_APERTURE_MAPPING_CAPACITY];
static PFN_NUMBER pfns[262144];
static AGXW_PAGE_TABLE_SHADOW shadows[SHADOWS];
static AGXW_PAGE_TABLE_TRANSACTION txstore;
static AGXW_DEVICE dev;
static AGXW_PROCESS proc;               /* process B where two take part */
static AGXW_PROCESS procA;              /* process A */
static uint8_t twin_mem[SHADOWS][16384] __attribute__((aligned(16384)));
static AGXW_PAGE_TABLE_TWIN_RECORD reserve[RESERVE];
static uint8_t reserve_mem[RESERVE][16384] __attribute__((aligned(16384)));
static uint8_t dma[4096] __attribute__((aligned(4096)));
static PFN_NUMBER win_pfn[262144];     /* VidMm's view: 0 = not mapped */
static uint64_t revoke_frames[262144];  /* the revoke's scratch (allocated at start in the kernel) */
static unsigned fails;
static const char *rule_now, *case_now;

_Static_assert(sizeof(pfns) / sizeof(pfns[0]) == AGXW_APERTURE_SEGMENT_SIZE / PAGE_SIZE, "aperture pages");

#define CHECK(cond, ...) do {                                                   \
        printf("%s %s %s: ", (cond) ? "PASS" : "FAIL", rule_now, case_now);     \
        printf(__VA_ARGS__);                                                    \
        printf("\n");                                                           \
        if (!(cond)) fails++;                                                   \
    } while (0)

static void adapter_reset(void)
{
    model_reset();
    memset(&A, 0, sizeof(A));
    memset(ledger, 0, sizeof(ledger));
    memset(shadows, 0, sizeof(shadows));
    memset(&txstore, 0, sizeof(txstore));
    memset(twin_mem, 0, sizeof(twin_mem));
    memset(win_pfn, 0, sizeof(win_pfn));
    for (SIZE_T i = 0; i < AP_PAGES; i++)
        pfns[i] = AGXW_APERTURE_INVALID_PFN;
    /* Old entries in every reserve record: a twin handed out empty must have
     * been zeroed (B12). */
    memset(reserve, 0, sizeof(reserve));
    memset(reserve_mem, 0xab, sizeof(reserve_mem));
    for (unsigned i = 0; i < RESERVE; i++) {
        reserve[i].CpuAddress = reserve_mem[i];
        reserve[i].PhysicalAddress.QuadPart = RESERVE_PA + (LONGLONG)i * 0x4000ll;
        reserve[i].State = AGXW_PAGE_TABLE_TWIN_FREE;
    }
    memset(&dev, 0, sizeof(dev));
    memset(&proc, 0, sizeof(proc));
    memset(&procA, 0, sizeof(procA));
    A.Started = TRUE;
    A.HardwarePrepared = TRUE;
    A.Uat = &A;
    A.ApertureSegmentSize = (SIZE_T)AGXW_APERTURE_SEGMENT_SIZE;
    A.AperturePageCount = AP_PAGES;
    A.AperturePagePfns = pfns;
    A.ApertureRevokeFrames = revoke_frames;
    A.ApertureMappings = ledger;
    A.ApertureMappingCapacity = AGXW_APERTURE_MAPPING_CAPACITY;
    A.PageTableShadows = shadows;
    A.PageTableShadowCapacity = SHADOWS;
    A.PageTableTransactionStorage = &txstore;
    A.PageTableTransactionStorageSize = sizeof(txstore);
    A.PageTableTwinReserveRecords = reserve;
    A.PageTableTwinReserveCapacity = RESERVE;
    dev.Magic = AGXW_DEVICE_MAGIC;
    dev.Adapter = &A;
    dev.KmdProcess = &proc;                      /* part 8: a device belongs to a process */
    proc.Magic = AGXW_PROCESS_MAGIC;
    proc.Adapter = &A;
    procA.Magic = AGXW_PROCESS_MAGIC;
    procA.Adapter = &A;
}

static void begin(const char *rule, const char *name)
{
    rule_now = rule;
    case_now = name;
    adapter_reset();
}

/* A page's PFN in VidMm's backing for allocation `alloc`: distinct per page. */
static PFN_NUMBER backing_pfn(uintptr_t alloc, SIZE_T page)
{
    return (PFN_NUMBER)(0x100000u + (alloc & 0xffffu) * 0x1000u + page);
}

static NTSTATUS paging(DXGKARG_BUILDPAGINGBUFFER *a)
{
    memset(dma, 0, sizeof(dma));
    a->pDmaBuffer = dma;
    a->DmaSize = sizeof(dma);
    a->hSystemContext = (HANDLE)0x5000;
    NTSTATUS s = AgxwBuildPagingBuffer((HANDLE)&A, a);
    if (model_lock_depth != 0) {
        printf("FAIL %s %s: the device lock is held after BuildPagingBuffer (%d)\n", rule_now, case_now,
               model_lock_depth);
        fails++;
        model_lock_depth = 0;
    }
    return s;
}

/* Windows' legal answers are exactly these two (Paging.c:4872-4880). */
static int legal_answer(NTSTATUS s)
{
    return s == STATUS_SUCCESS || s == STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
}

static PAGXW_PAGE_TABLE_SHADOW bind_twin(unsigned slot, SIZE_T first, PFN_NUMBER pfn0, NTSTATUS *map_status);

static NTSTATUS vidmm_map(HANDLE device, HANDLE alloc, SIZE_T off, SIZE_T pages, SIZE_T first_page,
                          const PFN_NUMBER *explicit_pfns)
{
    static MDL mdl;
    DXGKARG_BUILDPAGINGBUFFER a;
    NTSTATUS s;

    if (pages > MODEL_MDL_PAGES) return STATUS_INVALID_PARAMETER; /* the harness's own limit */
    memset(&mdl, 0, sizeof(mdl));
    mdl.StartVa = (PVOID)(uintptr_t)0x10000000u;
    mdl.ByteCount = (ULONG)(pages * PAGE_SIZE);
    for (SIZE_T i = 0; i < pages; i++)
        mdl.Pfn[i] = explicit_pfns ? explicit_pfns[i] : backing_pfn((uintptr_t)alloc, first_page + i);
    memset(&a, 0, sizeof(a));
    a.Operation = DXGK_OPERATION_MAP_APERTURE_SEGMENT;
    a.MapApertureSegment.hDevice = device;
    a.MapApertureSegment.hAllocation = alloc;
    a.MapApertureSegment.SegmentId = AGXW_SEGMENT_APERTURE;
    a.MapApertureSegment.OffsetInPages = off;
    a.MapApertureSegment.NumberOfPages = pages;
    a.MapApertureSegment.pMdl = &mdl;
    a.MapApertureSegment.MdlOffset = 0;
    s = paging(&a);
    if (NT_SUCCESS(s))
        for (SIZE_T i = 0; i < pages; i++)
            win_pfn[off + i] = mdl.Pfn[i];
    return s;
}

static NTSTATUS vidmm_unmap(HANDLE device, HANDLE alloc, SIZE_T off, SIZE_T pages)
{
    DXGKARG_BUILDPAGINGBUFFER a;
    NTSTATUS s;

    memset(&a, 0, sizeof(a));
    a.Operation = DXGK_OPERATION_UNMAP_APERTURE_SEGMENT;
    a.UnmapApertureSegment.hDevice = device;
    a.UnmapApertureSegment.hAllocation = alloc;
    a.UnmapApertureSegment.SegmentId = AGXW_SEGMENT_APERTURE;
    a.UnmapApertureSegment.OffsetInPages = off;
    a.UnmapApertureSegment.NumberOfPages = pages;
    a.UnmapApertureSegment.DummyPage.QuadPart = DUMMY_PAGE;
    s = paging(&a);
    if (NT_SUCCESS(s))
        for (SIZE_T i = 0; i < pages; i++)
            win_pfn[off + i] = 0;
    return s;
}

/* The driver's PFN snapshot equals VidMm's view, page for page. */
static int views_agree(SIZE_T *first_bad)
{
    for (SIZE_T p = 0; p < AP_PAGES; p++) {
        PFN_NUMBER want = win_pfn[p] ? win_pfn[p] : AGXW_APERTURE_INVALID_PFN;
        if (pfns[p] != want) { if (first_bad) *first_bad = p; return 0; }
    }
    return 1;
}

static uint64_t rng = 0x813u;
static uint64_t next(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

/* ---- rule C: no legal paging request is refused ------------------------ */

static void c_map_after_unmaps(void)
{
    /* Boot 166 (operation 5, 0xC0000184): maps into ranges earlier unmaps
     * turned into dummies, across their edges and into never-mapped pages. */
    HANDLE x = (HANDLE)0x1001, y = (HANDLE)0x1002, z = (HANDLE)0x1003, w = (HANDLE)0x1004;
    NTSTATUS s1, s2, s3, s4, s5, s6;
    SIZE_T bad = 0;

    begin("C", "c1_map_after_unmaps");
    model_add_allocation(x); model_add_allocation(y); model_add_allocation(z); model_add_allocation(w);
    s1 = vidmm_map(&dev, x, 0, 16, 0, NULL);
    s2 = vidmm_map(&dev, y, 16, 16, 0, NULL);
    s3 = vidmm_unmap(&dev, x, 0, 16);
    s4 = vidmm_map(&dev, z, 4, 8, 0, NULL);          /* inside the dummy */
    s5 = vidmm_unmap(&dev, y, 16, 16);
    s6 = vidmm_map(&dev, w, 12, 24, 0, NULL);        /* across a dummy edge, a live neighbour's end, into new pages */
    CHECK(s1 == 0 && s2 == 0 && s3 == 0 && s4 == 0 && s5 == 0,
          "map, map, unmap, map inside the dummy, unmap: all succeed (0x%08x 0x%08x 0x%08x 0x%08x 0x%08x)",
          s1, s2, s3, s4, s5);
    CHECK(s6 == STATUS_SUCCESS || NT_SUCCESS(s6),
          "a map that starts in a dummy and runs into never-mapped pages succeeds (0x%08x; detail %ld)",
          s6, (long)A.PagingFailureDetail);
    CHECK(views_agree(&bad), "the driver's PFN snapshot equals Windows' view (first difference at page %zu)", bad);
}

static void c_random_legal_walk(void)
{
    /* 3000 legal steps: maps only into pages no live mapping holds (VidMm
     * never maps over a live range), unmaps of live ranges, exact replays. */
    enum { STEPS = 3000, SPAN = 4096, ALLOCS = 48 };
    struct { SIZE_T off, pages; int live; } al[ALLOCS];
    unsigned refused = 0, replays = 0;
    NTSTATUS first = 0;
    SIZE_T bad = 0;
    int agree = 1;

    begin("C", "c2_random_legal_walk");
    memset(al, 0, sizeof(al));
    for (int i = 0; i < ALLOCS; i++) model_add_allocation((HANDLE)(uintptr_t)(0x2000 + i));
    for (int step = 0; step < STEPS; step++) {
        int i = (int)(next() % ALLOCS);
        HANDLE h = (HANDLE)(uintptr_t)(0x2000 + i);
        NTSTATUS s = 0;
        if (al[i].live && next() % 8 == 0) {
            s = vidmm_map(&dev, h, al[i].off, al[i].pages, 0, NULL);  /* exact replay */
            replays++;
        } else if (al[i].live) {
            s = vidmm_unmap(&dev, h, al[i].off, al[i].pages);
            if (NT_SUCCESS(s)) al[i].live = 0;
        } else {
            SIZE_T pages = 1 + next() % 64, off = next() % (SPAN - pages);
            int clash = 0;
            for (int j = 0; j < ALLOCS; j++)
                if (al[j].live && off < al[j].off + al[j].pages && al[j].off < off + pages) clash = 1;
            if (clash) continue;
            s = vidmm_map(&dev, h, off, pages, 0, NULL);
            if (NT_SUCCESS(s)) { al[i].off = off; al[i].pages = pages; al[i].live = 1; }
        }
        if (!legal_answer(s)) { if (!refused) first = s; refused++; }
        if (agree && !views_agree(&bad)) { agree = 0; printf("NOTE C c2_random_legal_walk: views differ at step %d page %zu\n", step, bad); }
    }
    CHECK(refused == 0, "3000 legal map/unmap/replay steps (%u replays): none refused (%u refused, first 0x%08x)",
          replays, refused, first);
    CHECK(agree, "the driver's PFN snapshot equals Windows' view after every step");
}

#ifndef AGXW_RULE_C_DETAIL_GPU_OFF_UNCONFIRMED
#define AGXW_RULE_C_DETAIL_GPU_OFF_UNCONFIRMED 32u
#endif

/* The journal entry of a GPU off not confirmed: the operation, the step (the
 * flags field of the where) and rule C's detail; the detail word is the last
 * values read. */
static int gpu_off_journalled(UINT operation, ULONG step, ULONG64 last)
{
    return model.journal >= 1u && (model.journal_where & 0xffu) == operation &&
           ((model.journal_where >> 10) & 0xfu) == step &&
           ((model.journal_where >> 14) & 0xffu) == AGXW_RULE_C_DETAIL_GPU_OFF_UNCONFIRMED &&
           model.journal_detail == last;
}

#if defined(HARNESS_PAGING_OWNER_WAIT_FN) && HARNESS_PAGING_OWNER_WAIT_FN
#define OWNER_WAIT_BOUND() AgxwPagingOwnerWait100nsLocked(&A)
#else
#define OWNER_WAIT_BOUND() UINT64_C(110000000)
#endif

static void c_map_owner_busy(void)
{
    HANDLE x = (HANDLE)0x1101;
    NTSTATUS s;
    ULONGLONG bound;

    begin("C", "c3_map_owner_busy");
    model_add_allocation(x);
    model_set_busy(x, TRUE);           /* our bookkeeping: GPU/CPU/display work holds it */
    bound = OWNER_WAIT_BOUND();
    s = vidmm_map(&dev, x, 0, 4, 0, NULL);
    CHECK(legal_answer(s), "a map of an allocation our bookkeeping calls busy is not refused (0x%08x, detail %ld)",
          s, (long)A.PagingFailureDetail);
    /* Ruling 2: the owner never clears. The bound is AgxwPagingOwnerWait100nsLocked
     * (31 s on AGX3 render, 11 s on legacy). */
    CHECK(model.time >= bound && model.time <= bound + 1000000ull && model.delay_with_lock == 0u &&
          A.PagingPoisoned == 1 && win_pfn[0] != 0 && model.gpu_off_calls == 1u && model.poisoned_at_off == 1 &&
          A.G17GpuOff == 1 && model.after_off == 0u,
          "it waits outside the lock for the bound (%llu ms), then no new GPU work, the GPU off confirmed, the "
          "adapter dead, and the map completes through its normal path (poisoned %ld, offs %u, mapped %d)",
          (unsigned long long)(model.time / 10000u), (long)A.PagingPoisoned, model.gpu_off_calls, win_pfn[0] != 0);

    /* C60, C61: the GPU off not confirmed for the busy owner. */
    begin("C", "c3c_map_owner_gpu_off_unconfirmed");
    model_add_allocation(x);
    model_set_busy(x, TRUE);
    model.gpu_off_fail_step = 2u;
    model.gpu_off_last = UINT64_C(0x0010002100100021);
    s = vidmm_map(&dev, x, 0, 4, 0, NULL);
    CHECK(!NT_SUCCESS(s) && win_pfn[0] == 0 && A.G17GpuOff == 0 && model.gpu_off_calls == 1u &&
          gpu_off_journalled(DXGK_OPERATION_MAP_APERTURE_SEGMENT, 2u, model.gpu_off_last),
          "a busy owner whose GPU off is not confirmed: the map is not applied and fails, journalled with the "
          "step and the last values (0x%08x, mapped %d, where 0x%lx detail 0x%llx)", s, win_pfn[0] != 0,
          (unsigned long)model.journal_where, (unsigned long long)model.journal_detail);

    begin("C", "c3b_map_owner_clears");
    model_add_allocation(x);
    model_set_busy(x, TRUE);
    model.busy_clear_after = 3u;                 /* the GPU job retires after three waits */
    s = vidmm_map(&dev, x, 0, 4, 0, NULL);
    CHECK(s == STATUS_SUCCESS && model.delays == 3u && model.delay_with_lock == 0u && A.PagingPoisoned == 0,
          "a busy owner that clears within the bound: the map completes after the wait and the adapter keeps "
          "working (0x%08x, %u waits, poisoned %ld)", s, model.delays, (long)A.PagingPoisoned);
}

static void c_replay_owner_busy(void)
{
    HANDLE x = (HANDLE)0x1102;
    NTSTATUS s1, s2;

    begin("C", "c4_replay_owner_busy");
    model_add_allocation(x);
    s1 = vidmm_map(&dev, x, 32, 8, 0, NULL);
    model_set_busy(x, TRUE);
    s2 = vidmm_map(&dev, x, 32, 8, 0, NULL);  /* VidMm rebuilding a paging buffer */
    CHECK(s1 == 0 && legal_answer(s2), "an exact replay of a live map whose owner is busy is not refused "
          "(0x%08x then 0x%08x, detail %ld)", s1, s2, (long)A.PagingFailureDetail);
}

static int ledger_dense(void)
{
    for (ULONG i = 0; i < A.ApertureMappingCapacity; i++)
        if ((i < A.ApertureMappingCount) != (ledger[i].InUse != 0)) return 0;
    return 1;
}

static void c_ledger_cannot_fill(void)
{
    /* A fragmented aperture: 8,192 one-page mappings with a free page between
     * them, twice the old 4,096-entry ledger, then every one unmapped (each
     * becomes a one-page dummy). The ledger holds one entry per aperture page
     * and its entries are disjoint, non-empty page intervals, so it cannot
     * fill; it stays dense, and no walk is longer than the entries in use + 2. */
    enum { N = 8192 };
    NTSTATUS s = 0;
    ULONG mapped = 0, unmapped = 0;
    int dense = 1;

    begin("C", "c5_ledger_cannot_fill");
    for (ULONG i = 0; i < N; i++) {
        HANDLE h = (HANDLE)(uintptr_t)(0x100000u + i);
        model_add_allocation(h);
        s = vidmm_map(&dev, h, (SIZE_T)i * 2u, 1, 0, NULL);
        if (!legal_answer(s)) break;
        mapped++;
        if ((i & 1023u) == 0u && !ledger_dense()) dense = 0;
    }
    for (ULONG i = 0; i < mapped; i++) {
        HANDLE h = (HANDLE)(uintptr_t)(0x100000u + i);
        s = vidmm_unmap(&dev, h, (SIZE_T)i * 2u, 1);
        if (!legal_answer(s)) break;
        unmapped++;
        if ((i & 1023u) == 0u && !ledger_dense()) dense = 0;
    }
    CHECK(mapped == N && unmapped == N,
          "twice the old ledger's entries in live mappings, then as many dummies, are never refused "
          "(%u mapped, %u unmapped of %u; 0x%08x, detail %ld)", mapped, unmapped, (unsigned)N, s,
          (long)A.PagingFailureDetail);
    CHECK(A.ApertureMappingCapacity == AP_PAGES && dense && ledger_dense() && A.ApertureMappingCount == N &&
          A.ApertureLedgerLongestWalk <= (LONG)A.ApertureMappingCount + 2,
          "the ledger has one entry per aperture page, stays dense, and its longest walk is the entries in use "
          "plus 2 (capacity %u, %u entries, longest walk %ld)", (unsigned)A.ApertureMappingCapacity,
          (unsigned)A.ApertureMappingCount, (long)A.ApertureLedgerLongestWalk);
}

static void c_unmap_owner_busy(void)
{
    HANDLE x = (HANDLE)0x1201;
    NTSTATUS s1, s2;

    begin("C", "c6_unmap_owner_busy");
    model_add_allocation(x);
    s1 = vidmm_map(&dev, x, 64, 16, 0, NULL);
    model_set_busy(x, TRUE);
    s2 = vidmm_unmap(&dev, x, 64, 16);
    CHECK(s1 == 0 && legal_answer(s2), "an unmap of a live range whose owner is busy is not refused "
          "(0x%08x, detail %ld)", s2, (long)A.PagingFailureDetail);

    begin("C", "c6b_unmap_owner_never_clears");
    A.ProcessList = &proc;
    model_add_allocation(x);
    {
        NTSTATUS sm;
        PAGXW_PAGE_TABLE_SHADOW t = bind_twin(4, 16384, 0x700000u, &sm);
        uint64_t leaf = ((uint64_t)backing_pfn((uintptr_t)x, 0) << PAGE_SHIFT) | 0x3u;
        ULONGLONG bound = OWNER_WAIT_BOUND();

        s1 = vidmm_map(&dev, x, 64, 16, 0, NULL);
        memcpy(t->HardwareCpuAddress, &leaf, sizeof(leaf));
        model_set_busy(x, TRUE);                 /* a quarantined primary: never clears */
        s2 = vidmm_unmap(&dev, x, 64, 16);
        memcpy(&leaf, t->HardwareCpuAddress, sizeof(leaf));
        CHECK(sm == 0 && s1 == 0 && s2 == STATUS_SUCCESS && leaf == 0u && A.PagingPoisoned == 1 &&
              model.time >= bound && model.time <= bound + 1000000ull && model.delay_with_lock == 0u &&
              win_pfn[64] == 0 && model.gpu_off_calls == 1u && A.G17GpuOff == 1 && model.after_off == 0u,
              "an owner that never clears: after the bound (%llu ms) no new GPU work, the GPU off confirmed, and "
              "the unmap completes through its normal path, its leaves revoked, nothing reaching the GPU layer "
              "after the off (0x%08x, leaf 0x%llx, poisoned %ld, offs %u, accesses after %u)",
              (unsigned long long)(model.time / 10000u), s2, (unsigned long long)leaf, (long)A.PagingPoisoned,
              model.gpu_off_calls, model.after_off);
    }
}

static void c_unmap_cpu_writer(void)
{
    HANDLE x = (HANDLE)0x1204;
    NTSTATUS s1, s2;
    int i;

    begin("C", "c6c_unmap_cpu_writer_drops_out");
    model_add_allocation(x);
    s1 = vidmm_map(&dev, x, 192, 16, 0, NULL);
    i = model_allocation_index(x);
    model.cpu_user[i] = TRUE;                    /* our CPU writer of x's pages, mid-write */
    model.cpu_honours[i] = TRUE;
    s2 = vidmm_unmap(&dev, x, 192, 16);
    model.unmap_returned = TRUE;
    for (int step = 0; step < 4; step++) model_cpu_writer_step();   /* it would carry on */
    CHECK(s1 == 0 && s2 == STATUS_SUCCESS && !model.cpu_user[i] && model.cpu_writes_after_return == 0u &&
          A.PagingPoisoned == 0 && model.delay_with_lock == 0u,
          "a kernel CPU writer active across an unmap drops out at the revoked mark, the unmap completes, and "
          "nothing writes the pages after it returns (0x%08x, writer %s, %u writes after, poisoned %ld)", s2,
          model.cpu_user[i] ? "still active" : "gone", model.cpu_writes_after_return, (long)A.PagingPoisoned);

    begin("C", "c6d_unmap_cpu_writer_ignores_mark");
    model_add_allocation(x);
    s1 = vidmm_map(&dev, x, 192, 16, 0, NULL);
    i = model_allocation_index(x);
    model.cpu_user[i] = TRUE;
    model.cpu_honours[i] = FALSE;                /* a writer that ignores the mark: a bug */
    s2 = vidmm_unmap(&dev, x, 192, 16);
    CHECK(s1 == 0 && !NT_SUCCESS(s2) && A.PagingFailureDetail == 217 && win_pfn[192] != 0,
          "a CPU writer that ignores the mark: when the bound runs out the unmap fails (a system stop, fatal by "
          "design) naming the holder, and the pages are not given back (0x%08x, detail %ld, still mapped %d)",
          s2, (long)A.PagingFailureDetail, win_pfn[192] != 0);

    /* C38: our CPU user is waited for one poll (our own critical sections),
     * not the GPU's 11 s, with the GPU owner idle and with it busy. */
    for (int gpu = 0; gpu < 2; gpu++) {
        begin("C", "c6e_unmap_cpu_user_bound");
        model_add_allocation(x);
        s1 = vidmm_map(&dev, x, 192, 16, 0, NULL);
        i = model_allocation_index(x);
        model.cpu_user[i] = TRUE;
        model.cpu_honours[i] = FALSE;            /* a writer that ignores the mark */
        model.busy[i] = gpu ? TRUE : FALSE;      /* and the GPU, busy or not */
        s2 = vidmm_unmap(&dev, x, 192, 16);
        CHECK(s1 == 0 && !NT_SUCCESS(s2) && A.PagingFailureDetail == 217 && model.time <= 20u * 10000u &&
              A.PagingPoisoned == 0,
              "a CPU user still flagged after one poll ends the wait at once (detail 217), the GPU %s: our own "
              "critical sections bound it, not the GPU's 11 s (0x%08x, detail %ld, waited %llu ms)",
              gpu ? "busy" : "idle", s2, (long)A.PagingFailureDetail, (unsigned long long)(model.time / 10000u));
    }
}

/* The display's release of its references to [first, first + pages) (the
 * flip worker's eviction ends them): what the model's worker does. */
static void display_release(SIZE_T first, SIZE_T pages)
{
    for (ULONG i = 0; i < A.ApertureMappingCapacity; i++)
        if (ledger[i].InUse && !ledger[i].Dummy && ledger[i].OffsetInPages < first + pages &&
            first < ledger[i].OffsetInPages + ledger[i].NumberOfPages)
            ledger[i].DisplayReferenceCount = 0;
}

/* A mapped range the display holds: a scan-out reference on its ledger entry
 * and its pages in the display's DART. */
static NTSTATUS display_holds(HANDLE x, SIZE_T off, SIZE_T pages)
{
    NTSTATUS s;

    model_add_allocation(x);
    s = vidmm_map(&dev, x, off, pages, 0, NULL);
    for (ULONG i = 0; i < A.ApertureMappingCapacity; i++)
        if (ledger[i].InUse && !ledger[i].Dummy && ledger[i].Allocation == x)
            ledger[i].DisplayReferenceCount = 1;
    for (SIZE_T p = off; p < off + pages; p++)
        model.dart[p] = TRUE;
    model.display_release = display_release;
    return s;
}

static void display_unmap_case(const char *name, HANDLE x, SIZE_T off, unsigned ack_after, BOOLEAN copy,
                               BOOLEAN worker_never);

static void c_display_removal_faults(void)
{
    HANDLE x = (HANDLE)0x1209, y = (HANDLE)0x120a;
    NTSTATUS s1, s2;
    unsigned released;

    begin("C", "c7g_display_unmap_scanout_fails");
    s1 = display_holds(x, 352, 16);
    model.ack_after = 2u;
    model.unmap_scanout_fails = TRUE;
    s2 = vidmm_unmap(&dev, x, 352, 16);
    released = 1u;
    for (ULONG i = 0; i < A.ApertureMappingCapacity; i++)
        if (ledger[i].InUse && !ledger[i].Dummy && ledger[i].Allocation == x && ledger[i].DisplayReferenceCount != 0)
            released = 0u;
    CHECK(s1 == 0 && !NT_SUCCESS(s2) && released == 0u && model_dart_names(352, 16) && win_pfn[352] != 0,
          "UnmapScanout fails: nothing is released, the DART still names the range, and the unmap fails (a system "
          "stop) instead of completing (0x%08x, detail %ld)", s2, (long)A.PagingFailureDetail);

    begin("C", "c7h_display_pending_present");
    s1 = display_holds(y, 384, 16);
    model.ack_after = 2u;
    model.pending_present_steps = 30u;           /* a pending present names the surface for 30 passes */
    s2 = vidmm_unmap(&dev, y, 384, 16);
    CHECK(s1 == 0 && s2 == STATUS_SUCCESS && !model_dart_names(384, 16) && model.released_with_pending == 0u &&
          model.pending_present_steps == 0u,
          "a pending present names the surface: it is removed only after the present drains, then the unmap "
          "completes (0x%08x, %u releases while pending)", s2, model.released_with_pending);
}

static void display_unmap_case(const char *name, HANDLE x, SIZE_T off, unsigned ack_after, BOOLEAN copy,
                               BOOLEAN worker_never)
{
    NTSTATUS s1, s2;
    uint64_t generation = 0u;
    int stale = 0;

    begin("C", name);
    s1 = display_holds(x, off, 16);
    for (ULONG i = 0; i < A.ApertureMappingCapacity; i++)
        if (ledger[i].InUse && !ledger[i].Dummy && ledger[i].Allocation == x)
            generation = ledger[i].Generation;
    model.ack_after = ack_after;
    model.worker_never = worker_never;
    model.copy_active = copy;
    model.copy_honours = TRUE;
    s2 = vidmm_unmap(&dev, x, off, 16);
    model.unmap_returned = TRUE;
    for (int step = 0; step < 4; step++) model_display_step();   /* the display carries on */
    for (ULONG i = 0; i < A.ApertureMappingCapacity; i++)
        if (ledger[i].InUse && generation != 0u && ledger[i].Generation == generation)
            stale = 1;
    if (worker_never) {
        CHECK(s1 == 0 && !NT_SUCCESS(s2) && A.PagingFailureDetail == 212 && win_pfn[off] != 0,
              "our flip worker never removes the translation: the unmap fails (a system stop, fatal by design) "
              "naming the holder, and the pages are not given back (0x%08x, detail %ld)", s2,
              (long)A.PagingFailureDetail);
        return;
    }
    CHECK(s1 == 0 && s2 == STATUS_SUCCESS && !model_dart_names(off, 16) && model.display_reads_after_return == 0u &&
          !stale && win_pfn[off] == 0 && model.delay_with_lock == 0u,
          "after the unmap returns no display translation names the range and nothing of the display reads it "
          "(0x%08x, DART %s, %u reads after)", s2, model_dart_names(off, 16) ? "still names it" : "clean",
          model.display_reads_after_return);
    CHECK(model.display_lost == (ack_after == 0u || ack_after > 42u) && model.revoke_active == FALSE,
          "the display path is marked lost exactly when the switch was not acknowledged within the frame "
          "(lost %d, ack after %u waits)", model.display_lost, ack_after);
}

static void c_unmap_display_holding(void)
{
    display_unmap_case("c7_unmap_display_holding", (HANDLE)0x1202, 128, 2u, FALSE, FALSE);
    display_unmap_case("c7c_display_ack_late", (HANDLE)0x1205, 224, 100u, FALSE, FALSE);
    display_unmap_case("c7d_display_ack_never", (HANDLE)0x1206, 256, 0u, FALSE, FALSE);
    display_unmap_case("c7e_display_copy_in_flight", (HANDLE)0x1207, 288, 2u, TRUE, FALSE);
    display_unmap_case("c7f_display_worker_never_runs", (HANDLE)0x1208, 320, 2u, FALSE, TRUE);
}

static void c7b_clear_display_hold(void)
{
    if (model.delays >= 5u)
        for (ULONG i = 0; i < A.ApertureMappingCapacity; i++)
            ledger[i].DisplayReferenceCount = 0;    /* the flip worker evicted the surface */
}

static void c_unmap_display_hold_clears(void)
{
    HANDLE x = (HANDLE)0x1203;
    NTSTATUS s1, s2;

    begin("C", "c7b_unmap_display_hold_clears");
    model_add_allocation(x);
    s1 = vidmm_map(&dev, x, 160, 16, 0, NULL);
    for (ULONG i = 0; i < A.ApertureMappingCapacity; i++)
        if (ledger[i].InUse && !ledger[i].Dummy && ledger[i].Allocation == x)
            ledger[i].DisplayReferenceCount = 1;    /* a hold with no DART entry: a copy finishing */
    model.on_delay = c7b_clear_display_hold;
    model.worker_never = TRUE;                      /* released on its own, not by the removal */
    s2 = vidmm_unmap(&dev, x, 160, 16);
    CHECK(s1 == 0 && s2 == STATUS_SUCCESS && model.delays == 5u && !model.display_lost &&
          model.delay_with_lock == 0u,
          "a display hold released within the wait: the unmap completes, the display not lost "
          "(0x%08x, %u waits)", s2, model.delays);
}

/* A table twin bound to the allocationless (system page-table) mapping at
 * aperture pages [first, first + 4). */
static PAGXW_PAGE_TABLE_SHADOW bind_twin(unsigned slot, SIZE_T first, PFN_NUMBER pfn0, NTSTATUS *map_status)
{
    PFN_NUMBER table[4] = {pfn0, pfn0 + 1, pfn0 + 2, pfn0 + 3};
    PAGXW_PAGE_TABLE_SHADOW sh = &shadows[slot];

    sh->InUse = TRUE;
    sh->CanonicalPhysicalAddress = (uint64_t)pfn0 << PAGE_SHIFT;
    sh->HardwareCpuAddress = twin_mem[slot];
    sh->HardwarePhysicalAddress.QuadPart = 0x40000000ll + (LONGLONG)slot * 0x4000ll;
    sh->OwnerProcess = &proc;
    A.PageTableShadowCount++;
    *map_status = vidmm_map(NULL, NULL, first, 4, 0, table);
    return sh;
}

static void c_unmap_cuts_table_page(void)
{
    NTSTATUS sm, su;
    PAGXW_PAGE_TABLE_SHADOW sh;

    begin("C", "c8_unmap_cuts_table_page");
    sh = bind_twin(0, 512, 0x200000u, &sm);
    {
        BOOLEAN bound_before = sh->BackingBound;   /* read before the unmap, which may detach it */
        su = vidmm_unmap(NULL, NULL, 514, 4);   /* half of the table page, and two pages beyond */
        CHECK(sm == 0 && bound_before, "setup: the table page is mapped and its twin bound (0x%08x)", sm);
    }
    CHECK(legal_answer(su), "an unmap that cuts a 16 KiB table page is not refused (0x%08x, detail %ld)",
          su, (long)A.PagingFailureDetail);
    {
        D3DGPU_PHYSICAL_ADDRESS ad;
        uint64_t pa = 0;
        BOOLEAN ok;
        PFN_NUMBER fresh[4] = {0x210000u, 0x210001u, 0x210002u, 0x210003u};
        NTSTATUS sr;

        memset(&ad, 0, sizeof(ad));
        ad.SegmentId = AGXW_SEGMENT_APERTURE;
        ad.SegmentOffset = (UINT64)512 * PAGE_SIZE;
        ok = RESOLVE(&ad, (SIZE_T)AGXW_PAGE_SIZE, AGXW_RESOLVE_TABLE, &pa);
        sr = vidmm_map(NULL, NULL, 514, 4, 0, fresh);     /* new pages where the cut ones were */
        CHECK(su == STATUS_SUCCESS && sh->InUse && !sh->BackingBound && sh->LastBackingAperturePage == 512u &&
              !ok && sr == 0 && !sh->BackingBound,
              "the cut twin is detached as a contained one is: still ours (in use), unbound, its last binding kept; "
              "a TABLE resolve of its offset gets no address; new pages mapped at the cut offsets do not rebind it "
              "(in use %u, bound %u, last %zu, resolve %u)", sh->InUse, sh->BackingBound,
              (size_t)sh->LastBackingAperturePage, ok);
    }
}

static void c_operations_recorded(void)
{
    /* What the dispatcher answers to every operation code (NOTE lines). Which
     * of them Windows may send to this driver depends on its caps: the
     * refusal list (drivers/AppleAgxWddm/REFUSALS-FATAL.md) settles that. */
    static const int ops[] = {0, 1, 2, 3, 4, 7, 8, 9, 10, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22};
    begin("C", "c9_operation_codes");
    for (unsigned i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        DXGKARG_BUILDPAGINGBUFFER a;
        NTSTATUS s;
        memset(&a, 0, sizeof(a));
        a.Operation = (DXGK_BUILDPAGINGBUFFER_OPERATION)ops[i];
        model.paging_process = &proc;
        s = paging(&a);
        printf("NOTE C c9_operation_codes: operation %2d answers 0x%08x%s\n", ops[i], s,
               legal_answer(s) ? "" : " (Windows bugchecks on this answer)");
    }
}

/* ---- rule B: no resolver path hands the GPU a raw page as a table page -- */

static void b_resolver(void)
{
    D3DGPU_PHYSICAL_ADDRESS ad;
    uint64_t pa = 0;
    BOOLEAN ok;
    NTSTATUS sm, su;
    PAGXW_PAGE_TABLE_SHADOW sh;

    begin("B", "b1_system_table_without_twin");
    memset(&ad, 0, sizeof(ad));
    ad.SegmentId = 0;
    ad.SegmentOffset = 0x30000000ull;     /* a table page VidMm placed in system memory, no twin made */
    ok = RESOLVE(&ad, (SIZE_T)AGXW_PAGE_SIZE, AGXW_RESOLVE_TABLE, &pa);
    CHECK(!ok || pa != ad.SegmentOffset,
          "a 16 KiB system-segment table page with no twin is refused, not returned raw (ok=%u pa=0x%llx)",
          ok, (unsigned long long)pa);

    begin("B", "b2_aperture_table_bound_twin");
    sh = bind_twin(1, 1024, 0x300000u, &sm);
    memset(&ad, 0, sizeof(ad));
    ad.SegmentId = AGXW_SEGMENT_APERTURE;
    ad.SegmentOffset = (UINT64)1024 * PAGE_SIZE;
    ok = RESOLVE(&ad, (SIZE_T)AGXW_PAGE_SIZE, AGXW_RESOLVE_TABLE, &pa);
    CHECK(sm == 0 && ok && pa == (uint64_t)sh->HardwarePhysicalAddress.QuadPart,
          "a mapped table page with a bound twin resolves to the twin (ok=%u pa=0x%llx)",
          ok, (unsigned long long)pa);

    begin("B", "b3_aperture_table_no_twin");
    {
        PFN_NUMBER table[4] = {0x400000u, 0x400001u, 0x400002u, 0x400003u};   /* contiguous */
        sm = vidmm_map(NULL, NULL, 2048, 4, 0, table);
        memset(&ad, 0, sizeof(ad));
        ad.SegmentId = AGXW_SEGMENT_APERTURE;
        ad.SegmentOffset = (UINT64)2048 * PAGE_SIZE;
        ok = RESOLVE(&ad, (SIZE_T)AGXW_PAGE_SIZE, AGXW_RESOLVE_TABLE, &pa);
        CHECK(sm == 0 && (!ok || pa != ((uint64_t)table[0] << PAGE_SHIFT)),
              "a mapped table page with no twin is refused, not returned raw (ok=%u pa=0x%llx, journalled %u)",
              ok, (unsigned long long)pa, model.raw_table_journal);
    }

    begin("B", "b4_dummy_as_table");
    sh = bind_twin(2, 4096, 0x500000u, &sm);
    su = vidmm_unmap(NULL, NULL, 4096, 4);
    memset(&ad, 0, sizeof(ad));
    ad.SegmentId = AGXW_SEGMENT_APERTURE;
    ad.SegmentOffset = (UINT64)4096 * PAGE_SIZE;
    ok = RESOLVE(&ad, (SIZE_T)AGXW_PAGE_SIZE, AGXW_RESOLVE_TABLE, &pa);
    CHECK(sm == 0 && su == 0 && !ok, "after the unmap, the dummy page is not handed out as a 16 KiB table (ok=%u)", ok);
}

/* ---- rule B, ruling 7: purposes, table entries, the two root callers ---- */

static void reserve_exhaust(void)
{
    for (unsigned i = 0; i < RESERVE; i++)
        reserve[i].State = AGXW_PAGE_TABLE_TWIN_LIVE;   /* every record in use elsewhere */
}

/* The reserve twin at hardware address pa, or -1. */
static int reserve_index(uint64_t pa)
{
    if (pa < (uint64_t)RESERVE_PA || (pa - (uint64_t)RESERVE_PA) % 0x4000u != 0u ||
        (pa - (uint64_t)RESERVE_PA) / 0x4000u >= RESERVE)
        return -1;
    return (int)((pa - (uint64_t)RESERVE_PA) / 0x4000u);
}

static int reserve_twin_zero(uint64_t pa)
{
    int i = reserve_index(pa);
    if (i < 0) return 0;
    for (unsigned b = 0; b < sizeof(reserve_mem[0]); b++)
        if (reserve_mem[i][b] != 0u) return 0;
    return 1;
}

static PAGXW_PAGE_TABLE_SHADOW shadow_by_hardware(uint64_t pa)
{
    for (unsigned i = 0; i < SHADOWS; i++)
        if (shadows[i].InUse && (uint64_t)shadows[i].HardwarePhysicalAddress.QuadPart == pa)
            return &shadows[i];
    return NULL;
}

/* The process mark (AgxwProcessNoteDroppedUpdateLocked): its count and first detail. */
static LONG process_marks_of(PAGXW_PROCESS p, ULONG *first_detail)
{
    LONG count = 0;
    uint64_t va = 0;
    ULONG detail = 0, operation = 0, level = 0, flags = 0;
    (void)AgxwProcessDroppedUpdatesLocked(&A, p, &count, &va, &detail, &operation, &level, &flags);
    if (first_detail) *first_detail = detail;
    return count;
}

static LONG process_marks(ULONG *first_detail) { return process_marks_of(&proc, first_detail); }

/* A DXGK_PTE naming a table page: segment 0 by physical address, or the aperture by offset. */
static DXGK_PTE table_pte(UINT segment, uint64_t address)
{
    DXGK_PTE p;
    memset(&p, 0, sizeof(p));
    p.Valid = 1;
    p.Segment = segment;
    p.PageAddress = address >> PAGE_SHIFT;
    return p;
}

static int table_entry_names(uint64_t entry, uint64_t pa)
{
    return (entry & 1u) != 0u && (entry & UINT64_C(0x0000ffffffffc000)) == pa;
}

static void b_purpose_and_entries(void)
{
    D3DGPU_PHYSICAL_ADDRESS ad;
    uint64_t pa = 0, pa_seg0 = 0, pa_bound = 0, pa_free = 0;
    BOOLEAN ok, ok_seg0, ok_bound, ok_free, ok_none, ok_4k;
    NTSTATUS sm, sn;
    PAGXW_PAGE_TABLE_SHADOW sh;
    unsigned journal;

    begin("B", "b5_leaf_16k_never_twin");
    sh = bind_twin(6, 40000, 0xa00000u, &sm);
    {
        PFN_NUMBER table[4] = {0xb00000u, 0xb00001u, 0xb00002u, 0xb00003u};   /* contiguous, no twin */
        sn = vidmm_map(NULL, NULL, 44000, 4, 0, table);
    }
    journal = model.raw_table_journal;
    memset(&ad, 0, sizeof(ad));
    ad.SegmentId = 0;
    ad.SegmentOffset = sh->CanonicalPhysicalAddress;
    ok_seg0 = RESOLVE(&ad, (SIZE_T)AGXW_PAGE_SIZE, AGXW_RESOLVE_LEAF, &pa_seg0);
    ad.SegmentId = AGXW_SEGMENT_APERTURE;
    ad.SegmentOffset = (UINT64)40000 * PAGE_SIZE;
    ok_bound = RESOLVE(&ad, (SIZE_T)AGXW_PAGE_SIZE, AGXW_RESOLVE_LEAF, &pa_bound);
    ad.SegmentOffset = (UINT64)44000 * PAGE_SIZE;
    ok_free = RESOLVE(&ad, (SIZE_T)AGXW_PAGE_SIZE, AGXW_RESOLVE_LEAF, &pa_free);
    CHECK(sm == 0 && sn == 0 && ok_seg0 && pa_seg0 == sh->CanonicalPhysicalAddress,
          "a 16 KiB system-segment LEAF on a twin's canonical page is that page, never the twin "
          "(ok=%u pa=0x%llx, twin 0x%llx)", ok_seg0, (unsigned long long)pa_seg0,
          (unsigned long long)sh->HardwarePhysicalAddress.QuadPart);
    CHECK(ok_bound && pa_bound == ((uint64_t)0xa00000u << PAGE_SHIFT),
          "a 16 KiB aperture LEAF over a table page with a bound twin is its own pages, never the twin "
          "(ok=%u pa=0x%llx)", ok_bound, (unsigned long long)pa_bound);
    CHECK(ok_free && pa_free == ((uint64_t)0xb00000u << PAGE_SHIFT) && model.raw_table_journal == journal,
          "a 16 KiB aperture LEAF is never journalled as a raw table page (ok=%u, journal %u -> %u)",
          ok_free, journal, model.raw_table_journal);
    ad.SegmentId = 0;
    ad.SegmentOffset = sh->CanonicalPhysicalAddress;
    ok_none = RESOLVE(&ad, (SIZE_T)AGXW_PAGE_SIZE, 0u, &pa);
    ok_4k = RESOLVE(&ad, (SIZE_T)PAGE_SIZE, AGXW_RESOLVE_TABLE, &pa);
    CHECK(!ok_none && !ok_4k, "a request with no stated purpose, or a TABLE request at 4 KiB, gets no address "
          "(ok=%u ok=%u)", ok_none, ok_4k);

    begin("B", "b6_table_entry_written_invalid");
    A.ProcessList = &proc;
    proc.NumPasid = 1u;
    {
        PAGXW_PAGE_TABLE_TRANSACTION tx = NULL;
        DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE up;
        DXGK_PTE ptes[3];
        uint64_t staged[3] = {~0ull, ~0ull, ~0ull};
        uint32_t invalidated = 99u;
        NTSTATUS st, sb, sm2;
        ULONG detail = 0;
        LONG marks;

        sh = bind_twin(7, 48000, 0xc00000u, &sm);
        /* Boot 2 (C2 round 3, rule A): the bound twin is B's leaf, as its own
         * UPDATE records it (a level-1 entry names a level-0 table). */
        sh->TableLevel = 0u;
        sh->TableUnit = 1u;
        {
            PFN_NUMBER table[4] = {0xd00000u, 0xd00001u, 0xd00002u, 0xd00003u};   /* contiguous, no twin */
            sm2 = vidmm_map(NULL, NULL, 52000, 4, 0, table);
        }
        ptes[0] = table_pte(AGXW_SEGMENT_APERTURE, (uint64_t)48000 * PAGE_SIZE);   /* bound twin */
        ptes[1] = table_pte(AGXW_SEGMENT_APERTURE, (uint64_t)52000 * PAGE_SIZE);   /* no twin: b3's shape */
        ptes[2] = table_pte(0, 0x32000000ull);   /* a child not yet seen: a fresh twin from the reserve */
        memset(&up, 0, sizeof(up));
        up.PageTableLevel = 1u;
        up.hProcess = &proc;
        up.FirstPteVirtualAddress = 0x40000000ull;
        up.pPageTableEntries = ptes;
        sb = AgxwPageTableTransactionBeginLocked(&A, &tx);
        st = sb == 0 ? PREPARE_TABLE(tx, &up, staged, 3u, &invalidated) : sb;
        if (NT_SUCCESS(st)) AgxwPageTableTransactionCommitLocked(tx);
        else if (tx != NULL) AgxwPageTableTransactionAbortLocked(tx);
        CHECK(sm == 0 && sm2 == 0 && st == STATUS_SUCCESS,
              "a directory update with one entry whose table page has no twin succeeds (0x%08x)", st);
        CHECK(st == STATUS_SUCCESS && staged[1] == 0u && invalidated == 1u,
              "that entry is written invalid and counted once (entry 0x%llx, %u counted)",
              (unsigned long long)staged[1], invalidated);
        CHECK(st == STATUS_SUCCESS && table_entry_names(staged[0], (uint64_t)sh->HardwarePhysicalAddress.QuadPart) &&
              reserve_index(staged[2] & UINT64_C(0x0000ffffffffc000)) >= 0,
              "the other entries are as asked: the bound twin, and a fresh twin for the new child "
              "(0x%llx 0x%llx)", (unsigned long long)staged[0], (unsigned long long)staged[2]);
#if RULE_B_TREE
        AgxwNoteTableEntriesInvalidatedLocked(&A, &up, 0u, invalidated);
#endif
        marks = process_marks(&detail);
        CHECK(RULE_B_TREE && A.PagingDroppedUpdates == 1 && model.drop_journal == 1u &&
              ((model.drop_where >> 14) & 0xffu) == AGXW_RULE_B_DETAIL_TABLE_ENTRY &&
              ((model.drop_detail >> 42) & 0x3fffu) == 1u &&
              marks == 1 && detail == AGXW_RULE_B_DETAIL_TABLE_ENTRY,
              "after the commit it is counted (%ld), journalled (%u, detail %lu) and the process marked "
              "(%ld, detail %lu)%s", (long)A.PagingDroppedUpdates, model.drop_journal,
              (unsigned long)((model.drop_where >> 14) & 0xffu), (long)marks, (unsigned long)detail,
              RULE_B_TREE ? "" : "; this tree has no after-commit note");

        /* B5 through the child path: the reserve is exhausted. */
        reserve_exhaust();
        ptes[0] = table_pte(0, 0x33000000ull);
        staged[0] = ~0ull;
        invalidated = 99u;
        tx = NULL;
        sb = AgxwPageTableTransactionBeginLocked(&A, &tx);
        st = sb == 0 ? PREPARE_TABLE(tx, &up, staged, 1u, &invalidated) : sb;
        if (NT_SUCCESS(st)) AgxwPageTableTransactionCommitLocked(tx);
        else if (tx != NULL) AgxwPageTableTransactionAbortLocked(tx);
        CHECK(st == STATUS_SUCCESS && staged[0] == 0u && invalidated == 1u,
              "with the reserve exhausted, a new child's entry is written invalid and the update succeeds "
              "(0x%08x, entry 0x%llx, %u counted)", st, (unsigned long long)staged[0], invalidated);
    }
}

/* The world SetRootPageTable checks before it resolves (G17, J813): a started
 * adapter, VM 1 live for `proc`, whose desired root is `desired`. */
static void set_root_world(uint64_t desired)
{
    A.FirmwareBooted = TRUE;
    A.StartPolicy.create_devices = 1u;
    A.ProcessList = &proc;
    proc.NumPasid = 1u;
    proc.Pasid = 0u;
    proc.RootPhysicalAddress = desired;
    proc.RootEntries = agxw_page_table_entry_count(2u);
    A.VmTable.slots[0].state = AGXW_VM_SLOT_LIVE;
    A.VmTable.slots[0].vm_id = 1u;
    A.VmTable.slots[0].description.process_cookie = (uint64_t)(uintptr_t)&proc;
    A.VmTable.live_count = 1u;
    model.set_root_vm_id = 1u;
    model.set_root_device = &dev;
}

static void set_root(UINT segment, UINT64 offset)
{
    DXGKARG_SETROOTPAGETABLE a;
    memset(&a, 0, sizeof(a));
    a.hContext = (HANDLE)0x7000;
    a.Address.SegmentId = segment;
    a.Address.SegmentOffset = offset;
    a.NumEntries = agxw_page_table_entry_count(2u);
    AgxwSetRootPageTable((HANDLE)&A, &a);
    if (model_lock_depth != 0) {
        printf("FAIL %s %s: the device lock is held after SetRootPageTable (%d)\n", rule_now, case_now,
               model_lock_depth);
        fails++;
        model_lock_depth = 0;
    }
}

static void r_set_root(void)
{
    NTSTATUS sm;
    PAGXW_PAGE_TABLE_SHADOW sh, empty;
    uint64_t first;
    ULONG detail = 0;
    LONG marks;

    begin("B", "r1_set_root_twin");
    sh = bind_twin(8, 56000, 0xe00000u, &sm);
    set_root_world((uint64_t)sh->HardwarePhysicalAddress.QuadPart);
    set_root(AGXW_SEGMENT_APERTURE, (UINT64)56000 * PAGE_SIZE);
    CHECK(sm == 0 && model.set_root_published == 1u &&
          model.set_root_root == (uint64_t)sh->HardwarePhysicalAddress.QuadPart && A.PagingPoisoned == 0 &&
          A.SetRootLastDetail == AGXW_SET_ROOT_DETAIL_SUCCESS_LIVE,
          "a root with its twin publishes the twin (published %u root 0x%llx poisoned %ld detail %ld)",
          model.set_root_published, (unsigned long long)model.set_root_root, (long)A.PagingPoisoned,
          (long)A.SetRootLastDetail);

    begin("B", "r2_set_root_no_twin");
    sh = bind_twin(9, 60000, 0xf00000u, &sm);         /* the process's desired root, another table */
    set_root_world((uint64_t)sh->HardwarePhysicalAddress.QuadPart);
    set_root(0, 0x34000000ull);                         /* a root with no twin */
    first = model.set_root_root;
    empty = shadow_by_hardware(first);
    CHECK(sm == 0 && A.PagingPoisoned == 0,
          "SetRootPageTable on a root with no twin does not poison the adapter (poisoned %ld, stage %ld detail %ld)",
          (long)A.PagingPoisoned, (long)A.SetRootLastStage, (long)A.SetRootLastDetail);
    CHECK(model.set_root_published == 1u && reserve_index(first) >= 0 && reserve_twin_zero(first) &&
          empty != NULL && empty->CanonicalPhysicalAddress == 0x34000000ull && empty->OwnerProcess == &proc &&
          A.SetRootLastDetail == AGXW_SET_ROOT_DETAIL_SUCCESS_EMPTY_TWIN,
          "it publishes a fresh empty twin from the reserve, the process's own, keyed by the root's page "
          "(published %u root 0x%llx zero %d detail %ld)", model.set_root_published,
          (unsigned long long)first, reserve_twin_zero(first), (long)A.SetRootLastDetail);
    set_root(0, 0x34000000ull);                         /* a second context of the process */
    CHECK(model.set_root_published == 2u && model.set_root_root == first && A.PagingPoisoned == 0 &&
          A.PageTableTwinReserveInUse == 1,
          "a second SetRoot of that root publishes the same twin and takes no other (published %u, "
          "reserve in use %ld, poisoned %ld)", model.set_root_published, (long)A.PageTableTwinReserveInUse,
          (long)A.PagingPoisoned);
    set_root(AGXW_SEGMENT_APERTURE, (UINT64)64000 * PAGE_SIZE);   /* never mapped: no canonical page */
    first = model.set_root_root;
    set_root(AGXW_SEGMENT_APERTURE, (UINT64)64000 * PAGE_SIZE);
    marks = process_marks(NULL);
    CHECK(model.set_root_published == 4u && model.set_root_root == first && reserve_index(first) >= 0 &&
          reserve_twin_zero(first) && A.PageTableTwinReserveInUse == 2 && A.PagingPoisoned == 0 && marks == 0,
          "an aperture root with no live page gets one empty twin, reused on the next SetRoot (published %u, "
          "reserve in use %ld, marks %ld)", model.set_root_published, (long)A.PageTableTwinReserveInUse,
          (long)marks);

    begin("B", "r3_set_root_reserve_exhausted");
    sh = bind_twin(10, 68000, 0x1000000u, &sm);
    set_root_world((uint64_t)sh->HardwarePhysicalAddress.QuadPart);
    reserve_exhaust();
    set_root(0, 0x35000000ull);
    marks = process_marks(&detail);
    CHECK(sm == 0 && A.PagingPoisoned == 0 && model.set_root_published == 0u,
          "with the reserve exhausted nothing is published and the adapter is not poisoned "
          "(published %u poisoned %ld)", model.set_root_published, (long)A.PagingPoisoned);
    CHECK(marks == 1 && detail == AGXW_RULE_B_DETAIL_ROOT_NO_TWIN &&
          A.SetRootLastDetail == AGXW_SET_ROOT_DETAIL_NO_TWIN_PROCESS_ERROR,
          "the process's devices go into error instead: marked (%ld, detail %lu), SetRoot detail %ld",
          (long)marks, (unsigned long)detail, (long)A.SetRootLastDetail);
}

/* FLUSH_TLB on the G13/G14 backends (on G17 it never resolves the root):
 * VM 1 live for `proc`, published with root `vm_root`. */
static NTSTATUS flush_root(UINT segment, UINT64 offset, uint64_t vm_root)
{
    DXGKARG_BUILDPAGINGBUFFER a;

    model.g14 = TRUE;
    A.HardwareState.started = 1u;
    A.UserUat.kernel_root_configured = 1u;
    A.FirmwareBooted = TRUE;
    A.ProcessList = &proc;
    proc.NumPasid = 1u;
    A.VmTable.slots[0].state = AGXW_VM_SLOT_LIVE;
    A.VmTable.slots[0].vm_id = 1u;
    A.VmTable.slots[0].description.process_cookie = (uint64_t)(uintptr_t)&proc;
    A.VmTable.live_count = 1u;
    A.UserUat.contexts[0].state = AGXW_UAT_CONTEXT_PUBLISHED;
    A.UserUat.contexts[0].vm_id = 1u;
    A.UserUat.contexts[0].root.physical_address = vm_root;
    A.UserUat.live_count = 1u;
    A.UserUat.ops.tlbi_asid = model_tlbi_asid;
    memset(&a, 0, sizeof(a));
    a.Operation = DXGK_OPERATION_FLUSH_TLB;
    a.FlushTlb.RootPageTableAddress.SegmentId = segment;
    a.FlushTlb.RootPageTableAddress.SegmentOffset = offset;
    a.FlushTlb.StartVirtualAddress = 0u;
    a.FlushTlb.EndVirtualAddress = 0x10000u;
    a.FlushTlb.hProcess = &proc;
    return paging(&a);
}

static void f_flush_root(void)
{
    NTSTATUS sm, s;
    PAGXW_PAGE_TABLE_SHADOW sh, empty = NULL;
    ULONG detail = 0;
    LONG marks;

    begin("B", "f1_flush_root_no_twin");
    sh = bind_twin(11, 72000, 0x1100000u, &sm);       /* VM 1's root, another table */
    s = flush_root(0, 0x36000000ull, (uint64_t)sh->HardwarePhysicalAddress.QuadPart);
    for (unsigned i = 0; i < SHADOWS; i++)
        if (shadows[i].InUse && shadows[i].CanonicalPhysicalAddress == 0x36000000ull) empty = &shadows[i];
    CHECK(sm == 0 && s == STATUS_SUCCESS && model.tlbi == AGXW_VM_MAX_USER_CONTEXTS,
          "a FLUSH_TLB whose root has no twin succeeds and invalidates every ASID (0x%08x, %u of %u)",
          s, model.tlbi, (unsigned)AGXW_VM_MAX_USER_CONTEXTS);
    CHECK(empty != NULL && empty->OwnerProcess == &proc &&
          reserve_index((uint64_t)empty->HardwarePhysicalAddress.QuadPart) >= 0 &&
          reserve_twin_zero((uint64_t)empty->HardwarePhysicalAddress.QuadPart) && process_marks(NULL) == 0,
          "and binds a fresh empty twin for that root, the process's own (bound %d)", empty != NULL);

    begin("B", "f2_flush_root_reserve_exhausted");
    sh = bind_twin(12, 76000, 0x1200000u, &sm);
    reserve_exhaust();
    s = flush_root(0, 0x37000000ull, (uint64_t)sh->HardwarePhysicalAddress.QuadPart);
    marks = process_marks(&detail);
    CHECK(sm == 0 && s == STATUS_SUCCESS && model.tlbi == AGXW_VM_MAX_USER_CONTEXTS && A.PagingPoisoned == 0,
          "with the reserve exhausted the flush still succeeds over every ASID (0x%08x, %u, poisoned %ld)",
          s, model.tlbi, (long)A.PagingPoisoned);
    CHECK(marks == 1 && detail == AGXW_RULE_B_DETAIL_ROOT_NO_TWIN,
          "and the owner's devices go into error (marked %ld, detail %lu)", (long)marks, (unsigned long)detail);

    begin("B", "f3_flush_g17_never_resolves");
    A.ProcessList = &proc;
    {
        DXGKARG_BUILDPAGINGBUFFER a;
        memset(&a, 0, sizeof(a));
        a.Operation = DXGK_OPERATION_FLUSH_TLB;
        a.FlushTlb.RootPageTableAddress.SegmentOffset = 0x38000000ull;   /* no twin */
        a.FlushTlb.hProcess = &proc;
        s = paging(&a);
    }
    CHECK(s == STATUS_SUCCESS && model.g17_flush_notes == 1u && A.PageTableTwinReserveInUse == 0 &&
          process_marks(NULL) == 0,
          "on G17 (J813) FLUSH_TLB succeeds through the G17 note and never resolves its root "
          "(0x%08x, notes %u, twins taken %ld)", s, model.g17_flush_notes, (long)A.PageTableTwinReserveInUse);
}

/* ---- rule B: root ownership, two processes (review of c5fb2fd) ---------- */

/* A twin made by the real transaction for `canonical` and `owner`, its
 * entries filled with `fill` (0: empty, every entry invalid). */
static PAGXW_PAGE_TABLE_SHADOW make_twin(uint64_t canonical, HANDLE owner, uint8_t fill)
{
    PAGXW_PAGE_TABLE_TRANSACTION tx = NULL;
    PAGXW_PAGE_TABLE_SHADOW s = NULL;

    if (AgxwPageTableTransactionBeginLocked(&A, &tx) != STATUS_SUCCESS)
        return NULL;
    if (AgxwPageTableTransactionPrepareShadowLocked(tx, canonical, NULL, owner, &s) != STATUS_SUCCESS || s == NULL) {
        AgxwPageTableTransactionAbortLocked(tx);
        return NULL;
    }
    AgxwPageTableTransactionCommitLocked(tx);
    memset(s->HardwareCpuAddress, fill, 16384);
    return s;
}

static uint64_t first_entry(PAGXW_PAGE_TABLE_SHADOW s)
{
    uint64_t e;
    memcpy(&e, s->HardwareCpuAddress, sizeof(e));
    return e;
}

static void two_processes(void)
{
    proc.Next = &procA;
    procA.NumPasid = 1u;
}

/* SetRoot B published a root that is B's own fresh, empty twin (or nothing). */
static int published_own_fresh(PAGXW_PAGE_TABLE_SHADOW not_this)
{
    PAGXW_PAGE_TABLE_SHADOW pub;
    if (model.set_root_published == 0u) return 1;
    pub = shadow_by_hardware(model.set_root_root);
    return pub != NULL && pub != not_this && pub->OwnerProcess == &proc &&
           reserve_twin_zero(model.set_root_root) && (!RULE_B_OWNERSHIP || ROOT_OWNER_IS(pub, &proc));
}

static void o_set_root_ownership(void)
{
    NTSTATUS sm, sd;
    PAGXW_PAGE_TABLE_SHADOW sh, ta, u, tb, rb;
    uint64_t ta_hw, u_hw, e0, g0;
    int ta_slot;
    LONG m0;

    begin("B", "o1_set_root_other_process_twin");
    sh = bind_twin(13, 80000, 0x1300000u, &sm);          /* B's desired root */
    set_root_world((uint64_t)sh->HardwarePhysicalAddress.QuadPart);
    two_processes();                                     /* A alive, with no device */
    ta = make_twin(0x39000000ull, &procA, 0);            /* A's root: an empty twin */
    ta_hw = ta ? (uint64_t)ta->HardwarePhysicalAddress.QuadPart : 0u;
    procA.RootPhysicalAddress = ta_hw;
    procA.RootEntries = agxw_page_table_entry_count(2u);
    set_root(0, 0x39000000ull);                          /* B names A's root page */
    CHECK(sm == 0 && ta != NULL && ta->InUse && ta->OwnerProcess == &procA &&
          (uint64_t)ta->HardwarePhysicalAddress.QuadPart == ta_hw && procA.RootPhysicalAddress == ta_hw,
          "A's root twin stays A's: in use, owned by A, still A's root, never released for B "
          "(in use %u, owner A %d, A's root kept %d)", ta ? ta->InUse : 0, ta && ta->OwnerProcess == &procA,
          procA.RootPhysicalAddress == ta_hw);
    CHECK(A.PagingPoisoned == 0 && model.set_root_root != ta_hw && published_own_fresh(ta),
          "B never gets A's twin: what B gets is its own fresh empty twin, recorded as B's root "
          "(published %u root 0x%llx, A's 0x%llx, poisoned %ld)", model.set_root_published,
          (unsigned long long)model.set_root_root, (unsigned long long)ta_hw, (long)A.PagingPoisoned);

    begin("B", "o2_set_root_after_owner_destroyed");
    sh = bind_twin(13, 80000, 0x1300000u, &sm);
    set_root_world((uint64_t)sh->HardwarePhysicalAddress.QuadPart);
    two_processes();
    ta = make_twin(0x3a000000ull, &procA, 0xcd);         /* A's root, with entries */
    ta_hw = ta ? (uint64_t)ta->HardwarePhysicalAddress.QuadPart : 0u;
    ta_slot = reserve_index(ta_hw);
    procA.RootPhysicalAddress = ta_hw;
    AgxwReleasePageTableShadowsForProcessLocked(&A, &procA);   /* A's DestroyProcess */
    proc.Next = NULL;
    u = make_twin(0x3a000000ull, NULL, 0);               /* the page recycled: a table of no process */
    u_hw = u ? (uint64_t)u->HardwarePhysicalAddress.QuadPart : 0u;
    printf("NOTE B o2_set_root_after_owner_destroyed: the recycled table uses A's twin record: %s\n",
           reserve_index(u_hw) == ta_slot ? "yes" : "no");
    m0 = process_marks(NULL);
    set_root(0, 0x3a000000ull);
    CHECK(sm == 0 && u != NULL && A.PagingPoisoned == 0 && model.set_root_published == 0u,
          "B's SetRoot on A's recycled root page publishes nothing and poisons nothing "
          "(published %u root 0x%llx, recycled table 0x%llx, poisoned %ld)", model.set_root_published,
          (unsigned long long)model.set_root_root, (unsigned long long)u_hw, (long)A.PagingPoisoned);
    CHECK(u != NULL && u->InUse && u->OwnerProcess == NULL && reserve_twin_zero(u_hw) &&
          process_marks(NULL) == m0 + 1,
          "the recycled table is left as it was (no process, no entries of A) and B's devices go into error "
          "(marks %ld -> %ld)", (long)m0, (long)process_marks(NULL));

    begin("B", "o3_set_root_unowned_table");
    sh = bind_twin(13, 80000, 0x1300000u, &sm);
    set_root_world((uint64_t)sh->HardwarePhysicalAddress.QuadPart);
    u = make_twin(0x3b000000ull, NULL, 0);               /* an empty table of no process */
    u_hw = u ? (uint64_t)u->HardwarePhysicalAddress.QuadPart : 0u;
    set_root(0, 0x3b000000ull);
    CHECK(sm == 0 && u != NULL && A.PagingPoisoned == 0 && model.set_root_published == 0u &&
          u->OwnerProcess == NULL && process_marks(NULL) == 1,
          "an empty unowned table is never B's root: nothing published, the table still no process's, "
          "B's devices in error (published %u root 0x%llx, table 0x%llx, poisoned %ld, marks %ld)",
          model.set_root_published, (unsigned long long)model.set_root_root, (unsigned long long)u_hw,
          (long)A.PagingPoisoned, (long)process_marks(NULL));

    begin("B", "o3_set_root_own_non_root_table");
    sh = bind_twin(13, 80000, 0x1300000u, &sm);
    set_root_world((uint64_t)sh->HardwarePhysicalAddress.QuadPart);
    tb = make_twin(0x3c000000ull, &proc, 0xcd);          /* B's own leaf or directory, with entries */
    e0 = tb ? first_entry(tb) : 0u;
    g0 = tb ? tb->Generation : 0u;
    set_root(0, 0x3c000000ull);
    CHECK(sm == 0 && tb != NULL && A.PagingPoisoned == 0 && model.set_root_published == 0u &&
          tb->OwnerProcess == &proc && first_entry(tb) == e0 && tb->Generation == g0 && process_marks(NULL) == 1,
          "B's own non-root table is never its root: nothing published, the table unchanged, B's devices "
          "in error, the adapter not poisoned (published %u, poisoned %ld, marks %ld)",
          model.set_root_published, (long)A.PagingPoisoned, (long)process_marks(NULL));

    begin("B", "o3_set_root_rebound_twin");
    sh = bind_twin(13, 80000, 0x1300000u, &sm);
    set_root_world((uint64_t)sh->HardwarePhysicalAddress.QuadPart);
    model_add_allocation((HANDLE)0x1401);
    {
        PFN_NUMBER table[4] = {0x1400000u, 0x1400001u, 0x1400002u, 0x1400003u};
        sd = vidmm_map(&dev, (HANDLE)0x1401, 84000, 4, 0, table);   /* with an allocation: never bound */
    }
    rb = make_twin((uint64_t)0x1400000u << PAGE_SHIFT, &proc, 0xcd);   /* B's existing twin of that page */
    e0 = rb ? first_entry(rb) : 0u;
    g0 = rb ? rb->Generation : 0u;
    set_root(AGXW_SEGMENT_APERTURE, (UINT64)84000 * PAGE_SIZE);
    CHECK(sm == 0 && sd == 0 && rb != NULL && !rb->BackingBound && A.PagingPoisoned == 0 &&
          model.set_root_published == 0u && first_entry(rb) == e0 && rb->Generation == g0 &&
          process_marks(NULL) == 1,
          "an existing twin the bind would rebind is never published: nothing published, the twin not "
          "rebound or changed, B's devices in error (published %u root 0x%llx, twin 0x%llx, generation "
          "%llu -> %llu, marks %ld)", model.set_root_published, (unsigned long long)model.set_root_root,
          rb ? (unsigned long long)rb->HardwarePhysicalAddress.QuadPart : 0ull, (unsigned long long)g0,
          rb ? (unsigned long long)rb->Generation : 0ull, (long)process_marks(NULL));
}

static void o_flush_root_ownership(void)
{
    NTSTATUS sm, sd, s;
    PAGXW_PAGE_TABLE_SHADOW sh, ta, u, tb, rb;
    uint64_t ta_hw, e0, g0;
    LONG m0;

    begin("B", "o4_flush_root_other_process_twin");
    sh = bind_twin(14, 88000, 0x1500000u, &sm);          /* B's VM root */
    two_processes();
    ta = make_twin(0x3d000000ull, &procA, 0);            /* A's root: an empty twin */
    ta_hw = ta ? (uint64_t)ta->HardwarePhysicalAddress.QuadPart : 0u;
    procA.RootPhysicalAddress = ta_hw;
    s = flush_root(0, 0x3d000000ull, (uint64_t)sh->HardwarePhysicalAddress.QuadPart);
    CHECK(sm == 0 && s == STATUS_SUCCESS && model.tlbi == AGXW_VM_MAX_USER_CONTEXTS && A.PagingPoisoned == 0,
          "B's FLUSH_TLB naming A's root page succeeds over every ASID (0x%08x, %u)", s, model.tlbi);
    CHECK(ta != NULL && ta->InUse && ta->OwnerProcess == &procA && procA.RootPhysicalAddress == ta_hw,
          "and A's root twin stays A's, never released for B (in use %u, owner A %d, A's root kept %d)",
          ta ? ta->InUse : 0, ta && ta->OwnerProcess == &procA, procA.RootPhysicalAddress == ta_hw);

    begin("B", "o5_flush_root_after_owner_destroyed");
    sh = bind_twin(14, 88000, 0x1500000u, &sm);
    two_processes();
    ta = make_twin(0x3e000000ull, &procA, 0xcd);
    procA.RootPhysicalAddress = ta ? (uint64_t)ta->HardwarePhysicalAddress.QuadPart : 0u;
    AgxwReleasePageTableShadowsForProcessLocked(&A, &procA);
    proc.Next = NULL;
    u = make_twin(0x3e000000ull, NULL, 0);
    s = flush_root(0, 0x3e000000ull, (uint64_t)sh->HardwarePhysicalAddress.QuadPart);
    CHECK(sm == 0 && u != NULL && s == STATUS_SUCCESS && model.tlbi == AGXW_VM_MAX_USER_CONTEXTS &&
          u->InUse && u->OwnerProcess == NULL && reserve_twin_zero((uint64_t)u->HardwarePhysicalAddress.QuadPart) &&
          process_marks(NULL) == 1,
          "B's FLUSH_TLB on A's recycled root page flushes every ASID, never aims at the recycled table, "
          "changes nothing and puts B's devices in error (0x%08x, %u, marks %ld)", s, model.tlbi,
          (long)process_marks(NULL));

    begin("B", "o6_flush_root_non_root_tables");
    sh = bind_twin(14, 88000, 0x1500000u, &sm);
    u = make_twin(0x3f000000ull, NULL, 0);
    s = flush_root(0, 0x3f000000ull, (uint64_t)sh->HardwarePhysicalAddress.QuadPart);
    CHECK(sm == 0 && u != NULL && s == STATUS_SUCCESS && model.tlbi == AGXW_VM_MAX_USER_CONTEXTS &&
          u->OwnerProcess == NULL && process_marks(NULL) == 1,
          "a FLUSH_TLB root that is an unowned table flushes every ASID and is never aimed at it "
          "(0x%08x, %u, marks %ld)", s, model.tlbi, (long)process_marks(NULL));
    tb = make_twin(0x3f800000ull, &proc, 0xcd);
    e0 = tb ? first_entry(tb) : 0u;
    g0 = tb ? tb->Generation : 0u;
    m0 = process_marks(NULL);
    model.tlbi = 0u;
    s = flush_root(0, 0x3f800000ull, (uint64_t)sh->HardwarePhysicalAddress.QuadPart);
    CHECK(tb != NULL && s == STATUS_SUCCESS && model.tlbi == AGXW_VM_MAX_USER_CONTEXTS &&
          first_entry(tb) == e0 && tb->Generation == g0 && process_marks(NULL) == m0 + 1,
          "a FLUSH_TLB root that is B's own non-root table flushes every ASID and changes nothing "
          "(0x%08x, %u, marks %ld -> %ld)", s, model.tlbi, (long)m0, (long)process_marks(NULL));
    model_add_allocation((HANDLE)0x1601);
    {
        PFN_NUMBER table[4] = {0x1600000u, 0x1600001u, 0x1600002u, 0x1600003u};
        sd = vidmm_map(&dev, (HANDLE)0x1601, 92000, 4, 0, table);
    }
    rb = make_twin((uint64_t)0x1600000u << PAGE_SHIFT, &proc, 0xcd);
    e0 = rb ? first_entry(rb) : 0u;
    g0 = rb ? rb->Generation : 0u;
    m0 = process_marks(NULL);
    model.tlbi = 0u;
    s = flush_root(AGXW_SEGMENT_APERTURE, (UINT64)92000 * PAGE_SIZE,
                   (uint64_t)sh->HardwarePhysicalAddress.QuadPart);
    CHECK(sd == 0 && rb != NULL && s == STATUS_SUCCESS && model.tlbi == AGXW_VM_MAX_USER_CONTEXTS &&
          !rb->BackingBound && first_entry(rb) == e0 && rb->Generation == g0 && process_marks(NULL) == m0 + 1,
          "a FLUSH_TLB root whose page has an existing unbound twin flushes every ASID and neither binds nor "
          "rebinds it (0x%08x, %u, generation %llu -> %llu, marks %ld -> %ld)", s, model.tlbi,
          (unsigned long long)g0, rb ? (unsigned long long)rb->Generation : 0ull, (long)m0,
          (long)process_marks(NULL));

    begin("B", "f4_flush_own_root_targets");
    sh = bind_twin(14, 88000, 0x1500000u, &sm);
    proc.RootPhysicalAddress = (uint64_t)sh->HardwarePhysicalAddress.QuadPart;   /* B's recorded root */
    proc.RootEntries = agxw_page_table_entry_count(2u);
    s = flush_root(AGXW_SEGMENT_APERTURE, (UINT64)88000 * PAGE_SIZE, (uint64_t)sh->HardwarePhysicalAddress.QuadPart);
    CHECK(sm == 0 && s == STATUS_SUCCESS && model.tlbi == 1u && process_marks(NULL) == 0,
          "a FLUSH_TLB of B's own root invalidates exactly B's ASID (0x%08x, %u invalidated)", s, model.tlbi);
}

/* ---- rule B: B-1 to B-3 (zeroing, the historical root, non-root tables) - */

#if HARNESS_CPU_SHADOW_LEVEL
#define PREPARE_CPU_SHADOW(tx, cpu, owner, initial, out) \
    AgxwPageTableTransactionPrepareCpuShadowLocked((tx), (cpu), (owner), (initial), 0u, (out))
#elif HARNESS_CPU_SHADOW_INITIAL
#define PREPARE_CPU_SHADOW(tx, cpu, owner, initial, out) \
    AgxwPageTableTransactionPrepareCpuShadowLocked((tx), (cpu), (owner), (initial), (out))
#else
#define PREPARE_CPU_SHADOW(tx, cpu, owner, initial, out) \
    ((void)(initial), AgxwPageTableTransactionPrepareCpuShadowLocked((tx), (cpu), (owner), (out)))
#endif

/* The publish probe: 1 when every byte of the root's 16 KiB is zero. */
static int probe_zero(uint64_t root)
{
    PAGXW_PAGE_TABLE_SHADOW s = shadow_by_hardware(root);
    if (s == NULL || s->HardwareCpuAddress == NULL) return 0;
    for (unsigned b = 0; b < 16384u; b++)
        if (((const uint8_t *)s->HardwareCpuAddress)[b] != 0u) return 0;
    return 1;
}

static int twin_zero(PAGXW_PAGE_TABLE_SHADOW s)
{
    if (s == NULL || s->HardwareCpuAddress == NULL) return 0;
    for (unsigned b = 0; b < 16384u; b++)
        if (((const uint8_t *)s->HardwareCpuAddress)[b] != 0u) return 0;
    return 1;
}

/* B's level-1 update with one segment-0 child entry naming `canonical`; the
 * staged entry and the twin it points at. */
static NTSTATUS b_directory_names(uint64_t canonical, uint64_t *entry, PAGXW_PAGE_TABLE_SHADOW *twin)
{
    PAGXW_PAGE_TABLE_TRANSACTION tx = NULL;
    DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE up;
    DXGK_PTE pte = table_pte(0, canonical);
    uint32_t invalidated = 0u;
    NTSTATUS s;

    *entry = ~0ull;
    *twin = NULL;
    memset(&up, 0, sizeof(up));
    up.PageTableLevel = 1u;
    up.hProcess = &proc;
    up.FirstPteVirtualAddress = 0x80000000ull;
    up.pPageTableEntries = &pte;
    s = AgxwPageTableTransactionBeginLocked(&A, &tx);
    if (s == STATUS_SUCCESS) s = PREPARE_TABLE(tx, &up, entry, 1u, &invalidated);
    if (s == STATUS_SUCCESS) AgxwPageTableTransactionCommitLocked(tx);
    else if (tx != NULL) AgxwPageTableTransactionAbortLocked(tx);
    if (s == STATUS_SUCCESS && (*entry & 1u) != 0u)
        *twin = shadow_by_hardware(*entry & UINT64_C(0x0000ffffffffc000));
    return s;
}

static uint8_t vidmm_table_page[16384] __attribute__((aligned(16384)));   /* VidMm's CPU alias of page X */
static uint8_t vidmm_table_page2[16384] __attribute__((aligned(16384)));  /* and of another table page */

static void b_zeroing_history_tables(void)
{
    NTSTATUS sm, sa, su, s;
    PAGXW_PAGE_TABLE_SHADOW sh, ta, t, cs;
    uint64_t ta_hw, first, entry;
    int k;

    begin("B", "b7_new_twin_zeroed");
    sh = bind_twin(13, 80000, 0x1300000u, &sm);
    set_root_world((uint64_t)sh->HardwarePhysicalAddress.QuadPart);
    model.publish_probe = probe_zero;
    set_root(0, 0x3a800000ull);                          /* the record holds 0xab bytes */
    first = model.set_root_root;
    CHECK(sm == 0 && model.set_root_published == 1u && reserve_index(first) >= 0 && model.publish_zero == 1,
          "an empty root twin has every entry invalid at the moment SetRoot publishes it, though its "
          "reserve record held old bytes (published %u, zero at publish %d)", model.set_root_published,
          model.publish_zero);
    two_processes();
    ta = make_twin(0x3a900000ull, &procA, 0xcd);         /* A's twin, with entries */
    k = ta ? reserve_index((uint64_t)ta->HardwarePhysicalAddress.QuadPart) : -1;
    AgxwReleasePageTableShadowsForProcessLocked(&A, &procA);   /* A's DestroyProcess */
    proc.Next = NULL;
    if (k >= 0) memset(reserve_mem[k], 0xee, sizeof(reserve_mem[k]));   /* stale bytes left behind */
    set_root(0, 0x3aa00000ull);                          /* B: another new root */
    CHECK(k >= 0 && model.set_root_published == 2u && reserve_index(model.set_root_root) == k &&
          model.publish_zero == 1,
          "a recycled record that held entries is handed out again with every entry invalid at publish "
          "(record %d reused %d, zero at publish %d)", k, reserve_index(model.set_root_root), model.publish_zero);

    begin("B", "b8_set_root_other_process_history");
    sh = bind_twin(13, 80000, 0x1300000u, &sm);
    set_root_world((uint64_t)sh->HardwarePhysicalAddress.QuadPart);
    two_processes();
    {
        PFN_NUMBER table[4] = {0x1700000u, 0x1700001u, 0x1700002u, 0x1700003u};
        sa = vidmm_map(NULL, NULL, 96000, 4, 0, table);          /* A's root table page */
    }
    ta = make_twin((uint64_t)0x1700000u << PAGE_SHIFT, &procA, 0xcd);   /* bound there */
    ta_hw = ta ? (uint64_t)ta->HardwarePhysicalAddress.QuadPart : 0u;
    procA.RootPhysicalAddress = ta_hw;
    procA.RootEntries = agxw_page_table_entry_count(2u);
    su = vidmm_unmap(NULL, NULL, 96000, 4);              /* A's history now names page 96000 */
    model.publish_probe = probe_zero;
    set_root(AGXW_SEGMENT_APERTURE, (UINT64)96000 * PAGE_SIZE);
    t = model.set_root_published ? shadow_by_hardware(model.set_root_root) : NULL;
    CHECK(sa == 0 && su == 0 && ta != NULL && ta->LastBackingAperturePage == 96000u &&
          model.set_root_root != ta_hw && (model.set_root_published == 0u ||
                                           (t != NULL && t->OwnerProcess == &proc && model.publish_zero == 1)) &&
          ta->InUse && ta->OwnerProcess == &procA && first_entry(ta) == 0xcdcdcdcdcdcdcdcdull,
          "A alive: B's SetRoot on the page of A's historical root publishes nothing of A's "
          "(published %u root 0x%llx, A's 0x%llx, zero %d)", model.set_root_published,
          (unsigned long long)model.set_root_root, (unsigned long long)ta_hw, model.publish_zero);
    AgxwReleasePageTableShadowsForProcessLocked(&A, &procA);
    proc.Next = NULL;
    set_root(AGXW_SEGMENT_APERTURE, (UINT64)96000 * PAGE_SIZE);
    t = model.set_root_published ? shadow_by_hardware(model.set_root_root) : NULL;
    CHECK(model.set_root_published == 0u || (t != NULL && t->OwnerProcess == &proc && model.publish_zero == 1),
          "A destroyed: the same SetRoot publishes nothing that held A's entries (published %u, zero %d)",
          model.set_root_published, model.publish_zero);

    begin("B", "b9_directory_names_other_process_table");
    A.ProcessList = &proc;
    two_processes();
    procA.DeviceReferences = 1u;                         /* (i) A alive, the table in use */
    ta = make_twin(0x3b100000ull, &procA, 0xcd);
    s = b_directory_names(0x3b100000ull, &entry, &t);
    CHECK(ta != NULL && s == STATUS_SUCCESS && t != NULL && t != ta && t->OwnerProcess == &proc && twin_zero(t) &&
          ta->InUse && ta->OwnerProcess == &procA,
          "A alive with the table in use: B's entry points at B's own empty twin, A's stays A's "
          "(0x%08x, entry 0x%llx)", s, (unsigned long long)entry);
    procA.DeviceReferences = 0u;                         /* (ii) A alive, the table dropped */
    ta = make_twin(0x3b200000ull, &procA, 0xcd);
    s = b_directory_names(0x3b200000ull, &entry, &t);
    printf("NOTE B b9_directory_names_other_process_table: (ii) A's dropped table twin %s\n",
           ta != NULL && ta->InUse && ta->OwnerProcess == &procA ? "kept (coexist)" : "reclaimed");
    CHECK(s == STATUS_SUCCESS && t != NULL && t->OwnerProcess == &proc && twin_zero(t),
          "A alive having dropped the table: B's entry points at B's own empty twin (0x%08x, entry 0x%llx)",
          s, (unsigned long long)entry);
    /* (iii) VidMm recycles A's table page X to B. VidMm's page still holds the
     * hardware-format entries the driver wrote there for A. */
    ta = make_twin(0x3b300000ull, &procA, 0xcd);
    memset(vidmm_table_page, 0xcd, sizeof(vidmm_table_page));
    model_add_cpu_page(vidmm_table_page, 0x3b300000ull);
    AgxwReleasePageTableShadowsForProcessLocked(&A, &procA);   /* A's DestroyProcess */
    proc.Next = NULL;
    {
        PAGXW_PAGE_TABLE_TRANSACTION tx = NULL;
        cs = NULL;
        sa = AgxwPageTableTransactionBeginLocked(&A, &tx);
        if (sa == STATUS_SUCCESS)
            sa = PREPARE_CPU_SHADOW(tx, vidmm_table_page, &proc, TRUE, &cs);   /* B's InitialUpdate of X */
        if (sa == STATUS_SUCCESS) AgxwPageTableTransactionCommitLocked(tx);
        else if (tx != NULL) AgxwPageTableTransactionAbortLocked(tx);
    }
    s = b_directory_names(0x3b300000ull, &entry, &t);
    CHECK(sa == STATUS_SUCCESS && cs != NULL && cs->OwnerProcess == &proc && twin_zero(cs),
          "the page recycled to B: B's first (initial) UPDATE of it makes a twin with none of A's entries "
          "(0x%08x, first entry 0x%llx)", sa, cs ? (unsigned long long)first_entry(cs) : 0ull);
    CHECK(s == STATUS_SUCCESS && t != NULL && t == cs && twin_zero(t),
          "and B's directory entry naming that page points at that twin, still empty (0x%08x, entry 0x%llx)",
          s, (unsigned long long)entry);
}

/* ---- rule A: after an unmap no GPU entry keeps the old page ------------- */

static void a_unmap(void)
{
    NTSTATUS sm, su, sd, sx;
    PAGXW_PAGE_TABLE_SHADOW sh;
    HANDLE x = (HANDLE)0x1301;
    D3DGPU_PHYSICAL_ADDRESS ad;
    uint64_t pa = 0, leaf;
    BOOLEAN ok;

    begin("A", "a2_unmap_keeps_twin");
    sh = bind_twin(3, 8192, 0x600000u, &sm);
    su = vidmm_unmap(NULL, NULL, 8192, 4);
    CHECK(sm == 0 && su == 0 && sh->InUse && !sh->BackingBound,
          "a whole unmap of a table page keeps its twin (in use, unbound): no root or parent is left "
          "pointing at freed memory (in_use=%u bound=%u)", sh->InUse, sh->BackingBound);
    memset(&ad, 0, sizeof(ad));
    ad.SegmentId = 0;
    ad.SegmentOffset = sh->CanonicalPhysicalAddress;
    ok = RESOLVE(&ad, (SIZE_T)AGXW_PAGE_SIZE, AGXW_RESOLVE_TABLE, &pa);
    CHECK(ok && pa == (uint64_t)sh->HardwarePhysicalAddress.QuadPart,
          "the kept twin is still what its canonical address resolves to (ok=%u)", ok);

    begin("A", "a1_unmap_leaves_old_page");
    model_add_allocation(x);
    sh = bind_twin(4, 16384, 0x700000u, &sm);
    sd = vidmm_map(&dev, x, 20000, 4, 0, NULL);     /* a data allocation in the aperture */
    leaf = ((uint64_t)backing_pfn((uintptr_t)x, 0) << PAGE_SHIFT) | 0x3u;
    memcpy(twin_mem[4], &leaf, sizeof(leaf));        /* the leaf an UPDATE wrote while it was mapped */
    sx = vidmm_unmap(&dev, x, 20000, 4);             /* no invalidating UPDATE first */
    memcpy(&leaf, twin_mem[4], sizeof(leaf));
    CHECK(sm == 0 && sd == 0 && sx == 0 && (leaf >> PAGE_SHIFT) != backing_pfn((uintptr_t)x, 0),
          "after an unmap with no invalidating UPDATE first, no table entry still names the old page "
          "(the entry holds pfn 0x%llx; today this relies on Windows invalidating first)",
          (unsigned long long)(leaf >> PAGE_SHIFT));

    begin("A", "a7_remap_new_pages_same_offset");
    sh = bind_twin(5, 30000, 0x800000u, &sm);
    su = vidmm_unmap(NULL, NULL, 30000, 4);
    {
        PFN_NUMBER table[4] = {0x900000u, 0x900001u, 0x900002u, 0x900003u};
        sx = vidmm_map(NULL, NULL, 30000, 4, 0, table);
    }
    memset(&ad, 0, sizeof(ad));
    ad.SegmentId = AGXW_SEGMENT_APERTURE;
    ad.SegmentOffset = (UINT64)30000 * PAGE_SIZE;
    ok = RESOLVE(&ad, (SIZE_T)AGXW_PAGE_SIZE, AGXW_RESOLVE_TABLE, &pa);
    CHECK(sm == 0 && su == 0 && sx == 0 && !(ok && pa == (uint64_t)sh->HardwarePhysicalAddress.QuadPart),
          "a new table page mapped at a reused offset never resolves to the old page's twin (ok=%u pa=0x%llx)",
          ok, (unsigned long long)pa);
}

/* ---- rule A, ruling 1: revoke a range ------------------------------------ */

#ifndef AGXW_RULE_A_DETAIL_REVOKED
#define AGXW_RULE_A_DETAIL_REVOKED 27u
#endif

static uint64_t leaf_for(uintptr_t alloc, SIZE_T page)
{
    return ((uint64_t)backing_pfn(alloc, page) << PAGE_SHIFT) | 0x3u;   /* valid, page */
}

static void twin_set(PAGXW_PAGE_TABLE_SHADOW s, unsigned index, uint64_t entry)
{
    memcpy((uint8_t *)s->HardwareCpuAddress + index * 8u, &entry, sizeof(entry));
}

static uint64_t twin_get(PAGXW_PAGE_TABLE_SHADOW s, unsigned index)
{
    uint64_t e;
    memcpy(&e, (const uint8_t *)s->HardwareCpuAddress + index * 8u, sizeof(e));
    return e;
}

/* Boot 2 (item 1, a16): a twin built from VidMm's page keeps an aperture
 * leaf only where our twin last written at the table's address holds the
 * same entry (the authority). a8 builds its twins from VidMm's pages
 * directly, so each build is given one, made with VidMm's page's contents
 * and released right after, so the revoke meets the same three leaves. */
#define A8_BASE_VA UINT64_C(0x200000000)
static PAGXW_PAGE_TABLE_SHADOW a8_authority(uint64_t canonical, HANDLE owner, const uint8_t *page)
{
#if HARNESS_LEAF_BASE
    PAGXW_PAGE_TABLE_SHADOW s = make_twin(canonical, owner, 0);

    if (s != NULL) {
        memcpy(s->HardwareCpuAddress, page, 16384);
        s->LeafSummaryValid = FALSE;
        s->LeafBaseVa = A8_BASE_VA;
        s->LeafBaseState = 1u;
    }
    return s;
#else
    (void)canonical; (void)owner; (void)page;
    return NULL;
#endif
}

static void a8_build_base(PAGXW_PAGE_TABLE_TRANSACTION tx)
{
#if HARNESS_LEAF_BASE
    tx->LeafBaseKnown = TRUE;
    tx->LeafBaseVa = A8_BASE_VA;
#else
    (void)tx;
#endif
}

static void a_revoke(void)
{
    NTSTATUS sm, sx, sy, sc, su;
    PAGXW_PAGE_TABLE_SHADOW t1, t2, t3 = NULL;
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302;
    const uint64_t fx = leaf_for((uintptr_t)x, 0), fy = leaf_for((uintptr_t)y, 0), ptr = 0x40000000ull | 0x3u;
    ULONG da = 0, db = 0;
    LONG ma, mb;

    begin("A", "a8_revoke_every_naming_leaf");
    A.ProcessList = &proc;
    two_processes();
    model_add_allocation(x);
    model_add_allocation(y);
    t1 = bind_twin(4, 16384, 0x700000u, &sm);            /* B's leaf table */
    sx = vidmm_map(&dev, x, 20000, 4, 0, NULL);
    sy = vidmm_map(&dev, y, 20100, 4, 0, NULL);          /* a neighbour that stays mapped */
    twin_set(t1, 0, fx);                                  /* names x's frame */
    twin_set(t1, 2, fy);                                  /* names y's frame: must survive */
    twin_set(t1, 3, ptr);                                 /* a table pointer: must survive */
    /* A's leaf table, made from VidMm's page (a recorded write: the twin's
     * frame summary is taken when it is made); its entry 5 names the frame
     * holding x's third page. Every kernel writer of a twin records what it
     * writes or writes zeros (the commit, a twin's creation, the drop, the
     * revoke); a byte written past them is failure mode A8. */
    memset(vidmm_table_page2, 0, sizeof(vidmm_table_page2));
    {
        uint64_t e = (((uint64_t)backing_pfn((uintptr_t)x, 2) << PAGE_SHIFT) & ~0x3fffull) | 0x3u;
        memcpy(vidmm_table_page2 + 5 * 8, &e, sizeof(e));
    }
    model_add_cpu_page(vidmm_table_page2, 0x3c100000ull);
    t2 = NULL;
    {
        PAGXW_PAGE_TABLE_TRANSACTION tx = NULL;
        PAGXW_PAGE_TABLE_SHADOW auth = a8_authority(0x3ca00000ull, &procA, vidmm_table_page2);
        sc = AgxwPageTableTransactionBeginLocked(&A, &tx);
        if (sc == STATUS_SUCCESS) a8_build_base(tx);
        if (sc == STATUS_SUCCESS) sc = PREPARE_CPU_SHADOW(tx, vidmm_table_page2, &procA, FALSE, &t2);
        if (sc == STATUS_SUCCESS) AgxwPageTableTransactionCommitLocked(tx);
        else if (tx != NULL) AgxwPageTableTransactionAbortLocked(tx);
        if (auth != NULL) AgxwReleasePageTableShadowLocked(&A, auth);
    }
    memset(vidmm_table_page, 0, sizeof(vidmm_table_page));
    memcpy(vidmm_table_page + 7 * 8, &fx, sizeof(fx));    /* a twin made by copying VidMm's page */
    model_add_cpu_page(vidmm_table_page, 0x3c200000ull);
    {
        PAGXW_PAGE_TABLE_TRANSACTION tx = NULL;
        PAGXW_PAGE_TABLE_SHADOW auth = a8_authority(0x3cb00000ull, &proc, vidmm_table_page);
        sc = AgxwPageTableTransactionBeginLocked(&A, &tx);
        if (sc == STATUS_SUCCESS) a8_build_base(tx);
        if (sc == STATUS_SUCCESS) sc = PREPARE_CPU_SHADOW(tx, vidmm_table_page, &proc, FALSE, &t3);
        if (sc == STATUS_SUCCESS) AgxwPageTableTransactionCommitLocked(tx);
        else if (tx != NULL) AgxwPageTableTransactionAbortLocked(tx);
        if (auth != NULL) AgxwReleasePageTableShadowLocked(&A, auth);
    }
    su = vidmm_unmap(&dev, x, 20000, 4);                 /* VidMm does NOT invalidate first */
    ma = process_marks_of(&procA, &da);
    mb = process_marks_of(&proc, &db);
    CHECK(sm == 0 && sx == 0 && sy == 0 && sc == 0 && t2 != NULL && t3 != NULL && su == 0 &&
          twin_get(t1, 0) == 0u && twin_get(t2, 5) == 0u && twin_get(t3, 7) == 0u,
          "after the unmap no leaf names the range: B's, A's and a copied twin's leaves are invalid "
          "(0x%llx 0x%llx 0x%llx)", (unsigned long long)twin_get(t1, 0),
          t2 ? (unsigned long long)twin_get(t2, 5) : 0ull, t3 ? (unsigned long long)twin_get(t3, 7) : 0ull);
    CHECK(twin_get(t1, 2) == fy && twin_get(t1, 3) == ptr,
          "a neighbour's leaf and a table pointer are left as they were (0x%llx 0x%llx)",
          (unsigned long long)twin_get(t1, 2), (unsigned long long)twin_get(t1, 3));
    CHECK(model.g17_flush_notes >= 1u && A.PagingRevokedLeaves == 3,
          "the GPU's translation cache is flushed before the unmap returns, and the three revoked leaves "
          "are counted (flushes %u, revoked %ld)", model.g17_flush_notes, (long)A.PagingRevokedLeaves);
#if defined(HARNESS_AGX3_REVOKE_PTE_NOTE) && HARNESS_AGX3_REVOKE_PTE_NOTE
    CHECK(model_pte_changes_of(&procA) == 1u && model_pte_changes_of(&proc) == 1u && ma == 0 && mb == 0,
          "Item 50+: on AGX3 both processes whose leaves were revoked get PTE-change notifications without "
          "dropped-update poisoning (A pte %u marks %ld, B pte %u marks %ld)",
          model_pte_changes_of(&procA), (long)ma, model_pte_changes_of(&proc), (long)mb);
#else
    CHECK(ma == 1 && da == AGXW_RULE_A_DETAIL_REVOKED && mb == 1 && db == AGXW_RULE_A_DETAIL_REVOKED,
          "both processes whose leaves were revoked are marked (A %ld detail %lu, B %ld detail %lu)",
          (long)ma, (unsigned long)da, (long)mb, (unsigned long)db);
#endif

    begin("A", "a9_revoke_only_when_unmap_completes");
    A.ProcessList = &proc;
    model_add_allocation(x);
    t1 = bind_twin(4, 16384, 0x700000u, &sm);
    sx = vidmm_map(&dev, x, 20000, 4, 0, NULL);
    twin_set(t1, 0, fx);
    for (ULONG i = 0; i < A.ApertureMappingCapacity; i++)
        if (ledger[i].InUse && !ledger[i].Dummy && ledger[i].Allocation == x)
            ledger[i].DisplayReferenceCount = 1;         /* an unmap that may be refused (c7's shape) */
    su = vidmm_unmap(&dev, x, 20000, 4);
    CHECK(sm == 0 && sx == 0 &&
          ((!NT_SUCCESS(su) && twin_get(t1, 0) == fx && model.g17_flush_notes == 0u && process_marks(NULL) == 0) ||
           (NT_SUCCESS(su) && twin_get(t1, 0) == 0u)),
          "the revoke happens only when the unmap completes: refused, nothing changed; completed, the leaf "
          "revoked (0x%08x, leaf 0x%llx, flushes %u)", su, (unsigned long long)twin_get(t1, 0),
          model.g17_flush_notes);

    begin("A", "a10_revoke_flushes_every_asid");
    A.ProcessList = &proc;
    model.g14 = TRUE;
    A.HardwareState.started = 1u;
    A.UserUat.kernel_root_configured = 1u;
    A.UserUat.ops.tlbi_asid = model_tlbi_asid;
    model_add_allocation(x);
    t1 = bind_twin(4, 16384, 0x700000u, &sm);
    sx = vidmm_map(&dev, x, 20000, 4, 0, NULL);
    twin_set(t1, 0, fx);
    su = vidmm_unmap(&dev, x, 20000, 4);
    db = 0u;
    mb = process_marks(&db);
    CHECK(sm == 0 && sx == 0 && su == 0 && twin_get(t1, 0) == 0u && model.tlbi == AGXW_VM_MAX_USER_CONTEXTS &&
          mb == 1 && db == AGXW_RULE_A_DETAIL_REVOKED,
          "on G13/G14 a revoke invalidates every user ASID before the unmap returns and marks the process "
          "(0x%08x, leaf 0x%llx, tlbi %u, marks %ld detail %lu)",
          su, (unsigned long long)twin_get(t1, 0), model.tlbi, (long)mb, (unsigned long)db);
}

/* ---- ruling 8: the real UPDATE_PAGE_TABLE path, through BuildPagingBuffer -- */

#define U_LEAF_VA UINT64_C(0x200000000)        /* a leaf table's base: 32 MiB aligned, below the J813 driver range */
#define U_LEAF_PA UINT64_C(0x3c200000)         /* VidMm's leaf page (vidmm_table_page) */
#define U_ROOT_PA UINT64_C(0x3c100000)         /* A's root page (vidmm_table_page2) */
#define U_DIR_PA UINT64_C(0x3c300000)          /* B's directory page (vidmm_table_page3) */
#define U_FRAME_MASK UINT64_C(0x0000ffffffffc000)

static DXGK_PTE u_ptes[8192];
static uint8_t vidmm_table_page3[16384] __attribute__((aligned(16384)));

/* VidMm's UPDATE_PAGE_TABLE, CPU_VIRTUAL, through the real dispatcher. */
static NTSTATUS vidmm_update(UINT level, UINT flags, UINT start, UINT count, UINT64 va, HANDLE alloc,
                             PAGXW_PROCESS process, void *table_page, UINT64 protection)
{
    DXGKARG_BUILDPAGINGBUFFER a;

    memset(&a, 0, sizeof(a));
    a.Operation = DXGK_OPERATION_UPDATE_PAGE_TABLE;
    a.UpdatePageTable.PageTableLevel = level;
    a.UpdatePageTable.UpdateMode = DXGK_PAGETABLEUPDATE_CPU_VIRTUAL;
    a.UpdatePageTable.PageTableAddress.CpuVirtual = table_page;
    a.UpdatePageTable.pPageTableEntries = u_ptes;
    a.UpdatePageTable.StartIndex = start;
    a.UpdatePageTable.NumPageTableEntries = count;
    memcpy(&a.UpdatePageTable.Flags, &flags, sizeof(flags));   /* the header's struct has no Value */
    a.UpdatePageTable.FirstPteVirtualAddress = va;
    a.UpdatePageTable.hAllocation = alloc;
    a.UpdatePageTable.hProcess = process;
    a.UpdatePageTable.DriverProtection = protection;
    return paging(&a);
}

/* A leaf DXGK_PTE naming one 4 KiB aperture page. */
static DXGK_PTE aperture_pte(SIZE_T page)
{
    DXGK_PTE p;
    memset(&p, 0, sizeof(p));
    p.Valid = 1;
    p.Segment = AGXW_SEGMENT_APERTURE;
    p.PageAddress = page;
    return p;
}

static void u_ptes_aperture(SIZE_T first)
{
    memset(u_ptes, 0, sizeof(u_ptes));
    for (unsigned i = 0; i < 4u; i++)
        u_ptes[i] = aperture_pte(first + i);
}

static PAGXW_PAGE_TABLE_SHADOW twin_of(uint64_t canonical, HANDLE owner)
{
    for (unsigned i = 0; i < SHADOWS; i++)
        if (shadows[i].InUse && shadows[i].CanonicalPhysicalAddress == canonical &&
            (owner == NULL || shadows[i].OwnerProcess == owner))
            return &shadows[i];
    return NULL;
}

static uint64_t page_get(const uint8_t *page, unsigned index)
{
    uint64_t e;
    memcpy(&e, page + index * 8u, sizeof(e));
    return e;
}

static int leaf_names(uint64_t entry, uintptr_t alloc, SIZE_T page)
{
    return (entry & 1u) != 0u &&
           (entry & U_FRAME_MASK) == (((uint64_t)backing_pfn(alloc, page) << PAGE_SHIFT) & U_FRAME_MASK);
}

/* Entries of a 16 KiB page that are not zero, outside [first, first + count). */
static unsigned nonzero_outside(const uint8_t *page, unsigned first, unsigned count)
{
    unsigned n = 0;
    for (unsigned i = 0; i < 2048u; i++)
        if ((i < first || i >= first + count) && page_get(page, i) != 0u) n++;
    return n;
}

/* B's new leaf table at U_LEAF_VA, initialised by VidMm (InitialUpdate,
 * Repeat, one invalid PTE over all 8,192 logical entries), then X's four
 * aperture pages at `first` mapped at entry 0. */
static PAGXW_PAGE_TABLE_SHADOW u_leaf_mapped(HANDLE x, SIZE_T first, NTSTATUS *si, NTSTATUS *su)
{
    memset(vidmm_table_page, 0x5a, sizeof(vidmm_table_page));     /* a fresh page holds anything */
    model_add_cpu_page(vidmm_table_page, U_LEAF_PA);
    memset(u_ptes, 0, sizeof(u_ptes));
    *si = vidmm_update(0, 0x3u, 0, 8192u, U_LEAF_VA, NULL, &proc, vidmm_table_page, 0);
    u_ptes_aperture(first);
    *su = vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA, x, &proc, vidmm_table_page, 0);
    return twin_of(U_LEAF_PA, &proc);
}

static void u_update_path(void)
{
    NTSTATUS sm, si, su, sn, sa, sy, sd, sr, sx;
    PAGXW_PAGE_TABLE_SHADOW t, rt, dt;
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302;
    const uint32_t n1 = agxw_page_table_entry_count(1u), n2 = agxw_page_table_entry_count(2u);
    uint64_t leaf;
    ULONG d = 0;
    LONG m;

    /* A14, A15: the commit records the leaf; the unmap revokes it; the old offsets do not bring it back. */
    begin("A", "u1_update_commit_then_unmap_revokes");
    A.ProcessList = &proc;
    proc.NumPasid = 1u;
    model_add_allocation(x);
    sm = vidmm_map(&dev, x, 20000, 4, 0, NULL);
    t = u_leaf_mapped(x, 20000, &si, &su);
    leaf = t ? twin_get(t, 0) : 0u;
    CHECK(sm == 0 && si == 0 && su == 0 && t != NULL && leaf_names(leaf, (uintptr_t)x, 0) &&
          page_get(vidmm_table_page, 0) == leaf && nonzero_outside(vidmm_table_page, 0, 1) == 0u &&
          (t->LeafFrameBloom & AgxwFrameBloomBit(AgxwUatEntryFrame(leaf))) != 0u,
          "the real UPDATE commit writes X's leaf into the twin and VidMm's copy alike and records it in the "
          "twin's frame summary (0x%08x 0x%08x 0x%08x, leaf 0x%llx, copy 0x%llx)", sm, si, su,
          (unsigned long long)leaf, (unsigned long long)page_get(vidmm_table_page, 0));
    sn = vidmm_unmap(&dev, x, 20000, 4);                  /* no invalidating UPDATE first */
    m = process_marks(&d);
#if defined(HARNESS_AGX3_REVOKE_PTE_NOTE) && HARNESS_AGX3_REVOKE_PTE_NOTE
    CHECK(sn == 0 && t != NULL && twin_get(t, 0) == 0u && A.PagingRevokedLeaves == 1 && model.g17_flush_notes >= 1u &&
          model_pte_changes_of(&proc) == 1u && m == 0,
          "the unmap revokes the leaf the commit wrote, flushes, and notes PTE change on B without poisoning "
          "(0x%08x, leaf 0x%llx, revoked %ld, pte notes %u, marks %ld)", sn,
          t ? (unsigned long long)twin_get(t, 0) : 0ull, (long)A.PagingRevokedLeaves,
          model_pte_changes_of(&proc), (long)m);
#else
    CHECK(sn == 0 && t != NULL && twin_get(t, 0) == 0u && A.PagingRevokedLeaves == 1 && model.g17_flush_notes >= 1u &&
          m == 1 && d == AGXW_RULE_A_DETAIL_REVOKED,
          "the unmap revokes the leaf the commit wrote, flushes, and marks B (0x%08x, leaf 0x%llx, revoked %ld, "
          "marks %ld detail %lu)", sn, t ? (unsigned long long)twin_get(t, 0) : 0ull, (long)A.PagingRevokedLeaves,
          (long)m, (unsigned long)d);
#endif
    u_ptes_aperture(20000);
    sa = vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA, x, &proc, vidmm_table_page, 0);
    leaf = t ? twin_get(t, 0) : 0u;
    CHECK(legal_answer(sa) && t != NULL && !leaf_names(leaf, (uintptr_t)x, 0) &&
          !leaf_names(page_get(vidmm_table_page, 0), (uintptr_t)x, 0),
          "an UPDATE naming the unmapped offsets again never makes a leaf of the old page, and Windows gets "
          "success (0x%08x, leaf 0x%llx)", sa, (unsigned long long)leaf);

    /* A4: a dropped UPDATE that moves a valid leaf leaves it invalid, not old. */
    begin("A", "u5_dropped_move_invalidates_leaf");
    A.ProcessList = &proc;
    proc.NumPasid = 1u;
    model_add_allocation(x);
    model_add_allocation(y);
    sm = vidmm_map(&dev, x, 20000, 4, 0, NULL);
    sy = vidmm_map(&dev, y, 20100, 4, 0, NULL);
    t = u_leaf_mapped(x, 20000, &si, &su);
    u_ptes_aperture(20100);                                 /* to Y's pages, with an unknown protection bit */
    sd = vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA, y, &proc, vidmm_table_page, UINT64_C(1) << 62);
    m = process_marks(&d);
    CHECK(sm == 0 && sy == 0 && si == 0 && su == 0 && sd == 0 && t != NULL && twin_get(t, 0) == 0u &&
          page_get(vidmm_table_page, 0) == 0u && m == 1 && A.PagingDroppedUpdates == 1 && model.drop_journal == 1u,
          "a refused move of a valid leaf is dropped: the leaf invalid in the twin and VidMm's copy, B marked, "
          "the drop journalled, success (0x%08x, leaf 0x%llx, copy 0x%llx, marks %ld detail %lu)", sd,
          t ? (unsigned long long)twin_get(t, 0) : 0ull, (unsigned long long)page_get(vidmm_table_page, 0), (long)m,
          (unsigned long)d);

    /* B23: a directory entry with no twin to be had, through the whole path. */
    begin("B", "u2_update_directory_entry_no_twin");
    A.ProcessList = &proc;
    proc.NumPasid = 1u;
    model_add_allocation(x);
    sm = vidmm_map(&dev, x, 20000, 4, 0, NULL);
    t = u_leaf_mapped(x, 20000, &si, &su);                  /* B's leaf table: its twin exists */
    memset(vidmm_table_page3, 0x5a, sizeof(vidmm_table_page3));
    model_add_cpu_page(vidmm_table_page3, U_DIR_PA);
    memset(u_ptes, 0, sizeof(u_ptes));
    sx = vidmm_update(1, 0x3u, 0, n1, 0, NULL, &proc, vidmm_table_page3, 0);   /* the directory's InitialUpdate */
    dt = twin_of(U_DIR_PA, &proc);
    reserve_exhaust();                                      /* no record for another twin */
    memset(u_ptes, 0, sizeof(u_ptes));
    u_ptes[0] = table_pte(0, UINT64_C(0x3d000000));         /* a table page with no twin */
    u_ptes[1] = table_pte(0, U_LEAF_PA);                    /* B's leaf table */
    sd = vidmm_update(1, 0x0u, 0, 2u, 0, NULL, &proc, vidmm_table_page3, 0);
    m = process_marks(&d);
    CHECK(sm == 0 && si == 0 && su == 0 && sx == 0 && t != NULL && dt != NULL && sd == 0 && twin_get(dt, 0) == 0u &&
          page_get(vidmm_table_page3, 0) == 0u &&
          table_entry_names(twin_get(dt, 1), (uint64_t)t->HardwarePhysicalAddress.QuadPart) &&
          page_get(vidmm_table_page3, 1) == twin_get(dt, 1) && m == 1 && d == AGXW_RULE_B_DETAIL_TABLE_ENTRY,
          "through BuildPagingBuffer the entry with no twin to be had is written invalid in the twin and VidMm's "
          "copy, the entry beside it names B's leaf twin, B is marked once (detail %lu), Windows gets success "
          "(0x%08x 0x%08x, entries 0x%llx 0x%llx, marks %ld)", (unsigned long)d, sx, sd,
          dt ? (unsigned long long)twin_get(dt, 0) : 0ull, dt ? (unsigned long long)twin_get(dt, 1) : 0ull, (long)m);

    /* B24: the InitialUpdate's clear of VidMm's page, and no clear on a non-initial update. */
    begin("B", "u3_initial_update_clears_vidmm_page");
    A.ProcessList = &proc;
    proc.NumPasid = 1u;
    model_add_allocation(x);
    model_add_allocation(y);
    sm = vidmm_map(&dev, x, 20000, 4, 0, NULL);
    sy = vidmm_map(&dev, y, 20100, 4, 0, NULL);
    memset(vidmm_table_page, 0xcd, sizeof(vidmm_table_page));  /* A's entries, still in the recycled page */
    model_add_cpu_page(vidmm_table_page, U_LEAF_PA);
    u_ptes_aperture(20000);
    si = vidmm_update(0, 0x2u, 4u, 4u, U_LEAF_VA + 4u * 4096u, x, &proc, vidmm_table_page, 0);  /* entry 1 only */
    t = twin_of(U_LEAF_PA, &proc);
    CHECK(sm == 0 && sy == 0 && si == 0 && t != NULL && leaf_names(twin_get(t, 1), (uintptr_t)x, 0) &&
          page_get(vidmm_table_page, 1) == twin_get(t, 1) && nonzero_outside(vidmm_table_page, 1, 1) == 0u &&
          nonzero_outside((const uint8_t *)t->HardwareCpuAddress, 1, 1) == 0u,
          "B's InitialUpdate of the recycled page writes entry 1 as asked and leaves no other entry of A's in "
          "VidMm's page or the twin (0x%08x, VidMm's page %u, twin %u other entries)", si,
          nonzero_outside(vidmm_table_page, 1, 1), t ? nonzero_outside((const uint8_t *)t->HardwareCpuAddress, 1, 1) : 0u);
    /* VidMm evicts the table and restores it at another page for the same process: a non-initial UPDATE. */
    memcpy(vidmm_table_page2, vidmm_table_page, sizeof(vidmm_table_page2));
    model_add_cpu_page(vidmm_table_page2, U_ROOT_PA);
    u_ptes_aperture(20100);
    su = vidmm_update(0, 0x0u, 8u, 4u, U_LEAF_VA + 8u * 4096u, y, &proc, vidmm_table_page2, 0);  /* entry 2 */
    rt = twin_of(U_ROOT_PA, &proc);
    CHECK(su == 0 && rt != NULL && rt != t && leaf_names(twin_get(rt, 1), (uintptr_t)x, 0) &&
          leaf_names(twin_get(rt, 2), (uintptr_t)y, 0) && page_get(vidmm_table_page2, 1) == twin_get(rt, 1) &&
          page_get(vidmm_table_page2, 2) == twin_get(rt, 2),
          "a non-initial UPDATE of the restored table keeps entry 1 (no clear) and writes entry 2 (0x%08x, "
          "entries 0x%llx 0x%llx)", su, rt ? (unsigned long long)twin_get(rt, 1) : 0ull,
          rt ? (unsigned long long)twin_get(rt, 2) : 0ull);

    begin("B", "j813_split_initial_leaf_preserves_render_surface");
    A.ProcessList = &proc;
    proc.NumPasid = 1u;
    model_add_allocation(x);
    model_add_allocation(y);
    sm = vidmm_map(&dev, x, 20000, 4, 0, NULL);
    sy = vidmm_map(&dev, y, 20100, 4, 0, NULL);
    memset(vidmm_table_page, 0xcd, sizeof(vidmm_table_page));
    model_add_cpu_page(vidmm_table_page, U_LEAF_PA);
    u_ptes_aperture(20000);
    si = vidmm_update(0, 2u, 912u, 4u, U_LEAF_VA + 228u * 16384u, x, &proc, vidmm_table_page, 0);
    t = twin_of(U_LEAF_PA, &proc);
    memset(u_ptes, 0, sizeof(u_ptes));
    sn = vidmm_update(0, 2u, 0u, 912u, U_LEAF_VA, NULL, &proc, vidmm_table_page, 0);
    u_ptes_aperture(20100);
    su = vidmm_update(0, 0u, 892u, 4u, U_LEAF_VA + 223u * 16384u, y, &proc, vidmm_table_page, 0);
    CHECK(sm == 0 && sy == 0 && si == 0 && sn == 0 && su == 0 && t &&
          leaf_names(twin_get(t, 223), (uintptr_t)y, 0) && leaf_names(twin_get(t, 228), (uintptr_t)x, 0) &&
          page_get(vidmm_table_page, 228) == twin_get(t, 228) && twin_get(t, 224) == 0,
          "initial prefix clear preserves the texture in the walked table, primary maps below the guard "
          "(primary %llx texture %llx canonical %llx)", t ? (unsigned long long)twin_get(t, 223) : 0ull,
          t ? (unsigned long long)twin_get(t, 228) : 0ull, (unsigned long long)page_get(vidmm_table_page, 228));
    memset(u_ptes, 0, sizeof(u_ptes));
    sd = vidmm_update(0, 0u, 912u, 4u, U_LEAF_VA + 228u * 16384u, NULL, &proc, vidmm_table_page, 0);
    CHECK(sd == 0 && t && twin_get(t, 228) == 0 && page_get(vidmm_table_page, 228) == 0 &&
          leaf_names(twin_get(t, 223), (uintptr_t)y, 0), "an explicit texture invalidation preserves the primary");

    /* B25: the root publish records the owner; another process's entry naming it is written invalid. */
    begin("B", "u4_update_root_records_owner");
    A.ProcessList = &proc;
    two_processes();                                        /* B -> A; A has no device */
    proc.NumPasid = 1u;
    memset(vidmm_table_page2, 0x5a, sizeof(vidmm_table_page2));
    model_add_cpu_page(vidmm_table_page2, U_ROOT_PA);
    memset(u_ptes, 0, sizeof(u_ptes));
    sr = vidmm_update(2, 0x3u, 0, n2, 0, NULL, &procA, vidmm_table_page2, 0);   /* A's root, InitialUpdate */
    rt = twin_of(U_ROOT_PA, &procA);
    CHECK(sr == 0 && rt != NULL && procA.RootPhysicalAddress == (uint64_t)rt->HardwarePhysicalAddress.QuadPart &&
          rt->OwnerProcess == &procA && ROOT_OWNER_IS(rt, &procA),
          "a level-2 UPDATE publishes A's root and records A as the root twin's owner (0x%08x, root 0x%llx)", sr,
          (unsigned long long)procA.RootPhysicalAddress);
    memset(vidmm_table_page3, 0x5a, sizeof(vidmm_table_page3));
    model_add_cpu_page(vidmm_table_page3, U_DIR_PA);
    memset(u_ptes, 0, sizeof(u_ptes));
    sx = vidmm_update(1, 0x3u, 0, n1, 0, NULL, &proc, vidmm_table_page3, 0);
    dt = twin_of(U_DIR_PA, &proc);
    memset(u_ptes, 0, sizeof(u_ptes));
    u_ptes[0] = table_pte(0, U_ROOT_PA);                    /* B's entry names A's root page */
    sd = vidmm_update(1, 0x0u, 0, 1u, 0, NULL, &proc, vidmm_table_page3, 0);
    t = dt ? shadow_by_hardware(twin_get(dt, 0) & U_FRAME_MASK) : NULL;
    m = process_marks(&d);
    CHECK(sx == 0 && sd == 0 && dt != NULL && rt != NULL && t != NULL && t != rt && t->OwnerProcess == &proc &&
          twin_zero(t) && page_get(vidmm_table_page3, 0) == twin_get(dt, 0) && rt->InUse &&
          rt->OwnerProcess == &procA && ROOT_OWNER_IS(rt, &procA) &&
          procA.RootPhysicalAddress == (uint64_t)rt->HardwarePhysicalAddress.QuadPart && m == 0,
          "B's directory entry naming A's root page names B's own fresh, empty twin, never A's root; A's root twin "
          "is kept (not reclaimed, A without devices) with its owner and record (0x%08x 0x%08x, entry 0x%llx, "
          "A's root 0x%llx)", sx, sd, dt ? (unsigned long long)twin_get(dt, 0) : 0ull,
          (unsigned long long)procA.RootPhysicalAddress);

    /* B25 (B16 through the UPDATE path): a lookup with no process finds any owner, A's root among them. */
    begin("B", "u4b_system_directory_names_root");
    A.ProcessList = &proc;
    two_processes();
    proc.NumPasid = 1u;
    memset(vidmm_table_page2, 0x5a, sizeof(vidmm_table_page2));
    model_add_cpu_page(vidmm_table_page2, U_ROOT_PA);
    memset(u_ptes, 0, sizeof(u_ptes));
    sr = vidmm_update(2, 0x3u, 0, n2, 0, NULL, &procA, vidmm_table_page2, 0);
    rt = twin_of(U_ROOT_PA, &procA);
    memset(vidmm_table_page3, 0x5a, sizeof(vidmm_table_page3));
    model_add_cpu_page(vidmm_table_page3, U_DIR_PA);
    memset(u_ptes, 0, sizeof(u_ptes));
    sx = vidmm_update(1, 0x3u, 0, n1, 0, NULL, NULL, vidmm_table_page3, 0);   /* the system process's directory */
    dt = twin_of(U_DIR_PA, NULL);
    memset(u_ptes, 0, sizeof(u_ptes));
    u_ptes[0] = table_pte(0, U_ROOT_PA);
    sd = vidmm_update(1, 0x0u, 0, 1u, 0, NULL, NULL, vidmm_table_page3, 0);
    CHECK(sr == 0 && sx == 0 && sd == 0 && rt != NULL && dt != NULL && twin_get(dt, 0) == 0u &&
          page_get(vidmm_table_page3, 0) == 0u && rt->InUse && ROOT_OWNER_IS(rt, &procA) &&
          A.PagingDroppedUpdates == 1,
          "a system-process directory entry naming A's root page is written invalid (never A's root twin) and "
          "counted, success (0x%08x 0x%08x 0x%08x, entry 0x%llx, counted %ld)", sr, sx, sd,
          dt ? (unsigned long long)twin_get(dt, 0) : 0ull, (long)A.PagingDroppedUpdates);
}


/* ---- the reserve diagnostics (the reserve stays 4,096) ----------------- */

#ifdef AGXW_PAGING_EVIDENCE_TWINS
#define TWIN_EVIDENCE_PENDING() ((A.PagingEvidencePending & AGXW_PAGING_EVIDENCE_TWINS) != 0)
#else
#define TWIN_EVIDENCE_PENDING() 0
#endif

static uint8_t u_page4[16384] __attribute__((aligned(16384)));
static uint8_t u_page5[16384] __attribute__((aligned(16384)));
#define U_P4_PA UINT64_C(0x3c400000)
#define U_P5_PA UINT64_C(0x3c500000)

/* Each process's count equals the live twins it owns (B27). */
static int twin_counts_agree(void)
{
    unsigned b = 0, a = 0;
    for (unsigned i = 0; i < SHADOWS; i++) {
        if (!shadows[i].InUse) continue;
        if (shadows[i].OwnerProcess == &proc) b++;
        if (shadows[i].OwnerProcess == &procA) a++;
    }
    return proc.PageTableTwins == b && procA.PageTableTwins == a;
}

static void b_reserve_diagnostics(void)
{
    NTSTATUS s[8];
    const uint32_t n1 = agxw_page_table_entry_count(1u), n2 = agxw_page_table_entry_count(2u);
    int agree1, agree2, agree3;
    LONG high1, in_use2, high2, exhaustions;

    begin("B", "b10_reserve_diagnostics");
    A.ProcessList = &proc;
    two_processes();                                   /* B -> A; A has no device */
    proc.NumPasid = 1u;
    proc.OwnerProcessId = (HANDLE)0x1234;
    procA.OwnerProcessId = (HANDLE)0x5678;
    memset(vidmm_table_page, 0, sizeof(vidmm_table_page));
    memset(vidmm_table_page2, 0, sizeof(vidmm_table_page2));
    memset(vidmm_table_page3, 0, sizeof(vidmm_table_page3));
    memset(u_page4, 0, sizeof(u_page4));
    memset(u_page5, 0, sizeof(u_page5));
    model_add_cpu_page(vidmm_table_page, U_LEAF_PA);
    model_add_cpu_page(vidmm_table_page2, U_ROOT_PA);
    model_add_cpu_page(vidmm_table_page3, U_DIR_PA);
    model_add_cpu_page(u_page4, U_P4_PA);
    model_add_cpu_page(u_page5, U_P5_PA);
    memset(u_ptes, 0, sizeof(u_ptes));
    /* B: a leaf, a directory and a root; A: a leaf. */
    s[0] = vidmm_update(0, 0x3u, 0, 8192u, U_LEAF_VA, NULL, &proc, vidmm_table_page, 0);
    s[1] = vidmm_update(1, 0x3u, 0, n1, 0, NULL, &proc, vidmm_table_page3, 0);
    s[2] = vidmm_update(2, 0x3u, 0, n2, 0, NULL, &proc, vidmm_table_page2, 0);
    s[3] = vidmm_update(0, 0x3u, 0, 8192u, U_LEAF_VA + (UINT64_C(32) << 20), NULL, &procA, u_page4, 0);
    /* VidMm's own table (no process), then B's update of it: B claims it. */
    s[4] = vidmm_update(0, 0x3u, 0, 8192u, U_LEAF_VA + (UINT64_C(64) << 20), NULL, NULL, u_page5, 0);
    s[5] = vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA + (UINT64_C(64) << 20), NULL, &proc, u_page5, 0);
    agree1 = twin_counts_agree();
    high1 = A.PageTableTwinReserveHighWater;
    CHECK(s[0] == 0 && s[1] == 0 && s[2] == 0 && s[3] == 0 && s[4] == 0 && s[5] == 0 && agree1 &&
          proc.PageTableTwins == 4u && proc.PageTableTwinHighWater == 4u && procA.PageTableTwins == 1u &&
          procA.PageTableTwinHighWater == 1u && high1 == 5 && A.PageTableTwinProcessHighWater == 4 &&
          A.PageTableTwinProcessHighWaterPid == 0x1234,
          "each process's twins and high-water follow what it owns, an unowned twin B claims counts for B, and "
          "the adapter keeps the reserve's high-water and the largest process high-water with its id (B %u/%u, "
          "A %u/%u, adapter %ld, process max %ld pid 0x%llx, agree %d)", proc.PageTableTwins,
          proc.PageTableTwinHighWater, procA.PageTableTwins, procA.PageTableTwinHighWater, (long)high1,
          (long)A.PageTableTwinProcessHighWater, (unsigned long long)A.PageTableTwinProcessHighWaterPid, agree1);
    /* B's directory entry names A's dropped leaf page: A's twin is reclaimed, B gets its own. */
    memset(u_ptes, 0, sizeof(u_ptes));
    u_ptes[0] = table_pte(0, U_P4_PA);
    s[6] = vidmm_update(1, 0x0u, 0, 1u, 0, NULL, &proc, vidmm_table_page3, 0);
    agree2 = twin_counts_agree();
    in_use2 = A.PageTableTwinReserveInUse;
    high2 = A.PageTableTwinReserveHighWater;
    CHECK(s[6] == 0 && agree2 && procA.PageTableTwins == 0u && procA.PageTableTwinHighWater == 1u &&
          proc.PageTableTwins == 5u && proc.PageTableTwinHighWater == 5u && in_use2 == 5 && high2 == 6,
          "a reclaim moves the count from A to B, the high-waters stay at their peaks (B %u/%u, A %u/%u, in use "
          "%ld, adapter high-water %ld, agree %d)", proc.PageTableTwins, proc.PageTableTwinHighWater,
          procA.PageTableTwins, procA.PageTableTwinHighWater, (long)in_use2, (long)high2, agree2);
    /* The reserve exhausted: B's next new table gets no twin. */
    reserve_exhaust();
    memset(u_ptes, 0, sizeof(u_ptes));
    u_ptes[0] = table_pte(0, UINT64_C(0x3d000000));      /* entry 1 (the entries start at StartIndex) */
    s[7] = vidmm_update(1, 0x0u, 1, 1u, 0, NULL, &proc, vidmm_table_page3, 0);
    agree3 = twin_counts_agree();
    exhaustions = A.PageTableTwinReserveExhaustions;
    CHECK(s[7] == 0 && agree3 && exhaustions == 1 && A.PageTableTwinExhaustionPid == 0x1234 &&
          A.PageTableTwinExhaustionProcessTwins == 5 && model.twin_journal == 1u && model.twin_journal_pid == 0x1234u &&
          model.twin_journal_twins == 5u && model.twin_journal_in_use == 5u && TWIN_EVIDENCE_PENDING(),
          "the exhaustion is recorded with the process that met it (its id and its twins) and journalled, and the "
          "diagnostics part is due (exhaustions %ld, pid 0x%llx, twins %ld, journal %u pid 0x%llx twins %lu "
          "in use %lu, evidence %d)", (long)exhaustions, (unsigned long long)A.PageTableTwinExhaustionPid,
          (long)A.PageTableTwinExhaustionProcessTwins, model.twin_journal,
          (unsigned long long)model.twin_journal_pid, (unsigned long)model.twin_journal_twins,
          (unsigned long)model.twin_journal_in_use, TWIN_EVIDENCE_PENDING());
}


/* ---- A13: a twin built from VidMm's page (first sight, restore) -------- */

#ifndef AGXW_RULE_A_DETAIL_REBUILD
#define AGXW_RULE_A_DETAIL_REBUILD 28u
#endif

/* B's leaf table with X at entry 0 and Y at entry 1, then VidMm's restore of
 * it at another page (a copy of VidMm's page) and a non-initial UPDATE of
 * entry 2 there (Z's pages): the new twin is built from VidMm's page. */
static PAGXW_PAGE_TABLE_SHADOW a13_restore(HANDLE x, HANDLE y, HANDLE z, BOOLEAN unmap_x, NTSTATUS *s, uint64_t *pre0,
                                           uint64_t *pre1)
{
    PAGXW_PAGE_TABLE_SHADOW t;

    s[0] = vidmm_map(&dev, x, 20000, 4, 0, NULL);
    s[1] = vidmm_map(&dev, y, 20100, 4, 0, NULL);
    s[2] = vidmm_map(&dev, z, 20200, 4, 0, NULL);
    t = u_leaf_mapped(x, 20000, &s[3], &s[4]);
    u_ptes_aperture(20100);
    s[5] = vidmm_update(0, 0x0u, 4u, 4u, U_LEAF_VA + 4u * 4096u, y, &proc, vidmm_table_page, 0);
    s[6] = unmap_x ? vidmm_unmap(&dev, x, 20000, 4) : STATUS_SUCCESS;   /* no invalidating UPDATE first */
    memcpy(vidmm_table_page2, vidmm_table_page, sizeof(vidmm_table_page2));   /* VidMm's restore */
    model_add_cpu_page(vidmm_table_page2, U_ROOT_PA);
    *pre0 = page_get(vidmm_table_page2, 0);
    *pre1 = page_get(vidmm_table_page2, 1);
    u_ptes_aperture(20200);
    s[7] = vidmm_update(0, 0x0u, 8u, 4u, U_LEAF_VA + 8u * 4096u, z, &proc, vidmm_table_page2, 0);
    (void)t;
    return twin_of(U_ROOT_PA, &proc);
}

static int all_success(const NTSTATUS *s, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        if (s[i] != STATUS_SUCCESS) return 0;
    return 1;
}

static void a_rebuild(void)
{
    NTSTATUS s[8];
    PAGXW_PAGE_TABLE_SHADOW nt, lt, rt, dt;
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302, z = (HANDLE)0x1303;
    uint64_t pre0 = 0, pre1 = 0;
    ULONG d = 0;
    LONG m;

    begin("A", "a13_revoked_leaf_not_rebuilt");
    A.ProcessList = &proc;
    proc.NumPasid = 1u;
    model_add_allocation(x);
    model_add_allocation(y);
    model_add_allocation(z);
    nt = a13_restore(x, y, z, TRUE, s, &pre0, &pre1);
    m = process_marks(&d);
    CHECK(all_success(s, 8) && leaf_names(pre0, (uintptr_t)x, 0) && nt != NULL && twin_get(nt, 0) == 0u &&
          leaf_names(twin_get(nt, 1), (uintptr_t)y, 0) && leaf_names(twin_get(nt, 2), (uintptr_t)z, 0),
          "after revoke, evict, restore and rebuild, no leaf of the unmapped range is valid in the new twin; the "
          "neighbour's leaf and the new one are (VidMm's restored copy named X: %d; entries 0x%llx 0x%llx 0x%llx)",
          leaf_names(pre0, (uintptr_t)x, 0), nt ? (unsigned long long)twin_get(nt, 0) : 0ull,
          nt ? (unsigned long long)twin_get(nt, 1) : 0ull, nt ? (unsigned long long)twin_get(nt, 2) : 0ull);
#if defined(HARNESS_AGX3_REVOKE_PTE_NOTE) && HARNESS_AGX3_REVOKE_PTE_NOTE
    CHECK(A.PagingRebuildInvalidatedEntries == 1 && model_pte_changes_of(&proc) == 2u && m == 1 &&
          d == AGXW_RULE_A_DETAIL_REBUILD && page_get(vidmm_table_page2, 0) == 0u &&
          page_get(vidmm_table_page2, 1) == pre1,
          "the entry is counted, B received the revoke+rebuild PTE-change notes and the rebuild mark, and VidMm's "
          "copy now says what the twin says (counted %ld, pte notes %u, marks %ld detail %lu, copy 0x%llx)",
          (long)A.PagingRebuildInvalidatedEntries, model_pte_changes_of(&proc), (long)m, (unsigned long)d,
          (unsigned long long)page_get(vidmm_table_page2, 0));
#else
    CHECK(A.PagingRebuildInvalidatedEntries == 1 && m == 2 && page_get(vidmm_table_page2, 0) == 0u &&
          page_get(vidmm_table_page2, 1) == pre1,
          "the entry is counted, B is marked again (the revoke, then the rebuild), and VidMm's copy now says what "
          "the twin says (counted %ld, marks %ld, copy 0x%llx)", (long)A.PagingRebuildInvalidatedEntries, (long)m,
          (unsigned long long)page_get(vidmm_table_page2, 0));
#endif

    begin("A", "a13b_rebuild_under_revocation");
    A.ProcessList = &proc;
    proc.NumPasid = 1u;
    model_add_allocation(x);
    model_add_allocation(y);
    model_add_allocation(z);
    /* An unmap of Y's range is waiting on the display: Y's pages are under revocation. */
    A.DisplayRevokeFirstPage = 20100;
    A.DisplayRevokePages = 4;
    A.DisplayRevokeActive = 1;
    nt = a13_restore(x, y, z, FALSE, s, &pre0, &pre1);
    CHECK(all_success(s, 8) && leaf_names(pre1, (uintptr_t)y, 0) && nt != NULL &&
          leaf_names(twin_get(nt, 0), (uintptr_t)x, 0) && twin_get(nt, 1) == 0u &&
          A.PagingRebuildInvalidatedEntries == 1,
          "a twin built while a range is under revocation gets no leaf of it; a mapped neighbour's stays (entries "
          "0x%llx 0x%llx, counted %ld)", nt ? (unsigned long long)twin_get(nt, 0) : 0ull,
          nt ? (unsigned long long)twin_get(nt, 1) : 0ull, (long)A.PagingRebuildInvalidatedEntries);

    begin("B", "a13c_rebuilt_directory_resolved");
    A.ProcessList = &proc;
    two_processes();
    proc.NumPasid = 1u;
    memset(vidmm_table_page, 0, sizeof(vidmm_table_page));
    memset(vidmm_table_page2, 0, sizeof(vidmm_table_page2));
    model_add_cpu_page(vidmm_table_page, U_LEAF_PA);
    model_add_cpu_page(vidmm_table_page2, U_ROOT_PA);
    memset(u_ptes, 0, sizeof(u_ptes));
    s[0] = vidmm_update(0, 0x3u, 0, 8192u, U_LEAF_VA, NULL, &proc, vidmm_table_page, 0);        /* B's leaf */
    s[1] = vidmm_update(2, 0x3u, 0, agxw_page_table_entry_count(2u), 0, NULL, &procA, vidmm_table_page2, 0);
    lt = twin_of(U_LEAF_PA, &proc);
    rt = twin_of(U_ROOT_PA, &procA);
    /* B's directory as VidMm restores it: a pointer to B's leaf twin, one to
     * A's root twin, one to a page that is no twin. */
    memset(vidmm_table_page3, 0, sizeof(vidmm_table_page3));
    model_add_cpu_page(vidmm_table_page3, U_DIR_PA);
    if (lt != NULL && rt != NULL) {
        uint64_t e0 = (uint64_t)lt->HardwarePhysicalAddress.QuadPart | 0x3u;
        uint64_t e1 = (uint64_t)rt->HardwarePhysicalAddress.QuadPart | 0x3u;
        uint64_t e2 = UINT64_C(0x7ff00000) | 0x3u;
        memcpy(vidmm_table_page3 + 0 * 8, &e0, 8);
        memcpy(vidmm_table_page3 + 1 * 8, &e1, 8);
        memcpy(vidmm_table_page3 + 2 * 8, &e2, 8);
    }
    memset(u_ptes, 0, sizeof(u_ptes));
    s[2] = vidmm_update(1, 0x0u, 3u, 1u, 0, NULL, &proc, vidmm_table_page3, 0);   /* entry 3, invalid */
    dt = twin_of(U_DIR_PA, &proc);
    m = process_marks(&d);
    CHECK(s[0] == 0 && s[1] == 0 && s[2] == 0 && lt != NULL && rt != NULL && dt != NULL &&
          table_entry_names(twin_get(dt, 0), (uint64_t)lt->HardwarePhysicalAddress.QuadPart) &&
          twin_get(dt, 1) == 0u && twin_get(dt, 2) == 0u && A.PagingRebuildInvalidatedEntries == 2 && m == 1 &&
          d == AGXW_RULE_A_DETAIL_REBUILD,
          "a directory built from VidMm's page keeps the pointer to B's own table and gets neither A's root nor a "
          "page that is no twin; both counted, B marked (entries 0x%llx 0x%llx 0x%llx, counted %ld, marks %ld "
          "detail %lu)", dt ? (unsigned long long)twin_get(dt, 0) : 0ull, dt ? (unsigned long long)twin_get(dt, 1) : 0ull,
          dt ? (unsigned long long)twin_get(dt, 2) : 0ull, (long)A.PagingRebuildInvalidatedEntries, (long)m,
          (unsigned long)d);
}


/* ---- part 3, step 3: VIRTUAL_TRANSFER and VIRTUAL_FILL through the aperture */

static uint8_t u_page6[16384] __attribute__((aligned(16384)));
#define U_P6_PA UINT64_C(0x3c600000)

/* The paging process (B) with a whole hierarchy over U_LEAF_VA, built by
 * VidMm's UPDATEs: root -> directory -> leaf; X's four aperture pages at
 * leaf 0, Y's eight at leaves 1 and 2. */
static int v_tables(HANDLE x, HANDLE y)
{
    const struct ntasi_agx_uat_params *u = &AgxwHardwareProfile(&A)->uat;
    NTSTATUS s[8];
    unsigned r = ntasi_agx_uat_index(u, U_LEAF_VA, 1), d = ntasi_agx_uat_index(u, U_LEAF_VA, 2);

    A.ProcessList = &proc;
    proc.NumPasid = 1u;
    model.paging_process = &proc;
    model_add_allocation(x);
    model_add_allocation(y);
    memset(vidmm_table_page, 0, sizeof(vidmm_table_page));
    memset(vidmm_table_page3, 0, sizeof(vidmm_table_page3));
    memset(u_page6, 0, sizeof(u_page6));
    model_add_cpu_page(vidmm_table_page, U_LEAF_PA);
    model_add_cpu_page(vidmm_table_page3, U_DIR_PA);
    model_add_cpu_page(u_page6, U_P6_PA);
    s[0] = vidmm_map(&dev, x, 20000, 4, 0, NULL);
    s[1] = vidmm_map(&dev, y, 20100, 8, 0, NULL);
    memset(u_ptes, 0, sizeof(u_ptes));
    s[2] = vidmm_update(2, 0x3u, 0, agxw_page_table_entry_count(2u), 0, NULL, &proc, u_page6, 0);
    s[3] = vidmm_update(1, 0x3u, 0, agxw_page_table_entry_count(1u), 0, NULL, &proc, vidmm_table_page3, 0);
    s[4] = vidmm_update(0, 0x3u, 0, 8192u, U_LEAF_VA, NULL, &proc, vidmm_table_page, 0);
    memset(u_ptes, 0, sizeof(u_ptes));
    u_ptes[0] = table_pte(0, U_DIR_PA);
    s[5] = vidmm_update(2, 0x0u, r, 1u, 0, NULL, &proc, u_page6, 0);
    u_ptes[0] = table_pte(0, U_LEAF_PA);
    s[6] = vidmm_update(1, 0x0u, d, 1u, 0, NULL, &proc, vidmm_table_page3, 0);
    u_ptes_aperture(20000);
    s[7] = vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA, x, &proc, vidmm_table_page, 0);
    memset(u_ptes, 0, sizeof(u_ptes));
    for (unsigned i = 0; i < 8u; i++) u_ptes[i] = aperture_pte(20100 + i);
    if (vidmm_update(0, 0x0u, 4u, 8u, U_LEAF_VA + 16384u, y, &proc, vidmm_table_page, 0) != 0) return 0;
    return all_success(s, 8) && proc.RootPhysicalAddress != 0u;
}

static uint8_t *v_frame(uintptr_t alloc, SIZE_T page) { return model_frame_bytes(backing_pfn(alloc, page) >> 2); }

static NTSTATUS v_transfer(HANDLE alloc, UINT64 offset, UINT64 size, UINT64 src, UINT64 dst)
{
    DXGKARG_BUILDPAGINGBUFFER a;
    memset(&a, 0, sizeof(a));
    a.Operation = DXGK_OPERATION_VIRTUAL_TRANSFER;
    a.TransferVirtual.hAllocation = alloc;
    a.TransferVirtual.AllocationOffsetInBytes = offset;
    a.TransferVirtual.TransferSizeInBytes = size;
    a.TransferVirtual.SourceVirtualAddress = src;
    a.TransferVirtual.DestinationVirtualAddress = dst;
    a.TransferVirtual.TransferDirection = DXGK_MEMORY_TRANSFER_LOCAL_TO_SYSTEM;
    return paging(&a);
}

static NTSTATUS v_fill(HANDLE alloc, UINT64 offset, UINT64 size, UINT pattern, UINT64 dst)
{
    DXGKARG_BUILDPAGINGBUFFER a;
    memset(&a, 0, sizeof(a));
    a.Operation = DXGK_OPERATION_VIRTUAL_FILL;
    a.FillVirtual.hAllocation = alloc;
    a.FillVirtual.AllocationOffsetInBytes = offset;
    a.FillVirtual.FillSizeInBytes = size;
    a.FillVirtual.FillPattern = pattern;
    a.FillVirtual.DestinationVirtualAddress = dst;
    return paging(&a);
}

/* X's frame gets a known pattern, Y's two frames 0xee. */
static void v_bytes(HANDLE x, HANDLE y)
{
    uint8_t *fx = v_frame((uintptr_t)x, 0), *fy1 = v_frame((uintptr_t)y, 0), *fy2 = v_frame((uintptr_t)y, 4);
    for (unsigned i = 0; i < 16384u; i++) fx[i] = (uint8_t)(i * 7u + 3u);
    memset(fy1, 0xee, 16384);
    memset(fy2, 0xee, 16384);
}

static int v_untouched(const uint8_t *f, unsigned from, unsigned to)
{
    for (unsigned i = from; i < to; i++)
        if (f[i] != 0xee) return 0;
    return 1;
}

static int p8_all_bytes(const uint8_t *f, uint8_t b)
{
    for (unsigned i = 0; i < 16384u; i++) if (f[i] != b) return 0;
    return 1;
}

static void c_virtual_ops(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302;
    const UINT64 vx = U_LEAF_VA, vy1 = U_LEAF_VA + 16384u, vy2 = U_LEAF_VA + 32768u;
    uint8_t *fx, *fy1, *fy2;
    NTSTATUS s1, s2;
    int ok, same;

    begin("C", "c10_virtual_transfer_aperture");
    ok = v_tables(x, y);
    v_bytes(x, y);
    fx = v_frame((uintptr_t)x, 0); fy1 = v_frame((uintptr_t)y, 0); fy2 = v_frame((uintptr_t)y, 4);
    /* Part 8 (V1): both sides are Y's own pages; a side another allocation
     * maps is not established for the op (cases-178-paging.c). */
    {
        uint8_t first[16384];
        memcpy(first, fy1, sizeof(first));
        s1 = v_transfer(y, 0, 16384u, vy1, vy2);
        s2 = v_transfer(y, 100, 5000, vy2 + 100u, vy1 + 100u);
        same = ok && memcmp(fy2, first, 16384) == 0 && memcmp(fy1 + 100, first + 100, 5000) == 0;
    }
    (void)fx;
    CHECK(ok && s1 == 0 && s2 == 0 && same && model.local_virtual_ops == 0u,
          "a VIRTUAL_TRANSFER of an aperture allocation is a CPU copy between the pages the two GPU addresses name, "
          "exactly the bytes asked (tables %d, 0x%08x 0x%08x, bytes %d, local path %u)", ok, s1, s2, same,
          model.local_virtual_ops);

    begin("C", "c10b_virtual_fill_aperture");
    ok = v_tables(x, y);
    v_bytes(x, y);
    fy1 = v_frame((uintptr_t)y, 0); fy2 = v_frame((uintptr_t)y, 4);
    s1 = v_fill(y, 8, 20000, 0x11223344u, vy1 + 8u);
    same = ok && v_untouched(fy1, 0, 8) && v_untouched(fy2, 8 + 20000 - 16384, 16384);
    for (unsigned i = 0; same && i < 20000u; i++) {
        unsigned at = 8u + i;
        uint8_t b = at < 16384u ? fy1[at] : fy2[at - 16384u];
        if (b != (uint8_t)(0x11223344u >> (8u * (i & 3u)))) same = 0;
    }
    CHECK(ok && s1 == 0 && same,
          "a VIRTUAL_FILL of an aperture allocation writes the 32-bit pattern, bytes in order from the fill's first "
          "byte, across two pages and nothing beside (tables %d, 0x%08x, bytes %d)", ok, s1, same);

    begin("C", "c10c_virtual_op_leaves_on_mark");
    ok = v_tables(x, y);
    v_bytes(x, y);
    fy1 = v_frame((uintptr_t)y, 0);
    model.cpu_revoked[model_allocation_index(x)] = TRUE;   /* an unmap of X's pages revoked its users */
    s1 = v_transfer(x, 0, 16384u, vx, vy1);
    CHECK(ok && s1 == 0 && v_untouched(fy1, 0, 16384) && A.PagingVirtualOpsLeft == 1,
          "a VIRTUAL_TRANSFER that meets the allocation's revoked mark touches nothing, is counted, and Windows gets "
          "success (0x%08x, untouched %d, left %ld)", s1, v_untouched(fy1, 0, 16384), (long)A.PagingVirtualOpsLeft);

    begin("C", "c10d_virtual_op_range_under_revocation");
    ok = v_tables(x, y);
    v_bytes(x, y);
    fy1 = v_frame((uintptr_t)y, 0);
    A.DisplayRevokeFirstPage = 20100;
    A.DisplayRevokePages = 8;
    A.DisplayRevokeActive = 1;
    s1 = v_fill(y, 0, 16384u, 0u, vy1);
    CHECK(ok && s1 == 0 && v_untouched(fy1, 0, 16384) && A.PagingVirtualOpsLeft == 1,
          "a VIRTUAL_FILL of pages under revocation touches nothing, is counted, and Windows gets success "
          "(0x%08x, untouched %d, left %ld)", s1, v_untouched(fy1, 0, 16384), (long)A.PagingVirtualOpsLeft);

    begin("C", "c10e_virtual_op_unmapped_address");
    ok = v_tables(x, y);
    v_bytes(x, y);
    fy2 = v_frame((uintptr_t)y, 4);
    s1 = v_fill(y, 32768u - 8u, 16u, 0u, vy2 + 16384u - 8u);   /* runs into leaf 3, which maps nothing */
    /* Part 8 (b) and the coordinator's condition 2: not refused any more. A
     * range the tables do not give is not established: no byte moves through
     * them, and the fill is done through Y's own live pages instead (its 8
     * bytes in Y's second group; Y has no page 8 to write). */
    CHECK(ok && NT_SUCCESS(s1) && v_untouched(fy2, 0, 16384u - 8u) && fy2[16383] == 0u && A.PagingVirtualNoLeaf == 1,
          "a request whose GPU addresses run past what the paging process maps moves no byte through them and is "
          "done through the allocation's own live pages, never a failure (0x%08x, frame operations %u)", s1,
          model.frame_ops);

    begin("C", "c10f_virtual_transfer_overlap");
    ok = v_tables(x, y);
    v_bytes(x, y);
    fx = v_frame((uintptr_t)x, 0); fy1 = v_frame((uintptr_t)y, 0);
    {
        uint8_t before[16384];
        memcpy(before, fx, sizeof(before));
        s1 = v_transfer(x, 0, 16384u, vx, vx);                    /* the same bytes: nothing to do */
        same = memcmp(before, fx, sizeof(before)) == 0;
    }
    fy2 = v_frame((uintptr_t)y, 4);
    {
        /* Y's pages 8-11 at leaf 3, so a 32 KiB transfer from vy1 to vy2 has
         * both its sides mapped, by Y. */
        NTSTATUS m = vidmm_map(&dev, y, 20108, 4, 8, NULL);
        u_ptes_aperture(20108);
        if (m == 0) (void)vidmm_update(0, 0x0u, 12u, 4u, U_LEAF_VA + 3u * 16384u, y, &proc, vidmm_table_page, 0);
    }
    s2 = v_transfer(y, 0, 32768u, vy1, vy2);                      /* chunk 0 writes Y2, which chunk 1 reads */
    /* Part 8 (the coordinator's point 1, T11d): not refused any more. The op
     * is zero-and-mark: Y's live pieces of the range zero through the
     * backing, Y's owner marked, counted on its own. */
    {
        ULONG d = 0;
        CHECK(ok && s1 == 0 && same && NT_SUCCESS(s2) && p8_all_bytes(fy1, 0u) && p8_all_bytes(fy2, 0u) &&
                  A.PagingVirtualOverlapZeroMarked == 1 && process_marks(&d) > 0,
              "a transfer onto its own bytes is left as it is; one whose destination is another chunk's source is "
              "zero-and-mark, never refused (0x%08x 0x%08x, overlap %ld)", s1, s2,
              (long)A.PagingVirtualOverlapZeroMarked);
    }
}


/* ---- part 4, step 1: detail 185 past its bound (ruling 2) ------------- */

/* X at leaf 0 of B's leaf table, a writer of X's old binding whose GPU work
 * never completes; the UPDATE moving the leaf to Y. */
static NTSTATUS c_writer_update(PAGXW_PAGE_TABLE_SHADOW *t, NTSTATUS s[4], HANDLE x, HANDLE y)
{
    A.ProcessList = &proc;
    proc.NumPasid = 1u;
    model_add_allocation(x);
    model_add_allocation(y);
    s[0] = vidmm_map(&dev, x, 20000, 4, 0, NULL);
    s[1] = vidmm_map(&dev, y, 20100, 4, 0, NULL);
    *t = u_leaf_mapped(x, 20000, &s[2], &s[3]);
    model.shadow_writer = TRUE;
    model.gate_never = TRUE;
    u_ptes_aperture(20100);
    return vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA, y, &proc, vidmm_table_page, 0);
}

static void c_shadow_writer(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302;
    PAGXW_PAGE_TABLE_SHADOW t;
    NTSTATUS s[4], sm;

    /* C59: the gate held past its bound. */
    begin("C", "c12_update_gate_past_bound_gpu_off");
    sm = c_writer_update(&t, s, x, y);
    CHECK(all_success(s, 4) && t != NULL && sm == 0 && model.gate_waits == 1u && model.gpu_off_calls == 1u &&
              model.poisoned_at_off == 1 && A.G17GpuOff == 1 && leaf_names(twin_get(t, 0), (uintptr_t)y, 0) &&
              page_get(vidmm_table_page, 0) == twin_get(t, 0) && model.applies_dead == 1u && model.after_off == 0u,
          "an UPDATE whose shadow-writer gate is held past its bound: no new GPU work, then the GPU off confirmed "
          "(the firmware stopped, GFX and GPX off), the adapter dead, and only then the update through its normal "
          "path, success (0x%08x, offs %u poisoned at the off %ld, dead %ld, leaf 0x%llx, accesses after the off %u)",
          sm, model.gpu_off_calls, (long)model.poisoned_at_off, (long)A.G17GpuOff,
          t ? (unsigned long long)twin_get(t, 0) : 0ull, model.after_off);

    /* C61. */
    begin("C", "c12c_gpu_off_firmware_stop_unconfirmed");
    model.gpu_off_fail_step = 2u;
    model.gpu_off_last = UINT64_C(0x0010002100100021);      /* both roles: RUN still set, not stopped */
    sm = c_writer_update(&t, s, x, y);
    CHECK(all_success(s, 4) && t != NULL && !NT_SUCCESS(sm) && model.gpu_off_calls == 1u && A.G17GpuOff == 0 &&
              A.PagingPoisoned == 1 && leaf_names(twin_get(t, 0), (uintptr_t)x, 0) && model.applies_dead == 0u &&
              gpu_off_journalled(DXGK_OPERATION_UPDATE_PAGE_TABLE, 2u, model.gpu_off_last),
          "the firmware stop not confirmed within its bound: nothing applied, the request fails (could not confirm "
          "the GPU off), journalled with the step and the last values read (0x%08x, leaf 0x%llx, journal %u where "
          "0x%lx detail 0x%llx)", sm, t ? (unsigned long long)twin_get(t, 0) : 0ull, model.journal,
          (unsigned long)model.journal_where, (unsigned long long)model.journal_detail);

    /* C62. */
    begin("C", "c12d_gpu_off_power_unconfirmed");
    model.gpu_off_fail_step = 3u;
    model.gpu_off_last = (UINT64_C(0xe80110) << 32) | 0xf0u; /* GFX still ACTIVE */
    sm = c_writer_update(&t, s, x, y);
    CHECK(all_success(s, 4) && t != NULL && !NT_SUCCESS(sm) && A.G17GpuOff == 0 &&
              leaf_names(twin_get(t, 0), (uintptr_t)x, 0) && model.applies_dead == 0u &&
              gpu_off_journalled(DXGK_OPERATION_UPDATE_PAGE_TABLE, 3u, model.gpu_off_last),
          "a power state not confirmed off within its bound: nothing applied, the request fails, journalled with "
          "the step, the domain and its last word (0x%08x, journal where 0x%lx detail 0x%llx)", sm,
          (unsigned long)model.journal_where, (unsigned long long)model.journal_detail);

    /* C63, C66: after the off, nothing reaches the GPU layer; nothing waits
     * for GPU work again; the off is not made twice. */
    begin("C", "c12e_after_off_no_access");
    sm = c_writer_update(&t, s, x, y);
    {
        unsigned waits = model.gate_waits;
        NTSTATUS su, sn;
        uint64_t leaf;

        model.shadow_writer = TRUE;                          /* the dead work still holds Y */
        u_ptes_aperture(20000);
        su = vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA, x, &proc, vidmm_table_page, 0);
        sn = vidmm_unmap(&dev, x, 20000, 4);                  /* its leaf is revoked by the normal path */
        leaf = t != NULL ? twin_get(t, 0) : 1u;
        CHECK(sm == 0 && A.G17GpuOff == 1 && su == 0 && model.gate_waits == waits && model.gpu_off_calls == 1u &&
                  t != NULL && leaf_names(page_get(vidmm_table_page, 0), (uintptr_t)x, 0) && sn == 0 &&
                  leaf == 0u && model.after_off == 0u,
              "with the adapter dead, a later UPDATE does not wait for GPU work and goes through its normal path, "
              "an unmap completes through its normal path, the off is not made again, and nothing reaches the "
              "GPU layer (0x%08x 0x%08x 0x%08x, waits +%u, offs %u, leaf 0x%llx, accesses after the off %u)", sm,
              su, sn, model.gate_waits - waits, model.gpu_off_calls, (unsigned long long)leaf, model.after_off);
    }

    begin("C", "c12b_update_shadow_writer_clears");
    A.ProcessList = &proc;
    proc.NumPasid = 1u;
    model_add_allocation(x);
    model_add_allocation(y);
    s[0] = vidmm_map(&dev, x, 20000, 4, 0, NULL);
    s[1] = vidmm_map(&dev, y, 20100, 4, 0, NULL);
    t = u_leaf_mapped(x, 20000, &s[2], &s[3]);
    model.shadow_writer = TRUE;                               /* the work completes: the gate is acquired */
    u_ptes_aperture(20100);
    sm = vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA, y, &proc, vidmm_table_page, 0);
    CHECK(all_success(s, 4) && sm == 0 && A.PagingPoisoned == 0 && model.gpu_off_calls == 0u && A.G17GpuOff == 0 &&
              t != NULL && leaf_names(twin_get(t, 0), (uintptr_t)y, 0),
          "a writer whose work completes within the bound is waited for and the UPDATE retried, the GPU left on "
          "(0x%08x, poisoned %ld, offs %u)", sm, (long)A.PagingPoisoned, model.gpu_off_calls);
}


/* ---- part 4, step 2: COPY_PAGE_TABLE_ENTRIES, defensively ------------- */

#ifndef AGXW_RULE_C_DETAIL_COPY_INVALIDATED
#define AGXW_RULE_C_DETAIL_COPY_INVALIDATED 30u
#endif

/* The paging process's whole hierarchy over U_LEAF_VA (v_tables: X at
 * leaf 0, Y at leaves 1-2), and two more leaf tables of it, S and D, whose
 * pages the aperture maps (at 30000 and 30004) and whose GPU addresses the
 * paging process's leaves 3 and 4 give: the page tables a COPY names. S
 * holds X's leaf at entry 0 and Y's at entry 1. */
#define C_VS (U_LEAF_VA + 3u * 16384u)
#define C_VD (U_LEAF_VA + 4u * 16384u)
static uint64_t c_d_base = U_LEAF_VA + (UINT64_C(64) << 20);   /* D's base VA (a case may move it) */
/* Where c_tables links D into B's hierarchy: 0 at directory entry d + 2
 * (U_LEAF_VA + 64 MiB), 1 nowhere, 2 in a second directory at root entry 1,
 * entry 0 (0x10_0000_0000). S is always linked at d + 1. */
static int c_d_link;
static uint8_t u_page7[16384] __attribute__((aligned(16384)));
#define U_P7_PA UINT64_C(0x3c700000)

/* A directory entry of B's: in the first directory (vidmm_table_page3) or
 * the second (u_page7), naming the table page `pa`, or invalid (pa 0). */
static NTSTATUS c_dir_link(int second, unsigned entry, uint64_t pa)
{
    memset(u_ptes, 0, sizeof(u_ptes));
    if (pa != 0u) u_ptes[0] = table_pte(0, pa);
    return vidmm_update(1, 0x0u, entry, 1u, 0, NULL, &proc, second ? u_page7 : vidmm_table_page3, 0);
}

/* The second directory of B's, at root entry 1. */
static NTSTATUS c_second_dir(void)
{
    NTSTATUS s[2];
    memset(u_page7, 0, sizeof(u_page7));
    model_add_cpu_page(u_page7, U_P7_PA);
    memset(u_ptes, 0, sizeof(u_ptes));
    s[0] = vidmm_update(1, 0x3u, 0, agxw_page_table_entry_count(1u), 0, NULL, &proc, u_page7, 0);
    u_ptes[0] = table_pte(0, U_P7_PA);
    s[1] = vidmm_update(2, 0x0u, 1u, 1u, 0, NULL, &proc, u_page6, 0);
    return all_success(s, 2) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

static int c_tables(HANDLE x, HANDLE y, HANDLE t)
{
    NTSTATUS s[6];
    PFN_NUMBER pfns[8];

    if (!v_tables(x, y)) return 0;
    model_add_allocation(t);
    for (unsigned i = 0; i < 4u; i++) {
        pfns[i] = (PFN_NUMBER)((U_P4_PA >> PAGE_SHIFT) + i);        /* S's page */
        pfns[4 + i] = (PFN_NUMBER)((U_P5_PA >> PAGE_SHIFT) + i);    /* D's page */
    }
    memset(u_page4, 0, sizeof(u_page4));
    memset(u_page5, 0, sizeof(u_page5));
    model_add_cpu_page(u_page4, U_P4_PA);
    model_add_cpu_page(u_page5, U_P5_PA);
    s[0] = vidmm_map(&dev, t, 30000, 8, 0, pfns);
    memset(u_ptes, 0, sizeof(u_ptes));
    s[1] = vidmm_update(0, 0x3u, 0, 8192u, U_LEAF_VA + (UINT64_C(32) << 20), NULL, &proc, u_page4, 0);   /* S */
    s[2] = vidmm_update(0, 0x3u, 0, 8192u, c_d_base, NULL, &proc, u_page5, 0);   /* D */
    u_ptes_aperture(20000);
    s[3] = vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA + (UINT64_C(32) << 20), x, &proc, u_page4, 0);
    u_ptes_aperture(20100);
    s[4] = vidmm_update(0, 0x0u, 4u, 4u, U_LEAF_VA + (UINT64_C(32) << 20) + 16384u, y, &proc, u_page4, 0);
    memset(u_ptes, 0, sizeof(u_ptes));
    for (unsigned i = 0; i < 8u; i++) u_ptes[i] = aperture_pte(30000 + i);
    s[5] = vidmm_update(0, 0x0u, 12u, 8u, C_VS, t, &proc, vidmm_table_page, 0);   /* leaves 3, 4: S and D */
    if (!all_success(s, 6)) return 0;
    {
        const unsigned d = ntasi_agx_uat_index(&AgxwHardwareProfile(&A)->uat, U_LEAF_VA, 2);

        s[0] = c_dir_link(0, d + 1u, U_P4_PA);                                 /* S in B's hierarchy */
        s[1] = c_d_link == 0 ? c_dir_link(0, d + 2u, U_P5_PA) : STATUS_SUCCESS;
        s[2] = c_d_link == 2 ? c_second_dir() : STATUS_SUCCESS;
        s[3] = c_d_link == 2 ? c_dir_link(1, 0u, U_P5_PA) : STATUS_SUCCESS;
    }
    return all_success(s, 4);
}

static NTSTATUS c_copy(const DXGK_BUILDPAGINGBUFFER_COPY_RANGE *ranges, UINT count)
{
    DXGKARG_BUILDPAGINGBUFFER a;
    memset(&a, 0, sizeof(a));
    a.Operation = DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES;
    a.CopyPageTableEntries.NumRanges = count;
    a.CopyPageTableEntries.pRanges = (DXGK_BUILDPAGINGBUFFER_COPY_RANGE *)ranges;
    return paging(&a);
}

static void c_copy_page_table_entries(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302, t = (HANDLE)0x1305;
    PAGXW_PAGE_TABLE_SHADOW ts, td;
    DXGK_BUILDPAGINGBUFFER_COPY_RANGE r[2];
    NTSTATUS sc;
    int ok;
    ULONG d = 0;
    LONG m;

    begin("C", "c13_copy_page_table_entries");
    ok = c_tables(x, y, t);
    ts = twin_of(U_P4_PA, &proc);
    td = twin_of(U_P5_PA, &proc);
    A.DisplayRevokeFirstPage = 20100;                         /* Y's pages are under revocation */
    A.DisplayRevokePages = 4;
    A.DisplayRevokeActive = 1;
    memset(r, 0, sizeof(r));
    r[0].NumPageTableEntries = 8u;                            /* entries 0 and 1 of S (4 KiB units) */
    r[0].SrcPageTableAddress = C_VS;
    r[0].DstPageTableAddress = C_VD;
    sc = c_copy(r, 1u);
    m = process_marks(&d);
    CHECK(ok && ts != NULL && td != NULL && sc == 0 && leaf_names(twin_get(ts, 1), (uintptr_t)y, 0) &&
          leaf_names(twin_get(td, 0), (uintptr_t)x, 0) && twin_get(td, 1) == 0u &&
          A.PagingCopyEntries == 2 && A.PagingCopyEntriesInvalidated == 1 && m == 1 &&
          d == AGXW_RULE_C_DETAIL_COPY_INVALIDATED,
          "a COPY between two of our twins re-resolves every entry: X's leaf is copied, Y's (under revocation) is "
          "written invalid and counted, the process marked, success (tables %d, 0x%08x, entries 0x%llx 0x%llx, "
          "copied %ld invalid %ld, marks %ld detail %lu)", ok, sc, td ? (unsigned long long)twin_get(td, 0) : 0ull,
          td ? (unsigned long long)twin_get(td, 1) : 0ull, (long)A.PagingCopyEntries,
          (long)A.PagingCopyEntriesInvalidated, (long)m, (unsigned long)d);
    A.DisplayRevokeActive = 0;
    memset(r, 0, sizeof(r));
    r[0].NumPageTableEntries = 8u;                            /* within S: entries 0-1 onto 1-2, overlapping */
    r[0].SrcPageTableAddress = C_VS;
    r[0].DstPageTableAddress = C_VS;
    r[0].DstStartPteIndex = 4u;
    sc = c_copy(r, 1u);
    CHECK(sc == 0 && ts != NULL && leaf_names(twin_get(ts, 0), (uintptr_t)x, 0) &&
          leaf_names(twin_get(ts, 1), (uintptr_t)x, 0) && leaf_names(twin_get(ts, 2), (uintptr_t)y, 0),
          "an overlapping copy within one table reads every source entry before writing (0x%08x, entries 0x%llx "
          "0x%llx 0x%llx)", sc, ts ? (unsigned long long)twin_get(ts, 0) : 0ull,
          ts ? (unsigned long long)twin_get(ts, 1) : 0ull, ts ? (unsigned long long)twin_get(ts, 2) : 0ull);

    begin("C", "c13b_copy_geometry_unknown");
    ok = c_tables(x, y, t);
    td = twin_of(U_P5_PA, &proc);
    memset(r, 0, sizeof(r));
    r[0].NumPageTableEntries = 6u;                            /* not whole 16 KiB entries */
    r[0].SrcPageTableAddress = C_VS;
    r[0].DstPageTableAddress = C_VD;
    r[1].NumPageTableEntries = 4u;                            /* a leaf onto a directory */
    r[1].SrcPageTableAddress = C_VS;
    r[1].DstPageTableAddress = U_LEAF_VA;                     /* leaf 0 is X's data page, not a table: no twin */
    sc = c_copy(r, 2u);
    CHECK(ok && sc == 0 && td != NULL && twin_get(td, 0) == 0u && A.PagingCopyEntries == 0 &&
          A.PagingCopyRangesSkipped == 2,
          "a range that is not whole entries, and one whose destination is no table of ours, write nothing, are "
          "counted, and Windows gets success (0x%08x, skipped %ld)", sc, (long)A.PagingCopyRangesSkipped);

    begin("C", "c13c_copy_names_no_twin");
    ok = c_tables(x, y, t);
    memset(r, 0, sizeof(r));
    r[0].NumPageTableEntries = 4u;
    r[0].SrcPageTableAddress = C_VS;
    r[0].DstPageTableAddress = U_LEAF_VA + 20u * 16384u;      /* the paging process maps nothing there */
    sc = c_copy(r, 1u);
    CHECK(ok && sc == 0 && A.PagingCopyEntries == 0 && A.PagingCopyRangesSkipped == 1,
          "a range whose address the paging process's tables do not map writes nothing, is counted, success "
          "(0x%08x, skipped %ld)", sc, (long)A.PagingCopyRangesSkipped);
}


/* The J813 driver range starts 4 MiB into the leaf at 0x10_0000_0000: of
 * that leaf's entries, 0-255 are the client's and 256 on the driver's. */
#define C_P_BASE UINT64_C(0x1000000000)
#define C_DRIVER_ENTRY 256u

static void c_copy_review(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302, t = (HANDLE)0x1305, w = (HANDLE)0x1306;
    const struct ntasi_agx_uat_params *u = &AgxwHardwareProfile(&A)->uat;
    PAGXW_PAGE_TABLE_SHADOW ts, td, tdir;
    DXGK_BUILDPAGINGBUFFER_COPY_RANGE r[1];
    const uint64_t driver_pte = UINT64_C(0x0000000badc0c000) | 0x3u;
    uint64_t before;
    NTSTATUS sc, s[3];
    unsigned stale, d;
    int ok;

    /* C54, C57: D covers the leaf at 0x10_0000_0000; S's entries 0 and 1
     * copied onto D's 255 (the client's) and 256 (the driver's). */
    begin("C", "c13d_copy_driver_range");
    c_d_base = C_P_BASE;
    c_d_link = 2;
    ok = c_tables(x, y, t);
    c_d_base = U_LEAF_VA + (UINT64_C(64) << 20);
    c_d_link = 0;
    ts = twin_of(U_P4_PA, &proc);
    td = twin_of(U_P5_PA, &proc);
    if (td != NULL) twin_set(td, C_DRIVER_ENTRY, driver_pte);   /* the driver's own mapping */
    model.leaf_skip_notes = model.leaf_skipped = model.leaf_skipped_valid = model.mutations = 0u;
    memset(r, 0, sizeof(r));
    r[0].NumPageTableEntries = 8u;
    r[0].SrcPageTableAddress = C_VS;
    r[0].DstPageTableAddress = C_VD;
    r[0].DstStartPteIndex = (C_DRIVER_ENTRY - 1u) * 4u;
    sc = c_copy(r, 1u);
    CHECK(ok && ts != NULL && td != NULL && sc == 0 && leaf_names(twin_get(td, C_DRIVER_ENTRY - 1u), (uintptr_t)x, 0) &&
          twin_get(td, C_DRIVER_ENTRY) == driver_pte && model.leaf_skip_notes == 1u && model.leaf_skipped == 1u &&
          model.leaf_skipped_valid == 1u && model.mutations == 1u && model.mutation_process == (HANDLE)&proc &&
          model.mutation_va == C_P_BASE + (C_DRIVER_ENTRY - 1u) * 16384u && model.mutation_length == 2u * 16384u,
          "a COPY into a guarded process's leaf skips exactly the driver-range entries UPDATE skips, counted by "
          "UPDATE's note, copies the client's, and notes the mutation (tables %d, 0x%08x, client 0x%llx, driver "
          "0x%llx, skip notes %u skipped %u valid %u, mutations %u va 0x%llx length 0x%llx)", ok, sc,
          td ? (unsigned long long)twin_get(td, C_DRIVER_ENTRY - 1u) : 0ull,
          td ? (unsigned long long)twin_get(td, C_DRIVER_ENTRY) : 0ull, model.leaf_skip_notes, model.leaf_skipped,
          model.leaf_skipped_valid, model.mutations, (unsigned long long)model.mutation_va,
          (unsigned long long)model.mutation_length);

    /* C56: X mapped at D's entry 0 by an UPDATE (a direct binding there),
     * then S's entry 1 (Y) copied onto it. On AGX3, per-page DirectBinding
     * updates are skipped because G17 walks hardware UAT twins directly, so
     * exercise DirectBinding on the non-AGX3 (G14) backend where it lives. */
    begin("C", "c13e_copy_direct_binding");
#if defined(HARNESS_AGX3_SKIP_DIRECT_BINDING) && HARNESS_AGX3_SKIP_DIRECT_BINDING
    model.g14 = TRUE;
    A.HardwareState.started = 1u;
    A.UserUat.kernel_root_configured = 1u;
#endif
    ok = c_tables(x, y, t);
    td = twin_of(U_P5_PA, &proc);
    u_ptes_aperture(20000);
    s[0] = vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA + (UINT64_C(64) << 20), x, &proc, u_page5, 0);
    d = 0u;
    for (unsigned i = 0; i < model.bindings; i++)
        if (model.binding[i].va == U_LEAF_VA + (UINT64_C(64) << 20) && model.binding[i].allocation == x) d++;
    memset(r, 0, sizeof(r));
    r[0].NumPageTableEntries = 4u;
    r[0].SrcPageTableAddress = C_VS;
    r[0].SrcStartPteIndex = 4u;
    r[0].DstPageTableAddress = C_VD;
    sc = c_copy(r, 1u);
    stale = 0u;
    for (unsigned i = 0; i < model.bindings; i++)
        if (model.binding[i].process == (HANDLE)&proc && model.binding[i].va >= U_LEAF_VA + (UINT64_C(64) << 20) &&
            model.binding[i].va < U_LEAF_VA + (UINT64_C(64) << 20) + 16384u) stale++;
    CHECK(ok && s[0] == 0 && d == 1u && sc == 0 && td != NULL && leaf_names(twin_get(td, 0), (uintptr_t)y, 0) &&
          stale == 0u,
          "a COPY over a range with a direct-binding record leaves none stale (tables %d, update 0x%08x, record "
          "before %u, copy 0x%08x, entry 0x%llx, records after %u)", ok, s[0], d, sc,
          td ? (unsigned long long)twin_get(td, 0) : 0ull, stale);

    /* C55: D never linked into B's hierarchy: its base never confirmed. */
    begin("C", "c13f_copy_base_never_confirmed");
    c_d_link = 1;
    ok = c_tables(x, y, t);
    c_d_link = 0;
    td = twin_of(U_P5_PA, &proc);
    s[0] = STATUS_SUCCESS;
    before = td != NULL ? twin_get(td, 0) : 1u;
    memset(r, 0, sizeof(r));
    r[0].NumPageTableEntries = 4u;
    r[0].SrcPageTableAddress = C_VS;
    r[0].DstPageTableAddress = C_VD;
    sc = c_copy(r, 1u);
    CHECK(ok && s[0] == 0 && sc == 0 && td != NULL && twin_get(td, 0) == before && before == 0u &&
          A.PagingCopyEntries == 0 && A.PagingCopyRangesSkipped == 1,
          "a leaf no directory entry names has no confirmed base, so it cannot be guarded: the range writes "
          "nothing, is counted, success "
          "(tables %d, update 0x%08x, copy 0x%08x, entry 0x%llx, copied %ld skipped %ld)", ok, s[0], sc,
          td ? (unsigned long long)twin_get(td, 0) : 0ull, (long)A.PagingCopyEntries,
          (long)A.PagingCopyRangesSkipped);

    /* C58: D linked at U_LEAF_VA + 64 MiB, then re-pointed by directory
     * UPDATEs to 0x10_0000_0000 (the second directory's entry 0 names it,
     * the first directory's d + 2 no longer does); a leaf COPY onto its
     * entries 255 and 256. Then named twice: skipped. */
    begin("C", "c13h_copy_after_directory_repoint");
    ok = c_tables(x, y, t);
    td = twin_of(U_P5_PA, &proc);
    {
        const unsigned dd = ntasi_agx_uat_index(u, U_LEAF_VA, 2) + 2u;

        s[0] = c_second_dir();
        s[1] = c_dir_link(1, 0u, U_P5_PA);
        s[2] = c_dir_link(0, dd, 0u);
        if (td != NULL) twin_set(td, C_DRIVER_ENTRY, driver_pte);
        memset(r, 0, sizeof(r));
        r[0].NumPageTableEntries = 8u;
        r[0].SrcPageTableAddress = C_VS;
        r[0].DstPageTableAddress = C_VD;
        r[0].DstStartPteIndex = (C_DRIVER_ENTRY - 1u) * 4u;
        sc = c_copy(r, 1u);
        CHECK(ok && all_success(s, 3) && sc == 0 && td != NULL &&
              leaf_names(twin_get(td, C_DRIVER_ENTRY - 1u), (uintptr_t)x, 0) &&
              twin_get(td, C_DRIVER_ENTRY) == driver_pte && A.PagingCopyRangesSkipped == 0,
              "a leaf re-pointed by directory UPDATEs is guarded by the base its hierarchy gives now: the driver "
              "entry is untouched, the client's copied (tables %d, 0x%08x 0x%08x 0x%08x, copy 0x%08x, client "
              "0x%llx, driver 0x%llx, skipped %ld)", ok, s[0], s[1], s[2], sc,
              td ? (unsigned long long)twin_get(td, C_DRIVER_ENTRY - 1u) : 0ull,
              td ? (unsigned long long)twin_get(td, C_DRIVER_ENTRY) : 0ull, (long)A.PagingCopyRangesSkipped);
        s[0] = c_dir_link(0, dd, U_P5_PA);                  /* named by two entries now */
        before = td != NULL ? twin_get(td, 0) : 1u;
        memset(r, 0, sizeof(r));
        r[0].NumPageTableEntries = 4u;
        r[0].SrcPageTableAddress = C_VS;
        r[0].DstPageTableAddress = C_VD;
        sc = c_copy(r, 1u);
        CHECK(s[0] == 0 && sc == 0 && td != NULL && twin_get(td, 0) == before && A.PagingCopyRangesSkipped == 1,
              "a leaf two directory entries name has no one base: the COPY is skipped and counted (0x%08x, copy "
              "0x%08x, entry 0x%llx, skipped %ld)", s[0], sc, td ? (unsigned long long)twin_get(td, 0) : 0ull,
              (long)A.PagingCopyRangesSkipped);
    }

    /* C57 (directory): B's directory page mapped in the paging process at
     * leaf 5 (W), and its entry for U_LEAF_VA copied onto the next one. */
    begin("C", "c13g_copy_directory_reasserts");
    ok = c_tables(x, y, t);
    {
        PFN_NUMBER pfns[4];
        unsigned di = ntasi_agx_uat_index(u, U_LEAF_VA, 2);

        model_add_allocation(w);
        for (unsigned i = 0; i < 4u; i++) pfns[i] = (PFN_NUMBER)((U_DIR_PA >> PAGE_SHIFT) + i);
        s[0] = vidmm_map(&dev, w, 30100, 4, 0, pfns);
        memset(u_ptes, 0, sizeof(u_ptes));
        for (unsigned i = 0; i < 4u; i++) u_ptes[i] = aperture_pte(30100 + i);
        s[1] = vidmm_update(0, 0x0u, 20u, 4u, U_LEAF_VA + 5u * 16384u, w, &proc, vidmm_table_page, 0);
        tdir = twin_of(U_DIR_PA, &proc);
        model.pt_changed = 0u;
        model.mutations = 0u;
        memset(r, 0, sizeof(r));
        r[0].NumPageTableEntries = 1u;
        r[0].SrcPageTableAddress = U_LEAF_VA + 5u * 16384u;
        r[0].SrcStartPteIndex = di;
        r[0].DstPageTableAddress = U_LEAF_VA + 5u * 16384u;
        r[0].DstStartPteIndex = di + 1u;
        sc = c_copy(r, 1u);
        CHECK(ok && all_success(s, 2) && sc == 0 && tdir != NULL && twin_get(tdir, di + 1u) == twin_get(tdir, di) &&
              twin_get(tdir, di) != 0u && A.PagingCopyEntries == 1 && model.pt_changed == 1u &&
              model.pt_changed_level == 1u && model.mutations == 1u && model.mutation_length == 0u,
              "a directory COPY re-asserts the driver leaves and notes an unprovable mutation, as UPDATE does "
              "(tables %d, 0x%08x 0x%08x, copy 0x%08x, entries 0x%llx 0x%llx, copied %ld, re-asserts %u level %u, "
              "mutations %u length 0x%llx)", ok, s[0], s[1], sc,
              tdir ? (unsigned long long)twin_get(tdir, di) : 0ull,
              tdir ? (unsigned long long)twin_get(tdir, di + 1u) : 0ull, (long)A.PagingCopyEntries,
              model.pt_changed, model.pt_changed_level, model.mutations, (unsigned long long)model.mutation_length);
    }
}


/* ---- part 5: a paging request after StopDevice (C67) ------------------ */

static NTSTATUS c_flush_g17(void)
{
    DXGKARG_BUILDPAGINGBUFFER a;
    memset(&a, 0, sizeof(a));
    a.Operation = DXGK_OPERATION_FLUSH_TLB;
    a.FlushTlb.hProcess = &proc;
    a.FlushTlb.EndVirtualAddress = 0x10000u;
    return paging(&a);
}

static void c_after_stopping(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302;
    PAGXW_PAGE_TABLE_SHADOW t;
    NTSTATUS s[4];
    int ok;

    /* The hierarchy over U_LEAF_VA (X at leaf 0, Y at leaves 1-2), then
     * StopDevice sets Stopping; then the stop completes (Started clear). */
    begin("C", "c14_paging_after_stopping");
    ok = v_tables(x, y);
    t = twin_of(U_LEAF_PA, &proc);
    A.Stopping = TRUE;
    memset(u_ptes, 0, sizeof(u_ptes));
    s[0] = vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA, NULL, &proc, vidmm_table_page, 0);   /* leaf 0 invalid */
    s[1] = vidmm_unmap(&dev, x, 20000, 4);
    s[2] = c_flush_g17();
    A.Started = FALSE;
    s[3] = vidmm_unmap(&dev, y, 20100, 8);
    CHECK(ok && t != NULL && all_success(s, 4) && twin_get(t, 0) == 0u && win_pfn[20000] == 0 &&
              win_pfn[20100] == 0 && twin_get(t, 1) == 0u,
          "after StopDevice set Stopping, and after the stop completed, an UPDATE, an UNMAP and a FLUSH_TLB go "
          "through their normal paths and succeed (tables %d, 0x%08x 0x%08x 0x%08x 0x%08x, leaf 0x%llx, leaf 1 "
          "0x%llx)", ok, s[0], s[1], s[2], s[3], t ? (unsigned long long)twin_get(t, 0) : 0ull,
          t ? (unsigned long long)twin_get(t, 1) : 0ull);

    /* The legacy backend keeps the refusal: its flush is a register write. */
    begin("C", "c14b_paging_after_stopping_legacy");
    model.g14 = TRUE;
    A.Stopping = TRUE;
    s[0] = c_flush_g17();
    CHECK(!NT_SUCCESS(s[0]) && A.PagingFailureStatus == STATUS_DEVICE_NOT_READY,
          "on the legacy backend a paging request after Stopping is still refused, not ready (0x%08x, internal "
          "0x%08lx)", s[0], (unsigned long)A.PagingFailureStatus);
}


/* C68: the system process's leaf at U_SYS_VA maps the table page U_P4_PA
 * through one logical entry (the construction shape), then VidMm writes that
 * entry invalid. Then a data leaf's partial invalidation, still refused. */
#define U_SYS_VA UINT64_C(0x400000000)
static void c_table_leaf_inverse(void)
{
    PAGXW_PAGE_TABLE_SHADOW leaf, child;
    NTSTATUS s[4];
    uint64_t mapped;

    begin("C", "c14c_paging_table_leaf_inverse");
    memset(u_page5, 0, sizeof(u_page5));
    memset(u_page4, 0, sizeof(u_page4));
    model_add_cpu_page(u_page5, U_P5_PA);
    model_add_cpu_page(u_page4, U_P4_PA);
    memset(u_ptes, 0, sizeof(u_ptes));
    u_ptes[0] = table_pte(0, U_P4_PA);
    s[0] = vidmm_update(0, 0x2u, 0, 1u, U_SYS_VA, NULL, NULL, u_page5, 0);    /* the construction shape */
    leaf = twin_of(U_P5_PA, NULL);
    child = twin_of(U_P4_PA, NULL);
    mapped = leaf != NULL ? twin_get(leaf, 0) : 0u;
    memset(u_ptes, 0, sizeof(u_ptes));
    s[1] = vidmm_update(0, 0x0u, 0, 1u, U_SYS_VA, NULL, NULL, u_page5, 0);    /* its inverse */
    CHECK(s[0] == 0 && leaf != NULL && child != NULL && (mapped & 1u) != 0u &&
              (mapped & U_FRAME_MASK) == ((uint64_t)child->HardwarePhysicalAddress.QuadPart & U_FRAME_MASK) &&
              s[1] == 0 && twin_get(leaf, 0) == 0u,
          "the paging process's one-entry table mapping is admitted, and its exact inverse invalidates the 16 KiB "
          "entry and succeeds (0x%08x 0x%08x, mapped 0x%llx, after 0x%llx)", s[0], s[1],
          (unsigned long long)mapped, leaf ? (unsigned long long)twin_get(leaf, 0) : 0ull);
    /* A data leaf (a whole live group) partially invalidated. Part 8 ((c),
     * (d)): a system-process refusal takes the one exit: the request
     * succeeds, the touched group is written invalid (no 4 KiB page VidMm
     * unmapped stays reachable), and the refusal is counted by its class. */
    if (leaf != NULL) twin_set(leaf, 2, ((uint64_t)backing_pfn((uintptr_t)0x1301, 0) << PAGE_SHIFT) | 0x3u);
    memset(u_ptes, 0, sizeof(u_ptes));
    s[2] = vidmm_update(0, 0x0u, 8u, 1u, U_SYS_VA + 8u * 4096u, NULL, NULL, u_page5, 0);
    /* The coordinator's ruling 1: and no GPU off for the paging process. */
    CHECK(NT_SUCCESS(s[2]) && leaf != NULL && twin_get(leaf, 2) == 0u && A.PagingNotEstablished[9] == 1 &&
              model.gpu_off_calls == 0u && A.G17GpuOff == 0,
          "a system-process partial invalidation over a live data leaf takes the one exit: success, the group "
          "invalid, no GPU off (0x%08x, entry 0x%llx, partial class %ld, offs %u)", s[2],
          leaf ? (unsigned long long)twin_get(leaf, 2) : 0ull, (long)A.PagingNotEstablished[9], model.gpu_off_calls);
}


/* C69: D's page table moved by VidMm after a COPY into it: VidMm restores
 * its own page (which never received the copy) into u_page7 and UPDATEs it,
 * so the new twin is built from that page (A13). */
static PAGXW_PAGE_TABLE_SHADOW c_restore_d(NTSTATUS *s)
{
    memcpy(u_page7, u_page5, sizeof(u_page7));
    model_add_cpu_page(u_page7, U_P7_PA);
    memset(u_ptes, 0, sizeof(u_ptes));
    *s = vidmm_update(0, 0x0u, 20u, 4u, U_LEAF_VA + (UINT64_C(64) << 20) + 5u * 16384u, NULL, &proc, u_page7, 0);
    return twin_of(U_P7_PA, &proc);
}

static void c_copy_rebuild(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302, t = (HANDLE)0x1305, w = (HANDLE)0x1307;
    PAGXW_PAGE_TABLE_SHADOW td, nt;
    DXGK_BUILDPAGINGBUFFER_COPY_RANGE r[1];
    NTSTATUS sc, s[4];
    PFN_NUMBER pfns[8];
    int ok;

    begin("C", "c13i_copy_rebuild_empty_destination");
    ok = c_tables(x, y, t);
    td = twin_of(U_P5_PA, &proc);
    memset(r, 0, sizeof(r));
    r[0].NumPageTableEntries = 8u;                    /* S's entries 0 (X) and 1 (Y) onto D's 0 and 1 */
    r[0].SrcPageTableAddress = C_VS;
    r[0].DstPageTableAddress = C_VD;
    sc = c_copy(r, 1u);
    nt = c_restore_d(&s[0]);
    CHECK(ok && sc == 0 && td != NULL && leaf_names(twin_get(td, 0), (uintptr_t)x, 0) && page_get(u_page5, 0) == 0u &&
              s[0] == 0 && nt != NULL && twin_get(nt, 0) == 0u && twin_get(nt, 1) == 0u,
          "where VidMm's page held invalid entries at a COPY's destination, a rebuild from it gives the copied "
          "entries invalid, the safe direction (tables %d, 0x%08x, VidMm 0x%llx, update 0x%08x, rebuilt 0x%llx "
          "0x%llx)", ok, sc, (unsigned long long)page_get(u_page5, 0), s[0],
          nt ? (unsigned long long)twin_get(nt, 0) : 0ull, nt ? (unsigned long long)twin_get(nt, 1) : 0ull);

    begin("C", "c13j_copy_rebuild_stale_destination");
    ok = c_tables(x, y, t);
    td = twin_of(U_P5_PA, &proc);
    u_ptes_aperture(20100);
    s[0] = vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA + (UINT64_C(64) << 20), y, &proc, u_page5, 0);   /* D[0] = Y */
    memset(r, 0, sizeof(r));
    r[0].NumPageTableEntries = 4u;                    /* S's entry 0 (X) onto D's 0 */
    r[0].SrcPageTableAddress = C_VS;
    r[0].DstPageTableAddress = C_VD;
    sc = c_copy(r, 1u);
    /* VidMm believes D[0] holds X now: Y is unmapped without touching D[0],
     * and the system reuses Y's physical pages for W at the same place. */
    s[1] = vidmm_unmap(&dev, y, 20100, 8);
    model_add_allocation(w);
    for (unsigned i = 0; i < 8u; i++) pfns[i] = backing_pfn((uintptr_t)y, i);
    s[2] = vidmm_map(&dev, w, 20100, 8, 0, pfns);
    nt = c_restore_d(&s[3]);
    CHECK(ok && all_success(s, 4) && sc == 0 && td != NULL && leaf_names(twin_get(td, 0), (uintptr_t)x, 0) &&
              leaf_names(page_get(u_page5, 0), (uintptr_t)y, 0) && nt != NULL &&
              !leaf_names(twin_get(nt, 0), (uintptr_t)y, 0),
          "a rebuild from VidMm's page never gives an entry naming a frame VidMm does not map at that index: "
          "here VidMm's stale entry (Y's frame, now W's page) must not come back valid (tables %d, 0x%08x, VidMm "
          "0x%llx, rebuilt 0x%llx)", ok, sc, (unsigned long long)page_get(u_page5, 0),
          nt ? (unsigned long long)twin_get(nt, 0) : 0ull);
}


/* C70, C71: VidMm mapped Y at D's entries 0 and 1 (Y's groups 0 and 1);
 * a COPY puts S's entries 0 (X) and 1 (Y's group 0) there; VidMm's page
 * keeps Y's groups. Then VidMm moves D (c_restore_d). */
static int c_copy_over_y(HANDLE x, HANDLE y, HANDLE t, NTSTATUS *s)
{
    DXGK_BUILDPAGINGBUFFER_COPY_RANGE r[1];
    int ok = c_tables(x, y, t);

    memset(u_ptes, 0, sizeof(u_ptes));
    for (unsigned i = 0; i < 8u; i++) u_ptes[i] = aperture_pte(20100 + i);
    s[0] = vidmm_update(0, 0x0u, 0, 8u, U_LEAF_VA + (UINT64_C(64) << 20), y, &proc, u_page5, 0);
    memset(r, 0, sizeof(r));
    r[0].NumPageTableEntries = 8u;
    r[0].SrcPageTableAddress = C_VS;
    r[0].DstPageTableAddress = C_VD;
    s[1] = c_copy(r, 1u);
    return ok;
}

static void c_copy_marks(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302, t = (HANDLE)0x1305;
    PAGXW_PAGE_TABLE_SHADOW td, nt;
    NTSTATUS s[4];
    unsigned journal;
    int ok;

    begin("C", "c13k_copy_rebuild_copied_index_invalid");
    ok = c_copy_over_y(x, y, t, s);
    td = twin_of(U_P5_PA, &proc);
    journal = model.drop_journal;
    nt = c_restore_d(&s[2]);
    CHECK(ok && all_success(s, 3) && td != NULL && leaf_names(twin_get(td, 0), (uintptr_t)x, 0) &&
              leaf_names(page_get(u_page5, 0), (uintptr_t)y, 0) && nt != NULL && twin_get(nt, 0) == 0u &&
              twin_get(nt, 1) == 0u && page_get(u_page7, 0) == 0u && page_get(u_page7, 1) == 0u &&
              A.PagingCopyRebuildInvalidated == 2 && model.drop_journal > journal,
          "a rebuild after a COPY writes the copied indices invalid, in the new twin and in VidMm's new page, "
          "counted and journalled: neither VidMm's older value (still mapped) nor our copied one (tables %d, "
          "rebuilt 0x%llx 0x%llx, VidMm 0x%llx 0x%llx, counted %ld, journal +%u)", ok,
          nt ? (unsigned long long)twin_get(nt, 0) : 0ull, nt ? (unsigned long long)twin_get(nt, 1) : 0ull,
          (unsigned long long)page_get(u_page7, 0), (unsigned long long)page_get(u_page7, 1),
          (long)A.PagingCopyRebuildInvalidated, model.drop_journal - journal);

    begin("C", "c13l_update_clears_copy_mark");
    ok = c_copy_over_y(x, y, t, s);
    td = twin_of(U_P5_PA, &proc);
    memset(u_ptes, 0, sizeof(u_ptes));
    for (unsigned i = 0; i < 4u; i++) u_ptes[i] = aperture_pte(20104 + i);
    s[2] = vidmm_update(0, 0x0u, 4u, 4u, U_LEAF_VA + (UINT64_C(64) << 20) + 16384u, y, &proc, u_page5, 0);  /* D[1] again */
    nt = c_restore_d(&s[3]);
    CHECK(ok && all_success(s, 4) && td != NULL && nt != NULL && twin_get(nt, 0) == 0u &&
              leaf_names(twin_get(nt, 1), (uintptr_t)y, 4) && A.PagingCopyRebuildInvalidated == 1,
          "a later UPDATE of a copied index clears its mark: the rebuild keeps that index as before, and writes "
          "only the still-copied one invalid (tables %d, rebuilt 0x%llx 0x%llx, counted %ld)", ok,
          nt ? (unsigned long long)twin_get(nt, 0) : 0ull, nt ? (unsigned long long)twin_get(nt, 1) : 0ull,
          (long)A.PagingCopyRebuildInvalidated);
}


/* C72: the rebuilding UPDATE of D's moved table is refused after its twin
 * was built (a one-entry allocationless write over a live group:
 * PARTIAL_LIVE), so its transaction aborts; for a client the drop path then
 * rebuilds and commits. The marks must still be there for it. */
static void c_copy_marks_abort(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302, t = (HANDLE)0x1305;
    PAGXW_PAGE_TABLE_SHADOW nt;
    NTSTATUS s[3];
    int ok;

    begin("C", "c13m_copy_marks_survive_abort");
    ok = c_copy_over_y(x, y, t, s);
    u_ptes_aperture(20000);                           /* D[2] = X, written by VidMm: not marked */
    s[2] = vidmm_update(0, 0x0u, 8u, 4u, U_LEAF_VA + (UINT64_C(64) << 20) + 2u * 16384u, x, &proc, u_page5, 0);
    ok = ok && s[2] == 0;
    memcpy(u_page7, u_page5, sizeof(u_page7));
    model_add_cpu_page(u_page7, U_P7_PA);
    memset(u_ptes, 0, sizeof(u_ptes));
    /* one logical entry of D[2]'s live group: refused PARTIAL_LIVE after the build, then dropped */
    s[2] = vidmm_update(0, 0x0u, 8u, 1u, U_LEAF_VA + (UINT64_C(64) << 20) + 2u * 16384u, NULL, &proc, u_page7, 0);
    nt = twin_of(U_P7_PA, &proc);
    CHECK(ok && all_success(s, 3) && nt != NULL && twin_get(nt, 0) == 0u && twin_get(nt, 1) == 0u,
          "a rebuilding UPDATE that aborts leaves the COPY marks: the rebuild that follows (the drop path) still "
          "writes the copied entries invalid (tables %d, 0x%08x 0x%08x 0x%08x, rebuilt 0x%llx 0x%llx)", ok, s[0],
          s[1], s[2], nt ? (unsigned long long)twin_get(nt, 0) : 0ull,
          nt ? (unsigned long long)twin_get(nt, 1) : 0ull);
}


/* ---- part 7: physical pages reused (the independent review's C1, C2,
 * H1, H2). Committed RED: the fix follows the coordinator's gate list. ---- */

static AGXW_DEVICE devA;                   /* a device of process A */
static uint8_t u_page8[16384] __attribute__((aligned(16384)));
#define U_P8_PA UINT64_C(0x3c800000)

/* A16, A17: X at leaf 0 of B's table; X's range unmapped with no
 * invalidating UPDATE (the revoke zeroes our twin; VidMm's page still names
 * X's frame); X's physical pages reused for W (of B, or of A); then VidMm
 * moves the table: its page restored into u_page8 and UPDATEd. */
static void a_reuse_rebuild(void)
{
    HANDLE x = (HANDLE)0x1301, w = (HANDLE)0x1308;
    PAGXW_PAGE_TABLE_SHADOW t, nt;
    PFN_NUMBER pfns[4];
    NTSTATUS s[5];

    for (int other = 0; other < 2; other++) {
        begin("A", other ? "a16b_rebuild_reused_frame_other_process" : "a16_rebuild_reused_frame_other_allocation");
        A.ProcessList = &proc;
        proc.NumPasid = 1u;
        two_processes();
        devA.Magic = AGXW_DEVICE_MAGIC;
        devA.Adapter = &A;
        devA.KmdProcess = &procA;
        model_add_allocation(x);
        model_add_allocation(w);
        s[0] = vidmm_map(&dev, x, 20000, 4, 0, NULL);
        t = u_leaf_mapped(x, 20000, &s[1], &s[2]);
        s[3] = vidmm_unmap(&dev, x, 20000, 4);
        for (unsigned i = 0; i < 4u; i++) pfns[i] = backing_pfn((uintptr_t)x, i);
        s[4] = vidmm_map(other ? &devA : &dev, w, 20400, 4, 0, pfns);   /* the system reused X's pages */
        memcpy(u_page8, vidmm_table_page, sizeof(u_page8));               /* VidMm's restore */
        model_add_cpu_page(u_page8, U_P8_PA);
        memset(u_ptes, 0, sizeof(u_ptes));
        (void)vidmm_update(0, 0x0u, 8u, 4u, U_LEAF_VA + 2u * 16384u, NULL, &proc, u_page8, 0);
        nt = twin_of(U_P8_PA, &proc);
        CHECK(all_success(s, 5) && t != NULL && twin_get(t, 0) == 0u &&
                  leaf_names(page_get(vidmm_table_page, 0), (uintptr_t)x, 0) && nt != NULL &&
                  !leaf_names(twin_get(nt, 0), (uintptr_t)x, 0),
              "no leaf names a page owned by another %s: after the revoke, the reuse of X's pages for W and a move "
              "of the table, the rebuilt leaf must not name them (rebuilt 0x%llx)",
              other ? "process's allocation" : "allocation", nt ? (unsigned long long)twin_get(nt, 0) : 0ull);
    }
}

/* B's leaf table L1 on U_LEAF_PA, its aperture backing mapped at 40000 (the
 * twin bound), X at entry 0 and Y at entry 1. */
static PAGXW_PAGE_TABLE_SHADOW b_table_with_leaves(HANDLE x, HANDLE y, NTSTATUS *s)
{
    PFN_NUMBER pfns[4];
    PAGXW_PAGE_TABLE_SHADOW t;

    A.ProcessList = &proc;
    proc.NumPasid = 1u;
    model_add_allocation(x);
    model_add_allocation(y);
    s[0] = vidmm_map(&dev, x, 20000, 4, 0, NULL);
    s[1] = vidmm_map(&dev, y, 20100, 4, 0, NULL);
    t = u_leaf_mapped(x, 20000, &s[2], &s[3]);
    u_ptes_aperture(20100);
    s[4] = vidmm_update(0, 0x0u, 4u, 4u, U_LEAF_VA + 16384u, y, &proc, vidmm_table_page, 0);
    for (unsigned i = 0; i < 4u; i++) pfns[i] = (PFN_NUMBER)((U_LEAF_PA >> PAGE_SHIFT) + i);
    s[5] = vidmm_map(NULL, NULL, 40000, 4, 0, pfns);
    return t;
}

static int twin_zero_outside(PAGXW_PAGE_TABLE_SHADOW t, unsigned first, unsigned count)
{
    if (t == NULL) return 0;
    for (unsigned i = 0; i < 2048u; i++)
        if ((i < first || i >= first + count) && twin_get(t, i) != 0u) return 0;
    return 1;
}

static void b_reuse(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302;
    PAGXW_PAGE_TABLE_SHADOW t, n;
    PFN_NUMBER pfns[4];
    NTSTATUS s[9];

    for (unsigned i = 0; i < 4u; i++) pfns[i] = (PFN_NUMBER)((U_LEAF_PA >> PAGE_SHIFT) + i);

    /* B29: L1's page freed and given to L2 (a leaf for another VA range). */
    begin("B", "b16_rebind_recycled_table_page");
    t = b_table_with_leaves(x, y, s);
    s[6] = vidmm_unmap(NULL, NULL, 40000, 4);                 /* L1 freed: its twin detached */
    s[7] = vidmm_map(NULL, NULL, 40100, 4, 0, pfns);          /* the page to L2: the twin rebound */
    memset(vidmm_table_page, 0, sizeof(vidmm_table_page));
    memset(u_ptes, 0, sizeof(u_ptes));
    s[8] = vidmm_update(0, 0x2u, 16u, 4u, U_LEAF_VA + (UINT64_C(96) << 20) + 4u * 16384u, NULL, &proc,
                        vidmm_table_page, 0);                 /* L2's first, partial, InitialUpdate */
    n = twin_of(U_LEAF_PA, &proc);
    CHECK(all_success(s, 9) && t != NULL && n != NULL && twin_zero_outside(n, 4u, 1u),
          "a table page given to another table of the same process gets a twin zeroed or rebuilt, not the old "
          "table's entries (entries 0x%llx 0x%llx)", n ? (unsigned long long)twin_get(n, 0) : 0ull,
          n ? (unsigned long long)twin_get(n, 1) : 0ull);

    /* B30: L1's page recycled as a directory of B. */
    begin("B", "b16b_leaf_page_recycled_as_directory");
    t = b_table_with_leaves(x, y, s);
    s[6] = vidmm_unmap(NULL, NULL, 40000, 4);
    s[7] = vidmm_map(NULL, NULL, 40100, 4, 0, pfns);
    memset(vidmm_table_page, 0, sizeof(vidmm_table_page));
    memset(u_ptes, 0, sizeof(u_ptes));
    s[8] = vidmm_update(1, 0x2u, 5u, 1u, 0, NULL, &proc, vidmm_table_page, 0);   /* a directory's InitialUpdate */
    n = twin_of(U_LEAF_PA, &proc);
    CHECK(all_success(s, 9) && t != NULL && n != NULL && twin_zero_outside(n, 5u, 1u),
          "a leaf-table page recycled as a directory keeps none of the leaf's entries, which the GPU would read as "
          "table descriptors (entries 0x%llx 0x%llx)", n ? (unsigned long long)twin_get(n, 0) : 0ull,
          n ? (unsigned long long)twin_get(n, 1) : 0ull);

    /* B31: a directory page recycled as a leaf. */
    begin("B", "b16c_directory_page_recycled_as_leaf");
    A.ProcessList = &proc;
    proc.NumPasid = 1u;
    model_add_allocation(x);
    s[0] = vidmm_map(&dev, x, 20000, 4, 0, NULL);
    t = u_leaf_mapped(x, 20000, &s[1], &s[2]);                 /* the leaf the directory will name */
    memset(u_page4, 0, sizeof(u_page4));
    model_add_cpu_page(u_page4, U_P4_PA);
    memset(u_ptes, 0, sizeof(u_ptes));
    s[3] = vidmm_update(1, 0x3u, 0, agxw_page_table_entry_count(1u), 0, NULL, &proc, u_page4, 0);
    u_ptes[0] = table_pte(0, U_LEAF_PA);
    s[4] = vidmm_update(1, 0x0u, 3u, 1u, 0, NULL, &proc, u_page4, 0);   /* entry 3: a table pointer */
    memset(u_page4, 0, sizeof(u_page4));
    memset(u_ptes, 0, sizeof(u_ptes));
    s[5] = vidmm_update(0, 0x2u, 16u, 4u, U_LEAF_VA + (UINT64_C(128) << 20) + 4u * 16384u, NULL, &proc, u_page4, 0);
    n = twin_of(U_P4_PA, &proc);
    CHECK(all_success(s, 6) && t != NULL && n != NULL && twin_zero_outside(n, 4u, 1u),
          "a directory page recycled as a leaf keeps no table pointer, which the GPU would read as a leaf naming a "
          "twin (entry 3 0x%llx)", n ? (unsigned long long)twin_get(n, 3) : 0ull);

    /* B32: A's twin for page P (A alive), P reused for a system table. */
    begin("B", "b16d_system_adopts_process_twin");
    A.ProcessList = &proc;
    two_processes();
    procA.DeviceReferences = 1u;
    {
        PAGXW_PAGE_TABLE_SHADOW ta = make_twin(U_P5_PA, &procA, 0xcd), sys;
        memset(u_page5, 0, sizeof(u_page5));
        model_add_cpu_page(u_page5, U_P5_PA);
        memset(u_ptes, 0, sizeof(u_ptes));
        s[0] = vidmm_update(0, 0x2u, 0, 4u, U_LEAF_VA + (UINT64_C(160) << 20), NULL, NULL, u_page5, 0);
        sys = NULL;
        for (unsigned i = 0; i < SHADOWS; i++)
            if (shadows[i].InUse && shadows[i].CanonicalPhysicalAddress == U_P5_PA &&
                shadows[i].OwnerProcess != &procA) sys = &shadows[i];
        CHECK(ta != NULL && ta->OwnerProcess == &procA && twin_get(ta, 0) == UINT64_C(0xcdcdcdcdcdcdcdcd) &&
                  sys != NULL && twin_zero_outside(sys, 0u, 1u),
              "a page reused for a system table never adopts the process's twin: A's stays A's and untouched, the "
              "system table gets its own empty twin (0x%08x, A's entry 0x%llx, system twin %s)", s[0],
              ta ? (unsigned long long)twin_get(ta, 0) : 0ull, sys ? "made" : "none");
    }

    /* B33: an unowned (system) twin claimed by B. */
    begin("B", "b16e_unowned_twin_claimed");
    A.ProcessList = &proc;
    proc.NumPasid = 1u;
    {
        PAGXW_PAGE_TABLE_SHADOW ts = make_twin(U_P5_PA, NULL, 0xcd), tb;
        memset(u_page5, 0, sizeof(u_page5));
        model_add_cpu_page(u_page5, U_P5_PA);
        memset(u_ptes, 0, sizeof(u_ptes));
        s[0] = vidmm_update(0, 0x2u, 0, 4u, U_LEAF_VA + (UINT64_C(192) << 20), NULL, &proc, u_page5, 0);
        tb = twin_of(U_P5_PA, &proc);
        CHECK(ts != NULL && tb != NULL && twin_zero_outside(tb, 0u, 1u),
              "a process's first UPDATE of a page with an unowned twin gets none of that table's entries (0x%08x, "
              "entry 1 0x%llx)", s[0], tb ? (unsigned long long)twin_get(tb, 1) : 0ull);
    }
}

/* C73, C74. */
static void c_reuse(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302, w = (HANDLE)0x1308;
    NTSTATUS s[4];
    int ok;

    begin("C", "c16_virtual_op_after_revoke");
    ok = v_tables(x, y);                                       /* the paging process maps X at U_LEAF_VA */
    model_add_allocation(w);
    s[0] = vidmm_unmap(&dev, x, 20000, 4);                     /* no invalidating UPDATE: the revoke */
    s[1] = vidmm_map(&dev, w, 20000, 4, 0, NULL);              /* new pages at the same offsets */
    s[2] = v_fill(w, 0, 16384u, 0x5a5a5a5au, U_LEAF_VA);       /* through the VA VidMm still maps */
    CHECK(ok && s[0] == 0 && s[1] == 0 && NT_SUCCESS(s[2]) && A.PagingPoisoned == 0,
          "after the revoke, a VIRTUAL_FILL through the paging process's own address never fails fatally (0x%08x "
          "0x%08x 0x%08x, poisoned %ld)", s[0], s[1], s[2], (long)A.PagingPoisoned);

    begin("C", "c16b_shared_canonical_system_lookup");
    A.ProcessList = &proc;
    two_processes();
    procA.DeviceReferences = 1u;
    {
        PAGXW_PAGE_TABLE_SHADOW ta = make_twin(U_P5_PA, &procA, 0), tb = make_twin(U_P5_PA, &proc, 0);
        memset(u_page5, 0, sizeof(u_page5));
        model_add_cpu_page(u_page5, U_P5_PA);
        memset(u_ptes, 0, sizeof(u_ptes));
        s[0] = vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA + (UINT64_C(224) << 20), NULL, NULL, u_page5, 0);
        CHECK(ta != NULL && tb != NULL && ta != tb && NT_SUCCESS(s[0]) && A.PagingPoisoned == 0,
              "two twins sharing one physical page never make a system-process lookup of it fail into the poison "
              "(0x%08x, poisoned %ld, detail %ld)", s[0], (long)A.PagingPoisoned, (long)A.PagingFailureDetail);
    }
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    c_map_after_unmaps();
    c_random_legal_walk();
    c_map_owner_busy();
    c_replay_owner_busy();
    c_ledger_cannot_fill();
    c_unmap_owner_busy();
    c_unmap_cpu_writer();
    c_unmap_display_holding();
    c_unmap_display_hold_clears();
    c_display_removal_faults();
    c_unmap_cuts_table_page();
    c_operations_recorded();
    b_resolver();
    b_purpose_and_entries();
    r_set_root();
    f_flush_root();
    o_set_root_ownership();
    o_flush_root_ownership();
    b_zeroing_history_tables();
    a_unmap();
    a_revoke();
    u_update_path();
    b_reserve_diagnostics();
    a_rebuild();
    c_virtual_ops();
    c_shadow_writer();
    c_copy_review();
    c_after_stopping();
    c_table_leaf_inverse();
    c_copy_rebuild();
    c_copy_marks();
    c_copy_marks_abort();
    a_reuse_rebuild();
    b_reuse();
    c_reuse();
    c_copy_page_table_entries();
    printf("PAGING-MODEL END failures=%u\n", fails);
    return 0;
}
