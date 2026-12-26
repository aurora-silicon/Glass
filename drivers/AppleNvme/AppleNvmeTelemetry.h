/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_NVME_TELEMETRY_H
#define NTASI_APPLE_NVME_TELEMETRY_H

#include <stddef.h>
#include <stdint.h>

/* Stable "ANT2" framing magic; header.version selects the payload schema. */
#define APPLE_NVME_TELEMETRY_MAGIC UINT32_C(0x32544e41)
#define APPLE_NVME_TELEMETRY_VERSION 4u

enum apple_nvme_telemetry_record_type {
    AppleNvmeTelemetryCommon = 1,
    AppleNvmeTelemetryRegisters,
    AppleNvmeTelemetrySqe,
    AppleNvmeTelemetryTcb,
    AppleNvmeTelemetryCqe,
    AppleNvmeTelemetrySleep, /* trial builds only */
};

#pragma pack(push, 1)
struct apple_nvme_telemetry_header {
    uint32_t magic;
    uint16_t version;
    uint16_t record_type;
    uint32_t payload_size;
    uint32_t sequence;
};

struct apple_nvme_telemetry_common {
    struct apple_nvme_telemetry_header header;
    uint32_t stage;
    int32_t status;
    uint32_t substage;
    uint32_t opcode;
    uint32_t queue_admin;
    uint32_t cq_head;
    uint32_t cq_phase;
    uint32_t last_tcb_status;
    uint64_t last_result;
    uint32_t completion_status_tag;
    uint32_t controller_flags;
    uint32_t rtkit_flags;
    uint32_t rtkit_iop_power;
    uint32_t rtkit_ap_power;
    uint32_t rtkit_system_endpoints;
    uint32_t asc_cpu_control;
    uint32_t asc_a2i_control;
    uint32_t asc_i2a_control;
    uint32_t pmgr_apcie_st;
    uint32_t pmgr_ans2;
    uint32_t pmgr_apcie_st_sys;
    uint32_t pmgr_apcie_st1_sys;
    uint32_t sart_entry_counts;
    uint32_t interrupt_claims;
    uint32_t interrupt_pending_observations;
    uint32_t profile;
    uint32_t pmgr_active_domain;
    uint32_t pmgr_last_read;
    uint32_t pmgr_last_write;
    uint32_t pmgr_reads;
    uint32_t pmgr_writes;
};

struct apple_nvme_telemetry_registers {
    struct apple_nvme_telemetry_header header;
    uint64_t cap;
    uint32_t cc;
    uint32_t csts;
    uint32_t boot_status;
    uint32_t aqa;
    uint64_t asq;
    uint64_t acq;
    uint32_t db_asq;
    uint32_t db_acq;
    uint32_t db_iosq;
    uint32_t db_iocq;
    uint32_t linear_sq_ctrl;
    uint32_t db_linear_asq;
    uint32_t db_linear_iosq;
    uint32_t nvmmu_num;
    uint64_t nvmmu_asq_base;
    uint64_t nvmmu_iosq_base;
    uint32_t nvmmu_tcb_inval;
    uint32_t nvmmu_tcb_stat;
    uint32_t failure_operation;
    uint32_t failure_register;
    uint32_t failure_observed;
    uint32_t failure_expected;
    uint32_t failure_mask;
    uint32_t failure_attempts;
    uint32_t failure_fault_id;
    uint32_t failure_completion_code;
};

struct apple_nvme_telemetry_sqe {
    struct apple_nvme_telemetry_header header;
    uint8_t bytes[64];
};

struct apple_nvme_telemetry_tcb {
    struct apple_nvme_telemetry_header header;
    uint8_t bytes[128];
};

struct apple_nvme_telemetry_cqe {
    struct apple_nvme_telemetry_header header;
    uint8_t bytes[16];
};

/* A disk that came back from a SoC sleep (AppleNvmeSleepCore.h R4, R17). */
struct apple_nvme_telemetry_sleep {
    struct apple_nvme_telemetry_header header;
    uint32_t parks;
    uint32_t returns;
    uint32_t refusals;
    uint32_t restart_us; /* from the run bit to the controller's start */
    uint32_t sart_written;
    uint16_t sart_changed;
    uint16_t sart_armed;
    uint16_t sart_refused;
    uint16_t sart_slot;
    uint32_t sart_config; /* what that slot read */
    uint32_t sart_paddr;
    uint32_t sart_size;
};
#pragma pack(pop)

/* ==========================================================================
 * Desktop-readable start telemetry (REG_BINARY, driver software key)
 * ==========================================================================
 *
 * WHY THIS EXISTS, given the five StorPort records above already carry more
 * detail than this one does.
 *
 * The records above go out through StorPortLogSystemEvent. Reading them needs
 * the System event log parsed offline by ABG diagnostics,
 * on a host with the target's disk mounted -- and the other channel, ANS_LOG,
 * needs a kernel debugger or a live hypervisor hold. Neither is available from
 * a running Windows desktop, which is where the operator actually is. So
 * "ACPI\NTAS2003 problem_status = 0xC0000001" has, historically, been the
 * entire diagnosis: a StorPort-level "did not start" that names no stage.
 *
 * 0xC0000001 in particular is a LATER failure than the 0xC0000182 it replaced.
 * 0xC0000182 was SP_RETURN_BAD_CONFIG out of HwFindAdapter (the _CRS gate).
 * 0xC0000001 is HwPassiveInitialize returning FALSE, i.e. StartHardware()
 * refused somewhere inside ASC/SART/RTKit/NVMe bring-up -- and which of those
 * fourteen stages it was is exactly what nobody can see. This record answers
 * that from regedit.
 *
 * It matters more than usual right now: Mu's AppleNANDStorageDxe
 * ExitBootServices handler halts the ANS coprocessor and clears all 16 SART
 * entries, so this driver is bringing ANS up from cold for the first time in
 * the project's history. Every stage past AppleNvmeStartSartInit is executing
 * against hardware state no previous boot has produced.
 *
 * WHERE IT IS WRITTEN, and why that took an argument.
 *
 * A StorPort miniport has no WDFDEVICE, so
 * WdfDeviceOpenRegistryKey(PLUGPLAY_REGKEY_DRIVER) -- the mechanism
 * AppleBcmWifi and AppleDart use -- is not available to it. The three
 * candidate StorPort routes are:
 *
 *   StorPortRegistryWriteAdapterKey()  writes under
 *       HKLM\SYSTEM\CurrentControlSet\Enum\<instance>\Device Parameters.
 *       That is the DEVICE key. REJECTED: this repository has a documented
 *       defect where device-key telemetry was silently lost (see
 *       drivers/AppleBcmWifi/AppleBcmWifi.c around line 293), and the device
 *       key is not guaranteed to be there for a devnode that never started --
 *       which is the only case this record is for.
 *
 *   StorPortRegistryWrite()  writes under the SERVICE's
 *       Parameters\Device<N> subkey. Available, but it is the legacy
 *       SCSI-port compatibility path and it is not the driver key either.
 *
 *   StorPortGetDeviceObjects() -> PDO -> IoOpenDeviceRegistryKey(PDO,
 *       PLUGPLAY_REGKEY_DRIVER, ...) -> ZwSetValueKey().  THIS ONE. It reaches
 *       the genuine driver software key,
 *       HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e97b-e325-11ce-bfc1-
 *       08002be10318}\<NNNN>, the same key the two KMDF drivers write. A
 *       miniport CAN reach its own driver key; it just has to go through its
 *       PDO to do it.
 *
 * The service key remains as a FALLBACK ONLY, taken when
 * StorPortGetDeviceObjects or the driver-key open fails, and the record says
 * which one it landed in via `publish_target`. A fallback that could not be
 * distinguished from the primary would be worse than no fallback.
 *
 * Both writes need PASSIVE_LEVEL. StartHardware() runs at PASSIVE_LEVEL from
 * HwPassiveInitialize, but ALSO from HwResetBus and HwAdapterControl, which do
 * not. The publisher therefore checks IRQL and skips rather than bugchecking:
 * a diagnostic facility must never be the thing that kills the machine.
 */

#define APPLE_NVME_START_TELEMETRY_SIGNATURE UINT32_C(0x52534e41) /* "ANSR" */
/*
 * v2 (2026-08-01) APPENDS the RTKit boot trace and the pre-start ANS snapshot.
 * Every v1 offset is unchanged, so a v1 decoder reads a v2 record correctly and
 * simply does not see the tail; `size` says how much is present.
 *
 * WHY: v1 could not tell the three places ntasi_rtkit_runtime_boot() returns
 * -22 apart, and its `last_substage` is the NVMe controller's substage, which
 * is still 0 at RTKit-boot and therefore says nothing there.
 */
/*
 * v3 (2026-08-01) APPENDS the coprocessor-execution evidence and the ANS2
 * reset trace.  Every v1/v2 offset is unchanged.
 *
 * WHY: v2 could say WHICH wait timed out but not WHETHER THE COPROCESSOR WAS
 * EXECUTING AT ALL.  The J414s capture read asc_cpu_control = 0x10 -- which
 * this driver had just written -- while the mailbox FIFO counters said the IOP
 * had never run: A2I control 0x00100101 decodes (m1n1
 * proxyclient/m1n1/hw/asc.py:5-12) as ENABLE=1, WPTR=1, RPTR=0, FIFOCNT=1 --
 * one message queued and NEVER READ -- and I2A control 0x00020001 as EMPTY
 * with WPTR=RPTR=0, never written.  CPU_STATUS (0x48) answers that directly,
 * and the reset trace says whether the one operation that can make a halted
 * ANS restart was performed and converged.
 */
/*
 * v4 (2026-08-01, same day) APPENDS the ps_ans2 derivation trace.  Every
 * v1/v2/v3 offset is unchanged.
 *
 * WHY: the v3 build shipped the reset and the machine reported
 * pmgr_ans2_reset_status = -1000 ("never attempted") with rtkit_boot_path = 3.
 * The fix was present and inert, and the record could not say which of the
 * four gates in MapResources refused.  v4 names the gate and publishes the
 * inputs it judged.
 */
/*
 * v11 (2026-08-01) APPENDS the ten-register ANS-block reset probe, the
 * bring-up shape actually handed to the RTKit runtime, and the cold-path
 * mailbox drain.  Every v1..v10 offset is unchanged.
 *
 * WHY: the v10 record reported nvme_boot_status == APPLE_ANS_BOOT_STATUS_OK
 * both at entry AND after a ps_ans2 reset that returned converged, with
 * rtkit_messages_received == 0.  That is consistent with two opposite
 * diagnoses -- an inert reset, or a BOOT_STATUS that simply survives a real
 * one -- and no field in v10 can separate them.  It also could not say which
 * of the references' bring-up shapes the runtime performed, because the
 * runtime performed a single blended shape on every path.
 */
