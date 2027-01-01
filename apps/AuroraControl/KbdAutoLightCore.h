/* SPDX-License-Identifier: MIT */
#ifndef AURORA_KBD_AUTO_LIGHT_CORE_H
#define AURORA_KBD_AUTO_LIGHT_CORE_H

/*
 * Pure-C automatic keyboard backlight state machine for AuroraControl.
 *
 * Mirrors Linux aurora-kbd-light behaviour:
 *  - Smooths ambient illuminance in log10(lux + 0.01) space (2 s time constant).
 *  - Maps smoothed lux to brightness with asymmetric on/off hysteresis
 *    (brightest at or below full_lux, turns on below on_lux, turns off above
 *    off_lux) and a non-zero deadband to avoid flicker.
 *  - Fades linearly over fade_ms at fade_tick_ms cadence.
 *  - Fades to idle_pct after idle_s without user input and wakes immediately on
 *    the first key/pointer event, lid open, display wake, or sleep resume.
 *  - Darkens immediately on lid close or after display_off_s of display blank,
 *    preserving any manual hold or off-latch across the dark period.
 *  - Yields to external changes (F5/F6 hotkeys) or explicit slider changes:
 *    setting 0 latches off until turned back on; setting >0 holds until
 *    ambient light changes by hold_ratio (4x).
 *
 * No Windows headers or OS calls here; callers supply sensor, backlight,
 * input-idle, and power-state I/O.
 */

#include <stdbool.h>
#include <stdint.h>

#define KBD_AUTO_TICK_MS          250u
#define KBD_AUTO_FADE_TICK_MS     40u
#define KBD_AUTO_IDLE_POLL_MS     100u
#define KBD_AUTO_REST_POLL_MS     1000u   /* the light is off and stays off */
#define KBD_AUTO_FADE_MS          600u
#define KBD_AUTO_SMOOTH_S         2.0
#define KBD_AUTO_HOLD_RATIO       4.0
#define KBD_AUTO_DISPLAY_OFF_S    1.0
#define KBD_AUTO_RESUME_GAP_S     5.0
#define KBD_AUTO_MAX_DT_S         2.0
#define KBD_AUTO_KEEPALIVE_S      10.0

typedef enum KBD_AUTO_MODE {
    KBD_AUTO_MODE_DISABLED = 0,
    KBD_AUTO_MODE_WAITING_ALS,
    KBD_AUTO_MODE_AUTO,
    KBD_AUTO_MODE_HOLD,
    KBD_AUTO_MODE_OFF_LATCH,
    KBD_AUTO_MODE_IDLE,
    KBD_AUTO_MODE_DARK,
} KBD_AUTO_MODE;

typedef struct KBD_AUTO_CONFIG {
    double full_lux;     /* at or below: max_pct */
    double on_lux;       /* below: backlight turns on */
    double off_lux;      /* at or above: backlight turns off */
    uint32_t min_pct;    /* percent just after turning on (0..100) */
    uint32_t max_pct;    /* percent in the dark (0..100) */
    double idle_s;       /* seconds without input before dimming (0 = never) */
    uint32_t idle_pct;   /* percent while idle-dimmed (0..100) */
} KBD_AUTO_CONFIG;

typedef struct KBD_AUTO_INPUT {
    double dt_s;              /* seconds since previous step */
    uint32_t cur_brightness;  /* current level read from device */
    bool has_lux;             /* true if lux is a fresh reading; the caller may
                                 read the sensor less often than it steps */
    double lux;               /* ambient illuminance in lux */
    uint32_t idle_ms;         /* milliseconds since last keyboard/pointer input */
    bool lid_closed;          /* true while laptop lid is closed */
    bool display_off;         /* true while console display is off */
    bool resumed;             /* true on the first step after sleep/hibernate */
} KBD_AUTO_INPUT;

typedef struct KBD_AUTO_OUTPUT {
    bool write_needed;          /* caller should write next_brightness to device */
    uint32_t next_brightness;   /* value to write when write_needed is true */
    bool want_fast_tick;        /* true while fading (use KBD_AUTO_FADE_TICK_MS) */
    uint32_t next_poll_ms;      /* recommended delay before next step */
    bool need_kernel_keepalive; /* caller should send IOCTL_APPLE_KBL_ACTIVITY */
    KBD_AUTO_MODE mode;         /* current operating state for UI/logging */
    uint32_t target_brightness; /* current target brightness */
} KBD_AUTO_OUTPUT;

