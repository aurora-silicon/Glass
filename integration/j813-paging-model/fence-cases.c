/* SPDX-License-Identifier: MIT
 *
 * The fence program's cases (FAILURE-MODES-178-fence.md): the REAL
 * DxgkDdiSubmitCommandVirtual (Submit.c), DxgkDdiSubmitCommand and
 * DxgkDdiQueryCurrentFence and the real completion boundary (Completion.c)
 * against fence-model.c's dxgkrnl. A refused submit's fence counts as
 * completed in order: once every earlier fence has completed, at once when
 * none is in flight; QueryCurrentFence never stays behind it; monotonic,
 * inside the synchronized boundary; never reported as DMA_COMPLETED.
 * Output: "PASS|FAIL FENCE <case>: ...", "FENCE END" last.
 */
static AGXW_ADAPTER FA;
static unsigned ffails;
static const char *fcase;
static BOOLEAN flast_subsumed;

#define FCHECK(cond, ...) do {                                                  \
        printf("%s FENCE %s: ", (cond) ? "PASS" : "FAIL", fcase);               \
        printf(__VA_ARGS__);                                                    \
        printf("\n");                                                           \
        if (!(cond)) ffails++;                                                  \
    } while (0)

/* A started adapter whose dxgkrnl has seen every fence up to LastCompleted. */
static void fbegin(const char *name, UINT LastCompleted)
{
    fcase = name;
    memset(&fm, 0, sizeof(fm));
    memset(&FA, 0, sizeof(FA));
    fm_adapter = &FA;
    model_irql = PASSIVE_LEVEL;
    FA.Started = TRUE;
    FA.HardwarePrepared = TRUE;
    FA.FirmwareBooted = TRUE;
    FA.ResourceContractValid = TRUE;
    FA.ContextBackendInstalled = TRUE;
    FA.G17PrimaryWriteContract = TRUE;
    FA.ContextInfoTemplate.DmaBufferPrivateDataSize = 4096u;
    FA.DxgkInterfaceSize = (ULONG)sizeof(FA.DxgkInterface);
    FA.DxgkInterface.Size = (ULONG)sizeof(FA.DxgkInterface);
    FA.DxgkInterface.DeviceHandle = (HANDLE)(uintptr_t)0x1000u;
    FA.DxgkInterface.DxgkCbSynchronizeExecution = fm_synchronize;
    FA.DxgkInterface.DxgkCbNotifyInterrupt = fm_notify;
    FA.LastCompletedFence = (LONG)LastCompleted;
    fm.lcf_exit = FA.LastCompletedFence;
    fm.os_last = LastCompleted;
    fm.os_reported_any = TRUE;
}

/* What every case must also hold (F4, F5, F8, F9). */
static void fend(void)
{
    if (FA.LastCompletedFence != fm.lcf_exit) {
        fm.outside_writes++;
        snprintf(fm.violation, sizeof(fm.violation),
                 "LastCompletedFence %u written outside the boundary (it was %u at the last exit)",
                 (UINT)FA.LastCompletedFence, (UINT)fm.lcf_exit);
    }
    FCHECK(fm.bad_reports == 0u, "dxgkrnl saw no invalid fence report (no DMA_COMPLETED for a refused fence, none "
           "not newer than the last)%s%s", fm.bad_reports ? ": " : "", fm.bad_what);
    FCHECK(fm.outside_writes == 0u && fm.backwards == 0u && fm.dirql_violations == 0u,
           "LastCompletedFence moved only forward and only inside DxgkCbSynchronizeExecution; no lock or journal at "
           "DIRQL%s%s", fm.violation[0] ? ": " : "", fm.violation);
}

/* A well-formed v6 packet on node 0: what the test program and Mesa send. */
static struct agxw_submit_private fprivate = { .version = AGXW_SUBMIT_PRIVATE_VERSION_V6 };
static void fpacket(DXGKARG_SUBMITCOMMANDVIRTUAL *s, UINT Fence)
{
    memset(s, 0, sizeof(*s));
    s->hContext = (HANDLE)(uintptr_t)0x2000u;
    s->DmaBufferVirtualAddress = 0x100000u;
    s->DmaBufferSize = (UINT)sizeof(struct agxw_dma_header) + 64u;
    s->pDmaBufferPrivateData = &fprivate;
    s->DmaBufferPrivateDataSize = (UINT)sizeof(fprivate);
    s->DmaBufferUmdPrivateDataSize = (UINT)sizeof(fprivate);
    s->SubmissionFenceId = Fence;
}
/* DxgkDdiSubmitCommandVirtual. FM_REFUSE turns the lift off for this submit,
 * so the real no-producer refusal (J813.c) refuses it; FM_ACCEPT turns it on. */
