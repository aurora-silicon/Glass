#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""J813 unified owner: the ending paths, end to end with the actual bodies.

M2: SetPowerState after a successful unified FULL start (dxgkrnl's shutdown:
monitor D3, then adapter D3 with PowerActionShutdown, ShutdownReset (including
T8142 hardware-pinned PMGR_GPX), ShutdownOff, Hibernate, warm runtime D3
PowerActionNone, busy-render timeout, and GPU-off failure fallback) and monitor
off/on.
M1: RemoveDevice after a unified start that consumed its arm and failed (each
stage), after a preflight refusal (the armed-boot flow: refused boot-time
start, Remove, arm, AddDevice, armed start), before the arm, after a successful
start, and A5 / kept-context paths.

Compiled actual bodies (extracted from the tree, nothing edited):
AppleAgxWddm.c AgxwAddDevice, AgxwLifecycleHasRetainedOwnership,
AgxwLifecycleRecordStartFailure, AgxwFinalizePnpRetainedStop,
AgxwUnifiedStartFailedAfterArm, AgxwG17BackendStart, AgxwCloseAndDrainSubmissions,
AgxwStopGpuDevice, AgxwStopUnified, AgxwStopDevice, AgxwRemoveDevice,
AgxwTdrTransientOwnerMask, AgxwQuiesceGpuDmaFailStop, AgxwSetPowerState,
AgxwStopDeviceAndReleasePostDisplayOwnership, AgxwUnload, AgxwCommitVidPn,
AgxwPresentDdi, AgxwSetVidPnSourceAddressDdi;
AppleAgxWddm.h AgxwIsUnifiedOwner, AgxwUsesAgx3Backend, AgxwNoteFirmwareDownAt,
the KMD wait helpers; AppleAgxWddmUnifiedGpu.c AgxwG17OnPowerState, AgxwG17IrqSilence,
AgxwG17DrainHaltedMailboxes and AgxwG17SynchronizedDrainHwOnly,
AgxwG17SessionStopRetained, AgxwG17SessionSuspendLocked,
AgxwG17ConsumeUnifiedArm and the arm/IRQ statuses; AppleAgxWddmUnifiedRender.c
AgxwG17RenderSuspend; agxw_agx3_boot.c's retained stop and GPU-off (stop_confirm,
on_power_state, PMGR_GFX/PMGR_GPX power_off_domain); AppleDisplay.c +
AppleDisplayAsync.c (built with APPLE_DISPLAY_DIRECT_SESSION=1 as build-macos.sh
builds it) the J813 embedded claim statics,
AppleDisplayDirectEmbeddedRemoveBegin/Complete, AppleDisplayRemoveDeviceCommon,
AppleDisplayLibraryRemoveEmbedded, AppleDisplayLibrarySetDirectResourceInventory,
AppleDisplayLibraryIsPanelPowered, AppleDisplayLibraryIsCommitted,
AppleDisplaySetPowerState; AppleDisplayDirectSessionPlatform.c
AppleDisplayDirectOwnerActive, AppleDisplayDirectOwnerSetPanelPower,
AppleDisplayDirectOwnerPanelOn, AppleDisplayDirectOwnerSuspend;
AppleAgxWddmUnified.c AgxwUnifiedPreflight with its identity, parameter and
RAM-overlap helpers; plus compiled portable cores AppleDisplayDirectCore.c,
AppleDartCore.c, AppleDartHandoffCore.c, AppleDartT8110HandoffMmioCore.c,
agxw_profile.c, agxw_lifecycle.c, agxw_tdr_policy.c, agxw_unified_resources.c,
agxw_unified_admission.c and agxw_unified_noprod.c. AgxwStartDevice's FULL
dispatch is mirrored; its lines are pinned here (source checks). OS, firmware,
DCP session and every G14 hardware entry are modelled; each G14 entry and any
GFX/GFX1 MMIO touch after PMGR_GFX power-off counts as an unexpected hardware
touch.

