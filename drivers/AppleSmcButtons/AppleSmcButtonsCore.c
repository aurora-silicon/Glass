/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

#include "AppleSmcButtonsCore.h"

enum ntasi_smcbtn_action ntasi_smcbtn_classify_event(uint32_t event)
{
    uint16_t type = ntasi_smcbtn_event_type(event);

    if (type == NTASI_SMCBTN_EV_BTN) {
        uint8_t button = ntasi_smcbtn_event_button(event);
        uint8_t state = ntasi_smcbtn_event_state(event);

        switch (button) {
        case NTASI_SMCBTN_BTN_POWER:
        case NTASI_SMCBTN_BTN_TOUCHID:
            return state ? NTASI_SMCBTN_ACTION_POWER_DOWN
                         : NTASI_SMCBTN_ACTION_POWER_UP;
        case NTASI_SMCBTN_BTN_POWER_HELD_LONG:
            /* macsmc-input.c: only the asserting edge matters here. */
            return state ? NTASI_SMCBTN_ACTION_POWER_HELD_LONG
                         : NTASI_SMCBTN_ACTION_NONE;
        case NTASI_SMCBTN_BTN_POWER_HELD_SHORT:
            /* Ignored, exactly as macOS/Asahi do. */
            return NTASI_SMCBTN_ACTION_NONE;
        default:
            return NTASI_SMCBTN_ACTION_UNKNOWN;
        }
    }

    if (type == NTASI_SMCBTN_EV_LID) {
        /* macsmc-input.c: the byte is SW_LID, non-zero == closed. */
        return ntasi_smcbtn_event_lid_state(event) ? NTASI_SMCBTN_ACTION_LID_CLOSE
                                                   : NTASI_SMCBTN_ACTION_LID_OPEN;
    }

    /* Some other SMC event class -- battery, thermal, etc. Not ours. */
    return NTASI_SMCBTN_ACTION_NONE;
}

bool ntasi_smcbtn_event_is_power_press(uint32_t event)
{
    return ntasi_smcbtn_classify_event(event) == NTASI_SMCBTN_ACTION_POWER_DOWN;
}

enum ntasi_smcbtn_action ntasi_smcbtn_edge_update(struct ntasi_smcbtn_edge *e,
                                                  bool down)
{
    enum ntasi_smcbtn_action action = NTASI_SMCBTN_ACTION_NONE;

    if (e->have_last && down != e->last_down)
        action = down ? NTASI_SMCBTN_ACTION_POWER_DOWN
                      : NTASI_SMCBTN_ACTION_POWER_UP;

    e->have_last = true;
    e->last_down = down;
    return action;
}

void ntasi_smcbtn_lid_init(struct ntasi_smcbtn_lid *l)
{
    l->seen_open = false;
    l->reported = false;
    l->reported_closed = false;
    l->closed_reads = 0u;
}

uint32_t ntasi_smcbtn_lid_update(struct ntasi_smcbtn_lid *l, bool closed)
{
    uint32_t event;

    if (closed) {
        if (l->closed_reads < NTASI_SMCBTN_LID_CLOSED_READS)
            l->closed_reads++;
        if (!l->seen_open || l->closed_reads < NTASI_SMCBTN_LID_CLOSED_READS)
            return 0u;
    } else {
        l->closed_reads = 0u;
        l->seen_open = true;
    }

    if (l->reported && l->reported_closed == closed)
        return 0u;

    event = NTASI_SMCBTN_SYS_BUTTON_LID |
            (closed ? NTASI_SMCBTN_SYS_BUTTON_LID_CLOSED
                    : NTASI_SMCBTN_SYS_BUTTON_LID_OPEN) |
            (l->reported ? NTASI_SMCBTN_SYS_BUTTON_LID_CHANGED
                         : NTASI_SMCBTN_SYS_BUTTON_LID_INITIAL);
    l->reported = true;
    l->reported_closed = closed;
    return event;
}

bool ntasi_smcbtn_lid_reported_open(const struct ntasi_smcbtn_lid *l)
{
    return !(l->reported && l->reported_closed);
}

void ntasi_smcbtn_key_probe_update(enum ntasi_smcbtn_key_probe *state,
                                   enum ntasi_smcbtn_probe_outcome outcome)
{
    if (state == NULL)
        return;

    switch (outcome) {
    case NTASI_SMCBTN_PROBE_OK:
        *state = NTASI_SMCBTN_KEY_PRESENT;
        break;
    case NTASI_SMCBTN_PROBE_NOT_FOUND:
        if (*state == NTASI_SMCBTN_KEY_UNKNOWN)
            *state = NTASI_SMCBTN_KEY_ABSENT;
        break;
    case NTASI_SMCBTN_PROBE_TRANSIENT_ERR:
    case NTASI_SMCBTN_PROBE_BAD_WIDTH:
    default:
        /* Never poison UNKNOWN -> ABSENT on transient errors or bad widths. */
        break;
    }
}

bool ntasi_smcbtn_link_should_close(enum ntasi_smcbtn_key_probe power_state,
                                    bool power_call_ok)
{
    if (power_state == NTASI_SMCBTN_KEY_ABSENT)
        return false;
    return !power_call_ok;
}

bool ntasi_smcbtn_lid_settled(enum ntasi_smcbtn_key_probe lid_state,
                              bool lid_read_ok)
{
    if (lid_state == NTASI_SMCBTN_KEY_ABSENT)
        return true;
    return lid_read_ok;
}

bool ntasi_smcbtn_poll_settled(bool lid_settled,
                               bool press_active,
                               bool wake_swallow,
                               bool release_pending,
                               bool keys_asserted)
{
    return lid_settled && !press_active && !wake_swallow &&
           !release_pending && !keys_asserted;
}