static NTSTATUS fsend(DXGKARG_SUBMITCOMMANDVIRTUAL *s, enum fm_outcome Outcome)
{
    NTSTATUS status;

    fm.outcome = Outcome;
    FA.J813FirstDrawLift = Outcome != FM_REFUSE;
    status = AgxwSubmitCommandVirtual(&FA, s);
    fm.outcome = FM_ACCEPT;
    if (status != STATUS_SUCCESS)
        fm_note(s->SubmissionFenceId, FM_REFUSED);
    return status;
}
static NTSTATUS fsubmit(UINT Fence, enum fm_outcome Outcome)
{
    DXGKARG_SUBMITCOMMANDVIRTUAL s;

    fpacket(&s, Fence);
    return fsend(&s, Outcome);
}
/* dxgkrnl resubmits a fence after a preempt. */
static NTSTATUS fresubmit(UINT Fence, enum fm_outcome Outcome)
{
    DXGKARG_SUBMITCOMMANDVIRTUAL s;

    fpacket(&s, Fence);
    s.Flags.Resubmission = 1u;
    return fsend(&s, Outcome);
}
/* DxgkDdiSubmitCommand with a paging packet: CPU-completed through the FIFO. */
static void fpaging(UINT Fence)
{
    DXGKARG_SUBMITCOMMAND s;

    memset(&s, 0, sizeof(s));
    s.SubmissionFenceId = Fence;
    s.Flags.Paging = 1u;
    (void)AgxwSubmitCommand(&FA, &s);
}
static UINT fqcf(void)
{
    DXGKARG_QUERYCURRENTFENCE q;

    memset(&q, 0, sizeof(q));
    q.CurrentFence = 0xdeadu;
    (void)AgxwQueryCurrentFence(&FA, &q);
    return q.CurrentFence;
}
/* The GPU finished Fence (or faulted it); the G17 ring reports it. */
static NTSTATUS fcomplete(UINT Fence, BOOLEAN Succeeded)
{
    struct agxw_completion_notification n;
    BOOLEAN subsumed = FALSE;
    NTSTATUS status;
    unsigned i = fm_find(Fence);

    memset(&n, 0, sizeof(n));
    n.token = 1u;
    n.submission_fence_id = Fence;
    n.succeeded = Succeeded ? true : false;
    n.fault = Succeeded ? NTASI_AGX_QUEUE_FAULT_NONE : NTASI_AGX_QUEUE_FAULT_FIRMWARE;
    status = AgxwCompletionNotifySchedulerEx(&FA, &n, &subsumed);
    if (i != FM_FENCES)
        fm.f[i].done = TRUE;
    flast_subsumed = subsumed;
    return status;
}
/* The deferred timer fires (AgxwCompletionDeferredTimer clears its armed
 * flag) and the worker's pass runs (AgxwSchedulerWorkerDrainLegacy). */
static void fworker(void)
{
    (void)InterlockedExchange(&FA.SchedulerCompletionTimerArmed, 0);
    (void)AgxwCompletionDrainRefusedFences(&FA);
    (void)AgxwCompletionRetryLegacyNotification(&FA);
}
static BOOLEAN freported(UINT Fence)
{
    for (unsigned i = 0; i < fm.nreports; i++)
        if (fm.reports[i] == Fence)
            return TRUE;
    return FALSE;
}
/* The newest journal entry of reason FENCE_REFUSED with this DDI and status. */
static int fjournal(USHORT Ddi, LONG Status, ULONGLONG *Detail)
{
    int found = -1;

    for (unsigned i = 0; i < fm.nj; i++)
        if (fm.j[i].ddi == Ddi && fm.j[i].reason == AGXW_G17_REASON_FENCE_REFUSED && fm.j[i].status == Status)
            found = (int)i;
    if (found >= 0 && Detail != NULL)
        *Detail = fm.j[found].detail;
    return found;
}
static unsigned fslots_used(void)
{
    unsigned n = 0;

    for (unsigned i = 0; i < AGXW_REFUSED_FENCE_SLOTS; i++)
        n += FA.RefusedFences[i] != 0;
    return n;
}

/* F1, F11, F19: boot 178. VidMm's paging, then the test program's one submit,
 * refused, with nothing in flight. */
static void f1_refused_idle(void)
{
    NTSTATUS status;
    ULONGLONG detail = 0u;
    BOOLEAN work;
    UINT qcf;

    fbegin("f1_refused_idle", 9u);
    fpaging(10u);
    (void)AgxwCompletionRetryLegacyNotification(&FA);
    status = fsubmit(11u, FM_REFUSE);
    work = AgxwCompletionPollWorkOutstanding(&FA);
    FCHECK(status == STATUS_INVALID_PARAMETER, "the no-producer refusal answers STATUS_INVALID_PARAMETER (0x%08x)",
           (unsigned)status);
    FCHECK(fm.armed != 0u && work, "the refusal arms the deferred timer and the poll worker sees work (armed %u, "
           "work %d)", fm.armed, work);
    qcf = fqcf();
    FCHECK(qcf == 11u, "QueryCurrentFence returns the refused fence at once: 11 (%u)", qcf);
    FCHECK((UINT)FA.LastCompletedFence == 11u && FA.RefusedFenceCompleted == 1,
           "the driver's notion is 11 and the counter 1 (%u, %d)", (UINT)FA.LastCompletedFence,
           FA.RefusedFenceCompleted);
    FCHECK(!freported(11u) && freported(10u) && fm.nreports == 1u,
           "dxgkrnl was told of the paging fence 10 only, never of 11 (%u reports)", fm.nreports);
    FCHECK(fjournal(AGXW_G17_DDI_SUBMIT, AGXW_REFUSED_FENCE_JOURNAL_QUEUED, &detail) >= 0 &&
           detail == (((ULONGLONG)10u << 32) | 11u),
           "the journal has the refusal: SUBMIT FENCE_REFUSED QUEUED, predecessor 10, fence 11 (0x%llx)",
           (unsigned long long)detail);
    detail = 0u;
    FCHECK(fjournal(AGXW_G17_DDI_NOTIFY, AGXW_REFUSED_FENCE_JOURNAL_COMPLETED, &detail) >= 0 &&
           detail == (((ULONGLONG)1u << 32) | 11u),
           "the journal has the completion: NOTIFY FENCE_REFUSED COMPLETED, count 1, fence 11 (0x%llx)",
           (unsigned long long)detail);
    fworker();
    FCHECK(!AgxwCompletionPollWorkOutstanding(&FA) && fslots_used() == 0u,
           "nothing is left for the worker (slots in use %u)", fslots_used());
    fend();
}

/* F1, F2: behind a GPU fence in flight: not before it completes, then in the
 * same synchronized routine as its report. */
