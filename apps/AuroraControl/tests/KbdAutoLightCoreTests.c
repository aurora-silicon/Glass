/* SPDX-License-Identifier: MIT */
/*
 * Host tests for KbdAutoLightCore: covers failure modes K1-K13, K15, K16,
 * K18, K19 and K21-K24 listed in apps/AuroraControl/FAILURE-MODES-kbd-auto-light.md.
 */

#include "../KbdAutoLightCore.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(cond, msg)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);  \
            g_failures++;                                                  \
        }                                                                  \
    } while (0)

static KBD_AUTO_OUTPUT run_step(KBD_AUTO_STATE *st, uint32_t *hw_level,
                                double dt_s, bool has_lux, double lux,
                                uint32_t idle_ms, bool lid_closed,
                                bool display_off, bool resumed)
{
    KBD_AUTO_INPUT in;
    KBD_AUTO_OUTPUT out;

    in.dt_s = dt_s;
    in.cur_brightness = *hw_level;
    in.has_lux = has_lux;
    in.lux = lux;
    in.idle_ms = idle_ms;
    in.lid_closed = lid_closed;
    in.display_off = display_off;
    in.resumed = resumed;

    kbd_auto_step(st, &in, &out);
    if (out.write_needed) {
        *hw_level = out.next_brightness;
        kbd_auto_commit_write(st, true);
    }
    return out;
}

static void settle(KBD_AUTO_STATE *st, uint32_t *hw_level, double lux,
                   uint32_t idle_ms, bool lid_closed, bool display_off,
                   int max_steps)
{
    double dt_s = 0.25;
    double want_log = log10(lux + 0.01);
    int i;

    for (i = 0; i < max_steps; i++) {
        KBD_AUTO_OUTPUT out =
            run_step(st, hw_level, dt_s, true, lux, idle_ms, lid_closed,
                     display_off, false);
        dt_s = (double)out.next_poll_ms / 1000.0;
        if (!out.write_needed && st->has_lux &&
            fabs(st->log_lux - want_log) < 0.005)
            break;
    }
}

/* K1: invalid configs and dynamic max_brightness bounds */
static void test_k1_config_and_bounds(void)
{
    KBD_AUTO_CONFIG cfg = kbd_auto_default_config();
    KBD_AUTO_STATE st;

    CHECK(kbd_auto_config_valid(&cfg), "default config valid");
    CHECK(!kbd_auto_init(&st, &cfg, 0u, true), "reject max_brightness == 0");

    cfg.full_lux = 0.0;
    CHECK(!kbd_auto_config_valid(&cfg), "reject full_lux == 0");
    cfg = kbd_auto_default_config();
    cfg.full_lux = cfg.on_lux;
    CHECK(!kbd_auto_config_valid(&cfg), "reject full_lux >= on_lux");
    cfg = kbd_auto_default_config();
    cfg.off_lux = cfg.on_lux - 1.0;
    CHECK(!kbd_auto_config_valid(&cfg), "reject off_lux < on_lux");
    cfg = kbd_auto_default_config();
    cfg.min_pct = 60u;
    cfg.max_pct = 50u;
    CHECK(!kbd_auto_config_valid(&cfg), "reject min_pct > max_pct");
    cfg = kbd_auto_default_config();
    cfg.max_pct = 101u;
    CHECK(!kbd_auto_config_valid(&cfg), "reject max_pct > 100");
    cfg = kbd_auto_default_config();
    cfg.idle_s = -1.0;
    CHECK(!kbd_auto_config_valid(&cfg), "reject negative idle_s");
    cfg = kbd_auto_default_config();
    cfg.full_lux = NAN;
    CHECK(!kbd_auto_config_valid(&cfg), "reject NaN threshold");

    /* Dynamic max_brightness: 1, 16, 255, 4095 */
    {
        static const uint32_t maxes[] = { 1u, 16u, 255u, 4095u };
        size_t i;

        cfg = kbd_auto_default_config();
        for (i = 0; i < sizeof(maxes) / sizeof(maxes[0]); i++) {
            uint32_t m = maxes[i];
            uint32_t dark_lvl = kbd_auto_level(&cfg, log10(0.5), false, m);
            uint32_t bright_lvl = kbd_auto_level(&cfg, log10(200.0), true, m);

            CHECK(dark_lvl <= m, "dark level within max_brightness");
            CHECK(bright_lvl == 0u, "bright room turns off");
            CHECK(kbd_auto_init(&st, &cfg, m, true), "init dynamic max");
        }
        /* At max=255, dark -> 50% = 128 */
        CHECK(kbd_auto_level(&cfg, log10(1.0), false, 255u) == 128u,
              "255 dark level == 128");
    }
}

