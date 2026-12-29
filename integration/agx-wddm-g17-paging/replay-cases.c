/* SPDX-License-Identifier: MIT */
/*
 * The E2E coverage rows (FAILURE-MODES-singlepage.md), included by replay.c
 * after the recorded-update replay. Every case goes through
 * AgxwBuildPagingBuffer (and AgxwSubmitCommandVirtual for the submit gate)
 * and states the hardware-table result it expects.
 */

#include "agxw_diagnostics.h"

#define VA_MASK UINT64_C(0x3ffffffffff)
#define ENTRY_VALID(v) (((v) & NTASI_AGX_UAT_PTE_VALID) != 0u)

static uint64_t next_leaf_base = UINT64_C(0x2000000000);
static uint64_t new_leaf_va(void)
{
    uint64_t v = next_leaf_base;
    next_leaf_base += UINT64_C(0x2000000);
    return v;
}
static uint64_t next_pa = UINT64_C(0x800000000);
static uint64_t new_pa(uint64_t size)
{
    uint64_t v = next_pa;
    next_pa += (size + UINT64_C(0xffffff)) & ~UINT64_C(0xffffff);
    return v;
}

static ULONG drops_persisted(void) { return reg_or(L"AgxwPagingDroppedUpdates", 0); }

static void upd_init(struct upd *u, HANDLE process, HANDLE allocation, UINT64 *table,
                     uint64_t leaf_va, UINT start, UINT count, UINT flags)
{
    RtlZeroMemory(u, sizeof(*u));
    u->process = process;
    u->allocation = allocation;
    u->table = table;
    u->start = start;
    u->count = count;
    u->flags = flags;
    u->va = leaf_va + (uint64_t)start * ((flags & 8u) ? 0x10000u : 0x1000u);
}

/* An ordinary map of `count` 4 KiB entries of a fresh allocation. */
static HANDLE map_linear(struct client *c, UINT64 *leaf, uint64_t leaf_va, UINT start,
                         UINT count, uint64_t pa, int ro, uint32_t alloc_flags)
{
    struct upd u;
    HANDLE a = create_allocation_flags(c->device, (uint64_t)count * 0x1000u, alloc_flags);
    ptes_linear(count, pa, ro);
    upd_init(&u, c->process, a, leaf, leaf_va, start, count, 0);
    check(upt(&u) == STATUS_SUCCESS, "ordinary map applied");
    return a;
}

static void unmap_allocationless(struct client *c, UINT64 *leaf, uint64_t leaf_va, UINT start,
                                 UINT count, UINT flags)
{
    struct upd u;
    ptes_clear();
    upd_init(&u, c->process, NULL, leaf, leaf_va, start, count, flags);
    check(upt(&u) == STATUS_SUCCESS, "allocationless invalidation applied");
}

/* Direct-binding provenance of one 16 KiB group: the registry's own lookup. */
static int provenance(HANDLE process, uint64_t va, uint64_t *pa, uintptr_t *owner)
{
    struct agxw_direct_binding_registry *r =
        (struct agxw_direct_binding_registry *)adapter->DirectBindingRegistry;
    struct agxw_direct_binding_key key;
    enum agxw_direct_cache_class cls;
    uint64_t gen = 0, agen = 0;
    if (r == NULL)
        return 0;
    RtlZeroMemory(&key, sizeof(key));
    key.process_cookie = (uintptr_t)process;
    key.process_generation = ((PAGXW_PROCESS)process)->DirectBindingGeneration;
    key.gpu_va = va & ~UINT64_C(0x3fff);
    return agxw_direct_binding_registry_lookup_key(r, &key, pa, &cls, &gen, owner, &agen) ==
           AGXW_DIRECT_BINDING_OK;
}

static int no_provenance(HANDLE process, uint64_t va, UINT groups)
{
    uint64_t pa;
    uintptr_t owner;
    for (UINT i = 0; i < groups; i++)
        if (provenance(process, va + (uint64_t)i * 0x4000u, &pa, &owner))
            return 0;
    return 1;
}

static int has_provenance(HANDLE process, uint64_t va, UINT groups, uint64_t pa0,
                          HANDLE allocation)
{
    uint64_t pa;
    uintptr_t owner;
    for (UINT i = 0; i < groups; i++) {
        if (!provenance(process, va + (uint64_t)i * 0x4000u, &pa, &owner) ||
            pa != pa0 + (uint64_t)i * 0x4000u || owner != (uintptr_t)allocation)
            return 0;
    }
    return 1;
}

static LONG process_drops(HANDLE process)
{
    LONG n;
    uint64_t va;
    ULONG d, o, l, f;
    return AgxwProcessDroppedUpdatesLocked(adapter, process, &n, &va, &d, &o, &l, &f) ? n : 0;
}

/* The next G17 submit of a clean process must pass the dropped-binds gate:
 * its journal line is the next stage's (PRIVATE_DATA: the replay's submit
 * record is deliberately empty), never BINDS_DROPPED. */
static void expect_submit_passes_gate(struct client *c)
{
    uint32_t since = journal_total();
    (void)submit(c->context);
    check(journal_find(AGXW_G17_DDI_SUBMIT, REASON_BINDS_DROPPED, since) == NULL,
          "submit not refused for dropped binds");
    check(journal_find(AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PRIVATE_DATA, since) != NULL,
          "submit reached the next stage (PRIVATE_DATA)");
}

static void expect_submit_refused(struct client *c, LONG count, uint64_t first_va,
                                  uint32_t first_detail)
{
    uint32_t since = journal_total();
    NTSTATUS s = submit(c->context);
    const struct agxw_g17_ddi_entry *e =
        journal_find(AGXW_G17_DDI_SUBMIT, REASON_BINDS_DROPPED, since);
    check(!NT_SUCCESS(s), "submit failed");
    check(e != NULL, "SUBMIT/BINDS_DROPPED journaled");
    if (e != NULL) {
        check(e->status == count, "refusal carries the process's dropped count");
        check((e->detail & VA_MASK) == (first_va & VA_MASK), "refusal names the first drop's VA");
        check(((e->detail >> 42) & 0xffu) == first_detail, "refusal names the first drop's detail");
        check(((e->detail >> 50) & 0x3fu) == DXGK_OPERATION_UPDATE_PAGE_TABLE,
              "refusal names the operation");
        check((e->where & 0xffu) == c->vm, "refusal names the VM");
    }
    check(journal_find(AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PRIVATE_DATA, since) == NULL,
          "refused before any later stage");
}

/* ---- drops ------------------------------------------------------------------------------- */

struct drop_ctx {
    struct client c;
    UINT64 *leaf;
    uint64_t leaf_va;
    HANDLE pre;      /* the live mapping the bad update lands on */
    uint64_t pre_pa;
    HANDLE zero;     /* a 64 KiB zero BO of this process */
    uint64_t zero_pa;
};

static void drop_setup(struct drop_ctx *d, UINT pre_start, UINT pre_count)
{
    d->c = new_client();
    d->leaf = new_leaf();
    d->leaf_va = new_leaf_va();
    d->pre_pa = new_pa((uint64_t)pre_count * 0x1000u);
    d->pre = map_linear(&d->c, d->leaf, d->leaf_va, pre_start, pre_count, d->pre_pa, 0, 0);
    d->zero = create_allocation(d->c.device, 0x10000);
    d->zero_pa = new_pa(0x10000);
    UINT64 *tw = twin_of(d->leaf);
    check(tw != NULL && range_linear(tw, pre_start / 4, pre_count / 4, d->pre_pa, 0),
          "the live mapping is in the hardware table first");
}

/* Run the bad update and prove: SUCCESS returned, invalid entries written in
 * every touched group (canonical and hardware), the PAGING_DROPPED line,
 * the persisted counter bumped, and the process's next submit refused. */
static void drop_verify(struct drop_ctx *d, struct upd *u, uint32_t expect_detail,
                        UINT first_group, UINT groups, int hardware_kept)
{
    ULONG before = drops_persisted();
    LONG pbefore = process_drops(d->c.process);
    uint32_t since = journal_total();
    UINT64 *tw;
    NTSTATUS s = upt(u);
    const struct agxw_g17_ddi_entry *e;
    char detail[64];
    uint32_t got_detail;

    tw = twin_of(d->leaf);
    check(s == STATUS_SUCCESS, "SUCCESS returned to VidMm");
    check(range_eq(d->leaf, first_group, groups, 0), "canonical entries invalid");
    if (hardware_kept)
        check(tw != NULL && range_linear(tw, first_group, groups, d->pre_pa, 0),
              "unplaceable VA: hardware twin left as it was");
    else
        check(range_eq(tw, first_group, groups, 0), "hardware entries invalid");
    e = journal_find(AGXW_G17_DDI_BUILD_PAGING, REASON_PAGING_DROPPED, since);
    check(e != NULL, "PAGING_DROPPED journaled");
    got_detail = e != NULL ? (e->where >> 14) & 0xffu : 0u;
    if (e != NULL) {
        check((e->where & 0xffu) == DXGK_OPERATION_UPDATE_PAGE_TABLE, "line: operation 11");
        check(((e->where >> 8) & 3u) == u->level, "line: level");
        check(((e->where >> 10) & 0xfu) == (u->flags & 0xfu), "line: flags");
        check(got_detail == expect_detail, "line: refusal detail");
        check((e->detail & VA_MASK) == (u->va & VA_MASK), "line: VA");
        check(((e->detail >> 42) & 0x3fffu) == (u->count > 0x3fff ? 0x3fff : u->count),
              "line: count");
        check(((e->detail >> 61) & 1u) == (uint64_t)(hardware_kept != 0), "line: hardware-skip bit");
        check(((e->where >> 22) & 0x3ffu) == (uint32_t)(pbefore + 1), "line: process count");
    }
    check(drops_persisted() == before + 1, "persisted AgxwPagingDroppedUpdates bumped");
    check(process_drops(d->c.process) == pbefore + 1, "process marked");
    expect_submit_refused(&d->c, pbefore + 1,
                          pbefore == 0 ? u->va : ((PAGXW_PROCESS)d->c.process)->G17FirstDropVa,
                          pbefore == 0 ? expect_detail
                                       : ((PAGXW_PROCESS)d->c.process)->G17FirstDropDetail);
    kx_say("  detail=");
    kx_dec(got_detail);
    kx_say("\n");
    {
        char *p = detail;
        const char *t = "DROPPED detail ";
        while (*t)
            *p++ = *t++;
        if (got_detail >= 100)
            *p++ = (char)('0' + got_detail / 100);
        if (got_detail >= 10)
            *p++ = (char)('0' + got_detail / 10 % 10);
        *p++ = (char)('0' + got_detail % 10);
        t = hardware_kept ? "; canonical invalid, twin kept; line; counter; SUCCESS; submit refused"
                          : "; invalid written; line; counter; SUCCESS; submit refused";
        while (*t)
            *p++ = *t++;
        *p = 0;
    }
    end_case(current_case, detail);
}