static void f2_refused_behind_inflight(void)
{
    UINT qcf;
    NTSTATUS status;

    fbegin("f2_refused_behind_inflight", 10u);
    (void)fsubmit(11u, FM_ACCEPT);
    (void)fsubmit(12u, FM_REFUSE);
    qcf = fqcf();
    FCHECK(qcf == 10u, "QueryCurrentFence stays at 10 while 11 runs (%u)", qcf);
    fworker();
    FCHECK((UINT)FA.LastCompletedFence == 10u && FA.RefusedFenceCompleted == 0,
           "the worker does not count 12 while 11 runs (%u, %d)", (UINT)FA.LastCompletedFence,
           FA.RefusedFenceCompleted);
    status = fcomplete(11u, TRUE);
    FCHECK(status == STATUS_SUCCESS && !flast_subsumed && freported(11u),
           "11's own DMA_COMPLETED reaches dxgkrnl, not subsumed (0x%08x, subsumed %d)", (unsigned)status,
           flast_subsumed);
    FCHECK((UINT)FA.LastCompletedFence == 12u && FA.RefusedFenceCompleted == 1,
           "12 counts at once after 11, in the same routine (%u, %d)", (UINT)FA.LastCompletedFence,
           FA.RefusedFenceCompleted);
    qcf = fqcf();
    FCHECK(qcf == 12u && !freported(12u), "QueryCurrentFence 12, never reported as DMA_COMPLETED (%u)", qcf);
    fend();
}

/* F2, F3: the earlier fence is a CPU-completed paging fence in the FIFO, held
 * behind an older GPU fence. */
static void f2b_refused_behind_paging(void)
{
    UINT qcf;

    fbegin("f2b_refused_behind_paging", 10u);
    (void)fsubmit(11u, FM_ACCEPT);
    fpaging(12u);
    (void)fsubmit(13u, FM_REFUSE);
    qcf = fqcf();
    FCHECK(qcf == 10u, "QueryCurrentFence stays at 10: 11 runs and the paging fence 12 waits behind it (%u)", qcf);
    (void)fcomplete(11u, TRUE);
    FCHECK((UINT)FA.LastCompletedFence == 11u, "after 11 the notion is 11: 13 still waits for 12 (%u)",
           (UINT)FA.LastCompletedFence);
    qcf = fqcf();
    FCHECK(qcf == 13u && freported(12u) && FA.RefusedFenceCompleted == 1,
           "QueryCurrentFence delivers 12, then 13 counts: 13 (%u, counter %d)", qcf, FA.RefusedFenceCompleted);
    fend();
}

/* F1, F6: two refused fences behind one in flight, then two at idle. */
static void f3_two_refused(void)
{
    UINT qcf;

    fbegin("f3_two_refused", 10u);
    (void)fsubmit(11u, FM_ACCEPT);
    (void)fsubmit(12u, FM_REFUSE);
    (void)fsubmit(13u, FM_REFUSE);
    qcf = fqcf();
    FCHECK(qcf == 10u, "QueryCurrentFence 10 while 11 runs (%u)", qcf);
    (void)fcomplete(11u, TRUE);
    FCHECK((UINT)FA.LastCompletedFence == 13u && FA.RefusedFenceCompleted == 2,
           "both count after 11: 13, counter 2 (%u, %d)", (UINT)FA.LastCompletedFence, FA.RefusedFenceCompleted);
    (void)fsubmit(14u, FM_REFUSE);
    (void)fsubmit(15u, FM_REFUSE);
    qcf = fqcf();
    FCHECK(qcf == 15u && FA.RefusedFenceCompleted == 4,
           "two more at idle: QueryCurrentFence 15, counter 4 (%u, %d)", qcf, FA.RefusedFenceCompleted);
    fend();
}

/* F4: after the refused fence counts, a late terminal of a lower fence. */
static void f4_lower_completion_after_refused(void)
{
    UINT qcf;
    unsigned reports;

    fbegin("f4_lower_completion_after_refused", 9u);
    (void)fsubmit(10u, FM_ACCEPT);
    (void)fsubmit(11u, FM_REFUSE);
    (void)fcomplete(10u, TRUE);
    FCHECK((UINT)FA.LastCompletedFence == 11u, "11 counts after 10 (%u)", (UINT)FA.LastCompletedFence);
    reports = fm.nreports;
    (void)fcomplete(10u, TRUE);
    FCHECK(flast_subsumed && fm.nreports == reports && (UINT)FA.LastCompletedFence == 11u,
           "a repeated terminal of 10 is not sent and does not lower the notion (subsumed %d, %u)", flast_subsumed,
           (UINT)FA.LastCompletedFence);
    qcf = fqcf();
    FCHECK(qcf == 11u, "QueryCurrentFence stays 11 (%u)", qcf);
    fend();
}

/* F6, F19: the counter, once per refused fence, and in the journal. */
static void f5_counter(void)
{
    ULONGLONG detail = 0u;

    fbegin("f5_counter", 10u);
    (void)fsubmit(11u, FM_REFUSE);
    (void)fqcf();
    FCHECK(FA.RefusedFenceCompleted == 1, "one refused fence: counter 1 (%d)", FA.RefusedFenceCompleted);
    (void)fsubmit(12u, FM_ACCEPT);
    (void)fsubmit(13u, FM_REFUSE);
    (void)fqcf();
    FCHECK(FA.RefusedFenceCompleted == 1, "13 waits for 12: still 1 (%d)", FA.RefusedFenceCompleted);
    (void)fcomplete(12u, TRUE);
    (void)fsubmit(14u, FM_REFUSE);
    fworker();
    (void)fqcf();
    FCHECK(FA.RefusedFenceCompleted == 3 && FA.RefusedFenceSeen == 3 && (UINT)FA.RefusedFenceLast == 14u &&
           FA.RefusedFenceCovered == 0 && FA.RefusedFenceRepeated == 0,
           "three refused, three counted, the last 14, none covered or repeated (%d, %d, %u, %d, %d)",
           FA.RefusedFenceCompleted, FA.RefusedFenceSeen, (UINT)FA.RefusedFenceLast, FA.RefusedFenceCovered,
           FA.RefusedFenceRepeated);
    FCHECK(fjournal(AGXW_G17_DDI_NOTIFY, AGXW_REFUSED_FENCE_JOURNAL_COMPLETED, &detail) >= 0 &&
           detail == (((ULONGLONG)3u << 32) | 14u),
           "the newest COMPLETED journal entry carries count 3, fence 14 (0x%llx)", (unsigned long long)detail);
    fend();
}

