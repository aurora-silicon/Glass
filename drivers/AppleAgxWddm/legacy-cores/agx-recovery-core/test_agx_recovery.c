/* SPDX-License-Identifier: MIT */
#include "agx_recovery.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

static void check(bool condition, const char *what)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

/*
 * A tiny simulated firmware peer so the ordered writes can be observed the way
 * hardware would see them, rather than only asserting the returned actions.
 */
struct fake_fw {
    uint64_t halt_count;
    uint32_t halted;
    uint32_t resume;
    /* Ordered log of stores, so "halted before resume" is provable. */
    char log[256];
    size_t log_len;
    unsigned polls;
};

static void fw_log(struct fake_fw *fw, const char *token)
{
    size_t n = strlen(token);

    if (fw->log_len + n + 1 >= sizeof(fw->log))
        return;
    memcpy(fw->log + fw->log_len, token, n);
    fw->log_len += n;
    fw->log[fw->log_len] = '\0';
}

/*
 * Drive a halt/resume recovery to completion against `fw`.
 * `halt_after` = number of POLL_HALTED stalls after which firmware sets
 * halted; UINT_MAX means it never halts. `fail_on` is an action whose ack is
 * reported as failed (ACTION_NONE for none).
 */
static void run_halt_resume(struct ntasi_agx_recovery *r, struct fake_fw *fw,
                            uint32_t poll_limit, unsigned halt_after,
                            enum ntasi_agx_recovery_action fail_on)
{
    check(ntasi_agx_recovery_begin_halt_resume(r, poll_limit) ==
              NTASI_AGX_RECOVERY_OK,
          "begin_halt_resume accepts a non-zero budget");

    for (unsigned guard = 0; guard < 4u * poll_limit + 16u; guard++) {
        enum ntasi_agx_recovery_action action;

        if (ntasi_agx_recovery_step(r, fw->halt_count, fw->halted, &action) !=
            NTASI_AGX_RECOVERY_OK) {
            check(false, "step returned an error during a normal run");
            return;
        }
        if (action == NTASI_AGX_RECOVERY_ACTION_NONE)
            return;

        switch (action) {
        case NTASI_AGX_RECOVERY_ACTION_POLL_HALTED:
            fw->polls++;
            if (fw->polls >= halt_after)
                fw->halted = 1;
            break;
        case NTASI_AGX_RECOVERY_ACTION_CLEAR_HALTED:
            if (fail_on != action) {
                fw->halted = 0;
                fw_log(fw, "H");
            }
            break;
        case NTASI_AGX_RECOVERY_ACTION_SET_RESUME:
            if (fail_on != action) {
                fw->resume = 1;
                fw_log(fw, "R");
            }
            break;
        default:
            check(false, "unexpected action in a halt/resume run");
            return;
        }
        check(ntasi_agx_recovery_ack(r, action, fail_on != action) ==
                  NTASI_AGX_RECOVERY_OK,
              "ack accepts the pending action");
    }
    check(false, "halt/resume run did not terminate within its guard bound");
}

static void test_already_halted(void)
{
    struct ntasi_agx_recovery r;
    struct fake_fw fw = {0};

    fw.halt_count = 7;
    fw.halted = 1;
    run_halt_resume(&r, &fw, 100u, 1u, NTASI_AGX_RECOVERY_ACTION_NONE);

    check(ntasi_agx_recovery_complete(&r), "already-halted run completes");
    check(ntasi_agx_recovery_succeeded(&r), "already-halted run succeeds");
    check(r.state == NTASI_AGX_RECOVERY_STATE_RESUMED,
          "already-halted run reaches RESUMED");
    check(fw.polls == 0,
          "an already-halted firmware is never polled (gpu.rs:1066)");
    check(strcmp(fw.log, "HR") == 0,
          "halted is cleared strictly before resume is set (gpu.rs:1085-1086)");
    check(fw.halted == 0 && fw.resume == 1,
          "final firmware state is halted=0, resume=1");
    check(r.halt_count_at_entry == 7,
          "halt_count is captured at entry as telemetry");
}

