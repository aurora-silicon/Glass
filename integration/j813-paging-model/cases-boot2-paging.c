/* SPDX-License-Identifier: MIT
 *
 * Boot 2's paging items: the cases of FAILURE-MODES-boot2-paging.md.
 * Included by run.py after cases.c and cases-178-*.c, in the same program,
 * so every helper of those files is in scope; its entry is
 * cases_boot2_paging().
 */

/* ---- 1. A rebuilt leaf is the allocation's, at its address (a16, C2) ---- */

/* B's leaf table at U_LEAF_VA on VidMm's page (vidmm_table_page), X's four
 * pages at aperture 20000 mapped at leaf 0, then VidMm's move of the table:
 * its page restored into u_page8 and a non-initial UPDATE of leaf 2 there.
 * Before the move the case runs `between`. Returns the new twin. */
static PAGXW_PAGE_TABLE_SHADOW b2_move(HANDLE x, PAGXW_PROCESS process, NTSTATUS *s, PAGXW_PAGE_TABLE_SHADOW *old,
                                       void (*between)(HANDLE x), uint64_t *pre)
{
    memset(vidmm_table_page, 0x5a, sizeof(vidmm_table_page));
    model_add_cpu_page(vidmm_table_page, U_LEAF_PA);
    s[0] = vidmm_map(&dev, x, 20000, 4, 0, NULL);
    memset(u_ptes, 0, sizeof(u_ptes));
    s[1] = vidmm_update(0, 0x3u, 0, 8192u, U_LEAF_VA, NULL, process, vidmm_table_page, 0);
    u_ptes_aperture(20000);
    s[2] = vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA, x, process, vidmm_table_page, 0);
    *old = twin_of(U_LEAF_PA, process);
    if (between != NULL) between(x);
    memcpy(u_page8, vidmm_table_page, sizeof(u_page8));               /* VidMm's restore */
    model_add_cpu_page(u_page8, U_P8_PA);
    *pre = page_get(u_page8, 0);
    memset(u_ptes, 0, sizeof(u_ptes));
    s[3] = vidmm_update(0, 0x0u, 8u, 4u, U_LEAF_VA + 2u * 16384u, NULL, process, u_page8, 0);
    return twin_of(U_P8_PA, process);
}

static void b2_world(void)
{
    A.ProcessList = &proc;
    proc.NumPasid = 1u;
}

/* A18: X destroyed with its MAP held and freed (P1: the entry stays live,
 * its stamp names no allocation). No unmap, so nothing revoked our twin. */
static void b2_destroy_and_free(HANDLE x) { p8_dead(x); }

static void b2_rebuild_dead_allocation_frame(void)
{
    HANDLE x = (HANDLE)0x1301;
    PAGXW_PAGE_TABLE_SHADOW old, nt;
    NTSTATUS s[4];
    uint64_t pre = 0;
    ULONG d = 0;

    begin("A", "b2_rebuild_dead_allocation_frame");
    b2_world();
    model_add_allocation(x);
    nt = b2_move(x, &proc, s, &old, b2_destroy_and_free, &pre);
    CHECK(all_success(s, 4) && old != NULL && leaf_names(twin_get(old, 0), (uintptr_t)x, 0) &&
              leaf_names(pre, (uintptr_t)x, 0) && nt != NULL && twin_get(nt, 0) == 0u && page_get(u_page8, 0) == 0u &&
              A.PagingRebuildInvalidatedEntries == 1 && process_marks(&d) >= 1 && d == AGXW_RULE_A_DETAIL_REBUILD,
          "a rebuilt leaf never names a destroyed allocation's frame, though its entry is still live and our old "
          "twin still holds the leaf: invalid in the new twin and in VidMm's page, counted, B marked (rebuilt "
          "0x%llx, VidMm's 0x%llx, counted %ld)", nt ? (unsigned long long)twin_get(nt, 0) : 0ull,
          (unsigned long long)page_get(u_page8, 0), (long)A.PagingRebuildInvalidatedEntries);
}

/* A19: X's destroy deferred (DestroyPending); it stays in the live list. */
static void b2_destroy_deferred(HANDLE x) { p8_destroy_deferred(x); }

static void b2_rebuild_destroy_pending_frame(void)
{
    HANDLE x = (HANDLE)0x1301;
    PAGXW_PAGE_TABLE_SHADOW old, nt;
    NTSTATUS s[4];
    uint64_t pre = 0;

    begin("A", "b2_rebuild_destroy_pending_frame");
    b2_world();
    model_add_allocation(x);
    nt = b2_move(x, &proc, s, &old, b2_destroy_deferred, &pre);
    CHECK(all_success(s, 4) && old != NULL && leaf_names(twin_get(old, 0), (uintptr_t)x, 0) &&
              leaf_names(pre, (uintptr_t)x, 0) && nt != NULL &&
              twin_get(nt, 0) == 0u && A.PagingRebuildInvalidatedEntries == 1,
          "a rebuilt leaf never names the frame of an allocation Windows destroyed whose destroy we deferred "
          "(rebuilt 0x%llx, counted %ld)", nt ? (unsigned long long)twin_get(nt, 0) : 0ull,
          (long)A.PagingRebuildInvalidatedEntries);
}

/* A20: X (8 pages, frames F0 and F1) unmapped and mapped again at another
 * range with its frames swapped: F0 is now X's offsets 4-7. */
static void b2_remap_swapped(HANDLE x)
{
    PFN_NUMBER pfns[8];
    NTSTATUS u, m;

    u = vidmm_unmap(&dev, x, 20000, 8);
    for (unsigned i = 0; i < 4u; i++) {
        pfns[i] = backing_pfn((uintptr_t)x, 4u + i);
        pfns[4u + i] = backing_pfn((uintptr_t)x, i);
    }
    m = vidmm_map(&dev, x, 20400, 8, 0, pfns);
    if (u != 0 || m != 0) printf("NOTE A b2_rebuild_same_allocation_other_offset: remap 0x%08x 0x%08x\n", u, m);
}

static void b2_rebuild_same_allocation_other_offset(void)
{
    HANDLE x = (HANDLE)0x1301;
    PAGXW_PAGE_TABLE_SHADOW old, nt;
    NTSTATUS s[5];

    begin("A", "b2_rebuild_same_allocation_other_offset");
    b2_world();
    model_add_allocation(x);
    memset(vidmm_table_page, 0x5a, sizeof(vidmm_table_page));
    model_add_cpu_page(vidmm_table_page, U_LEAF_PA);
    s[0] = vidmm_map(&dev, x, 20000, 8, 0, NULL);
    memset(u_ptes, 0, sizeof(u_ptes));
    s[1] = vidmm_update(0, 0x3u, 0, 8192u, U_LEAF_VA, NULL, &proc, vidmm_table_page, 0);
    u_ptes_aperture(20000);
    s[2] = vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA, x, &proc, vidmm_table_page, 0);
    old = twin_of(U_LEAF_PA, &proc);
    b2_remap_swapped(x);
    memcpy(u_page8, vidmm_table_page, sizeof(u_page8));
    model_add_cpu_page(u_page8, U_P8_PA);
    memset(u_ptes, 0, sizeof(u_ptes));
    s[3] = vidmm_update(0, 0x0u, 8u, 4u, U_LEAF_VA + 2u * 16384u, NULL, &proc, u_page8, 0);
    s[4] = STATUS_SUCCESS;
    nt = twin_of(U_P8_PA, &proc);
    CHECK(all_success(s, 5) && old != NULL && twin_get(old, 0) == 0u &&
              leaf_names(page_get(vidmm_table_page, 0), (uintptr_t)x, 0) && nt != NULL && twin_get(nt, 0) == 0u,
          "a rebuilt leaf whose frame its allocation now maps at another offset is invalid: the address's leaf "
          "was revoked (rebuilt 0x%llx)", nt ? (unsigned long long)twin_get(nt, 0) : 0ull);
}

/* A21: the paging process (hProcess NULL): X's range unmapped with no
 * invalidating UPDATE, its pages reused for W, the table moved. */
