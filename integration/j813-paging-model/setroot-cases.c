/* SPDX-License-Identifier: MIT
 *
 * The seventh program (setroot): REFUSALS-FATAL bug 4, boot 178. A failure
 * about one process's root costs that process its device, never the adapter
 * (FAILURE-MODES-178-setroot.md, written before these cases).
 *
 * SetRootPageTable runs through the real code of km/AppleAgxWddmProcess.c and
 * the paging code it calls (the paging program's out/gen-paging.c, built here
 * as out/gen-setroot.c), down to the real G17 backend of
 * km/AppleAgxWddmUnifiedRender.c: AgxwG17rState, AgxwG17RenderSetRootLocked,
 * AgxwG17RenderBindsDroppedLocked (the submit's per-process refusal) and,
 * once the tree has it, AgxwG17RenderNoteSetRootLocked, copied by name into
 * out/gen-g17render.c. model.c's stand-ins of those functions are renamed
 * away for this program only.
 *
 * Stand-ins here, carrying only what the copied functions read, by their
 * names: the G17 render state and its VM records, the journal record (every
 * line kept), the context record, and the boot session's TTBAT with
 * core/agxw_agx3_boot.c's answers: a first publication refuses a non-empty
 * slot with ERR_BUSY, an unusable session (not running, or faulted) answers
 * ERR_ARGUMENT.
 *
 * Two processes take part: B (proc, VM 1, TTBAT slot 6), whose SetRoot is
 * the subject, and A (procA, VM 2, TTBAT slot 7), whose root is published
 * first and must come out of every case untouched.
 *
 * Output: "PASS|FAIL S <case>: <what>" lines, "SETROOT END" last.
 */

#include <wchar.h>

/* Bug 4's codes (km/AppleAgxWddm.h). Against a tree from before the fix
 * (run.py --tree), the values the fix gives them, and the cases FAIL. */
#ifndef AGXW_SET_ROOT_MARK_ENTRY_COUNT
#define AGXW_SET_ROOT_MARK_ENTRY_COUNT 40u
#define AGXW_SET_ROOT_MARK_NOT_READY 41u
#define AGXW_SET_ROOT_MARK_PUBLISH_FAILED 42u
#define AGXW_SET_ROOT_DESIRED_EMPTY_BOUND 43u
#endif
#ifndef AGXW_SET_ROOT_ENTRY_COUNT_HONOURED
#define AGXW_SET_ROOT_ENTRY_COUNT_HONOURED 44u
#endif
#ifndef AGXW_G17_SET_ROOT_NOT_READY
#define AGXW_G17_SET_ROOT_NOT_READY STATUS_DEVICE_NOT_READY
#endif
#ifndef AGXW_G17_SET_ROOT_SLOT_TAKEN
#define AGXW_G17_SET_ROOT_SLOT_TAKEN STATUS_CONFLICTING_ADDRESSES
#endif
/* Rule V: the start's refusal of AgxwReserveVa=0 on the unified adapter. */
#ifndef STATUS_INVALID_PARAMETER_MIX
#define STATUS_INVALID_PARAMETER_MIX ((NTSTATUS)0xC0000030L)
#endif
#ifndef AGXW_G17_RESERVE_VA_OFF_REFUSED
#define AGXW_G17_RESERVE_VA_OFF_REFUSED STATUS_INVALID_PARAMETER_MIX
#endif

/* ---- stand-ins for what the copied G17Render.c functions read ---------- */

typedef struct _AGXW_CONTEXT {
    PAGXW_DEVICE Device;
    ULONG ContextId;
} AGXW_CONTEXT, *PAGXW_CONTEXT;

typedef struct _AGXW_G17R_VM {
    uint32_t Context;   /* TTBAT slot 5..62, 0 = none */
    BOOLEAN Assigned, Published, Stale, HandOff, Inflight, PoolsAliased;
    HANDLE Process;
    uint64_t EmptyRoot;
    PUCHAR EmptyRootCpu;
    uint64_t Root;
    uint64_t Ttb[2];
    void *Job;
    void *Mapper;
    uint32_t ObjectCount;
    uint64_t LastTlbFlushSeq;
    uint64_t DirectRangeUatGen;
    ULONG AliasInflightCount;
    BOOLEAN ObjectsVerified;
    uint32_t VerifiedObjectCount;
} AGXW_G17R_VM;

typedef struct _AGXW_G17R_STATE {
    ULONG Magic;
    PAGXW_ADAPTER Adapter;
    BOOLEAN RequireReservation;   /* the job open's reservation check */
    struct agxw_g17_boot *Boot;
    uint32_t SharedContext;
    ULONG ActiveSlot, SharedJobOwner;
    uint64_t ActiveRoot;
    uint64_t PteChangeSeqGen;
    AGXW_G17R_VM Vm[AGXW_VM_CONTEXT_COUNT];
    volatile LONG Lost;
    volatile LONG JournalDirty, JournalUrgent;
    /* Bug 4's counts, by the names the fix gives them in G17Render.c. */
    volatile LONG SetRootDesiredEmptyBinds, SetRootEntryCountMarks, SetRootNotReadyMarks,
        SetRootPublishFailedMarks;
    /* The honoured shrink (the coordinator's ruling on open point 3). */
    volatile LONG SetRootEntryCountHonoured, SetRootEntriesValidWhenForced;
} AGXW_G17R_STATE;

static AGXW_G17R_STATE sr_st;
static struct agxw_g17_boot sr_boot;
static PVOID sr_slot;
static uint64_t sr_ttbat[64][2];
static uint8_t sr_empty_cpu[2][16384];
#define SR_LINES 256u
static struct {
    USHORT ddi, reason;
    LONG status;
    ULONG where;
    ULONGLONG detail;
} sr_journal[SR_LINES];
static unsigned sr_lines;

PVOID *AgxwG17SessionRenderSlot(PAGXW_ADAPTER Adapter)
{
    (void)Adapter;
    return &sr_slot;
}

static VOID AgxwG17rRecord(AGXW_G17R_STATE *St, USHORT Ddi, USHORT Reason, LONG Status, ULONG Where,
                           ULONGLONG Detail)
{
    if (sr_lines < SR_LINES) {
        sr_journal[sr_lines].ddi = Ddi;
        sr_journal[sr_lines].reason = Reason;
        sr_journal[sr_lines].status = Status;
        sr_journal[sr_lines].where = Where;
        sr_journal[sr_lines].detail = Detail;
    }
    sr_lines++;
    (VOID)InterlockedExchange(&St->JournalDirty, 1);
    if (Reason != AGXW_G17_REASON_OK)
        (VOID)InterlockedExchange(&St->JournalUrgent, 1);
}

