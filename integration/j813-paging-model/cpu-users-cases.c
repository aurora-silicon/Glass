/* SPDX-License-Identifier: MIT
 *
 * Part 3, step 4 (detail 217's condition b): every kernel CPU user the unmap
 * can see (the writers of PrimaryCpuWriteActive, which
 * AgxwStandardBackingCpuUserLocked reads: AgxwStandardCddLocked, and
 * AgxwPrimaryCpuBeginLocked to AgxwPrimaryCpuEndLocked) leaves on the
 * revoked mark: it starts nothing on a revoked backing, and one the mark meets
 * between rows writes no further row and clears its flag. The REAL code of
 * km/AppleAgxWddmMemory.c, copied by run.py. Same output format as the paging
 * cases ("PASS|FAIL C <case>: ...", "CPU-USERS END" last).
 */
static AGXW_ADAPTER UA;
static AGXW_ALLOCATION P, S, N;
static AGXW_ALLOCATION_FALLBACK_RECORD records[4];
static uint8_t backing[4][16384];
static uint64_t backing_pa[4];
static unsigned ufails;
static const char *ucase;

#define UCHECK(cond, ...) do {                                                  \
        printf("%s C %s: ", (cond) ? "PASS" : "FAIL", ucase);                   \
        printf(__VA_ARGS__);                                                    \
        printf("\n");                                                           \
        if (!(cond)) ufails++;                                                  \
    } while (0)

/* A standard primary P (64 x 64 BGRA, four 16 KiB fallback pages), its
 * standard shadow S, and an ordinary allocation N. */
static void ubegin(const char *name)
{
    ucase = name;
    memset(&um, 0, sizeof(um));
    memset(&UA, 0, sizeof(UA));
    memset(&P, 0, sizeof(P));
    memset(&S, 0, sizeof(S));
    memset(&N, 0, sizeof(N));
    memset(records, 0, sizeof(records));
    memset(backing, 0x5a, sizeof(backing));
    UA.G17PrimaryWriteContract = TRUE;
    P.Magic = S.Magic = N.Magic = AGXW_ALLOCATION_MAGIC;
    P.Adapter = S.Adapter = N.Adapter = &UA;
    P.Plan.flags = AGXW_ALLOC_PRIMARY | AGXW_ALLOC_SHAREABLE;
    P.Plan.primary = P.Plan.shareable = P.Plan.cpu_visible = 1u;
    P.Width = S.Width = 64u;
    P.Height = S.Height = 64u;
    P.Format = S.Format = D3DDDIFMT_A8R8G8B8;
    P.ShadowPageCount = 4u;
    P.Plan.allocation_size = 4u * 16384u;
    P.FallbackRecords = records;
    for (unsigned i = 0; i < 4u; i++) {
        backing_pa[i] = UINT64_C(0x80000000) + (uint64_t)i * 16384u;
        records[i].State = 2u;
        records[i].Allocation = &P;
        records[i].PageIndex = i;
        records[i].Page.bound = 1u;
        records[i].Backing.CpuAddress = backing[i];
        records[i].Backing.PhysicalPages = &backing_pa[i];
        records[i].Backing.Mdl = (PMDL)&records[i];
        records[i].Backing.PageCount = 1u;
        records[i].Backing.Size = 16384u;
        records[i].Backing.CacheType = MmNonCached;
        records[i].Lookup.Allocation = &P;
        records[i].Lookup.PageIndex = i;
        records[i].Lookup.Record = &records[i];
        records[i].Lookup.Generation = 1u;
        records[i].Lookup.PhysicalAddress = backing_pa[i];
    }
    S.Plan.flags = AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_WRITEBACK;
    S.Plan.cpu_visible = 1u;
    S.Plan.allocation_size = P.Plan.allocation_size;
    N.Plan.allocation_size = 16384u;
}

static int backing_untouched(void)
{
    for (unsigned i = 0; i < 4u; i++)
        for (unsigned b = 0; b < 16384u; b++)
            if (backing[i][b] != 0x5a) return 0;
    return 1;
}

static void u_cdd_present(void)
{
    AGXW_DISPLAY_ALLOCATION_VIEW view;
    const RECT full = {0, 0, 64, 64};
    const RECT part = {0, 0, 32, 8};          /* 8 rows of half the width: the row path */
    NTSTATUS s;

    ubegin("c11_cdd_present_leaves_on_mark");
    P.BackingRevoked = 1;                     /* an unmap of P's pages revoked its CPU users */
    memset(&view, 0, sizeof(view));
    s = AgxwStandardCddLocked(&UA, &S, &P, &full, 1u, &full, &full, 0u, FALSE, &view);
    UCHECK(s == STATUS_CANCELLED && um.rows == 0u && !P.PrimaryCpuWriteActive &&
           !AgxwStandardBackingCpuUserLocked(&UA, (HANDLE)&P),
           "a CDD present onto a revoked primary starts nothing: no row written, no CPU user for the unmap to see "
           "(0x%08x, rows %u, active %u)", s, um.rows, P.PrimaryCpuWriteActive);
    P.BackingRevoked = 0;
    um.revoke_after = 1u;                     /* the mark set after the first row */
    um.revoke_target = &P;
    memset(&view, 0, sizeof(view));
    s = AgxwStandardCddLocked(&UA, &S, &P, &part, 1u, &part, &part, 0u, FALSE, &view);
    UCHECK(s == STATUS_CANCELLED && um.rows == 1u && !P.PrimaryCpuWriteActive && P.PrimaryCpuWriteFailed &&
           um.references == 0u,
           "a CDD present the mark meets between rows writes no further row, clears its flag and takes no display "
           "reference (0x%08x, rows %u, active %u, failed %u)", s, um.rows, P.PrimaryCpuWriteActive,
           P.PrimaryCpuWriteFailed);
}

