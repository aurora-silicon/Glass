/* SPDX-License-Identifier: MIT */
#include "KbdAutoLightCore.h"

#include <math.h>
#include <stddef.h>
#include <string.h>

static uint32_t clamp_u32(uint32_t v, uint32_t hi)
{
    return v > hi ? hi : v;
}

static uint32_t pct_to_level(uint32_t max_brightness, uint32_t pct)
{
    uint64_t num = (uint64_t)max_brightness * (uint64_t)pct + 50u;
    uint64_t val = num / 100u;

    return val > max_brightness ? max_brightness : (uint32_t)val;
}

static uint32_t compute_deadband(uint32_t max_brightness)
{
    if (max_brightness < 64u)
        return 0u;
    return (uint32_t)(((uint64_t)max_brightness * 3u + 127u) / 255u);
}

static uint32_t u32_abs_diff(uint32_t a, uint32_t b)
{
    return a >= b ? (a - b) : (b - a);
}

KBD_AUTO_CONFIG kbd_auto_default_config(void)
{
    KBD_AUTO_CONFIG c;

    c.full_lux = 2.0;
    c.on_lux = 60.0;
    c.off_lux = 120.0;
    c.min_pct = 10u;
    c.max_pct = 50u;
    c.idle_s = 30.0;
    c.idle_pct = 0u;
    return c;
}

bool kbd_auto_config_valid(const KBD_AUTO_CONFIG *cfg)
{
    if (cfg == NULL)
        return false;
    if (!isfinite(cfg->full_lux) || !isfinite(cfg->on_lux) ||
        !isfinite(cfg->off_lux) || !isfinite(cfg->idle_s))
        return false;
    if (!(cfg->full_lux > 0.0 && cfg->full_lux < cfg->on_lux &&
          cfg->on_lux <= cfg->off_lux))
        return false;
    if (cfg->idle_s < 0.0)
        return false;
    if (cfg->max_pct > 100u || cfg->min_pct > cfg->max_pct ||
        cfg->idle_pct > 100u)
        return false;
    return true;
}

uint32_t kbd_auto_elapsed_ms_u32(uint32_t now_ms, uint32_t last_input_ms)
{
    return (uint32_t)(now_ms - last_input_ms);
}

uint32_t kbd_auto_level(const KBD_AUTO_CONFIG *cfg, double log_lux, bool lit,
                        uint32_t max_brightness)
{
    double lo;
    double hi;
    double cutoff;
    double frac;
    double pct;
    double raw;

    if (!kbd_auto_config_valid(cfg) || !isfinite(log_lux) ||
        max_brightness == 0u)
        return 0u;

    cutoff = log10(lit ? cfg->off_lux : cfg->on_lux);
    if (log_lux >= cutoff)
        return 0u;

    lo = log10(cfg->full_lux);
    hi = log10(cfg->on_lux);
    frac = (hi - log_lux) / (hi - lo);
    if (frac < 0.0)
        frac = 0.0;
    if (frac > 1.0)
        frac = 1.0;

    pct = (double)cfg->min_pct +
          (double)(cfg->max_pct - cfg->min_pct) * frac;
    raw = floor((double)max_brightness * pct / 100.0 + 0.5);
    if (raw < 0.0)
        return 0u;
    if (raw >= (double)max_brightness)
        return max_brightness;
    return (uint32_t)raw;
}

bool kbd_auto_init(KBD_AUTO_STATE *st, const KBD_AUTO_CONFIG *cfg,
                   uint32_t max_brightness, bool enabled)
{
    if (st == NULL || !kbd_auto_config_valid(cfg) || max_brightness == 0u)
        return false;

    memset(st, 0, sizeof(*st));
    st->cfg = *cfg;
    st->max_brightness = max_brightness;
    st->idle_level = pct_to_level(max_brightness, cfg->idle_pct);
    st->deadband = compute_deadband(max_brightness);
    st->enabled = enabled;
    st->keepalive_elapsed_s = KBD_AUTO_KEEPALIVE_S;
    return true;
}

