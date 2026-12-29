/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_RECOVERY_H
#define NTASI_AGX_RECOVERY_H

/*
 * AGX firmware recovery contract: the halt/resume handshake used after a Fault
 * or Timeout event, and the RecoverChannel device-control message used after a
 * ChannelError.
 *
 * Before this core, a terminal Event outcome permanently poisoned the KMD
 * completion path -- the adapter quiesced and only a reboot brought the GPU
 * back. That is the wrong failure mode for bring-up, where faults are the
 * expected case, so the sequence is modelled here as a pure state machine with
 * no MMIO, timers, locks, allocation, WDF, or Windows dependency. The adapter
 * supplies observations of the firmware-visible `fw_status` words and performs
 * the writes this core authorizes, in the exact order it authorizes them.
 *
 * ---------------------------------------------------------------------------
 * SOURCE OF TRUTH (linux-asahi tag asahi-7.0.13-1, commit 030248d39b4,
 * paths under drivers/gpu/drm/asahi/)
 * ---------------------------------------------------------------------------
 * `GpuManager::recover()`, gpu.rs:1058-1091, is the whole halt/resume
 * protocol. Reproduced exactly:
 *
 *   1. read `fw_status.flags.halt_count` (u64) and `.halted` (u32);
 *   2. if `halted == 0`, poll `.halted` for at most HALT_ENTER_TIMEOUT =
 *      100 ms (gpu.rs:139), with a memory-sync between reads, then read
 *      `.halted` once more;
 *   3. if `halted != 0`: store `halted = 0`, THEN store `resume = 1`
 *      (gpu.rs:1085-1086, both SeqCst, in that order);
 *   4. if `halted == 0` after the wait: log "Cannot recover" and write
 *      NOTHING (gpu.rs:1088).
 *
 * Step 4 is load-bearing: a firmware that never halted must not be poked with
 * a resume, so the state machine's unrecoverable terminal emits no write.
 *
 * Callers: `handle_fault()` gpu.rs:1443-1457 and `handle_timeout()`
 * gpu.rs:1422-1441 both mark the affected work failed and then call
 * `recover()`. `handle_channel_error()` gpu.rs:1459-1524 does NOT call
 * `recover()`; it sends DeviceControlMsg::RecoverChannel and rings the DevCtrl
 * doorbell instead. Those are two distinct recoveries and this core keeps them
 * distinct.
 *
 * `fw_status` field offsets are cross-checked independently: FwStatusFlags
 * (fw/initdata.rs:38-53) sits at +0x10 inside FwStatus (fw/initdata.rs:57-60,
 * after the 0x10-byte fwctl ChannelRing), giving halt_count @0x10, halted
 * @0x20, resume @0x30 -- which is exactly what
 * agx-initdata-core/agx_initdata.h's `ntasi_agx_initdata_fw_status` already
 * declares. Two derivations agreeing is the anchor; neither is trusted alone.
 *
 * ---------------------------------------------------------------------------
 * DELIBERATELY NOT CLAIMED
 * ---------------------------------------------------------------------------
 * `halt_count` is captured before and after so the adapter can REPORT it.
 * Whether firmware bumps it on halt or on resume is not established by any
 * source read for this core, so recovery success is NOT gated on it. The
 * counters are telemetry, not a verdict.
 */

#include <stdbool.h>
#include <stdint.h>

/* Asahi HALT_ENTER_TIMEOUT is 100 ms (gpu.rs:139). Expressed here as a poll
 * budget so the adapter can choose its own stall granularity; a 1-us stall
 * between observations makes this exactly 100 ms. */
#define NTASI_AGX_RECOVERY_HALT_POLL_LIMIT_1US 100000u

enum ntasi_agx_recovery_result {
    NTASI_AGX_RECOVERY_OK = 0,
    NTASI_AGX_RECOVERY_ERR_ARGUMENT = -1,
    NTASI_AGX_RECOVERY_ERR_STATE = -2,
    NTASI_AGX_RECOVERY_ERR_SEQUENCE = -3,
};

enum ntasi_agx_recovery_kind {
    NTASI_AGX_RECOVERY_KIND_NONE = 0,
    /* Fault or Timeout: the fw_status halt/resume handshake. */
    NTASI_AGX_RECOVERY_KIND_HALT_RESUME = 1,
    /* ChannelError: a RecoverChannel DevCtrl message plus its doorbell. */
    NTASI_AGX_RECOVERY_KIND_CHANNEL = 2,
};

enum ntasi_agx_recovery_state {
    NTASI_AGX_RECOVERY_STATE_IDLE = 0,
    /* Waiting for firmware to enter the halted state. */
    NTASI_AGX_RECOVERY_STATE_AWAIT_HALT = 1,
    /* Firmware is halted; the two ordered writes are authorized. */
    NTASI_AGX_RECOVERY_STATE_PUBLISH = 2,
    /* Both writes published; recovery has been requested of the firmware. */
    NTASI_AGX_RECOVERY_STATE_RESUMED = 3,
    /* Firmware never halted, or an authorized write failed. No write is
     * outstanding and the adapter must fail closed. */
    NTASI_AGX_RECOVERY_STATE_UNRECOVERABLE = 4,
    /* ChannelError: the RecoverChannel message is authorized to be sent. */
    NTASI_AGX_RECOVERY_STATE_SEND_CHANNEL = 5,
    /* ChannelError: the message was accepted by the transport. */
    NTASI_AGX_RECOVERY_STATE_CHANNEL_SENT = 6,
};

