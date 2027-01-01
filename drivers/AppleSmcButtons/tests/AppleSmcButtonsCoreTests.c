/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#include "../AppleSmcButtonsCore.h"

#include <stdio.h>
#include <stdlib.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-smc-buttons: FAIL: %s\n", what);
        exit(1);
    }
}

/* Build a button event word the way macsmc-input.c reads it back. */
static uint32_t btn_event(uint8_t button, uint8_t state)
{
    return ((uint32_t)NTASI_SMCBTN_EV_BTN << 16) |
           ((uint32_t)button << 8) | state;
}
static uint32_t lid_event(uint8_t lid_state)
{
    return ((uint32_t)NTASI_SMCBTN_EV_LID << 16) | ((uint32_t)lid_state << 8);
}

static void test_constants(void)
{
    /* macsmc-input.c, byte for byte. */
    check(NTASI_SMCBTN_EV_BTN == 0x7201u, "SMC_EV_BTN");
    check(NTASI_SMCBTN_EV_LID == 0x7203u, "SMC_EV_LID");
    check(NTASI_SMCBTN_BTN_POWER == 0x01u, "BTN_POWER");
    check(NTASI_SMCBTN_BTN_TOUCHID == 0x06u, "BTN_TOUCHID");
    check(NTASI_SMCBTN_BTN_POWER_HELD_SHORT == 0xfeu, "BTN_POWER_HELD_SHORT");
    check(NTASI_SMCBTN_BTN_POWER_HELD_LONG == 0x00u, "BTN_POWER_HELD_LONG");
}

static void test_field_extract(void)
{
    uint32_t e = btn_event(NTASI_SMCBTN_BTN_TOUCHID, 1);

    check(ntasi_smcbtn_event_type(e) == 0x7201u, "type extract");
    check(ntasi_smcbtn_event_button(e) == 0x06u, "button extract");
    check(ntasi_smcbtn_event_state(e) == 0x01u, "state extract");
    /* lid packs its state in bits 15:8, not 7:0. */
    check(ntasi_smcbtn_event_lid_state(lid_event(1)) == 1u, "lid closed state");
    check(ntasi_smcbtn_event_lid_state(lid_event(0)) == 0u, "lid open state");
}

static void test_classify_power(void)
{
    /* J414s power button IS the Touch ID key (0x06). */
    check(ntasi_smcbtn_classify_event(btn_event(NTASI_SMCBTN_BTN_TOUCHID, 1)) ==
              NTASI_SMCBTN_ACTION_POWER_DOWN,
          "touchid down -> POWER_DOWN");
    check(ntasi_smcbtn_classify_event(btn_event(NTASI_SMCBTN_BTN_TOUCHID, 0)) ==
              NTASI_SMCBTN_ACTION_POWER_UP,
          "touchid up -> POWER_UP");
    /* Chassis power button (0x01) treated identically. */
    check(ntasi_smcbtn_classify_event(btn_event(NTASI_SMCBTN_BTN_POWER, 1)) ==
              NTASI_SMCBTN_ACTION_POWER_DOWN,
          "chassis power down -> POWER_DOWN");
    /* Only POWER_DOWN is the OS-actionable press. */
    check(ntasi_smcbtn_event_is_power_press(btn_event(NTASI_SMCBTN_BTN_TOUCHID, 1)),
          "touchid down is a press");
    check(!ntasi_smcbtn_event_is_power_press(btn_event(NTASI_SMCBTN_BTN_TOUCHID, 0)),
          "touchid up is not a press");
}

static void test_classify_hold(void)
{
    /* Long hold asserts -> shutdown-imminent; deassert -> nothing. */
    check(ntasi_smcbtn_classify_event(
              btn_event(NTASI_SMCBTN_BTN_POWER_HELD_LONG, 1)) ==
              NTASI_SMCBTN_ACTION_POWER_HELD_LONG,
          "held-long assert -> HELD_LONG");
    check(ntasi_smcbtn_classify_event(
              btn_event(NTASI_SMCBTN_BTN_POWER_HELD_LONG, 0)) ==
              NTASI_SMCBTN_ACTION_NONE,
          "held-long deassert -> NONE");
    /* Brief hold is ignored the way macOS/Asahi ignore it. */
    check(ntasi_smcbtn_classify_event(
              btn_event(NTASI_SMCBTN_BTN_POWER_HELD_SHORT, 1)) ==
              NTASI_SMCBTN_ACTION_NONE,
          "held-short -> NONE");
    check(!ntasi_smcbtn_event_is_power_press(
              btn_event(NTASI_SMCBTN_BTN_POWER_HELD_SHORT, 1)),
          "held-short is not a press");
}