Writes, in --out (create-only): run/ (e2e.inc, build.log, workflow.log,
cases/*.json), one folder per mutant, and result.json (sha256 of every input,
the cases, the source checks, the mutants). --before-m1 records the tree before
the M1 change: every case outside M1 passes and the M1 cases' failures are
listed.
"""
import argparse
import hashlib
import json
import pathlib
import re
import subprocess
import sys

H = pathlib.Path(__file__).resolve().parent
R = H.parents[1]
sys.path.insert(0, str(H.parent))
import j813_boot_replay

CORE = R / "drivers/AppleAgxWddm/core"
KM = R / "drivers/AppleAgxWddm/km"
DISP = R / "common/display"
DART = R / "drivers/AppleDart"
FILES = {
    "AppleAgxWddm.c": KM / "AppleAgxWddm.c",
    "AppleAgxWddm.h": KM / "AppleAgxWddm.h",
    "AppleAgxWddmUnifiedGpu.c": KM / "AppleAgxWddmUnifiedGpu.c",
    "AppleAgxWddmUnifiedRender.c": KM / "AppleAgxWddmUnifiedRender.c",
    "AppleAgxWddmUnified.c": KM / "AppleAgxWddmUnified.c",
    "AppleDisplay.c": DISP / "AppleDisplay.c",
    "AppleDisplayAsync.c": DISP / "AppleDisplayAsync.c",
    "AppleDisplayDirectSessionPlatform.c": DISP / "AppleDisplayDirectSessionPlatform.c",
    "agxw_agx3_boot.c": CORE / "agxw_agx3_boot.c",
}

FAILED_START = ["failed_start_remove_" + s for s in ("arm_stuck", "marker", "pool", "gpu_boot",
                                                     "queues", "dcp_start", "source_count",
                                                     "flip_start")]
HARD_SHUTDOWN = ["shutdown_d3_shutdown", "shutdown_d3_shutdown_reset"]
POWER_OFF_CASES = ["shutdown_d3_shutdown", "shutdown_d3_reset_t6050",
                   "shutdown_d3_shutdown_off", "sleep_d3_hibernate"]
SHUTDOWN = HARD_SHUTDOWN + ["shutdown_d3_shutdown_off"]
M1_CASES = set(FAILED_START)
GUARD = "(Adapter->J813UnifiedArmConsumed && !Adapter->J813UnifiedShown)"
A5 = ["a5_stop_remove_unload", "a5_release_post_stop_remove_unload"]

# name -> (file, old, new, cases that must FAIL)
MUTANTS = {
    # M1: keep-everything widened to a preflight refusal (the inventory claim
    # alone): the armed-boot flow must catch it (the armed start gets BUSY).
    "m1_widened_to_preflight": (
        "AppleAgxWddm.c", GUARD,
        "(Adapter->J813UnifiedResourcesReady && !Adapter->J813UnifiedShown)",
        ["boot157_unarmed_then_armed", "boundary_armed_admission_refused"]),
    # M1: keyed on the owner predicate (set before the arm, :1394).
    "m1_keyed_on_owner_predicate": (
        "AppleAgxWddm.c", GUARD,
        "(AgxwIsUnifiedOwner(Adapter) && !Adapter->J813UnifiedShown)",
        ["before_arm_remove_arm_gone_at_consumption"]),
    # M1: Remove's keep guard gone: Remove after a failed post-arm start runs
    # Stop and, without a G17 session, the ordinary teardown.
    "m1_guard_removed": (
        "AppleAgxWddm.c",
        "    if (AgxwUnifiedKeepContext(adapter)) {\n        AgxwUnifiedKeepAndCancelCallbacks(adapter, TRUE);\n"
        "        return STATUS_SUCCESS;\n    }\n    {\n        NTSTATUS status = AgxwStopDevice(adapter);",
        "    {\n        NTSTATUS status = AgxwStopDevice(adapter);",
        ["failed_start_remove_arm_stuck", "failed_start_remove_marker", "failed_start_remove_pool"]),
    # M1: the condition ignores commit and present: a shown adapter is kept.
    "m1_epoch_dropped": (
        "AppleAgxWddm.c", GUARD, "Adapter->J813UnifiedArmConsumed",
        ["remove_after_success_unchanged", "a5_after_commit_runs_unified_stop",
         "a5_after_present_runs_unified_stop", "a5_after_flip_runs_unified_stop"]),
    # Ruling 4: the Stop DDI's keep guard missing.
    "m1_stop_guard_missing": (
        "AppleAgxWddm.c",
        "    /* M1 (ruling 4): a kept context is stopped by software only. */\n"
        "    if (adapter != NULL && AgxwUnifiedKeepContext(adapter)) {\n"
        "        AgxwUnifiedKeepAndCancelCallbacks(adapter, FALSE);\n        return STATUS_SUCCESS;\n    }\n",
        "", A5),
    # Ruling 5: a timer left armed after a kept exit (the vsync ExTimer).
    "m1_timer_left_armed": (
        "AppleAgxWddm.c",
        "    if (Adapter->DisplayVsyncTimer != NULL)\n        (VOID)ExCancelTimer(Adapter->DisplayVsyncTimer, NULL);\n",
        "", A5),
    # Ruling 5: the condition ignores the commit.
    "m1_ignores_commit": (
        "AppleAgxWddm.c",
        "    if (NT_SUCCESS(status)) {\n        AgxwUnifiedNoteShown(adapter);\n",
        "    if (NT_SUCCESS(status)) {\n        (VOID)0;\n",
        ["a5_after_commit_runs_unified_stop", "remove_after_success_unchanged"]),
    # Ruling 5: the condition ignores the present.
    "m1_ignores_present": (
        "AppleAgxWddm.c", "        AgxwUnifiedNoteShown(context->Adapter);\n", "        (VOID)0;\n",
        ["a5_after_present_runs_unified_stop"]),
    # Ruling 7: a kept exit (a unified stop failed at stage 1) returns its failing status.
    "m1_kept_exit_failing_status": (
        "AppleAgxWddm.c",
        "            AgxwUnifiedKeepAndCancelCallbacks(adapter, FALSE);\n            return STATUS_SUCCESS;\n        }\n        return status;",
        "            AgxwUnifiedKeepAndCancelCallbacks(adapter, FALSE);\n            return status;\n        }\n        return status;",
        ["stop_stage1_busy_keeps_pin"]),
    # Reviewer fix 1: the present-completion callback left registered on a kept exit.
    "m1_present_callback_left": (
        "AppleAgxWddm.c",
        "    if (InterlockedExchange(&Adapter->DisplayScanoutCallbackRegistered, 0) != 0 &&\n",
        "    if (0 &&\n", ["kept_present_pending_d590"]),
    # Reviewer fix 2: the vsync worker not waited on the Remove exit.
    "m1_vsync_worker_not_waited": (
        "AppleAgxWddm.c",
        "        if (InterlockedCompareExchange(&Adapter->DisplayVsyncRundownCompleted, 1, 0) == 0)\n"
        "            ExWaitForRundownProtectionRelease(&Adapter->DisplayVsyncRundown);\n",
        "        (VOID)0;\n",
        ["kept_vsync_worker_in_flight"]),
    # Reviewer fix 3: SetPowerState on a kept context not guarded.
    "m1_power_on_kept": (
        "AppleAgxWddm.c", "    if (adapter != NULL && adapter->J813UnifiedKept)\n        return STATUS_SUCCESS;\n",
        "", ["kept_set_power_state"]),
    # M1: the flag set on every consumption result, NOT_ARMED included.
    "m1_flag_on_not_armed": (
        "AppleAgxWddmUnifiedGpu.c", "if (NT_SUCCESS(status) || status == AGXW_G17_STATUS_ARM_STUCK) {\n",
        "if (1) {\n", ["before_arm_remove_arm_gone_at_consumption"]),
    # M1: ARM_STUCK not counted as consumed.
    "m1_arm_stuck_not_counted": (
        "AppleAgxWddmUnifiedGpu.c", "if (NT_SUCCESS(status) || status == AGXW_G17_STATUS_ARM_STUCK) {\n",
        "if (NT_SUCCESS(status)) {\n", ["failed_start_remove_arm_stuck"]),
    # M1: the record's key not volatile (could survive a reboot).
    "m1_record_not_volatile": (
        "AppleAgxWddm.c", "REG_OPTION_VOLATILE, &disposition)))", "REG_OPTION_NON_VOLATILE, &disposition)))",
        ["boot157_unarmed_then_armed", "boundary_armed_admission_refused"]),
    # M1 (ruling 6): the arm's consumption does not pin the image.
    "m1_pin_missing": (
        "AppleAgxWddmUnifiedGpu.c", "            AgxwUnifiedPinImageUntilReboot(Adapter);\n", "",
        FAILED_START + ["stop_stage1_busy_keeps_pin", "boot157_unarmed_then_armed"]),
    # M1: the PDO the service thread uses not referenced.
    "m1_pdo_pin_missing": (
        "AppleAgxWddmUnifiedGpu.c",
        "    if (Adapter->PhysicalDeviceObject != NULL)\n        ObReferenceObject(Adapter->PhysicalDeviceObject);\n",
        "", FAILED_START + ["stop_stage1_busy_keeps_pin"]),
    # M1: Remove's record for the runner not written.
    "m1_record_missing": (
        "AppleAgxWddm.c", "        AgxwUnifiedWriteRemoveRecord(adapter);\n", "        (VOID)0;\n",
        ["boot157_unarmed_then_armed", "boundary_armed_admission_refused",
         "before_arm_remove_profile_failure", "before_arm_remove_arm_gone_at_consumption"]),
    # M2: hard shutdown takes the warm D3 path,
    # leaving G17 ASCs running, G17IrqArmed armed, and PMGR_GFX powered on.
    "m2_hard_shutdown_skips_gpu_off": (
        "AppleAgxWddm.c",
        "                    (VOID)AgxwG17RenderSuspend(adapter, ActionType);\n"
        "                    (VOID)AgxwG17RenderStopThermal(adapter);",
        "                    (VOID)AgxwG17RenderSuspend(adapter, PowerActionNone);\n"
        "                    (VOID)AgxwG17RenderStopThermal(adapter);",
        HARD_SHUTDOWN),
    "m2_reset_disarms_live_mailbox": (
        "AppleAgxWddmUnifiedGpu.c",
        "        agxw_agx3_boot_retains_mailbox_on_reset(&p->boot))",
        "        FALSE)",
        ["shutdown_d3_shutdown_reset", "shutdown_d3_reset_j704"]),
    "m2_reset_skips_fifo_drain": (
        "AppleAgxWddmUnifiedGpu.c",
        "            AgxwG17DrainHaltedMailboxes(Adapter, 3u);",
        "            (VOID)0;",
        ["restart_pending_rx", "restart_busy_rx"]),
    "m2_reset_leaves_work_armed": (
        "AppleAgxWddm.c",
        "                        AgxwG17SessionRetainsMailboxOnReset(adapter) &&",
        "                        FALSE &&",
        ["restart_still_running", "shutdown_d3_render_busy"]),
    "m2_reset_skips_second_proof": (
        "AppleAgxWddmUnifiedGpu.c",
        "agxw_agx3_boot_stop_for_reset(&p->boot)",
        "agxw_g17_boot_stop_retained(&p->boot)",
        ["restart_late_idle", "restart_already_faulted"]),
    "m2_reset_retains_other_soc": (
        "AppleAgxWddmUnifiedGpu.c",
        "        agxw_agx3_boot_retains_mailbox_on_reset(&p->boot))",
        "        TRUE)",
        ["shutdown_d3_reset_t6050"]),
    # The GPU goes off without telling the memory speed floor, which then stays up.
    "m2_floor_not_told": (
        "AppleAgxWddmUnifiedGpu.c",
        "    if (p->memory_floor != NULL)\n        p->memory_floor->Report(AppleMemoryFloorGpu, false);\n"
        "    if (p->pmc.raised)\n        (VOID)agxw_g17_pmc_restore(&p->pmc);\n    p->boot.suspended_off = 1u;",
        "    if (p->pmc.raised)\n        (VOID)agxw_g17_pmc_restore(&p->pmc);\n    p->boot.suspended_off = 1u;",
        POWER_OFF_CASES),
    # M2: agx3_boot_gpu_off skips on_power_state(0) before cutting PMGR_GFX,
    # leaving hardware I2A FIFOs undrained and G17IrqArmed armed across power-off.
    "m2_on_power_state_skipped": (
        "agxw_agx3_boot.c",
        "    /* Disarm DIRQL mailbox ISR before cutting PMGR_GFX power (SError safety). */\n"
        "    if (b->ops.on_power_state != NULL)\n"
        "        b->ops.on_power_state(b->ops.context, 0u);",
        "    /* MUTANT: skipped on_power_state(0) */",
        POWER_OFF_CASES),
    # M2: Fast Startup (PowerActionShutdownOff) misclassified as hard shutdown
    # and poisoned, breaking D0 resume.
    "m2_shutdown_off_poisons": (
        "AppleAgxWddm.c",
        "        BOOLEAN isHardShutdown =\n"
        "            (ActionType == PowerActionShutdown ||\n"
        "             ActionType == PowerActionShutdownReset);",
        "        BOOLEAN isHardShutdown =\n"
        "            (ActionType == PowerActionShutdown ||\n"
        "             ActionType == PowerActionShutdownReset ||\n"
        "             ActionType == PowerActionShutdownOff);",
        ["shutdown_d3_shutdown_off"]),
    # M2: a quiesce whose PMGR consistency test always fails is the deliberate
    # VIDEO_TDR_FAILURE bugcheck.
    "m2_quiesce_bugchecks": (
        "AppleAgxWddm.c",
        "if ((!Adapter->PowerDomainsAcquired) != (!Adapter->GpuPower.active))", "if (1)",
        HARD_SHUTDOWN + ["shutdown_d3_owner_busy", "shutdown_d3_render_busy"]),
    # M2: the owner's external panel-power path gone: falls back to internal owner path.
    "m2_external_path_gone": (
        "AppleDisplayDirectSessionPlatform.c",
        "    if (Run->External.active) {\n        if (Run->External.cursor_pending) {",
        "    if (0) {\n        if (Run->External.cursor_pending) {",
        SHUTDOWN + ["monitor_off_on"]),
    # M2: AppleDisplay's J813 owner branch gone: the owner never sees panel power.
    "m2_owner_branch_gone": (
        "AppleDisplayAsync.c",
        "if (AppleDisplayDirectOwnerActive()) {\n        /* J813 gate 6: the internal panel's",
        "if (0) {\n        /* J813 gate 6: the internal panel's",
        ["monitor_off_on_control_no_external"]),
    # Update: a worker that did not end is not asked about.
    "update_worker_ignored": (
        "AppleAgxWddm.c", "        if (!AgxwG17RenderStopThermal(Adapter))\n            AgxwHandoverAbandon(Adapter);",
        "        (VOID)AgxwG17RenderStopThermal(Adapter);", ["handover_worker_stuck"]),
    # Update: the stop does not wait until finished work is reported, or waits for ever.
    "update_report_not_awaited": (
        "AppleAgxWddm.c", "if (ready && AgxwG17RenderFencesOutstanding(Adapter)) {", "if (0) {", ["handover_report_owed"]),
    "update_report_without_limit": (
        "AppleAgxWddm.c", "ready = now - reportStart >= AGXW_STOP_REPORT_100NS;", "ready = FALSE;", ["handover_report_never"]),
    # Update: long work uses up the time for its report, or the report the time for the work.
    "update_report_counted_from_the_start": (
        "AppleAgxWddm.c", "ready = now - reportStart >=", "ready = now - wait.start_100ns >=", ["handover_report_after_long_work"]),
    "update_report_within_the_work_limit": (
        "AppleAgxWddm.c", "                    wait.deadline_100ns += AGXW_STOP_REPORT_100NS;\n", "", ["handover_report_never_at_the_limit"]),
    # Update: the firmware is stopped although the next driver needs it.
    "update_stops_firmware": (
        "AppleAgxWddm.c", "        if (!AgxwHandoverHold(Adapter) &&\n", "        (VOID)AgxwHandoverHold(Adapter);\n        if (1 &&\n",
        ["handover_twice"]),
    # Update: a stop that failed leaves the plan standing.
    "update_plan_after_failed_stop": (
        "AppleAgxWddm.c", "Failed:\n    AgxwHandoverAbandon(Adapter);\n", "Failed:\n", ["handover_flip_busy"]),
    # Update: the once-per-boot marker refuses the driver that starts nothing.
    "update_marker_refuses": (
        "AppleAgxWddm.c", "AgxwClaimStartDeviceMarker() && adapter->Handover == NULL",
        "AgxwClaimStartDeviceMarker()", ["handover_twice"]),
    # Update: the next driver starts the firmware a second time.
    "update_boots_again": (
        "AppleAgxWddm.c", "status = adapter->Handover != NULL ? AgxwG17SessionAdopt(adapter, &adapter->Handover->Gpu)",
        "status = 0 ? AgxwG17SessionAdopt(adapter, &adapter->Handover->Gpu)", ["handover_twice"]),
    # Update: a driver that was given the hardware and was refused is torn down.
    "update_refused_start_torn_down": (
        "AppleAgxWddm.c", "Adapter->J813UnifiedKept || Adapter->Handover != NULL ||", "Adapter->J813UnifiedKept ||",
        ["handover_start_refused"]),
}


