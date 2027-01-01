/* SPDX-License-Identifier: MIT */
/*
 * Host tests for AppleSpeakerSafetyCore -- the voice-coil thermal model and
 * the fail-closed supervisor.
 *
 * These are not "does it compile" tests.  Two things are being pinned:
 *
 *   1. The arithmetic agrees with a double-precision reference implementation
 *      of speakersafetyd's model to within a tolerance far tighter than the
 *      protection needs.  The driver runs the fixed-point version because it
 *      executes in kernel mode; the reference here uses <math.h> freely.
 *
 *   2. Every path out of the supervisor that is not "keep the amplifiers
 *      clamped" requires positive evidence.  If a future change makes any of
 *      these open by default, the test fails.
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../AppleSpeakerSafetyCore.h"
#include "../AppleTas2764Core.h"

/* -std=c11 hides the POSIX M_PI, and this file only needs it for test signals. */
#define NTASI_TEST_PI 3.14159265358979323846

static int failures;

#define check(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            failures++;                                                                  \
        }                                                                                \
    } while (0)

static double fx_to_double(ntasi_fx_t v)
{
    return (double)v / 4294967296.0;
}

static ntasi_fx_t fx_from_double(double v)
{
    return (ntasi_fx_t)llround(v * 4294967296.0);
}

static bool close_to(double a, double b, double tol)
{
    double d = a - b;
    return (d < 0 ? -d : d) <= tol;
}

/* ------------------------------------------------------------ fixed point */

static void test_fx_basics(void)
{
    check(NTASI_FX_ONE == 4294967296LL);
    check(ntasi_fx_from_int(1) == NTASI_FX_ONE);
    check(ntasi_fx_from_int(-3) == -3 * NTASI_FX_ONE);
    check(ntasi_fx_from_milli(1000) == NTASI_FX_ONE);
    check(ntasi_fx_from_milli(-1000) == -NTASI_FX_ONE);
    check(ntasi_fx_to_milli(ntasi_fx_from_milli(28090)) == 28090);
    check(ntasi_fx_to_milli(ntasi_fx_from_milli(-1234)) == -1234);

    /* Multiplication, including the signs and the 128-bit path. */
    check(ntasi_fx_mul(ntasi_fx_from_int(3), ntasi_fx_from_int(4)) ==
          ntasi_fx_from_int(12));
    check(ntasi_fx_mul(ntasi_fx_from_int(-3), ntasi_fx_from_int(4)) ==
          ntasi_fx_from_int(-12));
    check(ntasi_fx_mul(ntasi_fx_from_int(-3), ntasi_fx_from_int(-4)) ==
          ntasi_fx_from_int(12));
    check(ntasi_fx_mul(NTASI_FX_ONE / 2, NTASI_FX_ONE / 2) == NTASI_FX_ONE / 4);

    /* A product that would overflow a naive 64-bit implementation:
     * 50 W * 28.09 degC/W is only 1404, but 50<<32 * 28.09<<32 is 2.6e22. */
    check(close_to(fx_to_double(ntasi_fx_mul(ntasi_fx_from_int(50),
                                             ntasi_fx_from_milli(28090))),
                   1404.5, 1e-6));

    /* Saturation instead of wrap. */
    check(ntasi_fx_mul(NTASI_FX_MAX, ntasi_fx_from_int(2)) == NTASI_FX_MAX);
    check(ntasi_fx_mul(NTASI_FX_MAX, ntasi_fx_from_int(-2)) == NTASI_FX_MIN);

    /* Division. */
    check(ntasi_fx_div(ntasi_fx_from_int(12), ntasi_fx_from_int(4)) ==
          ntasi_fx_from_int(3));
    check(ntasi_fx_div(ntasi_fx_from_int(1), ntasi_fx_from_int(-2)) ==
          -NTASI_FX_ONE / 2);
    check(ntasi_fx_div(ntasi_fx_from_int(1), 0) == 0);
    check(close_to(fx_to_double(ntasi_fx_div(NTASI_FX_ONE,
                                             ntasi_fx_from_int(48000))),
                   1.0 / 48000.0, 1e-9));
}

static void test_fx_log10(void)
{
    static const double points[] = {
        1e-6, 1e-3, 0.032531, 0.5, 1.0, 2.3032, 10.0, 44.25, 1000.0, 1e6,
    };
    size_t i;

    for (i = 0; i < sizeof(points) / sizeof(points[0]); i++) {
        double got = fx_to_double(ntasi_fx_log10(fx_from_double(points[i])));
        check(close_to(got, log10(points[i]), 5e-4));
    }
    /* Non-positive input is defined to return 0 rather than trapping. */
    check(ntasi_fx_log10(0) == 0);
    check(ntasi_fx_log10(-NTASI_FX_ONE) == 0);
}

/* -------------------------------------------------- the machine constants */

static void test_j414s_constants(void)
{
    const struct ntasi_spksafe_globals *g = &ntasi_spksafe_j414s_globals;
    unsigned int i;

    /* conf/apple/j314.conf [Globals].  j414.conf is a symlink to it. */
    check(g->t_ambient_mdeg == 50000);
    check(g->t_hysteresis_mdeg == 5000);
    check(g->t_window_mdeg == 20000);
    check(g->channels == 12u);
    check(g->period == 4096u);
    check(g->visense_pcm == 2u);

    /* Six speakers, twelve sense channels, each channel used exactly once. */
    {
        int used[12];
        memset(used, 0, sizeof(used));
        for (i = 0; i < NTASI_SPKSAFE_SPEAKER_COUNT; i++) {
            const struct ntasi_spksafe_speaker_cfg *c = &ntasi_spksafe_j414s_speakers[i];
            check(c->is_chan < 12u && c->vs_chan < 12u);
            used[c->is_chan]++;
            used[c->vs_chan]++;
            check(c->t_limit_mdeg == 140000);
            check(c->t_headroom_mdeg == 10000);
            check(c->z_nominal_mohm == 3200);
            check(c->is_scale_milli == 3750);
            check(c->vs_scale_milli == 14000);
            check(c->group < NTASI_SPKSAFE_GROUP_COUNT);
        }
        for (i = 0; i < 12u; i++) {
            check(used[i] == 1);
        }
    }

    /* Woofers and tweeters must not have been transcribed into each other:
     * a tweeter's coil time constant is shorter and its thermal resistance
     * higher, which is exactly why letting one see low frequencies is
     * dangerous. */
    {
        const struct ntasi_spksafe_speaker_cfg *w =
            &ntasi_spksafe_j414s_speakers[NTASI_SPKSAFE_LEFT_WOOFER_1];
        const struct ntasi_spksafe_speaker_cfg *t =
            &ntasi_spksafe_j414s_speakers[NTASI_SPKSAFE_LEFT_TWEETER];
        check(w->tr_coil_mdeg_per_w == 28090 && w->tr_magnet_mdeg_per_w == 34430);
        check(w->tau_coil_ms == 3050 && w->tau_magnet_ms == 192450);
        check(w->group == 1u);
        check(t->tr_coil_mdeg_per_w == 34500 && t->tr_magnet_mdeg_per_w == 48200);
        check(t->tau_coil_ms == 2310 && t->tau_magnet_ms == 61400);
        check(t->group == 0u);
        check(t->tau_coil_ms < w->tau_coil_ms);
        check(t->tr_coil_mdeg_per_w > w->tr_coil_mdeg_per_w);
    }

    /* The is_chan/vs_chan map is imon_slot/2 and vmon_slot/2 from the device
     * tree.  Two unrelated sources; if either is edited they must still
     * agree. */
    for (i = 0; i < NTASI_SPKSAFE_SPEAKER_COUNT; i++) {
        const struct ntasi_tas2764_amp_desc *amp = NULL;
        const struct ntasi_spksafe_speaker_cfg *c = &ntasi_spksafe_j414s_speakers[i];
        unsigned int j;

        for (j = 0; j < NTASI_TAS2764_J414S_AMP_COUNT; j++) {
            if (strcmp(ntasi_tas2764_j414s_amps[j].name, c->name) == 0) {
                amp = &ntasi_tas2764_j414s_amps[j];
                break;
            }
        }
        check(amp != NULL);
        if (amp != NULL) {
            check(amp->imon_slot / 2u == c->is_chan);
            check(amp->vmon_slot / 2u == c->vs_chan);
        }
    }

    /* The gain the model assumes is the gain the clamp enforces:
     * field 15 -> 11.0 + 15*0.5 == 18.5 dBV. */
    check(NTASI_SPKSAFE_AMP_GAIN_MDBV == 18500);
    check(11000 + (int)NTASI_TAS2764_AMP_GAIN_MAX * 500 == NTASI_SPKSAFE_AMP_GAIN_MDBV);
}