static void b2_unmap_reuse(HANDLE x)
{
    HANDLE w = (HANDLE)0x1308;
    PFN_NUMBER pfns[4];
    NTSTATUS u, m;

    model_add_allocation(w);
    u = vidmm_unmap(&dev, x, 20000, 4);
    for (unsigned i = 0; i < 4u; i++) pfns[i] = backing_pfn((uintptr_t)x, i);
    m = vidmm_map(&dev, w, 20400, 4, 0, pfns);
    if (u != 0 || m != 0) printf("NOTE A b2_unmap_reuse: 0x%08x 0x%08x\n", u, m);
}

static void b2_rebuild_paging_process_reused_frame(void)
{
    HANDLE x = (HANDLE)0x1301;
    PAGXW_PAGE_TABLE_SHADOW old, nt;
    NTSTATUS s[4];
    uint64_t pre = 0;

    begin("A", "b2_rebuild_paging_process_reused_frame");
    model_add_allocation(x);
    nt = b2_move(x, NULL, s, &old, b2_unmap_reuse, &pre);
    CHECK(all_success(s, 4) && old != NULL && twin_get(old, 0) == 0u && leaf_names(pre, (uintptr_t)x, 0) &&
              nt != NULL &&
              nt->OwnerProcess == NULL && !leaf_names(twin_get(nt, 0), (uintptr_t)x, 0),
          "the paging process's rebuilt leaf never names the pages the system reused for another allocation "
          "(rebuilt 0x%llx)", nt ? (unsigned long long)twin_get(nt, 0) : 0ull);
}

/* A22: W is A's allocation, mapped by A's device, and B maps it too (a
 * shared surface): B's leaf of W survives a move of B's table. */
static void b2_rebuild_shared_allocation_kept(void)
{
    HANDLE w = (HANDLE)0x1308;
    PAGXW_PAGE_TABLE_SHADOW old, nt;
    NTSTATUS s[5];

    begin("A", "b2_rebuild_shared_allocation_kept");
    b2_world();
    two_processes();
    devA.Magic = AGXW_DEVICE_MAGIC;
    devA.Adapter = &A;
    devA.KmdProcess = &procA;
    model_add_allocation(w);
    memset(vidmm_table_page, 0x5a, sizeof(vidmm_table_page));
    model_add_cpu_page(vidmm_table_page, U_LEAF_PA);
    s[0] = vidmm_map(&devA, w, 20000, 4, 0, NULL);
    memset(u_ptes, 0, sizeof(u_ptes));
    s[1] = vidmm_update(0, 0x3u, 0, 8192u, U_LEAF_VA, NULL, &proc, vidmm_table_page, 0);
    u_ptes_aperture(20000);
    s[2] = vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA, w, &proc, vidmm_table_page, 0);
    old = twin_of(U_LEAF_PA, &proc);
    memcpy(u_page8, vidmm_table_page, sizeof(u_page8));
    model_add_cpu_page(u_page8, U_P8_PA);
    memset(u_ptes, 0, sizeof(u_ptes));
    s[3] = vidmm_update(0, 0x0u, 8u, 4u, U_LEAF_VA + 2u * 16384u, NULL, &proc, u_page8, 0);
    s[4] = STATUS_SUCCESS;
    nt = twin_of(U_P8_PA, &proc);
    CHECK(all_success(s, 5) && old != NULL && leaf_names(twin_get(old, 0), (uintptr_t)w, 0) && nt != NULL &&
              leaf_names(twin_get(nt, 0), (uintptr_t)w, 0) && A.PagingRebuildInvalidatedEntries == 0,
          "a leaf of another process's allocation that B maps (a shared surface) survives a move of B's table "
          "(rebuilt 0x%llx, counted %ld)", nt ? (unsigned long long)twin_get(nt, 0) : 0ull,
          (long)A.PagingRebuildInvalidatedEntries);
}

/* A23: VidMm reuses the table's old page for another leaf table (an
 * InitialUpdate there, at another VA) before it restores the old table
 * elsewhere: no twin of ours was ever written at the restored table's
 * address any more. Its leaves are written invalid, counted, B marked. */
static void b2_old_page_reused(HANDLE x)
{
    NTSTATUS s;

    memcpy(u_page8, vidmm_table_page, sizeof(u_page8));               /* VidMm saves the table */
    memset(u_ptes, 0, sizeof(u_ptes));
    s = vidmm_update(0, 0x3u, 0, 8192u, U_LEAF_VA + (UINT64_C(64) << 20), NULL, &proc, vidmm_table_page, 0);
    if (s != 0) printf("NOTE A b2_rebuild_no_twin_at_address: initial 0x%08x\n", s);
    (void)x;
}

static void b2_rebuild_no_twin_at_address(void)
{
    HANDLE x = (HANDLE)0x1301;
    PAGXW_PAGE_TABLE_SHADOW old, nt;
    NTSTATUS s[4];
    uint64_t pre;
    ULONG d = 0;

    begin("A", "b2_rebuild_no_twin_at_address");
    b2_world();
    model_add_allocation(x);
    memset(vidmm_table_page, 0x5a, sizeof(vidmm_table_page));
    model_add_cpu_page(vidmm_table_page, U_LEAF_PA);
    s[0] = vidmm_map(&dev, x, 20000, 4, 0, NULL);
    memset(u_ptes, 0, sizeof(u_ptes));
    s[1] = vidmm_update(0, 0x3u, 0, 8192u, U_LEAF_VA, NULL, &proc, vidmm_table_page, 0);
    u_ptes_aperture(20000);
    s[2] = vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA, x, &proc, vidmm_table_page, 0);
    old = twin_of(U_LEAF_PA, &proc);
    b2_old_page_reused(x);
    model_add_cpu_page(u_page8, U_P8_PA);
    pre = page_get(u_page8, 0);
    memset(u_ptes, 0, sizeof(u_ptes));
    s[3] = vidmm_update(0, 0x0u, 8u, 4u, U_LEAF_VA + 2u * 16384u, NULL, &proc, u_page8, 0);
    nt = twin_of(U_P8_PA, &proc);
    CHECK(all_success(s, 4) && old != NULL && twin_get(old, 0) == 0u && leaf_names(pre, (uintptr_t)x, 0) &&
              nt != NULL && twin_get(nt, 0) == 0u &&
              page_get(u_page8, 0) == 0u && A.PagingRebuildInvalidatedEntries == 1 && process_marks(&d) >= 1 &&
              d == AGXW_RULE_A_DETAIL_REBUILD,
          "a leaf no twin of ours ever established at its address is not kept: invalid in the new twin and in "
          "VidMm's page, counted, B marked (rebuilt 0x%llx, VidMm's 0x%llx, counted %ld)",
          nt ? (unsigned long long)twin_get(nt, 0) : 0ull, (unsigned long long)page_get(u_page8, 0),
          (long)A.PagingRebuildInvalidatedEntries);
}

/* ---- 2. M3: no translation of memory Windows took back survives a change ---- */

/* B's leaf table at U_LEAF_VA with X's four pages (aperture 20000) at leaf 0,
 * through VidMm's InitialUpdate and UPDATE. */
static PAGXW_PAGE_TABLE_SHADOW b2_leaf_x(HANDLE x, NTSTATUS *s)
{
    b2_world();
    model_add_allocation(x);
    s[0] = vidmm_map(&dev, x, 20000, 4, 0, NULL);
    return u_leaf_mapped(x, 20000, &s[1], &s[2]);
}

/* VidMm's UPDATE writing leaf 0 of B's table invalid. */
static NTSTATUS b2_invalidate_leaf0(void)
{
    memset(u_ptes, 0, sizeof(u_ptes));
    return vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA, NULL, &proc, vidmm_table_page, 0);
}

/* M1-flush: VidMm invalidates first, then unmaps: nothing is left to revoke,
 * and the unmap still flushes. */
