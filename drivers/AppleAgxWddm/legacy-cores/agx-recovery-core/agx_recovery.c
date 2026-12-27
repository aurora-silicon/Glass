/* SPDX-License-Identifier: MIT */
#include "agx_recovery.h"

#include <string.h>

/* PipeType: Vertex=0, Fragment=1, Compute=2 (fw/channels.rs:118-123). */
#define RECOVERY_MAX_PIPE_TYPE 2u

static void recovery_reset(struct ntasi_agx_recovery *recovery)
{
    memset(recovery, 0, sizeof(*recovery));
    recovery->kind = NTASI_AGX_RECOVERY_KIND_NONE;
    recovery->state = NTASI_AGX_RECOVERY_STATE_IDLE;
    recovery->pending = NTASI_AGX_RECOVERY_ACTION_NONE;
}

int ntasi_agx_recovery_begin_halt_resume(struct ntasi_agx_recovery *recovery,
                                         uint32_t poll_limit)
{
    if (recovery == NULL || poll_limit == 0)
        return NTASI_AGX_RECOVERY_ERR_ARGUMENT;
    recovery_reset(recovery);
    recovery->kind = NTASI_AGX_RECOVERY_KIND_HALT_RESUME;
    recovery->state = NTASI_AGX_RECOVERY_STATE_AWAIT_HALT;
    recovery->poll_limit = poll_limit;
    return NTASI_AGX_RECOVERY_OK;
}

int ntasi_agx_recovery_begin_channel(struct ntasi_agx_recovery *recovery,
                                     uint32_t pipe_type,
                                     uint64_t work_queue_dva,
                                     uint32_t event_value)
{
    if (recovery == NULL || work_queue_dva == 0 ||
        pipe_type > RECOVERY_MAX_PIPE_TYPE)
        return NTASI_AGX_RECOVERY_ERR_ARGUMENT;
    recovery_reset(recovery);
    recovery->kind = NTASI_AGX_RECOVERY_KIND_CHANNEL;
    recovery->state = NTASI_AGX_RECOVERY_STATE_SEND_CHANNEL;
    recovery->pipe_type = pipe_type;
    recovery->work_queue_dva = work_queue_dva;
    recovery->event_value = event_value;
    return NTASI_AGX_RECOVERY_OK;
}

static int step_halt_resume(struct ntasi_agx_recovery *recovery,
                            uint64_t halt_count, uint32_t halted,
                            enum ntasi_agx_recovery_action *out_action)
{
    if (!recovery->entry_observed) {
        recovery->entry_observed = true;
        recovery->halt_count_at_entry = halt_count;
        recovery->halted_at_entry = halted;
    }
    recovery->halt_count_at_exit = halt_count;

    switch (recovery->state) {
    case NTASI_AGX_RECOVERY_STATE_AWAIT_HALT:
        if (halted != 0) {
            /* gpu.rs:1083-1086: halted is set, so recovery is authorized. */
            recovery->state = NTASI_AGX_RECOVERY_STATE_PUBLISH;
            break;
        }
        /*
         * gpu.rs:1066-1076: bounded wait, then one final read. Charging the
         * poll before comparing makes the budget's last observation itself the
         * final read, which is what the Rust loop's post-loop re-read does.
         */
        if (recovery->poll_count >= recovery->poll_limit) {
            /* gpu.rs:1088 "Cannot recover." -- emit no write at all. */
            recovery->state = NTASI_AGX_RECOVERY_STATE_UNRECOVERABLE;
            recovery->pending = NTASI_AGX_RECOVERY_ACTION_NONE;
            *out_action = NTASI_AGX_RECOVERY_ACTION_NONE;
            return NTASI_AGX_RECOVERY_OK;
        }
        recovery->poll_count++;
        recovery->pending = NTASI_AGX_RECOVERY_ACTION_POLL_HALTED;
        *out_action = NTASI_AGX_RECOVERY_ACTION_POLL_HALTED;
        return NTASI_AGX_RECOVERY_OK;
    case NTASI_AGX_RECOVERY_STATE_PUBLISH:
        break;
    case NTASI_AGX_RECOVERY_STATE_RESUMED:
    case NTASI_AGX_RECOVERY_STATE_UNRECOVERABLE:
        recovery->pending = NTASI_AGX_RECOVERY_ACTION_NONE;
        *out_action = NTASI_AGX_RECOVERY_ACTION_NONE;
        return NTASI_AGX_RECOVERY_OK;
    default:
        return NTASI_AGX_RECOVERY_ERR_STATE;
    }

    /* PUBLISH: the two writes are strictly ordered (gpu.rs:1085-1086). */
    if (!recovery->cleared_halted) {
        recovery->pending = NTASI_AGX_RECOVERY_ACTION_CLEAR_HALTED;
        *out_action = NTASI_AGX_RECOVERY_ACTION_CLEAR_HALTED;
        return NTASI_AGX_RECOVERY_OK;
    }
    if (!recovery->set_resume) {
        recovery->pending = NTASI_AGX_RECOVERY_ACTION_SET_RESUME;
        *out_action = NTASI_AGX_RECOVERY_ACTION_SET_RESUME;
        return NTASI_AGX_RECOVERY_OK;
    }
    recovery->state = NTASI_AGX_RECOVERY_STATE_RESUMED;
    recovery->pending = NTASI_AGX_RECOVERY_ACTION_NONE;
    *out_action = NTASI_AGX_RECOVERY_ACTION_NONE;
    return NTASI_AGX_RECOVERY_OK;
}