bool kbd_auto_set_config(KBD_AUTO_STATE *st, const KBD_AUTO_CONFIG *cfg)
{
    if (st == NULL || !kbd_auto_config_valid(cfg))
        return false;

    st->cfg = *cfg;
    st->idle_level = pct_to_level(st->max_brightness, cfg->idle_pct);
    if (st->cfg.idle_s <= 0.0) {
        st->dimmed = false;
        st->dim_shown = false;
        st->wake_grace = false;
    }
    return true;
}

void kbd_auto_set_enabled(KBD_AUTO_STATE *st, bool enabled)
{
    if (st == NULL)
        return;

    st->pending_write = false;
    st->last_write_failed = false;
    if (enabled && !st->enabled) {
        st->off_latch = false;
        st->hold = false;
        st->hold_has_lux = false;
        st->dimmed = false;
        st->dim_shown = false;
        st->was_dark = false;
        st->dark_lit = false;
        st->keepalive_elapsed_s = KBD_AUTO_KEEPALIVE_S;
    }
    st->enabled = enabled;
}

void kbd_auto_manual_set(KBD_AUTO_STATE *st, uint32_t brightness)
{
    uint32_t clamped;

    if (st == NULL || st->max_brightness == 0u)
        return;

    clamped = clamp_u32(brightness, st->max_brightness);
    st->initialized = true;
    st->written = clamped;
    st->pending_write = false;
    st->last_write_failed = false;
    st->dimmed = false;
    st->dim_shown = false;
    st->dark_lit = false;
    st->wake_grace = false;

    if (clamped == 0u) {
        st->off_latch = true;
        st->hold = false;
        st->hold_has_lux = false;
    } else {
        st->off_latch = false;
        st->hold = true;
        st->hold_level = clamped;
        st->hold_has_lux = st->has_lux;
        st->hold_log_lux = st->log_lux;
    }
}

static void start_wake_grace(KBD_AUTO_STATE *st, uint32_t cur_idle_ms)
{
    st->wake_grace = true;
    st->wake_elapsed_s = 0.0;
    st->wake_idle_anchor_ms = cur_idle_ms;
}

static double effective_idle_s(KBD_AUTO_STATE *st, uint32_t idle_ms,
                               double smooth_dt)
{
    if (st->wake_grace) {
        /* Steady input can show the same small number at every step. */
        if (idle_ms < st->wake_idle_anchor_ms || idle_ms < KBD_AUTO_TICK_MS) {
            st->wake_grace = false;
        } else {
            st->wake_elapsed_s += smooth_dt;
            st->wake_idle_anchor_ms = idle_ms;
            return st->wake_elapsed_s;
        }
    }
    return (double)idle_ms / 1000.0;
}