static void b2_m3_unmap_nothing_revoked_flushes(void)
{
    HANDLE x = (HANDLE)0x1301;
    PAGXW_PAGE_TABLE_SHADOW t;
    NTSTATUS s[5];
    unsigned f;

    begin("A", "b2_m3_unmap_nothing_revoked_flushes");
    t = b2_leaf_x(x, s);
    s[3] = b2_invalidate_leaf0();
    f = model.g17_flush_notes;
    s[4] = vidmm_unmap(&dev, x, 20000, 4);
    CHECK(all_success(s, 5) && t != NULL && twin_get(t, 0) == 0u && A.PagingRevokedLeaves == 0 &&
              model.g17_flush_notes > f,
          "an unmap whose leaves VidMm invalidated first revokes nothing and still flushes the GPU's translation "
          "cache before it returns (flushes %u -> %u, revoked %ld)", f, model.g17_flush_notes,
          (long)A.PagingRevokedLeaves);
}

/* M2-flush: the change itself ends with the invalidate. */
static void b2_m3_update_flush_cases(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302;
    PAGXW_PAGE_TABLE_SHADOW t;
    NTSTATUS s[5];
    unsigned f;

    begin("A", "b2_m3_update_invalidate_flushes");
    t = b2_leaf_x(x, s);
    f = model.g17_flush_notes;
    s[3] = b2_invalidate_leaf0();
    CHECK(all_success(s, 4) && t != NULL && twin_get(t, 0) == 0u && model.g17_flush_notes > f &&
              A.PagingChangeFlushes == 1,
          "an UPDATE writing a valid leaf invalid ends with the invalidate, not resting on VidMm's FLUSH_TLB "
          "(flushes %u -> %u, change flushes %ld)", f, model.g17_flush_notes, (long)A.PagingChangeFlushes);

    begin("A", "b2_m3_update_replace_flushes");
    t = b2_leaf_x(x, s);
    model_add_allocation(y);
    s[3] = vidmm_map(&dev, y, 20100, 4, 0, NULL);
    f = model.g17_flush_notes;
    u_ptes_aperture(20100);
    s[4] = vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA, y, &proc, vidmm_table_page, 0);
    CHECK(all_success(s, 5) && t != NULL && leaf_names(twin_get(t, 0), (uintptr_t)y, 0) &&
              model.g17_flush_notes > f && A.PagingChangeFlushes == 1,
          "an UPDATE replacing a valid leaf with another ends with the invalidate (flushes %u -> %u, change "
          "flushes %ld)", f, model.g17_flush_notes, (long)A.PagingChangeFlushes);

    begin("A", "b2_m3_update_new_entry_no_flush");
    t = b2_leaf_x(x, s);
    model_add_allocation(y);
    s[3] = vidmm_map(&dev, y, 20100, 4, 0, NULL);
#if defined(HARNESS_AGX3_NEW_VALID_ASID_FLUSH) && HARNESS_AGX3_NEW_VALID_ASID_FLUSH
    {
        unsigned af = model.g17_asid_flushes;
        u_ptes_aperture(20100);
        s[4] = vidmm_update(0, 0x0u, 4u, 4u, U_LEAF_VA + 16384u, y, &proc, vidmm_table_page, 0);
        CHECK(all_success(s, 5) && t != NULL && leaf_names(twin_get(t, 1), (uintptr_t)y, 0) &&
                  model.g17_asid_flushes > af && model.g17_last_flushed_asid == 5u && A.PagingChangeFlushes == 0,
              "an UPDATE making an invalid entry valid on a published process flushes negative TLB entries for its "
              "ASID without counting a walked-change replace flush (asid flushes %u -> %u ctx %u, change flushes %ld)",
              af, model.g17_asid_flushes, model.g17_last_flushed_asid, (long)A.PagingChangeFlushes);
        two_processes();
        model.g17_published_explicit = TRUE;
        model.g17_published_process = &procA;
        f = model.g17_flush_notes;
        af = model.g17_asid_flushes;
        u_ptes_aperture(20100);
        s[4] = vidmm_update(0, 0x0u, 8u, 4u, U_LEAF_VA + 32768u, y, &proc, vidmm_table_page, 0);
        CHECK(s[4] == STATUS_SUCCESS && leaf_names(twin_get(t, 2), (uintptr_t)y, 0) &&
                  model.g17_flush_notes == f && model.g17_asid_flushes == af && A.PagingChangeFlushes == 0,
              "an UPDATE making an invalid entry valid on an unpublished process needs no immediate invalidate "
              "(flushes %u -> %u, asid %u -> %u)", f, model.g17_flush_notes, af, model.g17_asid_flushes);
    }
#else
    f = model.g17_flush_notes;
    u_ptes_aperture(20100);
    s[4] = vidmm_update(0, 0x0u, 4u, 4u, U_LEAF_VA + 16384u, y, &proc, vidmm_table_page, 0);
    CHECK(all_success(s, 5) && t != NULL && leaf_names(twin_get(t, 1), (uintptr_t)y, 0) &&
              model.g17_flush_notes == f && A.PagingChangeFlushes == 0,
          "an UPDATE that only makes an invalid entry valid needs no invalidate (flushes %u -> %u)", f,
          model.g17_flush_notes);
#endif

    begin("A", "b2_m3_drop_flushes");
    t = b2_leaf_x(x, s);
    f = model.g17_flush_notes;
    memset(u_ptes, 0, sizeof(u_ptes));
    /* one logical entry of X's live group: refused, then dropped: the group
     * is written invalid */
    s[3] = vidmm_update(0, 0x0u, 1u, 1u, U_LEAF_VA + 4096u, NULL, &proc, vidmm_table_page, 0);
    CHECK(all_success(s, 4) && t != NULL && twin_get(t, 0) == 0u && model.g17_flush_notes > f &&
              A.PagingChangeFlushes >= 1,
          "the drop of a refused UPDATE that wrote a valid leaf invalid ends with the invalidate (flushes %u -> %u, "
          "leaf 0x%llx)", f, model.g17_flush_notes, t ? (unsigned long long)twin_get(t, 0) : 0ull);
}

static void b2_m3_copy_over_valid_flushes(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302, tt = (HANDLE)0x1305;
    DXGK_BUILDPAGINGBUFFER_COPY_RANGE r[1];
    PAGXW_PAGE_TABLE_SHADOW td;
    NTSTATUS s[2];
    unsigned f;
    int ok;

    begin("A", "b2_m3_copy_over_valid_flushes");
    ok = c_tables(x, y, tt);
    memset(u_ptes, 0, sizeof(u_ptes));
    for (unsigned i = 0; i < 8u; i++) u_ptes[i] = aperture_pte(20100 + i);
    s[0] = vidmm_update(0, 0x0u, 0, 8u, U_LEAF_VA + (UINT64_C(64) << 20), y, &proc, u_page5, 0);   /* D[0..1] = Y */
    td = twin_of(U_P5_PA, &proc);
    f = model.g17_flush_notes;
    memset(r, 0, sizeof(r));
    r[0].NumPageTableEntries = 8u;
    r[0].SrcPageTableAddress = C_VS;
    r[0].DstPageTableAddress = C_VD;
    s[1] = c_copy(r, 1u);
    CHECK(ok && all_success(s, 2) && td != NULL && leaf_names(twin_get(td, 0), (uintptr_t)x, 0) &&
              model.g17_flush_notes > f,
          "a COPY over valid entries ends with the invalidate (tables %d, flushes %u -> %u)", ok, f,
          model.g17_flush_notes);
}

/* Case B: B walked, its job in flight (clearing after `clear` waits, 0
 * never). */
static void b2_walked(BOOLEAN inflight, unsigned clear)
{
    model.walked[model.walkeds++] = &proc;
    if (inflight)
        model.inflight[model.inflights++] = &proc;
    model.inflight_clear_after = clear;
}