/* ------------------------------------------------------- the thermal model */

/* Reference implementation, straight from speakersafetyd's types.rs, in
 * double precision.  The fixed-point core must track it. */
struct ref_state {
    double t_coil, t_magnet, t_coil_hyst, t_magnet_hyst, min_gain;
};

static void ref_init(struct ref_state *r, const struct ntasi_spksafe_speaker_cfg *c,
                     const struct ntasi_spksafe_globals *g, double amp_gain_dbv,
                     bool assume_hot)
{
    double t_ambient = g->t_ambient_mdeg / 1000.0;
    double t_limit = c->t_limit_mdeg / 1000.0;
    double tr_coil = c->tr_coil_mdeg_per_w / 1000.0;
    double tr_magnet = c->tr_magnet_mdeg_per_w / 1000.0;
    double z_nominal = c->z_nominal_mohm / 1000.0;
    double max_dt, max_pwr, peak_pwr;

    r->t_coil = assume_hot ? t_limit : (t_limit - g->t_window_mdeg / 1000.0 - 1.0);
    r->t_magnet = t_ambient + (r->t_coil - t_ambient) * (tr_magnet / (tr_magnet + tr_coil));
    r->t_coil_hyst = 0.0;
    r->t_magnet_hyst = 0.0;

    max_dt = t_limit - t_ambient;
    max_pwr = max_dt / (tr_magnet + tr_coil);
    peak_pwr = pow(10.0, amp_gain_dbv / 10.0) / z_nominal * 2.0;
    r->min_gain = log10(max_pwr / peak_pwr) * 10.0;
    if (r->min_gain > 0.0) {
        r->min_gain = 0.0;
    }
}

static double ref_run(struct ref_state *r, const struct ntasi_spksafe_speaker_cfg *c,
                      const struct ntasi_spksafe_globals *g, const int16_t *frames,
                      size_t frame_count, double sample_rate)
{
    double step = 1.0 / sample_rate;
    double a_coil = step / (c->tau_coil_ms / 1000.0 + step);
    double a_magnet = step / (c->tau_magnet_ms / 1000.0 + step);
    double tr_coil = c->tr_coil_mdeg_per_w / 1000.0;
    double tr_magnet = c->tr_magnet_mdeg_per_w / 1000.0;
    double t_ambient = g->t_ambient_mdeg / 1000.0;
    double t_limit = c->t_limit_mdeg / 1000.0;
    double t_window = g->t_window_mdeg / 1000.0;
    double hyst = g->t_hysteresis_mdeg / 1000.0;
    double temp, reduction, gain;
    size_t f;

    for (f = 0; f < frame_count; f++) {
        const int16_t *fr = &frames[f * g->channels];
        double v = (double)fr[c->vs_chan] / 32768.0 * (c->vs_scale_milli / 1000.0);
        double i = (double)fr[c->is_chan] / 32768.0 * (c->is_scale_milli / 1000.0);
        double p = v * i;
        double t_coil_target = r->t_magnet + p * tr_coil;
        double t_magnet_target = t_ambient + p * tr_magnet;

        r->t_coil = t_coil_target * a_coil + r->t_coil * (1.0 - a_coil);
        r->t_magnet = t_magnet_target * a_magnet + r->t_magnet * (1.0 - a_magnet);
    }

    r->t_coil_hyst = fmin(fmax(r->t_coil_hyst, r->t_coil), r->t_coil + hyst);
    r->t_magnet_hyst = fmin(fmax(r->t_magnet_hyst, r->t_magnet), r->t_magnet + hyst);

    temp = fmax(r->t_coil_hyst, r->t_magnet_hyst);
    reduction = (temp - (t_limit - t_window)) / t_window;
    if (reduction < 0.0) {
        reduction = 0.0;
    }
    gain = r->min_gain * reduction;
    if (gain > -0.01) {
        gain = 0.0;
    }
    return gain;
}

/* Fill one block with a sine of the given peak current and voltage, in phase,
 * for one speaker; all other channels zero. */
static void fill_block(int16_t *buf, size_t frames, unsigned int channels,
                       const struct ntasi_spksafe_speaker_cfg *c, double i_peak_a,
                       double v_peak_v, double cycles)
{
    size_t f;

    memset(buf, 0, frames * channels * sizeof(int16_t));
    for (f = 0; f < frames; f++) {
        double phase = 2.0 * NTASI_TEST_PI * cycles * (double)f / (double)frames;
        double s = sin(phase);
        double i_norm = i_peak_a / (c->is_scale_milli / 1000.0) * s;
        double v_norm = v_peak_v / (c->vs_scale_milli / 1000.0) * s;
        long iv = lround(i_norm * 32767.0);
        long vv = lround(v_norm * 32767.0);

        if (iv > 32767) { iv = 32767; }
        if (iv < -32768) { iv = -32768; }
        if (vv > 32767) { vv = 32767; }
        if (vv < -32768) { vv = -32768; }
        buf[f * channels + c->is_chan] = (int16_t)iv;
        buf[f * channels + c->vs_chan] = (int16_t)vv;
    }
}