static void test_halts_after_polling(void)
{
    struct ntasi_agx_recovery r;
    struct fake_fw fw = {0};

    fw.halt_count = 3;
    fw.halted = 0;
    run_halt_resume(&r, &fw, 100u, 5u, NTASI_AGX_RECOVERY_ACTION_NONE);

    check(ntasi_agx_recovery_succeeded(&r),
          "firmware that halts within the budget recovers");
    check(fw.polls == 5, "the wait stops as soon as halted is observed");
    check(strcmp(fw.log, "HR") == 0, "write order holds after a wait");
}

static void test_never_halts_writes_nothing(void)
{
    struct ntasi_agx_recovery r;
    struct fake_fw fw = {0};

    /* halt_after beyond the budget: firmware never halts. */
    run_halt_resume(&r, &fw, 8u, 1000u, NTASI_AGX_RECOVERY_ACTION_NONE);

    check(ntasi_agx_recovery_complete(&r), "unrecoverable run completes");
    check(!ntasi_agx_recovery_succeeded(&r),
          "a firmware that never halts does not report success");
    check(r.state == NTASI_AGX_RECOVERY_STATE_UNRECOVERABLE,
          "never-halted firmware ends UNRECOVERABLE");
    /* This is the load-bearing assertion: gpu.rs:1088 writes NOTHING. */
    check(fw.log_len == 0 && fw.resume == 0,
          "no store is emitted when firmware never halts (gpu.rs:1088)");
    check(r.poll_count == 8u, "the poll budget is honoured exactly");
}

static void test_budget_boundary(void)
{
    struct ntasi_agx_recovery r;
    struct fake_fw fw = {0};

    /* Halts on the very last permitted observation. */
    run_halt_resume(&r, &fw, 4u, 4u, NTASI_AGX_RECOVERY_ACTION_NONE);
    check(ntasi_agx_recovery_succeeded(&r),
          "halting on the final budgeted poll still recovers");
    check(fw.polls == 4, "the final budgeted poll is used");
}

static void test_failed_clear_leaves_firmware_halted(void)
{
    struct ntasi_agx_recovery r;
    struct fake_fw fw = {0};

    fw.halted = 1;
    run_halt_resume(&r, &fw, 16u, 1u,
                    NTASI_AGX_RECOVERY_ACTION_CLEAR_HALTED);

    check(!ntasi_agx_recovery_succeeded(&r),
          "a failed CLEAR_HALTED does not report success");
    check(r.state == NTASI_AGX_RECOVERY_STATE_UNRECOVERABLE,
          "a failed CLEAR_HALTED is terminal");
    check(fw.halted == 1 && fw.resume == 0,
          "a failed CLEAR_HALTED leaves firmware halted and untouched");
    check(fw.log_len == 0, "no store landed");
}

static void test_failed_resume_is_terminal_not_retried(void)
{
    struct ntasi_agx_recovery r;
    struct fake_fw fw = {0};

    fw.halted = 1;
    run_halt_resume(&r, &fw, 16u, 1u, NTASI_AGX_RECOVERY_ACTION_SET_RESUME);

    check(!ntasi_agx_recovery_succeeded(&r),
          "a failed SET_RESUME does not report success");
    check(r.state == NTASI_AGX_RECOVERY_STATE_UNRECOVERABLE,
          "a half-published handshake is terminal");
    check(strcmp(fw.log, "H") == 0,
          "only the halted clear landed; resume never did");
    /* Re-stepping must not re-authorize a write. */
    {
        enum ntasi_agx_recovery_action action;

        check(ntasi_agx_recovery_step(&r, fw.halt_count, fw.halted, &action) ==
                  NTASI_AGX_RECOVERY_OK &&
                  action == NTASI_AGX_RECOVERY_ACTION_NONE,
              "a terminal unrecoverable state authorizes no further write");
    }
}

