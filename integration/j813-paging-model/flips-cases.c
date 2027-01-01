/* SPDX-License-Identifier: MIT
 *
 * The fifth program, flips (item 178-flips; FAILURE-MODES-178-flips.md): the
 * REAL flip DDIs of km/AppleAgxWddmDisplay.c driven through what boot 178
 * sends them. Every DDI call runs at DIRQL, as dxgkrnl calls a FlipOnVSyncMmIo
 * driver: DxgkDdiSetVidPnSourceAddress, MPO3 and its plane-off. The stop is the
 * real AgxwQuiesceDisplayFlip, RemoveDevice the real AgxwFinalizeDisplayFlip,
 * the vblank the real AgxwDisplayVsyncWorker. What dxgkrnl receives is the
 * model's record of DxgkCbNotifyInterrupt; what the end-of-boot read finds is
 * the model's driver key (value AgxwFlipDropsV1).
 * Output: "PASS|FAIL <rule> <case>: ...", "FLIPS END" last (rules: see 178-flipswitch below).
 */
static AGXW_ADAPTER *A;
static struct agxw_hardware_profile fprof;
static unsigned ffails;
static const char *fcase;
static const char *frule = "FLIPS"; /* 178-flipswitch: FLIPS (on), FLIPS-B2 (on, boot 2's red), FLIPS-OFF (off) */

#define FCHECK(cond, ...) do {                                                  \
        printf("%s %s %s: ", (cond) ? "PASS" : "FAIL", frule, fcase);          \
        printf(__VA_ARGS__);                                                    \
        printf("\n");                                                           \
        if (!(cond)) ffails++;                                                  \
    } while (0)

/* AgxwFlipDropsV1, as the fix writes it (20 little-endian 32-bit words). */
enum { R_MAGIC, R_VERSION, R_SIZE, R_WRITES, R_STOPPED, R_CLOSED, R_POISONED, R_NO_SLOT, R_NULL_ALLOCATION,
       R_LAST_POISON_REASON, R_LAST_POISON_STATUS, R_LAST_REASON, R_QUEUED, R_OVERFLOW, R_REPORTED, R_UNLISTENED,
       R_PLANE_OFF, R_CLEARED_AT_STOP, R_VSYNC_REFUSED_POISONED, R_VSYNC_REFUSED_OWED, R_WORDS };
#define FLIP_DROP_MAGIC 0x31445046u /* 'FPD1' */
static uint32_t rec[R_WORDS];
static int rec_ok;
static unsigned rec_writes;

static int read_record(void)
{
    ULONG size = 0;
    const uint8_t *r = model_reg("AgxwFlipDropsV1", &size, &rec_writes);
    memset(rec, 0, sizeof(rec));
    rec_ok = r != NULL && size == R_WORDS * 4u;
    if (rec_ok)
        memcpy(rec, r, sizeof(rec));
    rec_ok = rec_ok && rec[R_MAGIC] == FLIP_DROP_MAGIC && rec[R_VERSION] == 1u && rec[R_SIZE] == R_WORDS * 4u;
    return rec_ok;
}

static HANDLE falloc(unsigned k)
{
    FA[k].live = 1;
    FA[k].width = 3024;
    FA[k].height = 1964;
    FA[k].format = D3DDDIFMT_A8R8G8B8;
    return (HANDLE)&FA[k];
}
static LONG64 faddr(unsigned k) { return 0x40000 + (LONG64)k * 0x1000000; }

/* AddDevice's real initialization, then the state AgxwStartDisplayFlip's
 * publication leaves (OpenPublication: poison clear, the gate open), the
 * display started, and dxgkrnl's vsync enabled for the legacy and MPO2
 * types. The scan-out mode stays OFFLINE, so the stop takes no DCP path. */
static void fstart(void)
{
    M.irql = PASSIVE_LEVEL;
    AgxwInitializeDisplayFlip(A);
    A->DisplayFlipPoisoned = 0;
    A->DisplayFlipLastStatus = STATUS_SUCCESS;
    A->DisplayFlipPublicationGate = 0;
    A->DisplayStarted = TRUE;
    A->Started = TRUE;
    A->DisplayVsyncEnabled = 1;
    A->DisplayVsyncLegacyEnabled = 1;
    A->DisplayVsyncMpo2Enabled = 1;
}

static void fbegin(const char *name)
{
    fcase = name;
    if (A == NULL)
        A = calloc(1, sizeof(*A));
    memset(A, 0, sizeof(*A));
    memset(&M, 0, sizeof(M));
    memset(FA, 0, sizeof(FA));
    fprof.id = AGXW_PROFILE_J813;
    A->HardwareProfile = &fprof;
    A->StartMode = AGXW_START_MODE_FULL;
    A->J813UnifiedResourcesReady = TRUE;
    A->PhysicalDeviceObject = (PDEVICE_OBJECT)(uintptr_t)0x5d00u;
    A->DxgkInterfaceSize = (ULONG)sizeof(A->DxgkInterface);
    A->DxgkInterface.DeviceHandle = (HANDLE)(uintptr_t)0xd0u;
    A->DxgkInterface.DxgkCbNotifyInterrupt = ModelNotifyInterrupt;
    A->DxgkInterface.DxgkCbQueueDpc = ModelQueueDpc;
    A->DxgkInterface.DxgkCbSynchronizeExecution = ModelSynchronize;
    A->DisplayScanoutCaps.width = 3024u;
    A->DisplayScanoutCaps.height = 1964u;
    /* The DCP: every call is counted (a vblank for a drop touches no device). */
    A->DisplayScanoutInterface.InterfaceHeader.Context = A;
    A->DisplayScanoutInterface.QueryScanoutCaps = DcpCaps;
    A->DisplayScanoutInterface.MapScanout = DcpMap;
    A->DisplayScanoutInterface.PresentScanout = DcpPresent;
    A->DisplayScanoutInterface.UnmapScanout = DcpUnmap;
    A->DisplayScanoutInterface.RegisterPresentCompletion = DcpRegister;
    A->DisplayScanoutInterface.QuerySurfaceRetired = DcpRetired;
    fstart();
}

/* DxgkDdiSetVidPnSourceAddress, at DIRQL. */
static NTSTATUS flip_args(DXGKARG_SETVIDPNSOURCEADDRESS *args)
{
    NTSTATUS st;
    M.irql = HARNESS_DIRQL;
    st = AgxwSetVidPnSourceAddress(A, args);
    M.irql = PASSIVE_LEVEL;
    return st;
}
static void flip_init(DXGKARG_SETVIDPNSOURCEADDRESS *args, HANDLE allocation, LONG64 address, UINT flags)
{
    memset(args, 0, sizeof(*args));
    args->VidPnSourceId = APPLE_DISPLAY_VIDPN_SOURCE_ID;
    args->PrimarySegment = 1;
    args->PrimaryAddress.QuadPart = address;
    args->hAllocation = allocation;
    args->ContextCount = 1;
    args->Flags.Value = flags;
}
static NTSTATUS flip(HANDLE allocation, LONG64 address, UINT flags)
{
    DXGKARG_SETVIDPNSOURCEADDRESS args;
    flip_init(&args, allocation, address, flags);
    return flip_args(&args);
}

/* DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3, one full-mode plane, at
 * DIRQL; Enabled FALSE is the plane-off. */
static NTSTATUS mpo3(HANDLE allocation, LONG64 address, ULONG64 present_id, BOOLEAN enabled, UINT extra_input)
{
    DXGK_PRIMARYCONTEXTDATA ctx, *pctx = &ctx;
    DXGK_MULTIPLANE_OVERLAY_PLANE3 plane, *pplane = &plane;
    DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY3 args;
    const RECT full = {0, 0, 3024, 1964};
    NTSTATUS st;

    memset(&ctx, 0, sizeof(ctx));
    memset(&plane, 0, sizeof(plane));
    memset(&args, 0, sizeof(args));
    ctx.hAllocation = allocation;
    ctx.SegmentId = 1;
    ctx.SegmentAddress.QuadPart = address;
    plane.PresentId = present_id;
    plane.InputFlags.Enabled = enabled ? 1u : 0u;
    plane.InputFlags.FlipOnNextVSync = 1u;
    plane.InputFlags.Value |= extra_input;
    plane.MaxImmediateFlipLine = -1;
    plane.ContextCount = 1;
    plane.ppContextData = &pctx;
    plane.PlaneAttributes.SrcRect = full;
    plane.PlaneAttributes.DstRect = full;
    plane.PlaneAttributes.ClipRect = full;
    plane.PlaneAttributes.Rotation = D3DDDI_ROTATION_IDENTITY;
    plane.PlaneAttributes.ColorSpaceType = D3DDDI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    args.VidPnSourceId = APPLE_DISPLAY_VIDPN_SOURCE_ID;
    args.PlaneCount = 1;
    args.ppPlanes = &pplane;
    M.irql = HARNESS_DIRQL;
    st = AgxwSetVidPnSourceAddressWithMultiPlaneOverlay3(A, &args);
    M.irql = PASSIVE_LEVEL;
    return st;
}

/* DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay (the base revision), one
 * full-mode plane, at DIRQL; Enabled FALSE is the base plane-off. */
static NTSTATUS mpo_base(HANDLE allocation, LONG64 address, BOOLEAN enabled)
{
    DXGK_MULTIPLANE_OVERLAY_PLANE plane;
    DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY args;
    const RECT full = {0, 0, 3024, 1964};
    NTSTATUS st;

    memset(&plane, 0, sizeof(plane));
    memset(&args, 0, sizeof(args));
    plane.Enabled = enabled;
    plane.hAllocation = allocation;
    plane.AllocationSegment = 1;
    plane.AllocationAddress.QuadPart = address;
    plane.PlaneAttributes.SrcRect = full;
    plane.PlaneAttributes.DstRect = full;
    plane.PlaneAttributes.ClipRect = full;
    plane.PlaneAttributes.Rotation = D3DDDI_ROTATION_IDENTITY;
    args.VidPnSourceId = APPLE_DISPLAY_VIDPN_SOURCE_ID;
    args.Flags.Value = 0x04u;
    args.PlaneCount = 1;
    args.pPlanes = &plane;
    M.irql = HARNESS_DIRQL;
    st = AgxwSetVidPnSourceAddressWithMultiPlaneOverlay(A, &args);
    M.irql = PASSIVE_LEVEL;
    return st;
}

/* One vblank: the work item the vsync timer queues (PASSIVE). */
static void vblank(void)
{
    M.irql = PASSIVE_LEVEL;
    (VOID)InterlockedExchange(&A->DisplayVsyncWorkQueued, 1);
    AgxwDisplayVsyncWorker(A);
}
static void vblanks(unsigned n) { while (n--) vblank(); }

static unsigned reports(int type, int64_t value)
{
    unsigned n = 0;
    for (unsigned i = 0; i < M.report_n; i++)
        if (M.report[i].type == type && M.report[i].value == value) n++;
    return n;
}
/* Index of the first report of (type, value), or -1. */
static int first_report(int type, int64_t value)
{
    for (unsigned i = 0; i < M.report_n; i++)
        if (M.report[i].type == type && M.report[i].value == value) return (int)i;
    return -1;
}
static int only_legacy(int64_t value)
{
    for (unsigned i = 0; i < M.report_n; i++)
        if (M.report[i].type != REPORT_LEGACY || M.report[i].value != value) return 0;
    return M.report_n != 0;
}
static unsigned busy_slots(void)
{
    unsigned n = 0;
    for (unsigned k = 0; k < AGXW_DISPLAY_FLIP_SLOT_COUNT; k++)
        n += A->DisplayFlipSlots[k].Busy != 0;
    return n;
}
static LONG refs_total(void)
{
    LONG n = 0;
    for (unsigned k = 0; k < 16u; k++) n += FA[k].refs;
    return n;
}
static LONG gate_count(void) { return A->DisplayFlipPublicationGate & AGXW_DISPLAY_PUBLICATION_COUNT_MASK; }

/* What the flip worker's completion drain does for the queued flip in slot k
 * once DCP confirms it: latch its address as the cookie, then release the
 * slot and its reference. */
static void complete_slot(unsigned k)
{
    PAGXW_DISPLAY_FLIP_SLOT slot = &A->DisplayFlipSlots[k];
    HANDLE allocation = slot->View.Allocation;

    A->DisplayFlipDisplayedAddress = slot->PrimaryAddress.QuadPart;
    A->DisplayFlipDisplayedAddressValid = 1;
    A->DisplayFlipCompletedGeneration = (LONG64)slot->Generation;
    AgxwDisplayReleaseFlipSlot(A, slot);
    if (allocation != NULL) AgxwDereferenceDisplayAllocation(A, allocation);
}