/*
 * Version 13 appends pmgr_gate_blocked_mmio / pmgr_gate_first_blocked.  v12
 * proved the bring-up ran in the right ORDER; v13 proves the order cannot be
 * bypassed, because the accessors themselves now refuse ANS-domain MMIO until
 * a PMGR readback has said the domains are ACTIVE.  Without these two fields
 * "the gate never had to act" and "the gate does not exist" are the same
 * bytes, and that distinction is the whole point of the change.
 */
/*
 * Version 14 appends the three mapped aperture VAs and aperture_map_flags,
 * so "the domain was off" and "the pointer was never a virtual address" stop
 * producing identical records.  See the 2026-08-02 note on asc_base_va.
 */
#define APPLE_NVME_START_TELEMETRY_VERSION 14u
/* The REG_BINARY value NAME is deliberately frozen at ...V1: it is what the
 * operator's read command names, and the record self-describes with `version`
 * and `size`.  Renaming it would strand every existing capture script. */
#define APPLE_NVME_START_TELEMETRY_VALUE L"AppleNvmeStartTelemetryV1"

/*
 * Explicit success marker. ABSENCE IS THE EVIDENCE: a record whose
 * success_marker is zero describes an adapter that never reached
 * "namespace ready", no matter what the devnode says. It is written at exactly
 * one place, the last line of StartHardware()'s success path.
 */
#define APPLE_NVME_START_TELEMETRY_LIVE UINT32_C(0x4556494c) /* "LIVE" */

/* Fixed by the ABI, NOT by APPLE_NVME_PMGR_DOMAIN_COUNT: the record must stay
 * the same size even if the driver's domain table grows. AppleNvme.c asserts
 * the two agree, so a growth is a build break rather than a silent truncation. */
#define APPLE_NVME_START_TELEMETRY_PMGR_DOMAINS 4u

/* Where the record actually landed. */
enum apple_nvme_start_telemetry_target {
    /* Never written. Only ever seen in the in-memory copy. */
    AppleNvmeTelemetryTargetNone = 0,
    /* PLUGPLAY_REGKEY_DRIVER via the PDO. The intended home. */
    AppleNvmeTelemetryTargetDriverKey = 1,
    /* HKLM\SYSTEM\CurrentControlSet\Services\AppleNvme. Fallback; publish_status
     * says why the driver key was unavailable. */
    AppleNvmeTelemetryTargetServiceKey = 2,
};

/*
 * Fixed-width REG_BINARY record.
 *
 * 64-bit fields lead so natural alignment inserts no compiler padding, and
 * every offset is pinned by a _Static_assert below. APPEND ONLY: a version 2
 * adds fields at the END and bumps APPLE_NVME_START_TELEMETRY_VERSION; it
 * never inserts, reorders or removes one, because `size` is what a decoder
 * uses to know how much is present and every earlier offset must stay valid.
 */
struct apple_nvme_start_telemetry_v1 {
    /* _CRS physical addresses of the four PMGR power-state words, as mapped.
     * These are the values ntasi_ans_pmgr_validate_layout() judged; a rejected
     * layout is diagnosable from the record alone. */
    uint64_t pmgr_power_physical[APPLE_NVME_START_TELEMETRY_PMGR_DOMAINS];
    /* Non-zero only once Identify has succeeded. */
    uint64_t namespace_block_count;
    uint64_t dma_pool_physical;
    uint32_t signature;
    uint32_t version;
    uint32_t size;
    /* enum apple_nvme_start_stage -- the stage that FAILED, or the last one
     * reached. Appended-never-inserted in AppleNvme.c for the same reason this
     * struct is. */
    uint32_t stage;
    uint32_t flags;
    /*
     * The REAL status: the portable `int` core status the failing stage
     * returned, BEFORE StorPort collapsed the whole start into a BOOLEAN and
     * the PnP manager turned that into 0xC0000001. Recovering this was the
     * entire point.
     */
    int32_t start_status;
    /* SP_RETURN_FOUND/BAD_CONFIG/ERROR/NOT_FOUND from HwFindAdapter, or -1 if
     * HwFindAdapter has not returned yet. Separates a _CRS refusal from a
     * bring-up refusal without ambiguity. */
    int32_t find_adapter_result;
    /* ConfigInfo->NumberOfAccessRanges as OBSERVED, versus what this profile
     * needs. Firmware has changed this twice. */
    uint32_t access_range_count;
    uint32_t access_ranges_required;
    uint32_t profile; /* enum apple_nvme_profile */
    uint32_t start_attempts;
    /* APPLE_NVME_START_TELEMETRY_LIVE, or zero. */
    uint32_t success_marker;
    /* SART state as read at the failure point: armed/owned entry counts. Zero
     * with a stage past SartInit means the SART came up empty -- which is the
     * expected cold state now that Mu clears all 16 entries at
     * ExitBootServices, and therefore the thing to check first. */
    uint32_t sart_used_entries;
    uint32_t sart_protected_entries;
    /* ASC state at the failure point. Only read when the PMGR gate allowed
     * it; APPLE_NVME_START_FLAG_MMIO_READ says whether it was. */
    uint32_t asc_cpu_control;
    uint32_t asc_a2i_control;
    uint32_t asc_i2a_control;
    uint32_t rtkit_flags;
    uint32_t rtkit_iop_power;
    uint32_t rtkit_ap_power;
    uint32_t nvme_cc;
    uint32_t nvme_csts;
    uint32_t nvme_boot_status;
    uint32_t controller_flags;
    uint32_t last_substage;
    uint32_t failure_operation;
    uint32_t failure_register;
    uint32_t failure_observed;
    uint32_t failure_expected;
    /* The four PMGR power-state words as read. Only populated when
     * PmgrLayoutValidated; see APPLE_NVME_START_FLAG_PMGR_LAYOUT_VALIDATED. */
    uint32_t pmgr_power_values[APPLE_NVME_START_TELEMETRY_PMGR_DOMAINS];
    /* NTSTATUS of the LAST publish attempt, so a record that is present but
     * stale is distinguishable from one that is current. */
    int32_t publish_status;
    /* enum apple_nvme_start_telemetry_target. */
    uint32_t publish_target;
    uint32_t publish_count;

    /* ==================== VERSION 2 ==================== */
    /*
     * THE RTKIT BOOT TRACE.
     *
     * ntasi_rtkit_runtime_boot() returns NTASI_RTKIT_RUNTIME_ERR_TIMEOUT (-22)
     * from three unrelated places, and every one of them leaves iop_power and
     * ap_power at the POWER_OFF the function assigned on entry -- so v1's
     * "-22, iop=0, ap=0" was consistent with all three at once:
     *
     *   WAIT_HELLO      the coprocessor never said a single word.  Its CPU is
     *                   released (asc_cpu_control has START set) but its
     *                   firmware is not running or cannot reach the mailbox.
     *   WAIT_EPMAP      it said HELLO, we ACKed, and then it went silent --
     *                   a firmware that started and then stopped, which is a
     *                   completely different fault from the one above.
     *   WAIT_IOP_POWER  the whole handshake completed and the endpoints
     *                   started, and it simply never acknowledged POWER_ON.
     *
     * `rtkit_boot_step` (enum ntasi_rtkit_boot_step) names which.  The message
     * pair and the counters below then say what the last exchange actually
     * was, so a wrong-mailbox or wrong-endpoint fault is separable from a dead
     * coprocessor without a second boot.
     */
    uint64_t rtkit_last_rx_payload;
    uint64_t rtkit_last_tx_payload;
    uint32_t rtkit_last_rx_endpoint;
    uint32_t rtkit_last_tx_endpoint;
    /* Bitmap of system endpoints the coprocessor advertised.  ZERO WITH A
     * FAILED BOOT IS THE HEADLINE: it means no endpoint map was ever received,
     * so the handshake died at or before HELLO. */
    uint32_t rtkit_system_endpoints;
    uint32_t rtkit_boot_step;
    /* Polls the failing bounded wait consumed.  Equal to APPLE_NVME_POLL_LIMIT
     * exactly when that wait is what timed out, which separates "we ran out of
     * budget" from "we returned early for another reason". */
    uint32_t rtkit_poll_attempts;
    uint32_t rtkit_epmap_rounds;
    uint32_t rtkit_messages_received;
    uint32_t rtkit_messages_sent;
    /* HELLO's advertised version range: min in [15:0], max in [31:16].  Zero
     * means no HELLO was parsed. */
    uint32_t rtkit_hello_version;
    uint32_t rtkit_optional_endpoints_failed;
    /*
     * ANS STATE AS INHERITED, sampled once per attempt immediately after
     * ntasi_asc_init_variant() and BEFORE ASC-cold-stop or any CPU start.
     *
     * Without these, the post-failure values are unreadable.  asc_cpu_control
     * reads 0x10 at the failure because THIS DRIVER set the START bit in
     * ntasi_rtkit_runtime_boot(); that says nothing about what Mu handed over.
     * nvme_boot_status reads NTASI_ANS_BOOT_STATUS_OK at the failure, and
     * whether that is this boot's achievement or residue from iBoot's own ANS
     * bring-up is the difference between "the firmware came up and the mailbox
     * is wrong" and "nothing this driver did had any effect".
     */
    uint32_t asc_cpu_control_entry;
    uint32_t asc_i2a_control_entry;
    uint32_t nvme_boot_status_entry;
    /* protected_entries in [31:16], used_entries in [15:0], as
     * ntasi_sart_runtime_init() first read them. */
    uint32_t sart_entry_counts_entry;