/* K2: non-finite and negative lux rejected without poisoning log_lux */
static void test_k2_bad_lux(void)
{
    KBD_AUTO_CONFIG cfg = kbd_auto_default_config();
    KBD_AUTO_STATE st;
    uint32_t hw = 100u;
    double lux_est = 0.0;

    CHECK(kbd_auto_init(&st, &cfg, 255u, true), "init");
    (void)run_step(&st, &hw, 0.25, true, NAN, 0u, false, false, false);
    (void)run_step(&st, &hw, 0.25, true, -5.0, 0u, false, false, false);
    (void)run_step(&st, &hw, 0.25, true, INFINITY, 0u, false, false, false);
    CHECK(!kbd_auto_smoothed_lux(&st, &lux_est), "still no valid lux");
    CHECK(hw == 100u, "bad lux does not change boot brightness");

    (void)run_step(&st, &hw, 0.25, true, 1.0, 0u, false, false, false);
    CHECK(kbd_auto_smoothed_lux(&st, &lux_est) && fabs(lux_est - 1.0) < 0.05,
          "first valid lux accepted");

    (void)run_step(&st, &hw, 0.25, true, NAN, 0u, false, false, false);
    (void)run_step(&st, &hw, 0.25, true, -100.0, 0u, false, false, false);
    CHECK(kbd_auto_smoothed_lux(&st, &lux_est) && isfinite(lux_est) &&
              fabs(lux_est - 1.0) < 0.05,
          "later bad lux does not poison average");
}

/* K3: negative dt, zero dt, and sleep/resume jump */
static void test_k3_time_anomalies(void)
{
    KBD_AUTO_CONFIG cfg = kbd_auto_default_config();
    KBD_AUTO_STATE st;
    uint32_t hw = 128u;
    KBD_AUTO_OUTPUT out;

    CHECK(kbd_auto_init(&st, &cfg, 255u, true), "init");
    settle(&st, &hw, 1.0, 0u, false, false, 100);
    CHECK(hw == 128u, "lit in dark");

    /* Go idle so it fades to 0 */
    settle(&st, &hw, 1.0, 40000u, false, false, 100);
    CHECK(hw == 0u && st.dimmed, "dimmed when idle");

    /* Negative and zero dt do not crash or corrupt state */
    out = run_step(&st, &hw, -5.0, true, 1.0, 40000u, false, false, false);
    CHECK(hw == 0u && out.mode == KBD_AUTO_MODE_IDLE, "negative dt safe");
    out = run_step(&st, &hw, 0.0, true, 1.0, 40000u, false, false, false);
    CHECK(hw == 0u && out.mode == KBD_AUTO_MODE_IDLE, "zero dt safe");

    /* Resume after 3600 s sleep with stale GetLastInputInfo idle_ms wakes keyboard */
    out = run_step(&st, &hw, 3600.0, true, 1.0, 3600000u, false, false, true);
    CHECK(out.write_needed && out.next_brightness > 0u,
          "resume wakes backlight even with stale idle_ms");
    CHECK(out.mode == KBD_AUTO_MODE_AUTO, "mode auto after resume");
}