/* F6: a newer real terminal passes the refused fence first (independent queues). */
static void f6_covered(void)
{
    UINT qcf;

    fbegin("f6_covered", 10u);
    (void)fsubmit(11u, FM_ACCEPT);
    (void)fsubmit(12u, FM_REFUSE);
    (void)fsubmit(13u, FM_ACCEPT);
    (void)fcomplete(13u, TRUE);
    (void)fcomplete(11u, TRUE);
    qcf = fqcf();
    FCHECK(qcf == 13u && (UINT)FA.LastCompletedFence == 13u, "13 reported first: the notion 13 (%u, %u)", qcf,
           (UINT)FA.LastCompletedFence);
    FCHECK(FA.RefusedFenceCovered == 1 && FA.RefusedFenceCompleted == 0 && fslots_used() == 0u,
           "12 is covered, not counted completed (covered %d, completed %d, slots %u)", FA.RefusedFenceCovered,
           FA.RefusedFenceCompleted, fslots_used());
    fend();
}

/* F7: a refused fence refused again (resubmission): one slot, counted once. */
static void f7_repeated(void)
{
    ULONGLONG detail = 0u;

    fbegin("f7_repeated", 10u);
    (void)fsubmit(11u, FM_REFUSE);
    (void)fqcf();
    (void)fresubmit(11u, FM_REFUSE);
    (void)fqcf();
    FCHECK(FA.RefusedFenceCompleted == 1 && FA.RefusedFenceRepeated == 1 && FA.RefusedFenceSeen == 2,
           "11 again after it counted: repeated, counted once (%d, %d, %d)", FA.RefusedFenceCompleted,
           FA.RefusedFenceRepeated, FA.RefusedFenceSeen);
    (void)fsubmit(12u, FM_ACCEPT);
    (void)fsubmit(13u, FM_REFUSE);
    (void)fresubmit(13u, FM_REFUSE);
    FCHECK(fslots_used() == 1u && FA.RefusedFenceRepeated == 2, "13 again while it waits: one slot (%u), repeated %d",
           fslots_used(), FA.RefusedFenceRepeated);
    (void)fcomplete(12u, TRUE);
    FCHECK(FA.RefusedFenceCompleted == 2 && (UINT)FA.LastCompletedFence == 13u,
           "13 counted once after 12 (%d, %u)", FA.RefusedFenceCompleted, (UINT)FA.LastCompletedFence);
    FCHECK(fjournal(AGXW_G17_DDI_SUBMIT, AGXW_REFUSED_FENCE_JOURNAL_REPEATED, &detail) >= 0 &&
           (UINT)detail == 13u, "the journal has the repeat (fence %u)", (UINT)detail);
    fend();
}

/* F10, F11: the boundary busy at the refusal and at QueryCurrentFence. */
static void f8_busy_boundary(void)
{
    UINT qcf;
    unsigned armed;

    fbegin("f8_busy_boundary", 10u);
    fm.sync_busy = TRUE;
    (void)fsubmit(11u, FM_REFUSE);
    armed = fm.armed;
    fworker();   /* the timer fires; the boundary is still busy */
    FCHECK((UINT)FA.LastCompletedFence == 10u && armed != 0u && fm.armed > armed &&
           AgxwCompletionPollWorkOutstanding(&FA),
           "the worker could not enter: the notion waits, the timer is re-armed, the worker still sees work "
           "(%u, timer arms %u -> %u)", (UINT)FA.LastCompletedFence, armed, fm.armed);
    qcf = fqcf();
    FCHECK(qcf == 11u, "QueryCurrentFence returns 11 though it could not enter the boundary (%u)", qcf);
    fm.sync_busy = FALSE;
    fworker();
    FCHECK((UINT)FA.LastCompletedFence == 11u && FA.RefusedFenceCompleted == 1 &&
           !AgxwCompletionPollWorkOutstanding(&FA),
           "the worker's pass counts it: 11, counter 1, no work left (%u, %d)", (UINT)FA.LastCompletedFence,
           FA.RefusedFenceCompleted);
    qcf = fqcf();
    FCHECK(qcf == 11u, "QueryCurrentFence 11 (%u)", qcf);
    fend();
}

/* F13: more refused fences waiting than slots. */
static void f9_overflow(void)
{
    UINT last = 12u + AGXW_REFUSED_FENCE_SLOTS;   /* the one past the slots */
    UINT qcf;

    fbegin("f9_overflow", 10u);
    (void)fsubmit(11u, FM_ACCEPT);
    for (UINT f = 12u; f <= last; f++)
        (void)fsubmit(f, FM_REFUSE);
    qcf = fqcf();
    FCHECK(qcf == 10u && FA.RefusedFenceOverflow == 1, "none counted while 11 runs; one overflow (%u, %d)", qcf,
           FA.RefusedFenceOverflow);
    FCHECK(fjournal(AGXW_G17_DDI_SUBMIT, AGXW_REFUSED_FENCE_JOURNAL_OVERFLOW, NULL) >= 0,
           "the journal has the overflow");
    (void)fcomplete(11u, TRUE);
    qcf = fqcf();
    FCHECK((UINT)FA.LastCompletedFence == last - 1u && qcf == last - 1u &&
           FA.RefusedFenceCompleted == (LONG)AGXW_REFUSED_FENCE_SLOTS,
           "after 11 the slotted ones count, never past the overflowed %u: %u (%u, counter %d)", last, last - 1u,
           (UINT)FA.LastCompletedFence, FA.RefusedFenceCompleted);
    fend();
}