static void test_classify_lid_and_foreign(void)
{
    /* macsmc-input.c: SW_LID = the byte, non-zero == closed. */
    check(ntasi_smcbtn_classify_event(lid_event(1)) ==
              NTASI_SMCBTN_ACTION_LID_CLOSE,
          "lid close");
    check(ntasi_smcbtn_classify_event(lid_event(0)) ==
              NTASI_SMCBTN_ACTION_LID_OPEN,
          "lid open");
    /* An unmodelled button subcode inside a real button event. */
    check(ntasi_smcbtn_classify_event(btn_event(0x42u, 1)) ==
              NTASI_SMCBTN_ACTION_UNKNOWN,
          "unknown button subcode -> UNKNOWN");
    /* A foreign event class (e.g. battery) is not ours. */
    check(ntasi_smcbtn_classify_event(0x71000000u) ==
              NTASI_SMCBTN_ACTION_NONE,
          "foreign event class -> NONE");
}

static void test_bhld_and_edges(void)
{
    struct ntasi_smcbtn_edge e;

    check(ntasi_smcbtn_bhld_is_down(0x00000001u), "bHLD bit0 set == down");
    check(!ntasi_smcbtn_bhld_is_down(0x00000000u), "bHLD clear == up");
    /* Only bit 0 matters; other bits are held-state flags we ignore. */
    check(ntasi_smcbtn_bhld_is_down(0x000000FFu), "bHLD other bits still down");
    check(!ntasi_smcbtn_bhld_is_down(0x000000FEu), "bHLD bit0 clear == up");

    ntasi_smcbtn_edge_init(&e);
    /* First sample only seeds the baseline: a machine booting with the button
     * held must NOT synthesise a press. */
    check(ntasi_smcbtn_edge_update(&e, true) == NTASI_SMCBTN_ACTION_NONE,
          "first sample seeds baseline");
    check(ntasi_smcbtn_edge_update(&e, true) == NTASI_SMCBTN_ACTION_NONE,
          "held steady -> NONE");
    check(ntasi_smcbtn_edge_update(&e, false) == NTASI_SMCBTN_ACTION_POWER_UP,
          "release edge");
    check(ntasi_smcbtn_edge_update(&e, false) == NTASI_SMCBTN_ACTION_NONE,
          "still up -> NONE");
    check(ntasi_smcbtn_edge_update(&e, true) == NTASI_SMCBTN_ACTION_POWER_DOWN,
          "press edge");
}

