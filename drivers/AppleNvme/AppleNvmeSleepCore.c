/* SPDX-License-Identifier: MIT */
#include "AppleNvmeSleepCore.h"

#include <stddef.h>

#define SHST_DONE (NTASI_ANS_CSTS_SHST_DONE << NTASI_ANS_CSTS_SHST_SHIFT)
/* R11: endpoint 0x20, bit 0 of the map's last part (Linux sleep_epmap_last_mask). */
#define LAST_MAP_ANSWER UINT32_C(1)

static bool ops_valid(const struct ntasi_ans_sleep_ops *ops)
{
    return ops != NULL && ops->cpu_running != NULL &&
           ops->mailbox_empty != NULL && ops->service != NULL &&
           ops->receive_enable != NULL;
}

static uint32_t read_reg(struct ntasi_ans_controller *controller,
                         uint32_t offset)
{
    return controller->ops.read32(controller->opaque, offset);
}

static int park(struct ntasi_ans_sleep *sleep,
                struct ntasi_ans_controller *controller,
                struct ntasi_sart_runtime *sart,
                const struct ntasi_ans_sleep_ops *ops, void *opaque,
                uint32_t poll_limit)
{
    uint32_t cc;
    uint32_t csts;

    /* P1, P2: only a started controller, before anything is read or written. */
    if (!controller->enabled)
        return NTASI_ANS_SLEEP_ERR_NOT_ENABLED;
    csts = read_reg(controller, NTASI_ANS_REG_CSTS);
    if ((csts & NTASI_ANS_CSTS_CFS) != 0)
        return NTASI_ANS_SLEEP_ERR_FATAL; /* P3 */
    cc = read_reg(controller, NTASI_ANS_REG_CC);
    if ((cc & NTASI_ANS_CC_EN) == 0)
        return NTASI_ANS_SLEEP_ERR_NOT_ENABLED; /* P2 */
    if (!ops->cpu_running(opaque))
        return NTASI_ANS_SLEEP_ERR_NOT_RUNNING; /* P7 */
    /* R3, R6: the firmware's entries and the driver's grants for the firmware's buffers. */
    if (ntasi_sart_runtime_save(
            sart, (uint16_t)(sart->protected_entries | sart->used_entries),
            &sleep->sart) != NTASI_SART_RUNTIME_OK)
        return NTASI_ANS_SLEEP_ERR_ARGUMENT;

    /* P5: SHN = 3 with CC.EN and every other bit kept, as Linux's sleep_shn. */
    controller->ops.write32(controller->opaque, NTASI_ANS_REG_CC,
                            (cc & ~NTASI_ANS_CC_SHN_MASK) |
                                NTASI_ANS_CC_SHN_MASK);
    /* P4: the shutdown takes the I/O queues with it, whatever happens next. */
    controller->io_queues_created = false;

    for (sleep->polls = 0; sleep->polls < poll_limit;) {
        ops->service(opaque); /* P6 */
        csts = read_reg(controller, NTASI_ANS_REG_CSTS);
        sleep->polls++;
        if ((csts & NTASI_ANS_CSTS_CFS) != 0)
            return NTASI_ANS_SLEEP_ERR_FATAL; /* P3 */
        if ((csts & NTASI_ANS_CSTS_SHST_MASK) == SHST_DONE)
            break;
    }
    sleep->csts = csts;
    sleep->cc = read_reg(controller, NTASI_ANS_REG_CC);
    if ((csts & NTASI_ANS_CSTS_SHST_MASK) != SHST_DONE)
        return NTASI_ANS_SLEEP_ERR_TIMEOUT; /* P4 */

    /* P7, P8: the state Aura's last check reads. */
    ops->service(opaque);
    if (!ops->cpu_running(opaque))
        return NTASI_ANS_SLEEP_ERR_NOT_RUNNING;
    if (!ops->mailbox_empty(opaque))
        return NTASI_ANS_SLEEP_ERR_BUSY;
    return NTASI_ANS_SLEEP_OK;
}