static void test_16_inch_speakers(void)
{
    const struct ntasi_spksafe_speaker_cfg *small = ntasi_spksafe_j414s_speakers;
    const struct ntasi_spksafe_speaker_cfg *large = ntasi_spksafe_j316_speakers;
    const struct ntasi_spksafe_globals *g = &ntasi_spksafe_j414s_globals;
    struct ntasi_spksafe_supervisor sup;
    unsigned int i;
    int16_t *buf;

    /* conf/apple/j316.conf.  The slots and scales are the 14" ones. */
    for (i = 0; i < NTASI_SPKSAFE_SPEAKER_COUNT; i++) {
        const struct ntasi_spksafe_speaker_cfg *c = &large[i];
        bool tweeter = i == NTASI_SPKSAFE_LEFT_TWEETER || i == NTASI_SPKSAFE_RIGHT_TWEETER;

        check(strcmp(c->name, small[i].name) == 0);
        check(c->group == small[i].group);
        check(c->is_chan == small[i].is_chan && c->vs_chan == small[i].vs_chan);
        check(c->is_scale_milli == small[i].is_scale_milli);
        check(c->vs_scale_milli == small[i].vs_scale_milli);
        check(c->t_limit_mdeg == 140000 && c->t_headroom_mdeg == 10000);
        check(c->z_nominal_mohm == 3600);
        check(c->tr_coil_mdeg_per_w == (tweeter ? 45000 : 23000));
        check(c->tr_magnet_mdeg_per_w == (tweeter ? 50000 : 40000));
        check(c->tau_coil_ms == (tweeter ? 1300 : 5600));
        check(c->tau_magnet_ms == (tweeter ? 73260 : 197250));
    }

    /* From a hot start, this block takes a 16" tweeter past its headroom but
     * not a 14" one: with the wrong set the trip would be missed. */
    buf = malloc(g->period * g->channels * sizeof(*buf));
    check(buf != NULL);
    if (buf == NULL) {
        return;
    }
    fill_block(buf, g->period, g->channels, &large[NTASI_SPKSAFE_LEFT_TWEETER],
               2.0, 6.0, 64.0);
    ntasi_spksafe_supervisor_init(&sup, g, small, NTASI_TAS2764_DVC_LOCKED, true, 0u);
    ntasi_spksafe_supervisor_on_sense_block(&sup, 1u, buf, g->period, 48000u);
    check(!sup.tripped);
    ntasi_spksafe_supervisor_init(&sup, g, large, NTASI_TAS2764_DVC_LOCKED, true, 0u);
    ntasi_spksafe_supervisor_on_sense_block(&sup, 1u, buf, g->period, 48000u);
    check(sup.tripped && (sup.trip_mask & NTASI_SPKSAFE_TRIP_OVER_LIMIT) != 0u);
    check(sup.trip_speaker == NTASI_SPKSAFE_LEFT_TWEETER);
    free(buf);
}

static void test_min_gain_matches_reference(void)
{
    unsigned int i;

    for (i = 0; i < 2u * NTASI_SPKSAFE_SPEAKER_COUNT; i++) {
        const struct ntasi_spksafe_speaker_cfg *c =
            i < NTASI_SPKSAFE_SPEAKER_COUNT
                ? &ntasi_spksafe_j414s_speakers[i]
                : &ntasi_spksafe_j316_speakers[i - NTASI_SPKSAFE_SPEAKER_COUNT];
        struct ntasi_spksafe_speaker_state s;
        struct ref_state r;

        check(ntasi_spksafe_speaker_init(&s, c, &ntasi_spksafe_j414s_globals,
                                         NTASI_SPKSAFE_AMP_GAIN_MDBV,
                                         true) == NTASI_SPKSAFE_OK);
        ref_init(&r, c, &ntasi_spksafe_j414s_globals, 18.5, true);
        check(close_to(fx_to_double(s.min_gain_db), r.min_gain, 0.01));
        check(s.min_gain_db < 0);
        check(close_to(fx_to_double(s.t_coil), r.t_coil, 0.001));
        check(close_to(fx_to_double(s.t_magnet), r.t_magnet, 0.01));
    }

    /* Pin the woofer number so a silent regression in log10 or the algebraic
     * rewrite of peak_pwr is caught: -14.88 dB. */
    {
        struct ntasi_spksafe_speaker_state s;
        check(ntasi_spksafe_speaker_init(
                  &s, &ntasi_spksafe_j414s_speakers[NTASI_SPKSAFE_LEFT_WOOFER_1],
                  &ntasi_spksafe_j414s_globals, NTASI_SPKSAFE_AMP_GAIN_MDBV,
                  true) == NTASI_SPKSAFE_OK);
        check(close_to(fx_to_double(s.min_gain_db), -14.876, 0.02));
    }
}

static void test_model_tracks_reference(void)
{
    const struct ntasi_spksafe_globals *g = &ntasi_spksafe_j414s_globals;
    const struct ntasi_spksafe_speaker_cfg *c =
        &ntasi_spksafe_j414s_speakers[NTASI_SPKSAFE_LEFT_WOOFER_1];
    struct ntasi_spksafe_speaker_state s;
    struct ref_state r;
    int16_t *buf = malloc(g->period * g->channels * sizeof(int16_t));
    unsigned int block;

    check(buf != NULL);
    if (buf == NULL) {
        return;
    }
    /* Start cool so the ramp is visible. */
    check(ntasi_spksafe_speaker_init(&s, c, g, NTASI_SPKSAFE_AMP_GAIN_MDBV,
                                     false) == NTASI_SPKSAFE_OK);
    ref_init(&r, c, g, 18.5, false);

    /*
     * 1 A / 3 V peak in phase: 1.5 W mean.  Chosen so the coil settles around
     * 130 degC -- inside the 20 degC ramp-down window, so the gain law is
     * exercised, but below t_limit + t_headroom so the block does not trip.
     */
    fill_block(buf, g->period, g->channels, c, 1.0, 3.0, 64.0);

    for (block = 0; block < 200u; block++) {
        ntasi_fx_t gain = 0;
        double ref_gain;
        enum ntasi_spksafe_status st =
            ntasi_spksafe_run_block(&s, c, g, buf, g->period, 48000u, &gain);
        ref_gain = ref_run(&r, c, g, buf, g->period, 48000.0);

        check(st == NTASI_SPKSAFE_OK);
        if (st != NTASI_SPKSAFE_OK) {
            break;
        }
        /* 0.05 degC over 200 blocks (17 s of modelled audio) is far below any
         * temperature that matters. */
        check(close_to(fx_to_double(s.t_coil), r.t_coil, 0.05));
        check(close_to(fx_to_double(s.t_magnet), r.t_magnet, 0.05));
        check(close_to(fx_to_double(gain), ref_gain, 0.05));
    }

    /* Sustained 6 W must have heated the coil well past ambient and produced a
     * real reduction -- if this ever reads "nominal", the model is not
     * working and the test is worthless. */
    check(fx_to_double(s.t_coil) > 60.0);
    check(fx_to_double(s.gain_db) < -0.5);
    free(buf);
}