/* K4: hysteresis and deadband prevent flicker */
static void test_k4_hysteresis_and_deadband(void)
{
    KBD_AUTO_CONFIG cfg = kbd_auto_default_config();
    KBD_AUTO_STATE st;
    uint32_t hw = 0u;
    KBD_AUTO_OUTPUT out;
    int i;

    CHECK(kbd_auto_init(&st, &cfg, 255u, true), "init");
    /* Start bright -> stays off at 90 lux (between on=60 and off=120) */
    settle(&st, &hw, 200.0, 0u, false, false, 100);
    CHECK(hw == 0u, "off at 200 lux");
    settle(&st, &hw, 90.0, 0u, false, false, 200);
    CHECK(hw == 0u, "stays off at 90 lux (hysteresis)");

    /* Drop below on_lux (50 lux) -> turns on */
    settle(&st, &hw, 50.0, 0u, false, false, 200);
    CHECK(hw > 0u, "turns on below 60 lux");

    /* Rise back to 90 lux (below off_lux=120) -> stays lit */
    settle(&st, &hw, 90.0, 0u, false, false, 200);
    CHECK(hw > 0u, "stays lit at 90 lux (hysteresis)");

    /* Rise above off_lux (150 lux) -> turns off */
    settle(&st, &hw, 150.0, 0u, false, false, 200);
    CHECK(hw == 0u, "turns off above 120 lux");

    /* Deadband: tiny lux wiggle around settled level causes zero writes */
    settle(&st, &hw, 10.0, 0u, false, false, 200);
    for (i = 0; i < 10; i++) {
        out = run_step(&st, &hw, 0.25, true, (i % 2) ? 10.3 : 9.7, 0u, false,
                       false, false);
        CHECK(!out.write_needed, "deadband suppresses tiny lux jitter");
    }
}

/* K5 & K6: F5/F6 external override, slider manual set, 4x release, off-latch */
static void test_k5_k6_manual_override_and_off_latch(void)
{
    KBD_AUTO_CONFIG cfg = kbd_auto_default_config();
    KBD_AUTO_STATE st;
    uint32_t hw = 0u;
    KBD_AUTO_OUTPUT out;

    CHECK(kbd_auto_init(&st, &cfg, 255u, true), "init");
    settle(&st, &hw, 10.0, 0u, false, false, 150);
    CHECK(hw > 0u, "auto lit at 10 lux");

    /* External F6 press raises hardware level to 200 */
    hw = 200u;
    out = run_step(&st, &hw, 0.25, true, 10.0, 0u, false, false, false);
    CHECK(out.mode == KBD_AUTO_MODE_HOLD && !out.write_needed && hw == 200u,
          "external F6 enters hold without overwrite");

    /* 2x ambient change (10 -> 20 lux) keeps hold */
    settle(&st, &hw, 20.0, 0u, false, false, 150);
    CHECK(st.hold && hw == 200u, "hold survives 2x lux change");

    /* >4x ambient change (10 -> 50 lux -> >4x) releases hold */
    settle(&st, &hw, 50.0, 0u, false, false, 250);
    CHECK(!st.hold && hw < 100u, "hold releases after >4x lux change");

    /* Explicit UI slider set to 0 -> off_latch */
    hw = 0u;
    kbd_auto_manual_set(&st, 0u);
    CHECK(st.off_latch, "manual 0 sets off_latch");

    /* K6: off_latch survives dark room, 10x swing, idle cycle, display off/on */
    settle(&st, &hw, 0.5, 0u, false, false, 100);
    CHECK(hw == 0u && st.off_latch, "off_latch holds in dark room");
    settle(&st, &hw, 0.5, 40000u, false, true, 60);
    settle(&st, &hw, 0.5, 0u, false, false, 60);
    CHECK(hw == 0u && st.off_latch, "off_latch survives idle and display wake");

    /* Turning back on via F6 clears off_latch */
    hw = 32u;
    out = run_step(&st, &hw, 0.25, true, 0.5, 0u, false, false, false);
    CHECK(!st.off_latch && st.hold && hw == 32u,
          "F6 from off clears off_latch and holds 32");
}