    /* ==================== VERSION 3 ==================== */
    /*
     * IS THE COPROCESSOR EXECUTING?
     *
     * asc_cpu_control is a REQUEST (this driver sets START); asc_cpu_status is
     * the answer.  m1n1 proxyclient/m1n1/hw/asc.py:17-22 decodes CPU_STATUS
     * (0x48) as RUNNING bit 0, STOPPED bit 1, IDLE bit 5.  A stage-12 timeout
     * with control 0x10 and status RUNNING clear means the run bit was
     * accepted and the core still never fetched an instruction, which is a
     * reset problem; the same timeout with status RUNNING set means the core
     * IS executing and the fault is in the mailbox or the firmware.
     */
    uint32_t asc_cpu_status;
    uint32_t asc_cpu_status_entry;
    /*
     * The A2I (AP->IOP) mailbox control word as inherited.  Its FIFOCNT
     * [23:20] and RPTR [15:12] / WPTR [11:8] are what proved the IOP never
     * drained our INIT message; sampling it at entry separates "we queued one
     * and it was never read" from "the FIFO already had unread traffic".
     */
    uint32_t asc_a2i_control_entry;
    /*
     * THE ps_ans2 RESET.  Linux performs it on every cold ANS start
     * (drivers/nvme/host/apple.c:1100-1118: reset_control_assert ->
     * apple_rtkit_reinit -> reset_control_deassert -> write CPU_CONTROL.RUN),
     * and m1n1 leaves the block reset after every teardown (src/nvme.c:414-416
     * and 499-501, pmgr_reset(die,"ANS"/"ANS2") straight after rtkit_sleep()).
     * Setting the run bit on a halted-but-never-reset core is not a documented
     * way to restart ANS in either reference.
     *
     * pmgr_ans2_reset_status is enum ntasi_ans_pmgr_reset_status (0 = OK), or
     * APPLE_NVME_ANS2_RESET_NOT_ATTEMPTED when no reset was performed.
     */
    int32_t pmgr_ans2_reset_status;
    uint32_t pmgr_ans2_word_before;
    uint32_t pmgr_ans2_word_after;
    /*
     * How many times ntasi_rtkit_runtime_boot() ran this attempt (1 or 2), and
     * which shape each took.  apple.c:1084-1121 has exactly two shapes -- warm
     * (coprocessor already running: wake it, never touch the run bit) and cold
     * (halted: reset, then release) -- and conflating them is what let a
     * warm-path controller be destroyed by a hard stop it could not undo.
     */
    uint32_t rtkit_boot_attempts;
    uint32_t rtkit_boot_path; /* enum apple_nvme_rtkit_boot_path */
    /* The FIRST attempt's outcome, kept when a second attempt overwrites the
     * live runtime trace.  Zero/IDLE when only one attempt ran. */
    int32_t rtkit_first_status;
    uint32_t rtkit_first_boot_step;
    /* 1 when SET_AP_PWR_STATE(ON) was acknowledged; see the bounded,
     * non-fatal wait in ntasi_rtkit_runtime_boot(). */
    uint32_t rtkit_ap_power_acked;
    /* Management messages of an unmodelled type, which Linux warns about and
     * ignores (rtkit.c:253-258); type of the last one in [7:0]. */
    uint32_t rtkit_unexpected_mgmt;

    /* ==================== VERSION 4 ==================== */
    /*
     * WHY THE ps_ans2 DERIVATION DID NOT HAPPEN.
     *
     * Measured 2026-08-01 on J414s with the v3 build deployed:
     * rtkit_boot_path 3 (cold WITHOUT reset), pmgr_ans2_reset_status -1000
     * (never attempted), rtkit_boot_step 3 (wait-HELLO), start_status -22 --
     * i.e. the reset was reachable in the source and inert on the machine.
     * -1000 says the reset never ran; it does NOT say which of the four gates
     * in MapResources refused, and those have completely different fixes:
     * a profile mismatch is a driver-binding problem, a SoC-fingerprint
     * mismatch is a firmware _CRS change, and a mapping refusal is a StorPort
     * API constraint.  This is the same defect as the three indistinguishable
     * -22 sites, and it gets the same treatment: name the gate.
     *
     * THE INPUTS ARE PUBLISHED, NOT JUST THE VERDICT.  A status that says
     * "SoC fingerprint refused" without the aperture it compared is one more
     * round trip; the addresses below make the comparison checkable offline.
     */
    uint64_t asc_aperture_physical;   /* _CRS range 0 (ASC/mailbox), as seen */
    uint64_t nvme_aperture_physical;  /* _CRS range 1 */
    uint64_t sart_aperture_physical;  /* _CRS range 2 */
    /* NTASI_ANS_PMGR_T602X_EAST_BASE + NTASI_ANS_PMGR_OFFSET_ANS2, computed
     * whether or not it was ever mapped -- so "the address was wrong" and
     * "the address was right and the map failed" are different records. */
    uint64_t ans2_derived_physical;
    /* NTASI_ANS_T602X_ASC_BASE as compiled in.  Published so a constant that
     * drifts is visible in the capture instead of being assumed. */
    uint64_t asc_aperture_expected;
    uint32_t asc_aperture_length;
    uint32_t nvme_aperture_length;
    uint32_t sart_aperture_length;
    uint32_t ans2_derive_status;      /* enum apple_nvme_ans2_derive_status */
    /* 1 when StorPortGetDeviceBase() returned NULL for the derived address.
     * This was the untested assumption in the v3 change: StorPort may refuse
     * to map an address that is not in the adapter's translated resource
     * list, and a refusal there was previously indistinguishable from the
     * gate never being reached. */
    uint32_t ans2_map_storport_null;
    /* 1 when the MmMapIoSpace fallback ALSO returned NULL. */
    uint32_t ans2_map_fallback_null;
    /* PmgrResetWordUsable(ANS2) decomposed at the moment ans2ResetAvailable
     * was computed: bit0 = PmgrPowerBase[ANS2] != NULL, bit1 =
     * PmgrLayoutValidated.  Both must be set for the reset to run. */
    uint32_t pmgr_word_usable;
    /* Bit i set when _CRS range i is a non-zero-length memory range, so
     * "firmware published 3 ranges" and "firmware declared 7 and zeroed 4"
     * are separable without trusting access_range_count. */
    uint32_t access_range_memory_mask;

    /* ==================== VERSION 5 ==================== */
    /*
     * WHICH WORD DID WE ACTUALLY TOUCH?
     *
     * Measured 2026-08-01 with the v4 build: ans2_derive_status 6 (the
     * MmMapIoSpace fallback carried it), pmgr_ans2_reset_status 0 (converged),
     * rtkit_boot_path 2 (cold WITH reset) -- and the coprocessor still never
     * executed.  The reported power-state word was 0x0F00003F both before and
     * after, which decodes (m1n1 src/pmgr.h) as PS_TARGET 0xf, PS_ACTUAL 0x3.
     *
     * THAT PAIR IS SELF-CONTRADICTORY AGAINST OUR OWN CODE.
     * ntasi_ans_pmgr_reset_assert() returns ERR_NOT_ACTIVE unless
     * PS_ACTUAL == ACTIVE, and ntasi_ans_pmgr_reset_deassert()'s final wait
     * has NTASI_ANS_PMGR_ACTUAL_MASK in its mask and ACTUAL_ACTIVE in its
     * expected value -- so a word with PS_ACTUAL 0x3 could not have produced
     * status 0, and bring-up could not have reached stage 12.  Exactly one of
     * "the status is 0" and "the word is 0x0F00003F" can describe the register
     * this driver was addressing.
     *
     * The leading explanation is the intra-page offset.  ps_ans2 is at
     * 0x2902801a8 -- 0x1a8 into its page -- and the derived mapping asked
     * MmMapIoSpace for 4 bytes at that unaligned physical address.  If the
     * returned VA does not carry the 0x1a8 offset, every read and every WRITE
     * lands on 0x290280000 instead: a different domain, which would cycle
     * happily (explaining the converged reset) while ANS2 is never reset at
     * all (explaining the silent core).  That is the "PMGR east block-base
     * trap" class of hazard, so the assumption is removed rather than tested:
     * the driver now maps the whole page and applies the offset itself, and
     * publishes the resulting VA offset so the record proves where it pointed.
     */
    uint64_t pmgr_page_physical;
    /* ps_ans2 read after a bounded post-deassert settle poll for
     * PS_ACTUAL == PS_TARGET, and again at the instant the run bit is
     * released.  The second is the decisive one: it says what the domain
     * looked like when the core was let go. */
    uint32_t pmgr_ans2_word_settled;
    uint32_t pmgr_ans2_word_at_boot;
    /* Polls the settle consumed (0 = already settled on the first read) and
     * its outcome, so "never moved" and "moved and stalled" are separable. */
    uint32_t pmgr_ans2_settle_polls;
    int32_t pmgr_ans2_settle_status;
    /* Low 12 bits of the mapped ps_ans2 virtual address.  MUST equal
     * NTASI_ANS_PMGR_OFFSET_ANS2 (0x1a8).  Anything else means the driver was
     * addressing a different domain word than it believed. */
    uint32_t pmgr_ans2_va_offset;
    uint32_t pmgr_derive_flags;

    /* ==================== VERSION 6 ==================== */
    /*
     * THE RELEASE ITSELF.
     *
     * Everything upstream is now VERIFIED CORRECT ON HARDWARE (2026-08-01,
     * v5 build): the ps_ans2 word is derived, mapped at the proven 0x1a8
     * intra-page offset, reads PS_TARGET ACTIVE / PS_ACTUAL ACTIVE with
     * PARENT_OFF, RESET and DEV_DISABLE all clear, the reset is performed and
     * converges, and bring-up takes path 2 -- the shape both references use.
     * The core accepts the run bit (CPU_STATUS.STOPPED clears) and still never
     * reaches RUNNING, with one message sent and none received.
     *
     * That leaves exactly three explanations, and one post-mortem sample
     * cannot separate them: the CPU_CONTROL write did not stick, the core
     * never fetched an instruction, or it ran briefly and stopped.  So the
     * release is now instrumented rather than inferred -- the value written,
     * the readback, and a bounded watch on CPU_STATUS for ANY change.
     *
     * The written value also changes shape on the cold path.  m1n1's
     * asc_cpu_start() is set32() (src/asc.c:70) and Linux's is a plain
     * writel(BIT(4)) (drivers/nvme/host/apple.c:1115-1116).  An RMW preserves
     * any inherited bit that holds the core back; a plain write clears it.
     * asc_cpu_control_before_release vs asc_cpu_control_written says whether
     * that distinction was ever load-bearing here.
     */
    uint32_t asc_cpu_control_before_release;
    uint32_t asc_cpu_control_written;
    uint32_t asc_cpu_control_readback;
    uint32_t asc_cpu_status_before_release;
    uint32_t asc_cpu_status_after_release;
    /* First CPU_STATUS value that differed from asc_cpu_status_after_release,
     * and how many polls it took.  polls == 0 means it NEVER changed for the
     * whole watch: the core is not merely mute, it is inert. */
    uint32_t asc_cpu_status_first_change;
    uint32_t asc_cpu_status_change_polls;
    uint32_t asc_release_flags;