/* The completion drain for an MPO flip in slot k (Display.c, the D590's
 * drain): the completed generation, the cookie for an enabled plane, the
 * slot released, then the MPO state published (AgxwDisplayPublishLatchedMpoState,
 * the real one: an MPO3 PresentId is notified at once or pended). */
static void publish_latched_mpo(PAGXW_ADAPTER adapter, const AGXW_DISPLAY_MPO_STATE *state,
                                ULONG64 gen, ULONG flags)
{
#if defined(HARNESS_MPO_LATCH_ARGS) && HARNESS_MPO_LATCH_ARGS == 4
    (VOID)AgxwDisplayPublishLatchedMpoState(adapter, state, gen, flags);
#else
    (void)gen; (void)flags;
    AgxwDisplayPublishLatchedMpoState(adapter, state);
#endif
}

static void complete_slot_mpo(unsigned k)
{
    PAGXW_DISPLAY_FLIP_SLOT slot = &A->DisplayFlipSlots[k];
    AGXW_DISPLAY_MPO_STATE state = A->DisplayMpoFlipStates[k];
    HANDLE allocation = slot->View.Allocation;
    ULONG64 gen = slot->Generation;
    ULONG flags = A->DisplayFlipSlotSetAddressFlags[k];

    A->DisplayFlipCompletedGeneration = (LONG64)gen;
    if (state.Kind == AGXW_DISPLAY_MPO_NONE || state.Enabled) {
        A->DisplayFlipDisplayedAddress = slot->PrimaryAddress.QuadPart;
        A->DisplayFlipDisplayedAddressValid = 1;
    }
    AgxwDisplayReleaseFlipSlot(A, slot);
    if (allocation != NULL) AgxwDereferenceDisplayAllocation(A, allocation);
    M.irql = PASSIVE_LEVEL;
    publish_latched_mpo(A, &state, gen, flags);
}
static unsigned mpo2_sequence(uint64_t *out, unsigned max)
{
    unsigned n = 0;
    for (unsigned i = 0; i < M.report_n && n < max; i++)
        if (M.report[i].type == REPORT_MPO2) out[n++] = (uint64_t)M.report[i].value;
    return n;
}

/* The stop (every StopDevice runs it), then the record as written. */
static NTSTATUS stop(void)
{
    NTSTATUS st;
    M.irql = PASSIVE_LEVEL;
    st = AgxwQuiesceDisplayFlip(A);
    read_record();
    return st;
}

/* A poison setter's state, as it leaves the adapter (Display.c line numbers at a254ea6f). */
struct poison_setter { const char *name; LONG reason; NTSTATUS last; LONG overflow; };
static const struct poison_setter setters[] = {
    {"f3a_poisoned_1953_completion_overflow", AGXW_FLIP_POISON_NO_SLOT, STATUS_SUCCESS, 1},
    {"f3b_poisoned_2772_abandoned_swap", AGXW_FLIP_POISON_INCOMPAT, STATUS_INVALID_DEVICE_STATE, 0},
    {"f3c_poisoned_2789_not_completed", AGXW_FLIP_POISON_NOT_COMPLETED, STATUS_GRAPHICS_GPU_EXCEPTION_ON_DEVICE, 0},
    /* 3915 sets no reason: the start left RESET (the initializer's). */
    {"f3d_poisoned_3915_protocol_error", -1, STATUS_DEVICE_PROTOCOL_ERROR, 0},
    {"f3e_poisoned_4209_power_wake", AGXW_FLIP_POISON_OTHER, STATUS_SUCCESS, 0},
};
static void poison(const struct poison_setter *s)
{
    A->DisplayFlipPoisoned = 1;
    if (s->reason >= 0) A->DisplayFlipPoisonReason = s->reason;
    if (s->last != STATUS_SUCCESS) A->DisplayFlipLastStatus = s->last;
    if (s->overflow) A->DisplayCompletionOverflow = 1;
}

static void case_ordinary(void)
{
    fbegin("f1_ordinary_flip_unchanged");
    HANDLE p = falloc(0);
    NTSTATUS st = flip(p, faddr(0), 0x04u);
    PAGXW_DISPLAY_FLIP_SLOT s = &A->DisplayFlipSlots[0];
    FCHECK(st == STATUS_SUCCESS && busy_slots() == 1u && s->Ready == AGXW_DISPLAY_FLIP_READY && s->View.Allocation == p &&
           s->PrimaryAddress.QuadPart == faddr(0) && s->Generation == 1u && FA[0].refs == 1 &&
           A->DisplayFlipSlotSetAddressFlags[0] == (0x04u | AGXW_DISPLAY_FLIP_FLAG_FROM_SET_ADDRESS),
           "a FlipOnNextVSync flip is queued as before: one READY slot with its view, address, generation 1 and "
           "flags 0x04|FROM_SET_ADDRESS, one reference (status %08x)", (unsigned)st);
    FCHECK(A->DisplayResyncAllocation == p && A->DisplayResyncAddress == faddr(0) &&
           A->DisplaySetAddressAcceptedGeneration == 1 && A->DisplaySetAddressAcceptedCount == 1 &&
           A->DisplaySetAddressRejectedCount == 0 && A->SetAddressTrace.SetAddressStatus == STATUS_SUCCESS &&
           A->SetAddressTrace.SetAddressRejectReason == AGXW_SET_ADDRESS_ACCEPTED && M.service_requests == 1u &&
           gate_count() == 0 && M.violations == 0u,
           "its side effects are unchanged: the resync capture, the accepted generation and count, the trace "
           "(ACCEPTED), one service request, the gate's count back to 0");
    NTSTATUS st3 = mpo3(falloc(1), faddr(1), 0x55u, TRUE, 0u);
    PAGXW_DISPLAY_MPO_STATE ms = &A->DisplayMpoFlipStates[1];
    FCHECK(st3 == STATUS_SUCCESS && busy_slots() == 2u && A->DisplayFlipSlots[1].Ready == AGXW_DISPLAY_FLIP_READY &&
           ms->Kind == AGXW_DISPLAY_MPO3 && ms->PresentId == 0x55u && FA[1].refs == 1,
           "an MPO3 flip is queued as before, its PresentId with it (status %08x)", (unsigned)st3);
    NTSTATUS q = stop();
    FCHECK(q == STATUS_SUCCESS && busy_slots() == 0u && refs_total() == 0,
           "the stop releases both queued flips and their references");
}

static void case_after_quiesce(void)
{
    fbegin("f2_flip_after_quiesce_dropped");
    HANDLE p = falloc(0), p1 = falloc(1);
    M.irql = PASSIVE_LEVEL;
    NTSTATUS q = AgxwQuiesceDisplayFlip(A);
    NTSTATUS s1 = flip(p, faddr(0), 0x04u);
    NTSTATUS s2 = mpo3(p1, faddr(1), 0x91u, TRUE, 0u);
    NTSTATUS s3 = mpo3(NULL, 0, 0x92u, FALSE, 0u);
    FCHECK(q == STATUS_SUCCESS && s1 == STATUS_SUCCESS && s2 == STATUS_SUCCESS && s3 == STATUS_SUCCESS,
           "after the quiesce (publication closed, poisoned STOP) a legacy flip, an MPO3 flip and an MPO3 plane-off "
           "each return success (statuses %08x %08x %08x)", (unsigned)s1, (unsigned)s2, (unsigned)s3);
    FCHECK(busy_slots() == 0u && refs_total() == 0 && gate_count() == 0 &&
           (A->DisplayFlipPublicationGate & AGXW_DISPLAY_PUBLICATION_CLOSED) != 0 && M.service_requests == 0u,
           "each is dropped: no slot, no reference kept, the closed gate's count still 0, no service request");
    FCHECK(A->SetAddressTrace.SetAddressStatus == STATUS_SUCCESS &&
           A->SetAddressTrace.SetAddressRejectReason == AGXW_SET_ADDRESS_PUBLICATION_CLOSED &&
           A->DisplaySetAddressRejectedCount == 0,
           "the trace names the case (PUBLICATION_CLOSED) with status SUCCESS; nothing is counted rejected "
           "(status %08x reason %ld rejected %ld)", (unsigned)A->SetAddressTrace.SetAddressStatus,
           (long)A->SetAddressTrace.SetAddressRejectReason, (long)A->DisplaySetAddressRejectedCount);
    A->DisplayStarted = FALSE; /* the end of the stop (AppleAgxWddm.c) */
    M.stopped = 1;
    NTSTATUS s4 = flip(p, faddr(0), 0x04u);
    FCHECK(s4 == STATUS_SUCCESS && busy_slots() == 0u && refs_total() == 0,
           "after the stop (DisplayStarted clear) a flip returns success and is dropped (status %08x)", (unsigned)s4);
    vblanks(3);
    FCHECK(M.notifies == 0u && M.notify_after_stop == 0u,
           "no completion is reported after the stop: vsync is off, and a stopped adapter has no following "
           "vertical sync to report it in (%u notifications)", M.notifies);
    M.irql = PASSIVE_LEVEL;
    AgxwFinalizeDisplayFlip(A); /* RemoveDevice */
    read_record();
    FCHECK(rec_ok && rec[R_CLOSED] == 3u && rec[R_STOPPED] == 1u && rec[R_PLANE_OFF] == 1u && rec[R_REPORTED] == 0u &&
           rec[R_LAST_REASON] == AGXW_SET_ADDRESS_DISPLAY_STOPPED,
           "RemoveDevice writes AgxwFlipDropsV1 with every drop: publication closed 3 (legacy, MPO3, plane-off), "
           "display stopped 1, plane-off 1, none reported (record %s, closed %u stopped %u)",
           rec_ok ? "present" : "absent", rec[R_CLOSED], rec[R_STOPPED]);
    FCHECK(rec_ok && M.reg_flushes >= 1u && M.violations == 0u,
           "the record is flushed, at PASSIVE; nothing touched the registry at DIRQL (violations %u)", M.violations);
}

static void case_poisoned(const struct poison_setter *s)
{
    fbegin(s->name);
    A->DisplayFlipDisplayedAddress = faddr(0); /* a flip completed before the poison */
    A->DisplayFlipDisplayedAddressValid = 1;
    LONG reason_before = A->DisplayFlipPoisonReason;
    poison(s);
    NTSTATUS st = flip(falloc(1), faddr(1), 0x04u);
    FCHECK(st == STATUS_SUCCESS && busy_slots() == 0u && refs_total() == 0 && gate_count() == 0 && M.service_requests == 0u,
           "poisoned: the flip returns success and is dropped (no slot, no reference, the gate balanced; status %08x)",
           (unsigned)st);
    FCHECK(A->SetAddressTrace.SetAddressStatus == STATUS_SUCCESS &&
           A->SetAddressTrace.SetAddressRejectReason == AGXW_SET_ADDRESS_POISONED && A->DisplaySetAddressRejectedCount == 0,
           "the trace names the case (POISONED) with status SUCCESS; nothing counted rejected");
    vblank();
    FCHECK(reports(REPORT_LEGACY, faddr(1)) == 1u && M.report_n == 1u,
           "the next vblank reports the dropped flip's address once (CRTC_VSYNC, the cookie dxgkrnl retires it by), "
           "though the adapter is poisoned (%u reports)", M.report_n);
    unsigned n = M.notifies;
    vblanks(3);
    FCHECK(M.notifies == n, "with nothing left to retire the poisoned adapter reports no further vblank, as before");
    NTSTATUS q = stop();
    LONG want_reason = s->reason >= 0 ? s->reason : reason_before;
    FCHECK(q == STATUS_SUCCESS && rec_ok && rec[R_POISONED] == 1u && rec[R_LAST_POISON_REASON] == (uint32_t)want_reason &&
           rec[R_LAST_POISON_STATUS] == (uint32_t)s->last && rec[R_QUEUED] == 1u && rec[R_REPORTED] == 1u,
           "the stop writes AgxwFlipDropsV1: poisoned 1, the setter's reason %ld and last flip status %08x, queued "
           "and reported 1 (record %s, poisoned %u reason %u status %08x)", (long)want_reason,
           (unsigned)s->last, rec_ok ? "present" : "absent", rec[R_POISONED], rec[R_LAST_POISON_REASON],
           rec[R_LAST_POISON_STATUS]);
}

/* F16, F23 and interleaving (b): AgxwQueueDisplayFlipWorker refuses to queue
 * the worker while poisoned, so after the poison only a pass already in
 * flight (DisplayFlipWorkQueued) can still complete an older flip; a present
 * still pending without one never completes. */