static void test_channel_recovery(void)
{
    struct ntasi_agx_recovery r;
    enum ntasi_agx_recovery_action action;

    check(ntasi_agx_recovery_begin_channel(&r, 1u,
                                            UINT64_C(0xffffffae00010000),
                                            0x55u) == NTASI_AGX_RECOVERY_OK,
          "begin_channel accepts a valid pipe and queue pointer");
    check(ntasi_agx_recovery_step(&r, 0, 0, &action) ==
              NTASI_AGX_RECOVERY_OK &&
              action == NTASI_AGX_RECOVERY_ACTION_SEND_RECOVER_CHANNEL,
          "channel recovery authorizes exactly one RecoverChannel send");
    check(ntasi_agx_recovery_ack(&r, action, true) == NTASI_AGX_RECOVERY_OK,
          "channel send can be acknowledged");
    check(ntasi_agx_recovery_complete(&r) &&
              ntasi_agx_recovery_succeeded(&r),
          "an accepted RecoverChannel completes successfully");
    check(ntasi_agx_recovery_step(&r, 0, 0, &action) ==
              NTASI_AGX_RECOVERY_OK &&
              action == NTASI_AGX_RECOVERY_ACTION_NONE,
          "a sent channel recovery authorizes nothing further");

    /* A ChannelError must NOT run the halt/resume handshake (gpu.rs:1459+). */
    check(r.cleared_halted == false && r.set_resume == false,
          "channel recovery never touches halted/resume");

    check(ntasi_agx_recovery_begin_channel(&r, 1u, 0, 0) ==
              NTASI_AGX_RECOVERY_ERR_ARGUMENT,
          "begin_channel rejects a null work queue (GpuWeakPointer)");
    check(ntasi_agx_recovery_begin_channel(&r, 3u, UINT64_C(0x1000), 0) ==
              NTASI_AGX_RECOVERY_ERR_ARGUMENT,
          "begin_channel rejects an invalid pipe type");
}

static void test_channel_send_failure(void)
{
    struct ntasi_agx_recovery r;
    enum ntasi_agx_recovery_action action;

    check(ntasi_agx_recovery_begin_channel(&r, 2u, UINT64_C(0x4000), 1u) ==
              NTASI_AGX_RECOVERY_OK, "begin_channel for a compute pipe");
    check(ntasi_agx_recovery_step(&r, 0, 0, &action) ==
              NTASI_AGX_RECOVERY_OK,
          "channel step authorizes the send");
    check(ntasi_agx_recovery_ack(&r, action, false) ==
              NTASI_AGX_RECOVERY_OK,
          "a rejected send can be acknowledged as failed");
    check(!ntasi_agx_recovery_succeeded(&r) &&
              r.state == NTASI_AGX_RECOVERY_STATE_UNRECOVERABLE,
          "a rejected RecoverChannel is unrecoverable, not silently ignored");
}