    /* ==================== VERSION 7 ==================== */
    /*
     * THE DOMAIN'S OWN TIMELINE, MEASURED AT THE RELEASE.
     *
     * Root cause, resolved 2026-08-01 from the v6 record: the same ps_ans2
     * word read PS_ACTUAL ACTIVE at the end of the reset deassert
     * (pmgr_ans2_word_settled, settle_polls 0), PS_ACTUAL 0x3 at the instant
     * the run bit was released (pmgr_ans2_word_at_boot = 0x0F00003F), and
     * ACTIVE again when the four-domain sweep read it later
     * (pmgr_power_values[1] = 0x0F0000FF).  All three are the same register at
     * three different times.  The domain reaches ACTIVE on its own schedule
     * and the core was being released while the transition was still in
     * flight -- which is a complete explanation for a core that accepts the
     * run bit (STOPPED clears) and never executes.
     *
     * The gate now runs at the release instruction boundary itself
     * (ntasi_rtkit_runtime_ops::ready_to_release), so these fields describe
     * that exact moment:
     *   _at_gate_entry  what the domain looked like on the FIRST read there,
     *                   i.e. the value the v6 build released into.
     *   _gate_polls     how long it then took to reach PS_ACTUAL==PS_TARGET.
     *                   NON-ZERO IS THE SMOKING GUN: it is the wait the
     *                   previous builds did not perform.
     *   pmgr_ans2_word_at_boot (v5) is now the word AFTER the gate, so it
     *                   should read ACTIVE on every successful release.
     *   _after_boot     the same word once the boot attempt returns, so the
     *                   domain's behaviour after release is visible too.
     */
    uint32_t pmgr_ans2_word_at_gate_entry;
    uint32_t pmgr_ans2_word_after_boot;
    uint32_t pmgr_ans2_release_gate_polls;
    int32_t pmgr_ans2_release_gate_status;

    /* ==================== VERSION 8 ==================== */
    /*
     * THE genpd BARRIER, now performed rather than skipped.
     *
     * enum ntasi_ans_pmgr_power_status from ntasi_ans_pmgr_power_on(), which
     * is Linux's apple_pmgr_ps_set(genpd, PS_ACTIVE, auto_enable=true)
     * (pmdomain/apple/pmgr-pwrstate.c:56-127): write PS_TARGET=ACTIVE with
     * DEV_DISABLE/PS_RESET/AUTO_ENABLE/FLAGS cleared, poll PS_ACTUAL==ACTIVE
     * for 100 us, then set AUTO_ENABLE.  genpd runs it before the consumer
     * driver's probe, so apple-nvme never touches an ANS register until the
     * domain reads ACTIVE.  Our derived path skipped it entirely because the
     * four-domain sequence is gated on PmgrResourcesPresent.
     *
     * 1 (ALREADY_ACTIVE) means the domain was steady and nothing was written.
     * 0 means we drove it and it converged.  APPLE_NVME_ANS2_RESET_NOT_ATTEMPTED
     * means the barrier did not run at all.
     */
    int32_t pmgr_ans2_power_on_status;
    uint32_t reserved_v8;

    /* ==================== VERSION 9 ==================== */
    /*
     * WHICH POINTER DID EACH READER ACTUALLY USE?
     *
     * The v8 record reported every pmgr_ans2_word_* field as 0x0F00003F
     * (PS_ACTUAL 3) while the four-domain sweep read 0x0F0000FF (PS_ACTUAL
     * 0xF) at what is nominally the same address, inside one start -- and the
     * gate that compared the first value reported ZERO polls and success,
     * which its own arithmetic cannot produce: (0x30 >> 4) == 0xF is false.
     *
     * Three candidates, and they are not separable by reading the source:
     * the two paths use different pointers; they read the same pointer at
     * genuinely different times; or the comparison and the reporting use
     * different field positions.  So both readers now publish the EXACT
     * virtual address they dereferenced and the fields they extracted, at the
     * moment they used them.
     *
     * pmgr_ans2_gate_extracted packs what the GATE computed:
     * PS_ACTUAL in [15:8], PS_TARGET in [7:0].  If that disagrees with the
     * same extraction applied offline to pmgr_ans2_word_at_gate_entry, the
     * bug is in the reporting; if the two VAs differ, it is the pointer; if
     * both agree and the words still differ, it is time.
     */
    uint64_t pmgr_ans2_gate_va;
    uint64_t pmgr_ans2_sweep_va;
    uint32_t pmgr_ans2_gate_extracted;
    uint32_t pmgr_ans2_sweep_word;

    /* ==================== VERSION 10 ==================== */
    /*
     * THE SAMPLE AFTER THE RELEASE, AND THE FULL CPU_STATUS TRAJECTORY.
     *
     * WHY pmgr_ans2_word_at_boot IS SUPERSEDED.  It is assigned the SAME local,
     * in the SAME loop iteration, from the SAME read as
     * pmgr_ans2_word_at_gate_entry -- and across three consecutive hardware
     * runs it reported 0x0F00003F (PS_ACTUAL 3) while the gate's extraction
     * from that read reported 0xF/0xF, self-consistency flag set, at a VA
     * byte-identical to the four-domain sweep's.  Four investigation rounds
     * went into a domain state that no gate ever observed.  Rather than keep
     * arguing with a field that has never once been corroborated, this
     * replaces it with one built so the failure cannot recur: its own VA, its
     * own raw word, its own extraction from ONE read, and its own flag.
     *
     * It also answers a question the old field could not.  ready_to_release()
     * proves the domain was settled BEFORE the CPU_CONTROL write; this samples
     * AFTER it. So:
     *   - if pmgr_ans2_after_release_extracted AGREES with
     *     pmgr_ans2_gate_extracted, the release does not perturb ps_ans2 and
     *     pmgr_ans2_word_at_boot is confirmed untrustworthy -- delete it;
     *   - if it DISAGREES at the same VA, then writing CPU_CONTROL.RUN
     *     genuinely drops the domain out of ACTIVE, the core is being released
     *     into a transition caused by the release itself, and that is a real
     *     hardware finding worth chasing hard.
     *
     * THE TRAJECTORY.  The CPU_STATUS watch used to stop at the first
     * transition, which is always the STOPPED bit clearing at the release, so
     * it never observed the IDLE bit clearing later (m1n1
     * proxyclient/m1n1/hw/asc.py:17-22 -- IDLE is bit 5).  The measured
     * sequence was 0x2A (IDLE|FIQ_NOT_PEND|STOPPED) -> 0x28 at the release ->
     * 0x08 by failure time, with the second transition entirely unattributed.
     * asc_cpu_status_trace[] now records each distinct value with the poll at
     * which it appeared; asc_cpu_status_transitions counts them all even after
     * the four slots fill, so a longer trajectory still reports as one.
     */
    uint64_t pmgr_ans2_after_release_va;
    uint32_t pmgr_ans2_after_release_word;
    uint32_t pmgr_ans2_after_release_extracted;
    uint32_t asc_cpu_status_trace[4];
    uint32_t asc_cpu_status_trace_polls[4];
    uint32_t asc_cpu_status_transitions;
    uint32_t reserved_v10;

    /* ==================== VERSION 11 ==================== */
    /*
     * DID THE ps_ans2 RESET DO ANYTHING?
     *
     * Measured 2026-08-01 with 0.18.0.0 on J414s: nvme_boot_status read
     * 0xDE71CE55 (APPLE_ANS_BOOT_STATUS_OK) at entry, before this driver had
     * written a single register, and STILL read 0xDE71CE55 after a ps_ans2
     * assert/deassert whose status was 0 and whose domain word settled ACTIVE
     * -- with rtkit_messages_received == 0 and CPU_STATUS never reaching
     * RUNNING.  Two mutually exclusive readings fit that record:
     *
     *   A. the reset never reaches the ANS block, so the coprocessor is still
     *      exactly as the previous stage left it.  A coprocessor that was left
     *      running does not re-send HELLO, which matches received == 0.
     *   B. the reset does reach it, and BOOT_STATUS survives the reset because
     *      the NVMe register file is outside the ps_ans2 reset domain (or the
     *      register is retained).  Then the OK reading is stale evidence of
     *      iBoot's ANS boot and carries no information about this one, and the
     *      silent core has some other cause.
     *
     * The fields below settle it in ONE boot.  Ten registers -- four in the
     * ASC control block, six in the NVMe front end -- are read at entry
     * (before anything is written) and again immediately after the reset
     * deassert, before the run bit is touched.  ans_reset_effect_mask has one
     * APPLE_NVME_ANS_PROBE_* bit per register, set when the two readings
     * DIFFER.  Read it like this:
     *
     *   mask == 0                      the reset is INERT (diagnosis A).  Not
     *                                  one register in either block moved, so
     *                                  whatever the PMGR word did, it did not
     *                                  reach this hardware.
     *   mask & ASC_MASK, no NVME bits  the reset reaches the coprocessor and
     *                                  NOT the NVMe front end (diagnosis B).
     *                                  BOOT_STATUS is stale by construction
     *                                  and must never again be read as
     *                                  evidence that ANS booted.
     *   mask & NVME_MASK, BOOT_STATUS  the front end IS reset and BOOT_STATUS
     *     bit clear                    specifically is retained -- same
     *                                  conclusion, narrower blast radius.
     *   mask & BOOT_STATUS bit         the reset clears it and the OK reading
     *                                  at failure time was EARNED, which would
     *                                  mean firmware really did run.
     *
     * ans_reset_probe_flags says whether each sample was taken at all, so an
     * all-zero mask from a probe that never ran is not read as "inert".
     */
    uint64_t rtkit_stale_first_payload;
    /*
     * The cold path drains I2A dry before releasing the core, standing in for
     * apple_rtkit_reinit()'s apple_mbox_stop()/start() pair.  On a genuinely
     * cold coprocessor this MUST be zero; a non-zero count is the one
     * measurement that would resurrect "the previous stage left it running".
     */
    uint32_t rtkit_stale_messages_drained;
    uint32_t rtkit_stale_first_endpoint;
    /*
     * enum ntasi_rtkit_boot_mode ACTUALLY performed, as opposed to
     * rtkit_boot_path, which is what StartHardware decided.  Before 0.19.0.0
     * the runtime blended both references' shapes on every path: it released
     * the core AND transmitted SET_IOP_PWR_STATE(INIT), which is m1n1's
     * rtkit_boot() (src/rtkit.c:496-509) but is neither of Linux's two shapes.
     * 0 = m1n1 blended, 1 = Linux cold (release, transmit nothing), 2 = Linux
     * wake (transmit INIT, never touch CPU_CONTROL).
     */
    uint32_t rtkit_boot_mode;
    uint32_t ans_reset_effect_mask;
    uint32_t ans_reset_probe_flags;
    /* The entry sample's NVMe half.  Its ASC half is already published as
     * asc_*_entry (v2/v3) and nvme_boot_status_entry (v2). */
    uint32_t nvme_cc_entry;
    uint32_t nvme_csts_entry;
    uint32_t nvme_linear_sq_ctrl_entry;
    uint32_t nvme_unknown_ctrl_entry;
    uint32_t nvme_max_pend_cmds_entry;
    /* The same ten registers immediately after the ps_ans2 deassert and
     * BEFORE the run bit is written, so nothing this driver does to the core
     * can be confused with what the reset did. */
    uint32_t asc_cpu_control_after_reset;
    uint32_t asc_cpu_status_after_reset;
    uint32_t asc_a2i_control_after_reset;
    uint32_t asc_i2a_control_after_reset;
    uint32_t nvme_boot_status_after_reset;
    uint32_t nvme_cc_after_reset;
    uint32_t nvme_csts_after_reset;
    uint32_t nvme_linear_sq_ctrl_after_reset;
    uint32_t nvme_unknown_ctrl_after_reset;
    uint32_t nvme_max_pend_cmds_after_reset;
    /*
     * WHAT THE UNWIND LEFT BEHIND.
     *
     * MEASURED 2026-08-01 from EL2, minutes after a 0.18.0.0 start failure:
     * ASC CPU_CONTROL read 0x00000000, while the driver's own record said it
     * wrote 0x10 and read 0x10 back.  Two readings of the same register that
     * cannot both be current -- and the two explanations are opposite:
     *
     *   the driver's failure unwind cleared the run bit afterwards (which is
     *   what Linux does too, apple.c:1093), so 0 is simply the post-cleanup
     *   state and carries no information; or
     *   the 0x10 readback came from a register that is not the one an external
     *   probe reads, i.e. a wrong base, wrong offset or aliasing mapping.
     *
     * These two fields end that ambiguity permanently: they are sampled in the
     * unwind, immediately after ntasi_asc_cpu_stop(), and the
     * APPLE_NVME_RELEASE_FLAG_UNWIND_STOPPED_CPU bit says the stop ran at all.
     * An external probe that later reads 0 can now be checked against what
     * this driver left, rather than argued about.
     */
    uint32_t asc_cpu_control_after_unwind;
    uint32_t asc_cpu_status_after_unwind;