/* K7: smooth fade and mid-fade target reversal */
static void test_k7_fade_and_reversal(void)
{
    KBD_AUTO_CONFIG cfg = kbd_auto_default_config();
    KBD_AUTO_STATE st;
    uint32_t hw = 0u;
    KBD_AUTO_OUTPUT out;
    int steps = 0;

    CHECK(kbd_auto_init(&st, &cfg, 255u, true), "init");
    /* First tick at 1 lux: target 128, step = 255 * 40 / 600 = 17 */
    out = run_step(&st, &hw, 0.25, true, 1.0, 0u, false, false, false);
    CHECK(out.write_needed && hw == 17u && out.want_fast_tick &&
              out.next_poll_ms == KBD_AUTO_FADE_TICK_MS,
          "first fade step is 17 with 40 ms fast tick");
    steps = 1;

    /* Mid-fade: step halfway up, then close lid -> reverses smoothly to 0 */
    while (hw < 68u && steps < 20) {
        out = run_step(&st, &hw, 0.04, true, 1.0, 0u, false, false, false);
        steps++;
    }
    CHECK(hw == 68u, "reached midpoint 68");

    out = run_step(&st, &hw, 0.04, true, 1.0, 0u, true, false, false);
    CHECK(out.write_needed && hw == 51u && out.want_fast_tick,
          "mid-fade reversal steps down cleanly");
    settle(&st, &hw, 1.0, 0u, true, false, 30);
    CHECK(hw == 0u, "reversed fade reaches 0 without underflow");
}

/* K8, K9, K10: idle fade-off, kernel keepalive, zero writes while idle */
static void test_k8_k9_k10_idle_and_keepalive(void)
{
    KBD_AUTO_CONFIG cfg = kbd_auto_default_config();
    KBD_AUTO_STATE st;
    uint32_t hw = 128u;
    KBD_AUTO_OUTPUT out;
    int keepalives = 0;
    int i;

    CHECK(kbd_auto_init(&st, &cfg, 255u, true), "init");
    settle(&st, &hw, 1.0, 0u, false, false, 100);
    CHECK(hw == 128u, "lit at 128");

    /* Active user for 25 s: keepalive fires periodically (~every 10 s) */
    for (i = 0; i < 100; i++) {
        out = run_step(&st, &hw, 0.25, true, 1.0, 500u, false, false, false);
        if (out.need_kernel_keepalive)
            keepalives++;
    }
    CHECK(keepalives >= 2 && keepalives <= 4,
          "kernel keepalive throttled while active and lit");

    /* Idle past 30 s -> fades smoothly to 0 */
    settle(&st, &hw, 1.0, 31000u, false, false, 40);
    CHECK(hw == 0u && st.dimmed && st.dim_shown, "faded to 0 on idle");

    /* K10: lux swings while dimmed produce ZERO writes and ZERO keepalives */
    for (i = 0; i < 60; i++) {
        double swing = (i % 2) ? 20.0 : 1.0;

        out = run_step(&st, &hw, 0.25, true, swing, 40000u + (uint32_t)(i * 250),
                       false, false, false);
        CHECK(!out.write_needed, "no brightness write while idle-dimmed");
        CHECK(!out.need_kernel_keepalive, "no kernel keepalive while idle-dimmed");
        CHECK(out.next_poll_ms == KBD_AUTO_IDLE_POLL_MS,
              "100 ms fast wake poll while idle-dimmed");
    }

    /* K8: first key/touch drops idle_ms -> immediate wake fade */
    out = run_step(&st, &hw, 0.1, true, 1.0, 50u, false, false, false);
    CHECK(out.write_needed && hw > 0u && out.mode == KBD_AUTO_MODE_AUTO,
          "first key wakes immediately from idle");
}