static VOID AgxwG17rFreeVmMapperLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm)
{ (void)St; if (Vm != NULL) Vm->Mapper = NULL; }
static VOID AgxwG17rClearDriverPdeSnapLocked(AGXW_G17R_VM *Vm) { (void)Vm; }
static BOOLEAN AgxwG17rPowerLostLocked(AGXW_G17R_STATE *St) { (void)St; return FALSE; }

static int sr_usable(const struct agxw_g17_boot *b) { return b != NULL && b->running && !b->faulted; }
static int sr_tagged(uint32_t ctx, uint64_t ttb0, uint64_t ttb1)
{
    return (ttb0 & ttb1 & 1u) != 0u && (ttb0 >> 48) == ctx && (ttb1 >> 48) == ctx;
}
int agxw_g17_boot_publish_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0, uint64_t ttb1)
{
    if (!sr_usable(b) || ctx < 5u || ctx >= 63u || !sr_tagged(ctx, ttb0, ttb1))
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    if (sr_ttbat[ctx][0] != 0u || sr_ttbat[ctx][1] != 0u)
        return AGXW_G17_BOOT_ERR_BUSY;
    sr_ttbat[ctx][0] = ttb0;
    sr_ttbat[ctx][1] = ttb1;
    return 0;
}
int agxw_g17_boot_replace_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0, uint64_t ttb1)
{
    if (!sr_usable(b) || ctx < 5u || ctx >= 63u || (!(ttb0 == 0u && ttb1 == 0u) && !sr_tagged(ctx, ttb0, ttb1)))
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    sr_ttbat[ctx][0] = ttb0;
    sr_ttbat[ctx][1] = ttb1;
    return 0;
}
int agxw_g17_boot_read_context(const struct agxw_g17_boot *b, uint32_t ctx, uint64_t out[2])
{
    (void)b;
    if (ctx >= 64u)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    out[0] = sr_ttbat[ctx][0];
    out[1] = sr_ttbat[ctx][1];
    return 0;
}
uint64_t agxw_g17_ddi_binds_dropped_detail(uint64_t va, uint32_t detail, uint32_t operation, uint32_t flags,
                                           uint32_t level)
{
    return (va & UINT64_C(0x3ffffffffff)) | (model_saturate(detail, 8) << 42) |
           (model_saturate(operation, 6) << 50) | ((uint64_t)(flags & 0xfu) << 56) |
           (model_saturate(level, 2) << 60);
}

/* Rule V's stand-ins: the driver key's DWORD reader (AppleAgxWddm.h; a value
 * present or absent; an absent read still writes 0 into its output, so only
 * its answer says absent) and the unified-owner predicate (the header's
 * AgxwIsUnifiedOwner: FULL start mode, the J813 inventory admitted, the
 * J813 profile; true by then on the unified start, AppleAgxWddm.c). */
typedef struct _DEVICE_OBJECT DEVICE_OBJECT;
typedef const wchar_t *PCWSTR;
static struct {
    BOOLEAN present;
    ULONG value;
    unsigned reads, reserve_va_reads;
    BOOLEAN unified;
} sr_reg;
BOOLEAN AgxwReadDriverKeyDword(DEVICE_OBJECT *PhysicalDeviceObject, PCWSTR Name, ULONG *Value)
{
    (void)PhysicalDeviceObject;
    sr_reg.reads++;
    if (wcscmp(Name, L"AgxwReserveVa") != 0) {
        *Value = 0u;
        return FALSE;
    }
    sr_reg.reserve_va_reads++;
    *Value = sr_reg.present ? sr_reg.value : 0u;
    return sr_reg.present;
}
static BOOLEAN AgxwIsUnifiedOwner(const AGXW_ADAPTER *Adapter)
{
    (void)Adapter;
    return sr_reg.unified;
}

#include "gen-g17render.c"

/* The paging program's cases, for their world and helpers; their main is
 * the paging program's and is not run here. */
#define main setroot_paging_cases_main
#include "cases.c"
#undef main

/* ---- the world: B (proc, VM 1) and A (procA, VM 2) --------------------- */

#define SR_CTX_B 6u
#define SR_CTX_A 7u
#define SR_EMPTY_B UINT64_C(0x61000000)
#define SR_EMPTY_A UINT64_C(0x61004000)
#define SR_OURS agxw_page_table_entry_count(2u)
#define SR_TTB(root, ctx) ((uint64_t)(root) | 1u | ((uint64_t)(ctx) << 48))
#define SR_ROOT_OF(ttb) ((ttb) & ((UINT64_C(1) << 48) - 2u))

static AGXW_DEVICE devA;
static AGXW_CONTEXT ctxB, ctxA;

/* B's desired root is `desired` (0: before its first level-2 publish, when
 * RootEntries is 0 as well). Both VMs are assigned a TTBAT slot and an empty
 * root; the session runs; TTBAT is empty. */
static void sr_world(uint64_t desired)
{
    set_root_world(desired);
    proc.RootEntries = desired != 0u ? SR_OURS : 0u;
    two_processes();
    A.VmTable.slots[1].state = AGXW_VM_SLOT_LIVE;
    A.VmTable.slots[1].vm_id = 2u;
    A.VmTable.slots[1].description.process_cookie = (uint64_t)(uintptr_t)&procA;
    A.VmTable.live_count = 2u;
    dev.KmdProcess = &proc;
    dev.VmId = 1u;
    memset(&devA, 0, sizeof(devA));
    devA.Magic = AGXW_DEVICE_MAGIC;
    devA.Adapter = &A;
    devA.KmdProcess = &procA;
    devA.VmId = 2u;
    ctxB.Device = &dev;
    ctxB.ContextId = 1u;
    ctxA.Device = &devA;
    ctxA.ContextId = 2u;
    memset(&sr_st, 0, sizeof(sr_st));
    memset(&sr_boot, 0, sizeof(sr_boot));
    memset(sr_ttbat, 0, sizeof(sr_ttbat));
    memset(sr_empty_cpu, 0, sizeof(sr_empty_cpu));
    memset(sr_journal, 0, sizeof(sr_journal));
    sr_lines = 0u;
    sr_st.Magic = AGXW_G17R_MAGIC;
    sr_st.Boot = &sr_boot;
    sr_boot.running = 1u;
    sr_slot = &sr_st;
    sr_st.Vm[1].Assigned = TRUE;
    sr_st.Vm[1].Context = SR_CTX_B;
    sr_st.Vm[1].EmptyRoot = SR_EMPTY_B;
    sr_st.Vm[1].EmptyRootCpu = sr_empty_cpu[0];
    sr_st.Vm[1].Process = &proc;
    sr_st.Vm[2].Assigned = TRUE;
    sr_st.Vm[2].Context = SR_CTX_A;
    sr_st.Vm[2].EmptyRoot = SR_EMPTY_A;
    sr_st.Vm[2].EmptyRootCpu = sr_empty_cpu[1];
    sr_st.Vm[2].Process = &procA;
}

