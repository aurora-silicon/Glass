/* SPDX-License-Identifier: MIT */
/* Host tests for AppleAopSleepCore: the AOP's side of a SoC sleep (S1..S16). */

#include <stdio.h>
#include <string.h>

#include "../AppleAopSleepCore.h"

static int failures;

#define check(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            failures++;                                                                  \
        }                                                                                \
    } while (0)

#define MSG_SLEEP 0xa4ull
#define MSG_START 0xa3ull
#define AP        0xffu /* the log's mark for an AP power notice */

/* A firmware: which endpoints answer, what the AP notice answers, and what was sent. */
struct fake {
    uint32_t mute_sleep; /* bit (ep - 0x20): no answer to SLEEP */
    uint32_t mute_start; /* bit (ep - 0x20): no answer to START */
    bool     ap_mute;    /* no answer to any AP notice */
    bool     ap_wrong;   /* answers the idle notice with ON */
    unsigned n;
    uint8_t  ep[64];
    uint64_t msg[64];
};

static void record(struct fake *f, uint8_t ep, uint64_t msg)
{
    if (f->n < 64u) {
        f->ep[f->n] = ep;
        f->msg[f->n] = msg;
    }
    f->n++;
}

static bool fake_sw(void *ctx, uint8_t ep, uint64_t msg)
{
    struct fake *f = ctx;
    uint32_t bit = 1u << (ep - NTASI_AOP_SLEEP_EP_FIRST);

    record(f, ep, msg);
    if ((msg >> 48) == MSG_SLEEP)
        return (f->mute_sleep & bit) == 0;
    if ((msg >> 48) == MSG_START)
        return (f->mute_start & bit) == 0;
    return false;
}

static bool fake_ap(void *ctx, uint32_t state, uint32_t *taken)
{
    struct fake *f = ctx;

    record(f, AP, state);
    if (f->ap_mute)
        return false;
    *taken = (f->ap_wrong && state == NTASI_AOP_AP_PWR_IDLE) ? NTASI_AOP_AP_PWR_ON : state;
    return true;
}

static const struct ntasi_aop_sleep_ops ops = { fake_sw, fake_ap };

#define EP(n) (1u << ((n) - 0x20u))

static bool sent(const struct fake *f, unsigned i, uint8_t ep, uint64_t msg)
{
    return i < f->n && f->ep[i] == ep && f->msg[i] == msg;
}

static uint64_t sleep_msg(void) { return MSG_SLEEP << 48; }
static uint64_t start_msg(void) { return MSG_START << 48; }

static const struct ntasi_aop_sleep_inputs all_in = { true, true, true, true, true, true };

/* S1, S6, S9, S14, S15 */
static void test_want(void)
{
    struct ntasi_aop_sleep s;
    struct ntasi_aop_sleep_inputs in;
    unsigned field;

    memset(&s, 0, sizeof(s));
    check(ntasi_aop_sleep_want(&s, &all_in));
    for (field = 0; field < 6u; field++) {
        in = all_in;
        switch (field) {
        case 0: in.enabled = false; break;
        case 1: in.gate_bound = false; break;
        case 2: in.epoch = false; break;
        case 3: in.booted = false; break;
        case 4: in.streams_idle = false; break;
        default: in.amps_idle = false; break;
        }
        check(!ntasi_aop_sleep_want(&s, &in));
    }
    s.asleep = true;
    check(!ntasi_aop_sleep_want(&s, &all_in)); /* S15 */
    s.asleep = false;
    s.lost = true;
    check(!ntasi_aop_sleep_want(&s, &all_in)); /* S9 */
}