/* drop_verify for a process whose context is created only after the drop. */
static void drop_verify_late_context(struct drop_ctx *d, struct upd *u, uint32_t expect_detail,
                                     UINT first_group, UINT groups)
{
    ULONG before = drops_persisted();
    uint32_t since = journal_total();
    NTSTATUS s = upt(u);
    const struct agxw_g17_ddi_entry *e =
        journal_find(AGXW_G17_DDI_BUILD_PAGING, REASON_PAGING_DROPPED, since);
    check(s == STATUS_SUCCESS, "SUCCESS returned to VidMm");
    check(range_eq(d->leaf, first_group, groups, 0), "canonical entries invalid");
    check(range_eq(twin_of(d->leaf), first_group, groups, 0), "hardware entries invalid");
    check(e != NULL && ((e->where >> 14) & 0xffu) == expect_detail, "PAGING_DROPPED, detail");
    check(drops_persisted() == before + 1, "persisted counter bumped");
    d->c.context = create_context(d->c.device);
    expect_submit_refused(&d->c, 1, u->va, expect_detail);
    end_case(current_case, "DROPPED detail 167; invalid written; line; counter; SUCCESS; "
                           "submit refused (context made after the drop)");
}

/* A SINGLE_PAGE update over groups 0..3 (16 entries at index 0). */
static void sp_upd(struct drop_ctx *d, struct upd *u, UINT start, UINT count, UINT flags)
{
    upd_init(u, d->c.process, d->zero, d->leaf, d->leaf_va, start, count, flags);
    u->protection = AGXW_VAPROT_SINGLE_PAGE;
}

static void drop_cases(void)
{
    struct drop_ctx d;
    struct upd u;

    begin_case("drop_sp_nonrepeating");
    drop_setup(&d, 0, 16);
    ptes_linear(16, d.zero_pa, 1); /* four different 16 KiB pages */
    sp_upd(&d, &u, 0, 16, 2);
    drop_verify(&d, &u, 22, 0, 4, 0);

    begin_case("drop_sp_discontiguous");
    drop_setup(&d, 0, 16);
    ptes_clear();
    for (UINT i = 0; i < 16; i++)
        pte_set(i, d.zero_pa + (uint64_t)((i % 4u) ^ 1u) * 0x1000u, 1);
    sp_upd(&d, &u, 0, 16, 2);
    drop_verify(&d, &u, 23, 0, 4, 0);

    begin_case("drop_sp_repeat_flag");
    drop_setup(&d, 0, 16);
    ptes_clear();
    pte_set(0, d.zero_pa, 1);
    sp_upd(&d, &u, 0, 16, 1); /* Repeat: one 4 KiB PTE for every entry */
    drop_verify(&d, &u, 23, 0, 4, 0);

    begin_case("drop_sp_writable");
    drop_setup(&d, 0, 16);
    ptes_cycle(16, d.zero_pa, 0); /* the client asked for a writable fill */
    sp_upd(&d, &u, 0, 16, 2);
    drop_verify(&d, &u, 24, 0, 4, 0);

    begin_case("drop_sp_write_only");
    drop_setup(&d, 0, 16);
    ptes_cycle(16, d.zero_pa, 0);
    sp_upd(&d, &u, 0, 16, 2);
    u.protection |= AGXW_VAPROT_WRITE_ONLY;
    drop_verify(&d, &u, 24, 0, 4, 0);

    begin_case("drop_sp_use64k");
    drop_setup(&d, 0, 32);
    ptes_clear();
    pte_set(0, d.zero_pa, 1);
    pte_set(1, d.zero_pa, 1);
    sp_upd(&d, &u, 0, 2, 0x8);
    drop_verify(&d, &u, 20, 0, 8, 0);

    begin_case("drop_sp_partial_group");
    drop_setup(&d, 0, 16);
    ptes_cycle(6, d.zero_pa, 1);
    sp_upd(&d, &u, 2, 6, 2); /* entries 2..7: groups 0 and 1, both partial */
    drop_verify(&d, &u, 8, 0, 2, 0);

    begin_case("drop_sp_mixed");
    drop_setup(&d, 0, 16);
    ptes_cycle(16, d.zero_pa, 1);
    for (UINT i = 4; i < 8; i++)
        ptes[i].Flags = 0, ptes[i].PageAddress = 0;
    sp_upd(&d, &u, 0, 16, 2);
    drop_verify(&d, &u, 21, 0, 4, 0);

    /* Each level-0 detail of the cause note's list, as a semantic refusal. */
    begin_case("drop_flags_3");
    drop_setup(&d, 0, 16);
    ptes_linear(16, d.pre_pa, 0);
    upd_init(&u, d.c.process, d.pre, d.leaf, d.leaf_va, 0, 16, 0x10);
    drop_verify(&d, &u, 3, 0, 4, 0);

    begin_case("drop_protection_5");
    drop_setup(&d, 0, 16);
    ptes_linear(16, d.pre_pa, 0);
    upd_init(&u, d.c.process, d.pre, d.leaf, d.leaf_va, 0, 16, 0);
    u.protection = 0x10;
    drop_verify(&d, &u, 5, 0, 4, 0);

    begin_case("drop_partial_clear_6");
    drop_setup(&d, 0, 16);
    ptes_clear();
    pte_set(0, d.pre_pa, 0); /* Repeat|Initial over a partial group, valid */
    upd_init(&u, d.c.process, NULL, d.leaf, d.leaf_va, 2, 6, 3);
    drop_verify(&d, &u, 6, 0, 2, 0);

    begin_case("drop_span_8");
    drop_setup(&d, 0, 16);
    ptes_linear(4, d.pre_pa, 0);
    upd_init(&u, d.c.process, d.pre, d.leaf, d.leaf_va, 2, 4, 0);
    drop_verify(&d, &u, 8, 0, 2, 0);

    begin_case("drop_va_9");
    drop_setup(&d, 0, 16);
    ptes_linear(16, d.pre_pa, 0);
    upd_init(&u, d.c.process, d.pre, d.leaf, d.leaf_va, 0, 16, 0);
    u.va = d.leaf_va | (UINT64_C(1) << 42); /* past the J813 42-bit VA */
    drop_verify(&d, &u, 9, 0, 4, 0);

    begin_case("drop_va_unplaceable");
    drop_setup(&d, 0, 16);
    ptes_linear(16, d.pre_pa, 0);
    upd_init(&u, d.c.process, d.pre, d.leaf, d.leaf_va, 0, 16, 0);
    u.va = d.leaf_va + 0x1000u; /* not 16 KiB aligned: no leaf base to place */
    drop_verify(&d, &u, 9, 0, 4, 1);

    begin_case("drop_allocation_10");
    drop_setup(&d, 0, 16);
    ptes_linear(16, d.pre_pa, 0);
    upd_init(&u, d.c.process, (HANDLE)kx_alloc_pages(0x1000), d.leaf, d.leaf_va, 0, 16, 0);
    drop_verify(&d, &u, 10, 0, 4, 0);

    begin_case("drop_allocation_range_11");
    drop_setup(&d, 0, 32);
    ptes_linear(32, d.pre_pa, 0);
    upd_init(&u, d.c.process, d.zero, d.leaf, d.leaf_va, 0, 32, 0); /* 128 KiB of 64 */
    drop_verify(&d, &u, 11, 0, 8, 0);

    begin_case("drop_leaf_64k_16");
    drop_setup(&d, 0, 32);
    ptes_clear();
    pte_set(0, d.pre_pa, 0);
    pte_set(1, d.pre_pa + 0x10000u, 0);
    ptes[1].Flags |= UINT64_C(1) << 19; /* SystemReserved0: not a DXGK_PTE VidMm writes */
    upd_init(&u, d.c.process, d.pre, d.leaf, d.leaf_va, 0, 2, 0x8);
    drop_verify(&d, &u, 16, 0, 8, 0);

    begin_case("drop_leaf_4k_17");
    drop_setup(&d, 0, 16);
    ptes_linear(8, d.pre_pa, 0); /* allocationless valid entries: no owner */
    upd_init(&u, d.c.process, NULL, d.leaf, d.leaf_va, 0, 8, 0);
    drop_verify(&d, &u, 17, 0, 2, 0);

    begin_case("drop_leaf_zero_161");
    drop_setup(&d, 0, 16);
    ptes_linear(16, d.pre_pa, 0);
    for (UINT i = 0; i < 16; i++)
        ptes[i].Zero = 1;
    upd_init(&u, d.c.process, d.pre, d.leaf, d.leaf_va, 0, 16, 0);
    drop_verify(&d, &u, 161, 0, 4, 0);

    begin_case("drop_leaf_adapter_162");
    drop_setup(&d, 0, 16);
    ptes_linear(16, d.pre_pa, 0);
    for (UINT i = 0; i < 16; i++)
        ptes[i].PhysicalAdapterIndex = 1;
    upd_init(&u, d.c.process, d.pre, d.leaf, d.leaf_va, 0, 16, 0);
    drop_verify(&d, &u, 162, 0, 4, 0);

    begin_case("drop_leaf_large_164");
    drop_setup(&d, 0, 16);
    ptes_linear(16, d.pre_pa, 0);
    for (UINT i = 0; i < 16; i++)
        ptes[i].LargePage = 1;
    upd_init(&u, d.c.process, d.pre, d.leaf, d.leaf_va, 0, 16, 0);
    drop_verify(&d, &u, 164, 0, 4, 0);

    begin_case("drop_leaf_write_only_166");
    drop_setup(&d, 0, 16);
    ptes_linear(16, d.pre_pa, 1);
    upd_init(&u, d.c.process, d.pre, d.leaf, d.leaf_va, 0, 16, 0);
    u.protection = AGXW_VAPROT_WRITE_ONLY;
    drop_verify(&d, &u, 166, 0, 4, 0);

    begin_case("drop_leaf_usc_nx_167");
    {
        /* No live context yet, so USC is not canonicalized away (a G17
         * context's window is the placeholder USER_START) and contradicts
         * NoExecute. The context is created after the drop: the mark is the
         * process's, so it refuses that context's submit too. */
        d.c.process = create_process(FALSE);
        d.c.device = create_device(d.c.process);
        d.c.vm = ((PAGXW_DEVICE)d.c.device)->VmId;
        d.leaf = new_leaf();
        d.leaf_va = new_leaf_va();
        d.pre_pa = new_pa(0x10000);
        d.pre = map_linear(&d.c, d.leaf, d.leaf_va, 0, 16, d.pre_pa, 0, 0);
        ptes_linear(16, d.pre_pa, 0);
        upd_init(&u, d.c.process, d.pre, d.leaf, d.leaf_va, 0, 16, 0);
        u.protection = AGXW_VAPROT_USC;
        d.c.context = NULL;
        drop_verify_late_context(&d, &u, 167, 0, 4);
    }

    begin_case("drop_leaf_mixed_173");
    drop_setup(&d, 0, 16);
    ptes_linear(16, d.pre_pa, 0);
    ptes[2].Flags = 0, ptes[3].Flags = 0;
    upd_init(&u, d.c.process, d.pre, d.leaf, d.leaf_va, 0, 16, 0);
    drop_verify(&d, &u, 173, 0, 4, 0);

    begin_case("drop_leaf_invalid_zero_177");
    drop_setup(&d, 0, 16);
    ptes_clear();
    for (UINT i = 0; i < 16; i++)
        ptes[i].Zero = 1; /* invalid but not a clean unmap */
    upd_init(&u, d.c.process, d.pre, d.leaf, d.leaf_va, 0, 16, 0);
    drop_verify(&d, &u, 177, 0, 4, 0);

    begin_case("drop_leaf_attributes_179");
    drop_setup(&d, 0, 16);
    ptes_linear(16, d.pre_pa, 0);
    ptes[1].ReadOnly = 1; /* one subpage read-only inside a RW group */
    upd_init(&u, d.c.process, d.pre, d.leaf, d.leaf_va, 0, 16, 0);
    drop_verify(&d, &u, 179, 0, 4, 0);

    /* Detail 183 (PFN >= 2^48) is unreachable for leaf entries: the address
     * normalization refuses the PFN first (CONFLICTING_ADDRESSES, detail 17). */
    begin_case("drop_leaf_pfn_range_17");
    drop_setup(&d, 0, 16);
    ptes_linear(16, UINT64_C(1) << 48, 0);
    upd_init(&u, d.c.process, d.pre, d.leaf, d.leaf_va, 0, 16, 0);
    drop_verify(&d, &u, 17, 0, 4, 0);

    begin_case("drop_partial_live_19");
    drop_setup(&d, 0, 16);
    ptes_clear(); /* VidMm's allocationless 4 KiB write into a live group */
    upd_init(&u, d.c.process, NULL, d.leaf, d.leaf_va, 2, 1, 0);
    drop_verify(&d, &u, 19, 0, 1, 0);
}