static void b2_m3_case_b(void)
{
    HANDLE x = (HANDLE)0x1301;
    PAGXW_PAGE_TABLE_SHADOW t;
    NTSTATUS s[4];

    /* MB1: an ordinary allocation's unmap under the walked job. */
    begin("A", "b2_m3_unmap_waits_for_walked_job");
    t = b2_leaf_x(x, s);
    b2_walked(TRUE, 5u);
    s[3] = vidmm_unmap(&dev, x, 20000, 4);
    CHECK(all_success(s, 4) && t != NULL && twin_get(t, 0) == 0u && model.delays >= 5u &&
              model.delay_with_lock == 0u && model.gpu_off_calls == 0u && A.PagingWalkedWaits == 1 &&
              A.PagingWalkedWaitLongestMs >= 1,
          "an unmap of an ordinary allocation whose leaf a walked process holds waits, outside DeviceLock, until "
          "that process has nothing in flight, then completes (waits %u, with lock %u, offs %u, walked waits %ld, "
          "longest %ld ms)", model.delays, model.delay_with_lock, model.gpu_off_calls, (long)A.PagingWalkedWaits,
          (long)A.PagingWalkedWaitLongestMs);

    /* MB2: the job hung. */
    begin("A", "b2_m3_unmap_hung_job_gpu_off");
    t = b2_leaf_x(x, s);
    b2_walked(TRUE, 0u);
    s[3] = vidmm_unmap(&dev, x, 20000, 4);
    CHECK(all_success(s, 4) && t != NULL && twin_get(t, 0) == 0u && model.gpu_off_calls == 1u &&
              A.G17GpuOff == 1 && model.delays >= 1000u && model.delay_with_lock == 0u &&
              A.PagingWalkedWaitOffs == 1,
          "with the walked job hung, the unmap takes the GPU off, confirmed, past the bound, before it applies and "
          "returns (offs %u, dead %ld, waits %u, walked offs %ld)", model.gpu_off_calls, (long)A.G17GpuOff,
          model.delays, (long)A.PagingWalkedWaitOffs);

    /* MB3: an UPDATE of the walked process with its work in flight. */
    begin("A", "b2_m3_update_waits_for_walked_job");
    t = b2_leaf_x(x, s);
    b2_walked(TRUE, 3u);
    s[3] = b2_invalidate_leaf0();
    CHECK(all_success(s, 4) && t != NULL && twin_get(t, 0) == 0u && model.delays >= 3u &&
              model.delay_with_lock == 0u && model.gpu_off_calls == 0u && A.PagingWalkedWaits == 1,
          "an UPDATE of a walked process with work in flight waits outside DeviceLock until none is, then "
          "applies (waits %u, with lock %u, offs %u)", model.delays, model.delay_with_lock, model.gpu_off_calls);

    begin("A", "b2_m3_update_hung_job_gpu_off");
    t = b2_leaf_x(x, s);
    b2_walked(TRUE, 0u);
    s[3] = b2_invalidate_leaf0();
    CHECK(all_success(s, 4) && t != NULL && twin_get(t, 0) == 0u && model.gpu_off_calls == 1u &&
              A.G17GpuOff == 1 && model.delay_with_lock == 0u && A.PagingWalkedWaitOffs == 1,
          "an UPDATE of a walked process whose job hung takes the GPU off, confirmed, past the bound, then applies "
          "(offs %u, dead %ld)", model.gpu_off_calls, (long)A.G17GpuOff);

    /* MB4: walked with nothing in flight waits for nothing. */
    begin("A", "b2_m3_unmap_idle_walked_no_wait");
    t = b2_leaf_x(x, s);
    b2_walked(FALSE, 0u);
    s[3] = vidmm_unmap(&dev, x, 20000, 4);
    CHECK(all_success(s, 4) && t != NULL && twin_get(t, 0) == 0u && model.delays == 0u &&
              model.gpu_off_calls == 0u && A.PagingWalkedWaits == 0,
          "a walked process with nothing in flight costs its unmap no wait (waits %u)", model.delays);
}

/* Case A (Item 50 lifts Boot 2 R3): Boot 183 proved native OS-form ASID
 * invalidation (TLBI ASIDE1OS) reaches the G17G UAT directly from Windows EL1.
 * A page-table change of a walked process is still counted by kind and flushes
 * the active ASID when currently published in TTBAT (or skips immediate TLBI
 * when non-current, H2: flushed on retract and again on next publish), without
 * setting WalkedChangeMarked or refusing future submits. */
static void b2_m3_case_a(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302, tt = (HANDLE)0x1305;
    DXGK_BUILDPAGINGBUFFER_COPY_RANGE r[1];
    PAGXW_PAGE_TABLE_SHADOW t;
    NTSTATUS s[4];
    ULONG d = 0;
    LONG marks;
    unsigned f;
    int ok;

    begin("A", "b2_m3_update_walked_flushes_asid");
    t = b2_leaf_x(x, s);
    b2_walked(FALSE, 0u);
    f = model.g17_asid_flushes;
    s[3] = b2_invalidate_leaf0();
    marks = process_marks(&d);
    CHECK(all_success(s, 4) && t != NULL && twin_get(t, 0) == 0u && marks == 0 &&
              !proc.WalkedChangeMarked && model.g17_asid_flushes > f &&
              model.g17_last_flushed_asid == 5u && A.PagingWalkedChanges == 1 &&
              A.PagingWalkedChangeKind[1] == 1,
          "Item 50 (R3 lifted): an UPDATE removing a walked published process's valid entry flushes ASID 5, "
          "counts as an update, and does not mark/refuse the process (marks %ld, asid flushes %u -> %u ctx %u, "
          "walked changes %ld, updates %ld)", (long)marks, f, model.g17_asid_flushes,
          model.g17_last_flushed_asid, (long)A.PagingWalkedChanges, (long)A.PagingWalkedChangeKind[1]);

    begin("A", "b2_m3_non_current_walked_skips_tlbi");
    t = b2_leaf_x(x, s);
    two_processes();
    b2_walked(FALSE, 0u);
    model.g17_published_explicit = TRUE;
    model.g17_published_process = &procA; /* proc is NOT currently published in TTBAT (H2) */
    model.g17_published_ctx = 5u;
    f = model.g17_asid_flushes;
    s[3] = b2_invalidate_leaf0();
    marks = process_marks(&d);
    CHECK(all_success(s, 4) && t != NULL && twin_get(t, 0) == 0u && marks == 0 &&
              !proc.WalkedChangeMarked && model.g17_asid_flushes == f &&
              A.PagingWalkedChanges == 1 && A.PagingWalkedChangeKind[1] == 1,
          "Item 50 (H2): an UPDATE on a walked non-current process needs no immediate TLBI (flushed at retract "
          "and next publish) and does not mark the process (marks %ld, asid flushes %u -> %u, walked %ld)",
          (long)marks, f, model.g17_asid_flushes, (long)A.PagingWalkedChanges);

    begin("A", "b2_m3_revoke_walked_counts");
    t = b2_leaf_x(x, s);
    b2_walked(FALSE, 0u);
    s[3] = vidmm_unmap(&dev, x, 20000, 4);
    marks = process_marks(&d);
#if defined(HARNESS_AGX3_REVOKE_PTE_NOTE) && HARNESS_AGX3_REVOKE_PTE_NOTE
    CHECK(all_success(s, 4) && t != NULL && twin_get(t, 0) == 0u && model_pte_changes_of(&proc) == 1u &&
              marks == 0 && !proc.WalkedChangeMarked && A.PagingWalkedChanges == 1 && A.PagingWalkedChangeKind[0] == 1,
          "Item 50+: the revoke of a walked process's leaf notes PTE change without poisoning and is counted as a "
          "walked change (pte notes %u, marks %ld, revokes %ld)", model_pte_changes_of(&proc), (long)marks,
          (long)A.PagingWalkedChangeKind[0]);
#else
    CHECK(all_success(s, 4) && t != NULL && twin_get(t, 0) == 0u && marks == 1 && d == AGXW_RULE_A_DETAIL_REVOKED &&
              !proc.WalkedChangeMarked && A.PagingWalkedChanges == 1 && A.PagingWalkedChangeKind[0] == 1,
          "the revoke of a walked process's leaf keeps its own Rule A mark and is counted as a walked change "
          "(marks %ld detail %lu, revokes %ld)", (long)marks, (unsigned long)d, (long)A.PagingWalkedChangeKind[0]);
#endif

    begin("A", "b2_m3_drop_walked_counts");
    t = b2_leaf_x(x, s);
    b2_walked(FALSE, 0u);
    memset(u_ptes, 0, sizeof(u_ptes));
    s[3] = vidmm_update(0, 0x0u, 1u, 1u, U_LEAF_VA + 4096u, NULL, &proc, vidmm_table_page, 0);
    CHECK(all_success(s, 4) && t != NULL && twin_get(t, 0) == 0u && !proc.WalkedChangeMarked &&
              A.PagingWalkedChangeKind[2] == 1,
          "a drop that removes a walked process's valid entry is counted as a walked change (drops %ld)",
          (long)A.PagingWalkedChangeKind[2]);

    begin("A", "b2_m3_copy_walked_counts");
    ok = c_tables(x, y, tt);
    memset(u_ptes, 0, sizeof(u_ptes));
    for (unsigned i = 0; i < 8u; i++) u_ptes[i] = aperture_pte(20100 + i);
    s[0] = vidmm_update(0, 0x0u, 0, 8u, U_LEAF_VA + (UINT64_C(64) << 20), y, &proc, u_page5, 0);
    b2_walked(FALSE, 0u);
    f = model.g17_asid_flushes;
    memset(r, 0, sizeof(r));
    r[0].NumPageTableEntries = 8u;
    r[0].SrcPageTableAddress = C_VS;
    r[0].DstPageTableAddress = C_VD;
    s[1] = c_copy(r, 1u);
    marks = process_marks(&d);
    CHECK(ok && all_success(s, 2) && marks == 0 && !proc.WalkedChangeMarked &&
              model.g17_asid_flushes > f && A.PagingWalkedChangeKind[3] == 1,
          "Item 50 (R3 lifted): a COPY over a walked published process's valid entries flushes ASID, counts as a "
          "walked change, and does not mark the process (tables %d, marks %ld, asid flushes %u -> %u, copies %ld)",
          ok, (long)marks, f, model.g17_asid_flushes, (long)A.PagingWalkedChangeKind[3]);

    begin("A", "b2_m3_update_not_walked_no_mark");
    t = b2_leaf_x(x, s);
    s[3] = b2_invalidate_leaf0();
    marks = process_marks(&d);
    CHECK(all_success(s, 4) && t != NULL && twin_get(t, 0) == 0u && marks == 0 && !proc.WalkedChangeMarked &&
              A.PagingWalkedChanges == 0,
          "a change in a process never walked marks nothing (marks %ld, walked changes %ld)", (long)marks,
          (long)A.PagingWalkedChanges);

    begin("A", "b2_m3_no_walked_mark_refusal");
    t = b2_leaf_x(x, s);
    b2_walked(FALSE, 0u);
    s[3] = b2_invalidate_leaf0();
    {
        LONG m1 = process_marks(NULL);
        LONG m2 = process_marks(NULL);

        CHECK(all_success(s, 4) && m1 == 0 && m2 == 0 && A.PagingWalkedMarkRefusals == 0,
              "Item 50 (R3 lifted): submits after a walked page-table change are not refused (marks %ld/%ld, "
              "refusals %ld)", (long)m1, (long)m2, (long)A.PagingWalkedMarkRefusals);
    }
}

