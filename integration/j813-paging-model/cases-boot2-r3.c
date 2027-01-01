/* SPDX-License-Identifier: MIT
 *
 * Boot 2, C2 round 3 (FAILURE-MODES-boot2-paging.md section 9; the delta
 * reader at 22fd4848): rule A at every door, B's un-naming, D, the census,
 * and the controls of the ordinary flow. Included by run.py after
 * cases-boot2-paging.c (its helpers in scope) and before the reader's own
 * file, cases-boot2-reader.c; its entry is cases_boot2_r3().
 */

static uint8_t r3_page_a[16384] __attribute__((aligned(16384)));
#define R3_A_PA UINT64_C(0x3e400000) /* a table page of no process (the paging process's) */

/* The four 4 KiB pages of a table page, consecutive. */
static void r3_pfns(uint64_t pa, PFN_NUMBER *p)
{
    for (unsigned i = 0; i < 4u; i++)
        p[i] = (PFN_NUMBER)((pa >> PAGE_SHIFT) + i);
}

/* VidMm maps a table page into the aperture (allocationless): its twin, if
 * any, is bound there. */
static NTSTATUS r3_map_table(uint64_t pa, SIZE_T ap)
{
    PFN_NUMBER p[4];

    r3_pfns(pa, p);
    return vidmm_map(NULL, NULL, ap, 4, 0, p);
}

/* VidMm's new table of `process` at level `level` on `page` (`pa`):
 * InitialUpdate, Repeat, every entry invalid. */
static NTSTATUS r3_table(UINT level, void *page, uint64_t pa, PAGXW_PROCESS process, UINT64 va)
{
    memset(page, 0, 16384);
    model_add_cpu_page(page, pa);
    memset(u_ptes, 0, sizeof(u_ptes));
    return vidmm_update(level, 0x3u, 0, level == 0u ? 8192u : agxw_page_table_entry_count(level), level == 0u ? va : 0,
                        NULL, process, page, 0);
}

/* One table pointer: entry `index` of `process`'s level-`level` table on
 * `page` is `pte`. */
static NTSTATUS r3_name(UINT level, void *page, PAGXW_PROCESS process, unsigned index, DXGK_PTE pte)
{
    memset(u_ptes, 0, sizeof(u_ptes));
    u_ptes[0] = pte;
    return vidmm_update(level, 0x0u, index, 1u, 0, NULL, process, page, 0);
}

static DXGK_PTE r3_ap(SIZE_T ap) { return table_pte(AGXW_SEGMENT_APERTURE, (uint64_t)ap * PAGE_SIZE); }

/* A process object in the second slot (procA), fresh, linked after B. */
static void r3_new_proc_a(void)
{
    memset(&procA, 0, sizeof(procA));
    procA.Magic = AGXW_PROCESS_MAGIC;
    procA.Adapter = &A;
    procA.NumPasid = 1u;
    proc.Next = &procA;
}

/* DestroyProcess of procA: unlinked, then its twins released (Process.c). */
static void r3_destroy_proc_a(void)
{
    proc.Next = NULL;
    AgxwReleasePageTableShadowsForProcessLocked(&A, &procA);
}

static unsigned r3_twins_of(HANDLE owner)
{
    unsigned n = 0u;

    for (unsigned i = 0; i < SHADOWS; i++)
        if (shadows[i].InUse && shadows[i].OwnerProcess == owner)
            n++;
    return n;
}

/* ---- The controls of the ordinary flow (pass before and after) ---- */

