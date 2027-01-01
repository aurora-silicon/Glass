/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_MCA_SPEAKER_DSP_CORE_H
#define NTASI_APPLE_MCA_SPEAKER_DSP_CORE_H

/*
 * Calibrated fixed-point 6-speaker DSP chain for Apple Silicon MacBooks
 * (48 kHz stereo host input -> 6-amp TDM output: LW1, RW1, LT, RT, LW2, RW2).
 *
 * Pure C11 / int64_t Q37.26 signal + Q2.28 coefficient fixed-point arithmetic
 * with first-order symmetric error-feedback noise shaping.  Zero floating-point
 * or NEON registers: safe to execute directly inside the DISPATCH_LEVEL render
 * refill DPC without KeSaveExtendedProcessorState().
 *
 * Pipeline for board-calibrated profiles (J314/J414/J504/J514 14" MBP,
 * J316/J416/J516 16" MBP, J415/J615 15" MBA):
 *   1. Psychoacoustic bass enhancement (clean fixed-point port of MIT-licensed
 *      chadmed/bankstown, commit 8e6f96f06d0e51c2a1dc513cf2fdf57ab32a2a64).
 *   2. Per-way acoustic voicing, baffle-step/enclosure EQ, and crossover
 *      (12-stage woofer + 10-stage tweeter Q2.28 biquad cascades fitted to
 *      MIT-licensed AsahiLinux/asahi-audio v4.2 UMIK-1 calibrations, commit
 *      f5b118a8a2fb150b145cb667b4738cdab0304eb0, with exact DC zeros on every
 *      HPF stage and subsonic excursion protection on the woofers).
 *   3. Stereo-linked multiband woofer bass compressor (LR4 split at 380/250/200
 *      Hz) + stereo-linked broadband soft-knee limiters & soft-clippers on both
 *      woofers and tweeters so EQ headroom never hard-clips.
 *
 * Unknown / generic 6-amp boards fall back to the flat 80 Hz subsonic HPF +
 * 2000 Hz 2-way LR4 crossover.
 *
 * No MMIO, no WDK dependency, zero float/double.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleMcaRenderCore.h"
#include "AppleTas2764Core.h"

#define NTASI_MCA_DSP_MAX_WOOFER_STAGES  12u
#define NTASI_MCA_DSP_MAX_TWEETER_STAGES 10u

/* Per-slot output routing role inside a speaker TDM frame (1..6 channels). */
enum ntasi_mca_dsp_slot_role {
    NTASI_MCA_DSP_SLOT_LEFT_WOOFER = 0,
    NTASI_MCA_DSP_SLOT_RIGHT_WOOFER = 1,
    NTASI_MCA_DSP_SLOT_LEFT_TWEETER = 2,
    NTASI_MCA_DSP_SLOT_RIGHT_TWEETER = 3,
    NTASI_MCA_DSP_SLOT_MONO_WOOFER = 4,
};

enum ntasi_mca_dsp_profile {
    NTASI_MCA_DSP_PROFILE_GENERIC_LR4 = 0,
    NTASI_MCA_DSP_PROFILE_J314 = 1, /* 14" MBP: J314, J414, J504, J514 */
    NTASI_MCA_DSP_PROFILE_J316 = 2, /* 16" MBP: J316, J416, J516 */
    NTASI_MCA_DSP_PROFILE_J415 = 3, /* 15" MBA: J415, J615, J715 */
};

struct ntasi_mca_dsp_bq_state {
    int64_t x1;
    int64_t x2;
    int64_t y1;
    int64_t y2;
    int64_t err; /* 1st-order symmetric quantization error feedback */
};

struct ntasi_mca_dsp_channel {
    /* Stage 1: Bankstown psychoacoustic bass filters */
    struct ntasi_mca_dsp_bq_state bass_hp_floor;
    struct ntasi_mca_dsp_bq_state bass_lp_ceil;
    struct ntasi_mca_dsp_bq_state bass_hp_final;
    struct ntasi_mca_dsp_bq_state bass_lp_clamp;