/* F14: across the wrap. */
static void f10_wrap(void)
{
    UINT qcf;

    fbegin("f10_wrap", 0xfffffffdu);
    (void)fsubmit(0xfffffffeu, FM_ACCEPT);
    (void)fsubmit(0xffffffffu, FM_REFUSE);
    (void)fsubmit(0u, FM_REFUSE);
    (void)fsubmit(1u, FM_ACCEPT);
    qcf = fqcf();
    FCHECK(qcf == 0xfffffffdu, "QueryCurrentFence 0xfffffffd while 0xfffffffe runs (0x%x)", qcf);
    (void)fcomplete(0xfffffffeu, TRUE);
    FCHECK((UINT)FA.LastCompletedFence == 0u && FA.RefusedFenceCompleted == 2,
           "both refused count across the wrap: 0 (0x%x, %d)", (UINT)FA.LastCompletedFence,
           FA.RefusedFenceCompleted);
    (void)fcomplete(1u, TRUE);
    qcf = fqcf();
    FCHECK(qcf == 1u && freported(1u), "then 1 is reported: 1 (0x%x)", qcf);
    fend();
}

/* F15: a fence ID spent without a submit (a preemption request) before the refused one. */
static void f11_gap_predecessor(void)
{
    UINT qcf;

    fbegin("f11_gap_predecessor", 10u);
    (void)fsubmit(11u, FM_ACCEPT);
    (void)fcomplete(11u, TRUE);
    (void)fsubmit(13u, FM_REFUSE);   /* 12 never reached a submit DDI */
    qcf = fqcf();
    FCHECK(qcf == 13u && FA.RefusedFenceCompleted == 1, "13 counts at once; it does not wait for 12 (%u, %d)", qcf,
           FA.RefusedFenceCompleted);
    fend();
}

/* F16: the TDR drain gate's refusal. */
static void f12_drain_gate(void)
{
    NTSTATUS status;
    UINT qcf;

    fbegin("f12_drain_gate", 10u);
    fm.gate_closed = TRUE;
    status = fsubmit(11u, FM_ACCEPT);
    fm.gate_closed = FALSE;
    qcf = fqcf();
    FCHECK(status == STATUS_INVALID_PARAMETER && qcf == 11u && FA.RefusedFenceCompleted == 1,
           "the drain gate's refusal counts too: QueryCurrentFence 11 (0x%08x, %u, %d)", (unsigned)status, qcf,
           FA.RefusedFenceCompleted);
    fend();
}

/* F3, F16: a preempt-held submit accepted before; a held record not queued is a refusal. */
static void f13_held(void)
{
    NTSTATUS held, refused;
    UINT qcf;
    unsigned i;

    fbegin("f13_held", 10u);
    fm.preempt_closed = TRUE;
    held = fsubmit(11u, FM_ACCEPT);
    fm.held_enqueue_fail = TRUE;
    refused = fsubmit(12u, FM_ACCEPT);
    fm.held_enqueue_fail = FALSE;
    qcf = fqcf();
    FCHECK(held == STATUS_SUCCESS && refused == STATUS_INVALID_PARAMETER && qcf == 10u,
           "11 held (accepted), 12 refused; QueryCurrentFence stays 10 while 11 waits (0x%08x, 0x%08x, %u)",
           (unsigned)held, (unsigned)refused, qcf);
    fm.preempt_closed = FALSE;
    i = fm_find(11u);
    if (i != FM_FENCES)
        fm.f[i].kind = FM_GPU;   /* replayed */
    (void)fcomplete(11u, TRUE);
    FCHECK((UINT)FA.LastCompletedFence == 12u && FA.RefusedFenceCompleted == 1,
           "after the replayed 11, 12 counts (%u, %d)", (UINT)FA.LastCompletedFence, FA.RefusedFenceCompleted);
    fend();
}

/* F16: an internal status that is not the DDI's leaves as STATUS_INVALID_PARAMETER. */
static void f14_other_status(void)
{
    NTSTATUS status;
    UINT qcf;

    fbegin("f14_other_status", 10u);
    status = fsubmit(11u, FM_OTHER);
    qcf = fqcf();
    FCHECK(status == STATUS_INVALID_PARAMETER && qcf == 11u,
           "STATUS_NOT_SUPPORTED inside leaves the DDI as STATUS_INVALID_PARAMETER and counts (0x%08x, %u)",
           (unsigned)status, qcf);
    fend();
}

/* F17: a preempt delivered before the worker ran carries the refused fence. */
static void f15_preempt_snapshot(void)
{
    DXGKARGCB_NOTIFY_INTERRUPT_DATA data;
    NTSTATUS status;

    fbegin("f15_preempt_snapshot", 10u);
    (void)fsubmit(11u, FM_REFUSE);
    memset(&data, 0, sizeof(data));
    data.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
    data.DmaPreempted.PreemptionFenceId = 20u;
    status = AgxwCompletionSynchronize(&FA, &data, NULL);
    FCHECK(status == STATUS_SUCCESS && fm.preempted && fm.preempt_lcf == 11u,
           "DMA_PREEMPTED's LastCompletedFenceId is 11 (0x%08x, %u)", (unsigned)status, fm.preempt_lcf);
    fend();
}