/* ---- the remaining drop rows -------------------------------------------------------------- */

static void drop_driver_range_skip(void)
{
    struct client c;
    struct upd u;
    UINT64 *leaf, *tw;
    uint64_t base = UINT64_C(0x1000000000); /* the leaf holding the driver range's head */
    HANDLE a;
    uint32_t since;

    begin_case("drop_driver_range_skip");
    c = new_client();
    leaf = new_leaf();
    a = map_linear(&c, leaf, base, 1008, 16, new_pa(0x10000), 0, 0); /* groups 252..255 */
    tw = twin_of(leaf);
    check(tw != NULL, "twin");
    /* Stand-ins for the G17 job's driver objects at 0x10_0040_0000 (group 256). */
    for (UINT i = 256; i < 260 && tw != NULL; i++)
        tw[i] = UINT64_C(0xD00D000000000003) | ((uint64_t)i << 14);
    since = journal_total();
    ptes_linear(32, UINT64_C(0x8f0000000), 0);
    upd_init(&u, c.process, a, leaf, base, 1008, 32, 0); /* 128 KiB of a 64 KiB BO: detail 11 */
    check(upt(&u) == STATUS_SUCCESS, "SUCCESS");
    check(range_eq(leaf, 252, 8, 0), "canonical 252..259 invalid");
    check(tw != NULL && range_eq(tw, 252, 4, 0), "client groups 252..255 invalid");
    check(tw != NULL && tw[256] == (UINT64_C(0xD00D000000000003) | (256ull << 14)) &&
              tw[259] == (UINT64_C(0xD00D000000000003) | (259ull << 14)),
          "driver-range groups 256..259 kept");
    check(journal_find(AGXW_G17_DDI_BUILD_PAGING, REASON_PAGING_DROPPED, since) != NULL,
          "PAGING_DROPPED");
    check(journal_find(AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_DRIVER_RANGE_SKIP, since) !=
              NULL,
          "DRIVER_RANGE_SKIP");
    end_case("drop never zeroes the driver range (S4)", "client groups invalid, driver groups kept");
}

static void drop_record_first_kept(ULONG first_start, ULONG first_detail)
{
    begin_case("drop_record_first_kept");
    check(reg_or(L"AgxwPagingUpdateStartIndex", 0xffffffffu) == first_start,
          "persisted StartIndex is the first drop's");
    check(reg_or(L"AgxwPagingFailureDetail", 0) == first_detail,
          "persisted detail is the first drop's");
    check(reg_or(L"AgxwPagingFailureOperation", 0) == DXGK_OPERATION_UPDATE_PAGE_TABLE,
          "persisted operation 11");
    check(reg_or(L"AgxwPagingFailureStatus", 0) == (ULONG)STATUS_INVALID_PARAMETER,
          "persisted internal status");
    check(reg_or(L"AgxwPagingUpdateDriverProtection", 0xffffffffu) == AGXW_VAPROT_SINGLE_PAGE,
          "C: DriverProtection persisted");
    check(reg_or(L"AgxwPagingUpdateAllocationSizeLow", 0) == 0x10000u,
          "C: AllocationSize persisted");
    check(reg_or(L"AgxwPagingUpdateAllocationOffsetLow", 0xffffffffu) == 0u,
          "C: AllocationOffset persisted");
    check(reg_or(L"AgxwPagingUpdatePteAddressLow", 0) != 0u, "C: PteAddress persisted");
    check(reg_or(L"AgxwPagingUpdateFirstPteFlagsLow", 0) != 0u, "C: FirstPteFlags persisted");
    check(reg_or(L"AgxwPagingDroppedUpdates", 0) == (ULONG)adapter->PagingDroppedUpdates,
          "persisted counter is exact");
    end_case("first-failure record survives later drops (D7, C)", "record = first drop");
}

static void drop_storm(void)
{
    struct drop_ctx d;
    struct upd u;
    LONG adapter_before = adapter->PagingDroppedUpdates;
    uint32_t since;
    uint32_t expect = 0;

    begin_case("drop_storm_rate_limit");
    drop_setup(&d, 0, 16);
    since = journal_total();
    for (UINT n = 0; n < 40; n++) {
        ptes_linear(16, d.pre_pa, 0);
        upd_init(&u, d.c.process, d.pre, d.leaf, d.leaf_va, 0, 16, 0x10);
        check(upt(&u) == STATUS_SUCCESS, "SUCCESS");
        LONG count = adapter_before + 1 + (LONG)n;
        if (n == 0 || count <= 16 || (count & (count - 1)) == 0)
            expect++;
    }
    check(journal_count(AGXW_G17_DDI_BUILD_PAGING, REASON_PAGING_DROPPED, since) == expect,
          "drop lines rate limited");
    check(drops_persisted() == (ULONG)(adapter_before + 40), "persisted counter exact");
    check(process_drops(d.c.process) == 40, "process count 40");
    expect_submit_refused(&d.c, 40, d.leaf_va, 3);
    end_case("drop storm: journal and registry bounded (D8)", "40 drops, counter exact");
}

/* ---- coverage: maps and unmaps through the real entry ------------------------------------- */

static struct client cov;

static void coverage_maps(void)
{
    UINT64 *l1a = new_leaf(), *l1b = new_leaf();
    UINT64 *l2a = new_leaf(), *l2b = new_leaf(), *l2c = new_leaf();
    UINT64 *l3 = new_leaf(), *l3b = new_leaf();
    uint64_t v1 = new_leaf_va(), v1b = v1 + UINT64_C(0x2000000);
    uint64_t v2;
    struct upd u;
    HANDLE a1, a2, a3, a3b;
    uint64_t p1 = new_pa(0x20000), p2 = new_pa(0x3000000), p3 = new_pa(0x10000),
             p3b = new_pa(0x20000);
    ULONG drops0 = drops_persisted();

    next_leaf_base += UINT64_C(0x2000000);
    cov = new_client();

    begin_case("map_leaf_crossing");
    a1 = create_allocation(cov.device, 0x20000);
    ptes_linear(16, p1, 0);
    upd_init(&u, cov.process, a1, l1a, v1, 8176, 16, 0);
    check(upt(&u) == STATUS_SUCCESS, "lower piece applied");
    ptes_linear(16, p1 + 0x10000u, 0);
    upd_init(&u, cov.process, a1, l1b, v1b, 0, 16, 0);
    u.offset = 0x10000;
    check(upt(&u) == STATUS_SUCCESS, "upper piece applied");
    check(range_linear(twin_of(l1a), 2044, 4, p1, 0), "lower groups 2044..2047 = A1 + 0..48K");
    check(range_linear(twin_of(l1b), 0, 4, p1 + 0x10000u, 0), "upper groups 0..3 = A1 + 64K..");
    check(range_eq(twin_of(l1a), 0, 2044, 0) && range_eq(twin_of(l1b), 4, 2044, 0),
          "nothing else written");
    check(has_provenance(cov.process, v1 + 8176u * 0x1000u, 4, p1, a1) &&
              has_provenance(cov.process, v1b, 4, p1 + 0x10000u, a1),
          "direct provenance = A1");
    end_case("a leaf-crossing allocation", "APPLIED both pieces");

    begin_case("map_larger_than_leaf");
    v2 = new_leaf_va();
    next_leaf_base += UINT64_C(0x4000000);
    a2 = create_allocation(cov.device, 0x3000000); /* 48 MiB over three leaves */
    ptes_linear(2048, p2, 0);
    upd_init(&u, cov.process, a2, l2a, v2, 6144, 2048, 0);
    check(upt(&u) == STATUS_SUCCESS, "first piece");
    ptes_linear(8192, p2 + 0x800000u, 0);
    upd_init(&u, cov.process, a2, l2b, v2 + 0x2000000u, 0, 8192, 0);
    u.offset = 0x800000;
    check(upt(&u) == STATUS_SUCCESS, "whole middle leaf");
    ptes_linear(2048, p2 + 0x2800000u, 0);
    upd_init(&u, cov.process, a2, l2c, v2 + 0x4000000u, 0, 2048, 0);
    u.offset = 0x2800000;
    check(upt(&u) == STATUS_SUCCESS, "last piece");
    check(range_linear(twin_of(l2a), 1536, 512, p2, 0), "first leaf groups 1536..2047");
    check(range_linear(twin_of(l2b), 0, 2048, p2 + 0x800000u, 0), "middle leaf, all 2048");
    check(range_linear(twin_of(l2c), 0, 512, p2 + 0x2800000u, 0), "last leaf groups 0..511");
    end_case("an allocation larger than a leaf", "APPLIED 3 pieces, 3072 groups");

    begin_case("map_mid_leaf");
    a3 = create_allocation(cov.device, 0x10000);
    ptes_linear(16, p3, 0);
    upd_init(&u, cov.process, a3, l3, new_leaf_va(), 400, 16, 0);
    uint64_t v3 = u.va - 400u * 0x1000u;
    check(upt(&u) == STATUS_SUCCESS, "applied");
    check(range_linear(twin_of(l3), 100, 4, p3, 0) && twin_of(l3)[99] == 0 &&
              twin_of(l3)[104] == 0,
          "groups 100..103 only");
    end_case("starts and ends mid-leaf (4 KiB entries)", "APPLIED groups 100-103");

    begin_case("map_mid_leaf_64k");
    a3b = create_allocation(cov.device, 0x20000);
    ptes_clear();
    pte_set(0, p3b, 0);
    pte_set(1, p3b + 0x10000u, 0);
    uint64_t v3b = new_leaf_va();
    upd_init(&u, cov.process, a3b, l3b, v3b, 10, 2, 0x8);
    check(upt(&u) == STATUS_SUCCESS, "applied");
    check(range_linear(twin_of(l3b), 40, 8, p3b, 0) && twin_of(l3b)[39] == 0 &&
              twin_of(l3b)[48] == 0,
          "groups 40..47 only");
    end_case("starts and ends mid-leaf (64 KiB entries)", "APPLIED groups 40-47");

    begin_case("unmap_leaf_crossing");
    unmap_allocationless(&cov, l1a, v1, 8176, 16, 0);
    unmap_allocationless(&cov, l1b, v1b, 0, 16, 0);
    check(range_eq(twin_of(l1a), 2044, 4, 0) && range_eq(twin_of(l1b), 0, 4, 0), "invalid");
    check(no_provenance(cov.process, v1 + 8176u * 0x1000u, 4) &&
              no_provenance(cov.process, v1b, 4),
          "provenance removed");
    end_case("unmap of the leaf-crossing allocation", "APPLIED invalid");

    begin_case("unmap_larger_than_leaf");
    unmap_allocationless(&cov, l2a, v2, 6144, 2048, 0);
    unmap_allocationless(&cov, l2b, v2 + 0x2000000u, 0, 8192, 0);
    unmap_allocationless(&cov, l2c, v2 + 0x4000000u, 0, 2048, 0);
    check(range_eq(twin_of(l2a), 0, 2048, 0) && range_eq(twin_of(l2b), 0, 2048, 0) &&
              range_eq(twin_of(l2c), 0, 2048, 0),
          "all invalid");
    end_case("unmap of the larger-than-leaf allocation", "APPLIED invalid");

    begin_case("unmap_mid_leaf");
    /* An eviction that carries hAllocation and stays in bounds. */
    ptes_clear();
    upd_init(&u, cov.process, a3, l3, v3, 400, 16, 4);
    check(upt(&u) == STATUS_SUCCESS, "eviction applied");
    check(range_eq(twin_of(l3), 100, 4, 0), "groups 100..103 invalid");
    unmap_allocationless(&cov, l3b, v3b, 10, 2, 0x8);
    check(range_eq(twin_of(l3b), 40, 8, 0), "64 KiB groups 40..47 invalid");
    check(no_provenance(cov.process, v3 + 400u * 0x1000u, 4), "provenance removed");
    end_case("unmap of the mid-leaf allocations (eviction with hAllocation, 64 KiB)",
             "APPLIED invalid");

    begin_case("coverage_no_drops");
    check(drops_persisted() == drops0, "no update in the coverage rows was dropped");
    end_case("maps/unmaps never drop", "counter unchanged");
}