static void case_poisoned_stuck(void)
{
    fbegin("f4_poisoned_older_flips_stuck");
    NTSTATUS a0 = flip(falloc(0), faddr(0), 0x04u), a1 = flip(falloc(1), faddr(1), 0x04u);
    poison(&setters[1]);
    A->DisplayFlipWorkQueued = 1;       /* a worker pass already past its poison check */
    A->DisplayPendingPresent.InUse = 1; /* a present DCP has not completed yet */
    NTSTATUS st = flip(falloc(2), faddr(2), 0x04u);
    vblanks(3);
    FCHECK(a0 == STATUS_SUCCESS && a1 == STATUS_SUCCESS && st == STATUS_SUCCESS && FA[2].refs == 0 && M.notifies == 0u,
           "two flips queued, then poisoned, a worker pass in flight: the third flip returns success, holds "
           "nothing, and no vblank reports anything while that pass may still complete an older flip (%u)",
           M.notifies);
    A->DisplayFlipWorkQueued = 0;       /* the pass ended; no later pass can start while poisoned */
    vblank();
    FCHECK(reports(REPORT_LEGACY, faddr(2)) == 1u,
           "once no pass is in flight nothing older can complete (the pending present has no worker left to drain "
           "it), and the next vblank reports the drop's address; dxgkrnl's retirement by the newest address takes "
           "the two queued flips with it");
    FCHECK(busy_slots() == 2u && FA[0].refs == 1 && FA[1].refs == 1,
           "the two queued flips keep their slots and references until the stop");
    NTSTATUS q = stop();
    FCHECK(q == STATUS_SUCCESS && busy_slots() == 0u && refs_total() == 0 && rec_ok && rec[R_POISONED] == 1u &&
           rec[R_REPORTED] == 1u, "the stop releases them; the record holds the drop, reported");
}

static void case_no_slot(void)
{
    fbegin("f5_no_free_slot");
    NTSTATUS a = STATUS_SUCCESS;
    for (unsigned k = 0; k < AGXW_DISPLAY_FLIP_SLOT_COUNT; k++)
        if (flip(falloc(k), faddr(k), 0x04u) != STATUS_SUCCESS) a = STATUS_UNSUCCESSFUL;
    NTSTATUS st = flip(falloc(8), faddr(8), 0x04u);
    int unchanged = 1;
    for (unsigned k = 0; k < AGXW_DISPLAY_FLIP_SLOT_COUNT; k++)
        unchanged &= A->DisplayFlipSlots[k].PrimaryAddress.QuadPart == faddr(k) &&
                     A->DisplayFlipSlots[k].Generation == k + 1u && A->DisplayFlipSlots[k].Ready == AGXW_DISPLAY_FLIP_READY;
    FCHECK(a == STATUS_SUCCESS && st == STATUS_SUCCESS && busy_slots() == 8u && FA[8].refs == 0 && unchanged &&
           gate_count() == 0, "every slot busy: the ninth flip returns success, is dropped, holds nothing, and the "
           "eight queued flips are untouched (status %08x)", (unsigned)st);
    FCHECK(A->SetAddressTrace.SetAddressStatus == STATUS_SUCCESS &&
           A->SetAddressTrace.SetAddressRejectReason == AGXW_SET_ADDRESS_NO_SLOT,
           "the trace names the case (NO_SLOT) with status SUCCESS");
    vblanks(3);
    FCHECK(reports(REPORT_LEGACY, faddr(8)) == 0u,
           "while older flips are queued the drop's address is not reported (it would retire them early, and the "
           "cookie would go back when they complete)");
    for (unsigned k = 0; k < AGXW_DISPLAY_FLIP_SLOT_COUNT; k++) {
        complete_slot(k);
        vblank();
    }
    vblank();
    /* The drop may be published in the vblank that finds the queue empty, so
     * the eighth flip's own address may never be reported alone: dxgkrnl's
     * retirement by the newest address covers it. What must hold: not before
     * the queue drained, and nothing older after it. */
    int seventh = first_report(REPORT_LEGACY, faddr(6)), drop = first_report(REPORT_LEGACY, faddr(8)), older_after = 0;
    for (unsigned i = drop < 0 ? M.report_n : (unsigned)drop; i < M.report_n; i++)
        if (M.report[i].type != REPORT_LEGACY || M.report[i].value != faddr(8)) older_after = 1;
    FCHECK(drop >= 0 && seventh >= 0 && seventh < drop && !older_after,
           "the queue drains in order, then the drop's address is reported, after the queued flips' and never "
           "followed by an older one (first at report %d; the seventh flip's at %d)", drop, seventh);
    NTSTATUS q = stop();
    FCHECK(q == STATUS_SUCCESS && refs_total() == 0 && rec_ok && rec[R_NO_SLOT] == 1u && rec[R_QUEUED] == 1u &&
           rec[R_REPORTED] == 1u, "the record holds the drop under no slot, queued and reported");
}

/* Point 3 (a), legacy: a newer accepted flip does not erase an older owed
 * one; the owed cookies retire in order. */
static void case_superseded(void)
{
    fbegin("f6_newer_flip_does_not_erase_the_drop");
    for (unsigned k = 0; k < AGXW_DISPLAY_FLIP_SLOT_COUNT; k++)
        (void)flip(falloc(k), faddr(k), 0x04u);
    NTSTATUS d = flip(falloc(8), faddr(8), 0x04u);
    complete_slot(0);
    vblank();
    NTSTATUS n = flip(falloc(9), faddr(9), 0x04u);
    FCHECK(d == STATUS_SUCCESS && n == STATUS_SUCCESS && busy_slots() == 8u,
           "a drop, then a newer flip accepted into the freed slot (statuses %08x %08x)", (unsigned)d, (unsigned)n);
    for (unsigned k = 1; k < AGXW_DISPLAY_FLIP_SLOT_COUNT; k++) {
        complete_slot(k);
        vblank();
    }
    complete_slot(0); /* the newer flip, last in */
    vblanks(3);
    int seventh = first_report(REPORT_LEGACY, faddr(7)), drop = first_report(REPORT_LEGACY, faddr(8)),
        newer = first_report(REPORT_LEGACY, faddr(9));
    FCHECK(drop >= 0 && reports(REPORT_LEGACY, faddr(8)) >= 1u && seventh < drop && newer > drop &&
           M.report[M.report_n - 1].value == faddr(9),
           "the drop is reported after the older flips and before the newer flip, which is reported last (reports "
           "%d, %d, %d)", seventh, drop, newer);
    NTSTATUS q = stop();
    FCHECK(q == STATUS_SUCCESS && rec_ok && rec[R_NO_SLOT] == 1u && rec[R_QUEUED] == 1u && rec[R_REPORTED] == 1u,
           "the record counts the drop queued and reported");
}

static void case_null_allocation(void)
{
    fbegin("f7_null_allocation");
    A->DisplayFlipDisplayedAddress = faddr(0); /* a real cookie, latched earlier */
    A->DisplayFlipDisplayedAddressValid = 1;
    NTSTATUS s1 = flip(NULL, 0, 0x01u);            /* ModeChange, primary 0: the 0.1.776 shape */
    NTSTATUS s2 = flip(NULL, faddr(2), 0x04u);
    FCHECK(s1 == STATUS_SUCCESS && s2 == STATUS_SUCCESS && busy_slots() == 0u && M.service_requests == 0u &&
           A->DisplayResyncAllocation == NULL && A->DisplayResyncAddress == 0,
           "hAllocation NULL (DXGKARG_SETVIDPNSOURCEADDRESS: \"If non-NULL, a handle ...\"): success, nothing to "
           "reprogram, nothing queued or captured (statuses %08x %08x)", (unsigned)s1, (unsigned)s2);
    FCHECK(A->SetAddressTrace.SetAddressStatus == STATUS_SUCCESS &&
           A->SetAddressTrace.SetAddressRejectReason == AGXW_SET_ADDRESS_NULL_ALLOCATION &&
           A->DisplaySetAddressRejectedCount == 0, "the trace names the case (NULL_ALLOCATION) with status SUCCESS");
    NTSTATUS s3 = flip(NULL, 0, 0x01u | 0x08u);   /* a stereo bit: outside the mask */
    FCHECK(s3 == STATUS_INVALID_PARAMETER && A->SetAddressTrace.SetAddressRejectReason == AGXW_SET_ADDRESS_FLAGS,
           "a NULL allocation with a flag outside the mask is still refused, for the flag (status %08x)", (unsigned)s3);
    vblanks(3);
    FCHECK(only_legacy(faddr(0)),
           "nothing is latched: every vblank keeps reporting the last real cookie, never 0 and never the NULL "
           "call's address");
    NTSTATUS q = stop();
    FCHECK(q == STATUS_SUCCESS && rec_ok && rec[R_NULL_ALLOCATION] == 2u && rec[R_QUEUED] == 0u,
           "the record counts the two NULL calls (not the refused one), nothing queued");
}

static void case_refusals_kept(void)
{
    fbegin("f8_refusals_not_ours_kept");
    HANDLE p = falloc(0);
    DXGKARG_SETVIDPNSOURCEADDRESS args;
    NTSTATUS s[7];
    s[0] = flip(p, faddr(0), 0x08u);              /* stereo: outside the mask */
    s[1] = flip(p, faddr(0), 0x06u);              /* FlipImmediate with FlipOnNextVSync */
    flip_init(&args, p, faddr(0), 0x04u);
    args.DriverPrivateDataSize = 4;
    s[2] = flip_args(&args);                      /* driver private data */
    s[3] = flip((HANDLE)&FA[5], faddr(5), 0x04u); /* an allocation that cannot be referenced */
    flip_init(&args, p, faddr(0), 0x04u);
    args.VidPnSourceId = APPLE_DISPLAY_VIDPN_SOURCE_ID + 1u;
    s[4] = flip_args(&args);                      /* another source */
    A->DxgkInterface.DxgkCbQueueDpc = NULL;
    s[5] = flip(p, faddr(0), 0x04u);              /* no QueueDpc callback */
    A->DxgkInterface.DxgkCbQueueDpc = ModelQueueDpc;
    s[6] = mpo3(p, faddr(0), 0x60u, TRUE, 0x2u);  /* MPO3 FlipImmediate (item 6, not this item) */
    int all = 1;
    for (unsigned i = 0; i < 7u; i++) all &= s[i] == STATUS_INVALID_PARAMETER;
    FCHECK(all && busy_slots() == 0u && refs_total() == 0 && A->DisplaySetAddressRejectedCount == 6,
           "refusals that are not the driver's own state keep INVALID_PARAMETER and are counted rejected (6 through "
           "the trace): %08x %08x %08x %08x %08x %08x %08x", (unsigned)s[0], (unsigned)s[1], (unsigned)s[2],
           (unsigned)s[3], (unsigned)s[4], (unsigned)s[5], (unsigned)s[6]);
}

static void case_mpo3_poisoned(void)
{
    fbegin("f9_mpo3_poisoned_reports_present_id");
    poison(&setters[1]);
    NTSTATUS st = mpo3(falloc(0), faddr(0), 0x77u, TRUE, 0u);
    FCHECK(st == STATUS_SUCCESS && busy_slots() == 0u && refs_total() == 0,
           "poisoned: an MPO3 flip returns success and is dropped (status %08x)", (unsigned)st);
    vblank();
    FCHECK(reports(REPORT_MPO2, 0x77) == 1u,
           "the next vblank reports PresentId 0x77 (DXGK_MULTIPLANE_OVERLAY_VSYNC_INFO2), once");
    NTSTATUS q = stop();
    FCHECK(q == STATUS_SUCCESS && rec_ok && rec[R_POISONED] == 1u && rec[R_REPORTED] == 1u,
           "the record holds the MPO3 drop, reported");
}

static void case_plane_off(void)
{
    fbegin("f10_mpo3_plane_off_dropped");
    poison(&setters[2]);
    NTSTATUS st = mpo3(NULL, 0, 0x78u, FALSE, 0u);
    FCHECK(st == STATUS_SUCCESS && busy_slots() == 0u,
           "poisoned: an MPO3 plane-off returns success and is dropped (status %08x)", (unsigned)st);
    vblank();
    FCHECK(reports(REPORT_MPO2, 0x78) == 1u, "the next vblank reports its PresentId 0x78, once");
    A->DisplayFlipPoisoned = 0;
    for (unsigned k = 0; k < AGXW_DISPLAY_FLIP_SLOT_COUNT; k++)
        (void)flip(falloc(k), faddr(k), 0x04u);
    NTSTATUS s2 = mpo3(NULL, 0, 0x79u, FALSE, 0u);
    FCHECK(s2 == STATUS_SUCCESS && busy_slots() == 8u,
           "every slot busy: a plane-off returns success and is dropped (status %08x)", (unsigned)s2);
    NTSTATUS q = stop();
    FCHECK(q == STATUS_SUCCESS && rec_ok && rec[R_POISONED] == 1u && rec[R_NO_SLOT] == 1u && rec[R_PLANE_OFF] == 2u &&
           refs_total() == 0, "the record counts both plane-offs (poisoned 1, no slot 1, plane-off 2)");
}