/* SetRootPageTable for a context of VM `vm` (1: B, 2: A). */
static void sr_set_root(uint32_t vm, UINT segment, UINT64 offset, UINT entries)
{
    DXGKARG_SETROOTPAGETABLE a;

    model.set_root_vm_id = vm;
    model.set_root_device = vm == 2u ? &devA : &dev;
    memset(&a, 0, sizeof(a));
    a.hContext = (HANDLE)(uintptr_t)(0x7000u + vm);
    a.Address.SegmentId = segment;
    a.Address.SegmentOffset = offset;
    a.NumEntries = entries;
    AgxwSetRootPageTable((HANDLE)&A, &a);
    if (model_lock_depth != 0) {
        printf("FAIL %s %s: the device lock is held after SetRootPageTable (%d)\n", rule_now, case_now,
               model_lock_depth);
        fails++;
        model_lock_depth = 0;
    }
}

/* A's root (a twin with entries) published through VM 2; what it was after. */
static struct {
    PAGXW_PAGE_TABLE_SHADOW twin;
    uint64_t hw, ttb[2], first;
    int ok;
} sr_a;

static void sr_publish_a(uint64_t canonical)
{
    memset(&sr_a, 0, sizeof(sr_a));
    sr_a.twin = make_twin(canonical, &procA, 0xab);
    if (sr_a.twin == NULL)
        return;
    sr_a.hw = (uint64_t)sr_a.twin->HardwarePhysicalAddress.QuadPart;
    procA.RootPhysicalAddress = sr_a.hw;
    procA.RootEntries = SR_OURS;
    sr_set_root(2u, 0, canonical, SR_OURS);
    sr_a.ttb[0] = sr_ttbat[SR_CTX_A][0];
    sr_a.ttb[1] = sr_ttbat[SR_CTX_A][1];
    sr_a.first = first_entry(sr_a.twin);
    sr_a.ok = sr_a.ttb[0] == SR_TTB(sr_a.hw, SR_CTX_A) && sr_a.ttb[1] == SR_TTB(SR_EMPTY_A, SR_CTX_A) &&
              A.PagingPoisoned == 0;
}

static NTSTATUS sr_submit(PAGXW_CONTEXT c, uint32_t vm)
{
    return AgxwG17RenderBindsDroppedLocked(&A, c, vm, 1u);
}

/* A after B's SetRoot: its TTBAT slot, its root twin (in use, A's, its
 * entries), its desired root, no mark on it, and its submits not refused. */
static void sr_check_a_untouched(void)
{
    NTSTATUS sa = sr_submit(&ctxA, 2u);
    CHECK(sr_a.ok && sr_ttbat[SR_CTX_A][0] == sr_a.ttb[0] && sr_ttbat[SR_CTX_A][1] == sr_a.ttb[1] &&
          sr_a.twin->InUse && sr_a.twin->OwnerProcess == &procA &&
          (uint64_t)sr_a.twin->HardwarePhysicalAddress.QuadPart == sr_a.hw && first_entry(sr_a.twin) == sr_a.first &&
          procA.RootPhysicalAddress == sr_a.hw && process_marks_of(&procA, NULL) == 0 && sa == STATUS_SUCCESS,
          "A's root and submits are untouched: its TTBAT slot (0x%llx, was 0x%llx), its root twin (in use %u, "
          "A's %d, entry 0x%llx), no mark on A (%ld), A's next submit 0x%08x",
          (unsigned long long)sr_ttbat[SR_CTX_A][0], (unsigned long long)sr_a.ttb[0],
          sr_a.twin ? sr_a.twin->InUse : 0, sr_a.twin && sr_a.twin->OwnerProcess == &procA,
          sr_a.twin ? (unsigned long long)first_entry(sr_a.twin) : 0ull, (long)process_marks_of(&procA, NULL), sa);
}

/* A SET_ROOT PAGING_DROPPED line naming `mark` at the mark's count `count`,
 * with `value` in its VA field. */
static int sr_mark_line(ULONG mark, unsigned count, uint64_t value)
{
    for (unsigned i = 0; i < sr_lines && i < SR_LINES; i++)
        if (sr_journal[i].ddi == AGXW_G17_DDI_SET_ROOT && sr_journal[i].reason == AGXW_G17_REASON_PAGING_DROPPED &&
            (sr_journal[i].where & 0xffu) == AGXW_RULE_B_OPERATION_SET_ROOT &&
            ((sr_journal[i].where >> 14) & 0xffu) == mark && ((sr_journal[i].detail >> 42) & 0x3fffu) == count &&
            (sr_journal[i].detail & UINT64_C(0x3ffffffffff)) == (value & UINT64_C(0x3ffffffffff)))
            return 1;
    return 0;
}

static unsigned sr_mark_lines(void)
{
    unsigned n = 0;
    for (unsigned i = 0; i < sr_lines && i < SR_LINES; i++)
        n += sr_journal[i].ddi == AGXW_G17_DDI_SET_ROOT && sr_journal[i].reason == AGXW_G17_REASON_PAGING_DROPPED;
    return n;
}

/* ---- s1-s4: desired-empty ---------------------------------------------- */