    /* ==================== VERSION 12 ==================== */
    /*
     * WAS THE HARDWARE EVEN POWERED WHEN WE TOUCHED IT?
     *
     * MEASURED 2026-08-01, Mu profile `ans-live` (NTASI_ENABLE_ANS = FALSE,
     * NTASI_ANS_PUBLISH_ACPI = TRUE -- the combination that had never existed,
     * because every prior profile coupled the two): Windows booted, storport
     * came up, and the guest took a synchronous external abort.
     *   ESR 0x92000010 -> EC 0x24 DABORT_LOWER, DFSC 0x10 external abort
     *   FAR 0x34bc50010 -> the SART aperture base + 0x10
     * i.e. the first SART entry read, against a block whose power domain was
     * gated off.  No telemetry record exists for that boot, because the abort
     * happens inside the load and nothing downstream ever runs.
     *
     * The cause was an ORDERING assumption, not a missing capability.  This
     * driver already had ntasi_ans_pmgr_power_on() and a parent-first
     * four-domain sequence; the sequence was gated on firmware publishing the
     * PMGR words as _CRS, and on the _DSD firmware this machine runs the code
     * simply declared PmgrDomainsActive = TRUE and went straight to SART-init.
     * What had been powering the domains all along was Mu's
     * AppleNANDStorageDxe, as a side effect of quiescing the coprocessor --
     * so "iBoot leaves them ACTIVE" was never the contract being relied on.
     *
     * The fields below make that unrepresentable.  A PMGR word read cannot
     * fault (pmgr_east is always on), so the domains are read BEFORE the
     * bring-up sequence, brought up parent-first, and read AGAIN -- and the
     * MMIO gate opens on the second reading, never on the sequence's return
     * value.  A domain that will not come up now produces a named stage and a
     * published word instead of an abort.
     *
     * pmgr_preflight_before/after are indexed by enum
     * ntasi_ans_pmgr_domain_id (0 APCIE_ST, 1 ANS2, 2 APCIE_ST_SYS,
     * 3 APCIE_ST1_SYS), NOT by bring-up order.  The masks use the same
     * indexing, one bit per domain.
     *
     * pmgr_preflight_parent_off_mask is BIT(11) of each word.  The two
     * references disagree on its name -- m1n1 src/pmgr.c:12 PMGR_PARENT_OFF,
     * Linux pmgr-pwrstate.c APPLE_PMGR_BUSY -- and neither ever writes it.
     * Under either reading it is the hardware's own answer to "why will this
     * domain not reach PS_ACTUAL == PS_TARGET", which is the one thing a bare
     * timeout cannot tell you.
     */
    uint32_t pmgr_preflight_before[APPLE_NVME_START_TELEMETRY_PMGR_DOMAINS];
    uint32_t pmgr_preflight_after[APPLE_NVME_START_TELEMETRY_PMGR_DOMAINS];
    uint32_t pmgr_preflight_before_mask;
    uint32_t pmgr_preflight_after_mask;
    uint32_t pmgr_preflight_parent_off_mask;
    /* enum apple_nvme_pmgr_preflight_status. */
    int32_t pmgr_preflight_status;
    /* enum ntasi_ans_pmgr_domain_id of the first domain that refused, or
     * APPLE_NVME_START_TELEMETRY_PMGR_DOMAINS when every one came up. */
    uint32_t pmgr_preflight_failed_domain;
    /* 1 when all four ANS domain words passed ntasi_ans_pmgr_validate_layout()
     * and were therefore WRITABLE by the bring-up sequence.  Before 0.20.0.0
     * the derived path could only ever write ANS2, which meant it could not
     * power the other three at all. */
    uint32_t pmgr_all_domains_validated;
    /*
     * Version 13 -- THE LEAF GATE'S OWN EVIDENCE.
     *
     * Everything above proves the bring-up ran in the right ORDER.  These two
     * prove the order cannot be bypassed: every ASC/mailbox/NVMe/SART accessor
     * now refuses to dereference anything until PmgrDomainsActive has been set
     * from a PMGR readback, and counts each refusal here.
     *
     * pmgr_gate_blocked_mmio == 0 on a successful start is the expected
     * reading and means the gate never had to act.  NON-ZERO IS THE HEADLINE:
     * something reached a device register while the ANS domains were unproven,
     * and on 2026-08-01 that exact load -- SART base + 0x10 -- took a
     * synchronous external abort (ESR 0x92000010, FAR 0x34bc50010) and ended
     * the boot with no record at all.  A non-zero count is that abort,
     * converted into a number.
     *
     * pmgr_gate_first_blocked encodes the FIRST refusal as
     * (block << 24) | offset, block being 1 ASC, 2 mailbox, 3 NVMe, 4 SART.
     * 0x04000010 is precisely the load that was measured.
     */
    uint32_t pmgr_gate_blocked_mmio;
    uint32_t pmgr_gate_first_blocked;
    /*
     * Version 14 -- THE APERTURE POINTERS, PUBLISHED.
     *
     * MEASURED 2026-08-02, `ans-live` reproduced cold: FAR 0x34bc50010 is the
     * SART's PHYSICAL base + 0x10, and m1n1 printed "stage 1 translation
     * failed at VA 0x34bc50010".  Read alone that is equally consistent with
     * a physical address being dereferenced as a pointer, which would need a
     * completely different fix from powering the domain.
     *
     * It was settled from the guest register dump -- the faulting register
     * held 0xffffdd07f75ef010, a kernel VA, and 0xfffff20668fef010 on the
     * previous boot, a DIFFERENT VA for the same PA, which no hardcoded
     * address can produce -- but that evidence only exists when someone has
     * an EL2 register dump.  These three fields put it in the record:
     * *_base_va is what the driver actually dereferences, so comparing it
     * against the matching *_aperture_physical answers the question offline
     * and forever.
     *
     * A kernel VA has bit 63 set; a physical address on this SoC does not.
     */
    uint64_t asc_base_va;
    uint64_t nvme_base_va;
    uint64_t sart_base_va;
    /* APPLE_NVME_APERTURE_* -- which mapping checks passed. */
    uint32_t aperture_map_flags;
    uint32_t reserved_v14;
};

/*
 * ans_reset_effect_mask bits: one per probed register, in the order
 * struct apple_nvme_ans_probe declares them.  APPEND ONLY.
 */
#define APPLE_NVME_ANS_PROBE_ASC_CPU_CONTROL   UINT32_C(0x00000001)
#define APPLE_NVME_ANS_PROBE_ASC_CPU_STATUS    UINT32_C(0x00000002)
#define APPLE_NVME_ANS_PROBE_ASC_A2I_CONTROL   UINT32_C(0x00000004)
#define APPLE_NVME_ANS_PROBE_ASC_I2A_CONTROL   UINT32_C(0x00000008)
#define APPLE_NVME_ANS_PROBE_NVME_BOOT_STATUS  UINT32_C(0x00000010)
#define APPLE_NVME_ANS_PROBE_NVME_CC           UINT32_C(0x00000020)
#define APPLE_NVME_ANS_PROBE_NVME_CSTS         UINT32_C(0x00000040)
#define APPLE_NVME_ANS_PROBE_NVME_LINEAR_SQ    UINT32_C(0x00000080)
#define APPLE_NVME_ANS_PROBE_NVME_UNKNOWN_CTRL UINT32_C(0x00000100)
#define APPLE_NVME_ANS_PROBE_NVME_MAX_PEND     UINT32_C(0x00000200)
/* The two halves, so "the reset reached the coprocessor but not the NVMe
 * front end" is one comparison rather than four. */
#define APPLE_NVME_ANS_PROBE_ASC_MASK          UINT32_C(0x0000000f)
#define APPLE_NVME_ANS_PROBE_NVME_MASK         UINT32_C(0x000003f0)

/* ans_reset_probe_flags bits. */
/* The entry sample was taken (same moment as the asc_*_entry fields). */
#define APPLE_NVME_ANS_PROBE_FLAG_ENTRY_SAMPLED UINT32_C(0x00000001)
/* The after-reset sample was taken, before the run bit was written. */
#define APPLE_NVME_ANS_PROBE_FLAG_AFTER_SAMPLED UINT32_C(0x00000002)
/* A ps_ans2 assert/deassert actually ran BETWEEN the two samples.  Without
 * this bit an empty mask means "nothing happened because nothing was tried",
 * which is a different fact from "the reset did nothing". */
#define APPLE_NVME_ANS_PROBE_FLAG_RESET_RAN     UINT32_C(0x00000004)

/* asc_release_flags bits. */
/* The post-deassert settle loop executed at least one read.  Without this a
 * settle that reported 0 polls is indistinguishable from one never reached. */
#define APPLE_NVME_RELEASE_FLAG_SETTLE_RAN UINT32_C(0x00000001)
/* The run bit was written with Linux's plain writel rather than m1n1's RMW. */
#define APPLE_NVME_RELEASE_FLAG_START_EXCLUSIVE UINT32_C(0x00000002)
/* CPU_CONTROL read back exactly what was written.  Its ABSENCE means the
 * write did not take, which would end the investigation immediately. */