static void r3_controls(void)
{
    PAGXW_PAGE_TABLE_SHADOW lt, dt, st;
    HANDLE x = (HANDLE)0x1501;
    NTSTATUS s[12];
    ULONG d = 0;
    uint64_t e0;
    int ok;
    LONG marks_a;

    /* Parent first, by segment 0: D1 makes the child's twin; the child's own
     * InitialUpdate then finds it (boot 178's 16 P8TwinZeroInitial). */
    begin("B", "b2_r3_ctl_parent_first_seg0");
    b2_world();
    s[0] = r3_table(1, vidmm_table_page3, U_DIR_PA, &proc, 0);
    s[1] = r3_name(1, vidmm_table_page3, &proc, 3u, table_pte(0, U_LEAF_PA));
    lt = twin_of(U_LEAF_PA, &proc);
    s[2] = r3_table(0, vidmm_table_page, U_LEAF_PA, &proc, U_LEAF_VA);
    dt = twin_of(U_DIR_PA, &proc);
    CHECK(all_success(s, 3) && lt != NULL && dt != NULL && twin_of(U_LEAF_PA, &proc) == lt &&
              table_entry_names(twin_get(dt, 3), (uint64_t)lt->HardwarePhysicalAddress.QuadPart) &&
              process_marks(&d) == 0 && A.PagingTwinReuseZeroedInitial == 1 && A.PagingTwinReuseZeroedLevel == 0 &&
              A.PagingUnnamedLevel == 0 && A.PagingSystemNotEstablished == 0,
          "parent first by segment 0, then the child's InitialUpdate: the parent's entry kept, nobody marked, "
          "nothing un-named (entry 0x%llx, marks %ld, zeroed initial %ld level %ld, un-named %ld)",
          dt ? (unsigned long long)twin_get(dt, 3) : 0ull, (long)process_marks(NULL),
          (long)A.PagingTwinReuseZeroedInitial, (long)A.PagingTwinReuseZeroedLevel, (long)A.PagingUnnamedLevel);

    /* Child first, then the parent by aperture offset. */
    begin("B", "b2_r3_ctl_child_first_aperture");
    b2_world();
    s[0] = r3_table(0, vidmm_table_page, U_LEAF_PA, &proc, U_LEAF_VA);
    s[1] = r3_map_table(U_LEAF_PA, 42000);
    s[2] = r3_table(1, vidmm_table_page3, U_DIR_PA, &proc, 0);
    s[3] = r3_name(1, vidmm_table_page3, &proc, 3u, r3_ap(42000));
    lt = twin_of(U_LEAF_PA, &proc);
    dt = twin_of(U_DIR_PA, &proc);
    CHECK(all_success(s, 4) && lt != NULL && dt != NULL &&
              table_entry_names(twin_get(dt, 3), (uint64_t)lt->HardwarePhysicalAddress.QuadPart) &&
              process_marks(&d) == 0,
          "child first, then the parent by aperture: admitted, nobody marked (entry 0x%llx, marks %ld)",
          dt ? (unsigned long long)twin_get(dt, 3) : 0ull, (long)process_marks(NULL));

    /* A table evicted and rebound at a new aperture page with its own
     * contents and level, then named by its parent by aperture. */
    begin("B", "b2_r3_ctl_evict_rebind_aperture");
    b2_world();
    model_add_allocation(x);
    s[0] = vidmm_map(&dev, x, 20000, 4, 0, NULL);
    lt = u_leaf_mapped(x, 20000, &s[1], &s[2]);
    s[3] = r3_map_table(U_LEAF_PA, 42000);
    s[4] = r3_table(1, vidmm_table_page3, U_DIR_PA, &proc, 0);
    s[5] = r3_name(1, vidmm_table_page3, &proc, 3u, r3_ap(42000));
    e0 = lt != NULL ? twin_get(lt, 0) : 0u;
    s[6] = vidmm_unmap(NULL, NULL, 42000, 4);
    s[7] = r3_map_table(U_LEAF_PA, 47000);
    s[8] = r3_name(1, vidmm_table_page3, &proc, 3u, r3_ap(47000));
    dt = twin_of(U_DIR_PA, &proc);
    CHECK(all_success(s, 9) && lt != NULL && dt != NULL && e0 != 0u && twin_get(lt, 0) == e0 &&
              lt->BackingBound && lt->BackingAperturePage == 47000u &&
              table_entry_names(twin_get(dt, 3), (uint64_t)lt->HardwarePhysicalAddress.QuadPart) &&
              process_marks(&d) == 0,
          "an evicted table rebound at a new aperture page keeps its contents and level and is admitted by "
          "aperture (leaf[0] 0x%llx -> 0x%llx, bound %d at %zu, entry 0x%llx, marks %ld)", (unsigned long long)e0,
          lt ? (unsigned long long)twin_get(lt, 0) : 0ull, lt ? (int)lt->BackingBound : 0,
          lt ? (size_t)lt->BackingAperturePage : (size_t)0, dt ? (unsigned long long)twin_get(dt, 3) : 0ull,
          (long)process_marks(NULL));

    /* (e1) A process builds a tree, exits and is replaced, twenty times,
     * while B is alive and walked. */
    begin("B", "b2_r3_ctl_exit_replace_twenty");
    b2_world();
    s[0] = r3_table(0, vidmm_table_page, U_LEAF_PA, &proc, U_LEAF_VA);
    s[1] = r3_table(1, vidmm_table_page3, U_DIR_PA, &proc, 0);
    s[2] = r3_name(1, vidmm_table_page3, &proc, 3u, table_pte(0, U_LEAF_PA));
    b2_walked(FALSE, 0u);
    ok = all_success(s, 3);
    marks_a = 0;
    for (unsigned i = 0; i < 20u; i++) {
        r3_new_proc_a();
        s[3] = r3_table(0, u_page4, U_P4_PA, &procA, U_LEAF_VA);
        s[4] = r3_table(1, u_page5, U_P5_PA, &procA, 0);
        s[5] = r3_name(1, u_page5, &procA, 3u, table_pte(0, U_P4_PA));
        ok = ok && all_success(s + 3, 3) && r3_twins_of(&procA) == 2u;
        marks_a += process_marks_of(&procA, NULL);
        r3_destroy_proc_a();
        ok = ok && r3_twins_of(&procA) == 0u;
    }
    lt = twin_of(U_LEAF_PA, &proc);
    dt = twin_of(U_DIR_PA, &proc);
    CHECK(ok && lt != NULL && dt != NULL &&
              table_entry_names(twin_get(dt, 3), (uint64_t)lt->HardwarePhysicalAddress.QuadPart) &&
              process_marks(&d) == 0 && marks_a == 0 && A.PagingGpuOffs == 0 && !model.gpu_off &&
              A.PagingSystemNotEstablished == 0 && A.PagingReleaseSystemUnnamed == 0 &&
              A.PagingReleaseClientNamed == 0 && A.PagingReclaimNamesInvalidated == 0,
          "twenty exits and replacements beside a walked B: nobody marked, no GPU off, no hole state, nothing "
          "un-named (ok %d, B marks %ld, the exiting marks %ld, offs %ld, hole %ld, system %ld, client %ld)", ok,
          (long)process_marks(NULL), (long)marks_a, (long)A.PagingGpuOffs, (long)A.PagingSystemNotEstablished,
          (long)A.PagingReleaseSystemUnnamed, (long)A.PagingReleaseClientNamed);

    /* (e2) The same, with the paging process's directory naming the exiting
     * process's leaf at each destroy (by aperture, admitted under E). */
    begin("B", "b2_r3_ctl_exit_paging_names");
    b2_world();
    s[0] = r3_table(0, vidmm_table_page, U_LEAF_PA, &proc, U_LEAF_VA);
    s[1] = r3_table(1, vidmm_table_page3, U_DIR_PA, &proc, 0);
    s[2] = r3_name(1, vidmm_table_page3, &proc, 3u, table_pte(0, U_LEAF_PA));
    s[3] = r3_table(1, u_page6, U_P6_PA, NULL, 0);
    b2_walked(FALSE, 0u);
    ok = all_success(s, 4);
    marks_a = 0;
    {
        int named_each = 1, cut_each = 1;

        for (unsigned i = 0; i < 20u; i++) {
            r3_new_proc_a();
            s[4] = r3_table(0, u_page4, U_P4_PA, &procA, U_LEAF_VA);
            s[5] = r3_map_table(U_P4_PA, 46000);
            s[6] = r3_table(1, u_page5, U_P5_PA, &procA, 0);
            s[7] = r3_name(1, u_page5, &procA, 3u, table_pte(0, U_P4_PA));
            s[8] = r3_name(1, u_page6, NULL, 5u, r3_ap(46000));
            st = twin_of(U_P6_PA, NULL);
            lt = twin_of(U_P4_PA, &procA);
            ok = ok && all_success(s + 4, 5);
            named_each = named_each && st != NULL && lt != NULL &&
                         table_entry_names(twin_get(st, 5), (uint64_t)lt->HardwarePhysicalAddress.QuadPart);
            marks_a += process_marks_of(&procA, NULL);
            r3_destroy_proc_a();
            cut_each = cut_each && st != NULL && twin_get(st, 5) == 0u;
            s[9] = vidmm_unmap(NULL, NULL, 46000, 4);
            ok = ok && s[9] == 0;
        }
        CHECK(ok && named_each && process_marks(&d) == 0 && marks_a == 0 && A.PagingGpuOffs == 0 &&
                  !model.gpu_off && A.PagingSystemNotEstablished == 0 && A.PagingReleaseClientNamed == 0,
              "twenty exits with the paging process naming the exiting leaf: nobody marked, no GPU off, no hole "
              "state (ok %d, named %d, B marks %ld, the exiting marks %ld, offs %ld, hole %ld)", ok, named_each,
              (long)process_marks(NULL), (long)marks_a, (long)A.PagingGpuOffs, (long)A.PagingSystemNotEstablished);
        CHECK(cut_each && A.PagingReleaseSystemUnnamed == 20,
              "and at each destroy the paging process's entry is un-named and counted, one per destroy (cut %d, "
              "system un-named %ld)", cut_each, (long)A.PagingReleaseSystemUnnamed);
    }
}