/* ---- 3. M4: a twin is never freed or reused while a live twin names it ---- */

/* A (no device) with a leaf twin on U_P4_PA and a directory twin naming it;
 * then B's InitialUpdate of U_P4_PA (VidMm recycled the page for B), which
 * reclaims A's leaf twin. Returns B's new twin. */
static PAGXW_PAGE_TABLE_SHADOW b2_m4_reclaim(PAGXW_PAGE_TABLE_SHADOW *leaf, PAGXW_PAGE_TABLE_SHADOW *dir,
                                            PAGXW_PAGE_TABLE_SHADOW *sys, int name_dir, int name_sys,
                                            NTSTATUS *s)
{
    A.ProcessList = &proc;
    proc.NumPasid = 1u;
    two_processes();
    procA.DeviceReferences = 0u;
    *leaf = make_twin(U_P4_PA, &procA, 0);
    *dir = make_twin(U_P5_PA, &procA, 0);
    *sys = make_twin(U_P6_PA, NULL, 0);
    if (*leaf != NULL && *dir != NULL && name_dir) {
        twin_set(*dir, 7, (uint64_t)(*leaf)->HardwarePhysicalAddress.QuadPart | 0x3u);
        (*dir)->LeafSummaryValid = FALSE;              /* written past the commit: every scan reads it */
    }
    if (*leaf != NULL && *sys != NULL && name_sys) {
        twin_set(*sys, 3, (uint64_t)(*leaf)->HardwarePhysicalAddress.QuadPart | UINT64_C(0xc0000000000c8b));
        (*sys)->LeafSummaryValid = FALSE;
    }
    memset(u_page4, 0x5a, sizeof(u_page4));
    model_add_cpu_page(u_page4, U_P4_PA);
    memset(u_ptes, 0, sizeof(u_ptes));
    *s = vidmm_update(0, 0x3u, 0, 8192u, U_LEAF_VA, NULL, &proc, u_page4, 0);
    return twin_of(U_P4_PA, &proc);
}

static void b2_m4_cases(void)
{
    PAGXW_PAGE_TABLE_SHADOW leaf, dir, sys, bt;
    NTSTATUS s;
    ULONG d = 0;
    LONG marks;

    begin("B", "b2_m4_reclaim_named_by_directory");
    bt = b2_m4_reclaim(&leaf, &dir, &sys, 1, 0, &s);
    marks = process_marks_of(&procA, &d);
    CHECK(s == 0 && bt != NULL && dir != NULL && twin_get(dir, 7) == 0u && marks == 1 && d == 40u &&
              A.PagingReclaimNamesInvalidated == 1 && model.g17_flush_notes >= 1u,
          "a reclaimed twin is freed only after A's directory no longer names it: the entry written invalid, A "
          "marked, counted and invalidated; B's update succeeds (0x%08x, entry 0x%llx, marks %ld detail %lu, "
          "invalidated %ld, flushes %u)", s, dir ? (unsigned long long)twin_get(dir, 7) : 0ull, (long)marks,
          (unsigned long)d, (long)A.PagingReclaimNamesInvalidated, model.g17_flush_notes);

    begin("B", "b2_m4_reclaim_named_by_paging_leaf");
    bt = b2_m4_reclaim(&leaf, &dir, &sys, 0, 1, &s);
    CHECK(s == 0 && bt != NULL && sys != NULL && twin_get(sys, 3) == 0u && A.PagingReclaimNamesInvalidated == 1,
          "the paging process's leaf naming the reclaimed twin is written invalid before the record is freed "
          "(0x%08x, entry 0x%llx, invalidated %ld)", s, sys ? (unsigned long long)twin_get(sys, 3) : 0ull,
          (long)A.PagingReclaimNamesInvalidated);

    begin("B", "b2_m4_reclaim_unnamed_changes_nothing");
    bt = b2_m4_reclaim(&leaf, &dir, &sys, 0, 0, &s);
    marks = process_marks_of(&procA, &d);
    CHECK(s == 0 && bt != NULL && marks == 0 && A.PagingReclaimNamesInvalidated == 0,
          "a reclaim of a twin nothing names marks nobody (0x%08x, marks %ld, invalidated %ld)", s, (long)marks,
          (long)A.PagingReclaimNamesInvalidated);
}

/* ---- 4. M1: past its bound the GPU off only after the bound elapsed ---- */