typedef struct KBD_AUTO_STATE {
    KBD_AUTO_CONFIG cfg;
    uint32_t max_brightness;
    uint32_t idle_level;
    uint32_t deadband;
    bool enabled;
    bool initialized;

    bool has_lux;
    double log_lux;
    double lux_elapsed_s;   /* time since the last reading that was used */

    uint32_t written;
    bool has_auto_last;
    uint32_t auto_last;

    bool hold;
    uint32_t hold_level;
    bool hold_has_lux;
    double hold_log_lux;

    bool off_latch;
    bool dimmed;
    bool dim_shown;
    bool was_dark;
    bool dark_lit;          /* the light was on when the dark began; kept until it is back */
    double dark_elapsed_s;
    uint32_t start_level;   /* what to keep until the sensor has answered once */

    bool wake_grace;
    double wake_elapsed_s;
    uint32_t wake_idle_anchor_ms;

    double keepalive_elapsed_s;

    bool pending_write;
    uint32_t pending_value;
    uint32_t pending_target;
    bool pending_automatic;
    bool pending_dimmed;
    bool pending_hold;
    bool last_write_failed;
} KBD_AUTO_STATE;

/* Default configuration matching Linux aurora-kbd-light (with 30 s idle fade). */
KBD_AUTO_CONFIG kbd_auto_default_config(void);

/* Returns true iff all thresholds and percentages are valid and finite. */
bool kbd_auto_config_valid(const KBD_AUTO_CONFIG *cfg);

/* Wrap-safe 32-bit tick difference for Windows GetLastInputInfo(). */
uint32_t kbd_auto_elapsed_ms_u32(uint32_t now_ms, uint32_t last_input_ms);

/* Compute automatic level for a smoothed log10(lux) with hysteresis. */
uint32_t kbd_auto_level(const KBD_AUTO_CONFIG *cfg, double log_lux, bool lit,
                        uint32_t max_brightness);

/* Initialize state. Returns false on NULL args, invalid config, or max == 0. */
bool kbd_auto_init(KBD_AUTO_STATE *st, const KBD_AUTO_CONFIG *cfg,
                   uint32_t max_brightness, bool enabled);

/* Update configuration (e.g. idle timeout changed in UI). Returns false if invalid. */
bool kbd_auto_set_config(KBD_AUTO_STATE *st, const KBD_AUTO_CONFIG *cfg);

/* Enable or disable automatic control. Re-enabling clears stale latches. */
void kbd_auto_set_enabled(KBD_AUTO_STATE *st, bool enabled);

/*
 * Record an explicit user brightness change from the UI slider or presets.
 * Setting 0 latches off; setting >0 enters manual hold at that level.
 */
void kbd_auto_manual_set(KBD_AUTO_STATE *st, uint32_t brightness);

/* Advance the controller by one tick. */
void kbd_auto_step(KBD_AUTO_STATE *st, const KBD_AUTO_INPUT *in,
                   KBD_AUTO_OUTPUT *out);

/*
 * Commit the result of a write requested by kbd_auto_step().
 * Pass succeeded == true after IOCTL_APPLE_KBL_SET_BRIGHTNESS succeeds, or
 * false if the write failed (written stays unchanged and fast-fade pauses).
 */
void kbd_auto_commit_write(KBD_AUTO_STATE *st, bool succeeded);

/*
 * Level to leave on the device when the controller goes away. Returns true only
 * if the light is lowered for idle or dark at the moment, so that closing the
 * program does not leave the keyboard dark. False means: write nothing.
 */
bool kbd_auto_release_level(const KBD_AUTO_STATE *st, uint32_t *level_out);

/* Current smoothed lux estimate for UI display; returns false if no sample yet. */
bool kbd_auto_smoothed_lux(const KBD_AUTO_STATE *st, double *lux_out);

#endif /* AURORA_KBD_AUTO_LIGHT_CORE_H */