static void s_desired_empty(void)
{
    uint64_t pub, first;
    PAGXW_PAGE_TABLE_SHADOW sh;
    LONG s0, f0, marks, in_use;
    ULONG detail = 0;
    NTSTATUS sb;

    begin("S", "s1_desired_empty_binds_empty_twin");
    sr_world(0u);
    sr_publish_a(UINT64_C(0x3b000000));
    s0 = A.SetRootSuccesses;
    f0 = A.SetRootFailures;
    sr_set_root(1u, 0, UINT64_C(0x36000000), SR_OURS);     /* B's root: a system page, no twin */
    pub = SR_ROOT_OF(sr_ttbat[SR_CTX_B][0]);
    sh = shadow_by_hardware(pub);
    CHECK(sr_a.ok, "setup: A's root is published through VM 2 (TTBAT[%u] 0x%llx)", SR_CTX_A,
          (unsigned long long)sr_a.ttb[0]);
    CHECK(A.PagingPoisoned == 0 && A.SetRootSuccesses == s0 + 1 && A.SetRootFailures == f0 &&
          A.SetRootLastStage == AGXW_SET_ROOT_STAGE_SUCCESS &&
          A.SetRootLastDetail == AGXW_SET_ROOT_DETAIL_SUCCESS_EMPTY_TWIN,
          "a SetRoot before the process's first level-2 publish succeeds and does not poison the adapter "
          "(poisoned %ld, successes %ld -> %ld, failures %ld -> %ld, stage %ld detail %ld)",
          (long)A.PagingPoisoned, (long)s0, (long)A.SetRootSuccesses, (long)f0, (long)A.SetRootFailures,
          (long)A.SetRootLastStage, (long)A.SetRootLastDetail);
    CHECK(sh != NULL && pub != UINT64_C(0x36000000) && reserve_index(pub) >= 0 && reserve_twin_zero(pub) &&
          sh->OwnerProcess == &proc && (!RULE_B_OWNERSHIP || ROOT_OWNER_IS(sh, &proc)) &&
          sh->CanonicalPhysicalAddress == UINT64_C(0x36000000) &&
          sr_ttbat[SR_CTX_B][0] == SR_TTB(pub, SR_CTX_B) && sr_ttbat[SR_CTX_B][1] == SR_TTB(SR_EMPTY_B, SR_CTX_B),
          "what TTBAT[%u] names is a fresh empty twin from the reserve, B's own root, never VidMm's page "
          "(ttb0 0x%llx, reserve %d, zero %d, B's %d)", SR_CTX_B, (unsigned long long)sr_ttbat[SR_CTX_B][0],
          reserve_index(pub), reserve_twin_zero(pub), sh != NULL && sh->OwnerProcess == &proc);
    sb = sr_submit(&ctxB, 1u);
    CHECK(sr_st.SetRootDesiredEmptyBinds == 1 && process_marks(NULL) == 0 && sb == STATUS_SUCCESS &&
          sr_mark_lines() == 0u,
          "the bind is counted (%ld) and B is not marked (%ld): its next submit is not refused (0x%08x)",
          (long)sr_st.SetRootDesiredEmptyBinds, (long)process_marks(NULL), sb);
    sr_check_a_untouched();

    begin("S", "s2_desired_empty_second_set_root");
    sr_world(0u);
    sr_publish_a(UINT64_C(0x3b000000));
    sr_set_root(1u, 0, UINT64_C(0x36000000), SR_OURS);
    first = SR_ROOT_OF(sr_ttbat[SR_CTX_B][0]);
    in_use = A.PageTableTwinReserveInUse;
    sr_set_root(1u, 0, UINT64_C(0x36000000), SR_OURS);     /* another context of B's device */
    CHECK(first != 0u && SR_ROOT_OF(sr_ttbat[SR_CTX_B][0]) == first && A.PageTableTwinReserveInUse == in_use &&
          A.PagingPoisoned == 0 && sr_st.SetRootDesiredEmptyBinds == 2 && process_marks(NULL) == 0,
          "a second SetRoot of the empty root publishes the same twin and takes no other (root 0x%llx, was 0x%llx; "
          "reserve in use %ld, was %ld; binds %ld; poisoned %ld)",
          (unsigned long long)SR_ROOT_OF(sr_ttbat[SR_CTX_B][0]), (unsigned long long)first,
          (long)A.PageTableTwinReserveInUse, (long)in_use, (long)sr_st.SetRootDesiredEmptyBinds,
          (long)A.PagingPoisoned);
    sr_check_a_untouched();

    /* Rule B's answer for a root page that is another process's root (cases.c
     * o1): the caller's own fresh empty twin, never the other's. */
    begin("S", "s3_desired_empty_other_process_root");
    sr_world(0u);
    sr_publish_a(UINT64_C(0x3b000000));
    sr_set_root(1u, 0, UINT64_C(0x3b000000), SR_OURS);     /* B names A's root page */
    pub = SR_ROOT_OF(sr_ttbat[SR_CTX_B][0]);
    sh = shadow_by_hardware(pub);
    sb = sr_submit(&ctxB, 1u);
    CHECK(A.PagingPoisoned == 0 && pub != 0u && pub != sr_a.hw && sh != NULL && sh != sr_a.twin &&
          sh->OwnerProcess == &proc && (!RULE_B_OWNERSHIP || ROOT_OWNER_IS(sh, &proc)) && reserve_twin_zero(pub),
          "B's empty root on A's root page never gets A's twin: what TTBAT[%u] names is B's own fresh empty twin "
          "(root 0x%llx, A's 0x%llx, B's %d, zero %d, poisoned %ld)", SR_CTX_B, (unsigned long long)pub,
          (unsigned long long)sr_a.hw, sh != NULL && sh->OwnerProcess == &proc, reserve_twin_zero(pub),
          (long)A.PagingPoisoned);
    CHECK(process_marks(NULL) == 0 && sb == STATUS_SUCCESS && sr_st.SetRootDesiredEmptyBinds == 1,
          "B is not marked (%ld), its next submit is not refused (0x%08x), the bind is counted (%ld)",
          (long)process_marks(NULL), sb, (long)sr_st.SetRootDesiredEmptyBinds);
    sr_check_a_untouched();

    begin("S", "s4_desired_empty_reserve_exhausted");
    sr_world(0u);
    sr_publish_a(UINT64_C(0x3b000000));
    reserve_exhaust();
    sr_set_root(1u, 0, UINT64_C(0x3c000000), SR_OURS);
    marks = process_marks(&detail);
    sb = sr_submit(&ctxB, 1u);
    CHECK(A.PagingPoisoned == 0 && sr_ttbat[SR_CTX_B][0] == 0u && marks == 1 &&
          detail == AGXW_RULE_B_DETAIL_ROOT_NO_TWIN && sb == STATUS_INVALID_DEVICE_STATE &&
          A.SetRootLastDetail == AGXW_SET_ROOT_DETAIL_NO_TWIN_PROCESS_ERROR,
          "with no empty twin to be had nothing is published, the adapter is not poisoned, B is marked "
          "(%ld, detail %lu) and its next submit refused (0x%08x; TTBAT[%u] 0x%llx, poisoned %ld)",
          (long)marks, (unsigned long)detail, sb, SR_CTX_B, (unsigned long long)sr_ttbat[SR_CTX_B][0],
          (long)A.PagingPoisoned);
    sr_check_a_untouched();
}

/* ---- s5: an entry count other than ours -------------------------------- */