static void b2_m1_cases(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302;
    PAGXW_PAGE_TABLE_SHADOW t;
    NTSTATUS s[4], su;

    begin("C", "b2_m1_writer_clears_after_gate");
    b2_world();
    model_add_allocation(x);
    model_add_allocation(y);
    s[0] = vidmm_map(&dev, x, 20000, 4, 0, NULL);
    s[1] = vidmm_map(&dev, y, 20100, 4, 0, NULL);
    t = u_leaf_mapped(x, 20000, &s[2], &s[3]);
    model.shadow_writer = TRUE;
    model.gate_keeps_writer = TRUE;                   /* a read reference: the gate is free */
    model.writer_clear_after = 5u;
    u_ptes_aperture(20100);
    su = vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA, y, &proc, vidmm_table_page, 0);
    CHECK(all_success(s, 4) && su == 0 && t != NULL && leaf_names(twin_get(t, 0), (uintptr_t)y, 0) &&
              model.gpu_off_calls == 0u && A.G17GpuOff == 0 && model.delays >= 5u && model.delay_with_lock == 0u,
          "a writer that clears after the gate is waited for, outside DeviceLock, and the UPDATE applies with the "
          "GPU on (0x%08x, offs %u, waits %u, with lock %u)", su, model.gpu_off_calls, model.delays,
          model.delay_with_lock);

    begin("C", "b2_m1_writer_holds_past_bound");
    b2_world();
    model_add_allocation(x);
    model_add_allocation(y);
    s[0] = vidmm_map(&dev, x, 20000, 4, 0, NULL);
    s[1] = vidmm_map(&dev, y, 20100, 4, 0, NULL);
    t = u_leaf_mapped(x, 20000, &s[2], &s[3]);
    model.shadow_writer = TRUE;
    model.gate_keeps_writer = TRUE;
    u_ptes_aperture(20100);
    su = vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA, y, &proc, vidmm_table_page, 0);
    CHECK(all_success(s, 4) && su == 0 && t != NULL && leaf_names(twin_get(t, 0), (uintptr_t)y, 0) &&
              model.gpu_off_calls == 1u && A.G17GpuOff == 1 &&
              model.gpu_off_time >= (ULONGLONG)AGXW_PAGING_OWNER_WAIT_MS * 10000u && model.delay_with_lock == 0u,
          "a writer that never clears takes the GPU off only once the bound has elapsed, then the UPDATE applies "
          "(0x%08x, offs %u, the off at %llu ms)", su, model.gpu_off_calls,
          (unsigned long long)(model.gpu_off_time / 10000u));
}

/* ---- 5. Item 21: detail 197's two meanings ---- */

static void b2_197_cases(void)
{
    HANDLE x = (HANDLE)0x1301;
    NTSTATUS s[2];

    begin("C", "b2_197_distinct");
    CHECK(AGXW_PAGING_DETAIL_GPU_OFF_UNCONFIRMED != AGXW_PAGING_DETAIL_SHARED_REQUIRES_DIRECT,
          "the GPU off not confirmed and the shared surface's refusal have distinct details (%u, %u)",
          (unsigned)AGXW_PAGING_DETAIL_GPU_OFF_UNCONFIRMED, (unsigned)AGXW_PAGING_DETAIL_SHARED_REQUIRES_DIRECT);

    begin("C", "b2_197_shared_system_one_exit");
    model_add_allocation(x);
    memset(u_page5, 0, sizeof(u_page5));
    model_add_cpu_page(u_page5, U_P5_PA);
    s[0] = vidmm_map(&dev, x, 20000, 4, 0, NULL);
    model.leaf_shared_refusal = TRUE;
    u_ptes_aperture(20000);
    s[1] = vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA, x, NULL, u_page5, 0);
    CHECK(all_success(s, 2) && A.PagingFailureCount == 0 &&
              A.PagingNotEstablished[AGXW_NOT_ESTABLISHED_CLASS_LEAF] == 1 && model.gpu_off_calls == 0u,
          "a shared-surface refusal the drop cannot take (the paging process) takes the one exit as a leaf "
          "refusal, never the stop (0x%08x, failures %ld, leaf class %ld, offs %u)", s[1],
          (long)A.PagingFailureCount, (long)A.PagingNotEstablished[AGXW_NOT_ESTABLISHED_CLASS_LEAF],
          model.gpu_off_calls);
}

/* D197c (item 20): the latched drop names the process it marked. */
static void b2_197_latched_cases(void)
{
    HANDLE x = (HANDLE)0x1301;
    PAGXW_PAGE_TABLE_SHADOW t;
    NTSTATUS s[4];

    begin("C", "b2_197_latched_drop_names_process");
    t = b2_leaf_x(x, s);
    proc.OwnerProcessId = (HANDLE)(uintptr_t)0x1234u;
    proc.Flags = 0x2u;                                 /* a GDI process: guarded, markable */
    memset(u_ptes, 0, sizeof(u_ptes));
    s[3] = vidmm_update(0, 0x0u, 1u, 1u, U_LEAF_VA + 4096u, NULL, &proc, vidmm_table_page, 0);   /* dropped */
    CHECK(all_success(s, 4) && t != NULL && A.PagingFailureLatched == 1 && A.PagingDroppedUpdates >= 1 &&
              A.PagingFailureLatchedProcessId == 0x1234 && A.PagingFailureLatchedProcessFlags == 0x2,
          "the first drop's latched record names the process it marked: its owner pid and create flags (latched "
          "%ld, pid 0x%lx, flags 0x%lx)", (long)A.PagingFailureLatched, (unsigned long)A.PagingFailureLatchedProcessId,
          (unsigned long)A.PagingFailureLatchedProcessFlags);
}

/* ---- 6. K5: the implied UNMAP names the entry's resolved allocation ---- */

static void b2_k5_cases(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302, z = (HANDLE)0x1311, o = (HANDLE)0x1312, w = (HANDLE)0x1308;
    NTSTATUS s[2];
    int ok;

    begin("C", "b2_k5_implied_unmap_open_handle_not_mismatch");
    ok = v_tables(x, y);
    model_add_allocation(z);
    p8_open(o, z);
    s[0] = vidmm_map(&dev, o, 20400, 4, 0, NULL);
    p8_destroy_deferred(z);
    model_add_allocation(w);
    s[1] = vidmm_map(&dev, w, 20402, 4, 0, NULL);
    CHECK(ok && all_success(s, 2) && A.PagingMapDestroyPendingUnmapped == 1 && A.PagingUnmapHandleMismatches == 0,
          "the implied UNMAP of an open-handle entry names the allocation it resolved to and is no handle "
          "mismatch (tables %d, 0x%08x 0x%08x, pending unmapped %ld, mismatches %ld)", ok, s[0], s[1],
          (long)A.PagingMapDestroyPendingUnmapped, (long)A.PagingUnmapHandleMismatches);
}

/* ---- 7. M4 after a directory-level COPY ---- */

/* B's tables (c_tables) and a second directory (c_second_dir), both
 * directories mapped in the paging process (leaves 5 and 6); then a
 * directory COPY of directory 1's entry naming S's twin onto directory 2.
 * Returns directory 2's twin; *s_twin is S's. */
static PAGXW_PAGE_TABLE_SHADOW b2_dir_copy(PAGXW_PAGE_TABLE_SHADOW *s_twin, unsigned *index, NTSTATUS *s, int *ok)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302, tt = (HANDLE)0x1305, w = (HANDLE)0x1307, w2 = (HANDLE)0x1309;
    const unsigned d = ntasi_agx_uat_index(&AgxwHardwareProfile(&A)->uat, U_LEAF_VA, 2);
    DXGK_BUILDPAGINGBUFFER_COPY_RANGE r[1];
    PFN_NUMBER pfns[4];

    *ok = c_tables(x, y, tt);
    s[0] = c_second_dir();
    model_add_allocation(w);
    model_add_allocation(w2);
    for (unsigned i = 0; i < 4u; i++) pfns[i] = (PFN_NUMBER)((U_DIR_PA >> PAGE_SHIFT) + i);
    s[1] = vidmm_map(&dev, w, 30100, 4, 0, pfns);
    for (unsigned i = 0; i < 4u; i++) pfns[i] = (PFN_NUMBER)((U_P7_PA >> PAGE_SHIFT) + i);
    s[2] = vidmm_map(&dev, w2, 30200, 4, 0, pfns);
    memset(u_ptes, 0, sizeof(u_ptes));
    for (unsigned i = 0; i < 4u; i++) u_ptes[i] = aperture_pte(30100 + i);
    s[3] = vidmm_update(0, 0x0u, 20u, 4u, U_LEAF_VA + 5u * 16384u, w, &proc, vidmm_table_page, 0);
    memset(u_ptes, 0, sizeof(u_ptes));
    for (unsigned i = 0; i < 4u; i++) u_ptes[i] = aperture_pte(30200 + i);
    s[4] = vidmm_update(0, 0x0u, 24u, 4u, U_LEAF_VA + 6u * 16384u, w2, &proc, vidmm_table_page, 0);
    memset(r, 0, sizeof(r));
    r[0].NumPageTableEntries = 1u;
    r[0].SrcPageTableAddress = U_LEAF_VA + 5u * 16384u;
    r[0].SrcStartPteIndex = d + 1u;                    /* directory 1's entry naming S */
    r[0].DstPageTableAddress = U_LEAF_VA + 6u * 16384u;
    r[0].DstStartPteIndex = d + 1u;
    s[5] = c_copy(r, 1u);
    *s_twin = twin_of(U_P4_PA, &proc);
    *index = d + 1u;
    return twin_of(U_P7_PA, &proc);
}