/* F12: a boundary that is unusable for good does not re-arm the timer. */
static void f16_no_retry_storm(void)
{
    unsigned armed;
    UINT qcf;

    fbegin("f16_no_retry_storm", 10u);
    FA.DxgkInterfaceSize = 0u;
    (void)fsubmit(11u, FM_REFUSE);
    armed = fm.armed;
    fworker();
    FCHECK(fm.armed == armed && armed != 0u, "the worker's pass against an unusable boundary does not re-arm "
           "(armed %u -> %u)", armed, fm.armed);
    qcf = fqcf();
    FCHECK(qcf == 11u, "QueryCurrentFence still answers 11 (%u)", qcf);
    FA.DxgkInterfaceSize = (ULONG)sizeof(FA.DxgkInterface);
    fworker();
    FCHECK((UINT)FA.LastCompletedFence == 11u, "once usable, the worker counts it (%u)", (UINT)FA.LastCompletedFence);
    fend();
}

/* F18: a fence entering older than the newest that entered: covered, never early. */
static void f17_out_of_order_entry(void)
{
    UINT qcf;

    fbegin("f17_out_of_order_entry", 10u);
    (void)fsubmit(13u, FM_ACCEPT);
    (void)fsubmit(12u, FM_REFUSE);
    qcf = fqcf();
    FCHECK(qcf == 10u, "QueryCurrentFence stays 10 while 13 runs (%u)", qcf);
    (void)fcomplete(13u, TRUE);
    FCHECK((UINT)FA.LastCompletedFence == 13u && FA.RefusedFenceCompleted == 0 && FA.RefusedFenceCovered == 1,
           "13 covers 12; 12 is not counted completed (%u, %d, %d)", (UINT)FA.LastCompletedFence,
           FA.RefusedFenceCompleted, FA.RefusedFenceCovered);
    fend();
}

/* F20: the earlier fence faults; its fault is its terminal. */
static void f18_fault_terminal(void)
{
    UINT qcf;

    fbegin("f18_fault_terminal", 10u);
    (void)fsubmit(11u, FM_ACCEPT);
    (void)fsubmit(12u, FM_REFUSE);
    (void)fcomplete(11u, FALSE);
    qcf = fqcf();
    FCHECK(freported(11u) && qcf == 12u && FA.RefusedFenceCompleted == 1,
           "11's page fault is reported, then 12 counts (%u, %d)", qcf, FA.RefusedFenceCompleted);
    fend();
}

/* Every refusing exit of DxgkDdiSubmitCommandVirtual on the J813 (the
 * coordinator's addition to F16): one case each. Each refuses fence 12 at its
 * exit while 11 runs (12 must wait, then count in order), then fence 13 at
 * the same exit with nothing in flight (13 must count at once). Reason is
 * the journal reason that proves the exit was reached (0: the exit journals
 * nothing; the lift-off refusal must then not have been reached). The TDR
 * drain gate and the preempt-held record are f12 and f13; an inner status
 * that is not the DDI's is f14. */
enum fexit { E_LIFT_OFF, E_MARKED, E_PAGING_POISONED, E_COMPLETION_POISONED, E_MAILBOX_POISONED, E_STOPPING,
             E_NOT_STARTED, E_ARGUMENTS, E_CONTEXT, E_PRIVATE_DATA, E_VM_NOT_PUBLISHED, E_DMA_FETCH, E_LOST };
static unsigned fjournal_reason(USHORT Reason)
{
    unsigned n = 0;

    for (unsigned i = 0; i < fm.nj; i++)
        n += fm.j[i].ddi == AGXW_G17_DDI_SUBMIT && fm.j[i].reason == Reason;
    return n;
}
static LONG fno_producer_refused(void)
{
    LONG n = 0;

    for (unsigned k = 0; k < AGXW_UNIFIED_NP_KINDS; k++)
        n += FA.J813NoProducerRefused[k];
    return n;
}
static NTSTATUS fexit_submit(enum fexit Exit, UINT Fence)
{
    DXGKARG_SUBMITCOMMANDVIRTUAL s;

    fpacket(&s, Fence);
    if (Exit == E_ARGUMENTS)
        s.NodeOrdinal = AGXW_NODE_COUNT;   /* AgxwSubmitArgumentsValidate: out-of-range node */
    return fsend(&s, Exit == E_LIFT_OFF ? FM_REFUSE : FM_ACCEPT);
}
static void fexit_case(const char *Name, enum fexit Exit, USHORT Reason)
{
    NTSTATUS status;
    unsigned before;
    UINT qcf;

    fbegin(Name, 10u);
    (void)fsubmit(11u, FM_ACCEPT);
    switch (Exit) {
    case E_MARKED: fm.exit = FX_MARKED; break;
    case E_PAGING_POISONED: FA.PagingPoisoned = 1; break;
    case E_COMPLETION_POISONED: FA.CompletionPoisoned = 1; break;
    case E_MAILBOX_POISONED: FA.MailboxPoisoned = 1; break;
    case E_STOPPING: FA.Stopping = TRUE; break;
    case E_NOT_STARTED: FA.FirmwareBooted = FALSE; break;
    case E_CONTEXT: fm.exit = FX_CONTEXT; break;
    case E_PRIVATE_DATA: fm.exit = FX_PRIVATE; break;
    case E_VM_NOT_PUBLISHED: fm.exit = FX_VM; break;
    case E_DMA_FETCH: fm.exit = FX_DMA; break;
    case E_LOST: fm.exit = FX_LOST; break;
    default: break;
    }
    before = Reason != 0u ? fjournal_reason(Reason) : 0u;
    status = fexit_submit(Exit, 12u);
    FCHECK(status == STATUS_INVALID_PARAMETER &&
           (Reason != 0u ? fjournal_reason(Reason) > before : fno_producer_refused() == 0),
           "refused at this exit: STATUS_INVALID_PARAMETER, %s (0x%08x)",
           Reason != 0u ? "its journal entry written" : "before the lift-off refusal", (unsigned)status);
    qcf = fqcf();
    FCHECK(qcf == 10u && FA.RefusedFenceCompleted == 0, "12 waits while 11 runs: QueryCurrentFence 10 (%u, %d)",
           qcf, FA.RefusedFenceCompleted);
    (void)fcomplete(11u, TRUE);
    qcf = fqcf();
    FCHECK(freported(11u) && !flast_subsumed && (UINT)FA.LastCompletedFence == 12u && qcf == 12u &&
           FA.RefusedFenceCompleted == 1,
           "11 is reported, then 12 counts in order: 12 (%u, %u, %d)", (UINT)FA.LastCompletedFence, qcf,
           FA.RefusedFenceCompleted);
    status = fexit_submit(Exit, 13u);
    qcf = fqcf();
    FCHECK(status == STATUS_INVALID_PARAMETER && qcf == 13u && FA.RefusedFenceCompleted == 2 && !freported(13u),
           "the same exit with nothing in flight: 13 counts at once (0x%08x, %u, %d)", (unsigned)status, qcf,
           FA.RefusedFenceCompleted);
    fend();
}