#define APPLE_NVME_RELEASE_FLAG_CONTROL_READBACK_OK UINT32_C(0x00000004)
/* CPU_STATUS changed at all during the bounded watch after the release. */
#define APPLE_NVME_RELEASE_FLAG_STATUS_CHANGED UINT32_C(0x00000008)
/* The last-instant readiness gate executed at the release boundary. */
#define APPLE_NVME_RELEASE_FLAG_GATE_RAN UINT32_C(0x00000010)
/* The gate ACTUALLY WAITED -- the domain was not at PS_ACTUAL == PS_TARGET on
 * the first read.  This is the bit that says the previous builds were
 * releasing the core into an in-flight power transition. */
#define APPLE_NVME_RELEASE_FLAG_GATE_WAITED UINT32_C(0x00000020)
/* The gate gave up: the domain never reached PS_ACTUAL == PS_TARGET within
 * its budget, so the release was refused rather than made blind. */
#define APPLE_NVME_RELEASE_FLAG_GATE_TIMED_OUT UINT32_C(0x00000040)
/* The genpd-equivalent power-on barrier ran before the reset. */
#define APPLE_NVME_RELEASE_FLAG_POWER_ON_RAN UINT32_C(0x00000080)
/*
 * pmgr_ans2_word_at_gate_entry and pmgr_ans2_gate_extracted were written from
 * ONE read and decode to the same PS_ACTUAL/PS_TARGET.
 *
 * ITS ABSENCE MEANS THE WORD FIELDS ARE NOT TRUSTWORTHY.  On 2026-08-01 the
 * stored word read 0x0F00003F (PS_ACTUAL 3) while the extraction taken from
 * the same read said 0xF/0xF, and every gate -- power-on, reset-assert,
 * settle, release -- had independently concluded ACTIVE.  Four rounds of
 * investigation went into a domain state that never existed.  A word that
 * cannot be shown to agree with its own decode must never be used as
 * evidence again.
 */
#define APPLE_NVME_RELEASE_FLAG_WORD_SELF_CONSISTENT UINT32_C(0x00000100)
/*
 * pmgr_ans2_after_release_* were sampled: one read taken immediately after the
 * CPU_CONTROL run-bit write, publishing its VA, its raw word and its extracted
 * PS_ACTUAL/PS_TARGET together.  Its ABSENCE means the ps_ans2 word was not
 * reachable at that moment, not that the domain was fine.
 */
#define APPLE_NVME_RELEASE_FLAG_AFTER_RELEASE_SAMPLED UINT32_C(0x00000200)
/*
 * THE FAILURE UNWIND CLEARED CPU_CONTROL.RUN.
 *
 * Set in StartHardware()'s unwind, at the one place ntasi_asc_cpu_stop() is
 * reached from a failed start, together with asc_cpu_control_after_unwind /
 * asc_cpu_status_after_unwind.  Its PRESENCE means an external probe that
 * finds CPU_CONTROL == 0 later is looking at this driver's own cleanup and
 * learns nothing about whether the release worked; its ABSENCE with a
 * readback of 0x10 in the record means nobody here cleared it, and a later
 * external 0 is then a genuine disagreement worth chasing.
 */
#define APPLE_NVME_RELEASE_FLAG_UNWIND_STOPPED_CPU UINT32_C(0x00000400)

/*
 * Outcome of the PMGR pre-flight -- the domain read that now precedes the
 * first SART/ASC/NVMe access.  APPEND ONLY.
 */
enum apple_nvme_pmgr_preflight_status {
    /* Bring-up did not reach the pre-flight (an earlier _CRS rejection), or
     * the profile has no PMGR domains to check. */
    AppleNvmePmgrPreflightNotRun = 0,
    /* Every domain read PS_ACTUAL == ACTIVE after the bring-up sequence. */
    AppleNvmePmgrPreflightOk = 1,
    /* No PMGR word was mapped at all -- neither from _CRS nor derived -- so
     * the domains could be neither checked nor powered, and the MMIO gate was
     * opened on an assumption.  An abort after this status is EXPECTED, not
     * mysterious. */
    AppleNvmePmgrPreflightNoWords = 2,
    /* ntasi_ans_ pmgr_power_on_sequence() refused; pmgr_preflight_failed_domain
     * names which domain and pmgr_preflight_after[] holds its word. */
    AppleNvmePmgrPreflightPowerOnFailed = 3,
    /* The sequence reported success and a domain still did not read ACTIVE.
     * The gate is refused on the MEASUREMENT, never on the return value. */
    AppleNvmePmgrPreflightNotActive = 4,
};

/*
 * start_status when the SARTv3 profile could map no PMGR word at all, so no
 * ANS domain could be proven powered and the start was refused rather than
 * gambled.  Chosen outside every ntasi_ans_* status range, like
 * APPLE_NVME_ANS2_RESET_NOT_ATTEMPTED.  Read ans2_derive_status next: it
 * names which of the two escapes (wrong-soc / map-refused) fired.
 */
#define APPLE_NVME_PMGR_STATUS_NO_WORDS INT32_C(-1010)

/*
 * aperture_map_flags bits -- WHAT THE POINTER ACTUALLY IS.
 *
 * These exist to separate two failures that produce byte-identical records
 * and need opposite fixes:
 *
 *   "the domain was off"      -- the pointer was a correct kernel VA, the
 *                                access reached the bus, and the bus NAKed it
 *                                (synchronous external abort, DFSC 0x10).
 *                                Fix: power the domain.  All eight bits set.
 *   "the pointer was garbage" -- a physical address, or a mapper's NULL, was
 *                                dereferenced.  Fix: the mapping.  The MAPPED
 *                                or KERNEL_VA bit for that aperture is clear
 *                                and find_adapter_result is non-zero, because
 *                                MapResources refuses rather than proceeding.
 *
 * On ARM64 every kernel-mode virtual address has bit 63 set and every
 * physical address on this SoC does not, so the test cannot false-positive.
 */
#define APPLE_NVME_APERTURE_ASC_MAPPED UINT32_C(0x00000001)
#define APPLE_NVME_APERTURE_NVME_MAPPED UINT32_C(0x00000002)
#define APPLE_NVME_APERTURE_SART_MAPPED UINT32_C(0x00000004)
#define APPLE_NVME_APERTURE_ASC_KERNEL_VA UINT32_C(0x00000008)
#define APPLE_NVME_APERTURE_NVME_KERNEL_VA UINT32_C(0x00000010)
#define APPLE_NVME_APERTURE_SART_KERNEL_VA UINT32_C(0x00000020)
/*
 * The mapped SART VA carries the same intra-page offset as its physical
 * address.  A mapper that silently drops one is not hypothetical here: it is
 * exactly what was suspected of the ps_ans2 word before the whole pmgr_east
 * page was mapped and the offsets applied by hand.
 */
#define APPLE_NVME_APERTURE_SART_PAGE_OFFSET_OK UINT32_C(0x00000040)
/* Every check above passed and MapResources proceeded. Its ABSENCE with a
 * non-zero find_adapter_result means the mapping was refused, not the power. */
#define APPLE_NVME_APERTURE_ACCEPTED UINT32_C(0x00000080)

/*
 * find_adapter_result when an aperture mapped to something that is not a
 * usable kernel virtual address.  Distinct from every SP_RETURN_* value so a
 * decoder cannot read it as StorPort's own verdict.
 */
#define APPLE_NVME_APERTURE_STATUS_NOT_A_VA INT32_C(-1020)

/* pmgr_derive_flags bits. */
/* The whole pmgr_east page was mapped and the per-domain offsets applied by
 * this driver, rather than trusting a mapper to preserve an unaligned base. */
#define APPLE_NVME_PMGR_DERIVE_PAGE_MAPPED UINT32_C(0x00000001)
/* MmMapIoSpace carried the mapping; StorPortGetDeviceBase refused. */
#define APPLE_NVME_PMGR_DERIVE_MAPPED_BY_MM UINT32_C(0x00000002)
/* All four pmgr_east ANS domain words resolved from the mapped page. Only
 * ANS2 is ever written; the other three are read-only evidence. */
#define APPLE_NVME_PMGR_DERIVE_ALL_DOMAINS UINT32_C(0x00000004)
/* The mapped ps_ans2 VA carries exactly NTASI_ANS_PMGR_OFFSET_ANS2 in its low
 * 12 bits. Its ABSENCE with a performed reset means the wrong word was hit. */
#define APPLE_NVME_PMGR_DERIVE_VA_OFFSET_OK UINT32_C(0x00000008)

/*
 * Which gate in MapResources decided the ps_ans2 reset word's fate.
 * APPEND ONLY: published at a fixed offset and decoded by name.
 */
enum apple_nvme_ans2_derive_status {
    /* MapResources never reached the decision (an earlier _CRS rejection). */
    AppleNvmeAns2DeriveNotEvaluated = 0,
    /* Firmware published the PMGR words as _CRS resources, so nothing needed
     * deriving; PmgrPowerBase[ANS2] comes from the resource list. */
    AppleNvmeAns2DeriveUsedCrs = 1,
    /* Not the SARTv3 profile.  T8015/SARTv2 parts have no ANS2 domain word. */
    AppleNvmeAns2DeriveWrongProfile = 2,
    /* The ASC aperture firmware published is not NTASI_ANS_T602X_ASC_BASE, so
     * the compiled-in pmgr_east base cannot be assumed to describe this SoC.
     * asc_aperture_physical vs asc_aperture_expected says by how much. */
    AppleNvmeAns2DeriveWrongSoc = 3,
    /* Both mappers refused the derived address. */
    AppleNvmeAns2DeriveMapRefused = 4,
    /* Mapped through StorPortGetDeviceBase, the ordinary path. */
    AppleNvmeAns2DeriveOkStorPort = 5,
    /* StorPortGetDeviceBase refused and MmMapIoSpace succeeded. */
    AppleNvmeAns2DeriveOkFallback = 6,
};

/* pmgr_ans2_reset_status when the driver never issued a reset at all. Chosen
 * outside enum ntasi_ans_pmgr_reset_status's range (0, -1..-7). */
#define APPLE_NVME_ANS2_RESET_NOT_ATTEMPTED INT32_C(-1000)

/*
 * Which of Linux's two bring-up shapes StartHardware took.
 * APPEND ONLY: published at a fixed offset and decoded by name.
 */