int ntasi_agx_recovery_step(struct ntasi_agx_recovery *recovery,
                            uint64_t halt_count, uint32_t halted,
                            enum ntasi_agx_recovery_action *out_action)
{
    if (recovery == NULL || out_action == NULL)
        return NTASI_AGX_RECOVERY_ERR_ARGUMENT;
    *out_action = NTASI_AGX_RECOVERY_ACTION_NONE;

    /* An authorized action must be acknowledged before the next step. */
    if (recovery->pending != NTASI_AGX_RECOVERY_ACTION_NONE &&
        recovery->pending != NTASI_AGX_RECOVERY_ACTION_POLL_HALTED)
        return NTASI_AGX_RECOVERY_ERR_SEQUENCE;

    switch (recovery->kind) {
    case NTASI_AGX_RECOVERY_KIND_HALT_RESUME:
        return step_halt_resume(recovery, halt_count, halted, out_action);
    case NTASI_AGX_RECOVERY_KIND_CHANNEL:
        if (recovery->state == NTASI_AGX_RECOVERY_STATE_SEND_CHANNEL) {
            /* Revalidate the payload immediately before authorizing a send;
             * a zero work queue would be a null firmware dereference. */
            if (recovery->work_queue_dva == 0 ||
                recovery->pipe_type > RECOVERY_MAX_PIPE_TYPE) {
                recovery->state = NTASI_AGX_RECOVERY_STATE_UNRECOVERABLE;
                return NTASI_AGX_RECOVERY_OK;
            }
            recovery->pending =
                NTASI_AGX_RECOVERY_ACTION_SEND_RECOVER_CHANNEL;
            *out_action = NTASI_AGX_RECOVERY_ACTION_SEND_RECOVER_CHANNEL;
            return NTASI_AGX_RECOVERY_OK;
        }
        if (recovery->state == NTASI_AGX_RECOVERY_STATE_CHANNEL_SENT ||
            recovery->state == NTASI_AGX_RECOVERY_STATE_UNRECOVERABLE)
            return NTASI_AGX_RECOVERY_OK;
        return NTASI_AGX_RECOVERY_ERR_STATE;
    case NTASI_AGX_RECOVERY_KIND_NONE:
    default:
        return NTASI_AGX_RECOVERY_ERR_STATE;
    }
}

int ntasi_agx_recovery_ack(struct ntasi_agx_recovery *recovery,
                           enum ntasi_agx_recovery_action action,
                           bool succeeded)
{
    if (recovery == NULL)
        return NTASI_AGX_RECOVERY_ERR_ARGUMENT;
    if (action == NTASI_AGX_RECOVERY_ACTION_NONE ||
        recovery->pending != action)
        return NTASI_AGX_RECOVERY_ERR_SEQUENCE;
    recovery->pending = NTASI_AGX_RECOVERY_ACTION_NONE;

    switch (action) {
    case NTASI_AGX_RECOVERY_ACTION_POLL_HALTED:
        /* A stall that could not be performed is not a protocol failure, but
         * it does end the wait: without a fresh delay the remaining budget is
         * meaningless, so fail closed rather than spinning. */
        if (!succeeded)
            recovery->state = NTASI_AGX_RECOVERY_STATE_UNRECOVERABLE;
        return NTASI_AGX_RECOVERY_OK;
    case NTASI_AGX_RECOVERY_ACTION_CLEAR_HALTED:
        if (!succeeded) {
            /* Firmware stays halted and untouched -- the safe failure. */
            recovery->state = NTASI_AGX_RECOVERY_STATE_UNRECOVERABLE;
            return NTASI_AGX_RECOVERY_OK;
        }
        recovery->cleared_halted = true;
        return NTASI_AGX_RECOVERY_OK;
    case NTASI_AGX_RECOVERY_ACTION_SET_RESUME:
        if (!succeeded) {
            /* halted was already cleared, so the handshake is half-published
             * and its outcome is unknowable. Never retry; fail closed. */
            recovery->state = NTASI_AGX_RECOVERY_STATE_UNRECOVERABLE;
            return NTASI_AGX_RECOVERY_OK;
        }
        recovery->set_resume = true;
        recovery->state = NTASI_AGX_RECOVERY_STATE_RESUMED;
        return NTASI_AGX_RECOVERY_OK;
    case NTASI_AGX_RECOVERY_ACTION_SEND_RECOVER_CHANNEL:
        recovery->state = succeeded ?
            NTASI_AGX_RECOVERY_STATE_CHANNEL_SENT :
            NTASI_AGX_RECOVERY_STATE_UNRECOVERABLE;
        return NTASI_AGX_RECOVERY_OK;
    default:
        return NTASI_AGX_RECOVERY_ERR_ARGUMENT;
    }
}

bool ntasi_agx_recovery_complete(const struct ntasi_agx_recovery *recovery)
{
    if (recovery == NULL)
        return false;
    if (recovery->pending != NTASI_AGX_RECOVERY_ACTION_NONE)
        return false;
    return recovery->state == NTASI_AGX_RECOVERY_STATE_RESUMED ||
           recovery->state == NTASI_AGX_RECOVERY_STATE_CHANNEL_SENT ||
           recovery->state == NTASI_AGX_RECOVERY_STATE_UNRECOVERABLE;
}

bool ntasi_agx_recovery_succeeded(const struct ntasi_agx_recovery *recovery)
{
    if (recovery == NULL)
        return false;
    if (recovery->kind == NTASI_AGX_RECOVERY_KIND_CHANNEL)
        return recovery->state == NTASI_AGX_RECOVERY_STATE_CHANNEL_SENT;
    return recovery->state == NTASI_AGX_RECOVERY_STATE_RESUMED &&
           recovery->cleared_halted && recovery->set_resume;
}