static void case_evidence(void)
{
    fbegin("f11_evidence_survives_to_the_end_of_boot");
    HANDLE p = falloc(0);
    poison(&setters[0]);
    (void)flip(p, faddr(0), 0x04u);                              /* poisoned */
    A->DisplayFlipPoisoned = 0;
    A->DisplayCompletionOverflow = 0;
    (void)flip(NULL, 0, 0x01u);                                  /* NULL */
    (void)flip(p, faddr(0), 0x08u);                              /* refused: not counted */
    for (unsigned k = 1; k <= AGXW_DISPLAY_FLIP_SLOT_COUNT; k++)
        (void)flip(falloc(k), faddr(k), 0x04u);
    (void)flip(falloc(9), faddr(9), 0x04u);                      /* no slot */
    FCHECK(M.violations == 0u && M.reg_opens == 0u,
           "every DDI call ran at DIRQL and none opened the registry (opens %u, violations %u)", M.reg_opens,
           M.violations);
    LONG calls = A->SetAddressTrace.SetAddressCalls;
    LONG sum = A->DisplaySetAddressAcceptedCount + A->DisplaySetAddressRejectedCount;
    NTSTATUS q = stop();
    unsigned w1 = rec_writes;
    FCHECK(q == STATUS_SUCCESS && rec_ok && rec[R_POISONED] == 1u && rec[R_NULL_ALLOCATION] == 1u &&
           rec[R_NO_SLOT] == 1u && rec[R_CLOSED] == 0u && rec[R_STOPPED] == 0u &&
           rec[R_LAST_REASON] == AGXW_SET_ADDRESS_NO_SLOT && calls == sum + 3,
           "the stop writes the record: poisoned 1, NULL 1, no slot 1, the refusal not among them; calls %ld = "
           "accepted + rejected %ld + drops 3", (long)calls, (long)sum);
    (void)flip(p, faddr(0), 0x04u);                              /* after the stop: closed */
    (void)flip(p, faddr(0), 0x04u);
    M.irql = PASSIVE_LEVEL;
    AgxwFinalizeDisplayFlip(A);
    read_record();
    FCHECK(rec_ok && rec[R_CLOSED] == 2u && rec_writes > w1 && M.reg_flushes >= 2u && M.violations == 0u,
           "drops after the stop's write reach the record at RemoveDevice (closed %u; writes %u then %u; flushes %u)",
           rec[R_CLOSED], w1, rec_writes, M.reg_flushes);
    int pointer = 0;
    for (unsigned i = 0; i < R_WORDS; i++)
        for (unsigned k = 0; k < 16u; k++)
            if (rec[i] == (uint32_t)(uintptr_t)&FA[k] || rec[i] == (uint32_t)(uintptr_t)A) pointer = 1;
    FCHECK(rec_ok && !pointer, "no word of the record is a kernel pointer's low half (K1)");
}

static void case_epoch(void)
{
    fbegin("f12_latch_does_not_outlive_the_epoch");
    poison(&setters[1]);
    NTSTATUS st = flip(falloc(0), faddr(0), 0x04u);   /* latched, no vblank yet */
    M.irql = PASSIVE_LEVEL;
    (void)AgxwQuiesceDisplayFlip(A);
    fstart();                                        /* a new epoch: AddDevice's initialization and the start */
    vblanks(3);
    FCHECK(st == STATUS_SUCCESS && reports(REPORT_LEGACY, faddr(0)) == 0u,
           "a drop latched before a stop is not reported in the next epoch (status %08x)", (unsigned)st);
}

/* F18 and F28 together: the start clears the poison, not its reason, and the
 * 3915 setter sets none. After a stop and a warm start the reason still reads
 * STOP; a protocol-error poison then must still complete a dropped flip. The
 * stop's own poison is the one with publication closed. */
static void case_warm_restart(void)
{
    fbegin("f13_poison_after_a_warm_restart");
    M.irql = PASSIVE_LEVEL;
    NTSTATUS q = AgxwQuiesceDisplayFlip(A);          /* reason STOP */
    A->DisplayFlipPoisoned = 0;                       /* the warm start's publication */
    A->DisplayFlipLastStatus = STATUS_SUCCESS;
    A->DisplayFlipPublicationGate = 0;
    A->DisplayVsyncEnabled = 1;
    A->DisplayVsyncLegacyEnabled = 1;
    A->DisplayVsyncMpo2Enabled = 1;
    poison(&setters[3]);                              /* 3915: no reason of its own */
    NTSTATUS st = flip(falloc(1), faddr(1), 0x04u);
    vblank();
    FCHECK(q == STATUS_SUCCESS && A->DisplayFlipPoisonReason == AGXW_FLIP_POISON_STOP && st == STATUS_SUCCESS &&
           reports(REPORT_LEGACY, faddr(1)) == 1u,
           "after a stop and a warm start (the reason still STOP), a 3915 poison drops a flip whose completion is "
           "still reported (status %08x, %u reports)", (unsigned)st, reports(REPORT_LEGACY, faddr(1)));
}

/* Point 1 (a): the vsync a poisoned adapter runs for a dropped flip touches
 * no device: no call into the DCP's scan-out interface or library, no flip
 * worker; only the notification to dxgkrnl. */
static void case_no_device(void)
{
    fbegin("f14_poisoned_vsync_touches_no_device");
    poison(&setters[1]);
    NTSTATUS s1 = flip(falloc(0), faddr(0), 0x04u);
    NTSTATUS s2 = mpo3(falloc(1), faddr(1), 0xA1u, TRUE, 0u);
    NTSTATUS s3 = mpo3(NULL, 0, 0xA2u, FALSE, 0u);
    vblanks(6);
    FCHECK(s1 == STATUS_SUCCESS && s2 == STATUS_SUCCESS && s3 == STATUS_SUCCESS && M.dcp_calls == 0u &&
           M.service_requests == 0u && M.notifies == 3u && reports(REPORT_LEGACY, faddr(0)) == 1u &&
           reports(REPORT_MPO2, 0xA1) == 1u && reports(REPORT_MPO2, 0xA2) == 1u,
           "three drops while poisoned (a flip, an MPO3 flip, an MPO3 plane-off): six vblanks make exactly three "
           "notifications, one per drop, and no call into the display (%u notifications, %u DCP calls)",
           M.notifies, M.dcp_calls);
}

/* Point 1 (b): only while a completion is owed and dxgkrnl has vsync enabled. */
static void case_only_when_owed(void)
{
    fbegin("f15_poisoned_vsync_only_when_owed_and_enabled");
    poison(&setters[1]);
    vblanks(3);
    unsigned none_owed = M.notifies;
    A->DisplayVsyncEnabled = 0; /* dxgkrnl turned vsync off */
    (void)flip(falloc(0), faddr(0), 0x04u);
    vblanks(3);
    unsigned disabled = M.notifies;
    A->DisplayVsyncEnabled = 1;
    vblanks(4);
    FCHECK(none_owed == 0u && disabled == 0u && M.notifies == 1u && reports(REPORT_LEGACY, faddr(0)) == 1u,
           "poisoned: no vblank goes out with nothing owed (%u) or with vsync off (%u); once dxgkrnl enables vsync "
           "the owed completion goes out once and nothing after (%u)", none_owed, disabled, M.notifies);
}

/* Points 1 (c) and 3 (a): each owed completion reported once, in order; no
 * PresentId left unreported. */
static void case_each_once(void)
{
    fbegin("f16_each_owed_completion_once_in_order");
    poison(&setters[1]);
    (void)mpo3(falloc(0), faddr(0), 0x81u, TRUE, 0u);
    (void)mpo3(falloc(1), faddr(1), 0x82u, TRUE, 0u);
    (void)flip(falloc(2), faddr(2), 0x04u);
    vblanks(8);
    uint64_t seq[8];
    unsigned n = mpo2_sequence(seq, 8);
    FCHECK(n == 2u && seq[0] == 0x81u && seq[1] == 0x82u && reports(REPORT_LEGACY, faddr(2)) == 1u &&
           M.notifies == 3u,
           "three drops before any vblank: PresentIds 0x81 then 0x82, each once, then the flip's address once, "
           "then nothing (%u PresentIds, %u notifications)", n, M.notifies);
    NTSTATUS q = stop();
    FCHECK(q == STATUS_SUCCESS && rec_ok && rec[R_QUEUED] == 3u && rec[R_REPORTED] == 3u && rec[R_OVERFLOW] == 0u,
           "the record: three queued, three reported, no overflow");
}

/* Point 1 (d): nothing is reported after our stop: the owed completions are
 * cleared at the stop and at RemoveDevice. */
static void case_cleared_at_stop(void)
{
    fbegin("f17_owed_completions_cleared_at_stop_and_remove");
    poison(&setters[1]);
    (void)flip(falloc(0), faddr(0), 0x04u);           /* owed; no vblank before the stop */
    NTSTATUS q = stop();
    uint32_t cleared = rec[R_CLEARED_AT_STOP];
    /* The adapter's state as a warm start leaves it, without its reset. */
    A->DisplayFlipPoisoned = 0;
    A->DisplayFlipPublicationGate = 0;
    A->DisplayVsyncEnabled = 1;
    A->DisplayVsyncLegacyEnabled = 1;
    vblanks(3);
    FCHECK(q == STATUS_SUCCESS && rec_ok && cleared == 1u && reports(REPORT_LEGACY, faddr(0)) == 0u,
           "the stop clears the owed completion (cleared %u): nothing reports it afterwards", cleared);
    M.irql = PASSIVE_LEVEL;
    (void)AgxwQuiesceDisplayFlip(A);
    NTSTATUS s = flip(falloc(1), faddr(1), 0x04u);    /* after the stop: publication closed */
    AgxwFinalizeDisplayFlip(A);
    read_record();
    vblanks(3);
    FCHECK(s == STATUS_SUCCESS && rec_ok && rec[R_CLEARED_AT_STOP] == 2u && reports(REPORT_LEGACY, faddr(1)) == 0u,
           "a drop after the stop is cleared at RemoveDevice (cleared %u) and never reported",
           rec[R_CLEARED_AT_STOP]);
}

/* Point 2: DxgkDdiControlInterrupt keeps refusing the vsync enable while
 * poisoned (boots 164-166 behaviour); the refusal is counted, and whether a
 * completion was owed then. */
static void case_vsync_enable_refused(void)
{
    fbegin("f18_vsync_enable_refused_while_poisoned_counted");
    poison(&setters[1]);
    (void)flip(falloc(0), faddr(0), 0x04u);
    M.irql = DISPATCH_LEVEL;
    NTSTATUS e1 = AgxwControlDisplayVsync(A, DXGK_INTERRUPT_CRTC_VSYNC, TRUE);
    M.irql = PASSIVE_LEVEL;
    vblank();                                          /* the owed completion goes out */
    M.irql = DISPATCH_LEVEL;
    NTSTATUS e2 = AgxwControlDisplayVsync(A, DXGK_INTERRUPT_CRTC_VSYNC, TRUE);
    M.irql = PASSIVE_LEVEL;
    NTSTATUS q = stop();
    FCHECK(e1 == STATUS_DEVICE_NOT_READY && e2 == STATUS_DEVICE_NOT_READY && q == STATUS_SUCCESS && rec_ok &&
           rec[R_VSYNC_REFUSED_POISONED] == 2u && rec[R_VSYNC_REFUSED_OWED] == 1u,
           "the enable is still refused (%08x %08x); the record counts two refusals while poisoned, one with a "
           "completion owed (%u, %u)", (unsigned)e1, (unsigned)e2, rec[R_VSYNC_REFUSED_POISONED],
           rec[R_VSYNC_REFUSED_OWED]);
}

/* Point 3 (a), MPO3: a newer accepted flip does not erase an older owed
 * PresentId, and a newer completion waits behind it. */
static void case_mpo3_order(void)
{
    fbegin("f19_mpo3_in_order_newer_does_not_erase");
    NTSTATUS a = mpo3(falloc(0), faddr(0), 0x90u, TRUE, 0u);
    A->DisplayFlipPublicationGate |= AGXW_DISPLAY_PUBLICATION_CLOSED; /* a child-D0 transition's brief close */
    NTSTATUS d = mpo3(falloc(1), faddr(1), 0x91u, TRUE, 0u);
    A->DisplayFlipPublicationGate &= ~AGXW_DISPLAY_PUBLICATION_CLOSED;
    NTSTATUS f = mpo3(falloc(2), faddr(2), 0x92u, TRUE, 0u);
    complete_slot_mpo(0);  /* 0x90 */
    complete_slot_mpo(1);  /* 0x92, newer than the drop */
    vblanks(4);
    uint64_t seq[8];
    unsigned n = mpo2_sequence(seq, 8);
    FCHECK(a == STATUS_SUCCESS && d == STATUS_SUCCESS && f == STATUS_SUCCESS && n == 3u && seq[0] == 0x90u &&
           seq[1] == 0x91u && seq[2] == 0x92u,
           "PresentIds go out 0x90, 0x91 (the drop), 0x92, each once (%u reported: %llx %llx %llx)", n,
           (unsigned long long)(n > 0 ? seq[0] : 0), (unsigned long long)(n > 1 ? seq[1] : 0),
           (unsigned long long)(n > 2 ? seq[2] : 0));
}