/* K11: display off >= 1 s and lid close darken while preserving hold */
static void test_k11_dark_preserves_hold(void)
{
    KBD_AUTO_CONFIG cfg = kbd_auto_default_config();
    KBD_AUTO_STATE st;
    uint32_t hw = 180u;
    KBD_AUTO_OUTPUT out;

    CHECK(kbd_auto_init(&st, &cfg, 255u, true), "init");
    (void)run_step(&st, &hw, 0.25, true, 10.0, 0u, false, false, false);
    hw = 180u;
    kbd_auto_manual_set(&st, 180u);

    /* Brief display off (< 1 s) does NOT darken */
    out = run_step(&st, &hw, 0.5, true, 10.0, 0u, false, true, false);
    CHECK(!out.write_needed && hw == 180u, "brief display blank ignored");

    /* Display off >= 1 s darkens */
    out = run_step(&st, &hw, 0.6, true, 10.0, 0u, false, true, false);
    CHECK(out.mode == KBD_AUTO_MODE_DARK && out.write_needed && hw < 180u,
          "display off >= 1 s starts darkening");
    settle(&st, &hw, 10.0, 0u, false, true, 40);
    CHECK(hw == 0u && st.hold, "darkened to 0 while keeping hold");

    /* Display wakes -> restores held 180 even with stale idle_ms */
    settle(&st, &hw, 10.0, 60000u, false, false, 40);
    CHECK(hw == 180u && st.hold, "display wake restores held level");
}

/* K12: write failure stops fast-fade and preserves written */
static void test_k12_write_failure(void)
{
    KBD_AUTO_CONFIG cfg = kbd_auto_default_config();
    KBD_AUTO_STATE st;
    KBD_AUTO_INPUT in;
    KBD_AUTO_OUTPUT out;

    CHECK(kbd_auto_init(&st, &cfg, 255u, true), "init");
    in.dt_s = 0.25;
    in.cur_brightness = 0u;
    in.has_lux = true;
    in.lux = 1.0;
    in.idle_ms = 0u;
    in.lid_closed = false;
    in.display_off = false;
    in.resumed = false;

    kbd_auto_step(&st, &in, &out);
    CHECK(out.write_needed && out.next_brightness == 17u, "wants 17");
    kbd_auto_commit_write(&st, false);
    CHECK(st.written == 0u, "failed write does not advance written");

    /* Next retry backs off to 250 ms instead of spinning at 40 ms */
    kbd_auto_step(&st, &in, &out);
    CHECK(out.write_needed && !out.want_fast_tick &&
              out.next_poll_ms == KBD_AUTO_TICK_MS,
          "retry backs off to normal tick");

    /* Recovery: commit succeeds and fast-fade resumes */
    kbd_auto_commit_write(&st, true);
    CHECK(st.written == 17u, "committed 17 on recovery");
    in.cur_brightness = 17u;
    kbd_auto_step(&st, &in, &out);
    CHECK(out.write_needed && out.next_brightness == 34u && out.want_fast_tick,
          "fast-fade resumes after recovery");
}

/* K13: no ALS sample at startup preserves boot brightness */
static void test_k13_waiting_als(void)
{
    KBD_AUTO_CONFIG cfg = kbd_auto_default_config();
    KBD_AUTO_STATE st;
    uint32_t hw = 128u;
    KBD_AUTO_OUTPUT out;

    CHECK(kbd_auto_init(&st, &cfg, 255u, true), "init");
    out = run_step(&st, &hw, 0.25, false, 0.0, 0u, false, false, false);
    CHECK(!out.write_needed && hw == 128u &&
              out.mode == KBD_AUTO_MODE_WAITING_ALS,
          "boot brightness preserved while waiting for ALS");

    /* First bright lux sample arrives -> fades down smoothly */
    settle(&st, &hw, 300.0, 0u, false, false, 40);
    CHECK(hw == 0u, "fades to 0 once bright ALS reading arrives");
}