static void b2_m4_dir_copy_cases(void)
{
    PAGXW_PAGE_TABLE_SHADOW d2, st, at;
    uint64_t named = 0;
    unsigned k = 0;
    NTSTATUS s[8];
    ULONG first = 0;
    LONG before, after;
    int ok;

    /* M4g: the COPY's destination summary holds what it now names. */
    begin("B", "b2_copy_directory_summary_holds_frame");
    d2 = b2_dir_copy(&st, &k, s, &ok);
    named = d2 != NULL ? twin_get(d2, k) : 0u;
    CHECK(ok && all_success(s, 6) && st != NULL && d2 != NULL &&
              (named & U_FRAME_MASK) == ((uint64_t)st->HardwarePhysicalAddress.QuadPart & U_FRAME_MASK) &&
              d2->LeafSummaryValid &&
              (d2->LeafFrameBloom & AgxwFrameBloomBit(AgxwUatEntryFrame(named))) != 0u,
          "a directory COPY records the table frame it writes in the destination's summary (tables %d, entry "
          "0x%llx, summary 0x%llx)", ok, (unsigned long long)named,
          d2 ? (unsigned long long)d2->LeafFrameBloom : 0ull);

    /* M4e: the child named only through the COPY is reclaimed for A. */
    begin("B", "b2_m4_reclaim_named_by_directory_copy");
    d2 = b2_dir_copy(&st, &k, s, &ok);
    s[6] = c_dir_link(0, k, 0u);                       /* VidMm writes directory 1's entry invalid */
    two_processes();
    proc.DeviceReferences = 0u;                        /* B keeps its process, drops its devices */
    before = process_marks_of(&proc, &first);
    memset(u_page4, 0x5a, sizeof(u_page4));
    memset(u_ptes, 0, sizeof(u_ptes));
    s[7] = vidmm_update(0, 0x3u, 0, 8192u, U_LEAF_VA + (UINT64_C(128) << 20), NULL, &procA, u_page4, 0);
    at = twin_of(U_P4_PA, &procA);
    after = process_marks_of(&proc, &first);
    CHECK(ok && all_success(s, 8) && st != NULL && d2 != NULL && at != NULL && twin_get(d2, k) == 0u &&
              after == before + 1 && (before != 0 || first == AGXW_RULE_B_DETAIL_RECLAIM_NAMED) &&
              A.PagingReclaimNamesInvalidated == 1,
          "a child named only through a directory COPY is unnamed before its record is freed for another process: "
          "the entry invalid, its owner marked (detail 40), counted once (tables %d, 0x%08x, entry 0x%llx, marks "
          "%ld -> %ld first %lu, invalidated %ld)", ok, s[7], d2 ? (unsigned long long)twin_get(d2, k) : 0ull,
          (long)before, (long)after, (unsigned long)first, (long)A.PagingReclaimNamesInvalidated);
}

/* ---- 8. The fresh reader at 01b242a5: C2, M3 (abort), L2, L9 ---- */

static void b2_c2_cases(void)
{
    PAGXW_PAGE_TABLE_SHADOW lt, u, dt, d2, st;
    NTSTATUS s[8];
    unsigned k = 0;
    ULONG d = 0;
    int ok;

    /* C2a: B's directory restored by VidMm names B's leaf twin and an
     * unowned twin U. */
    begin("B", "b2_c2_rebuilt_directory_unowned_refused");
    b2_world();
    memset(vidmm_table_page, 0, sizeof(vidmm_table_page));
    model_add_cpu_page(vidmm_table_page, U_LEAF_PA);
    memset(u_ptes, 0, sizeof(u_ptes));
    s[0] = vidmm_update(0, 0x3u, 0, 8192u, U_LEAF_VA, NULL, &proc, vidmm_table_page, 0);
    lt = twin_of(U_LEAF_PA, &proc);
    u = make_twin(UINT64_C(0x3d000000), NULL, 0);
    memset(vidmm_table_page3, 0, sizeof(vidmm_table_page3));
    model_add_cpu_page(vidmm_table_page3, U_DIR_PA);
    if (lt != NULL && u != NULL) {
        uint64_t e0 = (uint64_t)lt->HardwarePhysicalAddress.QuadPart | 0x3u;
        uint64_t e1 = (uint64_t)u->HardwarePhysicalAddress.QuadPart | 0x3u;
        memcpy(vidmm_table_page3 + 0 * 8, &e0, 8);
        memcpy(vidmm_table_page3 + 1 * 8, &e1, 8);
    }
    memset(u_ptes, 0, sizeof(u_ptes));
    s[1] = vidmm_update(1, 0x0u, 3u, 1u, 0, NULL, &proc, vidmm_table_page3, 0);
    dt = twin_of(U_DIR_PA, &proc);
    CHECK(all_success(s, 2) && lt != NULL && u != NULL && dt != NULL &&
              table_entry_names(twin_get(dt, 0), (uint64_t)lt->HardwarePhysicalAddress.QuadPart) &&
              twin_get(dt, 1) == 0u && page_get(vidmm_table_page3, 1) == 0u && A.PagingUnownedTwinRefused == 1 &&
              process_marks(&d) >= 1 && d == AGXW_RULE_A_DETAIL_REBUILD,
          "a rebuilt directory of B keeps B's own table and refuses the unowned twin: invalid in the twin and in "
          "VidMm's page, counted, B marked as for any unresolved pointer (entries 0x%llx 0x%llx, refused %ld, "
          "detail %lu)", dt ? (unsigned long long)twin_get(dt, 0) : 0ull,
          dt ? (unsigned long long)twin_get(dt, 1) : 0ull, (long)A.PagingUnownedTwinRefused, (unsigned long)d);

    /* C2b: a directory COPY of a pointer to an unowned twin into B's
     * directory 2 (the source entry written past the commit, as an older
     * rebuild could have left it). */
    begin("B", "b2_c2_copy_directory_unowned_refused");
    {
        HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302, tt = (HANDLE)0x1305, w = (HANDLE)0x1307,
               w2 = (HANDLE)0x1309;
        const unsigned dd = ntasi_agx_uat_index(&AgxwHardwareProfile(&A)->uat, U_LEAF_VA, 2);
        DXGK_BUILDPAGINGBUFFER_COPY_RANGE r[1];
        PAGXW_PAGE_TABLE_SHADOW d1;
        PFN_NUMBER pfns[4];

        ok = c_tables(x, y, tt);
        s[0] = c_second_dir();
        model_add_allocation(w);
        model_add_allocation(w2);
        for (unsigned i = 0; i < 4u; i++) pfns[i] = (PFN_NUMBER)((U_DIR_PA >> PAGE_SHIFT) + i);
        s[1] = vidmm_map(&dev, w, 30100, 4, 0, pfns);
        for (unsigned i = 0; i < 4u; i++) pfns[i] = (PFN_NUMBER)((U_P7_PA >> PAGE_SHIFT) + i);
        s[2] = vidmm_map(&dev, w2, 30200, 4, 0, pfns);
        memset(u_ptes, 0, sizeof(u_ptes));
        for (unsigned i = 0; i < 4u; i++) u_ptes[i] = aperture_pte(30100 + i);
        s[3] = vidmm_update(0, 0x0u, 20u, 4u, U_LEAF_VA + 5u * 16384u, w, &proc, vidmm_table_page, 0);
        memset(u_ptes, 0, sizeof(u_ptes));
        for (unsigned i = 0; i < 4u; i++) u_ptes[i] = aperture_pte(30200 + i);
        s[4] = vidmm_update(0, 0x0u, 24u, 4u, U_LEAF_VA + 6u * 16384u, w2, &proc, vidmm_table_page, 0);
        d1 = twin_of(U_DIR_PA, &proc);
        u = make_twin(UINT64_C(0x3d000000), NULL, 0);
        k = dd + 3u;
        if (d1 != NULL && u != NULL) {
            twin_set(d1, k, (uint64_t)u->HardwarePhysicalAddress.QuadPart | 0x3u);
            d1->LeafSummaryValid = FALSE;
        }
        memset(r, 0, sizeof(r));
        r[0].NumPageTableEntries = 1u;
        r[0].SrcPageTableAddress = U_LEAF_VA + 5u * 16384u;
        r[0].SrcStartPteIndex = k;
        r[0].DstPageTableAddress = U_LEAF_VA + 6u * 16384u;
        r[0].DstStartPteIndex = k;
        s[5] = c_copy(r, 1u);
        d2 = twin_of(U_P7_PA, &proc);
        st = u;
        CHECK(ok && all_success(s, 6) && d1 != NULL && st != NULL && d2 != NULL && twin_get(d2, k) == 0u &&
                  A.PagingUnownedTwinRefused == 1 && A.PagingCopyEntriesInvalidated == 1,
              "a directory COPY never puts a pointer to an unowned twin into B's tree: invalid, counted, marked as "
              "for any unresolved pointer (tables %d, entry 0x%llx, refused %ld, copy invalidated %ld)", ok,
              d2 ? (unsigned long long)twin_get(d2, k) : 0ull, (long)A.PagingUnownedTwinRefused,
              (long)A.PagingCopyEntriesInvalidated);
    }
}

