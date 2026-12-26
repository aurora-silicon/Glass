/* SPDX-License-Identifier: MIT */
/* The AOP's side of a SoC sleep; see AppleAopSleepCore.h for S1..S16. */

#include "AppleAopSleepCore.h"

#define AFK_OPC_START_ACK 0x86u
#define AFK_OPC_SLEEP_ACK 0x87u
#define AFK_MSG_START     0xa3u
#define AFK_MSG_SLEEP     0xa4u

static uint32_t afk_opcode(uint64_t msg)
{
    return (uint32_t)((msg >> 48) & 0xffffu);
}

uint64_t ntasi_aop_afk_msg_sleep(void)
{
    return (uint64_t)AFK_MSG_SLEEP << 48;
}

uint64_t ntasi_aop_mgmt_ap_power(uint32_t state)
{
    return ((uint64_t)NTASI_AOP_MGMT_TYPE_AP_PWR << 52) | (uint64_t)(state & 0xffffu);
}

bool ntasi_aop_afk_is_sleep_answer(uint64_t msg)
{
    uint32_t opc = afk_opcode(msg);

    return opc == AFK_OPC_START_ACK || opc == AFK_OPC_SLEEP_ACK;
}

bool ntasi_aop_mgmt_ap_power_answer(uint64_t msg, uint32_t *state)
{
    if (((msg >> 52) & 0xffu) != NTASI_AOP_MGMT_TYPE_AP_PWR)
        return false;
    *state = (uint32_t)(msg & 0xffffu);
    return true;
}

bool ntasi_aop_sleep_want(const struct ntasi_aop_sleep *s, const struct ntasi_aop_sleep_inputs *in)
{
    return in->enabled && in->gate_bound && in->epoch && in->booted && in->streams_idle &&
           in->amps_idle && !s->asleep && !s->lost;
}

bool ntasi_aop_sleep_broker_allowed(const struct ntasi_aop_sleep *s)
{
    return !s->asleep && !s->lost;
}

/* S5: an answer that carries another state is no answer. */
static bool ap_power(const struct ntasi_aop_sleep_ops *ops, void *ctx, uint32_t state)
{
    uint32_t taken = 0;

    return ops->ap_power(ctx, state, &taken) && taken == state;
}

/* S8: AP on first, then every endpoint that stopped, in order. */
static void undo(struct ntasi_aop_sleep *s, const struct ntasi_aop_sleep_ops *ops, void *ctx)
{
    uint32_t i;

    if (s->ap_idle) {
        s->ap_idle = false;
        if (!ap_power(ops, ctx, NTASI_AOP_AP_PWR_ON))
            s->wake_failures++;
    }
    for (i = 0; i < NTASI_AOP_SLEEP_EP_COUNT; i++) {
        if ((s->stopped & (1u << i)) == 0u)
            continue;
        if (!ops->sw(ctx, (uint8_t)(NTASI_AOP_SLEEP_EP_FIRST + i),
                     (uint64_t)AFK_MSG_START << 48))
            s->wake_failures++;
    }
    s->stopped = 0u;
    s->asleep = false;
}

enum ntasi_aop_sleep_result ntasi_aop_sleep_enter(struct ntasi_aop_sleep *s, uint32_t started,
                                                  const struct ntasi_aop_sleep_ops *ops,
                                                  void *ctx)
{
    uint32_t i;

    started &= (1u << NTASI_AOP_SLEEP_EP_COUNT) - 1u;
    if (s->asleep || s->lost || started == 0u)
        return NTASI_AOP_SLEEP_NOTHING; /* S6, S9, S15 */

    for (i = 0; i < NTASI_AOP_SLEEP_EP_COUNT; i++) {
        uint8_t ep = (uint8_t)(NTASI_AOP_SLEEP_EP_FIRST + i);

        if ((started & (1u << i)) == 0u)
            continue;
        if (!ops->sw(ctx, ep, ntasi_aop_afk_msg_sleep())) {
            /* S4 */
            s->stop_failures++;
            s->last_failed_ep = ep;
            undo(s, ops, ctx);
            return NTASI_AOP_SLEEP_EP_FAILED;
        }
        s->stopped |= 1u << i;
    }

    /* S5: set first, as an unanswered notice may still have been taken. */
    s->ap_idle = true;
    if (!ap_power(ops, ctx, NTASI_AOP_AP_PWR_IDLE)) {
        s->stop_failures++;
        s->last_failed_ep = 0u;
        undo(s, ops, ctx);
        return NTASI_AOP_SLEEP_AP_FAILED;
    }
    s->asleep = true;
    s->sleeps++;
    return NTASI_AOP_SLEEP_OK;
}

enum ntasi_aop_wake_result ntasi_aop_sleep_wake(struct ntasi_aop_sleep *s, bool run,
                                                const struct ntasi_aop_sleep_ops *ops, void *ctx)
{
    if (!s->asleep)
        return NTASI_AOP_WAKE_NONE; /* S15 */
    if (!run) {
        /* S9: nothing is sent to a firmware that lost its power. */
        s->lost = true;
        s->asleep = false;
        s->ap_idle = false;
        s->stopped = 0u;
        s->losses++;
        return NTASI_AOP_WAKE_LOST;
    }
    undo(s, ops, ctx);
    s->wakes++;
    return NTASI_AOP_WAKE_WARM;
}