/* K15: disable mid-fade stops writes; re-enable resumes cleanly */
static void test_k15_disable_enable(void)
{
    KBD_AUTO_CONFIG cfg = kbd_auto_default_config();
    KBD_AUTO_STATE st;
    uint32_t hw = 0u;
    KBD_AUTO_OUTPUT out;

    CHECK(kbd_auto_init(&st, &cfg, 255u, true), "init");
    out = run_step(&st, &hw, 0.25, true, 1.0, 0u, false, false, false);
    CHECK(hw == 17u, "mid-fade at 17");

    kbd_auto_set_enabled(&st, false);
    out = run_step(&st, &hw, 0.25, true, 1.0, 0u, false, false, false);
    CHECK(!out.write_needed && !out.want_fast_tick &&
              !out.need_kernel_keepalive && out.mode == KBD_AUTO_MODE_DISABLED,
          "disabled emits no writes or keepalives");
    CHECK(hw == 17u, "level frozen when disabled");

    kbd_auto_set_enabled(&st, true);
    settle(&st, &hw, 1.0, 0u, false, false, 40);
    CHECK(hw == 128u, "re-enabling completes fade to auto target");
}

/* K16: 32-bit GetLastInputInfo wraparound */
static void test_k16_tick_wrap(void)
{
    CHECK(kbd_auto_elapsed_ms_u32(0x00000200u, 0xFFFFFF00u) == 0x300u,
          "wraparound subtraction across UINT32_MAX");
    CHECK(kbd_auto_elapsed_ms_u32(1000u, 1000u) == 0u, "equal ticks == 0");
    CHECK(kbd_auto_elapsed_ms_u32(5000u, 1500u) == 3500u, "normal elapsed");
}

/* K18: the sensor is read less often than the controller steps */
static void test_k18_slow_sensor(void)
{
    KBD_AUTO_CONFIG cfg = kbd_auto_default_config();
    KBD_AUTO_STATE often;
    KBD_AUTO_STATE seldom;
    uint32_t hw_often = 0u;
    uint32_t hw_seldom = 0u;
    double a = 0.0;
    double b = 0.0;
    int i;

    (void)kbd_auto_init(&often, &cfg, 255u, true);
    (void)kbd_auto_init(&seldom, &cfg, 255u, true);
    (void)run_step(&often, &hw_often, 0.0, true, 400.0, 0u, false, false, false);
    (void)run_step(&seldom, &hw_seldom, 0.0, true, 400.0, 0u, false, false, false);

    /* One second in steps of a fade; only the last one brings a reading. */
    (void)run_step(&often, &hw_often, 1.0, true, 1.0, 0u, false, false, false);
    for (i = 0; i < 25; i++)
        (void)run_step(&seldom, &hw_seldom, 0.04, i == 24, 1.0, 0u, false,
                       false, false);
    CHECK(kbd_auto_smoothed_lux(&often, &a) && kbd_auto_smoothed_lux(&seldom, &b),
          "both have a light level");
    CHECK(fabs(log10(a) - log10(b)) < 0.001,
          "a reading counts for the time since the last one");

    /* A bad reading must not use up that time. */
    (void)run_step(&often, &hw_often, 1.0, true, 1.0, 0u, false, false, false);
    (void)run_step(&seldom, &hw_seldom, 0.5, true, -1.0, 0u, false, false, false);
    (void)run_step(&seldom, &hw_seldom, 0.5, true, 1.0, 0u, false, false, false);
    (void)kbd_auto_smoothed_lux(&often, &a);
    (void)kbd_auto_smoothed_lux(&seldom, &b);
    CHECK(fabs(log10(a) - log10(b)) < 0.001, "a bad reading takes no time away");
}