/* M3 (abort): B's leaf twin (X at entry 0) receives a level-1 UPDATE: the
 * prepare zeroes the found twin (a change of level), then the table entry
 * is refused (a zero-flagged pointer, 182), the transaction aborts, and the one exit
 * prepares again. */
static void b2_m3_abort_cases(void)
{
    HANDLE x = (HANDLE)0x1301;
    PAGXW_PAGE_TABLE_SHADOW t;
    NTSTATUS s[4];
    LONG zeroed;
    unsigned f;

    begin("A", "b2_m3_abort_zeroed_twin_flushes");
    t = b2_leaf_x(x, s);
    zeroed = A.PagingTwinReuseZeroedLevel;
    f = model.g17_flush_notes;
    memset(u_ptes, 0, sizeof(u_ptes));
    u_ptes[0] = table_pte(0, UINT64_C(0x3d400000));
    u_ptes[0].Zero = 1;                               /* refused (182) after the prepare */
    s[3] = vidmm_update(1, 0x0u, 3u, 1u, 0, NULL, &proc, vidmm_table_page, 0);
    CHECK(all_success(s, 4) && t != NULL && twin_get(t, 0) == 0u && A.PagingTwinReuseZeroedLevel == zeroed + 1 &&
              model.g17_flush_notes > f && A.PagingChangeFlushes >= 1,
          "a found twin zeroed in prepare is a change even when the UPDATE then aborts: it ends with the "
          "invalidate before the request returns (0x%08x, leaf 0x%llx, zeroed %ld -> %ld, flushes %u -> %u)", s[3],
          t ? (unsigned long long)twin_get(t, 0) : 0ull, (long)zeroed, (long)A.PagingTwinReuseZeroedLevel, f,
          model.g17_flush_notes);
}

/* L2: a kept failure after a drop replaces the latched process with its own
 * (a MAP names no process: 0 and 0xffffffff). */
static void b2_l2_cases(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302;
    PAGXW_PAGE_TABLE_SHADOW t;
    NTSTATUS s[5];

    begin("C", "b2_l2_fail_closed_replaces_process");
    t = b2_leaf_x(x, s);
    proc.OwnerProcessId = (HANDLE)(uintptr_t)0x1234u;
    proc.Flags = 0x2u;
    memset(u_ptes, 0, sizeof(u_ptes));
    s[3] = vidmm_update(0, 0x0u, 1u, 1u, U_LEAF_VA + 4096u, NULL, &proc, vidmm_table_page, 0);   /* dropped */
    model_add_allocation(y);
    s[4] = vidmm_map(&dev, y, 20000, 4, 0, NULL);      /* a live overlap: kept, the stop */
    CHECK(all_success(s, 4) && t != NULL && !NT_SUCCESS(s[4]) && A.PagingFailureCount == 1 &&
              A.PagingFailureLatchedProcessId == 0 && A.PagingFailureLatchedProcessFlags == (LONG)0xffffffffu,
          "a kept failure replaces the latched record's process with its own, here none (0x%08x, failures %ld, pid "
          "0x%lx, flags 0x%lx)", s[4], (long)A.PagingFailureCount, (unsigned long)A.PagingFailureLatchedProcessId,
          (unsigned long)A.PagingFailureLatchedProcessFlags);

    begin("C", "b2_l2_fail_closed_update_names_its_process");
    t = b2_leaf_x(x, s);
    two_processes();
    proc.OwnerProcessId = (HANDLE)(uintptr_t)0x1234u;
    proc.Flags = 0x2u;
    procA.OwnerProcessId = (HANDLE)(uintptr_t)0x5678u;
    procA.Flags = 0x0u;
    memset(u_ptes, 0, sizeof(u_ptes));
    s[3] = vidmm_update(0, 0x0u, 1u, 1u, U_LEAF_VA + 4096u, NULL, &proc, vidmm_table_page, 0);   /* dropped */
    s[4] = vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA, NULL, &procA, NULL, 0);                         /* kept */
    CHECK(all_success(s, 4) && t != NULL && !NT_SUCCESS(s[4]) && A.PagingFailureCount == 1 &&
              A.PagingFailureLatchedProcessId == 0x5678 && A.PagingFailureLatchedProcessFlags == 0,
          "a kept UPDATE failure replaces the latched record's process with the UPDATE's (0x%08x, failures %ld, "
          "pid 0x%lx, flags 0x%lx)", s[4], (long)A.PagingFailureCount,
          (unsigned long)A.PagingFailureLatchedProcessId, (unsigned long)A.PagingFailureLatchedProcessFlags);
}

/* L9: the M4 un-naming of a walked owner's directory records one drop. */
static void b2_l9_cases(void)
{
    PAGXW_PAGE_TABLE_SHADOW leaf, dir, sys, bt;
    NTSTATUS s;
    ULONG d = 0;
    LONG marks;

    begin("B", "b2_l9_unname_walked_owner_once");
    model.walked[model.walkeds++] = &procA;           /* A ran GPU work before it dropped its devices */
    bt = b2_m4_reclaim(&leaf, &dir, &sys, 1, 0, &s);
    marks = process_marks_of(&procA, &d);
    CHECK(s == 0 && bt != NULL && dir != NULL && twin_get(dir, 7) == 0u && marks == 1 && d == 40u &&
              A.PagingReclaimNamesInvalidated == 1,
          "the un-naming of a walked owner's directory marks it once, detail 40, one drop record (marks %ld detail "
          "%lu, invalidated %ld)", (long)marks, (unsigned long)d, (long)A.PagingReclaimNamesInvalidated);
}

static void cases_boot2_paging(void)
{
    b2_rebuild_dead_allocation_frame();
    b2_rebuild_destroy_pending_frame();
    b2_rebuild_same_allocation_other_offset();
    b2_rebuild_paging_process_reused_frame();
    b2_rebuild_shared_allocation_kept();
    b2_rebuild_no_twin_at_address();
    b2_m3_unmap_nothing_revoked_flushes();
    b2_m3_update_flush_cases();
    b2_m3_copy_over_valid_flushes();
    b2_m3_case_b();
    b2_m3_case_a();
    b2_m4_cases();
    b2_m1_cases();
    b2_197_cases();
    b2_197_latched_cases();
    b2_k5_cases();
    b2_m4_dir_copy_cases();
    b2_c2_cases();
    b2_m3_abort_cases();
    b2_l2_cases();
    b2_l9_cases();
}