/* ---- Red: the doors, B, D and the census ---- */

static void r3_red(void)
{
    PAGXW_PAGE_TABLE_SHADOW lt, dt, st, u, t, nt, rt, d2, ot;
    NTSTATUS s[16];
    ULONG d = 0;
    uint64_t e0;
    unsigned n0;
    LONG z0;

    /* D: a client sends the initial-table-leaf shape naming its own table page. */
    begin("B", "b2_r3_d_initial_leaf_client");
    b2_world();
    s[0] = r3_table(1, vidmm_table_page3, U_DIR_PA, &proc, 0);
    t = twin_of(U_DIR_PA, &proc);
    n0 = r3_twins_of(&proc);
    memset(u_page4, 0, sizeof(u_page4));
    model_add_cpu_page(u_page4, U_P4_PA);
    memset(u_ptes, 0, sizeof(u_ptes));
    u_ptes[0] = table_pte(0, U_DIR_PA);
    s[1] = vidmm_update(0, 0x2u, 0, 1u, U_LEAF_VA, NULL, &proc, u_page4, 0);
    lt = twin_of(U_P4_PA, &proc);
    CHECK(all_success(s, 2) && t != NULL && twin_of(U_DIR_PA, &proc) == t &&
              (lt == NULL || (twin_get(lt, 0) & UINT64_C(0x0000ffffffffc000)) !=
                                 (uint64_t)t->HardwarePhysicalAddress.QuadPart) &&
              (lt == NULL || twin_get(lt, 0) == 0u) && r3_twins_of(&proc) <= n0 + 1u && process_marks(&d) >= 1 &&
              d == AGXW_RULE_D_DETAIL_TABLE_AS_DATA,
          "D: a client's initial-table-leaf shape over its own table page maps no twin as data: success, the entry "
          "invalid, the process marked with rule D's own detail, 41 (0x%08x, leaf[0] 0x%llx, table twin 0x%llx, twins "
          "%u -> %u, marks %ld, detail %lu)",
          s[1], lt ? (unsigned long long)twin_get(lt, 0) : 0ull,
          t ? (unsigned long long)t->HardwarePhysicalAddress.QuadPart : 0ull, n0, r3_twins_of(&proc),
          (long)process_marks(NULL), (unsigned long)d);

    /* Release: the paging process's directory names B's leaf twin, B is
     * destroyed, and the freed record becomes another process's twin. */
    begin("B", "b2_r3_release_unnames_system_directory");
    b2_world();
    s[0] = r3_table(0, vidmm_table_page, U_LEAF_PA, &proc, U_LEAF_VA);
    s[1] = r3_map_table(U_LEAF_PA, 42000);
    s[2] = r3_table(1, u_page6, U_P6_PA, NULL, 0);
    s[3] = r3_name(1, u_page6, NULL, 5u, r3_ap(42000));
    lt = twin_of(U_LEAF_PA, &proc);
    st = twin_of(U_P6_PA, NULL);
    e0 = st != NULL ? twin_get(st, 5) : 0u;
    r3_new_proc_a();
    A.ProcessList = &procA;          /* B's DestroyProcess: unlinked, its twins released */
    proc.Next = NULL;
    AgxwReleasePageTableShadowsForProcessLocked(&A, &proc);
    nt = make_twin(U_P5_PA, &procA, 0);
    CHECK(all_success(s, 4) && lt != NULL && st != NULL && e0 != 0u && nt != NULL && twin_get(st, 5) == 0u &&
              !table_entry_names(twin_get(st, 5), (uint64_t)nt->HardwarePhysicalAddress.QuadPart) &&
              A.PagingReleaseSystemUnnamed == 1 && process_marks_of(&procA, NULL) == 0 &&
              A.PagingSystemNotEstablished == 0,
          "a released twin is un-named in the paging process's directory first: the entry invalid, counted, never "
          "naming the record's next twin; nobody marked, no hole state (entry 0x%llx -> 0x%llx, next twin 0x%llx, "
          "counted %ld, hole %ld)", (unsigned long long)e0, st ? (unsigned long long)twin_get(st, 5) : 0ull,
          nt ? (unsigned long long)nt->HardwarePhysicalAddress.QuadPart : 0ull, (long)A.PagingReleaseSystemUnnamed,
          (long)A.PagingSystemNotEstablished);

    /* (d): another process's twin the preflight refuses (its owner record fails
     * validation) makes that entry invalid; the update's other entry is
     * written. */
    begin("B", "b2_r3_seg0_other_owner_entry_only");
    b2_world();
    r3_new_proc_a();
    s[0] = r3_table(0, vidmm_table_page, U_LEAF_PA, &proc, U_LEAF_VA);
    lt = twin_of(U_LEAF_PA, &proc);
    ot = make_twin(U_P4_PA, &procA, 0);
    s[1] = r3_table(1, vidmm_table_page3, U_DIR_PA, &proc, 0);
    procA.Magic = 0u;                /* the other owner's record no longer validates (191) */
    memset(u_ptes, 0, sizeof(u_ptes));
    u_ptes[0] = table_pte(0, U_P4_PA);
    u_ptes[1] = table_pte(0, U_LEAF_PA);
    s[2] = vidmm_update(1, 0x0u, 3u, 2u, 0, NULL, &proc, vidmm_table_page3, 0);
    dt = twin_of(U_DIR_PA, &proc);
    procA.Magic = AGXW_PROCESS_MAGIC;
    CHECK(all_success(s, 3) && lt != NULL && ot != NULL && dt != NULL && twin_get(dt, 3) == 0u &&
              table_entry_names(twin_get(dt, 4), (uint64_t)lt->HardwarePhysicalAddress.QuadPart) &&
              A.PagingTableRefusedOwner == 1,
          "(d) another process's twin that cannot be reclaimed makes only that entry invalid: counted as another "
          "owner, the other entry written (0x%08x, entries 0x%llx 0x%llx, refused owner %ld)", s[2],
          dt ? (unsigned long long)twin_get(dt, 3) : 0ull, dt ? (unsigned long long)twin_get(dt, 4) : 0ull,
          (long)A.PagingTableRefusedOwner);

    /* B's claim of an unowned twin the paging process's directory names. */
    begin("B", "b2_r3_claim_unnames_system_entry");
    b2_world();
    s[0] = r3_table(0, u_page4, U_P4_PA, NULL, U_SYS_VA);
    s[1] = r3_map_table(U_P4_PA, 41000);
    s[2] = r3_table(1, u_page6, U_P6_PA, NULL, 0);
    s[3] = r3_name(1, u_page6, NULL, 2u, r3_ap(41000));
    u = twin_of(U_P4_PA, NULL);
    st = twin_of(U_P6_PA, NULL);
    e0 = st != NULL ? twin_get(st, 2) : 0u;
    s[4] = r3_table(0, u_page4, U_P4_PA, &proc, U_LEAF_VA);
    CHECK(all_success(s, 5) && u != NULL && st != NULL && e0 != 0u && twin_of(U_P4_PA, &proc) == u &&
              twin_get(st, 2) == 0u && A.PagingUnnamedClaim == 1 && A.PagingSystemNotEstablished >= 1 &&
              A.PagingTwinReuseZeroedOwner == 1,
          "B's claim of an unowned twin un-names the paging process's entry first: invalid, counted, the hole "
          "state set (entry 0x%llx -> 0x%llx, claim un-named %ld, hole %ld, claims %ld)", (unsigned long long)e0,
          st ? (unsigned long long)twin_get(st, 2) : 0ull, (long)A.PagingUnnamedClaim,
          (long)A.PagingSystemNotEstablished, (long)A.PagingTwinReuseZeroedOwner);

    /* D5: SetRoot on a page whose twin is unowned and holds entries. */
    begin("B", "b2_r3_bind_root_unowned_untouched");
    {
        NTSTATUS sm;
        PAGXW_PAGE_TABLE_SHADOW sh = bind_twin(13, 80000, 0x1300000u, &sm);

        set_root_world((uint64_t)sh->HardwarePhysicalAddress.QuadPart);
        u = make_twin(0x3b400000ull, NULL, 0xcd);
        e0 = u != NULL ? first_entry(u) : 0u;
        z0 = A.PagingTwinReuseZeroedOwner;
        set_root(0, 0x3b400000ull);
        CHECK(sm == 0 && u != NULL && u->InUse && u->OwnerProcess == NULL && first_entry(u) == e0 &&
                  A.PagingTwinReuseZeroedOwner == z0 && model.set_root_published == 0u && process_marks(NULL) == 1,
              "D5: a root bind over an unowned twin aborts with nothing touched: the twin's entries kept, nothing "
              "claimed or published, B's devices in error (entry 0x%llx -> 0x%llx, claims %ld -> %ld, marks %ld)",
              (unsigned long long)e0, u ? (unsigned long long)first_entry(u) : 0ull, (long)z0,
              (long)A.PagingTwinReuseZeroedOwner, (long)process_marks(NULL));
    }

    /* The doors' census, by door and form, and the refusals by reason. */
    begin("B", "b2_r3_door_census");
    b2_world();
    r3_new_proc_a();
    s[0] = r3_table(1, vidmm_table_page3, U_DIR_PA, &proc, 0);              /* B's directory D */
    s[1] = r3_name(1, vidmm_table_page3, &proc, 3u, table_pte(0, U_LEAF_PA)); /* segment 0, created */
    s[2] = r3_name(1, vidmm_table_page3, &proc, 3u, table_pte(0, U_LEAF_PA)); /* segment 0, found */
    s[3] = r3_map_table(U_LEAF_PA, 42000);
    s[4] = r3_name(1, vidmm_table_page3, &proc, 4u, r3_ap(42000));          /* aperture, found */
    u = make_twin(R3_A_PA, NULL, 0);
    s[5] = r3_map_table(R3_A_PA, 40000);
    s[6] = r3_name(1, vidmm_table_page3, &proc, 5u, r3_ap(40000));          /* refused: no owner */
    s[7] = r3_table(2, u_page6, U_P6_PA, &proc, 0);                          /* B's root */
    rt = twin_of(U_P6_PA, &proc);
    e0 = rt != NULL ? (uint64_t)rt->HardwarePhysicalAddress.QuadPart : 0u;
    s[8] = r3_name(1, vidmm_table_page3, &proc, 6u, table_pte(0, U_P6_PA));  /* refused: a root */
    s[9] = r3_table(1, u_page7, U_P7_PA, &proc, 0);                          /* B's second directory */
    s[10] = r3_map_table(U_P7_PA, 43000);
    s[11] = r3_name(1, vidmm_table_page3, &proc, 7u, r3_ap(43000));         /* refused: wrong level */
    ot = make_twin(U_P8_PA, &procA, 0);
    s[12] = r3_map_table(U_P8_PA, 44000);
    s[13] = r3_name(1, vidmm_table_page3, &proc, 8u, r3_ap(44000));         /* refused: another owner */
    lt = twin_of(U_LEAF_PA, &proc);
    dt = twin_of(U_DIR_PA, &proc);
    d2 = twin_of(U_P7_PA, &proc);
    (void)memset(r3_page_a, 0, sizeof(r3_page_a));
    CHECK(all_success(s, 14) && lt != NULL && dt != NULL && u != NULL && rt != NULL && d2 != NULL && ot != NULL &&
              table_entry_names(twin_get(dt, 3), (uint64_t)lt->HardwarePhysicalAddress.QuadPart) &&
              table_entry_names(twin_get(dt, 4), (uint64_t)lt->HardwarePhysicalAddress.QuadPart) &&
              twin_get(dt, 5) == 0u && twin_get(dt, 6) == 0u && twin_get(dt, 7) == 0u && twin_get(dt, 8) == 0u &&
              (uint64_t)rt->HardwarePhysicalAddress.QuadPart == e0 && A.PagingDoorSeg0Created == 1 &&
              A.PagingDoorSeg0Found == 1 && A.PagingDoorApertureFound == 1 && A.PagingUnownedTwinRefused == 1 &&
              A.PagingTableRefusedRoot == 1 && A.PagingTableRefusedLevel == 1 && A.PagingTableRefusedOwner == 1,
          "the census by door and form and the refusals by reason (entries 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx "
          "0x%llx; created %ld found %ld aperture %ld; unowned %ld root %ld level %ld owner %ld)",
          dt ? (unsigned long long)twin_get(dt, 3) : 0ull, dt ? (unsigned long long)twin_get(dt, 4) : 0ull,
          dt ? (unsigned long long)twin_get(dt, 5) : 0ull, dt ? (unsigned long long)twin_get(dt, 6) : 0ull,
          dt ? (unsigned long long)twin_get(dt, 7) : 0ull, dt ? (unsigned long long)twin_get(dt, 8) : 0ull,
          (long)A.PagingDoorSeg0Created, (long)A.PagingDoorSeg0Found, (long)A.PagingDoorApertureFound,
          (long)A.PagingUnownedTwinRefused, (long)A.PagingTableRefusedRoot, (long)A.PagingTableRefusedLevel,
          (long)A.PagingTableRefusedOwner);
}