static void test_sequence_and_argument_guards(void)
{
    struct ntasi_agx_recovery r;
    enum ntasi_agx_recovery_action action;

    check(ntasi_agx_recovery_begin_halt_resume(NULL, 1) ==
              NTASI_AGX_RECOVERY_ERR_ARGUMENT,
          "begin rejects a null recovery");
    check(ntasi_agx_recovery_begin_halt_resume(&r, 0) ==
              NTASI_AGX_RECOVERY_ERR_ARGUMENT,
          "begin rejects a zero poll budget");
    check(ntasi_agx_recovery_step(NULL, 0, 0, &action) ==
              NTASI_AGX_RECOVERY_ERR_ARGUMENT,
          "step rejects a null recovery");
    check(ntasi_agx_recovery_begin_halt_resume(&r, 4) ==
              NTASI_AGX_RECOVERY_OK, "begin a fresh recovery");
    check(ntasi_agx_recovery_step(&r, 0, 0, NULL) ==
              NTASI_AGX_RECOVERY_ERR_ARGUMENT,
          "step rejects a null action out-parameter");

    /* An authorized write must be acknowledged before stepping again. */
    check(ntasi_agx_recovery_step(&r, 0, 1, &action) ==
              NTASI_AGX_RECOVERY_OK &&
              action == NTASI_AGX_RECOVERY_ACTION_CLEAR_HALTED,
          "an already-halted firmware authorizes CLEAR_HALTED first");
    check(ntasi_agx_recovery_step(&r, 0, 1, &action) ==
              NTASI_AGX_RECOVERY_ERR_SEQUENCE,
          "stepping before acking an authorized write is a sequence error");
    check(ntasi_agx_recovery_ack(&r, NTASI_AGX_RECOVERY_ACTION_SET_RESUME,
                                  true) == NTASI_AGX_RECOVERY_ERR_SEQUENCE,
          "acking an action that was not authorized is a sequence error");
    check(ntasi_agx_recovery_ack(&r, NTASI_AGX_RECOVERY_ACTION_NONE, true) ==
              NTASI_AGX_RECOVERY_ERR_SEQUENCE,
          "acking ACTION_NONE is a sequence error");
    check(ntasi_agx_recovery_ack(&r,
                                  NTASI_AGX_RECOVERY_ACTION_CLEAR_HALTED,
                                  true) == NTASI_AGX_RECOVERY_OK,
          "the authorized write can be acked");
    /* SET_RESUME must come next, never CLEAR_HALTED again. */
    check(ntasi_agx_recovery_step(&r, 0, 0, &action) ==
              NTASI_AGX_RECOVERY_OK &&
              action == NTASI_AGX_RECOVERY_ACTION_SET_RESUME,
          "SET_RESUME follows CLEAR_HALTED and is never re-authorized");

    /* An unstarted recovery has no legal step. */
    {
        struct ntasi_agx_recovery fresh;

        memset(&fresh, 0, sizeof(fresh));
        check(ntasi_agx_recovery_step(&fresh, 0, 0, &action) ==
                  NTASI_AGX_RECOVERY_ERR_STATE,
              "stepping an unstarted recovery is a state error");
        check(!ntasi_agx_recovery_complete(&fresh),
              "an unstarted recovery is not complete");
        check(!ntasi_agx_recovery_succeeded(&fresh),
              "an unstarted recovery has not succeeded");
    }
    check(!ntasi_agx_recovery_complete(NULL) &&
              !ntasi_agx_recovery_succeeded(NULL),
          "null-safe predicates");
}

static void test_failed_poll_stall_fails_closed(void)
{
    struct ntasi_agx_recovery r;
    enum ntasi_agx_recovery_action action;

    check(ntasi_agx_recovery_begin_halt_resume(&r, 64) ==
              NTASI_AGX_RECOVERY_OK, "begin for the stall-failure case");
    check(ntasi_agx_recovery_step(&r, 0, 0, &action) ==
              NTASI_AGX_RECOVERY_OK &&
              action == NTASI_AGX_RECOVERY_ACTION_POLL_HALTED,
          "an unhalted firmware is polled");
    check(ntasi_agx_recovery_ack(&r, action, false) ==
              NTASI_AGX_RECOVERY_OK,
          "a stall that could not be performed can be reported");
    check(r.state == NTASI_AGX_RECOVERY_STATE_UNRECOVERABLE,
          "an unperformable stall fails closed instead of spinning");
    check(ntasi_agx_recovery_step(&r, 0, 1, &action) ==
              NTASI_AGX_RECOVERY_OK &&
              action == NTASI_AGX_RECOVERY_ACTION_NONE,
          "no write is authorized after the stall failure, even if halted");
}

int main(void)
{
    test_already_halted();
    test_halts_after_polling();
    test_never_halts_writes_nothing();
    test_budget_boundary();
    test_failed_clear_leaves_firmware_halted();
    test_failed_resume_is_terminal_not_retried();
    test_channel_recovery();
    test_channel_send_failure();
    test_sequence_and_argument_guards();
    test_failed_poll_stall_fails_closed();

    if (failures != 0) {
        fprintf(stderr, "agx-recovery: %d check(s) failed\n", failures);
        return EXIT_FAILURE;
    }
    printf("agx-recovery: halt/resume + RecoverChannel contract passed\n");
    return EXIT_SUCCESS;
}