static void test_lid_switch(void)
{
    struct ntasi_smcbtn_lid l;
    const uint32_t lid = NTASI_SMCBTN_SYS_BUTTON_LID;
    const uint32_t open = NTASI_SMCBTN_SYS_BUTTON_LID_OPEN;
    const uint32_t shut = NTASI_SMCBTN_SYS_BUTTON_LID_CLOSED;
    const uint32_t first = NTASI_SMCBTN_SYS_BUTTON_LID_INITIAL;
    const uint32_t changed = NTASI_SMCBTN_SYS_BUTTON_LID_CHANGED;

    /* Boot with the lid shut: nothing is reported, the query says open. */
    ntasi_smcbtn_lid_init(&l);
    check(ntasi_smcbtn_lid_reported_open(&l), "unreported lid reads open");
    check(ntasi_smcbtn_lid_update(&l, true) == 0u, "closed at boot: held");
    check(ntasi_smcbtn_lid_update(&l, true) == 0u, "closed at boot: still held");
    check(ntasi_smcbtn_lid_update(&l, true) == 0u, "closed at boot: never armed");
    check(ntasi_smcbtn_lid_reported_open(&l), "closed at boot: query open");
    /* First open arms it and is the initial report. */
    check(ntasi_smcbtn_lid_update(&l, false) == (lid | open | first), "initial open");
    check(ntasi_smcbtn_lid_update(&l, false) == 0u, "open steady");
    /* One closed read is a glitch, two are a close. */
    check(ntasi_smcbtn_lid_update(&l, true) == 0u, "single closed read held");
    check(ntasi_smcbtn_lid_update(&l, false) == 0u, "glitch cleared");
    check(ntasi_smcbtn_lid_update(&l, true) == 0u, "first closed read");
    check(ntasi_smcbtn_lid_update(&l, true) == (lid | shut | changed), "close reported");
    check(!ntasi_smcbtn_lid_reported_open(&l), "query closed");
    check(ntasi_smcbtn_lid_update(&l, true) == 0u, "closed steady");
    check(ntasi_smcbtn_lid_update(&l, false) == (lid | open | changed), "reopen reported");
    check(ntasi_smcbtn_lid_reported_open(&l), "query open again");
    /* poclass.h values. */
    check(lid == 0x4u && open == 0x10000u && shut == 0x20000u &&
              first == 0x40000u && changed == 0x80000u,
          "poclass SYS_BUTTON values");
}

static void test_wake_press(void)
{
    struct ntasi_smcbtn_wake w = { false };

    /* 2: the rest of the press that woke the Mac, then the user's next one. */
    check(ntasi_smcbtn_wake_filter(&w, true), "a press without a wake passes");
    ntasi_smcbtn_wake_arm(&w);
    check(!ntasi_smcbtn_wake_filter(&w, true), "the waking press is swallowed");
    check(!ntasi_smcbtn_wake_filter(&w, true), "as long as it is held");
    check(!ntasi_smcbtn_wake_filter(&w, false), "its release is up");
    check(ntasi_smcbtn_wake_filter(&w, true), "the next press passes");
    /* 4: up already at the first read. */
    ntasi_smcbtn_wake_arm(&w);
    check(!ntasi_smcbtn_wake_filter(&w, false), "up already");
    check(ntasi_smcbtn_wake_filter(&w, true), "nothing left to swallow");
    /* 5: armed twice before the first read is still one press. */
    ntasi_smcbtn_wake_arm(&w);
    ntasi_smcbtn_wake_arm(&w);
    check(!ntasi_smcbtn_wake_filter(&w, true), "armed twice: swallowed");
    check(!ntasi_smcbtn_wake_filter(&w, false), "armed twice: released");
    check(ntasi_smcbtn_wake_filter(&w, true), "armed twice: one press only");
}