static void u_primary_cpu_write(void)
{
    uint64_t failure_va = 0;
    NTSTATUS s;

    ubegin("c11b_primary_cpu_write_leaves_on_mark");
    P.BackingRevoked = 1;
    s = AgxwPrimaryCpuBeginLocked(&UA, &P);
    UCHECK(!NT_SUCCESS(s) && !P.PrimaryCpuWriteActive && !AgxwStandardBackingCpuUserLocked(&UA, (HANDLE)&P),
           "a primary CPU write onto a revoked primary does not begin (0x%08x, active %u)", s,
           P.PrimaryCpuWriteActive);
    P.BackingRevoked = 0;
    s = AgxwPrimaryCpuBeginLocked(&UA, &P);
    {
        BOOLEAN began = NT_SUCCESS(s) && P.PrimaryCpuWriteActive;
        AgxwStandardBackingRevokeCpuUsersLocked(&UA, (HANDLE)&P);   /* the unmap's revoke between rows */
        s = AgxwPrimaryCpuRowLocked(&P, 0u, 64u * 4u, TRUE, 0xffffffffu, NULL, 0u, &failure_va);
        AgxwPrimaryCpuEndLocked(&P, s);
        UCHECK(began && s == STATUS_CANCELLED && backing_untouched() && !P.PrimaryCpuWriteActive &&
               P.PrimaryCpuWriteFailed && !AgxwStandardBackingCpuUserLocked(&UA, (HANDLE)&P),
               "a primary CPU write the mark meets writes no byte of its row, ends, and leaves no CPU user "
               "(began %u, 0x%08x, untouched %d, active %u)", began, s, backing_untouched(), P.PrimaryCpuWriteActive);
    }
}

static void u_mark(void)
{
    ubegin("c11c_revoked_mark_on_every_allocation");
    AgxwStandardBackingRevokeCpuUsersLocked(&UA, (HANDLE)&N);
    {
        BOOLEAN set = AgxwAllocationBackingRevokedLocked(&UA, (HANDLE)&N);
        AgxwStandardBackingClearRevokedLocked(&UA, (HANDLE)&N);
        UCHECK(set && !AgxwAllocationBackingRevokedLocked(&UA, (HANDLE)&N),
               "the revoked mark is kept on an ordinary allocation too (the aperture VIRTUAL_TRANSFER and "
               "VIRTUAL_FILL look at it), and cleared by its next map (set %u)", set);
    }
}


static void u_old_binding(void)
{
    AGXW_LEAF_TRANSACTION_PAGE plan, other;
    NTSTATUS busy, dead, dead_other;
    LONG detail;

    ubegin("c11d_old_binding_writer_dead_adapter");
    memset(&plan, 0, sizeof(plan));
    N.ShadowPageCount = 1u;
    plan.Allocation = &N;
    plan.PageIndex = 0u;
    plan.WasBound = TRUE;
    plan.OldRecord = &records[0];
    records[0].Allocation = &N;
    records[0].PageIndex = 0u;
    records[0].Alias.Mdl = (PMDL)&records[0];
    um_shadow_owner = &N;
    um_shadow_page = 0u;
    N.SubmissionReferenceCount = 1;           /* GPU work references the allocation */
    busy = AgxwLeafTransactionValidateOldBindingLocked(&UA, &plan);
    detail = UA.PagingFailureDetail;
    UA.G17GpuOff = 1;                          /* the GPU off confirmed: the adapter dead until reboot */
    UA.PagingFailureDetail = 0;
    dead = AgxwLeafTransactionValidateOldBindingLocked(&UA, &plan);
    other = plan;
    other.Allocation = &S;                     /* another process's allocation, its work in flight too */
    other.OldRecord = &records[1];
    records[1].Allocation = &S;
    records[1].PageIndex = 0u;
    records[1].Alias.Mdl = (PMDL)&records[1];
    S.SubmissionReferenceCount = 1;
    S.ShadowPageCount = 1u;
    um_shadow_owner = &S;
    dead_other = AgxwLeafTransactionValidateOldBindingLocked(&UA, &other);
    UA.G17GpuOff = 0;
    UCHECK(busy == STATUS_DEVICE_BUSY && detail == 185 && dead == STATUS_SUCCESS && dead_other == STATUS_SUCCESS,
           "the old binding's writer check refuses while GPU work references the allocation (185); once the "
           "adapter is dead no GPU work can exist, and it passes for every allocation, with no waiver (0x%08x "
           "detail %ld, dead 0x%08x, another 0x%08x)", busy, (long)detail, dead, dead_other);
}