/* ---- sparse / zero-page binds and Mesa's create/destroy overlap --------------------------- */

static void single_page_rows(void)
{
    struct upd u;
    uint64_t ro = expect_pte(ZERO_BO_PA, 1);
    HANDLE chunk;
    uint64_t chunk_pa = new_pa(0x40000);
    ULONG drops0 = drops_persisted();
    uint32_t since;

    begin_case("evidence_summary_persisted");
    check(reg_or(L"AgxwSinglePageApplies", 0) == 2u, "applies 2");
    check(reg_or(L"AgxwSinglePageEntries", 0) == 8192u, "8192 4 KiB entries");
    check(reg_or(L"AgxwSinglePageFirstStart", 0) == 8016u &&
              reg_or(L"AgxwSinglePageFirstCount", 0) == 176u,
          "first StartIndex 8016, count 176");
    check(((uint64_t)reg_or(L"AgxwSinglePageLowVaHigh", 0) << 32 |
           reg_or(L"AgxwSinglePageLowVaLow", 0)) == FILL_VA,
          "lowest VA 0x5B_FDF5_0000");
    check(((uint64_t)reg_or(L"AgxwSinglePageHighVaHigh", 0) << 32 |
           reg_or(L"AgxwSinglePageHighVaLow", 0)) == FILL_VA + UINT64_C(0x2000000),
          "highest VA 0x5B_FFF5_0000");
    check((reg_or(L"AgxwSinglePageVerdict", 0) & 1u) != 0u, "verdict: repeated 4-PFN cycle");
    check(((uint64_t)reg_or(L"AgxwSinglePageFirstPfnHigh", 0) << 32 |
           reg_or(L"AgxwSinglePageFirstPfnLow", 0)) == (ZERO_BO_PA >> 12),
          "first PFN");
    end_case("single-page summary survives ring overflow (E1)", "persisted summary = the fill");

    /* Mesa's create path: the fill (replayed above), then an ordinary RW
     * 256 KiB chunk map at the table base (hk_descriptor_table.c:79-121). */
    begin_case("overlap_chunk_over_fill");
    since = journal_total();
    chunk = create_allocation(hk.device, 0x40000);
    ptes_linear(64, chunk_pa, 0);
    upd_init(&u, hk.process, chunk, hk_lower, FILL_LEAF_LOWER, 8016, 64, 0);
    check(upt(&u) == STATUS_SUCCESS, "chunk map applied");
    check(range_linear(twin_of(hk_lower), 2004, 16, chunk_pa, 0),
          "entries 8016-8079 (groups 2004-2019) = chunk RW PTEs");
    check(range_eq(twin_of(hk_lower), 2020, 28, ro), "8080-8191 keep the RO fill PTE");
    check(range_eq(twin_of(hk_upper), 0, 2004, ro), "upper piece keeps the RO fill PTE");
    check(has_provenance(hk.process, FILL_VA, 16, chunk_pa, chunk),
          "provenance 8016-8079 is the chunk's");
    check(no_provenance(hk.process, FILL_VA + 0x40000u, 28), "fill entries: no provenance");
    check(journal_find(AGXW_G17_DDI_BUILD_PAGING, REASON_SINGLE_PAGE, since) == NULL,
          "the chunk map is not single-page");
    check(drops_persisted() == drops0 && process_drops(hk.process) == 0, "no drop, counter 0");
    check(reg_or(L"AgxwSinglePageApplies", 0) == 2u, "summary still the fill's two pieces");
    expect_submit_passes_gate(&hk);
    end_case("Mesa create: chunk map replacing part of the fill", "APPLIED, no drop");

    /* Mesa's destroy path with the chunk still inside: one UNBIND of the
     * whole 32 MiB becomes VidMm's allocationless invalidation per leaf
     * piece (hk_descriptor_table.c:195-215). */
    begin_case("overlap_destroy_unmap");
    unmap_allocationless(&hk, hk_lower, FILL_LEAF_LOWER, 8016, 176, 0);
    unmap_allocationless(&hk, hk_upper, FILL_LEAF_UPPER, 0, 8016, 0);
    check(range_eq(twin_of(hk_lower), 2004, 44, 0) && range_eq(twin_of(hk_upper), 0, 2004, 0),
          "every entry of both pieces invalid");
    check(no_provenance(hk.process, FILL_VA, 44) && no_provenance(hk.process, FILL_LEAF_UPPER, 16),
          "fill and chunk provenance cleared");
    check(drops_persisted() == drops0 && process_drops(hk.process) == 0, "counter 0");
    end_case("Mesa destroy: whole-fill unmap with the chunk inside", "APPLIED invalid, no drop");

    /* Not Mesa's path: unmap the chunk alone, keep the rest of the fill. */
    begin_case("overlap_chunk_unmap");
    {
        struct client c = new_client();
        HANDLE z = create_allocation(c.device, 0x10000), ch = create_allocation(c.device, 0x40000);
        UINT64 *lo = new_leaf();
        uint64_t base = new_leaf_va(), zpa = new_pa(0x10000), cpa = new_pa(0x40000);
        uint64_t zro = expect_pte(zpa, 1);
        ptes_cycle(176, zpa, 1);
        upd_init(&u, c.process, z, lo, base, 8016, 176, 2);
        u.protection = AGXW_VAPROT_SINGLE_PAGE;
        check(upt(&u) == STATUS_SUCCESS, "fill");
        ptes_linear(64, cpa, 0);
        upd_init(&u, c.process, ch, lo, base, 8016, 64, 0);
        check(upt(&u) == STATUS_SUCCESS, "chunk");
        unmap_allocationless(&c, lo, base, 8016, 64, 0);
        check(range_eq(twin_of(lo), 2004, 16, 0), "8016-8079 invalid");
        check(range_eq(twin_of(lo), 2020, 28, zro), "rest of the fill unchanged");
        check(no_provenance(c.process, base + 8016u * 0x1000u, 16), "no stale chunk provenance");
        check(process_drops(c.process) == 0, "no drop");
    }
    end_case("unmap of the chunk alone", "APPLIED invalid, fill kept");

    begin_case("overlap_fill_over_map");
    {
        struct client c = new_client();
        UINT64 *lo = new_leaf();
        uint64_t base = new_leaf_va(), mpa = new_pa(0x10000), zpa = new_pa(0x10000);
        HANDLE m = map_linear(&c, lo, base, 0, 16, mpa, 0, 0);
        HANDLE z = create_allocation(c.device, 0x10000);
        check(has_provenance(c.process, base, 4, mpa, m), "the ordinary map is direct first");
        ptes_cycle(64, zpa, 1);
        upd_init(&u, c.process, z, lo, base, 0, 64, 2);
        u.protection = AGXW_VAPROT_SINGLE_PAGE;
        check(upt(&u) == STATUS_SUCCESS, "fill applied");
        check(range_eq(twin_of(lo), 0, 16, expect_pte(zpa, 1)),
              "every covered entry is the RO fill PTE");
        check(range_eq(lo, 0, 16, expect_pte(zpa, 1)), "canonical too");
        check(no_provenance(c.process, base, 16), "the old map's provenance released");
        check(process_drops(c.process) == 0, "no drop");
    }
    end_case("a fill landing on an ordinary map", "APPLIED, old provenance gone");

    begin_case("sp_single_group");
    {
        struct client c = new_client();
        UINT64 *lo = new_leaf();
        uint64_t base = new_leaf_va(), zpa = new_pa(0x10000);
        HANDLE z = create_allocation(c.device, 0x10000);
        since = journal_total();
        ptes_cycle(4, zpa, 1);
        upd_init(&u, c.process, z, lo, base, 4, 4, 0);
        u.protection = AGXW_VAPROT_SINGLE_PAGE;
        check(upt(&u) == STATUS_SUCCESS, "applied");
        check(twin_of(lo)[1] == expect_pte(zpa, 1), "group 1 = RO PTE");
        const struct agxw_g17_ddi_entry *e =
            journal_find(AGXW_G17_DDI_BUILD_PAGING, REASON_SINGLE_PAGE, since);
        check(e != NULL && ((e->where >> 27) & 3u) == 2u, "verdict: one group, not 'repeated'");
        check((reg_or(L"AgxwSinglePageVerdict", 0) & 2u) != 0u, "summary verdict bit1");
    }
    end_case("a one-group fill is not counted as proof of the cycle (E3)", "APPLIED, verdict one-group");

    begin_case("sp_use64k_invalid");
    {
        struct client c = new_client();
        UINT64 *lo = new_leaf();
        uint64_t base = new_leaf_va();
        HANDLE z = create_allocation(c.device, 0x10000);
        map_linear(&c, lo, base, 0, 32, new_pa(0x20000), 0, 0);
        ptes_clear();
        upd_init(&u, c.process, z, lo, base, 0, 2, 0x8 | 0x4);
        u.protection = AGXW_VAPROT_SINGLE_PAGE;
        check(upt(&u) == STATUS_SUCCESS, "applied");
        check(range_eq(twin_of(lo), 0, 8, 0), "64 KiB eviction of a fill: invalid");
        check(process_drops(c.process) == 0, "no drop");
    }
    end_case("Use64KB single-page eviction applies invalid (U1)", "APPLIED invalid");

    begin_case("sp_eviction_with_allocation");
    {
        struct client c = new_client();
        UINT64 *lo = new_leaf();
        uint64_t base = new_leaf_va(), zpa = new_pa(0x10000);
        HANDLE z = create_allocation(c.device, 0x10000);
        ptes_cycle(64, zpa, 1);
        upd_init(&u, c.process, z, lo, base, 0, 64, 2);
        u.protection = AGXW_VAPROT_SINGLE_PAGE;
        check(upt(&u) == STATUS_SUCCESS, "fill");
        ptes_clear();
        upd_init(&u, c.process, z, lo, base, 0, 64, 4);
        u.protection = AGXW_VAPROT_SINGLE_PAGE;
        check(upt(&u) == STATUS_SUCCESS, "eviction applied");
        check(range_eq(twin_of(lo), 0, 16, 0), "invalid");
        check(process_drops(c.process) == 0, "no drop");
        check(reg_or(L"AgxwSinglePageInvalidApplies", 0) >= 1u, "summary: invalid applies");
    }
    end_case("eviction of a fill carrying hAllocation (4 KiB)", "APPLIED invalid");
}