static void s_entry_count(void)
{
    static const struct { const char *name; int delta; } v[] = {
        {"s5_entry_count_more", 1}};   /* a count below ours is honoured: s_entry_count_honoured */

    for (unsigned k = 0; k < sizeof(v) / sizeof(v[0]); k++) {
        NTSTATUS sm, sb;
        PAGXW_PAGE_TABLE_SHADOW sh;
        LONG s0, f0, marks;
        ULONG detail = 0;
        UINT n = (UINT)((int)SR_OURS + v[k].delta);

        begin("S", v[k].name);
        sh = bind_twin(8, 56000, 0xe00000u, &sm);           /* B's desired root, with its twin */
        sr_world((uint64_t)sh->HardwarePhysicalAddress.QuadPart);
        sr_publish_a(UINT64_C(0x3b000000));
        s0 = A.SetRootSuccesses;
        f0 = A.SetRootFailures;
        sr_set_root(1u, AGXW_SEGMENT_APERTURE, (UINT64)56000 * PAGE_SIZE, n);
        marks = process_marks(&detail);
        CHECK(sm == 0 && A.PagingPoisoned == 0 && sr_ttbat[SR_CTX_B][0] == 0u && sr_ttbat[SR_CTX_B][1] == 0u &&
              !sr_st.Vm[1].Published,
              "NumEntries %u (ours %u) does not poison the adapter and publishes nothing (TTBAT[%u] 0x%llx, "
              "poisoned %ld)", n, SR_OURS, SR_CTX_B, (unsigned long long)sr_ttbat[SR_CTX_B][0],
              (long)A.PagingPoisoned);
        CHECK(marks == 1 && detail == AGXW_SET_ROOT_MARK_ENTRY_COUNT && A.SetRootFailures == f0 + 1 &&
              A.SetRootSuccesses == s0 && A.SetRootLastStage == AGXW_SET_ROOT_STAGE_ARGUMENT &&
              A.SetRootLastDetail == AGXW_SET_ROOT_DETAIL_ENTRY_COUNT,
              "B is marked with the entry-count detail (%ld, detail %lu; failures %ld -> %ld, stage %ld detail %ld)",
              (long)marks, (unsigned long)detail, (long)f0, (long)A.SetRootFailures, (long)A.SetRootLastStage,
              (long)A.SetRootLastDetail);
        CHECK(sr_st.SetRootEntryCountMarks == 1 && sr_mark_line(AGXW_SET_ROOT_MARK_ENTRY_COUNT, 1u, n),
              "it is counted (%ld) and journalled (SET_ROOT PAGING_DROPPED, count 1, NumEntries %u: %d)",
              (long)sr_st.SetRootEntryCountMarks, n, sr_mark_line(AGXW_SET_ROOT_MARK_ENTRY_COUNT, 1u, n));
        sb = sr_submit(&ctxB, 1u);
        CHECK(sb == STATUS_INVALID_DEVICE_STATE,
              "B's next submit is refused with the per-device error (0x%08x)", sb);
        sr_check_a_untouched();
        sr_set_root(1u, AGXW_SEGMENT_APERTURE, (UINT64)56000 * PAGE_SIZE, n);
        sr_set_root(1u, AGXW_SEGMENT_APERTURE, (UINT64)56000 * PAGE_SIZE, n);
        CHECK(sr_st.SetRootEntryCountMarks == 3 && process_marks(NULL) == 3 && A.PagingPoisoned == 0 &&
              sr_mark_line(AGXW_SET_ROOT_MARK_ENTRY_COUNT, 2u, n) && !sr_mark_line(AGXW_SET_ROOT_MARK_ENTRY_COUNT, 3u, n),
              "two more: counted to 3 (%ld), B's marks 3 (%ld), journalled at counts 1 and 2, not 3 (%u lines)",
              (long)sr_st.SetRootEntryCountMarks, (long)process_marks(NULL), sr_mark_lines());
    }
}

/* ---- s5b-s5e: a count below ours honoured (the ruling on open point 3) -- */

static void s_entry_count_honoured(void)
{
    /* n < 0: ours + n. */
    static const struct { const char *name; int n; BOOLEAN all_valid; } v[] = {
        {"s5b_entry_count_fewer_honoured", -1, FALSE},      /* ours - 1, a fresh (empty) twin */
        {"s5c_entry_count_one_honoured", 1, TRUE},          /* entry 0 kept */
        {"s5d_entry_count_zero_empty_root", 0, TRUE},       /* an empty root */
        {"s5e_entry_count_valid_before_shrink", 3, TRUE},   /* entries 3.. valid before */
    };

    for (unsigned k = 0; k < sizeof(v) / sizeof(v[0]); k++) {
        NTSTATUS sm, sb;
        PAGXW_PAGE_TABLE_SHADOW sh;
        uint64_t hw, before[64], *e;
        LONG s0, f0, marks;
        ULONG detail = 0;
        const UINT ours = SR_OURS;
        const UINT n = v[k].n < 0 ? (UINT)((int)ours + v[k].n) : (UINT)v[k].n;
        unsigned kept = 1, cleared = 1, expect_forced = 0;

        begin("S", v[k].name);
        sh = bind_twin(8, 56000, 0xe00000u, &sm);           /* B's desired root, with its twin */
        hw = (uint64_t)sh->HardwarePhysicalAddress.QuadPart;
        e = (uint64_t *)sh->HardwareCpuAddress;
        if (v[k].all_valid)
            for (UINT i = 0; i < ours; i++)
                e[i] = (UINT64_C(0x48000000) + (uint64_t)i * 0x4000u) | NTASI_AGX_UAT_PTE_VALID;
        for (UINT i = 0; i < ours && i < 64u; i++)
            before[i] = e[i];
        for (UINT i = n; i < ours; i++)
            expect_forced += (before[i] & NTASI_AGX_UAT_PTE_VALID) != 0u;
        sr_world(hw);
        sr_publish_a(UINT64_C(0x3b000000));
        s0 = A.SetRootSuccesses;
        f0 = A.SetRootFailures;
        sr_set_root(1u, AGXW_SEGMENT_APERTURE, (UINT64)56000 * PAGE_SIZE, n);
        marks = process_marks(&detail);
        sb = sr_submit(&ctxB, 1u);
        for (UINT i = 0; i < ours && i < 64u; i++) {
            if (i < n && e[i] != before[i]) kept = 0;
            if (i >= n && e[i] != 0u) cleared = 0;
        }
        CHECK(sm == 0 && A.PagingPoisoned == 0 && marks == 0 && sb == STATUS_SUCCESS &&
              sr_ttbat[SR_CTX_B][0] == SR_TTB(hw, SR_CTX_B) && A.SetRootSuccesses == s0 + 1 &&
              A.SetRootFailures == f0 && A.SetRootLastStage == AGXW_SET_ROOT_STAGE_SUCCESS && sr_mark_lines() == 0u,
              "NumEntries %u (ours %u) is honoured: the root is published (TTBAT[%u] 0x%llx), B is not marked (%ld) "
              "and its next submit not refused (0x%08x), the adapter not poisoned (%ld), success counted "
              "(%ld -> %ld, failures %ld -> %ld)", n, ours, SR_CTX_B, (unsigned long long)sr_ttbat[SR_CTX_B][0],
              (long)marks, sb, (long)A.PagingPoisoned, (long)s0, (long)A.SetRootSuccesses, (long)f0,
              (long)A.SetRootFailures);
        CHECK(kept && cleared,
              "in the published twin the entries below %u are as they were (%u) and every entry from %u to %u is "
              "invalid (%u)", n, kept, n, ours - 1u, cleared);
        CHECK(sr_st.SetRootEntryCountHonoured == 1 && sr_st.SetRootEntriesValidWhenForced == (LONG)expect_forced &&
              A.SetRootNumEntries == (LONG)n && (expect_forced == 0u || sr_st.JournalUrgent == 1),
              "counted: honoured %ld, valid when forced %ld (wanted %u), the last NumEntries %ld%s",
              (long)sr_st.SetRootEntryCountHonoured, (long)sr_st.SetRootEntriesValidWhenForced, expect_forced,
              (long)A.SetRootNumEntries, expect_forced != 0u ? ", the finding made urgent" : "");
        sr_check_a_untouched();
    }
}