/* Point 3 (b), the base revision: a dropped plane-off is reported as disabled
 * at the next vsync, and the resync capture of its primary is released. */
static void case_base_plane_off(void)
{
    fbegin("f20_base_plane_off_reported_disabled");
    A->DisplayVsyncLegacyEnabled = 0;
    A->DisplayVsyncMpo2Enabled = 0;
    A->DisplayVsyncMpoEnabled = 1;     /* dxgkrnl enabled CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY only */
    NTSTATUS a = mpo_base(falloc(0), faddr(0), TRUE);
    complete_slot_mpo(0);
    vblank();
    int shown = M.report_n == 1u && M.report[0].type == REPORT_MPO && M.report[0].enabled == 1 &&
                M.report[0].value == faddr(0);
    poison(&setters[1]);
    NTSTATUS off = mpo_base(NULL, 0, FALSE);
    unsigned mark = M.report_n;
    vblank();
    FCHECK(a == STATUS_SUCCESS && shown && off == STATUS_SUCCESS && M.report_n == mark + 1u &&
           M.report[mark].type == REPORT_MPO && M.report[mark].enabled == 0 && !A->DisplayActiveMpoState.Enabled &&
           A->DisplayResyncAllocation == NULL,
           "the base plane on screen, then poisoned: its dropped plane-off is reported disabled at the next vsync, "
           "and the resync no longer names its primary (status %08x, %u reports)", (unsigned)off, M.report_n - mark);
}

/* Point 3 (b), MPO3: the dropped plane-off's PresentId goes out, the plane is
 * published disabled and the resync released. */
static void case_mpo3_plane_off(void)
{
    fbegin("f21_mpo3_plane_off_reported_disabled");
    NTSTATUS a = mpo3(falloc(0), faddr(0), 0x94u, TRUE, 0u);
    complete_slot_mpo(0);
    poison(&setters[1]);
    NTSTATUS off = mpo3(NULL, 0, 0x95u, FALSE, 0u);
    vblank();
    FCHECK(a == STATUS_SUCCESS && off == STATUS_SUCCESS && reports(REPORT_MPO2, 0x94) == 1u &&
           reports(REPORT_MPO2, 0x95) == 1u && A->DisplayActiveMpoState.Kind == AGXW_DISPLAY_MPO3 &&
           !A->DisplayActiveMpoState.Enabled && A->DisplayResyncAllocation == NULL,
           "the MPO3 plane on screen, then poisoned: its dropped plane-off goes out (PresentId 0x95), the plane is "
           "published disabled and the resync released");
}

/* F16 (not poisoned): an older flip already presented, its D590 still to
 * come, holds the drop back; it goes out after that flip's own cookie. */
static void case_older_present_pending(void)
{
    fbegin("f22_older_present_pending_holds_the_drop");
    for (unsigned k = 0; k < AGXW_DISPLAY_FLIP_SLOT_COUNT; k++)
        (void)flip(falloc(k), faddr(k), 0x04u);
    NTSTATUS d = flip(falloc(8), faddr(8), 0x04u);
    for (unsigned k = 0; k + 1u < AGXW_DISPLAY_FLIP_SLOT_COUNT; k++)
        complete_slot(k);
    /* the eighth is presented: its slot is released, its D590 pending */
    PAGXW_DISPLAY_FLIP_SLOT last = &A->DisplayFlipSlots[7];
    HANDLE allocation = last->View.Allocation;
    A->DisplayPendingPresent.InUse = 1;
    A->DisplayPendingPresent.Generation = last->Generation;
    AgxwDisplayReleaseFlipSlot(A, last);
    AgxwDereferenceDisplayAllocation(A, allocation);
    vblanks(3);
    unsigned early = reports(REPORT_LEGACY, faddr(8));
    A->DisplayFlipDisplayedAddress = faddr(7); /* its D590: the drain latches it */
    A->DisplayFlipCompletedGeneration = 8;
    A->DisplayPendingPresent.InUse = 0;
    vblanks(3);
    int drop = first_report(REPORT_LEGACY, faddr(8)), older_after = 0;
    for (unsigned i = drop < 0 ? M.report_n : (unsigned)drop; i < M.report_n; i++)
        if (M.report[i].type != REPORT_LEGACY || M.report[i].value != faddr(8)) older_after = 1;
    FCHECK(d == STATUS_SUCCESS && early == 0u && drop >= 0 && !older_after,
           "every slot free but the eighth flip's present pending: the drop waits (%u early reports), then goes "
           "out once that present completed, and nothing older follows it (first at report %d)", early, drop);
}

/* F24, F34: an older MPO3 completion still pending (its notify failed) goes
 * out before a newer dropped flip's PresentId. */
static void case_older_mpo3_pending(void)
{
    fbegin("f23_older_pending_mpo3_goes_first");
    NTSTATUS a = mpo3(falloc(0), faddr(0), 0x70u, TRUE, 0u);
    M.synchronize_fails = 1;
    complete_slot_mpo(0);       /* its notify fails: pended */
    M.synchronize_fails = 0;
    A->DisplayFlipPublicationGate |= AGXW_DISPLAY_PUBLICATION_CLOSED;
    NTSTATUS d = mpo3(falloc(1), faddr(1), 0x71u, TRUE, 0u);
    A->DisplayFlipPublicationGate &= ~AGXW_DISPLAY_PUBLICATION_CLOSED;
    vblanks(4);
    uint64_t seq[8];
    unsigned n = mpo2_sequence(seq, 8);
    FCHECK(a == STATUS_SUCCESS && d == STATUS_SUCCESS && n == 2u && seq[0] == 0x70u && seq[1] == 0x71u,
           "the pended 0x70 goes out before the drop's 0x71, each once (%u reported)", n);
}

/* ======================================================================
 * 178-flipswitch. The coordinator's ruling on D2-D5: "for boot 178 the drop
 * behaviour is switched OFF and the flip path answers as it did at
 * a254ea6f". The OFF build (the header's default, the package's build) runs
 * the s cases: each hook answers as its a254ea6f form (Display.c line
 * numbers at a254ea6f in the messages), and the record stays all zero. It
 * also runs q1, D1 in the J813's mode. The ON build runs the 27 above and
 * the fresh reader's r2, r3, r4 (rule FLIPS-B2), committed red for the boot
 * 2 track. FAILURE-MODES-178-flips.md, W1-W16 and D1a-D1d.
 * ====================================================================== */
#ifndef AGXW_FLIP_DROPS_ENABLED
#define AGXW_FLIP_DROPS_ENABLED 0 /* no switch in the tree (before the item): the OFF build is the tree as it is */
#endif

/* An owed completion put in the queue by hand: what a drop of (g) would
 * leave. The OFF build must not look at it. */
static void fake_owed(LONG64 position, ULONG flags, LONG64 cookie, ULONG64 present_id)
{
    PAGXW_FLIP_DROP_ENTRY e = &A->DisplayFlipDropQueue[(ULONG)A->DisplayFlipDropTail % AGXW_FLIP_DROP_QUEUE_COUNT];
    e->Flags = flags;
    e->Position = position;
    e->Cookie = cookie;
    e->PresentId = present_id;
    e->Ready = 1;
    A->DisplayFlipDropTail++;
}

static int zero_bytes(const volatile void *p, size_t n)
{
    const volatile uint8_t *b = (const volatile uint8_t *)p;
    for (size_t i = 0; i < n; i++)
        if (b[i] != 0u) return 0;
    return 1;
}

/* W1, W3: the NULL hAllocation exit (a254ea6f:5097-5100), before the flag test. */
static void case_off_null_allocation(void)
{
    fbegin("s1_off_null_allocation_refused");
    NTSTATUS a = flip(NULL, faddr(0), 0x04u);
    LONG reason_a = A->SetAddressTrace.SetAddressRejectReason;
    int persist_a = M.trace_last_reason;
    NTSTATUS b = flip(NULL, faddr(0), 0x80000000u); /* a flag outside the mask as well */
    LONG reason_b = A->SetAddressTrace.SetAddressRejectReason;
    FCHECK(a == STATUS_INVALID_PARAMETER && reason_a == AGXW_SET_ADDRESS_NULL_ALLOCATION &&
           b == STATUS_INVALID_PARAMETER && reason_b == AGXW_SET_ADDRESS_NULL_ALLOCATION,
           "a NULL hAllocation is refused INVALID_PARAMETER with reason NULL_ALLOCATION, tested before the flags "
           "(a bad flag with it still names NULL_ALLOCATION) as at a254ea6f:5097-5100 (statuses %08x %08x, reasons "
           "%ld %ld)", (unsigned)a, (unsigned)b, (long)reason_a, (long)reason_b);
    FCHECK(A->DisplaySetAddressRejectedCount == 2 && A->DisplaySetAddressAcceptedCount == 0 &&
           persist_a == AGXW_DIAG_PERSIST_FAILURE && busy_slots() == 0u && refs_total() == 0 && gate_count() == 0,
           "each refusal is counted rejected and persisted as a FAILURE (a254ea6f:4386-4401); no slot, no reference, "
           "the gate untouched (rejected %ld, persist %d)", (long)A->DisplaySetAddressRejectedCount, persist_a);
}

/* W1, W2: the display not started (after the stop). */
static void case_off_display_stopped(void)
{
    fbegin("s2_off_display_stopped_refused");
    A->DisplayStarted = FALSE;
    NTSTATUS l = flip(falloc(0), faddr(0), 0x04u);
    LONG reason = A->SetAddressTrace.SetAddressRejectReason;
    NTSTATUS m = mpo3(falloc(1), faddr(1), 0x31u, TRUE, 0u);
    NTSTATUS po3 = mpo3(NULL, 0, 0x32u, FALSE, 0u);
    NTSTATUS pob = mpo_base(NULL, 0, FALSE);
    FCHECK(l == STATUS_INVALID_PARAMETER && reason == AGXW_SET_ADDRESS_DISPLAY_STOPPED &&
           m == STATUS_INVALID_PARAMETER && po3 == STATUS_INVALID_PARAMETER && pob == STATUS_INVALID_PARAMETER &&
           busy_slots() == 0u && refs_total() == 0 && gate_count() == 0,
           "display not started: the legacy DDI and MPO3 refuse INVALID_PARAMETER, DISPLAY_STOPPED "
           "(a254ea6f:5114-5116); the MPO3 and base plane-offs INVALID_PARAMETER in the first test "
           "(a254ea6f:4487-4492) (statuses %08x %08x %08x %08x)", (unsigned)l, (unsigned)m, (unsigned)po3,
           (unsigned)pob);
}

/* W1, W2: publication closed (the quiesce, or a child-D0 transition). */
static void case_off_publication_closed(void)
{
    fbegin("s3_off_publication_closed_refused");
    A->DisplayFlipPublicationGate |= AGXW_DISPLAY_PUBLICATION_CLOSED;
    NTSTATUS l = flip(falloc(0), faddr(0), 0x04u);
    LONG reason = A->SetAddressTrace.SetAddressRejectReason;
    NTSTATUS m = mpo3(falloc(1), faddr(1), 0x41u, TRUE, 0u);
    NTSTATUS po = mpo3(NULL, 0, 0x42u, FALSE, 0u);
    FCHECK(l == STATUS_DEVICE_NOT_READY && reason == AGXW_SET_ADDRESS_PUBLICATION_CLOSED &&
           m == STATUS_DEVICE_NOT_READY && po == STATUS_DEVICE_NOT_READY && busy_slots() == 0u &&
           refs_total() == 0 && gate_count() == 0,
           "publication closed: the legacy DDI and MPO3 refuse DEVICE_NOT_READY, PUBLICATION_CLOSED "
           "(a254ea6f:5117-5121); the plane-off DEVICE_NOT_READY (a254ea6f:4493-4494) (statuses %08x %08x %08x)",
           (unsigned)l, (unsigned)m, (unsigned)po);
}