# Ruling 11: the other choice for the POST-ownership DDI's status on a kept
# context must pass too (its cases check whichever value is compiled in).
VARIANTS = {
    "release_post_success_choice": (
        "AppleAgxWddm.c", "#define AGXW_UNIFIED_KEPT_RELEASE_POST_STATUS STATUS_NOT_SUPPORTED",
        "#define AGXW_UNIFIED_KEPT_RELEASE_POST_STATUS STATUS_SUCCESS"),
}


def pin(p):
    b = pathlib.Path(p).read_bytes()
    return {"sha256": hashlib.sha256(b).hexdigest(), "bytes": len(b)}


def fn(text, name):
    """The definition of `name`: starts at column 0, '{' before any ';'."""
    for m in re.finditer(r"(?m)^(?:static )?[A-Za-z_][^\n;#(]*\b" + name + r"\(", text):
        brace, semi = text.find("{", m.end()), text.find(";", m.end())
        if brace != -1 and (semi == -1 or brace < semi):
            return text[m.start():text.index("\n}\n", m.start()) + 3]
    raise AssertionError(name)


def mac(text, name):
    m = re.search(r"(?m)^#define " + name + r"\b.*$", text)
    assert m, name
    return m.group(0)


def extract_boot_ops(bt):
    """Extract production AGX3 stop_retained + gpu_off through g_agx3_boot_ops."""
    stop = j813_boot_replay.check_dispatch(bt, fn, "stop_retained")
    assert "return stop_confirm(b, 0);" in stop
    gpu_off = j813_boot_replay.check_dispatch(bt, fn, "gpu_off")
    macros = [
        "BACKSTOP", "STOP_WAIT_US", "STOP_STEP_US", "hw_off", "hw_read32", "hw_write32",
        "M5_GRAPH", "GATING_CONTROL", "GATING_HOLD",
        "CPU_CONTROL", "CPU_RUN", "CPU_STOP_SECOND_CLEAR",
        "PMGR_GPX", "PMGR_GFX", "PS_TARGET", "PS_ACTUAL", "PS_ACTIVE", "PS_PWRGATE",
        "PS_WAS_PWRGATED", "PS_WAS_CLKGATED", "PS_AUTO_ENABLE", "PS_WAIT_US", "PS_STEP_US",
    ]
    parts = ['/* agxw_agx3_boot.c */', '#include "agxw_boot_common.h"']
    parts.extend(mac(bt, key) for key in macros)
    parts.extend(fn(bt, name) for name in (
        "sgx_read", "sgx_write",
        "m5_gating_release", "agxw_g17_boot_m5_gating_release",
        "ticks", "wait_elapsed_us", "wait_expired", "wait_record", "wait_done",
        "wait_timeout", "cpu_stop_all", "stop_confirm", "power_off_domain",
    ))
    parts.append(stop)
    parts.append(gpu_off)
    parts.append("""
static const struct agxw_boot_backend_ops g_agx3_boot_ops = {
    .name = "agx3",
    .stop_retained = agx3_boot_stop_retained,
    .gpu_off = agx3_boot_gpu_off,
};
static const struct agxw_boot_backend_ops g_g15_boot_ops, g_g14_v27_2_boot_ops,
    g_g18_boot_ops, g_g16x_boot_ops;
""")
    parts.extend(fn(bt, name) for name in (
        "agxw_boot_backend_for_config", "agxw_boot_ops",
        "agxw_agx3_boot_retains_mailbox_on_reset",
        "agxw_g17_boot_stop_retained", "agxw_agx3_boot_stop_for_reset", "agxw_g17_boot_gpu_off",
    ))
    return parts