static void test_silence_does_not_reduce(void)
{
    const struct ntasi_spksafe_globals *g = &ntasi_spksafe_j414s_globals;
    const struct ntasi_spksafe_speaker_cfg *c =
        &ntasi_spksafe_j414s_speakers[NTASI_SPKSAFE_LEFT_TWEETER];
    struct ntasi_spksafe_speaker_state s;
    int16_t *buf = calloc(g->period * g->channels, sizeof(int16_t));
    ntasi_fx_t gain = 0;
    unsigned int block;

    check(buf != NULL);
    if (buf == NULL) {
        return;
    }
    check(ntasi_spksafe_speaker_init(&s, c, g, NTASI_SPKSAFE_AMP_GAIN_MDBV,
                                     false) == NTASI_SPKSAFE_OK);
    for (block = 0; block < 50u; block++) {
        check(ntasi_spksafe_run_block(&s, c, g, buf, g->period, 48000u, &gain) ==
              NTASI_SPKSAFE_OK);
    }
    /* Cool speaker, no signal: no reduction at all. */
    check(gain == 0);
    /*
     * And digital silence must NOT look like a dead sense path.  Both V and I
     * are zero, which is exactly what playing silence produces; counting that
     * as suspicious would trip the protection during any quiet passage.
     */
    check(s.quiet_blocks == 0u);
    /* Silence also proves nothing about the sensors. */
    check(!s.sense_ever_live);
    free(buf);
}

static void test_overheat_is_reported(void)
{
    const struct ntasi_spksafe_globals *g = &ntasi_spksafe_j414s_globals;
    const struct ntasi_spksafe_speaker_cfg *c =
        &ntasi_spksafe_j414s_speakers[NTASI_SPKSAFE_LEFT_TWEETER];
    struct ntasi_spksafe_speaker_state s;
    int16_t *buf = malloc(g->period * g->channels * sizeof(int16_t));
    unsigned int block;
    bool saw_over_limit = false;

    check(buf != NULL);
    if (buf == NULL) {
        return;
    }
    check(ntasi_spksafe_speaker_init(&s, c, g, NTASI_SPKSAFE_AMP_GAIN_MDBV,
                                     true) == NTASI_SPKSAFE_OK);
    /* Full-scale I and V in phase: the worst case the sense stream can encode,
     * 3.75 A * 14 V. */
    fill_block(buf, g->period, g->channels, c, 3.75, 14.0, 16.0);

    for (block = 0; block < 400u && !saw_over_limit; block++) {
        ntasi_fx_t gain = 0;
        enum ntasi_spksafe_status st =
            ntasi_spksafe_run_block(&s, c, g, buf, g->period, 48000u, &gain);
        if (st == NTASI_SPKSAFE_ERR_OVER_LIMIT) {
            saw_over_limit = true;
            /* On error the caller is handed maximum reduction, not the
             * computed gain -- a caller that ignores the status still gets the
             * conservative answer. */
            check(gain == s.min_gain_db);
        }
    }
    check(saw_over_limit);
    free(buf);
}

static void test_negative_power_is_rejected(void)
{
    const struct ntasi_spksafe_globals *g = &ntasi_spksafe_j414s_globals;
    const struct ntasi_spksafe_speaker_cfg *c =
        &ntasi_spksafe_j414s_speakers[NTASI_SPKSAFE_RIGHT_WOOFER_1];
    struct ntasi_spksafe_speaker_state s;
    int16_t *buf = malloc(g->period * g->channels * sizeof(int16_t));
    ntasi_fx_t gain = 0;
    size_t f;

    check(buf != NULL);
    if (buf == NULL) {
        return;
    }
    check(ntasi_spksafe_speaker_init(&s, c, g, NTASI_SPKSAFE_AMP_GAIN_MDBV,
                                     false) == NTASI_SPKSAFE_OK);
    /* I and V exactly out of phase: physically impossible for a real driver,
     * and the signature of swapped or mis-slotted sense channels. */
    memset(buf, 0, g->period * g->channels * sizeof(int16_t));
    for (f = 0; f < g->period; f++) {
        buf[f * g->channels + c->is_chan] = 8000;
        buf[f * g->channels + c->vs_chan] = -8000;
    }
    check(ntasi_spksafe_run_block(&s, c, g, buf, g->period, 48000u, &gain) ==
          NTASI_SPKSAFE_ERR_BAD_SENSE);
    check(gain == s.min_gain_db);
    free(buf);
}

static void test_idle_is_conservative(void)
{
    const struct ntasi_spksafe_globals *g = &ntasi_spksafe_j414s_globals;
    const struct ntasi_spksafe_speaker_cfg *c =
        &ntasi_spksafe_j414s_speakers[NTASI_SPKSAFE_LEFT_WOOFER_1];
    struct ntasi_spksafe_speaker_state s;
    double t0, t1;

    check(ntasi_spksafe_speaker_init(&s, c, g, NTASI_SPKSAFE_AMP_GAIN_MDBV,
                                     true) == NTASI_SPKSAFE_OK);
    t0 = fx_to_double(s.t_coil);
    ntasi_spksafe_idle(&s, c, g, 5000000u); /* 5 s */
    t1 = fx_to_double(s.t_coil);

    /* It must cool... */
    check(t1 < t0);
    /* ...but never below ambient, and never faster than the true exponential.
     * exact = ambient + (t0-ambient)*exp(-5/3.05) is the floor we must stay
     * above, because under-estimating temperature is the dangerous direction.
     * The coil relaxes toward the magnet, not ambient, so compare against the
     * magnet-referenced exponential. */
    check(t1 >= 50.0);
    {
        double magnet = fx_to_double(s.t_magnet);
        double exact = magnet + (t0 - magnet) * exp(-5.0 / 3.05);
        check(t1 >= exact - 1e-6);
    }
    /* A zero or absurd interval must not corrupt the state. */
    ntasi_spksafe_idle(&s, c, g, 0u);
    check(close_to(fx_to_double(s.t_coil), t1, 1e-9));
    ntasi_spksafe_idle(&s, c, g, UINT64_MAX);
    check(fx_to_double(s.t_coil) >= 49.9);
}

/* ------------------------------------------------------- gain -> register */

static void test_gain_to_dvc(void)
{
    /* No reduction leaves the base value alone. */
    check(ntasi_spksafe_gain_to_dvc(0, 40) == 40);
    check(ntasi_spksafe_gain_to_dvc(ntasi_fx_from_milli(500), 40) == 40);

    /* 0.5 dB per step, rounded up so we never under-attenuate. */
    check(ntasi_spksafe_gain_to_dvc(-ntasi_fx_from_int(1), 40) == 42);
    check(ntasi_spksafe_gain_to_dvc(-ntasi_fx_from_milli(500), 40) == 41);
    check(ntasi_spksafe_gain_to_dvc(-ntasi_fx_from_milli(100), 40) == 41);
    check(ntasi_spksafe_gain_to_dvc(-ntasi_fx_from_int(10), 40) == 60);

    /* Saturates at the chip maximum instead of wrapping to something loud. */
    check(ntasi_spksafe_gain_to_dvc(-ntasi_fx_from_int(200), 40) ==
          NTASI_TAS2764_DVC_CHIP_MAX);
    check(ntasi_spksafe_gain_to_dvc(-ntasi_fx_from_int(1),
                                    NTASI_TAS2764_DVC_CHIP_MAX) ==
          NTASI_TAS2764_DVC_CHIP_MAX);

    /* Whatever comes out is still acceptable to the TAS2764 clamp. */
    {
        int db;
        for (db = 0; db <= 120; db++) {
            uint8_t v = ntasi_spksafe_gain_to_dvc(-ntasi_fx_from_int(db), 40);
            check(v >= NTASI_TAS2764_DVC_FLOOR);
            check(v <= NTASI_TAS2764_DVC_CHIP_MAX);
            check(ntasi_tas2764_clamp_dvc(v) == v);
        }
    }
}