int ntasi_ans_sleep_park(struct ntasi_ans_sleep *sleep,
                         struct ntasi_ans_controller *controller,
                         struct ntasi_sart_runtime *sart,
                         const struct ntasi_ans_sleep_ops *ops, void *opaque,
                         uint32_t poll_limit)
{
    int status;

    if (sleep == NULL || controller == NULL || sart == NULL ||
        !ops_valid(ops) || poll_limit == 0)
        return NTASI_ANS_SLEEP_ERR_ARGUMENT;
    if (sleep->parked)
        return NTASI_ANS_SLEEP_OK; /* P9 */
    sleep->polls = 0;
    status = park(sleep, controller, sart, ops, opaque, poll_limit);
    sleep->last_park = status;
    sleep->parked = status == NTASI_ANS_SLEEP_OK;
    return status;
}

int ntasi_ans_sleep_return(struct ntasi_ans_sleep *sleep,
                           struct ntasi_sart_runtime *sart,
                           const struct ntasi_ans_sleep_ops *ops, void *opaque,
                           enum ntasi_ans_sleep_path *path)
{
    if (path != NULL)
        *path = NTASI_ANS_SLEEP_PATH_NONE;
    if (sleep == NULL || sart == NULL || !ops_valid(ops) || path == NULL)
        return NTASI_ANS_SLEEP_ERR_ARGUMENT;
    if (!sleep->parked)
        return NTASI_ANS_SLEEP_ERR_NOT_PARKED; /* R1 */

    sleep->stop_due = false; /* R9 */
    sleep->replay = (struct ntasi_sart_replay){0};
    if (ops->cpu_running(opaque)) {
        /* R2: Aura never stopped ANS; the controller start resets it. */
        sleep->parked = false;
        sleep->last_path = NTASI_ANS_SLEEP_PATH_CONTROLLER;
        *path = NTASI_ANS_SLEEP_PATH_CONTROLLER;
        return NTASI_ANS_SLEEP_OK;
    }

    /* R3-R7, R17: SART back in while the firmware is halted. */
    if (ntasi_sart_runtime_replay(sart, &sleep->sart, &sleep->replay) !=
        NTASI_SART_RUNTIME_OK)
        return NTASI_ANS_SLEEP_ERR_ARGUMENT;
    ops->receive_enable(opaque); /* R16 */
    sleep->parked = false;
    sleep->last_path = NTASI_ANS_SLEEP_PATH_RTKIT;
    *path = NTASI_ANS_SLEEP_PATH_RTKIT;
    return NTASI_ANS_SLEEP_OK;
}

int ntasi_ans_sleep_restart(struct ntasi_ans_sleep *sleep,
                            struct ntasi_rtkit_runtime *rtkit,
                            uint64_t (*now_us)(void *opaque), void *now_opaque,
                            uint64_t deadline_us)
{
    bool booted;

    if (sleep == NULL || rtkit == NULL || now_us == NULL || deadline_us == 0)
        return NTASI_RTKIT_RUNTIME_ERR_ARGUMENT; /* R14 */

    rtkit->cpu_start_exclusive = false; /* the run bit is added to what CPU_CONTROL holds */
    rtkit->compat_flags |= NTASI_RTKIT_COMPAT_OSLOG_ECHO |
                           NTASI_RTKIT_COMPAT_OSLOG_SILENT |
                           NTASI_RTKIT_COMPAT_TOLERATE_SYSTEM; /* R13 */
    booted = rtkit->booted;
    sleep->restart_status = ntasi_rtkit_runtime_warm_restart_masked(
        rtkit, LAST_MAP_ANSWER, now_us, now_opaque, deadline_us);
    sleep->restart_step = rtkit->boot_step;
    if (!booted)
        rtkit->booted = false; /* R12 */
    return sleep->restart_status;
}

void ntasi_ans_sleep_forget(struct ntasi_ans_sleep *sleep)
{
    if (sleep == NULL)
        return;
    sleep->parked = false;
    sleep->stop_due = false; /* R9 */
}

bool ntasi_ans_sleep_needs_restart(const struct ntasi_ans_sleep *sleep,
                                   const struct ntasi_ans_controller *controller)
{
    return sleep != NULL && controller != NULL && !sleep->parked &&
           controller->enabled && !controller->io_queues_created;
}

void ntasi_ans_sleep_expect_stop(struct ntasi_ans_sleep *sleep, bool expected)
{
    if (sleep != NULL)
        sleep->stop_due = expected;
}

bool ntasi_ans_sleep_take_stop(struct ntasi_ans_sleep *sleep)
{
    bool due = sleep != NULL && sleep->stop_due;

    if (due)
        sleep->stop_due = false;
    return due;
}