/* M-1 with B walked and idle: the reader's reader_m3_level_zero_counts_as_change
 * sequence, but with nothing in flight, so no case-B wait takes the GPU off
 * before the change (the reader's case never retires B's job). */
static void r3_m1_idle(void)
{
    HANDLE x = (HANDLE)0x1401;
    PAGXW_PAGE_TABLE_SHADOW lt, dt;
    NTSTATUS s[5];
    uint64_t d3;
    unsigned f;
    LONG zl, marks;
    ULONG d = 0;

    begin("A", "b2_r3_m1_level_zero_walked_idle");
    b2_world();
    model_add_allocation(x);
    s[0] = vidmm_map(&dev, x, 20000, 4, 0, NULL);
    lt = u_leaf_mapped(x, 20000, &s[1], &s[2]);
    memset(vidmm_table_page3, 0, sizeof(vidmm_table_page3));
    model_add_cpu_page(vidmm_table_page3, U_DIR_PA);
    memset(u_ptes, 0, sizeof(u_ptes));
    u_ptes[0] = table_pte(0, U_LEAF_PA);
    s[3] = vidmm_update(1, 0x0u, 3u, 1u, 0, NULL, &proc, vidmm_table_page3, 0);
    dt = twin_of(U_DIR_PA, &proc);
    d3 = dt ? twin_get(dt, 3) : 0u;
    b2_walked(FALSE, 0u);
    f = model.g17_flush_notes;
    zl = A.PagingTwinReuseZeroedLevel;
    memset(r3_page_a, 0, sizeof(r3_page_a));
    model_add_cpu_page(r3_page_a, R3_A_PA);
    memset(u_ptes, 0, sizeof(u_ptes));
    u_ptes[0] = table_pte(0, U_DIR_PA);           /* D named as a leaf table: found at level 1 */
    s[4] = vidmm_update(1, 0x0u, 5u, 1u, 0, NULL, &proc, r3_page_a, 0);
    marks = process_marks(&d);
    CHECK(all_success(s, 5) && lt != NULL && dt != NULL &&
              table_entry_names(d3, (uint64_t)lt->HardwarePhysicalAddress.QuadPart) && twin_get(dt, 3) == 0u &&
              A.PagingTwinReuseZeroedLevel == zl + 1 && model.g17_flush_notes > f &&
              A.PagingWalkedChanges >= 1 && marks == 0 && !model.gpu_off,
          "M-1, B walked and idle (R3 lifted): a found twin zeroed for a change of level (segment-0 path) ends with "
          "the ASID invalidate and walked-change count without marking B (D[3] 0x%llx -> 0x%llx, zeroed-level %ld -> "
          "%ld, flushes %u -> %u, walked %ld, B marks %ld, off %d)", (unsigned long long)d3,
          dt ? (unsigned long long)twin_get(dt, 3) : 0ull, (long)zl, (long)A.PagingTwinReuseZeroedLevel, f,
          model.g17_flush_notes, (long)A.PagingWalkedChanges, (long)marks, (int)model.gpu_off);
}