/* ---- clean process, telemetry, directory levels, kept failures ---------------------------- */

static void clean_and_telemetry(void)
{
    struct upd u;

    begin_case("clean_process");
    {
        struct client c = new_client();
        UINT64 *lo = new_leaf();
        uint64_t base = new_leaf_va(), zpa = new_pa(0x10000);
        HANDLE z = create_allocation(c.device, 0x10000);
        map_linear(&c, lo, base, 64, 16, new_pa(0x10000), 0, 0);
        ptes_cycle(64, zpa, 1);
        upd_init(&u, c.process, z, lo, base, 0, 64, 2);
        u.protection = AGXW_VAPROT_SINGLE_PAGE;
        check(upt(&u) == STATUS_SUCCESS, "fill");
        unmap_allocationless(&c, lo, base, 64, 16, 0);
        check(process_drops(c.process) == 0, "its counter stays 0");
        expect_submit_passes_gate(&c);
        expect_submit_passes_gate(&c);
    }
    end_case("a clean process", "counter 0, submits pass the gate");

    begin_case("telemetry_groups_split");
    {
        struct client c = new_client();
        UINT64 *lo = new_leaf();
        uint64_t base = new_leaf_va();
        ULONG wb0 = (ULONG)adapter->PagingGroupsDirectWb, wc0 = (ULONG)adapter->PagingGroupsDirectWc;
        map_linear(&c, lo, base, 0, 16, new_pa(0x10000), 0, AGXW_ALLOC_WRITEBACK);
        map_linear(&c, lo, base, 64, 32, new_pa(0x20000), 0, 0);
        check((ULONG)adapter->PagingGroupsDirectWb == wb0 + 4, "WRITEBACK: +4 direct groups");
        check((ULONG)adapter->PagingGroupsDirectWc == wc0 + 8, "write-combined: +8 direct groups");
        /* Persisted at most once a second; put the last write far behind. */
        adapter->PagingEvidenceLastPersist = -(LONG64)20000000;
        map_linear(&c, lo, base, 256, 16, new_pa(0x10000), 0, 0);
        check(reg_or(L"AgxwGroupsDirectWb", 0) == (ULONG)adapter->PagingGroupsDirectWb &&
                  reg_or(L"AgxwGroupsDirectWc", 0) == (ULONG)adapter->PagingGroupsDirectWc,
              "group counters persisted");
    }
    end_case("16 KiB groups by cache class (Plan.cached)", "direct WB/WC counted and persisted");

    begin_case("level1_unknown_protection_applies");
    {
        struct client c = new_client();
        UINT64 *l1 = new_leaf(), *child = new_leaf();
        ptes_clear();
        ptes[0].Valid = 1;
        ptes[0].PageTableAddress = (uint64_t)(ULONG_PTR)child >> 12;
        RtlZeroMemory(&u, sizeof(u));
        u.level = 1, u.start = 5, u.count = 1, u.process = c.process, u.table = l1;
        u.va = UINT64_C(0x3000000000);
        u.protection = 0x10; /* a client bit VidMm propagates; unused for directories */
        check(upt(&u) == STATUS_SUCCESS, "level-1 write applied");
        check(twin_of(l1) != NULL && ENTRY_VALID(twin_of(l1)[5]), "PDE written");
        check(process_drops(c.process) == 0, "not a drop");
    }
    end_case("DriverProtection is leaf-only (D15)", "APPLIED level 1");

    begin_case("telemetry_shadow_first");
    {
        struct client c = new_client();
        UINT64 *lo = new_leaf();
        uint64_t base = new_leaf_va();
        /* Real RAM (the shadow gathers the source bytes): contiguous 4 KiB
         * pages that are not 16 KiB aligned, so no direct AGX page exists. */
        uint64_t pa = (uint64_t)(ULONG_PTR)kx_alloc_pages(0x20000) + 0x1000u;
        LONG flushes = (LONG)kx_registry_flushes;
        HANDLE a = create_allocation_flags(c.device, 0x10000, AGXW_ALLOC_WRITEBACK);
        ptes_linear(16, pa, 0);
        upd_init(&u, c.process, a, lo, base, 32, 16, 0);
        NTSTATUS s = upt(&u);
        note_hex("shadow map status", (uint32_t)s);
        check(s == STATUS_SUCCESS, "shadowed map applied");
        check(reg_or(L"AgxwShadowGroups", 0) == 4u, "4 shadowed groups");
        check(reg_or(L"AgxwShadowLeases", 0) >= 1u && reg_or(L"AgxwShadowLive", 0) >= 1u,
              "leases and live persisted");
        check(((uint64_t)reg_or(L"AgxwShadowFirstVaHigh", 0) << 32 |
               reg_or(L"AgxwShadowFirstVaLow", 0)) == base + 32u * 0x1000u,
              "first shadowed group's VA");
        {
            /* 0.19.18.0 K1: the allocation's CreateGeneration and the
             * process's ordinal, never their handles. */
            uintptr_t cookie = 0;
            uint64_t generation = 0;
            enum agxw_direct_cache_class cls;
            (void)AgxwGetAllocationBindingIdentityLocked(adapter, a, &cookie, &generation, &cls);
            check(generation != 0u &&
                      ((uint64_t)reg_or(L"AgxwShadowFirstAllocationGenerationHigh", 0) << 32 |
                       reg_or(L"AgxwShadowFirstAllocationGenerationLow", 0)) == generation,
                  "its allocation's CreateGeneration");
            check(AgxwProcessOrdinalLocked(adapter, c.process) != 0u &&
                      ((uint64_t)reg_or(L"AgxwShadowFirstProcessOrdinalHigh", 0) << 32 |
                       reg_or(L"AgxwShadowFirstProcessOrdinalLow", 0)) ==
                          AgxwProcessOrdinalLocked(adapter, c.process),
                  "its process's ordinal");
            check(reg_dword(L"AgxwShadowFirstAllocationLow", &(ULONG){0}) == 0 &&
                      reg_dword(L"AgxwShadowFirstProcessLow", &(ULONG){0}) == 0,
                  "the 0.19.17.0 handle values are no longer written");
        }
        check((LONG)kx_registry_flushes > flushes, "first lease flushed urgently");
        check((ULONG)adapter->PagingGroupsShadowWb >= 4u, "shadowed WB groups counted");
        check(process_drops(c.process) == 0, "telemetry only: not a drop");
    }
    end_case("shadow telemetry (first lease urgent)", "persisted leases/live/first VA");
}

static void kept_failures(void)
{
    struct upd u;

    begin_case("kept_system_process");
    {
        HANDLE sys = create_process(TRUE);
        UINT64 *lo = new_leaf();
        HANDLE a = create_allocation(cov.device, 0x10000);
        ULONG d0 = drops_persisted();
        ptes_linear(32, new_pa(0x20000), 0);
        upd_init(&u, sys, a, lo, new_leaf_va(), 0, 32, 0);
        NTSTATUS s = upt(&u);
        check(s == STATUS_ALLOCATION_BUSY, "system process keeps the failure");
        check(adapter->PagingFailureDetail == 11, "detail 11");
        check(drops_persisted() == d0, "not counted as a drop");
    }
    end_case("system/paging process is not a client (D9)", "KEPT failure (ALLOCATION_BUSY)");

    begin_case("kept_twin_unavailable");
    {
        struct client c = new_client();
        UINT64 *lo = new_leaf();
        HANDLE a = create_allocation(c.device, 0x10000);
        ULONG d0 = drops_persisted();
        ptes_linear(32, new_pa(0x20000), 0);
        upd_init(&u, c.process, a, lo, new_leaf_va(), 0, 32, 0); /* detail 11, new leaf */
        InterlockedExchange(&adapter->PageTableTransactionFaultAfter, 1);
        NTSTATUS s = upt(&u);
        InterlockedExchange(&adapter->PageTableTransactionFaultAfter, 0);
        check(s == STATUS_ALLOCATION_BUSY, "no twin for the invalidation: failure kept");
        check(drops_persisted() == d0 && process_drops(c.process) == 0, "not counted");
    }
    end_case("drop cannot write its invalidation (D11)", "KEPT failure (ALLOCATION_BUSY)");
}

/* Last, so the persisted ring (the last 64 lines) holds one of each new line
 * for decode-ddi-journal.py (run.py checks the decoded fields). */
static void decoder_lines(void)
{
    struct drop_ctx d;
    struct upd u;

    begin_case("decoder_lines");
    drop_setup(&d, 0, 16);
    ptes_cycle(64, d.zero_pa, 1);
    upd_init(&u, d.c.process, d.zero, d.leaf, d.leaf_va, 64, 64, 2);
    u.protection = AGXW_VAPROT_SINGLE_PAGE;
    check(upt(&u) == STATUS_SUCCESS, "fill applied");
    ptes_linear(32, d.pre_pa, 0);
    upd_init(&u, d.c.process, d.pre, d.leaf, d.leaf_va, 0, 32, 0);
    check(upt(&u) == STATUS_SUCCESS, "drop");
    expect_submit_refused(&d.c, 1, d.leaf_va, 11);
    end_case("journal holds SINGLE_PAGE, PAGING_DROPPED, BINDS_DROPPED for the decoder",
             "decoded by run.py");
}

/* 0.19.18.0 K1 (FAILURE-MODES-refusal-evidence.md): no kernel pointer is
 * persisted or journaled. Every driver object the DDIs handed out (processes,
 * devices, contexts, allocations), the adapter and the paging DMA buffer are
 * in kernel pool here. None may appear as:
 * - a 64-bit word at any 4-byte aligned offset of a REG_BINARY value (the DDI
 *   journal among them) -- a Low/High field pair included;
 * - a REG_DWORD Low/High pair read as one 64-bit value;
 * - a lone REG_DWORD equal to its low 32 bits (a truncated pointer).
 * Lone 32-bit windows inside binaries are not compared: the replay's GPU VAs
 * (0x20xx000000) share low words with its round pool addresses. Last, so
 * every writer has run. */
static int replay_is_pointer(uint64_t v, int low_only)
{
    for (ULONG k = 0; k < replay_pointer_count; k++)
        if (low_only ? (uint32_t)replay_pointers[k] == (uint32_t)v && v >= 0x10000u
                     : replay_pointers[k] == v)
            return 1;
    return 0;
}

static ULONG name_len(const WCHAR *n)
{
    ULONG i = 0;
    while (n[i])
        i++;
    return i;
}

static void say_name(const WCHAR *n)
{
    for (ULONG i = 0; n[i]; i++) {
        char ch[2] = {(char)n[i], 0};
        kx_say(ch);
    }
}