/* ------------------------------------------------------------ supervisor */

#define MS_100NS(ms) ((uint64_t)(ms) * 10000u)

static int16_t *quiet_block(const struct ntasi_spksafe_globals *g)
{
    return calloc(g->period * g->channels, sizeof(int16_t));
}

/*
 * Write a small, in-phase square-ish signal onto one speaker's I and V
 * channels.  Enough current to clear NTASI_SPKSAFE_SENSE_FLOOR_MA, little
 * enough power that the coil barely warms.
 */
static void fill_block_channel_pair(int16_t *buf, const struct ntasi_spksafe_globals *g,
                                    const struct ntasi_spksafe_speaker_cfg *c)
{
    size_t f;

    for (f = 0; f < g->period; f++) {
        int16_t s = (f & 1u) ? (int16_t)600 : (int16_t)-600;
        buf[f * g->channels + c->is_chan] = s;
        buf[f * g->channels + c->vs_chan] = s;
    }
}

/*
 * A block in which every speaker is clearly being DRIVEN (real voltage) but no
 * current is reported.  This is the dangerous case the plausibility check
 * exists for: a current sense that has stopped reporting, which leaves the
 * thermal model running on zeros while the coil actually heats.
 */
static int16_t *driven_but_silent_block(const struct ntasi_spksafe_globals *g)
{
    int16_t *buf = calloc(g->period * g->channels, sizeof(int16_t));
    unsigned int i;
    size_t f;

    if (buf == NULL) {
        return NULL;
    }
    for (i = 0; i < NTASI_SPKSAFE_SPEAKER_COUNT; i++) {
        const struct ntasi_spksafe_speaker_cfg *c = &ntasi_spksafe_j414s_speakers[i];
        for (f = 0; f < g->period; f++) {
            /* ~2.5 V mean |v|, far above NTASI_SPKSAFE_DRIVEN_FLOOR_MV. */
            buf[f * g->channels + c->vs_chan] = (f & 1u) ? (int16_t)6000
                                                         : (int16_t)-6000;
            buf[f * g->channels + c->is_chan] = 0;
        }
    }
    return buf;
}

/* A block with modest, plausible current and voltage on every channel, so the
 * sense-plausibility check is satisfied. */
static int16_t *live_block(const struct ntasi_spksafe_globals *g)
{
    int16_t *buf = calloc(g->period * g->channels, sizeof(int16_t));
    unsigned int i;

    if (buf == NULL) {
        return NULL;
    }
    for (i = 0; i < NTASI_SPKSAFE_SPEAKER_COUNT; i++) {
        fill_block_channel_pair(buf, g, &ntasi_spksafe_j414s_speakers[i]);
    }
    return buf;
}

static void test_supervisor_starts_closed(void)
{
    struct ntasi_spksafe_supervisor sup;
    unsigned int i;

    ntasi_spksafe_supervisor_init(&sup, &ntasi_spksafe_j414s_globals,
                                  ntasi_spksafe_j414s_speakers,
                                  NTASI_TAS2764_DVC_LOCKED, true, 0u);
    check(!sup.armed);
    check(!sup.tripped);
    check(ntasi_spksafe_supervisor_verdict(&sup) == NTASI_SPKSAFE_VERDICT_MUTED);
    check(!ntasi_spksafe_render_permitted(&sup, 0u));
    for (i = 0; i < NTASI_SPKSAFE_SPEAKER_COUNT; i++) {
        check(ntasi_spksafe_supervisor_dvc(&sup, i) == NTASI_TAS2764_DVC_CHIP_MAX);
    }
    /* Out-of-range speaker index is not a way to get a loud value. */
    check(ntasi_spksafe_supervisor_dvc(&sup, 99u) == NTASI_TAS2764_DVC_CHIP_MAX);
    check(ntasi_spksafe_supervisor_dvc(NULL, 0u) == NTASI_TAS2764_DVC_CHIP_MAX);
    check(!ntasi_spksafe_render_permitted(NULL, 0u));

    /* A base DVC louder than the build's permitted floor is refused. */
    ntasi_spksafe_supervisor_init(&sup, &ntasi_spksafe_j414s_globals,
                                  ntasi_spksafe_j414s_speakers, 0u, true, 0u);
    check(sup.base_dvc == ntasi_spksafe_default_base_dvc());
}