/* ---- s6, s7: the backend's two refusals that are one process's --------- */

static void s_backend(void)
{
    NTSTATUS sm, sb;
    PAGXW_PAGE_TABLE_SHADOW sh;
    uint64_t hw, stale = SR_TTB(UINT64_C(0x62000000), SR_CTX_B);
    LONG f0, marks;
    ULONG detail = 0;

    begin("S", "s6_backend_not_ready");
    sh = bind_twin(8, 56000, 0xe00000u, &sm);
    hw = (uint64_t)sh->HardwarePhysicalAddress.QuadPart;
    sr_world(hw);
    sr_publish_a(UINT64_C(0x3b000000));
    sr_st.Vm[1].Assigned = FALSE;      /* VM 1 live in the VM table, no TTBAT slot assigned to it */
    f0 = A.SetRootFailures;
    sr_set_root(1u, AGXW_SEGMENT_APERTURE, (UINT64)56000 * PAGE_SIZE, SR_OURS);
    marks = process_marks(&detail);
    sb = sr_submit(&ctxB, 1u);
    CHECK(sm == 0 && A.PagingPoisoned == 0 && sr_ttbat[SR_CTX_B][0] == 0u && sr_ttbat[SR_CTX_B][1] == 0u,
          "a backend NOT_READY does not poison the adapter and publishes nothing (poisoned %ld, TTBAT[%u] 0x%llx)",
          (long)A.PagingPoisoned, SR_CTX_B, (unsigned long long)sr_ttbat[SR_CTX_B][0]);
    CHECK(marks == 1 && detail == AGXW_SET_ROOT_MARK_NOT_READY &&
          A.SetRootPlatformStatus == (LONG)AGXW_G17_SET_ROOT_NOT_READY &&
          A.SetRootLastStage == AGXW_SET_ROOT_STAGE_BACKEND && A.SetRootFailures == f0 + 1,
          "B is marked with the NOT_READY detail (%ld, detail %lu; backend 0x%08lx, stage %ld, failures %ld -> %ld)",
          (long)marks, (unsigned long)detail, (unsigned long)(ULONG)A.SetRootPlatformStatus,
          (long)A.SetRootLastStage, (long)f0, (long)A.SetRootFailures);
    CHECK(sr_st.SetRootNotReadyMarks == 1 && sr_mark_line(AGXW_SET_ROOT_MARK_NOT_READY, 1u, hw) &&
          sb == STATUS_INVALID_DEVICE_STATE,
          "it is counted (%ld) and journalled (%d), and B's next submit is refused per device (0x%08x)",
          (long)sr_st.SetRootNotReadyMarks, sr_mark_line(AGXW_SET_ROOT_MARK_NOT_READY, 1u, hw), sb);
    sr_check_a_untouched();

    begin("S", "s7_backend_slot_taken");
    sh = bind_twin(8, 56000, 0xe00000u, &sm);
    hw = (uint64_t)sh->HardwarePhysicalAddress.QuadPart;
    sr_world(hw);
    sr_publish_a(UINT64_C(0x3b000000));
    sr_ttbat[SR_CTX_B][0] = sr_ttbat[SR_CTX_B][1] = stale;   /* a destroyed device's empty root, still there */
    f0 = A.SetRootFailures;
    sr_set_root(1u, AGXW_SEGMENT_APERTURE, (UINT64)56000 * PAGE_SIZE, SR_OURS);
    marks = process_marks(&detail);
    sb = sr_submit(&ctxB, 1u);
    CHECK(sm == 0 && A.PagingPoisoned == 0 && sr_ttbat[SR_CTX_B][0] == stale && sr_ttbat[SR_CTX_B][1] == stale &&
          !sr_st.Vm[1].Published,
          "a first publication that finds its slot taken does not poison the adapter and never overwrites the slot "
          "(poisoned %ld, TTBAT[%u] 0x%llx, was 0x%llx)", (long)A.PagingPoisoned, SR_CTX_B,
          (unsigned long long)sr_ttbat[SR_CTX_B][0], (unsigned long long)stale);
    CHECK(marks == 1 && detail == AGXW_SET_ROOT_MARK_PUBLISH_FAILED &&
          A.SetRootPlatformStatus == (LONG)AGXW_G17_SET_ROOT_SLOT_TAKEN &&
          A.SetRootLastStage == AGXW_SET_ROOT_STAGE_BACKEND && A.SetRootFailures == f0 + 1,
          "B is marked with the PUBLISH_FAILED detail (%ld, detail %lu; backend 0x%08lx, stage %ld, "
          "failures %ld -> %ld)", (long)marks, (unsigned long)detail,
          (unsigned long)(ULONG)A.SetRootPlatformStatus, (long)A.SetRootLastStage, (long)f0,
          (long)A.SetRootFailures);
    CHECK(sr_st.SetRootPublishFailedMarks == 1 && sr_mark_line(AGXW_SET_ROOT_MARK_PUBLISH_FAILED, 1u, hw) &&
          sb == STATUS_INVALID_DEVICE_STATE,
          "it is counted (%ld) and journalled (%d), and B's next submit is refused per device (0x%08x)",
          (long)sr_st.SetRootPublishFailedMarks, sr_mark_line(AGXW_SET_ROOT_MARK_PUBLISH_FAILED, 1u, hw), sb);
    sr_check_a_untouched();
}

/* ---- s8: the adapter's own state broken still poisons ------------------- */