static void no_kernel_pointer_persisted(void)
{
    uint32_t hits = 0, values = 0;
    begin_case("no_kernel_pointer_persisted");
    replay_remember_pointer(adapter);
    replay_remember_pointer(dma);
    for (ULONG i = 0; i < kx_value_count; i++) {
        const struct kx_value *v = &kx_values[i];
        ULONG len = name_len(v->name);
        if (v->preset)
            continue;
        values++;
        if (v->type != REG_DWORD) {
            for (ULONG o = 0; o + 8u <= v->size; o += 4u) {
                uint64_t w;
                memcpy(&w, v->data + o, 8);
                if (replay_is_pointer(w, 0)) {
                    kx_say("  pointer in "), say_name(v->name), note_hex(" at offset", o);
                    hits++;
                }
            }
        } else if (len > 3u && v->name[len - 3] == 'L' && v->name[len - 2] == 'o' &&
                   v->name[len - 1] == 'w') {
            WCHAR high[96];
            ULONG h, lo32 = 0;
            if (len + 2u >= sizeof(high) / sizeof(high[0]))
                continue;
            for (h = 0; h < len - 3u; h++)
                high[h] = v->name[h];
            high[h++] = L'H', high[h++] = L'i', high[h++] = L'g', high[h++] = L'h', high[h] = 0;
            memcpy(&lo32, v->data, 4);
            if (replay_is_pointer(((uint64_t)reg_or(high, 0) << 32) | lo32, 0)) {
                kx_say("  pointer in "), say_name(v->name), kx_say("/High\n");
                hits++;
            }
        } else if (!(len > 4u && v->name[len - 4] == 'H' && v->name[len - 3] == 'i')) {
            ULONG d = 0;
            memcpy(&d, v->data, 4);
            if (replay_is_pointer(d, 1)) {
                kx_say("  truncated pointer in "), say_name(v->name), kx_say("\n");
                hits++;
            }
        }
    }
    note_hex("registry values scanned", values);
    note_hex("driver pointers known", replay_pointer_count);
    check(replay_pointer_count >= 8u, "the replay collected the driver's object pointers");
    check(hits == 0u, "no driver pointer in any persisted value or the journal");
    end_case("every persisted value and the DDI journal", "no kernel pointer (K1)");
}

/* 0.19.20.0 (FAILURE-MODES-g17-compute.md F68-F71, F77): the production
 * routing of a COMPUTE command through AgxwG17RenderSubmitLocked, called as
 * AgxwSubmitG17Locked calls it once the DMA buffer is fetched (DeviceLock
 * held), on a device whose root is published and which has no render job: a
 * compute (refused, COMPUTE_NO_RENDER, its evidence persisted), a compute
 * with vdm barrier 1 (CMD_HEADER, evidence step 14), type 2 (CMD_TYPE, no
 * evidence) and a render with that barrier (CMD_HEADER, no evidence: render
 * framing unchanged). */
static const struct agxw_g17_ddi_entry *entry_after(uint16_t ddi, uint16_t reason, uint32_t since)
{
    const struct agxw_g17_ddi_journal *j = journal();
    const struct agxw_g17_ddi_entry *first = NULL;
    if (j == NULL)
        return NULL;
    for (uint32_t i = 0; i < AGXW_G17_DDI_JOURNAL_ENTRIES; i++) {
        const struct agxw_g17_ddi_entry *e = &j->entries[i];
        if (e->seq >= since && e->seq < j->total && e->ddi == ddi && e->reason == reason &&
            (first == NULL || e->seq < first->seq))
            first = e;
    }
    return first;
}

static uint32_t compute_command(UCHAR *cmd, uint16_t type, uint16_t vdm, uint16_t cdm)
{
    const uint64_t base = UINT64_C(0x2000000040), end = base + 48u;
    RtlZeroMemory(cmd, 8u + 128u);
    cmd[0] = (UCHAR)type;
    cmd[2] = 128u;
    cmd[4] = (UCHAR)vdm, cmd[5] = (UCHAR)(vdm >> 8), cmd[6] = (UCHAR)cdm, cmd[7] = (UCHAR)(cdm >> 8);
    RtlCopyMemory(cmd + 8u + 0x08u, &base, 8);
    RtlCopyMemory(cmd + 8u + 0x10u, &end, 8);
    return 8u + 128u;
}

static void compute_routing(void)
{
    static UCHAR cmd[8u + 128u];
    static struct agxw_submit_private_v5 priv5;
    struct client c;
    UINT64 *root;
    BOOLEAN arm = TRUE;
    NTSTATUS sr, s1, s2, s3, s4;
    uint32_t since, n;
    ULONG count = 0;
    const struct agxw_g17_ddi_entry *e;
    struct kx_value *rec;

    begin_case("compute_routing_through_the_miniport");
    c = new_client();
    root = (UINT64 *)kx_alloc_pages(0x4000);
    since = journal_total();
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&adapter->DeviceLock);
    sr = AgxwG17RenderSetRootLocked(adapter, c.vm, (uint64_t)(ULONG_PTR)root);
    n = compute_command(cmd, NTASI_KMD_UAPI_CMD_COMPUTE, 0xffffu, 0xffffu);
    /* Call 1 carries a minimal VALID private of the version this adapter expects: v5, no ranges, no flags (the
     * adapter has no primary-write contract, so AgxwPrimaryWritesAcquireLocked returns success with no set).
     * Production never passes NULL (AgxwSubmitCommandVirtual validates the private first). Calls 2-4 keep
     * NULL/0: the header, barrier and type checks refuse them before the private is read. */
    RtlZeroMemory(&priv5, sizeof(priv5));
    priv5.base.version = AGXW_SUBMIT_PRIVATE_VERSION_V5;
    priv5.base.struct_size = (uint32_t)sizeof(priv5);
    check(agxw_profile_submit_private_validate(AgxwHardwareProfile(adapter), &priv5.base,
                                               (uint32_t)sizeof(priv5)) == 0 &&
              !adapter->G17PrimaryWriteContract,
          "call 1's private: a valid v5 for this adapter (no primary-write contract)");
    s1 = AgxwG17RenderSubmitLocked(adapter, (PAGXW_CONTEXT)c.context, c.vm, cmd, n, &priv5.base,
                                   (uint32_t)sizeof(priv5), 0x7001u, &arm);
    n = compute_command(cmd, NTASI_KMD_UAPI_CMD_COMPUTE, 1u, 0xffffu);
    s2 = AgxwG17RenderSubmitLocked(adapter, (PAGXW_CONTEXT)c.context, c.vm, cmd, n, NULL, 0u, 0x7002u, &arm);
    n = compute_command(cmd, 2u, 0xffffu, 0xffffu);
    s3 = AgxwG17RenderSubmitLocked(adapter, (PAGXW_CONTEXT)c.context, c.vm, cmd, n, NULL, 0u, 0x7003u, &arm);
    n = compute_command(cmd, NTASI_KMD_UAPI_CMD_RENDER, 1u, 0xffffu);
    s4 = AgxwG17RenderSubmitLocked(adapter, (PAGXW_CONTEXT)c.context, c.vm, cmd, n, NULL, 0u, 0x7004u, &arm);
    ExReleasePushLockExclusive(&adapter->DeviceLock);
    KeLeaveCriticalRegion();
    kx_pump();
    /* What each call returned and what the journal recorded (notes, not checks). */
    note_hex("s1 (compute first, v5 private) status", (uint32_t)s1);
    note_hex("s2 status", (uint32_t)s2);
    note_hex("s3 status", (uint32_t)s3);
    note_hex("s4 status", (uint32_t)s4);
    {
        const struct agxw_g17_ddi_journal *jj = journal();
        for (uint32_t seq = since; jj != NULL && seq < jj->total; seq++)
            for (uint32_t i = 0; i < AGXW_G17_DDI_JOURNAL_ENTRIES; i++)
                if (jj->entries[i].seq == seq) {
                    kx_say("  journal ddi=");
                    kx_dec(jj->entries[i].ddi);
                    kx_say(" reason=");
                    kx_dec(jj->entries[i].reason);
                    kx_say(" status=0x");
                    kx_hex((uint32_t)jj->entries[i].status, 8);
                    kx_say(" where=0x");
                    kx_hex(jj->entries[i].where, 8);
                    kx_say(" detail=0x");
                    kx_hex(jj->entries[i].detail, 16);
                    kx_say("\n");
                }
    }
    check(sr == STATUS_SUCCESS, "the device's root published (SetRootPageTable)");
    check(s1 == STATUS_NOT_SUPPORTED, "a compute before any render: STATUS_NOT_SUPPORTED (F71)");
    e = entry_after(AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_COMPUTE_NO_RENDER, since);
    check(e != NULL && e->detail == 0x7001u, "journal: SUBMIT / COMPUTE_NO_RENDER naming the fence");
    e = entry_after(AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_REFUSAL, since);
    check(e != NULL && (e->where & 0xfu) == AGXW_G17_JOB_COMPUTE_STEP_NO_RENDER &&
              (e->where & AGXW_G17_REFUSAL_WHERE_JOB_CHECK) != 0u &&
              (e->where & AGXW_G17_REFUSAL_WHERE_PERSISTED) != 0u &&
              e->status == AGXW_G17_JOB_COMPUTE_NO_RENDER,
          "journal: its REFUSAL line (step 15, job check, persisted, status 0x7000) (F77)");
    check(s2 == STATUS_INVALID_PARAMETER, "a compute with vdm barrier 1: STATUS_INVALID_PARAMETER (F70)");
    e = entry_after(AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_CMD_HEADER, since);
    check(e != NULL && ((e->detail >> 16) & 0xffffu) == 1u, "journal: CMD_HEADER with vdm barrier 1");
    check(s3 == STATUS_NOT_SUPPORTED &&
              entry_after(AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_CMD_TYPE, since) != NULL,
          "type 2: STATUS_NOT_SUPPORTED, CMD_TYPE (F1)");
    check(s4 == STATUS_INVALID_PARAMETER, "a render with vdm barrier 1: STATUS_INVALID_PARAMETER");
    check(!arm, "nothing queued or published: no poll armed");
    check(reg_dword(L"AgxwRefusalCount", &count) && count == 2u,
          "AgxwRefusalCount = 2: the two compute refusals, not the type or render framing ones");
    rec = kx_find_value(L"AgxwRefusalRecord");
    check(rec != NULL && rec->size == sizeof(struct agxw_g17_refusal_record) &&
              ((const struct agxw_g17_refusal_record *)rec->data)->job_check == AGXW_G17_JOB_CHECK_COMPUTE &&
              ((const struct agxw_g17_refusal_record *)rec->data)->step == AGXW_G17_JOB_COMPUTE_STEP_NO_RENDER &&
              ((const struct agxw_g17_refusal_record *)rec->data)->translate_status ==
                  AGXW_G17_JOB_COMPUTE_NO_RENDER &&
              ((const struct agxw_g17_refusal_record *)rec->data)->fence == 0x7001u &&
              ((const struct agxw_g17_refusal_record *)rec->data)->command[0] == UINT64_C(0x2000000040) &&
              ((const struct agxw_g17_refusal_record *)rec->data)->command_bytes == 8u + 128u,
          "AgxwRefusalRecord: the compute before render (job_check 6, step 15, status 0x7000, fence, stream "
          "base, 136 bytes received)");
    end_case("COMPUTE through the production AgxwG17RenderSubmitLocked: no render job, framing, type, render",
             "NOT_SUPPORTED / INVALID_PARAMETER / NOT_SUPPORTED / INVALID_PARAMETER");
}