/* W1, W2: each poison setter. */
static void case_off_poisoned(void)
{
    fbegin("s4_off_poisoned_refused");
    unsigned bad = 0u;
    for (unsigned i = 0; i < sizeof(setters) / sizeof(setters[0]); i++) {
        fstart();
        A->SetAddressTrace.SetAddressPoisoned = 0;
        poison(&setters[i]);
        NTSTATUS l = flip(falloc(0), faddr(0), 0x04u);
        LONG reason = A->SetAddressTrace.SetAddressRejectReason;
        NTSTATUS m = mpo3(falloc(1), faddr(1), 0x51u, TRUE, 0u);
        NTSTATUS po = mpo3(NULL, 0, 0x52u, FALSE, 0u);
        if (!(l == STATUS_DEVICE_NOT_READY && reason == AGXW_SET_ADDRESS_POISONED && m == STATUS_DEVICE_NOT_READY &&
              po == STATUS_DEVICE_NOT_READY && A->SetAddressTrace.SetAddressPoisoned == 1 && busy_slots() == 0u &&
              refs_total() == 0 && gate_count() == 0)) {
            bad++;
            printf("INFO FLIPS-OFF s4 %s: %08x %08x %08x reason %ld\n", setters[i].name, (unsigned)l, (unsigned)m,
                   (unsigned)po, (long)reason);
        }
    }
    FCHECK(bad == 0u,
           "poisoned, for each of the five setters: the legacy DDI and MPO3 refuse DEVICE_NOT_READY, POISONED, the "
           "gate left (a254ea6f:5124-5131); the plane-off DEVICE_NOT_READY (a254ea6f:4495-4499) (%u setters differ)",
           bad);
}

/* W1, W2: no free flip slot. */
static void case_off_no_slot(void)
{
    fbegin("s5_off_no_slot_refused");
    unsigned accepted = 0u;
    for (unsigned k = 0; k < AGXW_DISPLAY_FLIP_SLOT_COUNT; k++)
        accepted += flip(falloc(k), faddr(k), 0x04u) == STATUS_SUCCESS;
    NTSTATUS l = flip(falloc(9), faddr(9), 0x04u);
    LONG reason = A->SetAddressTrace.SetAddressRejectReason;
    NTSTATUS m = mpo3(falloc(10), faddr(10), 0x61u, TRUE, 0u);
    NTSTATUS po = mpo3(NULL, 0, 0x62u, FALSE, 0u);
    FCHECK(accepted == AGXW_DISPLAY_FLIP_SLOT_COUNT && l == STATUS_DEVICE_BUSY && reason == AGXW_SET_ADDRESS_NO_SLOT &&
           m == STATUS_DEVICE_BUSY && po == STATUS_DEVICE_BUSY && FA[9].refs == 0 && FA[10].refs == 0 &&
           refs_total() == (LONG)AGXW_DISPLAY_FLIP_SLOT_COUNT && gate_count() == 0,
           "every slot busy: the legacy DDI and MPO3 refuse DEVICE_BUSY, NO_SLOT, the gate left "
           "(a254ea6f:5132-5137); the plane-off DEVICE_BUSY (a254ea6f:4500-4504) (statuses %08x %08x %08x)",
           (unsigned)l, (unsigned)m, (unsigned)po);
}

/* W4, W5: the vsync gate is a254ea6f's expression (a254ea6f:1424-1436),
 * whatever is in the queue; poisoned, a vblank notifies nothing. */
static BOOLEAN old_gate(void)
{
    return A != NULL && A->DisplayVsyncEnabled != 0 && A->DisplayFlipPoisoned == 0 &&
        A->DisplayStarted && A->Started &&
        A->DxgkInterfaceSize >= RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE, DxgkCbSynchronizeExecution) &&
        A->DxgkInterface.DxgkCbSynchronizeExecution != NULL && A->DxgkInterface.DxgkCbNotifyInterrupt != NULL &&
        A->DxgkInterface.DxgkCbQueueDpc != NULL;
}
static void case_off_vsync_gate(void)
{
    fbegin("s6_off_vsync_gate_is_a254ea6f");
    unsigned differ = 0u, tried = 0u;
    for (unsigned bits = 0; bits < 128u; bits++) {
        fbegin("s6_off_vsync_gate_is_a254ea6f");
        A->DisplayVsyncEnabled = (bits & 1u) ? 1 : 0;
        A->DisplayFlipPoisoned = (bits & 2u) ? 1 : 0;
        A->DisplayStarted = (bits & 4u) ? TRUE : FALSE;
        A->Started = (bits & 8u) ? TRUE : FALSE;
        if (bits & 16u) fake_owed(0, AGXW_FLIP_DROP_ENTRY_COOKIE, faddr(1), 0u);
        if (bits & 32u) A->DisplayFlipPublicationGate |= AGXW_DISPLAY_PUBLICATION_CLOSED;
        if (bits & 64u) A->DxgkInterface.DxgkCbNotifyInterrupt = NULL;
        tried++;
        differ += (AgxwDisplayVsyncCanNotify(A) ? 1 : 0) != (old_gate() ? 1 : 0);
    }
    fbegin("s6_off_vsync_gate_is_a254ea6f");
    A->DisplayFlipPoisoned = 1;                       /* 3915: publication open */
    fake_owed(0, AGXW_FLIP_DROP_ENTRY_COOKIE, faddr(1), 0u);
    fake_owed(0, AGXW_FLIP_DROP_ENTRY_MPO3, 0, 0x77u);
    vblanks(3);
    FCHECK(differ == 0u && tried == 128u && M.notifies == 0u && A->DisplayFlipDropHead == 0,
           "AgxwDisplayVsyncCanNotify equals a254ea6f's expression in all %u states (enabled, poisoned, started, an "
           "entry in the drop queue, publication closed, no notify callback): %u differ; poisoned with entries "
           "queued, three vblanks notify nothing (%u) and the queue is not read", tried, differ, M.notifies);
}

/* W5: the MPO3 latch does not wait behind an owed drop
 * (a254ea6f:1278-1285: notified at once, or pended alone). */
static void case_off_mpo3_latch(void)
{
    fbegin("s7_off_mpo3_latch_is_a254ea6f");
    AGXW_DISPLAY_MPO_STATE st;
    memset(&st, 0, sizeof(st));
    st.Kind = AGXW_DISPLAY_MPO3;
    st.Enabled = TRUE;
    st.PresentId = 0x71u;
    fake_owed(0, AGXW_FLIP_DROP_ENTRY_MPO3, 0, 0x70u);  /* older than the flip below */
    A->DisplayFlipCompletedGeneration = 1;
    M.irql = PASSIVE_LEVEL;
    publish_latched_mpo(A, &st, 1u, 0u);
    FCHECK(reports(REPORT_MPO2, 0x71) == 1u && reports(REPORT_MPO2, 0x70) == 0u &&
           A->DisplayMpo3CompletionPending == 0 && A->DisplayMpo3PendingGeneration == 0,
           "an MPO3 completion is notified at once, as at a254ea6f; it does not wait behind an entry of the drop "
           "queue, and DisplayMpo3PendingGeneration is never written (reported %u, pending %ld, generation %lld)",
           reports(REPORT_MPO2, 0x71), (long)A->DisplayMpo3CompletionPending,
           (long long)A->DisplayMpo3PendingGeneration);
}

/* W6: DxgkDdiControlInterrupt's refusal while poisoned is a254ea6f's: no count. */
static void case_off_vsync_enable(void)
{
    fbegin("s8_off_vsync_enable_refused_uncounted");
    poison(&setters[1]);
    fake_owed(0, AGXW_FLIP_DROP_ENTRY_COOKIE, faddr(1), 0u);
    M.irql = DISPATCH_LEVEL;
    NTSTATUS e1 = AgxwControlDisplayVsync(A, DXGK_INTERRUPT_CRTC_VSYNC, TRUE);
    NTSTATUS e2 = AgxwControlDisplayVsync(A, DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2, TRUE);
    M.irql = PASSIVE_LEVEL;
    FCHECK(e1 == STATUS_DEVICE_NOT_READY && e2 == STATUS_DEVICE_NOT_READY &&
           A->DisplayFlipDrops.VsyncEnableRefusedPoisoned == 0 && A->DisplayFlipDrops.VsyncEnableRefusedOwed == 0,
           "the enable is refused DEVICE_NOT_READY while poisoned (%08x %08x) and neither ControlInterrupt counter "
           "moves (%ld %ld): they sit behind the switch", (unsigned)e1, (unsigned)e2,
           (long)A->DisplayFlipDrops.VsyncEnableRefusedPoisoned, (long)A->DisplayFlipDrops.VsyncEnableRefusedOwed);
}

/* W8: AgxwFlipDropsV1 is never written, and the adapter's record stays all zero. */
static void case_off_record(void)
{
    fbegin("s9_off_record_never_written");
    int zero_after_init = zero_bytes(&A->DisplayFlipDrops, sizeof(A->DisplayFlipDrops));
    (void)flip(NULL, faddr(0), 0x04u);
    A->DisplayFlipPublicationGate |= AGXW_DISPLAY_PUBLICATION_CLOSED;
    (void)flip(falloc(0), faddr(0), 0x04u);
    (void)mpo3(NULL, 0, 0x81u, FALSE, 0u);
    A->DisplayFlipPublicationGate &= ~AGXW_DISPLAY_PUBLICATION_CLOSED;
    poison(&setters[3]);
    (void)flip(falloc(1), faddr(1), 0x04u);
    vblanks(2);
    NTSTATUS q = stop();
    A->DisplayStarted = FALSE;
    (void)flip(falloc(2), faddr(2), 0x04u);
    M.irql = PASSIVE_LEVEL;
    AgxwFinalizeDisplayFlip(A);
    ULONG size = 9;
    unsigned writes = 9;
    const uint8_t *v = model_reg("AgxwFlipDropsV1", &size, &writes);
    FCHECK(q == STATUS_SUCCESS && v == NULL && size == 0u && writes == 0u && zero_after_init &&
           zero_bytes(&A->DisplayFlipDrops, sizeof(A->DisplayFlipDrops)) &&
           zero_bytes(A->DisplayFlipDropQueue, sizeof(A->DisplayFlipDropQueue)) && A->DisplayFlipDropHead == 0 &&
           A->DisplayFlipDropTail == 0 && A->DisplayFlipDropWriter == 0 && A->DisplayMpo3PendingGeneration == 0 &&
           M.violations == 0u,
           "after AddDevice, refusals of every kind at DIRQL, vblanks, the stop and RemoveDevice: no value "
           "AgxwFlipDropsV1 in the driver key (%s), and the adapter's 80-byte record, queue and indices all zero "
           "(record %s)", v == NULL ? "absent" : "WRITTEN",
           zero_bytes(&A->DisplayFlipDrops, sizeof(A->DisplayFlipDrops)) ? "zero" : "NOT zero");
}

/* W11: 2a07aefb's re-read. The poison is set between AgxwQueueDisplayFlipWorker's
 * entry test and its compare-exchange: as at a254ea6f:4095-4125 the worker is
 * queued (its pass serves the removal first). */
static void s10_poison_now(void)
{
    A->DisplayFlipPoisoned = 1;
    A->DisplayFlipPoisonReason = AGXW_FLIP_POISON_OTHER;
}
static void case_off_worker_queue(void)
{
    fbegin("s10_off_worker_queue_is_a254ea6f");
    A->DisplayApertureRemovalRequested = 1;           /* an UNMAP waits on the display */
    hk_fired = 0; hk_addr = &A->DisplayFlipWorkQueued; hk_skip = 0; hk_fn = s10_poison_now;
    AgxwQueueDisplayFlipWorker(A);
    hk_fn = NULL;
    FCHECK(hk_fired == 1 && A->DisplayFlipWorkItem.Queued == 1 && A->DisplayFlipWorkQueued == 1,
           "a caller past the entry test when the poison is set queues the worker, as at a254ea6f; 2a07aefb's "
           "re-read (which would cancel it, and with it the removal pass) is behind the switch (hook %d, queued %d, "
           "WorkQueued %ld)", hk_fired, A->DisplayFlipWorkItem.Queued, (long)A->DisplayFlipWorkQueued);
}

/* W7: neither the drop lock nor a latch clear is taken at AddDevice, the DDIs,
 * the stop or RemoveDevice (the start's clear, Display.c OpenPublication, is
 * not in this program: read). */