/* K19: closing the program must not leave the keyboard dark */
static void test_k19_release_level(void)
{
    KBD_AUTO_CONFIG cfg = kbd_auto_default_config();
    KBD_AUTO_STATE st;
    uint32_t hw = 0u;
    uint32_t level = 999u;

    (void)kbd_auto_init(&st, &cfg, 255u, true);
    CHECK(!kbd_auto_release_level(&st, &level), "nothing to put back at the start");
    settle(&st, &hw, 1.0, 0u, false, false, 60);
    CHECK(hw == 128u && !kbd_auto_release_level(&st, &level),
          "a lit keyboard is left alone");

    settle(&st, &hw, 1.0, 40000u, false, false, 60);
    CHECK(hw == 0u, "dimmed while idle");
    CHECK(kbd_auto_release_level(&st, &level) && level == 128u,
          "idle: back to the automatic level");

    settle(&st, &hw, 1.0, 0u, false, false, 60);
    kbd_auto_manual_set(&st, 200u);
    hw = 200u;
    settle(&st, &hw, 1.0, 40000u, false, false, 60);
    CHECK(hw == 0u && kbd_auto_release_level(&st, &level) && level == 200u,
          "idle: back to the level the user set");

    kbd_auto_manual_set(&st, 0u);
    hw = 0u;
    settle(&st, &hw, 1.0, 40000u, false, false, 20);
    CHECK(!kbd_auto_release_level(&st, &level), "switched off by the user stays off");

    kbd_auto_set_enabled(&st, false);
    CHECK(!kbd_auto_release_level(&st, &level), "automatic control off: nothing");
    CHECK(!kbd_auto_release_level(NULL, &level) &&
              !kbd_auto_release_level(&st, NULL), "NULL is refused");
}

/* K21: off and staying off asks for a slow step; anything else does not */
static void test_k21_rest_poll(void)
{
    KBD_AUTO_CONFIG cfg = kbd_auto_default_config();
    KBD_AUTO_STATE st;
    KBD_AUTO_OUTPUT out;
    uint32_t hw = 0u;

    (void)kbd_auto_init(&st, &cfg, 255u, true);
    settle(&st, &hw, 1.0, 0u, false, false, 60);
    out = run_step(&st, &hw, 0.25, true, 1.0, 300u, false, false, false);
    CHECK(hw > 0u && out.next_poll_ms == KBD_AUTO_TICK_MS, "lit: normal step");

    settle(&st, &hw, 1.0, 0u, true, false, 60);
    out = run_step(&st, &hw, 0.25, false, 0.0, 0u, true, false, false);
    CHECK(hw == 0u && out.mode == KBD_AUTO_MODE_DARK && !out.write_needed &&
              out.next_poll_ms == KBD_AUTO_REST_POLL_MS, "dark: slow step");
    out = run_step(&st, &hw, 1.0, true, 1.0, 0u, false, false, false);
    CHECK(out.write_needed && out.next_poll_ms == KBD_AUTO_FADE_TICK_MS,
          "lid open: fades at once");

    kbd_auto_manual_set(&st, 0u);
    hw = 0u;
    out = run_step(&st, &hw, 0.25, true, 1.0, 300u, false, false, false);
    CHECK(out.mode == KBD_AUTO_MODE_OFF_LATCH &&
              out.next_poll_ms == KBD_AUTO_REST_POLL_MS, "switched off: slow step");
}

/* K22: a light that was on comes back after dark between on_lux and off_lux */
static void test_k22_lit_across_dark(void)
{
    KBD_AUTO_CONFIG cfg = kbd_auto_default_config();
    KBD_AUTO_STATE st;
    KBD_AUTO_INPUT in;
    KBD_AUTO_OUTPUT out;
    uint32_t hw = 0u, before, level = 999u;

    (void)kbd_auto_init(&st, &cfg, 255u, true);
    settle(&st, &hw, 30.0, 0u, false, false, 100);
    settle(&st, &hw, 90.0, 0u, false, false, 100);
    before = hw;
    CHECK(before > 0u, "on below on_lux stays on at 90 lx");
    settle(&st, &hw, 90.0, 0u, true, false, 60);
    CHECK(hw == 0u, "lid closed: dark");
    CHECK(kbd_auto_release_level(&st, &level) && level > 0u, "closing puts the light back");

    /* The first write after the dark fails; the next one must still be asked for. */
    memset(&in, 0, sizeof(in));
    in.dt_s = 0.25;
    in.has_lux = true;
    in.lux = 90.0;
    kbd_auto_step(&st, &in, &out);
    CHECK(out.write_needed, "asks for the light");
    kbd_auto_commit_write(&st, false);
    settle(&st, &hw, 90.0, 0u, false, false, 60);
    CHECK(hw > 0u && hw + st.deadband > before && hw < before + st.deadband,
          "lid open: the light is back");

    /* The same through an idle dim: dimmed counts as on. */
    settle(&st, &hw, 90.0, 40000u, false, false, 60);
    CHECK(hw == 0u && st.dimmed, "idle: dimmed");
    settle(&st, &hw, 90.0, 40000u, false, true, 60);
    settle(&st, &hw, 90.0, 0u, false, false, 60);
    CHECK(hw > 0u && hw + st.deadband > before && hw < before + st.deadband,
          "display off after idle, then on: the light is back");

    /* And a light that was off stays off. */
    settle(&st, &hw, 300.0, 0u, false, false, 100);
    settle(&st, &hw, 90.0, 0u, false, false, 100);
    CHECK(hw == 0u, "off above off_lux stays off at 90 lx");
    settle(&st, &hw, 90.0, 0u, true, false, 60);
    CHECK(!kbd_auto_release_level(&st, &level), "nothing to put back");
    settle(&st, &hw, 90.0, 0u, false, false, 60);
    CHECK(hw == 0u, "off before the dark: off after it");
}