/* ---- QueryAdapterInfo (0.20.3.0, design A0 H-U2) ---------------------------------------------------------- */

#define QAI_JOURNAL L"AgxwDdiJournal"
#define QAI_PROBE L"AgxwCapsProbeResult"

/* The harness entry itself: the DDI's guards hold on the replay's started adapter, AgxwQueryAdapterInfo answers,
 * the probe counters move, the per-value counters see the journal's write and flush, the model clock advances.
 * NUMPOWERCOMPONENTS carries no probe bit and is used by no other case, so this is a first (type, status) pair on
 * every version: journalled and flushed at once, and only its failure writes the probe record at OFF. */
static void qai_harness_reach(void)
{
    UINT out[2] = {0xA5A5A5A5u, 0xA5A5A5A5u};
    ULONG jw, jf, pw, calls, under;
    uint64_t t0, i0;
    NTSTATUS s;
    const struct agxw_g17_ddi_entry *e;
    uint32_t since;

    begin_case("qai_harness_reach");
    check(adapter->Started && adapter->StartPolicy.answer_capability_queries != 0u,
          "the QueryAdapterInfo DDI's guards hold: Started, answer_capability_queries");
    check(AgxwDiagnosticsLevel(adapter) == AGXW_DIAG_LEVEL_OFF, "the replay adapter's diagnostics level is OFF");
    since = journal_total();
    jw = reg_writes(QAI_JOURNAL), jf = reg_flushes(QAI_JOURNAL), pw = reg_writes(QAI_PROBE);
    calls = adapter->Probe.query_call_count, under = adapter->Probe.undersized_output_buffers;
    s = qai(DXGKQAITYPE_NUMPOWERCOMPONENTS, out, sizeof(out[0]));
    check(s == STATUS_SUCCESS && out[0] == 0u && out[1] == 0xA5A5A5A5u,
          "NUMPOWERCOMPONENTS with 4 bytes: STATUS_SUCCESS, 0 components, nothing past the buffer");
    check(adapter->Probe.query_call_count == calls + 1u, "one query counts query_call_count once");
    check(reg_writes(QAI_JOURNAL) == jw + 1u && reg_flushes(QAI_JOURNAL) == jf + 1u,
          "a first (type, status) pair: one journal write with one ZwFlushKey");
    check(reg_writes(QAI_PROBE) == pw, "a successful query writes no probe record at OFF");
    e = journal_find(AGXW_G17_DDI_QUERY_ADAPTER_INFO, AGXW_G17_REASON_OK, since);
    check(e != NULL && e->status == 0 &&
              e->detail == ((uint64_t)DXGKQAITYPE_NUMPOWERCOMPONENTS | ((uint64_t)sizeof(out[0]) << 32)),
          "the persisted journal holds the query: ddi 18, OK, detail = type | size << 32");
    s = qai(DXGKQAITYPE_NUMPOWERCOMPONENTS, out, 2u);
    check(s == STATUS_BUFFER_TOO_SMALL, "NUMPOWERCOMPONENTS with 2 bytes: STATUS_BUFFER_TOO_SMALL");
    check(adapter->Probe.undersized_output_buffers == under + 1u,
          "a 2-byte NUMPOWERCOMPONENTS answer counts undersized_output_buffers once");
    /* Two, as released: the failing entry's own urgent request (AgxwG17rRecord, reason != OK) writes and flushes,
     * then the query path's urgent mark and flush write it again. */
    check(reg_writes(QAI_JOURNAL) == jw + 3u && reg_flushes(QAI_JOURNAL) == jf + 3u,
          "the failing first pair: written and flushed at once (two more journal writes, two more ZwFlushKey)");
    check(reg_writes(QAI_PROBE) == pw + 1u, "the failing first pair writes the probe record once at OFF");
    check(qai_guard_failures == 0u, "every query met the DDI's guards");
    t0 = kx_clock_now(), i0 = KeQueryInterruptTime();
    kx_clock_advance(10000000u);
    check(kx_clock_now() - t0 >= 10000000u && KeQueryInterruptTime() - i0 >= 10000000u,
          "the model clock: one second advanced is one second of KeQueryInterruptTime");
    end_case("QueryAdapterInfo reached through the DDI's guards; per-value counters; model clock",
             "harness entry H-U2");
}

/* ---- U2b (design A1): each (type, status) pair journalled once; the header still written ---------------- */

#define QAI_NODEPERF 24u    /* AGXW_QAI_NODEPERFDATA: 40-byte wire, dxgkrnl offers 44 */
#define QAI_ADAPTERPERF 25u /* AGXW_QAI_ADAPTERPERFDATA: 56-byte wire, dxgkrnl offers 53 (boot 162) */
#define QAI_PERFCAPS 26u    /* AGXW_QAI_ADAPTERPERFDATA_CAPS: 32-byte wire */
#define QAI_SECOND 10000000u
#define QAI_STORM_STEP (QAI_SECOND / 22u) /* 22 queries a second, the boot 162 rate */

static UCHAR qai_buf[128];

/* Persisted journal entries for one query (ddi 18, detail = type | size << 32) recorded at or after `since`. */
static uint32_t journal_count_qai(UINT type, UINT size, uint32_t since)
{
    const struct agxw_g17_ddi_journal *j = journal();
    uint32_t n = 0;
    if (j == NULL)
        return 0;
    for (uint32_t i = 0; i < AGXW_G17_DDI_JOURNAL_ENTRIES; i++) {
        const struct agxw_g17_ddi_entry *e = &j->entries[i];
        if (e->seq >= since && e->seq < j->total && e->ddi == AGXW_G17_DDI_QUERY_ADAPTER_INFO &&
            e->detail == ((uint64_t)type | ((uint64_t)size << 32)))
            n++;
    }
    return n;
}

static uint32_t journal_count_qai_status(UINT type, UINT size, uint32_t since, int32_t status)
{
    const struct agxw_g17_ddi_journal *j = journal();
    uint32_t n = 0;
    if (j == NULL)
        return 0;
    for (uint32_t i = 0; i < AGXW_G17_DDI_JOURNAL_ENTRIES; i++) {
        const struct agxw_g17_ddi_entry *e = &j->entries[i];
        if (e->seq >= since && e->seq < j->total && e->ddi == AGXW_G17_DDI_QUERY_ADAPTER_INFO &&
            e->detail == ((uint64_t)type | ((uint64_t)size << 32)) && e->status == status)
            n++;
    }
    return n;
}

/* The boot 162 sequence: type 24 at 44 bytes and type 25 at 53 bytes, alternating. */
static void qai_storm(ULONG queries)
{
    for (ULONG i = 0; i < queries; i++) {
        if ((i & 1u) == 0u)
            (void)qai(QAI_NODEPERF, qai_buf, 44u);
        else
            (void)qai(QAI_ADAPTERPERF, qai_buf, 53u);
        kx_clock_advance(QAI_STORM_STEP);
    }
}

static void c2b_storm(void)
{
    ULONG jw, jf, calls, pw;
    uint32_t since;

    begin_case("c2b_storm");
    since = journal_total();
    jw = reg_writes(QAI_JOURNAL), jf = reg_flushes(QAI_JOURNAL), calls = adapter->Probe.query_call_count;
    pw = reg_writes(QAI_PROBE);
    qai_storm(60u * 22u);
    note_hex("c2b_storm journal writes", reg_writes(QAI_JOURNAL) - jw);
    note_hex("c2b_storm journal flushes", reg_flushes(QAI_JOURNAL) - jf);
    note_hex("c2b_storm probe writes", reg_writes(QAI_PROBE));
    /* The build's expectations (U2a: type 25 answers at 53 bytes): two first pairs, (24, OK) and (25, OK), each
     * journalled and flushed once; the probe record written only by the latch's two new bits (NODEPERFDATA,
     * ADAPTERPERFDATA). */
    check(reg_flushes(QAI_JOURNAL) - jf <= 2u,
          "journal ZwFlushKey over the 60 s storm <= 2 (the two first pairs, each once)");
    check(reg_writes(QAI_JOURNAL) - jw <= 2u + 60u,
          "journal writes over the 60 s storm <= the first pairs' 2 + one a second while dirty");
    check(adapter->Probe.query_call_count - calls == 1320u, "query_call_count counts every query: 1,320");
    check(reg_writes(QAI_PROBE) - pw <= 3u, "probe writes over the 60 s storm <= 3 (the latch's bits only)");
    check(journal_count_qai(QAI_NODEPERF, 44u, since) == 1u && journal_count_qai(QAI_ADAPTERPERF, 53u, since) == 1u,
          "the persisted journal holds one entry per pair: (24, 44 B) once, (25, 53 B) once");
    check(journal_count_qai_status(QAI_ADAPTERPERF, 53u, since, 0) == 1u,
          "the (25, 53 B) entry is STATUS_SUCCESS");
    end_case("60 s, 22 queries a second, types 24 (44 B) and 25 (53 B)", "U2b case 4");
}

/* A new pair is journalled and flushed at once, also when the same type failed before (success and failure are
 * separate pairs). */
static void c2b_new_pair(void)
{
    ULONG jw, jf;
    NTSTATUS s;
    const struct agxw_g17_ddi_entry *e;
    uint32_t since;

    begin_case("c2b_new_pair");
    since = journal_total();
    jw = reg_writes(QAI_JOURNAL), jf = reg_flushes(QAI_JOURNAL);
    s = qai(QAI_PERFCAPS, qai_buf, 31u);
    check(s == STATUS_BUFFER_TOO_SMALL, "type 26 at 31 bytes: STATUS_BUFFER_TOO_SMALL");
    check(reg_writes(QAI_JOURNAL) == jw + 2u && reg_flushes(QAI_JOURNAL) == jf + 2u &&
              journal_find(AGXW_G17_DDI_QUERY_ADAPTER_INFO, AGXW_G17_REASON_NOT_READY, since) != NULL,
          "the failing new pair (26, BUFFER_TOO_SMALL): journalled and flushed at once, as released");
    since = journal_total();
    jw = reg_writes(QAI_JOURNAL), jf = reg_flushes(QAI_JOURNAL);
    s = qai(QAI_PERFCAPS, qai_buf, 32u);
    check(s == STATUS_SUCCESS, "type 26 at 32 bytes: STATUS_SUCCESS");
    check(reg_writes(QAI_JOURNAL) == jw + 1u && reg_flushes(QAI_JOURNAL) == jf + 1u,
          "the new pair (26, OK) after (26, BUFFER_TOO_SMALL): exactly one journal write with one ZwFlushKey");
    e = journal_find(AGXW_G17_DDI_QUERY_ADAPTER_INFO, AGXW_G17_REASON_OK, since);
    check(e != NULL && e->status == 0 && e->detail == ((uint64_t)QAI_PERFCAPS | ((uint64_t)32u << 32)),
          "its persisted entry: ddi 18, OK, status 0, detail 26 | 32 << 32");
    end_case("after the storm: type 26 refused at 31 B, then answered at 32 B", "U2b case 5 (pin)");
}

/* A regression guard: a refusal after the storm is still written at once with its flush. */
static void c2b_refusal_still_urgent(void)
{
    struct client c;
    ULONG jf;
    uint32_t since;
    NTSTATUS s;

    begin_case("c2b_refusal_still_urgent");
    c = new_client();
    qai_storm(22u);
    since = journal_total();
    jf = reg_flushes(QAI_JOURNAL);
    s = submit(c.context);
    check(!NT_SUCCESS(s), "the replay's empty submit record is refused");
    check(journal_find(AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PRIVATE_DATA, since) != NULL,
          "the refusal (SUBMIT / PRIVATE_DATA) is in the persisted journal at once");
    check(reg_flushes(QAI_JOURNAL) > jf, "the refusal's journal write is flushed (ZwFlushKey)");
    end_case("a refused submit after the storm", "U2b case 6 (regression guard)");
}