enum apple_nvme_rtkit_boot_path {
    /* Bring-up did not reach the RTKit stage. */
    AppleNvmeRtkitPathNone = 0,
    /* The coprocessor was already executing and was woken, never halted.
     * apple.c:1119-1121 (apple_rtkit_wake); m1n1 src/rtkit.c:677-683. */
    AppleNvmeRtkitPathWarm = 1,
    /* Halted on entry and reset before the run bit was set. apple.c:1100-1118. */
    AppleNvmeRtkitPathColdReset = 2,
    /* Halted on entry and NO reset was available -- the state that cannot
     * restart ANS, reported explicitly rather than looking like a cold boot. */
    AppleNvmeRtkitPathColdNoReset = 3,
    /* Warm boot failed, so the coprocessor was stopped, reset, and re-booted. */
    AppleNvmeRtkitPathWarmThenReset = 4,
    /*
     * ADOPT A LIVE SESSION.  Neither reference has this shape because neither
     * inherits a coprocessor from a UEFI owner that deliberately kept it
     * running.  Measured on J414s 2026-08-03 (telemetry v14, records
     * 8ce06b8e/d07634e1): Mu hands over with the ASC CPU running and
     * BOOT_STATUS already 0xDE71CE55, and then
     *   - WAKE times out (-22): the firmware never slept, so
     *     SET_IOP_PWR_STATE(INIT) has nothing to wake and it answers nothing;
     *   - COLD after a ps_ans2 reset ALSO times out at wait-HELLO, and
     *     ans_reset_effect_mask == 0xf proves why: that reset moved all four
     *     ASC registers and NOT ONE of the six NVMe registers, so the ANS CPU
     *     was never actually reset and its firmware never re-ran its boot.
     * A coprocessor that never restarts never sends HELLO, so every shape that
     * waits for one is unreachable from Windows on this handoff.
     *
     * What IS true is that the firmware is alive and serving -- it answered a
     * crashlog buffer request naming an IOVA it still held from Mu's session --
     * and the NVMe front end is untouched. On Apple ANS, RTKit is only the
     * boot/power channel; I/O is doorbells plus NVMMU. So this path takes the
     * inherited session as given and goes straight to the controller.
     */
    AppleNvmeRtkitPathAdoptLive = 5,
};

/* Gates and outcomes that are booleans in the adapter. */
#define APPLE_NVME_START_FLAG_PMGR_RESOURCES_PRESENT UINT32_C(0x00000001)
#define APPLE_NVME_START_FLAG_PMGR_LAYOUT_VALIDATED UINT32_C(0x00000002)
#define APPLE_NVME_START_FLAG_PMGR_DOMAINS_ACTIVE UINT32_C(0x00000004)
#define APPLE_NVME_START_FLAG_READ_ONLY_REQUIRED UINT32_C(0x00000008)
#define APPLE_NVME_START_FLAG_READ_ONLY_ACTIVE UINT32_C(0x00000010)
#define APPLE_NVME_START_FLAG_RESOURCES_MAPPED UINT32_C(0x00000020)
#define APPLE_NVME_START_FLAG_HARDWARE_READY UINT32_C(0x00000040)
#define APPLE_NVME_START_FLAG_FATAL UINT32_C(0x00000080)
#define APPLE_NVME_START_FLAG_PASSIVE_INIT_ENTERED UINT32_C(0x00000100)
/* The MMIO-bearing fields above were actually read, rather than left zero
 * because the PMGR gate forbade the load. Without this, "CSTS == 0" and
 * "CSTS was never read" are the same bytes. */
#define APPLE_NVME_START_FLAG_MMIO_READ UINT32_C(0x00000200)
/* Version 2. The *_entry fields were sampled; without this a zero there is
 * ambiguous in exactly the way MMIO_READ exists to prevent. */
#define APPLE_NVME_START_FLAG_ENTRY_SAMPLED UINT32_C(0x00000400)
/* The ASC CPU already had START set when this driver first looked, i.e. the
 * coprocessor was handed over RUNNING rather than halted. */
#define APPLE_NVME_START_FLAG_ASC_WAS_RUNNING UINT32_C(0x00000800)
/* NVMe BOOT_STATUS already read NTASI_ANS_BOOT_STATUS_OK before this driver
 * started the CPU, so that value is inherited, not earned. */
#define APPLE_NVME_START_FLAG_ANS_BOOT_STATUS_PRESET UINT32_C(0x00001000)
/* Every one of the 16 SART entries read back with flags == 0 at SART init:
 * the ANS DMA allow-list is completely empty, including any window iBoot
 * armed. m1n1 (src/sart.c) and Linux (drivers/soc/apple/sart.c) both treat
 * inherited entries as PROTECTED and never revoke them, so an empty list is
 * a state neither reference implementation has ever booted ANS from. */
#define APPLE_NVME_START_FLAG_SART_EMPTY_AT_INIT UINT32_C(0x00002000)
/* Version 3. The ps_ans2 power-state word was NOT described by _CRS and was
 * derived from the compiled-in, hardware-confirmed T602x pmgr_east address
 * instead, so the ANS2 reset is reachable on firmware that publishes the PMGR
 * words as _DSD. Without this, a mapped ANS2 word looks like a _CRS one. */
#define APPLE_NVME_START_FLAG_PMGR_ANS2_DERIVED UINT32_C(0x00004000)
/* An assert/deassert pair actually ran against the ps_ans2 word this attempt.
 * pmgr_ans2_reset_status says whether it converged. */
#define APPLE_NVME_START_FLAG_ANS2_RESET_PERFORMED UINT32_C(0x00008000)
/* The coprocessor was executing when bring-up started, so the warm path was
 * taken and the run bit was never cleared. */
#define APPLE_NVME_START_FLAG_ASC_WARM_PATH UINT32_C(0x00010000)

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
/*
 * Size AND per-field offsets, for the reason recorded in the source-level contract
 * as "Verify struct offsets, not headers": RE'd headers and cached offsets
 * have been wrong repeatedly in this project, so nothing a decoder reads is
 * left to the compiler's layout rules unchecked.
 * tests/test_apple_nvme_telemetry.py additionally cross-checks these numbers
 * against AppleNvmeStartTelemetry.layout.json, which is what the decoder is
 * generated from.
 */