/* The reader's original setup of reader_m3_level_zero_counts_as_change (kept
 * as its own case, the coordinator's ruling of 21 November): B walked with a
 * job that never retires. The UPDATE waits to the bound, the GPU off is taken
 * and confirmed, then the level change is counted and ends the change
 * (PagingChangeFlushes 0 -> 1), no invalidate is issued after the off, and
 * the request succeeds. */
static void r3_m1_inflight_off(void)
{
    HANDLE x = (HANDLE)0x1401;
    PAGXW_PAGE_TABLE_SHADOW lt, dt;
    NTSTATUS s[5];
    uint64_t d3;
    unsigned f;
    LONG zl, cf, marks;
    ULONG d = 0;

    begin("A", "b2_r3_m1_level_zero_walked_inflight_off");
    b2_world();
    model_add_allocation(x);
    s[0] = vidmm_map(&dev, x, 20000, 4, 0, NULL);
    lt = u_leaf_mapped(x, 20000, &s[1], &s[2]);
    memset(vidmm_table_page3, 0, sizeof(vidmm_table_page3));
    model_add_cpu_page(vidmm_table_page3, U_DIR_PA);
    memset(u_ptes, 0, sizeof(u_ptes));
    u_ptes[0] = table_pte(0, U_LEAF_PA);
    s[3] = vidmm_update(1, 0x0u, 3u, 1u, 0, NULL, &proc, vidmm_table_page3, 0);
    dt = twin_of(U_DIR_PA, &proc);
    d3 = dt ? twin_get(dt, 3) : 0u;
    b2_walked(TRUE, 0u);                          /* the job never retires */
    f = model.g17_flush_notes;
    zl = A.PagingTwinReuseZeroedLevel;
    cf = A.PagingChangeFlushes;
    memset(r3_page_a, 0, sizeof(r3_page_a));
    model_add_cpu_page(r3_page_a, R3_A_PA);
    memset(u_ptes, 0, sizeof(u_ptes));
    u_ptes[0] = table_pte(0, U_DIR_PA);           /* D named as a leaf table: found at level 1 */
    s[4] = vidmm_update(1, 0x0u, 5u, 1u, 0, NULL, &proc, r3_page_a, 0);
    marks = process_marks(&d);
    CHECK(all_success(s, 5) && lt != NULL && dt != NULL &&
              table_entry_names(d3, (uint64_t)lt->HardwarePhysicalAddress.QuadPart) && twin_get(dt, 3) == 0u &&
              A.PagingWalkedWaits == 1 && A.PagingWalkedWaitOffs == 1 && model.gpu_off && A.G17GpuOff != 0 &&
              A.PagingTwinReuseZeroedLevel == zl + 1 && A.PagingChangeFlushes == cf + 1 &&
              A.PagingWalkedChanges >= 1 && marks == 0 && model.g17_flush_notes == f && model.after_off == 0u,
          "M-1, B walked with a job that never retires: the UPDATE waits to the bound, the GPU off is taken and "
          "confirmed, the level change is counted and ends the change, no invalidate after the off, success "
          "(0x%08x, D[3] 0x%llx -> 0x%llx, waits %ld, wait offs %ld, off %d, zeroed-level %ld -> %ld, change "
          "flushes %ld -> %ld, walked %ld, B marks %ld, invalidates %u -> %u, after the off %u)", s[4],
          (unsigned long long)d3, dt ? (unsigned long long)twin_get(dt, 3) : 0ull, (long)A.PagingWalkedWaits,
          (long)A.PagingWalkedWaitOffs, (int)model.gpu_off, (long)zl, (long)A.PagingTwinReuseZeroedLevel,
          (long)cf, (long)A.PagingChangeFlushes, (long)A.PagingWalkedChanges, (long)marks, f,
          model.g17_flush_notes, model.after_off);
}