/* K23: no sensor reading at all: idle and dark still give the light back */
static void test_k23_no_sensor(void)
{
    KBD_AUTO_CONFIG cfg = kbd_auto_default_config();
    KBD_AUTO_STATE st;
    uint32_t hw = 140u, level = 999u;
    int i;

    (void)kbd_auto_init(&st, &cfg, 255u, true);
    for (i = 0; i < 40; i++)
        (void)run_step(&st, &hw, 0.25, false, 0.0, 40000u, false, false, false);
    CHECK(hw == 0u && st.dimmed, "idle: dimmed");
    CHECK(kbd_auto_release_level(&st, &level) && level == 140u, "closing puts it back");
    for (i = 0; i < 40; i++)
        (void)run_step(&st, &hw, 0.25, false, 0.0, 300u, false, false, false);
    CHECK(hw == 140u, "input: the light is back");
    for (i = 0; i < 40; i++)
        (void)run_step(&st, &hw, 0.25, false, 0.0, 300u, true, false, false);
    CHECK(hw == 0u, "lid closed: dark");
    for (i = 0; i < 40; i++)
        (void)run_step(&st, &hw, 0.25, false, 0.0, 300u, false, false, false);
    CHECK(hw == 140u, "lid open: the light is back");
}

/* K24: steady input after a wake (idle time 0 at every step) is not idle */
static void test_k24_steady_input_after_wake(void)
{
    KBD_AUTO_CONFIG cfg = kbd_auto_default_config();
    KBD_AUTO_STATE st;
    uint32_t hw = 0u;
    int i;

    (void)kbd_auto_init(&st, &cfg, 255u, true);
    settle(&st, &hw, 1.0, 0u, false, false, 60);
    (void)run_step(&st, &hw, 0.25, true, 1.0, 0u, false, false, true);
    for (i = 0; i < 200; i++)
        (void)run_step(&st, &hw, 0.25, true, 1.0, 0u, false, false, false);
    CHECK(hw == 128u && !st.dimmed, "50 s of typing after a wake keep the light on");
}

int main(void)
{
    test_k1_config_and_bounds();
    test_k2_bad_lux();
    test_k3_time_anomalies();
    test_k4_hysteresis_and_deadband();
    test_k5_k6_manual_override_and_off_latch();
    test_k7_fade_and_reversal();
    test_k8_k9_k10_idle_and_keepalive();
    test_k11_dark_preserves_hold();
    test_k12_write_failure();
    test_k13_waiting_als();
    test_k15_disable_enable();
    test_k16_tick_wrap();
    test_k18_slow_sensor();
    test_k19_release_level();
    test_k21_rest_poll();
    test_k22_lit_across_dark();
    test_k23_no_sensor();
    test_k24_steady_input_after_wake();

    if (g_failures != 0) {
        fprintf(stderr, "KbdAutoLightCore: %d FAILED\n", g_failures);
        return 1;
    }
    puts("KbdAutoLightCore: all tests passed");
    return 0;
}