#if !NTASI_SPKSAFE_OUTPUT_AUTHORISED
static void test_output_authorisation_posture(void)
{
    struct ntasi_spksafe_supervisor sup;

    /*
     * THE gate.  The shipped default must be 0.  If this ever fails, somebody
     * has authorised audible output; that is a decision for a human who has
     * read drivers/AppleMcaAudio/SPEAKER_SAFETY.md section 7, not something to land in a
     * driver change.
     */
    check(NTASI_SPKSAFE_OUTPUT_AUTHORISED == 0);
    check(ntasi_spksafe_default_base_dvc() == NTASI_TAS2764_DVC_LOCKED);

    /*
     * While unauthorised, NO caller-supplied resting attenuation can produce
     * an audible value -- not even the -20 dB floor, which is the loudest this
     * hardware is ever allowed to rest at.
     */
    ntasi_spksafe_supervisor_init(&sup, &ntasi_spksafe_j414s_globals,
                                  ntasi_spksafe_j414s_speakers,
                                  NTASI_TAS2764_DVC_FLOOR, true, 0u);
    check(sup.base_dvc == NTASI_TAS2764_DVC_LOCKED);

    /* ...and every programmed value stays at or beyond the locked point. */
    {
        unsigned int i;
        for (i = 0; i < NTASI_SPKSAFE_SPEAKER_COUNT; i++) {
            check(sup.dvc[i] >= NTASI_TAS2764_DVC_LOCKED);
        }
    }

    /* The floor the gate would open onto is the TAS2764 core's floor, not a
     * second opinion about it. */
    check(ntasi_spksafe_gain_to_dvc(0, NTASI_TAS2764_DVC_FLOOR) ==
          NTASI_TAS2764_DVC_FLOOR);
    check(NTASI_TAS2764_DVC_FLOOR == 40);
}
#else
static void test_output_authorisation_posture(void)
{
    const struct ntasi_spksafe_globals *g = &ntasi_spksafe_j414s_globals;
    struct ntasi_spksafe_supervisor sup;
    int16_t *buf = live_block(g);
    uint64_t now = 0;
    unsigned int i;

    check(buf != NULL);
    if (buf == NULL) {
        return;
    }

    check(NTASI_SPKSAFE_OUTPUT_AUTHORISED == 1);
    check(ntasi_spksafe_default_base_dvc() == NTASI_TAS2764_DVC_FLOOR);
    check(NTASI_TAS2764_DVC_FLOOR == 40);

    /* Authorised resting posture starts at NTASI_TAS2764_DVC_FLOOR (-20 dB),
     * still assumes hot coils, starts unarmed, and returns CHIP_MAX until
     * armed with live sense blocks. */
    ntasi_spksafe_supervisor_init(&sup, g, ntasi_spksafe_j414s_speakers,
                                  ntasi_spksafe_default_base_dvc(), true, now);
    check(sup.base_dvc == NTASI_TAS2764_DVC_FLOOR);
    check(!sup.armed);
    check(!sup.tripped);
    check(!ntasi_spksafe_render_permitted(&sup, now));
    for (i = 0; i < NTASI_SPKSAFE_SPEAKER_COUNT; i++) {
        check(ntasi_spksafe_supervisor_dvc(&sup, i) == NTASI_TAS2764_DVC_CHIP_MAX);
    }

    /* Requesting louder than the -20 dB hardware floor (e.g. 0 dB) is still
     * clamped to NTASI_TAS2764_DVC_FLOOR. */
    ntasi_spksafe_supervisor_init(&sup, g, ntasi_spksafe_j414s_speakers,
                                  0u, true, now);
    check(sup.base_dvc == NTASI_TAS2764_DVC_FLOOR);

    /* Requesting quieter than the floor stays quieter. */
    ntasi_spksafe_supervisor_init(&sup, g, ntasi_spksafe_j414s_speakers,
                                  NTASI_TAS2764_DVC_LOCKED, true, now);
    check(sup.base_dvc == NTASI_TAS2764_DVC_LOCKED);

    /* Cold-init + live sense arming permits render at the -20 dB floor, and a
     * trip or expired lease immediately snaps DVC back to CHIP_MAX. */
    ntasi_spksafe_supervisor_init(&sup, g, ntasi_spksafe_j414s_speakers,
                                  ntasi_spksafe_default_base_dvc(), false, now);
    for (i = 0; i < NTASI_SPKSAFE_ARM_MIN_BLOCKS; i++) {
        now += MS_100NS(85);
        (void)ntasi_spksafe_supervisor_on_sense_block(&sup, now, buf, g->period, 48000u);
    }
    check(!sup.tripped);
    check(ntasi_spksafe_supervisor_arm(&sup, now));
    check(ntasi_spksafe_render_permitted(&sup, now));
    for (i = 0; i < NTASI_SPKSAFE_SPEAKER_COUNT; i++) {
        check(ntasi_spksafe_supervisor_dvc(&sup, i) == NTASI_TAS2764_DVC_FLOOR);
    }

    /* Lease expiry revokes render and clamps every channel to CHIP_MAX. */
    ntasi_spksafe_supervisor_set_output_active(&sup, true, now);
    now += MS_100NS(NTASI_SPKSAFE_LEASE_MS + 1);
    check(ntasi_spksafe_supervisor_tick(&sup, now) == NTASI_SPKSAFE_VERDICT_MUTED);
    check(sup.tripped);
    check(!ntasi_spksafe_render_permitted(&sup, now));
    for (i = 0; i < NTASI_SPKSAFE_SPEAKER_COUNT; i++) {
        check(ntasi_spksafe_supervisor_dvc(&sup, i) == NTASI_TAS2764_DVC_CHIP_MAX);
    }

    free(buf);
}
#endif

static void test_supervisor_refuses_to_arm_without_sense(void)
{
    struct ntasi_spksafe_supervisor sup;

    ntasi_spksafe_supervisor_init(&sup, &ntasi_spksafe_j414s_globals,
                                  ntasi_spksafe_j414s_speakers,
                                  NTASI_TAS2764_DVC_LOCKED, true, 0u);
    check(!ntasi_spksafe_supervisor_arm(&sup, MS_100NS(10)));
    check(sup.tripped);
    check((sup.trip_mask & NTASI_SPKSAFE_TRIP_NOT_ARMED) != 0u);
    check(ntasi_spksafe_supervisor_verdict(&sup) == NTASI_SPKSAFE_VERDICT_MUTED);
    /* A trip is a latch: a later, well-formed arm attempt still fails. */
    check(!ntasi_spksafe_supervisor_arm(&sup, MS_100NS(20)));
}

static void test_supervisor_arms_and_gates(void)
{
    const struct ntasi_spksafe_globals *g = &ntasi_spksafe_j414s_globals;
    struct ntasi_spksafe_supervisor sup;
    int16_t *buf = live_block(g);
    uint64_t now = 0;
    unsigned int i;

    check(buf != NULL);
    if (buf == NULL) {
        return;
    }
    ntasi_spksafe_supervisor_init(&sup, g, ntasi_spksafe_j414s_speakers,
                                  NTASI_TAS2764_DVC_LOCKED, false, now);
    /* Sense capture runs first, with no output. */
    for (i = 0; i < NTASI_SPKSAFE_ARM_MIN_BLOCKS; i++) {
        now += MS_100NS(85);
        (void)ntasi_spksafe_supervisor_on_sense_block(&sup, now, buf, g->period, 48000u);
    }
    check(!sup.tripped);
    check(ntasi_spksafe_supervisor_arm(&sup, now));
    check(sup.armed);
    check(ntasi_spksafe_render_permitted(&sup, now));

    /* Only now may output be enabled. */
    ntasi_spksafe_supervisor_set_output_active(&sup, true, now);
    check(sup.output_active);
    check(!sup.tripped);
    free(buf);
}

static void test_supervisor_lease_expiry_trips(void)
{
    const struct ntasi_spksafe_globals *g = &ntasi_spksafe_j414s_globals;
    struct ntasi_spksafe_supervisor sup;
    int16_t *buf = live_block(g);
    uint64_t now = 0;
    unsigned int i;

    check(buf != NULL);
    if (buf == NULL) {
        return;
    }
    ntasi_spksafe_supervisor_init(&sup, g, ntasi_spksafe_j414s_speakers,
                                  NTASI_TAS2764_DVC_LOCKED, false, now);
    for (i = 0; i < NTASI_SPKSAFE_ARM_MIN_BLOCKS; i++) {
        now += MS_100NS(85);
        (void)ntasi_spksafe_supervisor_on_sense_block(&sup, now, buf, g->period, 48000u);
    }
    check(ntasi_spksafe_supervisor_arm(&sup, now));
    ntasi_spksafe_supervisor_set_output_active(&sup, true, now);

    /* Just inside the lease: still fine. */
    now += MS_100NS(NTASI_SPKSAFE_LEASE_MS - 1u);
    check(ntasi_spksafe_supervisor_tick(&sup, now) != NTASI_SPKSAFE_VERDICT_MUTED);
    check(!sup.tripped);

    /* One millisecond past it: closed, latched, and every amp goes to the
     * chip's maximum attenuation. */
    now += MS_100NS(2);
    check(ntasi_spksafe_supervisor_tick(&sup, now) == NTASI_SPKSAFE_VERDICT_MUTED);
    check(sup.tripped);
    check((sup.trip_mask & NTASI_SPKSAFE_TRIP_LEASE_EXPIRED) != 0u);
    check(!ntasi_spksafe_render_permitted(&sup, now));
    for (i = 0; i < NTASI_SPKSAFE_SPEAKER_COUNT; i++) {
        check(ntasi_spksafe_supervisor_dvc(&sup, i) == NTASI_TAS2764_DVC_CHIP_MAX);
    }
    /* Feeding it good data afterwards does not un-trip it. */
    now += MS_100NS(85);
    check(ntasi_spksafe_supervisor_on_sense_block(&sup, now, buf, g->period, 48000u) ==
          NTASI_SPKSAFE_VERDICT_MUTED);
    free(buf);
}