/* The stop and the warm wake, in Linux's order. S8. */
static void test_round_trip(void)
{
    struct ntasi_aop_sleep s;
    struct fake f;
    uint32_t started = EP(0x20) | EP(0x22) | EP(0x2c);

    memset(&s, 0, sizeof(s));
    memset(&f, 0, sizeof(f));
    check(ntasi_aop_sleep_enter(&s, started, &ops, &f) == NTASI_AOP_SLEEP_OK);
    check(f.n == 4u);
    check(sent(&f, 0, 0x20, sleep_msg()));
    check(sent(&f, 1, 0x22, sleep_msg()));
    check(sent(&f, 2, 0x2c, sleep_msg()));
    check(sent(&f, 3, AP, NTASI_AOP_AP_PWR_IDLE));
    check(s.asleep && s.ap_idle && s.stopped == started);
    check(s.sleeps == 1u && s.stop_failures == 0u);
    check(!ntasi_aop_sleep_broker_allowed(&s)); /* S10 */

    /* S15 */
    f.n = 0;
    check(ntasi_aop_sleep_enter(&s, started, &ops, &f) == NTASI_AOP_SLEEP_NOTHING);
    check(f.n == 0u && s.sleeps == 1u);

    check(ntasi_aop_sleep_wake(&s, true, &ops, &f) == NTASI_AOP_WAKE_WARM);
    check(f.n == 4u);
    check(sent(&f, 0, AP, NTASI_AOP_AP_PWR_ON));
    check(sent(&f, 1, 0x20, start_msg()));
    check(sent(&f, 2, 0x22, start_msg()));
    check(sent(&f, 3, 0x2c, start_msg()));
    check(!s.asleep && !s.ap_idle && s.stopped == 0u && !s.lost);
    check(s.wakes == 1u && s.wake_failures == 0u);
    check(ntasi_aop_sleep_broker_allowed(&s));

    /* S15 */
    f.n = 0;
    check(ntasi_aop_sleep_wake(&s, true, &ops, &f) == NTASI_AOP_WAKE_NONE);
    check(f.n == 0u && s.wakes == 1u);

    /* Every endpoint of the mask, the last one included. */
    memset(&s, 0, sizeof(s));
    memset(&f, 0, sizeof(f));
    check(ntasi_aop_sleep_enter(&s, 0x1ffffu, &ops, &f) == NTASI_AOP_SLEEP_OK);
    check(f.n == 18u && sent(&f, 16, 0x30, sleep_msg()) && sent(&f, 17, AP, NTASI_AOP_AP_PWR_IDLE));
    /* Bits past the last AFK endpoint are not endpoints. */
    memset(&s, 0, sizeof(s));
    memset(&f, 0, sizeof(f));
    check(ntasi_aop_sleep_enter(&s, 0x20000u, &ops, &f) == NTASI_AOP_SLEEP_NOTHING);
    check(f.n == 0u && !s.asleep);
}

/* S6 */
static void test_nothing_started(void)
{
    struct ntasi_aop_sleep s;
    struct fake f;

    memset(&s, 0, sizeof(s));
    memset(&f, 0, sizeof(f));
    check(ntasi_aop_sleep_enter(&s, 0u, &ops, &f) == NTASI_AOP_SLEEP_NOTHING);
    check(f.n == 0u && !s.asleep && !s.ap_idle && s.sleeps == 0u);
}

/* S4: a partial stop is undone, and no AP notice goes out. */
static void test_partial_stop(void)
{
    struct ntasi_aop_sleep s;
    struct fake f;

    memset(&s, 0, sizeof(s));
    memset(&f, 0, sizeof(f));
    f.mute_sleep = EP(0x22);
    check(ntasi_aop_sleep_enter(&s, EP(0x20) | EP(0x22) | EP(0x2c), &ops, &f) ==
          NTASI_AOP_SLEEP_EP_FAILED);
    check(f.n == 3u);
    check(sent(&f, 0, 0x20, sleep_msg()));
    check(sent(&f, 1, 0x22, sleep_msg()));
    check(sent(&f, 2, 0x20, start_msg()));
    check(!s.asleep && !s.ap_idle && s.stopped == 0u);
    check(s.stop_failures == 1u && s.last_failed_ep == 0x22u && s.sleeps == 0u);

    /* The first endpoint silent (S7): nothing to undo. */
    memset(&s, 0, sizeof(s));
    memset(&f, 0, sizeof(f));
    f.mute_sleep = EP(0x20);
    check(ntasi_aop_sleep_enter(&s, EP(0x20) | EP(0x22), &ops, &f) ==
          NTASI_AOP_SLEEP_EP_FAILED);
    check(f.n == 1u && !s.asleep && s.last_failed_ep == 0x20u);
}

/* S5: the idle notice unanswered or answered wrong; the undo sends AP on, then the starts. */
static void test_ap_notice(void)
{
    struct ntasi_aop_sleep s;
    struct fake f;
    unsigned pass;

    for (pass = 0; pass < 2u; pass++) {
        memset(&s, 0, sizeof(s));
        memset(&f, 0, sizeof(f));
        if (pass == 0u)
            f.ap_mute = true;
        else
            f.ap_wrong = true;
        s.last_failed_ep = 0x2fu; /* a stale earlier failure must not survive */
        check(ntasi_aop_sleep_enter(&s, EP(0x20) | EP(0x21), &ops, &f) ==
              NTASI_AOP_SLEEP_AP_FAILED);
        check(f.n == 6u);
        check(sent(&f, 2, AP, NTASI_AOP_AP_PWR_IDLE));
        check(sent(&f, 3, AP, NTASI_AOP_AP_PWR_ON));
        check(sent(&f, 4, 0x20, start_msg()));
        check(sent(&f, 5, 0x21, start_msg()));
        check(!s.asleep && !s.ap_idle && s.stopped == 0u);
        check(s.stop_failures == 1u && s.last_failed_ep == 0u && s.sleeps == 0u);
    }
}

