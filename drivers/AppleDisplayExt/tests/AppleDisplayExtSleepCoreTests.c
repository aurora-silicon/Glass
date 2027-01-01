/* SPDX-License-Identifier: MIT */
/* Host tests for AppleDisplayExtSleepCore: the external ports' side of a SoC sleep (D1..D12). */

#include <stdio.h>
#include <string.h>

#include "../AppleDisplayExtSleepCore.h"

static int failures;

#define check(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            failures++;                                                                  \
        }                                                                                \
    } while (0)

/* An idle port with the console off: the one case that holds. */
static struct ntasi_dext_sleep_inputs idle(void)
{
    struct ntasi_dext_sleep_inputs in;

    memset(&in, 0, sizeof(in));
    in.enabled = true;
    in.console_off = true;
    in.sink_known = true;
    in.fw = NTASI_DEXT_FW_READY;
    return in;
}

static void test_idle_holds(void)
{
    struct ntasi_dext_sleep s;
    struct ntasi_dext_sleep_inputs in = idle();

    memset(&s, 0, sizeof(s));
    check(ntasi_dext_sleep_veto(&s, &in) == NTASI_DEXT_VETO_NONE);
    check(s.last_veto == NTASI_DEXT_VETO_NONE);
}

/* D1, D2, D11, D12, D3: each reason alone keeps the hold back, and says which. */
static void test_vetoes(void)
{
    struct ntasi_dext_sleep s;
    struct ntasi_dext_sleep_inputs in;

    memset(&s, 0, sizeof(s));

    in = idle(); in.enabled = false;
    check(ntasi_dext_sleep_veto(&s, &in) == NTASI_DEXT_VETO_OFF);
    in = idle(); in.console_off = false;
    check(ntasi_dext_sleep_veto(&s, &in) == NTASI_DEXT_VETO_CONSOLE_ON);
    in = idle(); in.wake_asked = true;
    check(ntasi_dext_sleep_veto(&s, &in) == NTASI_DEXT_VETO_WAKE_ASKED);
    in = idle(); in.sink_known = false;
    check(ntasi_dext_sleep_veto(&s, &in) == NTASI_DEXT_VETO_SINK_UNKNOWN);
    /* D2: an unanswered query with a stale "nothing there" still vetoes. */
    in = idle(); in.sink_known = false; in.sink_present = false;
    check(ntasi_dext_sleep_veto(&s, &in) == NTASI_DEXT_VETO_SINK_UNKNOWN);
    in = idle(); in.sink_present = true;
    check(ntasi_dext_sleep_veto(&s, &in) == NTASI_DEXT_VETO_SINK);
    check(s.last_veto == NTASI_DEXT_VETO_SINK);
    in = idle(); in.link_asserted = true;
    check(ntasi_dext_sleep_veto(&s, &in) == NTASI_DEXT_VETO_LINK);
    in = idle(); in.audio_busy = true;
    check(ntasi_dext_sleep_veto(&s, &in) == NTASI_DEXT_VETO_AUDIO);
    in = idle(); in.fw = NTASI_DEXT_FW_BUSY;
    check(ntasi_dext_sleep_veto(&s, &in) == NTASI_DEXT_VETO_BUSY);
}

/* D1: a link to a dead firmware is still a link (an asserted link is never dropped silently). */
static void test_dead_with_sink_vetoes(void)
{
    struct ntasi_dext_sleep s;
    struct ntasi_dext_sleep_inputs in = idle();

    memset(&s, 0, sizeof(s));
    in.fw = NTASI_DEXT_FW_DEAD;
    in.sink_present = true;
    check(ntasi_dext_sleep_veto(&s, &in) == NTASI_DEXT_VETO_SINK);
}

/* D4, D7: dead and never-booted firmware hold. */
static void test_dead_and_none_hold(void)
{
    struct ntasi_dext_sleep s;
    struct ntasi_dext_sleep_inputs in = idle();

    memset(&s, 0, sizeof(s));
    in.fw = NTASI_DEXT_FW_DEAD;
    check(ntasi_dext_sleep_veto(&s, &in) == NTASI_DEXT_VETO_NONE);
    in.fw = NTASI_DEXT_FW_NONE;
    check(ntasi_dext_sleep_veto(&s, &in) == NTASI_DEXT_VETO_NONE);
}