/* F25: a late completion for a refused fence (a job, pending entry or fence
 * record an exit left behind). It reaches the completion boundary while the
 * fence waits for its predecessor, and again after the fence counted. Neither
 * is sent to dxgkrnl: both are answered as subsumed, so the producer retires
 * them. Neither moves the notion: the fence still counts once, in order. The
 * silenced one is counted and journalled. */
static void g1_late_completion_silenced(void)
{
    NTSTATUS status;
    ULONG64 detail = 0u;
    unsigned reports;
    UINT qcf;

    fbegin("g1_late_completion_silenced", 10u);
    (void)fsubmit(11u, FM_ACCEPT);
    (void)fsubmit(12u, FM_REFUSE);
    reports = fm.nreports;
    status = fcomplete(12u, TRUE);
    qcf = fqcf();
    FCHECK(status == STATUS_SUCCESS && flast_subsumed && fm.nreports == reports && !freported(12u) &&
           (UINT)FA.LastCompletedFence == 10u && qcf == 10u,
           "a late completion of 12 while 11 runs: not sent, retired as subsumed, the notion stays 10 "
           "(0x%08x, subsumed %d, %u, %u)", (unsigned)status, flast_subsumed, (UINT)FA.LastCompletedFence, qcf);
    FCHECK(FA.RefusedFenceLateSilenced == 1 &&
           fjournal(AGXW_G17_DDI_NOTIFY, AGXW_REFUSED_FENCE_JOURNAL_SILENCED, &detail) >= 0 &&
           detail == (((ULONG64)1u << 32) | 12u),
           "the silenced completion is counted and journalled: count 1, fence 12 (%d, 0x%llx)",
           FA.RefusedFenceLateSilenced, (unsigned long long)detail);
    (void)fcomplete(11u, TRUE);
    qcf = fqcf();
    FCHECK(freported(11u) && (UINT)FA.LastCompletedFence == 12u && qcf == 12u && FA.RefusedFenceCompleted == 1,
           "then 11 is reported and 12 counts once, in order (%u, %u, %d)", (UINT)FA.LastCompletedFence, qcf,
           FA.RefusedFenceCompleted);
    (void)fsubmit(13u, FM_REFUSE);
    (void)fqcf();
    reports = fm.nreports;
    status = fcomplete(13u, TRUE);
    FCHECK(status == STATUS_SUCCESS && flast_subsumed && fm.nreports == reports && !freported(13u) &&
           (UINT)FA.LastCompletedFence == 13u && FA.RefusedFenceCompleted == 2,
           "a late completion of 13 after it counted: not sent, the notion stays 13, counted once (%u, %d)",
           (UINT)FA.LastCompletedFence, FA.RefusedFenceCompleted);
    fend();
}

/* Boot 2's cases (fence-cases-boot2.c, FAILURE-MODES-boot2-fence.md R). */
#define BOOT2_FENCE_CASES
#include "fence-cases-boot2.c"

#ifdef AGXW_SUBMIT_HEAP_WAIT_BUDGET_100NS
static void fheap_pressure(void)
{
    DXGKARG_SUBMITCOMMANDVIRTUAL packet;
    NTSTATUS status;

    fbegin("heap_retry", 10u);
    fm.heap_blocked = 1u;
    status = fsubmit(11u, FM_ACCEPT);
    FCHECK(status == STATUS_SUCCESS && fm.heap_waits == 1u &&
           FA.LastCompletedFence == 10u && !freported(11u),
           "retry accepts the original fence without completing it early");
    status = fcomplete(11u, TRUE);
    FCHECK(NT_SUCCESS(status) && freported(11u), "normal GPU completion after retry");
    fend();

    fbegin("heap_worker", 10u);
    fpacket(&packet, 11u);
    fm.heap_blocked = 1u;
    status = AgxwSubmitRun(&FA, &packet, TRUE);
    FCHECK(status == STATUS_WORKING_SET_QUOTA && !fm.heap_waits && !fm.nf,
           "worker retains the packet without blocking its own completion drain");
    fend();

    fbegin("heap_timeout", 10u);
    fm.heap_blocked = UINT32_MAX;
    status = fsubmit(11u, FM_ACCEPT);
    FCHECK(status == STATUS_INVALID_PARAMETER && fm.elapsed == AGXW_SUBMIT_HEAP_WAIT_BUDGET_100NS &&
           !freported(11u), "permanent pressure reaches the normal bounded refusal");
    fend();

    fbegin("heap_stop", 10u);
    fm.heap_blocked = 1u;
    fm.stop_on_wait = TRUE;
    status = fsubmit(11u, FM_ACCEPT);
    FCHECK(status == STATUS_INVALID_PARAMETER && fm.heap_waits == 1u && !freported(11u),
           "stop during retirement wait prevents resubmission");
    fend();

    fbegin("heap_preempt", 10u);
    fm.heap_blocked = 1u;
    fm.preempt_on_wait = TRUE;
    status = fsubmit(11u, FM_ACCEPT);
    FCHECK(status == STATUS_SUCCESS && fm.heap_waits == 1u &&
           FA.RefusedFenceSeen == 0 && FA.LastCompletedFence == 10u && !freported(11u),
           "routine preemption during heap wait exits cleanly without refusing the fence");
    fm.preempt_on_wait = FALSE;
    fm.preempt_closed = FALSE;
    status = fresubmit(11u, FM_ACCEPT);
    FCHECK(status == STATUS_SUCCESS && !freported(11u),
           "resubmission after preemption accepts cleanly");
    status = fcomplete(11u, TRUE);
    FCHECK(NT_SUCCESS(status) && freported(11u),
           "resubmitted fence completes normally on GPU");
    fend();
}
#endif