def extract(src):
    k = src["AppleAgxWddm.c"]
    h = src["AppleAgxWddm.h"]
    g = src["AppleAgxWddmUnifiedGpu.c"]
    r = src["AppleAgxWddmUnifiedRender.c"]
    d = src["AppleDisplay.c"]
    da = src["AppleDisplayAsync.c"]
    dp = src["AppleDisplayDirectSessionPlatform.c"]

    parts = ["/* AppleAgxWddm.h */"]
    parts += [fn(h, n) for n in ("AgxwUnifiedExpectedProfileId", "AgxwIsUnifiedOwner",
                                 "AgxwUsesAgx3Backend", "AgxwNoteFirmwareDownAt")]
    nfd = mac(h, "AgxwNoteFirmwareDown")
    parts += [nfd + "\n" + h.split(nfd, 1)[1].split("\n", 2)[1]]
    parts += [fn(h, n) for n in ("AgxwKmdWaitBegin", "AgxwKmdWaitExpired", "AgxwKmdWaitStep",
                                 "AgxwKmdWaitDone")]

    parts += ["/* AppleDisplayDirectSessionPlatform.c */"]
    parts += [fn(dp, n) for n in ("AppleDisplayDirectOwnerActive",
                                  "AppleDisplayDirectOwnerSetPanelPower",
                                  "AppleDisplayDirectOwnerPanelOn",
                                  "AppleDisplayDirectOwnerSuspend")]

    parts += ["/* AppleDisplay.c */"]
    i = d.index("static PAPPLE_DISPLAY_DEVICE AppleDisplayDirectEmbeddedDevice;")
    parts += [d[i:d.index("};\n", i) + 3]]
    parts += [fn(d, n) for n in ("AppleDisplayDirectEmbeddedRemoveBegin",
                                 "AppleDisplayDirectEmbeddedRemoveComplete",
                                 "AppleDisplayRemoveDeviceCommon",
                                 "AppleDisplayLibraryRemoveEmbedded",
                                 "AppleDisplayLibrarySetDirectResourceInventory",
                                 "AppleDisplayLibraryIsPanelPowered",
                                 "AppleDisplayLibraryIsCommitted")]
    parts += ["/* AppleDisplayAsync.c */", fn(da, "AppleDisplaySetPowerState")]

    parts += ["/* AppleAgxWddmUnified.c */"]
    parts += [fn(src["AppleAgxWddmUnified.c"], n) for n in ("AgxwUnifiedReadParameter",
                                                           "AgxwUnifiedRamOverlap",
                                                           "AgxwUnifiedIdentity",
                                                           "AgxwUnifiedReadArms",
                                                           "AgxwUnifiedPreflight")]

    parts += extract_boot_ops(src["agxw_agx3_boot.c"])

    parts += ["/* AppleAgxWddmUnifiedGpu.c */",
              mac(g, "AGXW_G17_STATUS_NOT_ARMED"),
              mac(g, "AGXW_G17_STATUS_ARM_STUCK"),
              mac(g, "AGXW_G17_IRQ_HELD"),
              mac(g, "AGXW_G17_I2A_CONTROL"), mac(g, "AGXW_G17_I2A_EMPTY"),
              mac(g, "AGXW_G17_I2A_RECV0"), mac(g, "AGXW_G17_I2A_RECV1"),
              fn(g, "AgxwG17IrqSilence"),
              fn(g, "AgxwG17SynchronizedDrainHwOnly"),
              fn(g, "AgxwG17DrainHaltedMailboxes"),
              fn(g, "AgxwG17OnPowerState"),
              fn(g, "AgxwG17SessionStopRetainedNow"),
              fn(g, "AgxwG17SessionStopRetained"),
              fn(g, "AgxwG17SessionRetainsMailboxOnReset"),
              fn(g, "AgxwG17SessionSuspendLocked")]
    if "static volatile LONG AgxwUnifiedImagePinned;" in g:
        parts += ["static volatile LONG AgxwUnifiedImagePinned;",
                  fn(g, "AgxwUnifiedPinImageUntilReboot")]
    else:  # trees before ruling 6
        parts += ["static volatile LONG AgxwUnifiedImagePinned;"]
    parts += [fn(g, "AgxwG17ConsumeUnifiedArm")]

    parts += ["/* AppleAgxWddmUnifiedRender.c */",
              fn(r, "AgxwG17RenderSuspend")]

    parts += ["/* AppleAgxWddm.c */"]
    if re.search(r"(?m)^static VOID AgxwUnifiedWriteRemoveRecord\(", k):
        i = k.index("#define AGXW_UNIFIED_REMOVE_KEY")
        parts += [k[i:k.index("\n", k.index("\n", i) + 1) + 1],
                  fn(k, "AgxwUnifiedWriteRemoveRecord")]
    else:  # the tree before M1
        parts += ["static VOID AgxwUnifiedWriteRemoveRecord(PAGXW_ADAPTER a) { (void)a; }"]
    parts += [mac(k, "AGXW_STOP_REPORT_100NS")]
    if "#define AGXW_UNIFIED_KEPT_RELEASE_POST_STATUS" in k:
        parts += [mac(k, "AGXW_UNIFIED_KEPT_RELEASE_POST_STATUS")]
    else:  # trees before commit B
        parts += ["#define AGXW_UNIFIED_KEPT_RELEASE_POST_STATUS STATUS_NOT_SUPPORTED"]
    for n in ("AgxwUnifiedKeepContext", "AgxwUnifiedKeepAndCancelCallbacks", "AgxwUnifiedNoteShown"):
        if re.search(r"(?m)^static [A-Z]+ " + n + r"\(", k):
            parts += [fn(k, n)]
    if "static PDEVICE_OBJECT volatile AgxwRunningPdo;" in k:
        parts += ["static PDEVICE_OBJECT volatile AgxwRunningPdo;",
                  fn(k, "AgxwForgetRunningPdo")]
    else:
        parts += ["static VOID AgxwForgetRunningPdo(PAGXW_ADAPTER a) { (void)a; }"]
    parts += [fn(k, n) for n in ("AgxwAddDevice", "AgxwLifecycleHasRetainedOwnership",
                                 "AgxwLifecycleRecordStartFailure", "AgxwFinalizePnpRetainedStop",
                                 "AgxwUnifiedStartFailedAfterArm", "AgxwG17BackendStart",
                                 "AgxwCloseAndDrainSubmissions", "AgxwStopGpuDevice",
                                 "AgxwStopUnified", "AgxwStopDevice", "AgxwRemoveDevice",
                                 "AgxwTdrTransientOwnerMask", "AgxwQuiesceGpuDmaFailStop",
                                 "AgxwSetPowerState", "AgxwStopDeviceAndReleasePostDisplayOwnership",
                                 "AgxwUnload", "AgxwCommitVidPn")]
    for n, stub in (("AgxwPresentDdi", "static NTSTATUS AgxwPresentDdi(HANDLE h, DXGKARG_PRESENT *p) "
                     "{ return AgxwPresent(h, p); }"),
                    ("AgxwSetVidPnSourceAddressDdi", "static NTSTATUS AgxwSetVidPnSourceAddressDdi(const HANDLE h, "
                     "const DXGKARG_SETVIDPNSOURCEADDRESS *a) { return AgxwSetVidPnSourceAddress(h, a); }")):
        parts += [fn(k, n) if re.search(r"(?m)^static NTSTATUS " + n + r"\(", k) else stub]
    return "\n".join(parts) + "\n"