void kbd_auto_step(KBD_AUTO_STATE *st, const KBD_AUTO_INPUT *in,
                   KBD_AUTO_OUTPUT *out)
{
    double raw_dt;
    double smooth_dt;
    uint32_t cur;
    bool resume_event;
    bool dark;
    bool idle;
    bool automatic;
    bool fading;
    uint32_t target;

    if (out != NULL)
        memset(out, 0, sizeof(*out));
    if (st == NULL || in == NULL || out == NULL || st->max_brightness == 0u)
        return;

    out->next_poll_ms = KBD_AUTO_TICK_MS;
    st->pending_write = false;

    raw_dt = isfinite(in->dt_s) && in->dt_s > 0.0 ? in->dt_s : 0.0;
    resume_event = in->resumed || raw_dt > KBD_AUTO_RESUME_GAP_S;
    smooth_dt = raw_dt > KBD_AUTO_MAX_DT_S ? KBD_AUTO_MAX_DT_S : raw_dt;

    /*
     * Always keep smoothed lux fresh for UI display, even when disabled. The
     * sensor is read less often than the controller steps, so smoothing uses
     * the time since the last reading, not the length of this step.
     */
    st->lux_elapsed_s += smooth_dt;
    if (st->lux_elapsed_s > KBD_AUTO_MAX_DT_S)
        st->lux_elapsed_s = KBD_AUTO_MAX_DT_S;
    if (in->has_lux && isfinite(in->lux) && in->lux >= 0.0) {
        double l = log10(in->lux + 0.01);

        if (!st->has_lux) {
            st->log_lux = l;
            st->has_lux = true;
        } else if (st->lux_elapsed_s > 0.0) {
            st->log_lux += (l - st->log_lux) *
                           (st->lux_elapsed_s /
                            (KBD_AUTO_SMOOTH_S + st->lux_elapsed_s));
        }
        st->lux_elapsed_s = 0.0;
    }

    cur = clamp_u32(in->cur_brightness, st->max_brightness);
    if (!st->enabled) {
        st->initialized = true;
        st->written = cur;
        st->start_level = cur;
        out->mode = KBD_AUTO_MODE_DISABLED;
        out->target_brightness = cur;
        return;
    }

    /* Detect external changes (e.g. F5/F6 hotkeys or Dynamic Lighting). */
    if (st->initialized && cur != st->written) {
        if (cur == 0u) {
            st->off_latch = true;
            st->hold = false;
            st->hold_has_lux = false;
        } else if ((st->has_auto_last && cur == st->auto_last) ||
                   (st->dim_shown && cur == st->idle_level)) {
            st->off_latch = false;
            st->hold = false;
            st->hold_has_lux = false;
        } else {
            st->off_latch = false;
            st->hold = true;
            st->hold_level = cur;
            st->hold_has_lux = st->has_lux;
            st->hold_log_lux = st->log_lux;
        }
        st->written = cur;
        st->dim_shown = false;
        st->last_write_failed = false;
    }
    if (!st->initialized) {
        st->initialized = true;
        st->written = cur;
        if (!st->dimmed && !st->was_dark)
            st->start_level = cur;
    }

    /* Anchor a hold taken before the first ALS reading, and release on >4x lux swing. */
    if (st->hold && st->has_lux) {
        if (!st->hold_has_lux) {
            st->hold_log_lux = st->log_lux;
            st->hold_has_lux = true;
        } else if (fabs(st->log_lux - st->hold_log_lux) >
                   log10(KBD_AUTO_HOLD_RATIO)) {
            st->hold = false;
            st->hold_has_lux = false;
        }
    }

    /* Display blank / lid close tracking. */
    if (resume_event) {
        st->dark_elapsed_s = 0.0;
        start_wake_grace(st, in->idle_ms);
    }
    if (!in->display_off) {
        st->dark_elapsed_s = 0.0;
    } else {
        st->dark_elapsed_s += smooth_dt;
    }
    dark = in->lid_closed ||
           (in->display_off && st->dark_elapsed_s >= KBD_AUTO_DISPLAY_OFF_S);
    if (st->was_dark && !dark)
        start_wake_grace(st, in->idle_ms);
    if (!st->was_dark && dark && (st->written > 0u || st->dimmed))
        st->dark_lit = true;
    st->was_dark = dark;

    idle = (st->cfg.idle_s > 0.0) &&
           (effective_idle_s(st, in->idle_ms, smooth_dt) >= st->cfg.idle_s);

    /* Determine target brightness. */
    automatic = false;
    if (dark) {
        target = 0u;
        out->mode = KBD_AUTO_MODE_DARK;
    } else if (st->off_latch) {
        target = 0u;
        out->mode = KBD_AUTO_MODE_OFF_LATCH;
    } else if (st->hold) {
        target = st->hold_level;
        out->mode = KBD_AUTO_MODE_HOLD;
    } else if (st->has_lux) {
        bool was_lit = (st->written > 0u) || st->dimmed || st->dark_lit;

        target = kbd_auto_level(&st->cfg, st->log_lux, was_lit,
                                st->max_brightness);
        if (target == 0u || st->written > 0u)
            st->dark_lit = false;
        automatic = true;
        out->mode = KBD_AUTO_MODE_AUTO;
    } else {
        /* No valid ALS reading yet: the level found at the start, also after idle/dark. */
        target = st->start_level;
        out->mode = KBD_AUTO_MODE_WAITING_ALS;
    }

    /* Idle dimming caps brightness at idle_level. */
    st->dimmed = !dark && !st->off_latch && idle && target > st->idle_level;
    if (st->dimmed) {
        target = st->idle_level;
        automatic = false;
        out->mode = KBD_AUTO_MODE_IDLE;
    }

    /* Ignore small non-zero changes inside the deadband. */
    if (u32_abs_diff(target, st->written) < st->deadband &&
        target != 0u && st->written != 0u) {
        target = st->written;
    }

    out->target_brightness = target;
    fading = (target != st->written);

    if (fading) {
        uint64_t step64 =
            ((uint64_t)st->max_brightness * KBD_AUTO_FADE_TICK_MS) /
            KBD_AUTO_FADE_MS;
        uint32_t step = step64 > 0u ? (uint32_t)step64 : 1u;
        uint32_t next;

        if (target > st->written) {
            uint32_t gap = target - st->written;
            next = gap > step ? (st->written + step) : target;
        } else {
            uint32_t gap = st->written - target;
            next = gap > step ? (st->written - step) : target;
        }

        st->pending_write = true;
        st->pending_value = next;
        st->pending_target = target;
        st->pending_automatic = automatic;
        st->pending_dimmed = st->dimmed;
        st->pending_hold = st->hold;

        out->write_needed = true;
        out->next_brightness = next;
        out->want_fast_tick = !st->last_write_failed && (next != target);
        out->next_poll_ms = out->want_fast_tick ? KBD_AUTO_FADE_TICK_MS
                                                : KBD_AUTO_TICK_MS;
    } else {
        if (automatic) {
            st->has_auto_last = true;
            st->auto_last = st->written;
        }
        if (st->dimmed) {
            st->dim_shown = true;
        } else if (automatic || st->hold) {
            st->dim_shown = false;
        }
        out->want_fast_tick = false;
        /*
         * Off and staying off (dark, switched off, bright room): only a reading of
         * the room, a key or an event changes that, so do not keep the driver busy.
         */
        out->next_poll_ms = st->dimmed ? KBD_AUTO_IDLE_POLL_MS
                            : st->written == 0u ? KBD_AUTO_REST_POLL_MS
                                                : KBD_AUTO_TICK_MS;
    }

    /*
     * Keep kernel AppleKbdBacklight's 30 s IdleOffSeconds timer from hard-
     * snapping to 0 while the user is active on any keyboard/pointer or
     * before our smooth idle fade starts. Stop as soon as dimmed or dark.
     */
    if (!dark && !st->dimmed && (st->written > 0u || target > 0u)) {
        st->keepalive_elapsed_s += smooth_dt;
        if (st->keepalive_elapsed_s >= KBD_AUTO_KEEPALIVE_S) {
            out->need_kernel_keepalive = true;
            st->keepalive_elapsed_s = 0.0;
        }
    } else {
        st->keepalive_elapsed_s = KBD_AUTO_KEEPALIVE_S;
    }
}