static void test_supervisor_dead_sense_trips(void)
{
    const struct ntasi_spksafe_globals *g = &ntasi_spksafe_j414s_globals;
    struct ntasi_spksafe_supervisor sup;
    int16_t *live = live_block(g);
    int16_t *dead = driven_but_silent_block(g);
    uint64_t now = 0;
    unsigned int i;

    check(live != NULL && dead != NULL);
    if (live == NULL || dead == NULL) {
        return;
    }
    ntasi_spksafe_supervisor_init(&sup, g, ntasi_spksafe_j414s_speakers,
                                  NTASI_TAS2764_DVC_LOCKED, false, now);
    for (i = 0; i < NTASI_SPKSAFE_ARM_MIN_BLOCKS; i++) {
        now += MS_100NS(85);
        (void)ntasi_spksafe_supervisor_on_sense_block(&sup, now, live, g->period, 48000u);
    }
    check(ntasi_spksafe_supervisor_arm(&sup, now));
    ntasi_spksafe_supervisor_set_output_active(&sup, true, now);

    /*
     * Output is running and a real voltage is present, but no current comes
     * back.  That is indistinguishable from having no protection at all, so it
     * must trip -- this is the guard against the twelve sense channels not
     * actually arriving where the ADT says they do.
     */
    for (i = 0; i < NTASI_SPKSAFE_SENSE_DEAD_BLOCKS + 1u; i++) {
        now += MS_100NS(85);
        (void)ntasi_spksafe_supervisor_on_sense_block(&sup, now, dead, g->period, 48000u);
    }
    check(sup.tripped);
    check((sup.trip_mask & NTASI_SPKSAFE_TRIP_SENSE_DEAD) != 0u);
    check(ntasi_spksafe_trip_reason_name(sup.trip_mask) != NULL);
    free(live);
    free(dead);
}

static void test_supervisor_silence_does_not_trip(void)
{
    const struct ntasi_spksafe_globals *g = &ntasi_spksafe_j414s_globals;
    struct ntasi_spksafe_supervisor sup;
    int16_t *live = live_block(g);
    int16_t *silent = quiet_block(g);
    uint64_t now = 0;
    unsigned int i;

    check(live != NULL && silent != NULL);
    if (live == NULL || silent == NULL) {
        return;
    }
    ntasi_spksafe_supervisor_init(&sup, g, ntasi_spksafe_j414s_speakers,
                                  NTASI_TAS2764_DVC_LOCKED, false, now);
    for (i = 0; i < NTASI_SPKSAFE_ARM_MIN_BLOCKS; i++) {
        now += MS_100NS(85);
        (void)ntasi_spksafe_supervisor_on_sense_block(&sup, now, live, g->period, 48000u);
    }
    check(ntasi_spksafe_supervisor_arm(&sup, now));
    ntasi_spksafe_supervisor_set_output_active(&sup, true, now);

    /*
     * A long run of genuine digital silence -- no voltage, no current.  This
     * must NOT trip: playing a quiet passage is not a fault, and a protection
     * that cuts out during silence is a protection nobody will keep enabled.
     */
    for (i = 0; i < NTASI_SPKSAFE_SENSE_DEAD_BLOCKS * 4u; i++) {
        now += MS_100NS(85);
        (void)ntasi_spksafe_supervisor_on_sense_block(&sup, now, silent, g->period, 48000u);
    }
    check(!sup.tripped);
    check(ntasi_spksafe_render_permitted(&sup, now));
    free(live);
    free(silent);
}

static void test_sense_proven_is_not_armed(void)
{
    const struct ntasi_spksafe_globals *g = &ntasi_spksafe_j414s_globals;
    struct ntasi_spksafe_supervisor sup;
    int16_t *silent = quiet_block(g);
    int16_t *live = live_block(g);
    uint64_t now = 0;
    unsigned int i;

    check(silent != NULL && live != NULL);
    if (silent == NULL || live == NULL) {
        return;
    }
    ntasi_spksafe_supervisor_init(&sup, g, ntasi_spksafe_j414s_speakers,
                                  NTASI_TAS2764_DVC_LOCKED, false, now);

    /*
     * THE distinction.  Four blocks of all-zero sense -- exactly what a healthy
     * machine produces while the amplifiers sit in SHUTDOWN with I/V sense
     * powered down -- is enough to ARM, because arming only proves the sense
     * transport is delivering blocks.  It must NOT be mistaken for proof that
     * the current sensors work.
     */
    for (i = 0; i < NTASI_SPKSAFE_ARM_MIN_BLOCKS; i++) {
        now += MS_100NS(85);
        (void)ntasi_spksafe_supervisor_on_sense_block(&sup, now, silent, g->period, 48000u);
    }
    check(ntasi_spksafe_supervisor_arm(&sup, now));
    check(sup.armed);
    check(!ntasi_spksafe_sense_proven(&sup));

    /* Only real measured current proves the sensors. */
    for (i = 0; i < 2u; i++) {
        now += MS_100NS(85);
        (void)ntasi_spksafe_supervisor_on_sense_block(&sup, now, live, g->period, 48000u);
    }
    check(ntasi_spksafe_sense_proven(&sup));
    check(!ntasi_spksafe_sense_proven(NULL));
    free(silent);
    free(live);
}

