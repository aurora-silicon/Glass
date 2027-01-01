/* SPDX-License-Identifier: MIT */
#ifndef NTASI_COMMON_AUDIO_AOP_MIC_DSP_CORE_H
#define NTASI_COMMON_AUDIO_AOP_MIC_DSP_CORE_H

/*
 * Shared Apple AOP internal microphone pure-integer DSP & format converter
 * (host-testable seam: zero WDK headers, zero FPU/NEON instructions).
 *
 * Used by both AppleAopT6030Acx (M3/M4) and AppleAopT8152Acx (M5/M6) so all
 * AOP studio microphone arrays get identical preamp, DC-blocking, downmix,
 * and soft-limiter behavior:
 *
 *   Apple Silicon PDM studio microphones have no hardware preamplifier: the
 *   raw N-channel IEEE-754 float32 stream from AOP 'hpai' sits around
 *   -75 dBFS in a quiet room and -40..-30 dBFS on normal desk speech, and the
 *   colocated capsules have slight per-capsule sensitivity differences
 *   (e.g. ch1 ~6 dB louder than ch0).  For mono/2-channel host capture, this
 *   core:
 *     1. Safely averages all N in-phase capsules (e.g. 3 capsules) in int64
 *        into a centered mono signal (balancing L=R and reducing uncorrelated
 *        PDM self-noise);
 *     2. Applies a 1st-order ~30 Hz pure-integer DC blocker (removing PDM DC
 *        offset from frame 0 with zero startup pop);
 *     3. Applies configurable Q16 digital preamp gain (default +22 dB =
 *        12.59x, range 0..36 dB, registry MicGainDb override);
 *     4. Applies a C1-smooth hyperbolic soft-knee limiter above -2.5 dBFS
 *        when boosted so loud transients never harsh-clip.
 *
 *   For raw N-channel float32 capture (dst_channels == src_channels), channels
 *   stay discrete and receive the same pure-integer Q16 gain (bit-exact
 *   passthrough when gain_db == 0).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NTASI_AOP_MIC_DEFAULT_GAIN_DB    22u
#define NTASI_AOP_MIC_MAX_GAIN_DB        36u
#define NTASI_AOP_MIC_GAIN_Q16_UNITY     65536u
#define NTASI_AOP_MIC_MAX_SRC_CHANNELS   16u
#define NTASI_AOP_MIC_HPAI_CHANNELS      3u

struct ntasi_aop_mic_dsp {
    uint32_t gain_db;
    uint32_t gain_q16;
    int64_t  dc_acc;     /* Q8 exponential moving average of Q31 mono sample */
    bool     dc_init;
    bool     dc_block;   /* enabled by default when gain_db > 0 */
};

void     ntasi_aop_mic_dsp_init(struct ntasi_aop_mic_dsp *dsp, uint32_t gain_db);
uint32_t ntasi_aop_mic_gain_db_to_q16(uint32_t gain_db);

/* Pure-integer IEEE-754 binary32 <-> signed PCM bit conversions (no FPU). */
int32_t  ntasi_aop_mic_f32bits_to_s32(uint32_t f32_bits);
int16_t  ntasi_aop_mic_f32bits_to_s16(uint32_t f32_bits);
uint32_t ntasi_aop_mic_s32_to_f32bits(int32_t sample);
uint32_t ntasi_aop_mic_scale_f32bits(uint32_t f32_bits, uint32_t gain_q16);
int32_t  ntasi_aop_mic_soft_limit_s32(int64_t scaled);

/*
 * Convert N-channel interleaved float32 (1 <= src_channels <= 16) to requested
 * host capture format with DSP:
 *   - dst_channels == src_channels && dst_channels > 2u,
 *     dst_bits == 32, dst_is_float == true:
 *       discrete per-channel pure-integer Q16 gain (bit-exact at 0 dB)
 *   - dst_channels in {1, 2}, (16-bit PCM, 32-bit PCM, or 32-bit float):
 *       N-channel safe average -> ~30 Hz DC blocker -> Q16 gain -> soft limiter
 *       (including 2ch -> 2ch float32, which downmixes to centered mono L == R)
 */
void ntasi_aop_mic_convert_frames(struct ntasi_aop_mic_dsp *dsp,
                                  const uint32_t *src_f32,
                                  uint32_t src_channels,
                                  uint8_t *dst,
                                  size_t frames,
                                  uint32_t dst_channels,
                                  uint32_t dst_bits,
                                  bool dst_is_float);

/* Convenience 3-capsule AOP 'hpai' wrapper (src_channels == 3). */
void ntasi_aop_mic_convert_hpai_frames(struct ntasi_aop_mic_dsp *dsp,
                                       const uint32_t *src_3ch_f32,
                                       uint8_t *dst,
                                       size_t frames,
                                       uint32_t dst_channels,
                                       uint32_t dst_bits,
                                       bool dst_is_float);

#ifdef __cplusplus
}
#endif

#endif /* NTASI_COMMON_AUDIO_AOP_MIC_DSP_CORE_H */