void kbd_auto_commit_write(KBD_AUTO_STATE *st, bool succeeded)
{
    if (st == NULL || !st->pending_write)
        return;

    st->pending_write = false;
    if (!succeeded) {
        st->last_write_failed = true;
        return;
    }

    st->last_write_failed = false;
    st->written = st->pending_value;
    if (st->written == st->pending_target) {
        if (st->pending_automatic) {
            st->has_auto_last = true;
            st->auto_last = st->written;
        }
        if (st->pending_dimmed) {
            st->dim_shown = true;
        } else if (st->pending_automatic || st->pending_hold) {
            st->dim_shown = false;
        }
    }
}

bool kbd_auto_release_level(const KBD_AUTO_STATE *st, uint32_t *level_out)
{
    uint32_t level;

    if (st == NULL || level_out == NULL || !st->enabled || !st->initialized ||
        st->off_latch || !(st->dimmed || st->was_dark))
        return false;

    if (st->hold)
        level = st->hold_level;
    else if (st->has_lux)
        level = kbd_auto_level(&st->cfg, st->log_lux, st->dimmed || st->dark_lit,
                               st->max_brightness);
    else
        level = st->start_level;
    if (level == st->written)
        return false;
    *level_out = level;
    return true;
}

bool kbd_auto_smoothed_lux(const KBD_AUTO_STATE *st, double *lux_out)
{
    if (st == NULL || lux_out == NULL || !st->has_lux)
        return false;

    *lux_out = pow(10.0, st->log_lux) - 0.01;
    if (*lux_out < 0.0)
        *lux_out = 0.0;
    return true;
}