static void s_adapter_broken(void)
{
    static const char *names[] = {"s8_session_lost", "s8b_session_unusable_at_first_publication",
                                  "s8c_vm_not_in_table"};

    for (unsigned k = 0; k < 3u; k++) {
        NTSTATUS sm;
        PAGXW_PAGE_TABLE_SHADOW sh;
        LONG charged;

        begin("S", names[k]);
        sh = bind_twin(8, 56000, 0xe00000u, &sm);
        sr_world((uint64_t)sh->HardwarePhysicalAddress.QuadPart);
        sr_publish_a(UINT64_C(0x3b000000));
        if (k == 0u)
            sr_st.Lost = 1;                              /* the G17 session lost */
        else if (k == 1u)
            sr_boot.running = 0u;                        /* the session not usable */
        else
            A.VmTable.slots[0].state = AGXW_VM_SLOT_FREE;   /* the context's VM not in the table */
        sr_set_root(1u, AGXW_SEGMENT_APERTURE, (UINT64)56000 * PAGE_SIZE, SR_OURS);
        charged = sr_st.SetRootDesiredEmptyBinds + sr_st.SetRootEntryCountMarks + sr_st.SetRootNotReadyMarks +
                  sr_st.SetRootPublishFailedMarks;
        CHECK(sm == 0 && sr_a.ok && A.PagingPoisoned == 1 && sr_ttbat[SR_CTX_B][0] == 0u &&
              process_marks(NULL) == 0 && charged == 0 &&
              A.SetRootLastStage == (k == 2u ? AGXW_SET_ROOT_STAGE_VM : AGXW_SET_ROOT_STAGE_BACKEND),
              "the adapter's own state broken still poisons it, nothing published, nothing charged to B "
              "(poisoned %ld, TTBAT[%u] 0x%llx, B's marks %ld, charged %ld, stage %ld, backend 0x%08lx)",
              (long)A.PagingPoisoned, SR_CTX_B, (unsigned long long)sr_ttbat[SR_CTX_B][0],
              (long)process_marks(NULL), (long)charged, (long)A.SetRootLastStage,
              (unsigned long)(ULONG)A.SetRootPlatformStatus);
    }
}

/* ---- v1-v4: AgxwReserveVa at the G17 start (rule V) ----------------- */

/* The START RESERVATION lines journalled, and the last one's status. */
static unsigned sr_reserve_lines(LONG *status)
{
    unsigned n = 0;
    for (unsigned i = 0; i < sr_lines && i < SR_LINES; i++)
        if (sr_journal[i].ddi == AGXW_G17_DDI_START && sr_journal[i].reason == AGXW_G17_REASON_RESERVATION) {
            n++;
            if (status) *status = sr_journal[i].status;
        }
    return n;
}

static void s_reserve_va(void)
{
    static const struct {
        const char *name;
        BOOLEAN unified, g14, present;
        ULONG value;
        BOOLEAN refused, require;
    } v[] = {
        {"v1_reserve_va_zero_unified_refused", TRUE, FALSE, TRUE, 0u, TRUE, TRUE},
        {"v2_reserve_va_absent_unified_starts", TRUE, FALSE, FALSE, 0u, FALSE, TRUE},
        {"v3_reserve_va_one_unified_starts", TRUE, FALSE, TRUE, 1u, FALSE, TRUE},
        {"v3b_reserve_va_seven_unified_starts", TRUE, FALSE, TRUE, 7u, FALSE, TRUE},
        /* The coordinator, after cf381aa7: every J813 G17 start that can open a
         * job refuses a present 0, render-only included. */
        {"v4_reserve_va_zero_render_only_refused", FALSE, FALSE, TRUE, 0u, TRUE, TRUE},
        {"v4c_reserve_va_one_render_only_starts", FALSE, FALSE, TRUE, 1u, FALSE, TRUE},
        {"v4b_reserve_va_zero_legacy_kept", FALSE, TRUE, TRUE, 0u, FALSE, FALSE},
    };

    for (unsigned k = 0; k < sizeof(v) / sizeof(v[0]); k++) {
        NTSTATUS st = STATUS_PENDING;
        LONG line_status = 0;
        unsigned lines;

        begin("V", v[k].name);
        sr_world(0u);
        model.g14 = v[k].g14;
        memset(&sr_reg, 0, sizeof(sr_reg));
        sr_reg.unified = v[k].unified;
        sr_reg.present = v[k].present;
        sr_reg.value = v[k].value;
        sr_st.Adapter = &A;
        sr_st.RequireReservation = !v[k].require;     /* the opposite of what is wanted */
#ifdef HARNESS_HAS_AgxwG17rStartReserveVa
        st = AgxwG17rStartReserveVa(&sr_st, NULL);
        const int has = 1;
        const char *absent = "";
#else
        const int has = 0;
        const char *absent = "; this tree has no start check for AgxwReserveVa";
#endif
        lines = sr_reserve_lines(&line_status);
        CHECK(has && (v[k].refused ? st == AGXW_G17_RESERVE_VA_OFF_REFUSED : st == STATUS_SUCCESS) &&
            sr_st.RequireReservation == v[k].require && sr_reg.reserve_va_reads == 1u &&
            lines == (v[k].refused ? 1u : 0u) &&
            (!v[k].refused || line_status == (LONG)AGXW_G17_RESERVE_VA_OFF_REFUSED),
          "%s, AgxwReserveVa %s%lu: the start %s (0x%08x), the job open's reservation check %s (%u), "
          "%u START RESERVATION line%s (status 0x%08lx), the value read once by its name (%u)%s",
          v[k].unified ? "unified" : v[k].g14 ? "legacy (G14)" : "render-only", v[k].present ? "" : "absent, ",
          (unsigned long)v[k].value, v[k].refused ? "refuses, closed" : "goes on", st,
          v[k].require ? "on" : "off as before", sr_st.RequireReservation, lines, lines == 1u ? "" : "s",
          (unsigned long)(ULONG)line_status, sr_reg.reserve_va_reads, absent);
    }
}