#ifdef HARNESS_HELD_WRITE
/* A flip waits for writes to its image that were handed over before it and are
 * still on a software list, and for nothing else. */
static void fheld_write_orders_flip(void)
{
    int image, other;
    AGXW_HELD_WRITE before = { .SubmissionFenceId = 11u, .Count = 2u, .Targets = { &other, &image } };
    AGXW_HELD_WRITE after = { .SubmissionFenceId = 12u, .Count = 1u, .Targets = { &image } };
    AGXW_HELD_WRITE replay = { .SubmissionFenceId = 11u, .Count = 1u, .Targets = { &image } };
    AGXW_HELD_WRITE unlinked = { 0 };

    fbegin("held_write", 10u);
    InitializeListHead(&FA.HeldWriteList);
    fm_flip_wakes = 0u;
    FA.DisplayFlipGeneration = 5;
    AgxwSubmitHeldWriteInsert(&FA, &before);
    FA.DisplayFlipGeneration = 6; /* the flip under test */
    AgxwSubmitHeldWriteInsert(&FA, &after);
    FCHECK(AgxwSubmitHeldWritePrecedesFlip(&FA, &image, 6u), "a queued earlier write holds the flip");
    FCHECK(!AgxwSubmitHeldWritePrecedesFlip(&FA, &fcase, 6u), "a flip of another image passes");
    FCHECK(!AgxwSubmitHeldWritePrecedesFlip(&FA, &image, 5u), "an older flip passes");

    FA.DisplayFlipGeneration = 9;
    AgxwSubmitHeldWriteInsert(&FA, &replay);
    AgxwSubmitHeldWriteUnlink(&before);
    FCHECK(fm_flip_wakes == 1u, "a packet that leaves the list wakes the flip worker");
    FCHECK(AgxwSubmitHeldWritePrecedesFlip(&FA, &image, 6u), "a replayed packet keeps its first position");
    AgxwSubmitHeldWriteUnlink(&replay);
    FCHECK(!AgxwSubmitHeldWritePrecedesFlip(&FA, &image, 6u), "a later write never holds the flip");
    AgxwSubmitHeldWriteUnlink(&after);
    AgxwSubmitHeldWriteUnlink(&after);
    AgxwSubmitHeldWriteUnlink(&unlinked);
    FCHECK(fm_flip_wakes == 3u && FA.HeldWriteList.Flink == &FA.HeldWriteList,
           "the list empties; a packet that names no image or already left does nothing");
    fend();
}
#endif

int main(void)
{
#ifdef AGXW_SUBMIT_HEAP_WAIT_BUDGET_100NS
    fheap_pressure();
#endif
#ifdef HARNESS_HELD_WRITE
    fheld_write_orders_flip();
#endif
    f1_refused_idle();
    f2_refused_behind_inflight();
    f2b_refused_behind_paging();
    f3_two_refused();
    f4_lower_completion_after_refused();
    f5_counter();
    f6_covered();
    f7_repeated();
    f8_busy_boundary();
    f9_overflow();
    f10_wrap();
    f11_gap_predecessor();
    f12_drain_gate();
    f13_held();
    f14_other_status();
    f15_preempt_snapshot();
    f16_no_retry_storm();
    f17_out_of_order_entry();
    f18_fault_terminal();
    fexit_case("e1_lift_off", E_LIFT_OFF, AGXW_G17_REASON_NO_PRODUCER);
    fexit_case("e2_marked_process", E_MARKED, AGXW_G17_REASON_BINDS_DROPPED);
    fexit_case("e3_paging_poisoned", E_PAGING_POISONED, 0u);
    fexit_case("e4_completion_poisoned", E_COMPLETION_POISONED, 0u);
    fexit_case("e5_mailbox_poisoned", E_MAILBOX_POISONED, 0u);
    fexit_case("e6_stop_gate_stopping", E_STOPPING, 0u);
    fexit_case("e7_stop_gate_not_ready", E_NOT_STARTED, 0u);
    fexit_case("e8_malformed_arguments", E_ARGUMENTS, 0u);
    fexit_case("e9_context_unresolved", E_CONTEXT, AGXW_G17_REASON_CONTEXT);
    fexit_case("e10_private_data", E_PRIVATE_DATA, AGXW_G17_REASON_PRIVATE_DATA);
    fexit_case("e11_vm_not_published", E_VM_NOT_PUBLISHED, AGXW_G17_REASON_VM_NOT_PUBLISHED);
    fexit_case("e12_dma_fetch", E_DMA_FETCH, AGXW_G17_REASON_DMA_FETCH);
    fexit_case("e13_session_lost", E_LOST, AGXW_G17_REASON_LOST);
    g1_late_completion_silenced();
    boot2_fence_cases();
    printf("FENCE END failures=%u\n", ffails);
    return 0;
}