static void test_key_probe_and_settle(void)
{
    enum ntasi_smcbtn_key_probe lid = NTASI_SMCBTN_KEY_UNKNOWN;
    enum ntasi_smcbtn_key_probe pwr = NTASI_SMCBTN_KEY_UNKNOWN;

    /* Transient error on first MSLD probe must NOT poison lid to ABSENT. */
    ntasi_smcbtn_key_probe_update(&lid, NTASI_SMCBTN_PROBE_TRANSIENT_ERR);
    check(lid == NTASI_SMCBTN_KEY_UNKNOWN,
          "transient error leaves MSLD state UNKNOWN");
    check(!ntasi_smcbtn_lid_settled(lid, false),
          "transient MSLD error keeps lid unsettled");

    /* Invalid width must NOT silently claim desktop/absent lid. */
    ntasi_smcbtn_key_probe_update(&lid, NTASI_SMCBTN_PROBE_BAD_WIDTH);
    check(lid == NTASI_SMCBTN_KEY_UNKNOWN,
          "bad width leaves MSLD state UNKNOWN");
    check(!ntasi_smcbtn_lid_settled(lid, false),
          "bad MSLD width keeps lid unsettled");

    /* Recovery on retry: MSLD probe succeeds -> PRESENT. */
    ntasi_smcbtn_key_probe_update(&lid, NTASI_SMCBTN_PROBE_OK);
    check(lid == NTASI_SMCBTN_KEY_PRESENT, "MSLD recovered to PRESENT");
    check(ntasi_smcbtn_lid_settled(lid, true),
          "present MSLD with successful read is settled");
    check(!ntasi_smcbtn_lid_settled(lid, false),
          "present MSLD with failed read is unsettled");

    /* Already-present key must NOT be downgraded to ABSENT on later error. */
    ntasi_smcbtn_key_probe_update(&lid, NTASI_SMCBTN_PROBE_TRANSIENT_ERR);
    check(lid == NTASI_SMCBTN_KEY_PRESENT,
          "present MSLD survives transient error");
    ntasi_smcbtn_key_probe_update(&lid, NTASI_SMCBTN_PROBE_NOT_FOUND);
    check(lid == NTASI_SMCBTN_KEY_PRESENT,
          "already-present MSLD is not downgraded by spurious not-found");

    /* Desktop/iMac: genuine key-not-found marks MSLD ABSENT and settled. */
    lid = NTASI_SMCBTN_KEY_UNKNOWN;
    ntasi_smcbtn_key_probe_update(&lid, NTASI_SMCBTN_PROBE_NOT_FOUND);
    check(lid == NTASI_SMCBTN_KEY_ABSENT,
          "genuine NOT_FOUND marks MSLD ABSENT");
    check(ntasi_smcbtn_lid_settled(lid, false),
          "absent MSLD is settled so standby SoC sleep is not blocked");
    check(ntasi_smcbtn_poll_settled(ntasi_smcbtn_lid_settled(lid, false),
                                    false, false, false, false),
          "desktop with absent MSLD settles when idle");
    /* Active press / wake swallow / chord still prevents settling on desktop. */
    check(!ntasi_smcbtn_poll_settled(true, true, false, false, false),
          "press active blocks settle even with absent MSLD");
    check(!ntasi_smcbtn_poll_settled(true, false, true, false, false),
          "wake swallow blocks settle even with absent MSLD");
    check(!ntasi_smcbtn_poll_settled(true, false, false, true, false),
          "release pending blocks settle even with absent MSLD");
    check(!ntasi_smcbtn_poll_settled(true, false, false, false, true),
          "keys asserted blocks settle even with absent MSLD");

    /* bHLD transient error vs genuine absence on desktop. */
    ntasi_smcbtn_key_probe_update(&pwr, NTASI_SMCBTN_PROBE_TRANSIENT_ERR);
    check(pwr == NTASI_SMCBTN_KEY_UNKNOWN,
          "transient error leaves bHLD UNKNOWN");
    check(ntasi_smcbtn_link_should_close(pwr, false),
          "transient bHLD failure drops and reopens SMC link");

    ntasi_smcbtn_key_probe_update(&pwr, NTASI_SMCBTN_PROBE_NOT_FOUND);
    check(pwr == NTASI_SMCBTN_KEY_ABSENT,
          "genuine NOT_FOUND marks bHLD ABSENT");
    check(!ntasi_smcbtn_link_should_close(pwr, false),
          "absent bHLD keeps SMC link open (no 60 ms close/reopen loop)");

    /* Present bHLD that later fails read still triggers link reopen. */
    pwr = NTASI_SMCBTN_KEY_UNKNOWN;
    ntasi_smcbtn_key_probe_update(&pwr, NTASI_SMCBTN_PROBE_OK);
    check(pwr == NTASI_SMCBTN_KEY_PRESENT, "bHLD PRESENT");
    check(!ntasi_smcbtn_link_should_close(pwr, true),
          "healthy bHLD keeps link open");
    check(ntasi_smcbtn_link_should_close(pwr, false),
          "present bHLD read error reopens link");

    /* NULL guard. */
    ntasi_smcbtn_key_probe_update(NULL, NTASI_SMCBTN_PROBE_NOT_FOUND);
}

int main(void)
{
    test_constants();
    test_field_extract();
    test_classify_power();
    test_classify_hold();
    test_classify_lid_and_foreign();
    test_bhld_and_edges();
    test_lid_switch();
    test_wake_press();
    test_key_probe_and_settle();
    printf("apple-smc-buttons: all core tests passed\n");
    return 0;
}