/* D10: once held, no second hold. */
static void test_hold_twice(void)
{
    struct ntasi_dext_sleep s;
    struct ntasi_dext_sleep_inputs in = idle();

    memset(&s, 0, sizeof(s));
    check(ntasi_dext_sleep_hold(&s, NTASI_DEXT_FW_READY));
    check(s.held);
    check(s.holds == 1u);
    check(!ntasi_dext_sleep_hold(&s, NTASI_DEXT_FW_READY));
    check(s.holds == 1u);
    check(ntasi_dext_sleep_veto(&s, &in) == NTASI_DEXT_VETO_HELD);
}

/* D5: every positive reason releases; D2: an unanswered query alone does not. */
static void test_must_release(void)
{
    struct ntasi_dext_sleep s;
    struct ntasi_dext_sleep_inputs in;

    memset(&s, 0, sizeof(s));
    in = idle();
    check(!ntasi_dext_sleep_must_release(&s, &in)); /* not held */
    check(ntasi_dext_sleep_hold(&s, NTASI_DEXT_FW_READY));

    in = idle();
    check(!ntasi_dext_sleep_must_release(&s, &in));
    in = idle(); in.sink_known = false;
    check(!ntasi_dext_sleep_must_release(&s, &in));
    in = idle(); in.sink_known = false; in.sink_present = true; /* stale: not a reason */
    check(!ntasi_dext_sleep_must_release(&s, &in));
    in = idle(); in.console_off = false;
    check(ntasi_dext_sleep_must_release(&s, &in));
    in = idle(); in.sink_present = true;
    check(ntasi_dext_sleep_must_release(&s, &in));
    in = idle(); in.wake_asked = true;
    check(ntasi_dext_sleep_must_release(&s, &in));
    in = idle(); in.enabled = false;
    check(ntasi_dext_sleep_must_release(&s, &in));
}

/* D6: RUN decides; the gate's cold is only counted. */
static void test_release_ready(void)
{
    struct ntasi_dext_sleep s;

    memset(&s, 0, sizeof(s));
    check(ntasi_dext_sleep_hold(&s, NTASI_DEXT_FW_READY));
    check(ntasi_dext_sleep_needs_run(&s));
    check(ntasi_dext_sleep_release(&s, false, true) == NTASI_DEXT_WAKE_WARM);
    check(!s.held);
    check(s.warm == 1u && s.lost == 0u && s.cold == 0u);

    /* The SoC slept but the port kept power (Aura did not lower it): still warm. */
    check(ntasi_dext_sleep_hold(&s, NTASI_DEXT_FW_READY));
    check(ntasi_dext_sleep_release(&s, true, true) == NTASI_DEXT_WAKE_WARM);
    check(s.warm == 2u && s.cold == 1u);

    /* Power lost: lost, whatever the gate said. */
    check(ntasi_dext_sleep_hold(&s, NTASI_DEXT_FW_READY));
    check(ntasi_dext_sleep_release(&s, true, false) == NTASI_DEXT_WAKE_LOST);
    check(s.lost == 1u && s.cold == 2u);
    check(ntasi_dext_sleep_hold(&s, NTASI_DEXT_FW_READY));
    check(ntasi_dext_sleep_release(&s, false, false) == NTASI_DEXT_WAKE_LOST);
    check(s.lost == 2u);
}

/* D4, D7: dead stays dead, never-booted goes on fresh; neither needs (or trusts) RUN. */
static void test_release_dead_none(void)
{
    struct ntasi_dext_sleep s;

    memset(&s, 0, sizeof(s));
    check(ntasi_dext_sleep_hold(&s, NTASI_DEXT_FW_DEAD));
    check(!ntasi_dext_sleep_needs_run(&s));
    check(ntasi_dext_sleep_release(&s, true, true) == NTASI_DEXT_WAKE_DEAD);
    check(s.warm == 0u && s.lost == 0u);

    check(ntasi_dext_sleep_hold(&s, NTASI_DEXT_FW_NONE));
    check(!ntasi_dext_sleep_needs_run(&s));
    check(ntasi_dext_sleep_release(&s, true, false) == NTASI_DEXT_WAKE_FRESH);
    check(s.lost == 0u);
}

/* D10: release when not held does nothing and counts nothing. */
static void test_release_twice(void)
{
    struct ntasi_dext_sleep s;

    memset(&s, 0, sizeof(s));
    check(ntasi_dext_sleep_release(&s, true, false) == NTASI_DEXT_WAKE_NONE);
    check(s.lost == 0u && s.cold == 0u && s.warm == 0u);
    check(!ntasi_dext_sleep_needs_run(&s));
}