/* ---- Item 50 H9: SetRoot on shared slot 5 (non-current vs active) ------ */
static void s_item50_h9(void)
{
    NTSTATUS sm;
    PAGXW_PAGE_TABLE_SHADOW shB, shB2, shA;
    uint64_t hwA, hwB, hwB2;
    int fake_mapper = 0, fake_job = 0;

    /* H9a: SetRoot on non-current VM B records B's root without touching
     * hardware TTBAT[5], which currently holds active VM A. */
    begin("S", "s9_item50_non_current_set_root_deferred");
    shB = bind_twin(9, 57000, 0x1000000u, &sm);
    hwB = (uint64_t)shB->HardwarePhysicalAddress.QuadPart;
    sr_world(hwB);
    sr_st.SharedContext = 5u;
    sr_st.Vm[1].Context = 5u;
    sr_st.Vm[2].Context = 5u;
    sr_st.Vm[1].EmptyRoot = SR_EMPTY_A;
    sr_st.Vm[1].EmptyRootCpu = sr_empty_cpu[1];
    shA = make_twin(UINT64_C(0x3b100000), &procA, 0xab);
    hwA = (uint64_t)shA->HardwarePhysicalAddress.QuadPart;
    procA.RootPhysicalAddress = hwA;
    procA.RootEntries = SR_OURS;
    sr_st.Vm[2].Published = TRUE;
    sr_st.Vm[2].Root = hwA;
    sr_st.Vm[2].Ttb[0] = SR_TTB(hwA, 5u);
    sr_st.Vm[2].Ttb[1] = SR_TTB(SR_EMPTY_A, 5u);
    sr_ttbat[5][0] = sr_st.Vm[2].Ttb[0];
    sr_ttbat[5][1] = sr_st.Vm[2].Ttb[1];
    sr_st.ActiveSlot = 2u;
    sr_st.ActiveRoot = hwA;
    sr_set_root(1u, AGXW_SEGMENT_APERTURE, (UINT64)57000 * PAGE_SIZE, SR_OURS);
    CHECK(sm == 0 && A.PagingPoisoned == 0 && sr_st.Vm[1].Published && sr_st.Vm[1].Root == hwB &&
              sr_st.Vm[1].Ttb[0] == SR_TTB(hwB, 5u) && sr_st.ActiveSlot == 2u &&
              sr_ttbat[5][0] == SR_TTB(hwA, 5u) && sr_ttbat[5][1] == SR_TTB(SR_EMPTY_A, 5u),
          "H9: SetRoot on non-current VM B records B's root (0x%llx) and leaves hardware TTBAT[5] on active VM A "
          "(TTBAT[5] 0x%llx, want A 0x%llx)", (unsigned long long)sr_st.Vm[1].Root,
          (unsigned long long)sr_ttbat[5][0], (unsigned long long)SR_TTB(hwA, 5u));

    /* H9b: SetRoot on active idle VM B without mapper updates hardware TTBAT[5]. */
    begin("S", "s10_item50_active_set_root_updates_hw");
    shB = bind_twin(10, 58000, 0x1100000u, &sm);
    hwB = (uint64_t)shB->HardwarePhysicalAddress.QuadPart;
    sr_world(hwB);
    sr_st.SharedContext = 5u;
    sr_st.Vm[1].Context = 5u;
    sr_st.Vm[1].EmptyRoot = SR_EMPTY_B;
    sr_st.Vm[1].EmptyRootCpu = sr_empty_cpu[0];
    sr_st.ActiveSlot = 1u;
    sr_set_root(1u, AGXW_SEGMENT_APERTURE, (UINT64)58000 * PAGE_SIZE, SR_OURS);
    CHECK(sm == 0 && A.PagingPoisoned == 0 && sr_st.Vm[1].Published && sr_st.ActiveSlot == 1u &&
              sr_st.ActiveRoot == hwB && sr_ttbat[5][0] == SR_TTB(hwB, 5u) &&
              sr_ttbat[5][1] == SR_TTB(SR_EMPTY_B, 5u),
          "H9: SetRoot on active idle VM B (no mapper) publishes straight into hardware TTBAT[5] "
          "(TTBAT[5] 0x%llx, want B 0x%llx)", (unsigned long long)sr_ttbat[5][0],
          (unsigned long long)SR_TTB(hwB, 5u));

    /* H9c: SetRoot on active idle VM B WITH bound mapper retracts hardware
     * TTBAT[5] to EmptyRoot and resets mapper so next submit hand-off rebinds. */
    begin("S", "s11_item50_active_idle_mapper_retracts");
    shB = bind_twin(11, 59000, 0x1200000u, &sm);
    hwB = (uint64_t)shB->HardwarePhysicalAddress.QuadPart;
    sr_world(hwB);
    shB2 = make_twin(UINT64_C(0x3b200000), &proc, 0xcd);
    hwB2 = (uint64_t)shB2->HardwarePhysicalAddress.QuadPart;
    proc.RootPhysicalAddress = hwB2;
    sr_st.SharedContext = 5u;
    sr_st.Vm[1].Context = 5u;
    sr_st.Vm[1].EmptyRoot = SR_EMPTY_B;
    sr_st.Vm[1].EmptyRootCpu = sr_empty_cpu[0];
    sr_st.Vm[1].Published = TRUE;
    sr_st.Vm[1].Root = hwB;
    sr_st.Vm[1].Ttb[0] = SR_TTB(hwB, 5u);
    sr_st.Vm[1].Ttb[1] = SR_TTB(SR_EMPTY_B, 5u);
    sr_st.Vm[1].Mapper = &fake_mapper;
    sr_st.Vm[1].Job = &fake_job;
    sr_st.Vm[1].PoolsAliased = TRUE;
    sr_st.Vm[1].ObjectCount = 24u;
    sr_st.ActiveSlot = 1u;
    sr_st.ActiveRoot = hwB;
    sr_st.SharedJobOwner = 1u;
    sr_ttbat[5][0] = sr_st.Vm[1].Ttb[0];
    sr_ttbat[5][1] = sr_st.Vm[1].Ttb[1];
    sr_set_root(1u, 0, UINT64_C(0x3b200000), SR_OURS);
    CHECK(sm == 0 && A.PagingPoisoned == 0 && sr_st.ActiveSlot == 0u && sr_st.ActiveRoot == 0u &&
              sr_st.SharedJobOwner == 0u && sr_st.Vm[1].Mapper == NULL && !sr_st.Vm[1].PoolsAliased &&
              sr_st.Vm[1].Job == NULL && sr_st.Vm[1].Root == hwB2 &&
              sr_ttbat[5][0] == SR_TTB(SR_EMPTY_B, 5u) && sr_ttbat[5][1] == SR_TTB(SR_EMPTY_B, 5u),
          "H9: SetRoot moving active idle VM B's root retracts TTBAT[5] to EmptyRoot and clears cached mapper "
          "(ActiveSlot %u, TTBAT[5] 0x%llx, want empty 0x%llx, new Root 0x%llx)", (unsigned)sr_st.ActiveSlot,
          (unsigned long long)sr_ttbat[5][0], (unsigned long long)SR_TTB(SR_EMPTY_B, 5u),
          (unsigned long long)sr_st.Vm[1].Root);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    s_desired_empty();
    s_entry_count();
    s_entry_count_honoured();
    s_backend();
    s_adapter_broken();
    s_reserve_va();
    s_item50_h9();
    printf("SETROOT END failures=%u\n", fails);
    return 0;
}