def source_checks(src):
    """The mirrored preflight lines, and where the M1 flag can live."""
    pre = fn(src["AppleAgxWddmUnified.c"], "AgxwUnifiedPreflight")
    start = fn(src["AppleAgxWddm.c"], "AgxwStartDevice")
    km = {p.name: p.read_text() for p in sorted(KM.glob("*.c"))}
    disp = {p.name: p.read_text() for p in sorted(DISP.glob("*.c"))}
    out = {
        "preflight top refusal = the five fields e2e.c mirrors":
            "if (Adapter->J813UnifiedResourcesReady || Adapter->Started ||\n"
            "        Adapter->HardwarePrepared || Adapter->FirmwareBooted ||\n"
            "        Adapter->G17Session != NULL)\n        return STATUS_INVALID_DEVICE_STATE;" in pre,
        "preflight claims through AppleDisplayLibrarySetDirectResourceInventory, ready only on success":
            "status = AppleDisplayLibrarySetDirectResourceInventory(&Adapter->Display," in pre and
            re.search(r"if \(NT_SUCCESS\(status\)\) \{[\s\S]*?Adapter->J813UnifiedResources = inventory;"
                      r"[\s\S]*?KeMemoryBarrier\(\);\s*Adapter->J813UnifiedResourcesReady = TRUE;", pre)
            is not None,
        "preflight reads the arms, never consumes or deletes them":
            "AgxwG17Consume" not in pre and "ZwDeleteValueKey" not in pre,
        "preflight sets J813NoGpuProducer only when admitted, else STATUS_NOT_SUPPORTED":
            "if (admitted) {" in pre and "Adapter->J813NoGpuProducer = TRUE;\n        return STATUS_SUCCESS;"
            in pre and "return NT_SUCCESS(status) ? STATUS_NOT_SUPPORTED : status;" in pre,
        "StartDevice: a refused preflight returns before the backend start":
            "if (!NT_SUCCESS(unifiedStatus)) return unifiedStatus;\n        if (unified) return "
            "AgxwG17BackendStart(" in start,
        "J813UnifiedResourcesReady / J813UnifiedArmConsumed are written only as adapter members":
            all(re.search(r"(?<![>.\w])" + n + r"\s*=[^=]", t) is None
                for t in list(km.values()) + list(disp.values())
                for n in ("J813UnifiedResourcesReady", "J813UnifiedArmConsumed")),
        "no file-scope variable and no registry value carries either flag":
            all(re.search(r"(?m)^[^ \t/*].*\b(J813UnifiedResourcesReady|J813UnifiedArmConsumed)\b",
                          t) is None and
                re.search(r'L"[^"]*(ResourcesReady|ArmConsumed)[^"]*"', t) is None
                for t in list(km.values()) + list(disp.values())),
        "the pin is never released: no ObDereferenceObject on AgxwDriverObject or a PhysicalDeviceObject":
            all(re.search(r"ObDereferenceObject\(\s*(AgxwDriverObject|[\w>.-]*PhysicalDeviceObject)", t) is None
                for t in km.values()),
        "AgxwUnload stays empty and nothing in km/ calls AppleDisplayDirectOwnerStop":
            re.sub(r"\s", "", fn(src["AppleAgxWddm.c"], "AgxwUnload")) == "staticVOIDAgxwUnload(VOID){}" and
            all("AppleDisplayDirectOwnerStop" not in t for t in km.values()),
        "the only file-static state on the claim path is the display core's claim, released by "
        "AppleDisplayDirectEmbeddedRemoveComplete (run)":
            "static PAPPLE_DISPLAY_DEVICE AppleDisplayDirectEmbeddedDevice;" in src["AppleDisplay.c"] and
            "AppleDisplayDirectEmbeddedDevice = NULL;" in fn(src["AppleDisplay.c"],
                                                             "AppleDisplayDirectEmbeddedRemoveComplete"),
        "agxw_g17_boot_stop_retained and agxw_g17_boot_gpu_off dispatch J813 AGX3 through g_agx3_boot_ops":
            bool(j813_boot_replay.stop_retained(src["agxw_agx3_boot.c"], fn, mac, cpu_constants=True)) and
            bool(j813_boot_replay.check_dispatch(src["agxw_agx3_boot.c"], fn, "gpu_off")),
    }
    return out