/* (a)'s anomaly: another client's twin still names a twin of the process
 * DestroyProcess releases (rule A forbids it; the entry is written past the
 * doors, as only a broken path could leave it). */
static void r3_release_anomaly(void)
{
    PAGXW_PAGE_TABLE_SHADOW lt, at;
    NTSTATUS s[2];
    ULONG d = 0;
    LONG marks;

    begin("B", "b2_r3_release_client_named_anomaly");
    b2_world();
    r3_new_proc_a();
    s[0] = r3_table(0, vidmm_table_page, U_LEAF_PA, &proc, U_LEAF_VA);   /* B's leaf */
    s[1] = r3_table(1, u_page5, U_P5_PA, &procA, 0);                      /* A's directory */
    lt = twin_of(U_LEAF_PA, &proc);
    at = twin_of(U_P5_PA, &procA);
    if (lt != NULL && at != NULL) {
        twin_set(at, 7, (uint64_t)lt->HardwarePhysicalAddress.QuadPart | 0x3u);
        at->LeafSummaryValid = FALSE;
    }
    A.ProcessList = &procA;                      /* B's DestroyProcess */
    proc.Next = NULL;
    AgxwReleasePageTableShadowsForProcessLocked(&A, &proc);
    marks = process_marks_of(&procA, &d);
    CHECK(all_success(s, 2) && lt != NULL && at != NULL && twin_get(at, 7) == 0u &&
              A.PagingReleaseClientNamed == 1 && A.PagingReleaseSystemUnnamed == 0 && marks == 1 &&
              d == AGXW_RULE_B_DETAIL_RECLAIM_NAMED && A.PagingSystemNotEstablished == 0 && !model.gpu_off,
          "(a)'s anomaly: another client's entry naming a released twin is written invalid, counted on its own, "
          "that owner marked (detail 40); no hole state, no GPU off (entry 0x%llx, client %ld, system %ld, marks "
          "%ld detail %lu, hole %ld)", at ? (unsigned long long)twin_get(at, 7) : 0ull,
          (long)A.PagingReleaseClientNamed, (long)A.PagingReleaseSystemUnnamed, (long)marks, (unsigned long)d,
          (long)A.PagingSystemNotEstablished);
}

