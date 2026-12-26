/* SPDX-License-Identifier: MIT */
/* The external ports' side of a SoC sleep; failure model D1-D12 in AppleDisplayExtSleepCore.h. */

#include "AppleDisplayExtSleepCore.h"

enum ntasi_dext_veto ntasi_dext_sleep_veto(struct ntasi_dext_sleep *s,
                                           const struct ntasi_dext_sleep_inputs *in)
{
    enum ntasi_dext_veto v;

    if (s->held)
        v = NTASI_DEXT_VETO_HELD;                 /* D10 */
    else if (!in->enabled)
        v = NTASI_DEXT_VETO_OFF;                  /* D8, D11 */
    else if (!in->console_off)
        v = NTASI_DEXT_VETO_CONSOLE_ON;
    else if (in->wake_asked)
        v = NTASI_DEXT_VETO_WAKE_ASKED;           /* D12 */
    else if (!in->sink_known)
        v = NTASI_DEXT_VETO_SINK_UNKNOWN;         /* D2 */
    else if (in->sink_present)
        v = NTASI_DEXT_VETO_SINK;                 /* D1 */
    else if (in->link_asserted)
        v = NTASI_DEXT_VETO_LINK;                 /* D1 */
    else if (in->audio_busy)
        v = NTASI_DEXT_VETO_AUDIO;                /* D1 */
    else if (in->fw == NTASI_DEXT_FW_BUSY)
        v = NTASI_DEXT_VETO_BUSY;                 /* D3 */
    else
        v = NTASI_DEXT_VETO_NONE;                 /* READY, DEAD (D4), NONE (D7) */
    s->last_veto = (uint32_t)v;
    return v;
}

bool ntasi_dext_sleep_must_release(const struct ntasi_dext_sleep *s,
                                   const struct ntasi_dext_sleep_inputs *in)
{
    if (!s->held)
        return false;                             /* D10 */
    if (!in->enabled || !in->console_off || in->wake_asked)
        return true;                              /* D5, D12 */
    /* D2: only an answered query that shows a sink is a reason. */
    return in->sink_known && in->sink_present;
}

bool ntasi_dext_sleep_hold(struct ntasi_dext_sleep *s, enum ntasi_dext_fw fw)
{
    if (s->held)
        return false;                             /* D10 */
    s->held = true;
    s->held_fw = fw;
    s->holds++;
    return true;
}

bool ntasi_dext_sleep_needs_run(const struct ntasi_dext_sleep *s)
{
    return s->held && s->held_fw == NTASI_DEXT_FW_READY;
}

enum ntasi_dext_wake ntasi_dext_sleep_release(struct ntasi_dext_sleep *s, bool cold, bool run)
{
    enum ntasi_dext_fw fw;

    if (!s->held)
        return NTASI_DEXT_WAKE_NONE;              /* D10 */
    fw = s->held_fw;
    s->held = false;
    if (cold)
        s->cold++;                                /* D6: telemetry only */
    if (fw == NTASI_DEXT_FW_DEAD)
        return NTASI_DEXT_WAKE_DEAD;              /* D4 */
    if (fw != NTASI_DEXT_FW_READY)
        return NTASI_DEXT_WAKE_FRESH;             /* D7 */
    if (run) {
        s->warm++;
        return NTASI_DEXT_WAKE_WARM;              /* D6 */
    }
    s->lost++;
    return NTASI_DEXT_WAKE_LOST;                  /* D6 */
}

enum ntasi_dext_fw ntasi_dext_sleep_fw_class(bool dead, bool boot_tried, bool rtkit_up,
                                             bool dptx_ready)
{
    if (dead)
        return NTASI_DEXT_FW_DEAD;                /* D4 */
    if (rtkit_up)
        return dptx_ready ? NTASI_DEXT_FW_READY : NTASI_DEXT_FW_BUSY; /* D3 */
    return boot_tried ? NTASI_DEXT_FW_BUSY : NTASI_DEXT_FW_NONE;      /* D3, D7 */
}

int ntasi_dext_sleep_role(uint32_t port, bool slot_known, uint32_t slot)
{
    if (!slot_known || slot != port || slot > 1u)
        return -1;                                /* D8 */
    return (int)slot;
}

bool ntasi_dext_port_has_dp_sink(uint32_t present, uint32_t dp_conn,
                                 uint32_t mode_fourcc, uint32_t ace_data_status)
{
    if (present != 1u || dp_conn == 0u)
        return false;
    if (mode_fourcc == NTASI_DEXT_MODE_FOURCC_HDMI)
        return true;
    return (ace_data_status & NTASI_DEXT_ACE_DATA_HPD_LEVEL) != 0u;
}

void ntasi_dext_unplug_reset(struct ntasi_dext_unplug *u)
{
    u->has_tick = false;
    u->last_tick = 0u;
    u->misses = 0u;
}

bool ntasi_dext_unplug_should_teardown(struct ntasi_dext_unplug *u, uint32_t poll_ticks,
                                       uint32_t present, uint32_t dp_conn,
                                       uint32_t mode_fourcc, uint32_t ace_data_status)
{
    if (present != 1u || dp_conn == 0u) {
        ntasi_dext_unplug_reset(u);
        return true;
    }
    if (ntasi_dext_port_has_dp_sink(present, dp_conn, mode_fourcc, ace_data_status)) {
        ntasi_dext_unplug_reset(u);
        return false;
    }
    if (!u->has_tick || poll_ticks != u->last_tick) {
        u->has_tick = true;
        u->last_tick = poll_ticks;
        u->misses++;
    }
    if (u->misses >= 3u) {
        ntasi_dext_unplug_reset(u);
        return true;
    }
    return false;
}