static void test_supervisor_faults_and_die_temp(void)
{
    struct ntasi_spksafe_supervisor sup;

    /* Any real fault bit trips. */
    ntasi_spksafe_supervisor_init(&sup, &ntasi_spksafe_j414s_globals,
                                  ntasi_spksafe_j414s_speakers,
                                  NTASI_TAS2764_DVC_LOCKED, true, 0u);
    ntasi_spksafe_supervisor_on_amp_fault(&sup, 2u, 0x01u); /* over temperature */
    check(sup.tripped);
    check(sup.trip_speaker == 2u);

    /* "Limiter active" alone is the part working, not a failure. */
    ntasi_spksafe_supervisor_init(&sup, &ntasi_spksafe_j414s_globals,
                                  ntasi_spksafe_j414s_speakers,
                                  NTASI_TAS2764_DVC_LOCKED, true, 0u);
    ntasi_spksafe_supervisor_on_amp_fault(&sup, 0u, 0x08u);
    check(!sup.tripped);

    /* Die temperature: raw 0 means "no reading", not "0 degrees". */
    ntasi_spksafe_supervisor_on_die_temp(&sup, 0u, 0u);
    check(!sup.tripped);
    ntasi_spksafe_supervisor_on_die_temp(&sup, 0u, 93u + 40u); /* 40 C */
    check(!sup.tripped);
    ntasi_spksafe_supervisor_on_die_temp(&sup, 3u,
                                         (uint8_t)(93 + NTASI_SPKSAFE_DIE_TEMP_TRIP_C));
    check(sup.tripped);
    check((sup.trip_mask & NTASI_SPKSAFE_TRIP_DIE_TEMP) != 0u);

    /* The decode agrees with the TAS2764 core's. */
    {
        int c = 0;
        check(ntasi_tas2764_temp_celsius((uint8_t)(93 + NTASI_SPKSAFE_DIE_TEMP_TRIP_C), &c));
        check(c == NTASI_SPKSAFE_DIE_TEMP_TRIP_C);
    }
}

static void test_supervisor_output_before_arm_trips(void)
{
    struct ntasi_spksafe_supervisor sup;

    ntasi_spksafe_supervisor_init(&sup, &ntasi_spksafe_j414s_globals,
                                  ntasi_spksafe_j414s_speakers,
                                  NTASI_TAS2764_DVC_LOCKED, true, 0u);
    ntasi_spksafe_supervisor_set_output_active(&sup, true, MS_100NS(1));
    check(sup.tripped);
    check(!sup.output_active);
    check((sup.trip_mask & NTASI_SPKSAFE_TRIP_NOT_ARMED) != 0u);
}

static void test_supervisor_bad_rate_trips(void)
{
    const struct ntasi_spksafe_globals *g = &ntasi_spksafe_j414s_globals;
    struct ntasi_spksafe_supervisor sup;
    int16_t *buf = live_block(g);

    check(buf != NULL);
    if (buf == NULL) {
        return;
    }
    ntasi_spksafe_supervisor_init(&sup, g, ntasi_spksafe_j414s_speakers,
                                  NTASI_TAS2764_DVC_LOCKED, true, 0u);
    check(ntasi_spksafe_supervisor_on_sense_block(&sup, MS_100NS(1), buf, g->period,
                                                  0u) == NTASI_SPKSAFE_VERDICT_MUTED);
    check((sup.trip_mask & NTASI_SPKSAFE_TRIP_RATE_UNKNOWN) != 0u);

    ntasi_spksafe_supervisor_init(&sup, g, ntasi_spksafe_j414s_speakers,
                                  NTASI_TAS2764_DVC_LOCKED, true, 0u);
    check(ntasi_spksafe_supervisor_on_sense_block(&sup, MS_100NS(1), NULL, g->period,
                                                  48000u) == NTASI_SPKSAFE_VERDICT_MUTED);
    check((sup.trip_mask & NTASI_SPKSAFE_TRIP_BAD_SENSE) != 0u);

    /* NULL supervisor is a mute, not a crash. */
    check(ntasi_spksafe_supervisor_on_sense_block(NULL, 0u, buf, g->period, 48000u) ==
          NTASI_SPKSAFE_VERDICT_MUTED);
    check(ntasi_spksafe_supervisor_tick(NULL, 0u) == NTASI_SPKSAFE_VERDICT_MUTED);
    check(ntasi_spksafe_supervisor_verdict(NULL) == NTASI_SPKSAFE_VERDICT_MUTED);
    free(buf);
}

static void test_supervisor_group_linking(void)
{
    const struct ntasi_spksafe_globals *g = &ntasi_spksafe_j414s_globals;
    struct ntasi_spksafe_supervisor sup;
    int16_t *buf = calloc(g->period * g->channels, sizeof(int16_t));
    uint64_t now = 0;
    unsigned int i;

    check(buf != NULL);
    if (buf == NULL) {
        return;
    }
    /* Drive only the LEFT tweeter hard; every other channel gets a small but
     * non-zero signal so the plausibility check stays happy. */
    for (i = 0; i < NTASI_SPKSAFE_SPEAKER_COUNT; i++) {
        fill_block_channel_pair(buf, g, &ntasi_spksafe_j414s_speakers[i]);
    }
    {
        const struct ntasi_spksafe_speaker_cfg *lt =
            &ntasi_spksafe_j414s_speakers[NTASI_SPKSAFE_LEFT_TWEETER];
        size_t f;
        for (f = 0; f < g->period; f++) {
            buf[f * g->channels + lt->is_chan] = 30000;
            buf[f * g->channels + lt->vs_chan] = 30000;
        }
    }

    ntasi_spksafe_supervisor_init(&sup, g, ntasi_spksafe_j414s_speakers,
                                  NTASI_TAS2764_DVC_LOCKED, false, now);
    for (i = 0; i < 60u; i++) {
        now += MS_100NS(85);
        (void)ntasi_spksafe_supervisor_on_sense_block(&sup, now, buf, g->period, 48000u);
        if (sup.tripped) {
            break;
        }
    }
    /* The tweeter group must be limited; both tweeters must get the same
     * reduction (link_gains), and the woofer group must be unaffected. */
    check(sup.group_gain_db[0] < 0);
    check(sup.group_gain_db[1] == 0);
    if (!sup.tripped) {
        check(sup.dvc[NTASI_SPKSAFE_LEFT_TWEETER] == sup.dvc[NTASI_SPKSAFE_RIGHT_TWEETER]);
        check(sup.dvc[NTASI_SPKSAFE_LEFT_TWEETER] > sup.dvc[NTASI_SPKSAFE_LEFT_WOOFER_1]);
    }
    free(buf);
}

int main(void)
{
    test_fx_basics();
    test_fx_log10();
    test_j414s_constants();
    test_16_inch_speakers();
    test_min_gain_matches_reference();
    test_model_tracks_reference();
    test_silence_does_not_reduce();
    test_overheat_is_reported();
    test_negative_power_is_rejected();
    test_idle_is_conservative();
    test_gain_to_dvc();
    test_supervisor_starts_closed();
    test_output_authorisation_posture();
    test_supervisor_refuses_to_arm_without_sense();
    test_supervisor_arms_and_gates();
    test_supervisor_lease_expiry_trips();
    test_supervisor_dead_sense_trips();
    test_supervisor_silence_does_not_trip();
    test_sense_proven_is_not_armed();
    test_supervisor_faults_and_die_temp();
    test_supervisor_output_before_arm_trips();
    test_supervisor_bad_rate_trips();
    test_supervisor_group_linking();

    if (failures != 0) {
        printf("apple-speaker-safety: %d check(s) FAILED\n", failures);
        return 1;
    }
    printf("apple-speaker-safety: thermal model and fail-closed supervisor passed\n");
    return 0;
}