#define APPLE_NVME_START_ASSERT_OFFSET(_field, _offset)                       \
    _Static_assert(offsetof(struct apple_nvme_start_telemetry_v1, _field) ==  \
                       (_offset##u),                                          \
                   "ANSR offset moved: " #_field)

_Static_assert(sizeof(struct apple_nvme_start_telemetry_v1) == 744u,
               "ANSR ABI size changed without a version bump");
/* v1 was 192 bytes and every one of those offsets is asserted unchanged
 * below; the v2 tail starts exactly where v1 ended. */
_Static_assert(offsetof(struct apple_nvme_start_telemetry_v1,
                        rtkit_last_rx_payload) == 192u,
               "the v2 tail must begin at the old record size");
/* v2 was 264 bytes; the v3 tail starts exactly where v2 ended. */
_Static_assert(offsetof(struct apple_nvme_start_telemetry_v1,
                        asc_cpu_status) == 264u,
               "the v3 tail must begin at the v2 record size");
/* v3 was 312 bytes; the v4 tail starts exactly where v3 ended. */
_Static_assert(offsetof(struct apple_nvme_start_telemetry_v1,
                        asc_aperture_physical) == 312u,
               "the v4 tail must begin at the v3 record size");
/* v4 was 384 bytes; the v5 tail starts exactly where v4 ended. */
_Static_assert(offsetof(struct apple_nvme_start_telemetry_v1,
                        pmgr_page_physical) == 384u,
               "the v5 tail must begin at the v4 record size");
/* v5 was 416 bytes; the v6 tail starts exactly where v5 ended. */
_Static_assert(offsetof(struct apple_nvme_start_telemetry_v1,
                        asc_cpu_control_before_release) == 416u,
               "the v6 tail must begin at the v5 record size");
/* v6 was 448 bytes; the v7 tail starts exactly where v6 ended. */
_Static_assert(offsetof(struct apple_nvme_start_telemetry_v1,
                        pmgr_ans2_word_at_gate_entry) == 448u,
               "the v7 tail must begin at the v6 record size");
/* v7 was 464 bytes; the v8 tail starts exactly where v7 ended. */
_Static_assert(offsetof(struct apple_nvme_start_telemetry_v1,
                        pmgr_ans2_power_on_status) == 464u,
               "the v8 tail must begin at the v7 record size");
/* v8 was 472 bytes; the v9 tail starts exactly where v8 ended. */
_Static_assert(offsetof(struct apple_nvme_start_telemetry_v1,
                        pmgr_ans2_gate_va) == 472u,
               "the v9 tail must begin at the v8 record size");
/* v9 was 496 bytes; the v10 tail starts exactly where v9 ended. */
_Static_assert(offsetof(struct apple_nvme_start_telemetry_v1,
                        pmgr_ans2_after_release_va) == 496u,
               "the v10 tail must begin at the v9 record size");
/* v10 was 552 bytes; the v11 tail starts exactly where v10 ended. */
_Static_assert(offsetof(struct apple_nvme_start_telemetry_v1,
                        rtkit_stale_first_payload) == 552u,
               "the v11 tail must begin at the v10 record size");
/* v11 was 648 bytes; the v12 tail starts exactly where v11 ended. */
_Static_assert(offsetof(struct apple_nvme_start_telemetry_v1,
                        pmgr_preflight_before) == 648u,
               "the v12 tail must begin at the v11 record size");

APPLE_NVME_START_ASSERT_OFFSET(pmgr_power_physical, 0);
APPLE_NVME_START_ASSERT_OFFSET(namespace_block_count, 32);
APPLE_NVME_START_ASSERT_OFFSET(dma_pool_physical, 40);
APPLE_NVME_START_ASSERT_OFFSET(signature, 48);
APPLE_NVME_START_ASSERT_OFFSET(version, 52);
APPLE_NVME_START_ASSERT_OFFSET(size, 56);
APPLE_NVME_START_ASSERT_OFFSET(stage, 60);
APPLE_NVME_START_ASSERT_OFFSET(flags, 64);
APPLE_NVME_START_ASSERT_OFFSET(start_status, 68);
APPLE_NVME_START_ASSERT_OFFSET(find_adapter_result, 72);
APPLE_NVME_START_ASSERT_OFFSET(access_range_count, 76);
APPLE_NVME_START_ASSERT_OFFSET(access_ranges_required, 80);
APPLE_NVME_START_ASSERT_OFFSET(profile, 84);
APPLE_NVME_START_ASSERT_OFFSET(start_attempts, 88);
APPLE_NVME_START_ASSERT_OFFSET(success_marker, 92);
APPLE_NVME_START_ASSERT_OFFSET(sart_used_entries, 96);
APPLE_NVME_START_ASSERT_OFFSET(sart_protected_entries, 100);
APPLE_NVME_START_ASSERT_OFFSET(asc_cpu_control, 104);
APPLE_NVME_START_ASSERT_OFFSET(asc_a2i_control, 108);
APPLE_NVME_START_ASSERT_OFFSET(asc_i2a_control, 112);
APPLE_NVME_START_ASSERT_OFFSET(rtkit_flags, 116);
APPLE_NVME_START_ASSERT_OFFSET(rtkit_iop_power, 120);
APPLE_NVME_START_ASSERT_OFFSET(rtkit_ap_power, 124);
APPLE_NVME_START_ASSERT_OFFSET(nvme_cc, 128);
APPLE_NVME_START_ASSERT_OFFSET(nvme_csts, 132);
APPLE_NVME_START_ASSERT_OFFSET(nvme_boot_status, 136);
APPLE_NVME_START_ASSERT_OFFSET(controller_flags, 140);
APPLE_NVME_START_ASSERT_OFFSET(last_substage, 144);
APPLE_NVME_START_ASSERT_OFFSET(failure_operation, 148);
APPLE_NVME_START_ASSERT_OFFSET(failure_register, 152);
APPLE_NVME_START_ASSERT_OFFSET(failure_observed, 156);
APPLE_NVME_START_ASSERT_OFFSET(failure_expected, 160);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_power_values, 164);
APPLE_NVME_START_ASSERT_OFFSET(publish_status, 180);
APPLE_NVME_START_ASSERT_OFFSET(publish_target, 184);
APPLE_NVME_START_ASSERT_OFFSET(publish_count, 188);
/* Version 2. */
APPLE_NVME_START_ASSERT_OFFSET(rtkit_last_rx_payload, 192);
APPLE_NVME_START_ASSERT_OFFSET(rtkit_last_tx_payload, 200);
APPLE_NVME_START_ASSERT_OFFSET(rtkit_last_rx_endpoint, 208);
APPLE_NVME_START_ASSERT_OFFSET(rtkit_last_tx_endpoint, 212);
APPLE_NVME_START_ASSERT_OFFSET(rtkit_system_endpoints, 216);
APPLE_NVME_START_ASSERT_OFFSET(rtkit_boot_step, 220);
APPLE_NVME_START_ASSERT_OFFSET(rtkit_poll_attempts, 224);
APPLE_NVME_START_ASSERT_OFFSET(rtkit_epmap_rounds, 228);
APPLE_NVME_START_ASSERT_OFFSET(rtkit_messages_received, 232);
APPLE_NVME_START_ASSERT_OFFSET(rtkit_messages_sent, 236);
APPLE_NVME_START_ASSERT_OFFSET(rtkit_hello_version, 240);
APPLE_NVME_START_ASSERT_OFFSET(rtkit_optional_endpoints_failed, 244);
APPLE_NVME_START_ASSERT_OFFSET(asc_cpu_control_entry, 248);
APPLE_NVME_START_ASSERT_OFFSET(asc_i2a_control_entry, 252);
APPLE_NVME_START_ASSERT_OFFSET(nvme_boot_status_entry, 256);
APPLE_NVME_START_ASSERT_OFFSET(sart_entry_counts_entry, 260);
/* Version 3. */
APPLE_NVME_START_ASSERT_OFFSET(asc_cpu_status, 264);
APPLE_NVME_START_ASSERT_OFFSET(asc_cpu_status_entry, 268);
APPLE_NVME_START_ASSERT_OFFSET(asc_a2i_control_entry, 272);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_ans2_reset_status, 276);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_ans2_word_before, 280);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_ans2_word_after, 284);
APPLE_NVME_START_ASSERT_OFFSET(rtkit_boot_attempts, 288);
APPLE_NVME_START_ASSERT_OFFSET(rtkit_boot_path, 292);
APPLE_NVME_START_ASSERT_OFFSET(rtkit_first_status, 296);
APPLE_NVME_START_ASSERT_OFFSET(rtkit_first_boot_step, 300);
APPLE_NVME_START_ASSERT_OFFSET(rtkit_ap_power_acked, 304);
APPLE_NVME_START_ASSERT_OFFSET(rtkit_unexpected_mgmt, 308);
/* Version 4. */
APPLE_NVME_START_ASSERT_OFFSET(asc_aperture_physical, 312);
APPLE_NVME_START_ASSERT_OFFSET(nvme_aperture_physical, 320);
APPLE_NVME_START_ASSERT_OFFSET(sart_aperture_physical, 328);
APPLE_NVME_START_ASSERT_OFFSET(ans2_derived_physical, 336);
APPLE_NVME_START_ASSERT_OFFSET(asc_aperture_expected, 344);
APPLE_NVME_START_ASSERT_OFFSET(asc_aperture_length, 352);
APPLE_NVME_START_ASSERT_OFFSET(nvme_aperture_length, 356);
APPLE_NVME_START_ASSERT_OFFSET(sart_aperture_length, 360);
APPLE_NVME_START_ASSERT_OFFSET(ans2_derive_status, 364);
APPLE_NVME_START_ASSERT_OFFSET(ans2_map_storport_null, 368);
APPLE_NVME_START_ASSERT_OFFSET(ans2_map_fallback_null, 372);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_word_usable, 376);
APPLE_NVME_START_ASSERT_OFFSET(access_range_memory_mask, 380);
/* Version 5. */
APPLE_NVME_START_ASSERT_OFFSET(pmgr_page_physical, 384);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_ans2_word_settled, 392);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_ans2_word_at_boot, 396);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_ans2_settle_polls, 400);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_ans2_settle_status, 404);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_ans2_va_offset, 408);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_derive_flags, 412);
/* Version 6. */
APPLE_NVME_START_ASSERT_OFFSET(asc_cpu_control_before_release, 416);
APPLE_NVME_START_ASSERT_OFFSET(asc_cpu_control_written, 420);
APPLE_NVME_START_ASSERT_OFFSET(asc_cpu_control_readback, 424);
APPLE_NVME_START_ASSERT_OFFSET(asc_cpu_status_before_release, 428);
APPLE_NVME_START_ASSERT_OFFSET(asc_cpu_status_after_release, 432);
APPLE_NVME_START_ASSERT_OFFSET(asc_cpu_status_first_change, 436);
APPLE_NVME_START_ASSERT_OFFSET(asc_cpu_status_change_polls, 440);
APPLE_NVME_START_ASSERT_OFFSET(asc_release_flags, 444);
/* Version 7. */
APPLE_NVME_START_ASSERT_OFFSET(pmgr_ans2_word_at_gate_entry, 448);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_ans2_word_after_boot, 452);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_ans2_release_gate_polls, 456);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_ans2_release_gate_status, 460);
/* Version 8. */
APPLE_NVME_START_ASSERT_OFFSET(pmgr_ans2_power_on_status, 464);
APPLE_NVME_START_ASSERT_OFFSET(reserved_v8, 468);
/* Version 9. */
APPLE_NVME_START_ASSERT_OFFSET(pmgr_ans2_gate_va, 472);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_ans2_sweep_va, 480);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_ans2_gate_extracted, 488);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_ans2_sweep_word, 492);
/* Version 10. */
APPLE_NVME_START_ASSERT_OFFSET(pmgr_ans2_after_release_va, 496);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_ans2_after_release_word, 504);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_ans2_after_release_extracted, 508);
APPLE_NVME_START_ASSERT_OFFSET(asc_cpu_status_trace, 512);
APPLE_NVME_START_ASSERT_OFFSET(asc_cpu_status_trace_polls, 528);
APPLE_NVME_START_ASSERT_OFFSET(asc_cpu_status_transitions, 544);
APPLE_NVME_START_ASSERT_OFFSET(reserved_v10, 548);
/* Version 11. */
APPLE_NVME_START_ASSERT_OFFSET(rtkit_stale_first_payload, 552);
APPLE_NVME_START_ASSERT_OFFSET(rtkit_stale_messages_drained, 560);
APPLE_NVME_START_ASSERT_OFFSET(rtkit_stale_first_endpoint, 564);
APPLE_NVME_START_ASSERT_OFFSET(rtkit_boot_mode, 568);
APPLE_NVME_START_ASSERT_OFFSET(ans_reset_effect_mask, 572);
APPLE_NVME_START_ASSERT_OFFSET(ans_reset_probe_flags, 576);
APPLE_NVME_START_ASSERT_OFFSET(nvme_cc_entry, 580);
APPLE_NVME_START_ASSERT_OFFSET(nvme_csts_entry, 584);
APPLE_NVME_START_ASSERT_OFFSET(nvme_linear_sq_ctrl_entry, 588);
APPLE_NVME_START_ASSERT_OFFSET(nvme_unknown_ctrl_entry, 592);
APPLE_NVME_START_ASSERT_OFFSET(nvme_max_pend_cmds_entry, 596);
APPLE_NVME_START_ASSERT_OFFSET(asc_cpu_control_after_reset, 600);
APPLE_NVME_START_ASSERT_OFFSET(asc_cpu_status_after_reset, 604);
APPLE_NVME_START_ASSERT_OFFSET(asc_a2i_control_after_reset, 608);
APPLE_NVME_START_ASSERT_OFFSET(asc_i2a_control_after_reset, 612);
APPLE_NVME_START_ASSERT_OFFSET(nvme_boot_status_after_reset, 616);
APPLE_NVME_START_ASSERT_OFFSET(nvme_cc_after_reset, 620);
APPLE_NVME_START_ASSERT_OFFSET(nvme_csts_after_reset, 624);
APPLE_NVME_START_ASSERT_OFFSET(nvme_linear_sq_ctrl_after_reset, 628);
APPLE_NVME_START_ASSERT_OFFSET(nvme_unknown_ctrl_after_reset, 632);
APPLE_NVME_START_ASSERT_OFFSET(nvme_max_pend_cmds_after_reset, 636);
APPLE_NVME_START_ASSERT_OFFSET(asc_cpu_control_after_unwind, 640);
APPLE_NVME_START_ASSERT_OFFSET(asc_cpu_status_after_unwind, 644);
/* Version 12. */
APPLE_NVME_START_ASSERT_OFFSET(pmgr_preflight_before, 648);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_preflight_after, 664);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_preflight_before_mask, 680);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_preflight_after_mask, 684);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_preflight_parent_off_mask, 688);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_preflight_status, 692);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_preflight_failed_domain, 696);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_all_domains_validated, 700);
/* Version 13. */
APPLE_NVME_START_ASSERT_OFFSET(pmgr_gate_blocked_mmio, 704);
APPLE_NVME_START_ASSERT_OFFSET(pmgr_gate_first_blocked, 708);
/* Version 14. */
APPLE_NVME_START_ASSERT_OFFSET(asc_base_va, 712);
APPLE_NVME_START_ASSERT_OFFSET(nvme_base_va, 720);
APPLE_NVME_START_ASSERT_OFFSET(sart_base_va, 728);
APPLE_NVME_START_ASSERT_OFFSET(aperture_map_flags, 736);
APPLE_NVME_START_ASSERT_OFFSET(reserved_v14, 740);
#endif

#endif
