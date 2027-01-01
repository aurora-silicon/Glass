/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_AOP_T6030_CORE_H
#define NTASI_APPLE_AOP_T6030_CORE_H

/*
 * Compatibility shim for T6030/J514s AOP internal microphone pure-integer DSP.
 * The implementation now lives in common/audio/AppleAopMicDspCore.{h,c} and is
 * shared by both AppleAopT6030Acx (M3/M4) and AppleAopT8152Acx (M5/M6).
 */

#include "../../common/audio/AppleAopMicDspCore.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NTASI_T6030_DEFAULT_MIC_GAIN_DB  NTASI_AOP_MIC_DEFAULT_GAIN_DB
#define NTASI_T6030_MAX_MIC_GAIN_DB      NTASI_AOP_MIC_MAX_GAIN_DB
#define NTASI_T6030_GAIN_Q16_UNITY       NTASI_AOP_MIC_GAIN_Q16_UNITY

#define ntasi_t6030_mic_dsp              ntasi_aop_mic_dsp

void     ntasi_t6030_mic_dsp_init(struct ntasi_t6030_mic_dsp *dsp, uint32_t gain_db);
uint32_t ntasi_t6030_gain_db_to_q16(uint32_t gain_db);
uint32_t ntasi_t6030_s32_to_f32bits(int32_t sample);
uint32_t ntasi_t6030_scale_f32bits(uint32_t f32_bits, uint32_t gain_q16);
int32_t  ntasi_t6030_soft_limit_s32(int64_t scaled);

void ntasi_t6030_convert_hpai_frames(struct ntasi_t6030_mic_dsp *dsp,
                                     const uint32_t *src_3ch_f32,
                                     uint8_t *dst,
                                     size_t frames,
                                     uint32_t dst_channels,
                                     uint32_t dst_bits,
                                     bool dst_is_float);

#ifdef __cplusplus
}
#endif

#endif /* NTASI_APPLE_AOP_T6030_CORE_H */