static unsigned s11_tries;
static void s11_count(void) { s11_tries++; hk_fn = s11_count; }
static void case_off_no_lock(void)
{
    fbegin("s11_off_drop_lock_and_clears_not_taken");
    A->DisplayFlipDropHead = 3;
    A->DisplayFlipDropTail = 3;
    fake_owed(1, AGXW_FLIP_DROP_ENTRY_COOKIE, faddr(1), 0u);
    fake_owed(1, AGXW_FLIP_DROP_ENTRY_COOKIE, faddr(2), 0u);
    s11_tries = 0u;
    hk_fired = 0; hk_addr = &A->DisplayFlipDropWriter; hk_skip = 0; hk_fn = s11_count;
    M.irql = PASSIVE_LEVEL;
    AgxwInitializeDisplayFlip(A);                      /* AddDevice again: the queue is not reset */
    A->DisplayStarted = TRUE; A->Started = TRUE; A->DisplayVsyncEnabled = 1;
    (void)flip(NULL, faddr(0), 0x04u);
    poison(&setters[0]);
    (void)flip(falloc(0), faddr(0), 0x04u);
    (void)mpo3(NULL, 0, 0x91u, FALSE, 0u);
    NTSTATUS q = stop();
    M.irql = PASSIVE_LEVEL;
    AgxwFinalizeDisplayFlip(A);
    hk_fn = NULL;
    FCHECK(q == STATUS_SUCCESS && s11_tries == 0u && A->DisplayFlipDropHead == 3 && A->DisplayFlipDropTail == 5 &&
           A->DisplayFlipDrops.ClearedAtStop == 0 && A->DisplayFlipDrops.Queued == 0,
           "no compare-exchange on the drop lock (%u) and no clear: two entries put in the queue by hand stay "
           "(head %ld, tail %ld, cleared %ld) through AddDevice, refusals, the stop and RemoveDevice", s11_tries,
           (long)A->DisplayFlipDropHead, (long)A->DisplayFlipDropTail, (long)A->DisplayFlipDrops.ClearedAtStop);
}

/* D1 (the coordinator's first case): the J813's mode is DIRECT_V3. A cached
 * surface of a former primary holds four APERTURE pages of the ledger, a
 * snapshot slot is mapped beside it; the real stop retires both. An UNMAP of
 * the primary's range then finds no display hold: it goes through at once,
 * with no removal requested and no wait (Paging.c:3574-3579). */
static PAGXW_DISPLAY_SCANOUT_SURFACE d1_surface(unsigned n, HANDLE allocation, SIZE_T first, BOOLEAN snapshot)
{
    PAGXW_DISPLAY_SCANOUT_SURFACE s = &A->DisplayScanoutSurfaces[n];
    s->InUse = TRUE;
    s->Allocation = allocation;
    s->Handle = (APPLE_DISPLAY_SCANOUT_HANDLE)(uintptr_t)(0x100u + n);
    s->PhysicalReferences = calloc(4, sizeof(*s->PhysicalReferences));
    s->PhysicalPages = calloc(4, sizeof(*s->PhysicalPages));
    s->PhysicalReferenceCapacity = 4u;
    s->PhysicalReferenceCount = 4u;
    for (unsigned k = 0; k < 4u; k++) {
        s->PhysicalReferences[k].AperturePage = first + k;
        s->PhysicalReferences[k].Retained = 1u;
        s->PhysicalReferences[k].Fallback = snapshot ? AGXW_DISPLAY_REFERENCE_STANDARD_SNAPSHOT
                                                     : AGXW_DISPLAY_REFERENCE_APERTURE;
        s->PhysicalReferences[k].Record = snapshot ? (PVOID)(uintptr_t)1u : NULL;
        if (!snapshot) M.hold[first + k]++;
    }
    if (allocation != NULL) fa_of(allocation)->refs++;   /* the surface's own allocation reference */
    return s;
}
static unsigned hold_total(void)
{
    unsigned n = 0u;
    for (unsigned p = 0; p < 32768u; p++) n += M.hold[p];
    return n;
}
static void d1_setup(void)
{
    A->DisplayScanoutMode = AGXW_DISPLAY_SCANOUT_DIRECT_V3;
    A->DisplayScanoutCallbackRegistered = 1;
    A->DisplayScanoutInterfaceReferenced = 1;
    (void)d1_surface(0, falloc(0), 20000, FALSE);
    (void)d1_surface(1, NULL, 20000, TRUE);
}
static void case_d1_stop_retires(void)
{
    fbegin("q1_stop_retires_former_primary_unmap_no_wait");
    d1_setup();
    M.dcp_unmap_ok = 1;
    int before = model_unmap_would_wait(20000, 4);
    NTSTATUS q = stop();
    int after = model_unmap_would_wait(20000, 4);
    FCHECK(before == 1 && q == STATUS_SUCCESS && after == 0 && hold_total() == 0u &&
           strcmp(M.dcp_log, "U0R0U1R1") == 0 && FA[0].refs == 0 && !A->DisplayScanoutSurfaces[0].InUse &&
           !A->DisplayScanoutSurfaces[1].InUse && A->DisplayScanoutMode == AGXW_DISPLAY_SCANOUT_OFFLINE &&
           A->DisplayApertureRemovalRequested == 0 && A->DisplayFlipPoisoned == 1,
           "DIRECT_V3: before the stop an UNMAP of the primary's range would wait on the display (%d); the stop "
           "returns %08x having removed each surface from the DART before releasing its pages (%s), every ledger "
           "hold ended (%u left) and the allocation reference dropped; after it the same UNMAP finds no hold: "
           "success, no wait, no removal requested (%d)", before, (unsigned)q, M.dcp_log, hold_total(), after);
    /* D1c, read: a stop that fails after the poison (here UnmapScanout) leaves
     * the hold, and a removal request then starts no worker. Fail closed:
     * StopDevice returns the error. Not changed by this item. */
    fbegin("q1_stop_retires_former_primary_unmap_no_wait");
    d1_setup();
    M.dcp_unmap_ok = 0;
    NTSTATUS qf = stop();
    int held = model_unmap_would_wait(20000, 4);
    AgxwDisplayRequestApertureRemoval(A);
    printf("INFO FLIPS-OFF D1c: a stop failing at UnmapScanout returns %08x with the hold left (%d); a removal "
           "request then queues no worker (queued %d, WorkQueued %ld): the poisoned queue never serves it\n",
           (unsigned)qf, held, A->DisplayFlipWorkItem.Queued, (long)A->DisplayFlipWorkQueued);
    for (unsigned n = 0; n < 2u; n++) {
        free(A->DisplayScanoutSurfaces[n].PhysicalReferences);
        free(A->DisplayScanoutSurfaces[n].PhysicalPages);
        A->DisplayScanoutSurfaces[n].PhysicalReferences = NULL;
        A->DisplayScanoutSurfaces[n].PhysicalPages = NULL;
    }
}

/* ---- the fresh reader's r2, r3, r4 (its reviewer-cases.c, unchanged but
 * for the rule): red with the switch on until D2, D4, D3 are fixed on the
 * boot 2 track. ---- */

/* R2 (Q5, F37): the drain of a newer flip to the SAME address lands between
 * Apply's completed-generation read and its compare-exchange (A, B dropped, A). */
static void r2_drain(void)
{
    A->DisplayFlipCompletedGeneration = 2;
    A->DisplayFlipDisplayedAddress = faddr(0);
    A->DisplayFlipDisplayedAddressValid = 1;
}
static void case_r2_apply_aba(void)
{
    fbegin("r2_apply_aba_same_address");
    NTSTATUS a1 = flip(falloc(0), faddr(0), 0x04u); /* gen 1, address A */
    complete_slot(0);                               /* displayed A, completed 1 */
    A->DisplayFlipPublicationGate |= AGXW_DISPLAY_PUBLICATION_CLOSED;
    NTSTATUS b = flip(falloc(1), faddr(1), 0x04u);  /* dropped B, position 1 */
    A->DisplayFlipPublicationGate &= ~AGXW_DISPLAY_PUBLICATION_CLOSED;
    NTSTATUS a2 = flip(falloc(0), faddr(0), 0x04u); /* gen 2, address A again */
    hk_fired = 0; hk_addr = &A->DisplayFlipDisplayedAddress; hk_skip = 1; hk_fn = r2_drain;
    vblank();                                       /* reports B; Apply races the drain of gen 2 */
    hk_fn = NULL;
    unsigned before = M.report_n;
    vblank();
    int64_t next = M.report_n > before ? M.report[before].value : -1;
    FCHECK(a1 == 0 && b == 0 && a2 == 0 && hk_fired == 1 && A->DisplayFlipCompletedGeneration == 2 &&
               A->DisplayFlipDisplayedAddress == faddr(0) && next == faddr(0),
           "gen 2 (address A=%llx) completed after the drop B=%llx was reported: effective scan address %llx, "
           "next vblank reports %llx (hook fired %d)",
           (unsigned long long)faddr(0), (unsigned long long)faddr(1),
           (unsigned long long)A->DisplayFlipDisplayedAddress, (unsigned long long)next, hk_fired);
}

/* R3 (Q6, F16/F24/F36): poisoned; Publishable reads "no MPO3 pending", then the
 * in-flight pass completes the OLDER MPO3 flip (its direct notify fails: the
 * try-mutex is busy), pends it and ends, then Publishable reads WorkQueued 0. */
static void r3_pass_completes_older(void)
{
    M.synchronize_fails = 1;
    complete_slot_mpo(0);
    M.synchronize_fails = 0;
    A->DisplayFlipWorkQueued = 0;
}
static void case_r3_publishable_toctou(void)
{
    fbegin("r3_publishable_toctou_poisoned");
    NTSTATUS x = mpo3(falloc(0), faddr(0), 0x50u, TRUE, 0u); /* gen 1, slot 0 */
    A->DisplayFlipWorkQueued = 1;                             /* a pass in flight */
    A->DisplayFlipPoisoned = 1;                               /* 3915: publication open */
    NTSTATUS y = mpo3(falloc(1), faddr(1), 0x51u, TRUE, 0u); /* dropped, position 1 */
    hk_fired = 0; hk_addr = &A->DisplayFlipWorkQueued; hk_skip = 0; hk_fn = r3_pass_completes_older;
    vblanks(3);
    hk_fn = NULL;
    uint64_t seq[8] = {0};
    unsigned n = mpo2_sequence(seq, 8);
    FCHECK(x == 0 && y == 0 && hk_fired == 1 && n == 2u && seq[0] == 0x50u && seq[1] == 0x51u,
           "older 0x50 must go out before the drop's 0x51: sequence %llx, %llx (%u reported, hook fired %d)",
           (unsigned long long)seq[0], (unsigned long long)seq[1], n, hk_fired);
}

/* R4 (Q5, F34): an owed drop (publication closed, position 0); a newer MPO3
 * completion is pended behind it; then a poison while a pass is in flight. */
static void case_r4_pending_bypasses_owed_drop(void)
{
    fbegin("r4_newer_pending_mpo3_bypasses_owed_drop");
    A->DisplayFlipPublicationGate |= AGXW_DISPLAY_PUBLICATION_CLOSED;
    NTSTATUS b = mpo3(falloc(0), faddr(0), 0x60u, TRUE, 0u); /* dropped, position 0 */
    A->DisplayFlipPublicationGate &= ~AGXW_DISPLAY_PUBLICATION_CLOSED;
    NTSTATUS c = mpo3(falloc(1), faddr(1), 0x61u, TRUE, 0u); /* gen 1, slot 0 */
    complete_slot_mpo(0);                                     /* pended behind 0x60 (F34) */
    LONG pended = A->DisplayMpo3CompletionPending;
    A->DisplayFlipPoisoned = 1;                               /* 3915: publication open */
    A->DisplayFlipWorkQueued = 1;                             /* a pass still in flight */
    vblank();
    A->DisplayFlipWorkQueued = 0;                             /* the pass ends */
    vblanks(3);
    uint64_t seq[8] = {0};
    unsigned n = mpo2_sequence(seq, 8);
    FCHECK(b == 0 && c == 0 && pended == 1 && n == 2u && seq[0] == 0x60u && seq[1] == 0x61u,
           "the owed 0x60 must go out before the newer 0x61: sequence %llx, %llx (%u reported)",
           (unsigned long long)seq[0], (unsigned long long)seq[1], n);
}

/* A queued plane-list flip that changes only the video, in slot n. */
static PAGXW_DISPLAY_FLIP_SLOT video_slot(unsigned n, HANDLE picture, ULONG64 present_id)
{
    PAGXW_DISPLAY_FLIP_SLOT slot = &A->DisplayFlipSlots[n];
    PAGXW_DISPLAY_MPO_STATE state = AgxwDisplayMpoStateForSlot(A, slot);

    slot->Busy = 1;
    slot->Ready = 1;
    slot->Generation = n + 1u;
    memset(state, 0, sizeof(*state));
    state->Kind = AGXW_DISPLAY_MPO3;
    state->Enabled = TRUE;
    state->DesktopKept = 1u;
    state->Video.Op = AGXW_VIDEO_SHOW;
    state->Video.PresentId = present_id;
    (void)AgxwReferenceDisplayAllocation(A, picture, &state->Video.View);
    return slot;
}

/* Video plane P15: whatever happens to a flip, each picture's reference is
 * given back once, or belongs to the surface that was made from it. */