/* D3, D4, D7: the classification. */
static void test_fw_class(void)
{
    /* dead wins over everything */
    check(ntasi_dext_sleep_fw_class(true, true, true, true) == NTASI_DEXT_FW_DEAD);
    check(ntasi_dext_sleep_fw_class(true, false, false, false) == NTASI_DEXT_FW_DEAD);
    /* never tried, nothing up */
    check(ntasi_dext_sleep_fw_class(false, false, false, false) == NTASI_DEXT_FW_NONE);
    /* tried but not through (a boot round in flight would not be seen, but be careful) */
    check(ntasi_dext_sleep_fw_class(false, true, false, false) == NTASI_DEXT_FW_BUSY);
    /* RTKit up but no DPTX: starting */
    check(ntasi_dext_sleep_fw_class(false, true, true, false) == NTASI_DEXT_FW_BUSY);
    /* exactly DPTX ready */
    check(ntasi_dext_sleep_fw_class(false, true, true, true) == NTASI_DEXT_FW_READY);
    /* RTKit up without the boot flag cannot be NONE: something of ours runs */
    check(ntasi_dext_sleep_fw_class(false, false, true, false) == NTASI_DEXT_FW_BUSY);
    check(ntasi_dext_sleep_fw_class(false, false, true, true) == NTASI_DEXT_FW_READY);
}

/* D8: the slot must be known and the engine's own; only dcpext0/1 are roles. */
static void test_role(void)
{
    check(ntasi_dext_sleep_role(0u, true, 0u) == 0);
    check(ntasi_dext_sleep_role(1u, true, 1u) == 1);
    check(ntasi_dext_sleep_role(1u, true, 0u) == -1); /* one-dcpext SoC: port 1 shares slot 0 */
    check(ntasi_dext_sleep_role(0u, false, 0u) == -1);
    check(ntasi_dext_sleep_role(1u, false, 1u) == -1);
    check(ntasi_dext_sleep_role(2u, true, 2u) == -1); /* no dcpext2 role in the gate */
    check(ntasi_dext_sleep_role(0u, true, 1u) == -1);
}

/* A whole epoch: hold, the SoC sleeps with power cut, console on: lost; then the dead engine
 * holds again in the next epoch (D4) and its return is DEAD, not a second loss. */
static void test_epoch_sequence(void)
{
    struct ntasi_dext_sleep s;
    struct ntasi_dext_sleep_inputs in = idle();

    memset(&s, 0, sizeof(s));
    check(ntasi_dext_sleep_veto(&s, &in) == NTASI_DEXT_VETO_NONE);
    check(ntasi_dext_sleep_hold(&s, in.fw));
    in.console_off = false;
    check(ntasi_dext_sleep_must_release(&s, &in));
    check(ntasi_dext_sleep_release(&s, true, false) == NTASI_DEXT_WAKE_LOST);

    in = idle();
    in.fw = NTASI_DEXT_FW_DEAD; /* the wiring marks the engine dead after LOST */
    check(ntasi_dext_sleep_veto(&s, &in) == NTASI_DEXT_VETO_NONE);
    check(ntasi_dext_sleep_hold(&s, in.fw));
    check(ntasi_dext_sleep_release(&s, true, false) == NTASI_DEXT_WAKE_DEAD);
    check(s.lost == 1u && s.holds == 2u && s.cold == 2u);
}