static void r3_keep_table_live_slot(void)
{
    PAGXW_PAGE_TABLE_SHADOW dt, lt1, lt2;
    uint64_t kept_pa, mine_pa;
    NTSTATUS s[6];
    LONG moves_before, skips_before, flushes_before;
    unsigned asid_flushes_before;
    uint64_t pte1 = UINT64_C(0x11110000) | 0x3u;
    uint64_t pte2 = UINT64_C(0x22220000) | 0x3u;
    DXGK_PTE zero;

    memset(&zero, 0, sizeof(zero));

    /* Live replacement of a valid L1 slot without intervening invalidation
     * must NOT swap tables in place: doing so corrupts live walks before TLBI
     * and keeps old_hw == new_hw, silently omitting TLBI (Rule R1). */
    begin("B", "b2_r3_keep_table_live_slot_no_swap");
    b2_world();
    A.TunableKeepTablePages = 1;
    s[0] = r3_table(1, vidmm_table_page3, U_DIR_PA, &proc, 0);
    s[1] = r3_table(0, vidmm_table_page, U_LEAF_PA, &proc, U_LEAF_VA);
    s[2] = r3_table(0, u_page5, U_P5_PA, &proc, U_LEAF_VA);
    dt = twin_of(U_DIR_PA, &proc);
    lt1 = twin_of(U_LEAF_PA, &proc);
    lt2 = twin_of(U_P5_PA, &proc);
    if (lt1 != NULL) twin_set(lt1, 0, pte1);
    if (lt2 != NULL) twin_set(lt2, 0, pte2);
    memset(u_ptes, 0, sizeof(u_ptes));
    u_ptes[0] = table_pte(0, U_LEAF_PA);
    s[3] = vidmm_update(1, 0x0u, 3u, 1u, U_LEAF_VA, NULL, &proc, vidmm_table_page3, 0);
    kept_pa = lt1 != NULL ? (uint64_t)lt1->HardwarePhysicalAddress.QuadPart : 0u;
    mine_pa = lt2 != NULL ? (uint64_t)lt2->HardwarePhysicalAddress.QuadPart : 0u;
    /* Make proc walked so PagingChangeEndLocked records a flush on real change. */
    model.g17_published_process = &proc;
    moves_before = A.KeptTableMoves;
    skips_before = A.KeptTableSkips;
    flushes_before = A.PagingChangeFlushes;
    asid_flushes_before = model.g17_asid_flushes;
    /* Direct live replacement: dt[3] still validly names lt1 (kept_pa). */
    memset(u_ptes, 0, sizeof(u_ptes));
    u_ptes[0] = table_pte(0, U_P5_PA);
    s[4] = vidmm_update(1, 0x0u, 3u, 1u, U_LEAF_VA, NULL, &proc, vidmm_table_page3, 0);
    CHECK(all_success(s, 5) && dt != NULL && lt1 != NULL && lt2 != NULL &&
              kept_pa != 0u && mine_pa != 0u && kept_pa != mine_pa &&
              A.KeptTableMoves == moves_before && A.KeptTableSkips == skips_before + 1 &&
              (uint64_t)lt1->HardwarePhysicalAddress.QuadPart == kept_pa &&
              (uint64_t)lt2->HardwarePhysicalAddress.QuadPart == mine_pa &&
              twin_get(lt1, 0) == pte1 && twin_get(lt2, 0) == pte2 &&
              table_entry_names(twin_get(dt, 3), mine_pa) &&
              (A.PagingChangeFlushes > flushes_before || model.g17_asid_flushes > asid_flushes_before),
          "live L1 slot replacement skips in-place swap, preserves old page, changes slot, and flushes TLB "
          "(moves %ld->%ld, skips %ld->%ld, flushes %ld->%ld, asid %u->%u, dt[3]=0x%llx kept=0x%llx mine=0x%llx)",
          (long)moves_before, (long)A.KeptTableMoves, (long)skips_before, (long)A.KeptTableSkips,
          (long)flushes_before, (long)A.PagingChangeFlushes, asid_flushes_before, model.g17_asid_flushes,
          dt ? (unsigned long long)twin_get(dt, 3) : 0ull,
          (unsigned long long)kept_pa, (unsigned long long)mine_pa);

    /* Positive K1 control: invalidate dt[3] first so neither kept_pa nor
     * mine_pa is named by any valid entry, then remap dt[3] to lt2. Now
     * lt2 cleanly moves onto the range's kept page kept_pa. */
    begin("B", "b2_r3_keep_table_after_invalidate");
    b2_world();
    A.TunableKeepTablePages = 1;
    s[0] = r3_table(1, vidmm_table_page3, U_DIR_PA, &proc, 0);
    s[1] = r3_table(0, vidmm_table_page, U_LEAF_PA, &proc, U_LEAF_VA);
    s[2] = r3_table(0, u_page5, U_P5_PA, &proc, U_LEAF_VA);
    dt = twin_of(U_DIR_PA, &proc);
    lt1 = twin_of(U_LEAF_PA, &proc);
    lt2 = twin_of(U_P5_PA, &proc);
    if (lt1 != NULL) twin_set(lt1, 0, pte1);
    if (lt2 != NULL) twin_set(lt2, 0, pte2);
    memset(u_ptes, 0, sizeof(u_ptes));
    u_ptes[0] = table_pte(0, U_LEAF_PA);
    s[3] = vidmm_update(1, 0x0u, 3u, 1u, U_LEAF_VA, NULL, &proc, vidmm_table_page3, 0);
    kept_pa = lt1 != NULL ? (uint64_t)lt1->HardwarePhysicalAddress.QuadPart : 0u;
    memset(u_ptes, 0, sizeof(u_ptes));
    u_ptes[0] = zero;
    s[4] = vidmm_update(1, 0x0u, 3u, 1u, U_LEAF_VA, NULL, &proc, vidmm_table_page3, 0);
    moves_before = A.KeptTableMoves;
    memset(u_ptes, 0, sizeof(u_ptes));
    u_ptes[0] = table_pte(0, U_P5_PA);
    s[5] = vidmm_update(1, 0x0u, 3u, 1u, U_LEAF_VA, NULL, &proc, vidmm_table_page3, 0);
    CHECK(all_success(s, 6) && dt != NULL && lt2 != NULL && kept_pa != 0u &&
              A.KeptTableMoves == moves_before + 1 &&
              (uint64_t)lt2->HardwarePhysicalAddress.QuadPart == kept_pa &&
              twin_get(lt2, 0) == pte2 &&
              table_entry_names(twin_get(dt, 3), kept_pa),
          "after invalidating L1 slot, remapping moves new table onto the range's kept page "
          "(moves %ld->%ld, lt2_pa=0x%llx kept=0x%llx, dt[3]=0x%llx, lt2[0]=0x%llx)",
          (long)moves_before, (long)A.KeptTableMoves,
          lt2 ? (unsigned long long)lt2->HardwarePhysicalAddress.QuadPart : 0ull,
          (unsigned long long)kept_pa,
          dt ? (unsigned long long)twin_get(dt, 3) : 0ull,
          lt2 ? (unsigned long long)twin_get(lt2, 0) : 0ull);
}