enum ntasi_agx_recovery_action {
    /* Terminal: nothing more to do. Inspect the state for the outcome. */
    NTASI_AGX_RECOVERY_ACTION_NONE = 0,
    /* Stall briefly, re-read halt_count/halted, and step again. */
    NTASI_AGX_RECOVERY_ACTION_POLL_HALTED = 1,
    /* Store 0 to fw_status.halted. Must happen before SET_RESUME. */
    NTASI_AGX_RECOVERY_ACTION_CLEAR_HALTED = 2,
    /* Store 1 to fw_status.resume. */
    NTASI_AGX_RECOVERY_ACTION_SET_RESUME = 3,
    /* Send DeviceControlMsg::RecoverChannel, then ring the DevCtrl doorbell. */
    NTASI_AGX_RECOVERY_ACTION_SEND_RECOVER_CHANNEL = 4,
};

struct ntasi_agx_recovery {
    enum ntasi_agx_recovery_kind kind;
    enum ntasi_agx_recovery_state state;
    enum ntasi_agx_recovery_action pending;

    /* Poll accounting for the AWAIT_HALT wait. */
    uint32_t poll_limit;
    uint32_t poll_count;

    /* Telemetry, never a success criterion (see header comment). */
    bool entry_observed;
    uint64_t halt_count_at_entry;
    uint64_t halt_count_at_exit;
    uint32_t halted_at_entry;

    /* Ordered-write progress. */
    bool cleared_halted;
    bool set_resume;

    /* ChannelError inputs, revalidated before the message may be sent. */
    uint32_t pipe_type;
    uint64_t work_queue_dva;
    uint32_t event_value;
};

/*
 * Begin a Fault/Timeout halt/resume recovery. `poll_limit` is the number of
 * observations the AWAIT_HALT wait may consume before declaring the firmware
 * unrecoverable; it must be non-zero. Pass
 * NTASI_AGX_RECOVERY_HALT_POLL_LIMIT_1US with a 1-us stall to reproduce
 * Asahi's 100-ms budget.
 */
int ntasi_agx_recovery_begin_halt_resume(struct ntasi_agx_recovery *recovery,
                                         uint32_t poll_limit);

/*
 * Begin a ChannelError recovery. `work_queue_dva` is the firmware-visible
 * QueueInfo pointer; it is a GpuWeakPointer and must be non-zero.
 * `pipe_type` must be a valid PipeType (0..2).
 */
int ntasi_agx_recovery_begin_channel(struct ntasi_agx_recovery *recovery,
                                     uint32_t pipe_type,
                                     uint64_t work_queue_dva,
                                     uint32_t event_value);

/*
 * Feed one fresh observation of fw_status and obtain the next action.
 *
 * For a HALT_RESUME recovery the caller must re-read `halt_count` and `halted`
 * from the firmware-shared page immediately before every call; the core
 * assumes each call carries a new observation and charges one poll against the
 * budget when it is still waiting for the halt.
 *
 * For a CHANNEL recovery the observation arguments are ignored.
 *
 * `*out_action` is always written. After a non-NONE action the caller must
 * report the outcome with ntasi_agx_recovery_ack() before stepping again.
 */
int ntasi_agx_recovery_step(struct ntasi_agx_recovery *recovery,
                            uint64_t halt_count, uint32_t halted,
                            enum ntasi_agx_recovery_action *out_action);

/*
 * Report that the action the last step authorized was performed (`succeeded`
 * true) or could not be performed (`succeeded` false).
 *
 * A failed CLEAR_HALTED leaves the firmware halted and untouched, which is
 * safe. A failed SET_RESUME is reported as UNRECOVERABLE even though
 * `halted` was already cleared: the adapter can no longer prove whether
 * firmware will resume, so it must not be treated as live. Both terminate the
 * recovery -- this core never retries a partially published handshake, because
 * re-clearing an already-cleared `halted` would look like a second halt.
 */
int ntasi_agx_recovery_ack(struct ntasi_agx_recovery *recovery,
                           enum ntasi_agx_recovery_action action,
                           bool succeeded);

/* True once no further action is possible. */
bool ntasi_agx_recovery_complete(const struct ntasi_agx_recovery *recovery);

/* True only when the firmware was observed halted and BOTH ordered writes were
 * published. This is "recovery was requested successfully", not "the GPU is
 * proven healthy" -- only subsequent firmware traffic can show that. */
bool ntasi_agx_recovery_succeeded(const struct ntasi_agx_recovery *recovery);

#endif /* NTASI_AGX_RECOVERY_H */