static void test_port_has_dp_sink(void)
{
    const uint32_t app = 0x20505041u; /* 'APP ' */
    const uint32_t hdmi = NTASI_DEXT_MODE_FOURCC_HDMI;

    /* Empty port: no sink. */
    check(!ntasi_dext_port_has_dp_sink(1u, 0u, app, 0x00000000u));
    /* USB-C hub in DP Alt-Mode with no monitor attached (HPD_LEVEL bit 15 clear). */
    check(!ntasi_dext_port_has_dp_sink(1u, 1u, app, 0x80000533u));
    /* HPD_IRQ pulse alone (bit 14) without HPD_LEVEL (bit 15) is not an active sink. */
    check(!ntasi_dext_port_has_dp_sink(1u, 1u, app, 0x80004533u));
    /* USB-C DP sink with HPD_LEVEL bit 15 asserted (with or without HPD_IRQ bit 14). */
    check(ntasi_dext_port_has_dp_sink(1u, 1u, app, 0x80008533u));
    check(ntasi_dext_port_has_dp_sink(1u, 1u, app, 0x8000c533u));
    /* Absent port never reports a sink; proxy-shared port (present==2) reports a
     * DP Alt-Mode sink when DpConn and HPD_LEVEL are asserted. */
    check(!ntasi_dext_port_has_dp_sink(0u, 1u, app, 0x80008533u));
    check(!ntasi_dext_port_has_dp_sink(2u, 0u, app, 0x00000000u));
    check(!ntasi_dext_port_has_dp_sink(2u, 1u, app, 0x80000533u));
    check(ntasi_dext_port_has_dp_sink(2u, 1u, app, 0x80008533u));
    /* Built-in HDMI (dp2hdmi) gates DpConn on its own GPIO HPD and leaves AceDataStatus 0. */
    check(ntasi_dext_port_has_dp_sink(1u, 1u, hdmi, 0x00000000u));
    check(!ntasi_dext_port_has_dp_sink(1u, 0u, hdmi, 0x00000000u));
}

static void test_unplug_debounce(void)
{
    const uint32_t app = 0x20505041u; /* 'APP ' */
    const uint32_t hdmi = NTASI_DEXT_MODE_FOURCC_HDMI;
    struct ntasi_dext_unplug u;

    /* Same PollTicks three times with HPD_LEVEL=0: only counts once, no teardown. */
    ntasi_dext_unplug_reset(&u);
    check(!ntasi_dext_unplug_should_teardown(&u, 10u, 1u, 1u, app, 0x80000533u));
    check(!ntasi_dext_unplug_should_teardown(&u, 10u, 1u, 1u, app, 0x80000533u));
    check(!ntasi_dext_unplug_should_teardown(&u, 10u, 1u, 1u, app, 0x80000533u));
    check(u.misses == 1u);

    /* Three distinct PollTicks with HPD_LEVEL=0: tears down on the third and resets. */
    check(!ntasi_dext_unplug_should_teardown(&u, 11u, 1u, 1u, app, 0x80000533u));
    check(u.misses == 2u);
    check(ntasi_dext_unplug_should_teardown(&u, 12u, 1u, 1u, app, 0x80000533u));
    check(u.misses == 0u && !u.has_tick);

    /* HPD_LEVEL high in between resets the miss counter. */
    check(!ntasi_dext_unplug_should_teardown(&u, 20u, 1u, 1u, app, 0x80000533u));
    check(!ntasi_dext_unplug_should_teardown(&u, 21u, 1u, 1u, app, 0x80000533u));
    check(u.misses == 2u);
    check(!ntasi_dext_unplug_should_teardown(&u, 22u, 1u, 1u, app, 0x80008533u));
    check(u.misses == 0u && !u.has_tick);
    check(!ntasi_dext_unplug_should_teardown(&u, 23u, 1u, 1u, app, 0x80000533u));
    check(u.misses == 1u);

    /* DpConn==0 or Present==0 tears down immediately on the very first poll;
     * proxy-shared port (Present==2) with live HPD stays up. */
    ntasi_dext_unplug_reset(&u);
    check(ntasi_dext_unplug_should_teardown(&u, 30u, 1u, 0u, app, 0x80000033u));
    check(ntasi_dext_unplug_should_teardown(&u, 30u, 0u, 1u, app, 0x80008533u));
    check(ntasi_dext_unplug_should_teardown(&u, 30u, 2u, 0u, app, 0x80000033u));
    check(!ntasi_dext_unplug_should_teardown(&u, 30u, 2u, 1u, app, 0x80008533u));
    check(ntasi_dext_unplug_should_teardown(&u, 30u, 1u, 0u, hdmi, 0x00000000u));
    check(!ntasi_dext_unplug_should_teardown(&u, 30u, 1u, 1u, hdmi, 0x00000000u));
}

int main(void)
{
    test_idle_holds();
    test_vetoes();
    test_dead_with_sink_vetoes();
    test_dead_and_none_hold();
    test_hold_twice();
    test_must_release();
    test_release_ready();
    test_release_dead_none();
    test_release_twice();
    test_fw_class();
    test_role();
    test_epoch_sequence();
    test_port_has_dp_sink();
    test_unplug_debounce();
    if (failures != 0) {
        printf("apple-display-ext-sleep: %d failure(s)\n", failures);
        return 1;
    }
    printf("apple-display-ext-sleep: all tests passed\n");
    return 0;
}