/* Regression tests for AgxwUpdatePageTableTakesNothingLocked:
 * 1) Target twin level repurposing (recorded_level != PageTableLevel) un-names
 *    parent PDEs and zeroes the twin -> must return FALSE.
 * 2) Non-leaf InitialUpdate on an existing non-empty twin unconditionally
 *    zeroes the entire twin first (even valid entries inside StartIndex..+Num)
 *    -> must return FALSE whenever any entry in the twin is valid. */
static void r3_takes_nothing_safety(void)
{
    NTSTATUS s[4];
    DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE upd;
    DXGK_PTE pte;
    BOOLEAN keeps_lvl_mm0, keeps_lvl_mm2, keeps_lvl_ok;
    BOOLEAN keeps_ord, keeps_init_in, keeps_init_out;

    begin("B", "b2_r3_takes_nothing_level_mismatch");
    b2_world();
    s[0] = r3_table(1, vidmm_table_page3, U_DIR_PA, &proc, 0);
    memset(&pte, 0, sizeof(pte));
    memset(&upd, 0, sizeof(upd));
    upd.PageTableLevel = 2u; /* target twin is recorded at level 1 */
    upd.UpdateMode = DXGK_PAGETABLEUPDATE_CPU_VIRTUAL;
    upd.StartIndex = 0u;
    upd.NumPageTableEntries = 1u;
    upd.hProcess = &proc;
    upd.PageTableAddress.CpuVirtual = vidmm_table_page3;
    upd.pPageTableEntries = &pte;
    upd.Flags.InitialUpdate = 0u;
    keeps_lvl_mm0 = AgxwUpdatePageTableTakesNothingLocked(&A, &upd);
    upd.Flags.InitialUpdate = 1u;
    keeps_lvl_mm2 = AgxwUpdatePageTableTakesNothingLocked(&A, &upd);
    upd.PageTableLevel = 1u;
    keeps_lvl_ok = AgxwUpdatePageTableTakesNothingLocked(&A, &upd);
    CHECK(s[0] == STATUS_SUCCESS && !keeps_lvl_mm0 && !keeps_lvl_mm2 && keeps_lvl_ok,
          "target table level repurposing refuses takes-nothing bypass (mm0=%d mm2=%d ok=%d)",
          (int)keeps_lvl_mm0, (int)keeps_lvl_mm2, (int)keeps_lvl_ok);

    begin("B", "b2_r3_takes_nothing_initial_nonempty");
    b2_world();
    s[0] = r3_table(1, vidmm_table_page3, U_DIR_PA, &proc, 0);
    s[1] = r3_table(0, vidmm_table_page, U_LEAF_PA, &proc, U_LEAF_VA);
    s[2] = r3_name(1, vidmm_table_page3, &proc, 3u, table_pte(0, U_LEAF_PA));
    pte = table_pte(0, U_LEAF_PA);
    memset(&upd, 0, sizeof(upd));
    upd.PageTableLevel = 1u;
    upd.UpdateMode = DXGK_PAGETABLEUPDATE_CPU_VIRTUAL;
    upd.StartIndex = 3u;
    upd.NumPageTableEntries = 1u;
    upd.hProcess = &proc;
    upd.PageTableAddress.CpuVirtual = vidmm_table_page3;
    upd.pPageTableEntries = &pte;
    upd.Flags.InitialUpdate = 0u;
    keeps_ord = AgxwUpdatePageTableTakesNothingLocked(&A, &upd);
    upd.Flags.InitialUpdate = 1u; /* InitialUpdate covering the valid entry itself */
    keeps_init_in = AgxwUpdatePageTableTakesNothingLocked(&A, &upd);
    upd.StartIndex = 0u; /* InitialUpdate outside the valid entry */
    keeps_init_out = AgxwUpdatePageTableTakesNothingLocked(&A, &upd);
    CHECK(all_success(s, 3) && keeps_ord && !keeps_init_in && !keeps_init_out,
          "non-leaf InitialUpdate on non-empty twin returns FALSE both inside and outside range "
          "(ord=%d init_in=%d init_out=%d)",
          (int)keeps_ord, (int)keeps_init_in, (int)keeps_init_out);
}

static void cases_boot2_r3(void)
{
    r3_release_anomaly();
    r3_m1_idle();
    r3_m1_inflight_off();
    r3_controls();
    r3_red();
    r3_keep_table_live_slot();
    r3_takes_nothing_safety();
}