/* B3: dirty journal state that asks for no flush still reaches the registry within a second during the storm,
 * without a key flush. A fault is not such a change at this source: faults++ (R:593, via R:2481) is always
 * followed by an urgent JOB_FAULTED record (R:2518-2522). A context create is: its CREATE_CONTEXT OK record
 * (R:1046) only marks the journal dirty (R:265-266), and no flush call follows it. */
static void c2b_header_fresh(void)
{
    HANDLE process, device;
    ULONG jf;
    uint32_t since;
    uint64_t t0;
    const struct agxw_g17_ddi_entry *e;

    begin_case("c2b_header_fresh");
    process = create_process(FALSE);
    device = create_device(process);
    qai_storm(22u * 5u);
    since = journal_total();
    (void)create_context(device);
    jf = reg_flushes(QAI_JOURNAL);
    t0 = kx_clock_now();
    while (kx_clock_now() - t0 <= QAI_SECOND)
        qai_storm(2u);
    e = journal_find(AGXW_G17_DDI_CREATE_CONTEXT, AGXW_G17_REASON_OK, since);
    check(e != NULL, "within one second of model time the persisted journal holds the context create");
    check(reg_flushes(QAI_JOURNAL) == jf, "with no ZwFlushKey (a plain, once-a-second journal write)");
    end_case("a dirty-only change during the storm", "U2b case 6b");
}

/* ---- U2c (design A2): the latch, and failing queries bounded ------------------------------------------- */

/* The persisted probe record's qai_types_requested. */
static int probe_bits(uint32_t *bits)
{
    struct kx_value *x = kx_find_value(QAI_PROBE);
    if (x == NULL || x->size != sizeof(struct agxw_probe_result))
        return 0;
    *bits = ((const struct agxw_probe_result *)x->data)->qai_types_requested;
    return 1;
}

/* Bit 0 (UMDRIVERPRIVATE, the hard-stop sign) reaches the registry by itself, at the same model time, when a
 * user-mode driver's first query succeeds; the latch writes once per new bit. */
static void c2c_latch(void)
{
    static struct agxw_paging_diagnostics diag;
    ULONG pw;
    uint32_t bits = 0;
    uint64_t t0;
    NTSTATUS s;

    begin_case("c2c_latch");
    check((adapter->Probe.qai_types_requested & (1u << AGXW_PROBE_QAI_UMDRIVERPRIVATE)) == 0u,
          "bit 0 not yet requested");
    pw = reg_writes(QAI_PROBE);
    t0 = kx_clock_now();
    s = qai(DXGKQAITYPE_UMDRIVERPRIVATE, &diag, sizeof(diag));
    check(s == STATUS_SUCCESS, "UMDRIVERPRIVATE (paging diagnostics size) answers STATUS_SUCCESS");
    check(reg_writes(QAI_PROBE) == pw + 1u && kx_clock_now() - t0 < QAI_SECOND / 100u,
          "the first UMDRIVERPRIVATE query writes the probe record at once (one write, the same model time)");
    check(probe_bits(&bits) && (bits & (1u << AGXW_PROBE_QAI_UMDRIVERPRIVATE)) != 0u,
          "the persisted AgxwCapsProbeResult carries bit 0 of qai_types_requested");
    pw = reg_writes(QAI_PROBE);
    (void)qai(DXGKQAITYPE_UMDRIVERPRIVATE, &diag, sizeof(diag));
    (void)qai(QAI_NODEPERF, qai_buf, 44u);
    check(reg_writes(QAI_PROBE) == pw, "no new bit, no latch write (two successful repeats at OFF write nothing)");
    end_case("after the storm: the first UMDRIVERPRIVATE query", "U2c case 7");
}

/* A failing query repeated 100 times over 10 s writes the probe record at most once a second. */
static void c2c_failure_bound(void)
{
    ULONG pw;
    NTSTATUS s = STATUS_SUCCESS;

    begin_case("c2c_failure_bound");
    pw = reg_writes(QAI_PROBE);
    for (ULONG i = 0; i < 100u; i++) {
        s = qai(QAI_ADAPTERPERF, qai_buf, 52u);
        kx_clock_advance(QAI_SECOND / 10u);
    }
    check(s == STATUS_BUFFER_TOO_SMALL, "type 25 at 52 bytes: STATUS_BUFFER_TOO_SMALL");
    note_hex("c2c_failure_bound probe writes", reg_writes(QAI_PROBE) - pw);
    check(reg_writes(QAI_PROBE) - pw <= 11u, "100 failing queries over 10 s write the probe record <= 11 times");
    end_case("type 25 at 52 bytes, 100 times over 10 s", "U2c case 8");
}

/* The latch at every diagnostics level: one write each, carrying the new bit. */
static void c2c_level(LONG level, UINT type, void *buf, UINT size, uint32_t bit, const char *once,
                      const char *carries)
{
    ULONG pw;
    uint32_t bits = 0;

    adapter->TunableDiagnosticsLevel = level;
    check((adapter->Probe.qai_types_requested & (1u << bit)) == 0u, "the level's type not yet requested");
    pw = reg_writes(QAI_PROBE);
    (void)qai(type, buf, size);
    check(reg_writes(QAI_PROBE) == pw + 1u, once);
    check(probe_bits(&bits) && (bits & (1u << bit)) != 0u, carries);
    adapter->TunableDiagnosticsLevel = (LONG)AGXW_DIAG_LEVEL_OFF;
}

static void c2c_levels(void)
{
    static DXGK_64_BIT_ONLY_CAPS caps64;
    static DXGK_DISPLAY_DRIVERCAPS_EXTENSION capsx;

    begin_case("c2c_levels");
    c2c_level((LONG)AGXW_DIAG_LEVEL_OFF, DXGKQAITYPE_64BITONLYCAPS, &caps64, sizeof(caps64),
              AGXW_PROBE_QAI_64BITONLYCAPS,
              "at OFF the first query of a new type writes the probe record once (the latch)",
              "at OFF the persisted record carries the new bit");
    c2c_level((LONG)AGXW_DIAG_LEVEL_COUNTERS, DXGKQAITYPE_DISPLAY_DRIVERCAPS_EXTENSION, &capsx, sizeof(capsx),
              AGXW_PROBE_QAI_DISPLAY_DRIVERCAPS_EXTENSION,
              "at COUNTERS the first query of a new type writes the probe record once (the latch)",
              "at COUNTERS the persisted record carries the new bit");
    /* An unknown type answers STATUS_NOT_SUPPORTED and sets the OTHER bit. */
    c2c_level((LONG)AGXW_DIAG_LEVEL_FULL, 999u, qai_buf, sizeof(qai_buf), AGXW_PROBE_QAI_OTHER,
              "at FULL the first query of a new type writes the probe record once (the latch)",
              "at FULL the persisted record carries the new bit");
    end_case("the latch at OFF, COUNTERS and FULL", "U2c case 9 (its FULL arm a pin)");
}

/* ---- U2a (design A3): answer the 53-byte ADAPTERPERFDATA query ------------------------------------------ */

/* Type 25 into a buffer of `size` bytes followed by a canary; the bytes past it must stay 0xCC. */
static NTSTATUS c2a_query(UCHAR *buf, UINT size)
{
    RtlFillMemory(buf, 64u, 0xCC);
    return qai(QAI_ADAPTERPERF, buf, size);
}

static int bytes_are(const UCHAR *p, UINT from, UINT to, UCHAR v)
{
    for (UINT i = from; i < to; i++)
        if (p[i] != v)
            return 0;
    return 1;
}

static void c2a_cases(void)
{
    static UCHAR buf[64];
    NTSTATUS s;

    begin_case("c2a_53_bytes");
    s = c2a_query(buf, 53u);
    check(s == STATUS_SUCCESS, "type 25 at 53 bytes: STATUS_SUCCESS");
    check(buf[52] == 1u, "byte 52 (PowerStateOverride) == 1");
    check(bytes_are(buf, 0u, 52u, 0u), "bytes 0-51 == 0");
    check(bytes_are(buf, 53u, 64u, 0xCC), "the canary past 53 bytes intact");
    end_case("type 25 at dxgkrnl's 53 bytes (boot 162)", "U2a case 1");

    begin_case("c2a_52_bytes");
    s = c2a_query(buf, 52u);
    check(s == STATUS_BUFFER_TOO_SMALL, "type 25 at 52 bytes: STATUS_BUFFER_TOO_SMALL");
    check(bytes_are(buf, 0u, 64u, 0xCC), "nothing written");
    end_case("type 25 at 52 bytes, one short of PowerStateOverride", "U2a case 2 (pin)");

    begin_case("c2a_56_bytes");
    s = c2a_query(buf, 56u);
    check(s == STATUS_SUCCESS, "type 25 at 56 bytes: STATUS_SUCCESS");
    check(bytes_are(buf, 0u, 52u, 0u) && buf[52] == 1u && bytes_are(buf, 53u, 56u, 0u),
          "all zero except byte 52 == 1");
    check(bytes_are(buf, 56u, 64u, 0xCC), "the canary past 56 bytes intact");
    end_case("type 25 at the wire struct's 56 bytes", "U2a case 3 (pin)");
}

static void qai_cases(void)
{
    qai_harness_reach();
    c2b_storm();
    c2b_new_pair();
    c2b_refusal_still_urgent();
    c2b_header_fresh();
    c2c_latch();
    c2c_failure_bound();
    c2c_levels();
    /* Last: their type-25 pairs must not precede the storm's. */
    c2a_cases();
}

#if defined(REPLAY_TRAP_SELFTEST)
/* run.py's trap self-tests: reach one trap before any case. The run must end there as FAIL; the line below is
 * printed only if the trap returned, which run.py treats as a failure of the harness. */
static void replay_trap_selftest(void)
{
#if REPLAY_TRAP_SELFTEST == 1
    (VOID)ZwDeleteValueKey(NULL, NULL);   /* a kernel import trap (kstubs.c) */
#elif REPLAY_TRAP_SELFTEST == 2
    (VOID)AgxwKmdWaitRecord(NULL);        /* a driver stand-in trap (replay.c) */
#endif
    kx_say("RESULT PASS trap returned\n");
}
#endif

static void run_cases(void)
{
    ULONG first_start;
#if defined(REPLAY_TRAP_SELFTEST)
    replay_trap_selftest();
#endif
    /* First: before any case leaves a shadow live (SHADOW_PRESENT would
     * refuse every submit ahead of the routing under test). */
    compute_routing();
    /* 0.20.3.0: the QueryAdapterInfo cases next, so the later cases' journal entries are the ring's newest (the
     * decoder check reads the final ring). */
    qai_cases();
    single_page_rows();
    coverage_maps();
    drop_cases();
    first_start = 0; /* the first drop: drop_sp_nonrepeating, StartIndex 0, detail 22 */
    drop_driver_range_skip();
    drop_record_first_kept(first_start, 22);
    drop_storm();
    clean_and_telemetry();
    kept_failures();
    decoder_lines();
    no_kernel_pointer_persisted();
}