/* S8: one endpoint that does not restart, and an AP-on notice unanswered, are counted only. */
static void test_wake_failures(void)
{
    struct ntasi_aop_sleep s;
    struct fake f;

    memset(&s, 0, sizeof(s));
    memset(&f, 0, sizeof(f));
    check(ntasi_aop_sleep_enter(&s, EP(0x20) | EP(0x21) | EP(0x23), &ops, &f) ==
          NTASI_AOP_SLEEP_OK);
    f.n = 0;
    f.mute_start = EP(0x21);
    f.ap_mute = true;
    check(ntasi_aop_sleep_wake(&s, true, &ops, &f) == NTASI_AOP_WAKE_WARM);
    check(f.n == 4u);
    check(sent(&f, 0, AP, NTASI_AOP_AP_PWR_ON));
    check(sent(&f, 1, 0x20, start_msg()));
    check(sent(&f, 2, 0x21, start_msg()));
    check(sent(&f, 3, 0x23, start_msg()));
    check(s.wake_failures == 2u && s.wakes == 1u && !s.asleep && !s.lost);
}

/* S9, S16: run bit clear on the way back. */
static void test_lost(void)
{
    struct ntasi_aop_sleep s;
    struct fake f;

    memset(&s, 0, sizeof(s));
    memset(&f, 0, sizeof(f));
    check(ntasi_aop_sleep_enter(&s, EP(0x20), &ops, &f) == NTASI_AOP_SLEEP_OK);
    f.n = 0;
    check(ntasi_aop_sleep_wake(&s, false, &ops, &f) == NTASI_AOP_WAKE_LOST);
    check(f.n == 0u);
    check(s.lost && !s.asleep && !s.ap_idle && s.stopped == 0u);
    check(s.losses == 1u && s.wakes == 0u);
    check(!ntasi_aop_sleep_broker_allowed(&s));
    check(!ntasi_aop_sleep_want(&s, &all_in));
    check(ntasi_aop_sleep_enter(&s, EP(0x20), &ops, &f) == NTASI_AOP_SLEEP_NOTHING);
    check(f.n == 0u);
    check(ntasi_aop_sleep_wake(&s, true, &ops, &f) == NTASI_AOP_WAKE_NONE);
    check(f.n == 0u && s.losses == 1u);

    /* Awake, a clear run bit is not looked at: nothing was asked of the AOP. */
    memset(&s, 0, sizeof(s));
    check(ntasi_aop_sleep_wake(&s, false, &ops, &f) == NTASI_AOP_WAKE_NONE);
    check(!s.lost);
}

/* The wire format. S13. */
static void test_messages(void)
{
    uint32_t state = 0;

    check(ntasi_aop_afk_msg_sleep() == 0xa4ull << 48);
    check(ntasi_aop_mgmt_ap_power(NTASI_AOP_AP_PWR_IDLE) == ((0xbull << 52) | 0x201u));
    check(ntasi_aop_mgmt_ap_power(NTASI_AOP_AP_PWR_ON) == ((0xbull << 52) | 0x20u));

    check(ntasi_aop_afk_is_sleep_answer(0x86ull << 48));
    check(ntasi_aop_afk_is_sleep_answer(0x87ull << 48));
    check(ntasi_aop_afk_is_sleep_answer((0x87ull << 48) | 0x1234u));
    check(!ntasi_aop_afk_is_sleep_answer(0x85ull << 48));
    check(!ntasi_aop_afk_is_sleep_answer(0x88ull << 48));
    check(!ntasi_aop_afk_is_sleep_answer(0x187ull << 48));

    check(ntasi_aop_mgmt_ap_power_answer((0xbull << 52) | 0x201u, &state) && state == 0x201u);
    check(ntasi_aop_mgmt_ap_power_answer((0xbull << 52) | 0x20u, &state) && state == 0x20u);
    state = 7u;
    check(!ntasi_aop_mgmt_ap_power_answer((0x7ull << 52) | 0x20u, &state) && state == 7u);
    check(!ntasi_aop_mgmt_ap_power_answer((0x1bull << 52) | 0x20u, &state));
}

int main(void)
{
    test_want();
    test_round_trip();
    test_nothing_started();
    test_partial_stop();
    test_ap_notice();
    test_wake_failures();
    test_lost();
    test_messages();
    if (failures != 0) {
        printf("apple-aop-sleep-core: %d failure(s)\n", failures);
        return 1;
    }
    printf("apple-aop-sleep-core: ok\n");
    return 0;
}