    /* Stage 2: Per-way calibrated crossover + acoustic EQ cascades */
    struct ntasi_mca_dsp_bq_state woofer[NTASI_MCA_DSP_MAX_WOOFER_STAGES];
    struct ntasi_mca_dsp_bq_state tweeter[NTASI_MCA_DSP_MAX_TWEETER_STAGES];

    /* Stage 3: Multiband woofer bass compressor LR4 split */
    struct ntasi_mca_dsp_bq_state bp_lp[2];
    struct ntasi_mca_dsp_bq_state bp_hp[2];
};

struct ntasi_mca_dsp_state {
    enum ntasi_mca_dsp_profile profile;
    /* Active TDM output channel count (1..NTASI_SPKSAFE_SPEAKER_COUNT). */
    uint8_t slot_count;
    /* TDM slot -> output way mapping (derived from ntasi_tas2764_amp_desc). */
    uint8_t slot_role[NTASI_SPKSAFE_SPEAKER_COUNT];
    struct ntasi_mca_dsp_channel ch[2]; /* 0 = left, 1 = right */
    /* Stereo-linked dynamics envelopes (Q37.26 linear amplitude) */
    int64_t env_woofer_bp;
    int64_t env_woofer_lim;
    int64_t env_tweeter_lim;
};

/*
 * Map a canonical lowercase ADT board codename (e.g. "j514s", "j414c",
 * "j516c", "j615") to its calibrated 6-speaker DSP profile.  Returns
 * NTASI_MCA_DSP_PROFILE_GENERIC_LR4 for NULL or unrecognised/uncalibrated
 * boards (including M4 MacBook Pros j604/j614/j616).
 */
enum ntasi_mca_dsp_profile ntasi_mca_dsp_profile_for_board(const char *board);

/* Human-readable profile name for telemetry/diagnostics. */
const char *ntasi_mca_dsp_profile_name(enum ntasi_mca_dsp_profile profile);

/* Select profile, set default M1-M3 6-amp slot map, and zero all state. */
void ntasi_mca_dsp_init(struct ntasi_mca_dsp_state *st,
                        enum ntasi_mca_dsp_profile profile);

/*
 * Configure the 1..6-channel TDM slot -> way routing directly from a board's
 * authoritative TAS2764 amp table.  Validates that every TDM slot
 * 0..(amp_count-1) is mapped exactly once; returns false (leaving the prior
 * valid map untouched) if the table is incomplete/invalid.
 */
bool ntasi_mca_dsp_configure_slots_n(struct ntasi_mca_dsp_state *st,
                                     const struct ntasi_tas2764_amp_desc *amps,
                                     size_t amp_count);

/*
 * Configure the 6-channel TDM slot -> way (LW/RW/LT/RT) routing directly from
 * a board's authoritative 6-amp TAS2764 table.  Rejects amp_count != 6.
 */
bool ntasi_mca_dsp_configure_slots(struct ntasi_mca_dsp_state *st,
                                   const struct ntasi_tas2764_amp_desc *amps,
                                   size_t amp_count);

/* Zero all filter/envelope state while preserving active profile & slot map. */
void ntasi_mca_dsp_reset(struct ntasi_mca_dsp_state *st);

/*
 * Process `frames` stereo 24-in-32 left-justified host frames into
 * `frames * st->slot_count` amplifier samples in ADT slot order.
 */
int ntasi_mca_dsp_process(struct ntasi_mca_dsp_state *st,
                          const int32_t *in, size_t frames,
                          int32_t *out, size_t out_capacity);

/*
 * Process `frames` stereo 24-in-32 left-justified host frames into `frames * 6`
 * amplifier samples in ADT slot order (LW1, RW1, LT, RT, LW2, RW2).
 *
 * Returns NTASI_MCA_RENDER_OK or an NTASI_MCA_RENDER_ERR_* status code.
 */
int ntasi_mca_dsp_process_6amp(struct ntasi_mca_dsp_state *st,
                               const int32_t *in, size_t frames,
                               int32_t *out, size_t out_capacity);

#endif /* NTASI_APPLE_MCA_SPEAKER_DSP_CORE_H */