static void case_video_reference(void)
{
    static const char *const how[] = {"the map fails", "a new surface takes it", "the surface was there"};
    PAGXW_DISPLAY_FLIP_SLOT older, newer;
    PAGXW_DISPLAY_MPO_STATE state;

    for (int map = VIDEO_MAP_FAILS; map <= VIDEO_MAP_CACHED; map++) {
        const LONG kept = map == VIDEO_MAP_NEW ? 1 : 0;

        fbegin("video_reference_ends_with_the_decision");
        A->VideoPlane.Enabled = TRUE;
        model_video_map = map;
        newer = video_slot(1, falloc(5), 0u);
        state = AgxwDisplayMpoStateForSlot(A, newer);
        AgxwDisplayApplyVideo(A, newer, 0u, 2u);
        FCHECK(state->Video.Op == AGXW_VIDEO_KEEP && state->Video.View.Allocation == NULL && FA[5].refs == kept,
               "%s: a decided flip names no picture (op %lu, refs %ld)", how[map], (unsigned long)state->Video.Op,
               (long)FA[5].refs);
        AgxwDisplayApplyVideo(A, newer, 0u, 2u);     /* put back, taken again */
        older = video_slot(0, falloc(6), 0u);        /* and the merge after a wake */
        AgxwDisplayMergeFlip(A, older, newer);
        AgxwDisplayReleaseFlipSlot(A, older);
        FCHECK(FA[6].refs == 1 && state->Video.View.Allocation == (HANDLE)&FA[6],
               "%s: the merge moves the older picture (refs %ld)", how[map], (long)FA[6].refs);
        AgxwDisplayReleaseFlipSlot(A, newer);
        FCHECK(FA[5].refs == kept && FA[6].refs == 0, "%s: nothing is left behind (refs %ld and %ld)", how[map],
               (long)FA[5].refs, (long)FA[6].refs);
    }

    fbegin("video_reference_hidden_or_off");
    A->VideoPlane.Enabled = TRUE;
    newer = video_slot(1, falloc(5), 0u);
    AgxwDisplayMpoStateForSlot(A, newer)->Enabled = FALSE;
    AgxwDisplayApplyVideo(A, newer, 0u, 2u);
    FCHECK(FA[5].refs == 0 && A->VideoPlane.Surface == NULL, "the planes are off: the picture goes back (refs %ld)",
           (long)FA[5].refs);

    /* Merging a desktop flip into a deferred-occluded DesktopKept video flip
     * must dereference Newer's existing desktop allocation and strip
     * FlipImmediate so Video.PresentId / Video.View.Allocation are never
     * dropped or leaked. */
    fbegin("video_merge_releases_deferred_desktop_and_clears_immediate");
    A->VideoPlane.Enabled = TRUE;
    older = &A->DisplayFlipSlots[0];
    older->Busy = 1;
    older->Ready = 1;
    older->Generation = 10u;
    (void)AgxwReferenceDisplayAllocation(A, falloc(4), &older->View);
    A->DisplayFlipSlotSetAddressFlags[0] = AGXW_DISPLAY_FLIP_FLAG_IMMEDIATE | AGXW_DISPLAY_FLIP_FLAG_FROM_SET_ADDRESS;
    memset(AgxwDisplayMpoStateForSlot(A, older), 0, sizeof(AGXW_DISPLAY_MPO_STATE));

    newer = video_slot(1, falloc(5), 0x77u);
    newer->Generation = 11u;
    /* Model AgxwDisplayDeferOccludedFlip having acquired a retry ref on Newer->View.Allocation. */
    (void)AgxwReferenceDisplayAllocation(A, falloc(3), &newer->View);
    state = AgxwDisplayMpoStateForSlot(A, newer);
    AgxwDisplayMergeFlip(A, older, newer);
    AgxwDisplayReleaseFlipSlot(A, older);
    FCHECK(FA[3].refs == 0 && FA[4].refs == 1 && newer->View.Allocation == falloc(4) &&
               FA[5].refs == 1 && state->Video.View.Allocation == falloc(5) &&
               state->Video.PresentId == 0x77u && state->DesktopKept == 0u,
           "merge dereferences replaced deferred desktop and preserves video (refs %ld/%ld/%ld, pid %llu)",
           (long)FA[3].refs, (long)FA[4].refs, (long)FA[5].refs, (unsigned long long)state->Video.PresentId);
    FCHECK((A->DisplayFlipSlotSetAddressFlags[1] & AGXW_DISPLAY_FLIP_FLAG_IMMEDIATE) == 0u &&
               state->FlipImmediate == 0u,
           "merge strips FlipImmediate from MPO3 video flip (flags 0x%lx imm %u)",
           (unsigned long)A->DisplayFlipSlotSetAddressFlags[1], (unsigned)state->FlipImmediate);
    {
        HANDLE held_desktop = newer->View.Allocation;

        AgxwDisplayReleaseFlipSlot(A, newer);
        if (held_desktop != NULL)
            AgxwDereferenceDisplayAllocation(A, held_desktop);
    }
    FCHECK(FA[3].refs == 0 && FA[4].refs == 0 && FA[5].refs == 0,
           "all allocation refs clean after release (%ld/%ld/%ld)",
           (long)FA[3].refs, (long)FA[4].refs, (long)FA[5].refs);

    /* Reverse direction: older carries video SHOW and newer is an immediate
     * desktop-only MPO3 flip (Video.Op == KEEP); merging video into newer
     * must also clear FlipImmediate on newer so the worker never drops the
     * merged video flip. */
    older = video_slot(0, falloc(5), 0x79u);
    newer = &A->DisplayFlipSlots[1];
    memset(newer, 0, sizeof(*newer));
    newer->Busy = 1;
    newer->Ready = AGXW_DISPLAY_FLIP_READY;
    newer->Generation = 2u;
    newer->View.Allocation = falloc(4);
    FA[4].refs++;
    A->DisplayFlipSlotSetAddressFlags[1] =
        AGXW_DISPLAY_FLIP_FLAG_IMMEDIATE | AGXW_DISPLAY_FLIP_FLAG_FROM_SET_ADDRESS;
    state = AgxwDisplayMpoStateForSlot(A, newer);
    memset(state, 0, sizeof(*state));
    state->Kind = AGXW_DISPLAY_MPO3;
    state->Enabled = 1u;
    state->FlipImmediate = 1u;
    state->Video.Op = AGXW_VIDEO_KEEP;
    AgxwDisplayMergeFlip(A, older, newer);
    AgxwDisplayReleaseFlipSlot(A, older);
    FCHECK(state->Video.Op == AGXW_VIDEO_SHOW && state->Video.PresentId == 0x79u &&
               state->Video.View.Allocation == falloc(5) &&
               (A->DisplayFlipSlotSetAddressFlags[1] & AGXW_DISPLAY_FLIP_FLAG_IMMEDIATE) == 0u &&
               state->FlipImmediate == 0u,
           "merging older video into newer immediate desktop flip strips FlipImmediate (flags 0x%lx imm %u)",
           (unsigned long)A->DisplayFlipSlotSetAddressFlags[1], (unsigned)state->FlipImmediate);
    {
        HANDLE held_desktop = newer->View.Allocation;

        AgxwDisplayReleaseFlipSlot(A, newer);
        if (held_desktop != NULL)
            AgxwDereferenceDisplayAllocation(A, held_desktop);
    }
    FCHECK(FA[4].refs == 0 && FA[5].refs == 0,
           "reverse merge refs clean after release (%ld/%ld)",
           (long)FA[4].refs, (long)FA[5].refs);

    /* Recycling an immediate flip slot must never steal an MPO3 slot that
     * carries a video op, Video.PresentId, Video.View.Allocation, or DesktopKept,
     * while still recycling a plain desktop-only immediate MPO3 slot. */
    fbegin("video_immediate_recycle_protected");
    A->VideoPlane.Enabled = TRUE;
    newer = video_slot(1, falloc(5), 0x88u);
    state = AgxwDisplayMpoStateForSlot(A, newer);
    state->DesktopKept = 0u;
    state->FlipImmediate = 1u;
    A->DisplayFlipSlotSetAddressFlags[1] = AGXW_DISPLAY_FLIP_FLAG_IMMEDIATE;
    FCHECK(AgxwDisplayRecycleImmediateFlipSlot(A) == NULL,
           "MPO3 slot with Video.Op=SHOW is never recycled as immediate");
    state->Video.Op = AGXW_VIDEO_HIDE;
    AgxwDereferenceDisplayAllocation(A, state->Video.View.Allocation);
    state->Video.View.Allocation = NULL;
    FCHECK(AgxwDisplayRecycleImmediateFlipSlot(A) == NULL,
           "MPO3 slot with Video.Op=HIDE is never recycled as immediate");
    state->Video.Op = AGXW_VIDEO_KEEP;
    FCHECK(AgxwDisplayRecycleImmediateFlipSlot(A) == NULL,
           "MPO3 slot with Video.PresentId!=0 is never recycled as immediate");
    state->Video.PresentId = 0u;
    state->DesktopKept = 1u;
    FCHECK(AgxwDisplayRecycleImmediateFlipSlot(A) == NULL,
           "MPO3 slot with DesktopKept=1 is never recycled as immediate");
    state->DesktopKept = 0u;
    {
        PAGXW_DISPLAY_FLIP_SLOT recycled = AgxwDisplayRecycleImmediateFlipSlot(A);

        FCHECK(recycled == newer,
               "desktop-only MPO3 immediate slot is still eligible for recycle");
    }
    AgxwDisplayReleaseFlipSlot(A, newer);
}

/* Video plane P6: Windows hands over any 32-bit rectangle (UBSan is on). */
static void case_video_rects_extreme(void)
{
    DXGK_MULTIPLANE_OVERLAY_ATTRIBUTES3 attributes;
    AGXW_DISPLAY_ALLOCATION_VIEW view;
    struct asi_disp_rect src, dst;

    fbegin("video_rects_extreme");
    memset(&attributes, 0, sizeof(attributes));
    memset(&view, 0, sizeof(view));
    view.Width = 1920u;
    view.Height = 1080u;
    attributes.SrcRect = (RECT){0, 0, 1920, 1080};
    attributes.DstRect = (RECT){INT32_MIN, INT32_MIN, INT32_MAX, INT32_MAX};
    attributes.ClipRect = (RECT){0, 0, -1, -1};      /* what a 32-bit difference would give */
    FCHECK(!AgxwVideoRects(A, &view, &attributes, &src, &dst), "the widest destination is refused, not wrapped");
    attributes.DstRect = (RECT){0, 0, 1920, 1080};
    attributes.ClipRect = attributes.DstRect;
    FCHECK(AgxwVideoRects(A, &view, &attributes, &src, &dst) && dst.width == 1920u && dst.height == 1080u,
           "an ordinary one is taken (%u x %u)", dst.width, dst.height);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("INFO FLIPS drop helpers in this tree: %d; switch header %s; this build: switch %s\n",
           HARNESS_FLIP_DROP_HELPERS, HARNESS_SWITCH_HEADER ? "present" : "absent",
           AGXW_FLIP_DROPS_ENABLED ? "ON (the boot 2 track)" : "OFF (boot 178, the package's default)");
#if AGXW_FLIP_DROPS_ENABLED
    frule = "FLIPS";
    case_ordinary();
    case_after_quiesce();
    for (unsigned i = 0; i < sizeof(setters) / sizeof(setters[0]); i++)
        case_poisoned(&setters[i]);
    case_poisoned_stuck();
    case_no_slot();
    case_superseded();
    case_null_allocation();
    case_refusals_kept();
    case_mpo3_poisoned();
    case_plane_off();
    case_evidence();
    case_epoch();
    case_warm_restart();
    case_no_device();
    case_only_when_owed();
    case_each_once();
    case_cleared_at_stop();
    case_vsync_enable_refused();
    case_mpo3_order();
    case_base_plane_off();
    case_mpo3_plane_off();
    case_older_present_pending();
    case_older_mpo3_pending();
    frule = "FLIPS-B2";
    case_r2_apply_aba();
    case_r3_publishable_toctou();
    case_r4_pending_bypasses_owed_drop();
#else
    frule = "FLIPS-OFF";
#if !HARNESS_SWITCH_HEADER && HARNESS_FLIP_DROP_HELPERS == 0
    /* Preserve active ordinary-flip + MPO3 queuing coverage when the removed
     * AGXW_FLIP_DROPS_ENABLED=1 variant is not built. */
    case_ordinary();
#endif
    case_off_null_allocation();
    case_off_display_stopped();
    case_off_publication_closed();
    case_off_poisoned();
    case_off_no_slot();
    case_off_vsync_gate();
    case_off_mpo3_latch();
    case_off_vsync_enable();
    case_off_record();
    case_off_worker_queue();
    case_off_no_lock();
    case_d1_stop_retires();
    case_video_reference();
    case_video_rects_extreme();
#endif
    printf("FLIPS END failures=%u\n", ffails);
    return 0;
}