/* The forced allocation N with one bound shadow page in flight (its record
 * r0, the reference held by a submission), and another allocation S with
 * its own in flight. */
static void u_bound(AGXW_ALLOCATION *a, unsigned r, AGXW_SUBMISSION_SHADOW_REFERENCE *ref)
{
    PAGXW_ALLOCATION_FALLBACK_RECORD rec = &records[r];

    a->ShadowPageCount = 1u;
    a->FallbackRecords = rec;
    a->SubmissionReferenceCount = 1;
    rec->State = 2u;
    rec->BackingOwnership = AGXW_SHADOW_BACKING_LIVE;
    rec->Allocation = a;
    rec->PageIndex = 0u;
    rec->Lookup.Allocation = a;
    rec->Lookup.PageIndex = 0u;
    rec->Lookup.Generation = 7u;
    rec->Page.source_count = NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
    rec->Page.gpu_dirty = 1u;
    for (unsigned i = 0; i < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; i++) rec->Page.source_pa[i] = UINT64_C(0x90000000) + r * 0x10000u + i * 4096u;
    rec->Alias.Mdl = (PMDL)rec;
    memset(ref, 0, sizeof(*ref));
    ref->Allocation = a;
    ref->PageIndex = 0u;
    ref->PhysicalAddress = rec->Backing.PhysicalPages[0];
    ref->Generation = 7u;
    ref->GpuWriteOwned = 1u;
    memcpy(ref->SourcePa, rec->Page.source_pa, sizeof(ref->SourcePa));
}

/* C64: N's work was in flight when the adapter died; the UPDATE that the
 * GPU off let through released N's old record at once. */
static void u_completion_after_off(void)
{
    AGXW_SUBMISSION_SHADOW_REFERENCE rn;
    NTSTATUS fn;
    unsigned writes, releases;

    ubegin("c11e_completion_after_off_writes_nothing");
    UA.AllocationFallbackRecords = NULL;
    u_bound(&N, 0, &rn);
    UA.G17GpuOff = 1;
    AgxwMemoryFallbackReleaseCommittedLocked(&UA, &records[0]);
    writes = um_alias_writes;
    releases = um_alias_releases;
    fn = AgxwFinalizeAllocationShadowReferenceLocked(&UA, &rn, TRUE, TRUE);
    UCHECK(fn == STATUS_SUCCESS && um_alias_writes == writes && um_alias_releases == releases &&
               rn.Finalized == 1u && N.SubmissionReferenceCount == 0,
           "a completion for work in flight when the adapter died writes nothing back and touches no record, "
           "alias or backing (the old one already released); it finalizes and drops the count (0x%08x, writes %u, "
           "releases %u, count %ld)", fn, um_alias_writes - writes, um_alias_releases - releases,
           (long)N.SubmissionReferenceCount);
    UA.G17GpuOff = 0;
}

/* C65: a second process's allocation S, its own work in flight when the
 * adapter died, and N's: both completions after the off. */
static void u_second_process_after_off(void)
{
    AGXW_SUBMISSION_SHADOW_REFERENCE rn, rs;
    NTSTATUS fn, fs;
    unsigned writes;

    ubegin("c11f_second_process_in_flight_when_dead");
    UA.AllocationFallbackRecords = NULL;
    u_bound(&N, 0, &rn);
    u_bound(&S, 1, &rs);
    S.Plan = N.Plan;
    UA.G17GpuOff = 1;
    writes = um_alias_writes;
    fs = AgxwFinalizeAllocationShadowReferenceLocked(&UA, &rs, TRUE, TRUE);
    fn = AgxwFinalizeAllocationShadowReferenceLocked(&UA, &rn, TRUE, TRUE);
    UCHECK(fs == STATUS_SUCCESS && fn == STATUS_SUCCESS && um_alias_writes == writes && rs.Finalized == 1u &&
               rn.Finalized == 1u && S.SubmissionReferenceCount == 0 && N.SubmissionReferenceCount == 0 &&
               records[1].State == 2u && records[0].State == 2u,
           "another process's work in flight when the adapter died writes nothing either: every completion after "
           "the off finalizes and drops its count, and its record is left as it was for its owner's release "
           "(0x%08x 0x%08x, writes %u, counts %ld %ld)", fs, fn, um_alias_writes - writes,
           (long)S.SubmissionReferenceCount, (long)N.SubmissionReferenceCount);
    UA.G17GpuOff = 0;
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    u_cdd_present();
    u_primary_cpu_write();
    u_mark();
    u_old_binding();
    u_completion_after_off();
    u_second_process_after_off();
    printf("CPU-USERS END failures=%u\n", ufails);
    return 0;
}