def build_and_run(src, out):
    out.mkdir(parents=True, exist_ok=False)
    (out / "cases").mkdir()
    (out / "e2e.inc").write_text(extract(src))
    cc = str(pathlib.Path("/opt/homebrew/opt/llvm/bin/clang").resolve())
    cmd = [cc, "-std=c17", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
           "-Wno-unused-parameter", "-Wno-unused-but-set-variable", "-Wno-unused-variable",
           "-Wno-unused-label", "-fsanitize=address,undefined", "-g",
           "-DAPPLE_DISPLAY_DIRECT_SESSION=1",
           "-I" + str(CORE), "-I" + str(DISP), "-I" + str(DART), "-I" + str(out), "-I" + str(H),
           "-o", str(out / "workflow"),
           str(H / "e2e.c"),
           str(CORE / "agxw_contract.c"),
           str(CORE / "agxw_profile.c"),
           str(CORE / "agxw_lifecycle.c"),
           str(CORE / "agxw_tdr_policy.c"),
           str(CORE / "agxw_unified_resources.c"),
           str(CORE / "agxw_unified_admission.c"),
           str(CORE / "agxw_unified_noprod.c"),
           str(DISP / "AppleDisplayDirectCore.c"),
           str(DART / "AppleDartCore.c"),
           str(DART / "AppleDartHandoffCore.c"),
           str(DART / "AppleDartT8110HandoffMmioCore.c")]
    p = subprocess.run(cmd, capture_output=True, text=True)
    (out / "build.log").write_text(p.stdout + p.stderr)
    if p.returncode != 0:
        return {"result": "build-error", "command": cmd, "log": p.stderr[-3000:]}
    q = subprocess.run([str(out / "workflow"), str(out / "cases")], capture_output=True,
                       text=True, timeout=600)
    (out / "workflow.log").write_text(q.stdout + q.stderr)
    cases = {}
    for f in sorted((out / "cases").glob("*.json")):
        c = json.loads(f.read_text())
        cases[c["case"]] = c
    try:
        summary = json.loads(q.stdout.strip().splitlines()[-1])
    except (ValueError, IndexError):
        summary = {"result": "FAIL", "checks": 0}
    return {"result": summary.get("result"), "checks": summary.get("checks"),
            "failures": summary.get("failures"), "returncode": q.returncode,
            "failed_cases": sorted(n for n, c in cases.items() if c["failures"] != 0),
            "cases": cases, "command": cmd}


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out", type=pathlib.Path, required=True)
    ap.add_argument("--before-m1", action="store_true")
    a = ap.parse_args()
    out = a.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    src = {n: p.read_text() for n, p in FILES.items()}
    inputs = list(FILES.values()) + [
        j813_boot_replay.SOURCE,
        CORE / "agxw_agx3_boot.h", CORE / "agxw_boot_common.h",
        CORE / "agxw_contract.c", CORE / "agxw_contract.h",
        CORE / "agxw_profile.c", CORE / "agxw_profile.h",
        CORE / "agxw_lifecycle.c", CORE / "agxw_lifecycle.h",
        CORE / "agxw_tdr_policy.c", CORE / "agxw_tdr_policy.h", CORE / "agxw_kmd_wait.h",
        CORE / "agxw_unified_resources.c", CORE / "agxw_unified_resources.h",
        CORE / "agxw_unified_admission.c", CORE / "agxw_unified_admission.h",
        CORE / "agxw_unified_noprod.c", CORE / "agxw_unified_noprod.h",
        DISP / "AppleDisplayDirectCore.c", DISP / "AppleDisplayDirectCore.h",
        DART / "AppleDartCore.c", DART / "AppleDartHandoffCore.c",
        DART / "AppleDartT8110HandoffMmioCore.c",
        H / "e2e.c", H / "run.py", H / "README.md",
    ]
    before = {str(p.relative_to(R)): pin(p) for p in inputs}
    result = build_and_run(src, out / "run")
    head = subprocess.run(["git", "-C", str(R), "rev-parse", "HEAD"], capture_output=True,
                          text=True).stdout.strip()
    dirty = subprocess.run(["git", "-C", str(R), "status", "--porcelain", "--", "drivers",
                            "integration/j813-unified-power"], capture_output=True,
                           text=True).stdout.strip()
    checks = source_checks(src)
    failed = set(result.get("failed_cases") or [])
    if a.before_m1:
        ok = (result.get("returncode") is not None and failed and failed <= M1_CASES)
    else:
        ok = result.get("result") == "PASS" and result.get("returncode") == 0
    ok = bool(ok) and all(checks.values())
    mutants = []
    for name, (f, old, new, must_fail) in MUTANTS.items():
        entry = {"name": name, "file": f, "must_fail": must_fail, "anchor_count": src[f].count(old)}
        if entry["anchor_count"] != 1:
            entry["verdict"] = "anchor-absent" if a.before_m1 and name.startswith("m1_") \
                else "invalid-anchor"
        else:
            m = dict(src)
            m[f] = m[f].replace(old, new)
            r = build_and_run(m, out / ("mutant-" + name))
            entry["failed_cases"] = r.get("failed_cases")
            entry["mutant_result"] = r.get("result")
            entry["verdict"] = ("killed" if set(must_fail) <= set(r.get("failed_cases") or [])
                                else "survived")
        mutants.append(entry)
    ok = ok and all(e["verdict"] in ("killed", "anchor-absent") for e in mutants)
    variants = []
    if not a.before_m1:
        for name, (f, old, new) in VARIANTS.items():
            entry = {"name": name, "file": f, "anchor_count": src[f].count(old)}
            if entry["anchor_count"] == 1:
                m = dict(src)
                m[f] = m[f].replace(old, new)
                r = build_and_run(m, out / ("variant-" + name))
                entry["result"], entry["failed_cases"] = r.get("result"), r.get("failed_cases")
            variants.append(entry)
        ok = ok and all(v.get("result") == "PASS" for v in variants)
    after = {str(p.relative_to(R)): pin(p) for p in inputs}
    report = {
        "result": ("before-m1-as-expected" if a.before_m1 and ok else
                   "PASS" if ok and before == after else "FAIL"),
        "mode": "before-m1" if a.before_m1 else "full",
        "git_head": head, "source_dirty": bool(dirty), "inputs_stable": before == after,
        "checks": result.get("checks"), "failed_cases": result.get("failed_cases"),
        "source_checks": checks, "cases": result.get("cases"), "mutants": mutants,
        "variants": variants if not a.before_m1 else [],
        "inputs": before, "command": result.get("command"), "hardware_qualified": False,
        "limits": ["OS, firmware, DCP session and G14 hardware entries are modelled; every "
                   "G14 ASC/RTKit/PMGR/DCP-RTKit entry and any post-PMGR_GFX-off GFX/GFX1 "
                   "MMIO access counts as an unexpected hardware touch.",
                   "AgxwStartDevice's three-line FULL dispatch is mirrored (pinned in "
                   "source_checks); the preflight itself is actual, fed a modelled 16-entry "
                   "translated resource list + 2 G17 interrupts built from agxw_agx3_boot.h "
                   "and AppleDisplayDirectCore.h constants.",
                   "G17 hard shutdown / Fast Startup / Hibernate run actual AgxwSetPowerState, "
                   "AgxwG17RenderSuspend, AgxwG17SessionSuspendLocked, agxw_g17_boot_gpu_off "
                   "(agx3_boot_gpu_off -> stop_confirm -> AgxwG17OnPowerState -> power_off_domain).",
                   "The owner's swaps (asi_direct_external_panel_power / asi_direct_owner_panel_power) "
                   "are recorded at the session boundary, not run on DCP silicon.",
                   "That PnP removes the device after a failed start and the restart runs "
                   "AddDevice is dxgkrnl/PnP behaviour, modelled here, not observed."],
        "artifacts": {str(p.relative_to(out)): pin(p) for p in out.rglob("*")
                      if p.is_file() and p.name != "result.json"},
    }
    (out / "result.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps({k: report[k] for k in ("result", "checks", "failed_cases")} |
                     {"source_checks_ok": all(checks.values())} |
                     {"mutants": {e["name"]: e["verdict"] for e in mutants}} |
                     {"variants": {v["name"]: v.get("result") for v in (variants if not a.before_m1 else [])}}))
    print("receipt", out / "result.json", pin(out / "result.json")["sha256"])
    return 0 if report["result"] in ("PASS", "before-m1-as-expected") else 1


if __name__ == "__main__":
    sys.exit(main())
