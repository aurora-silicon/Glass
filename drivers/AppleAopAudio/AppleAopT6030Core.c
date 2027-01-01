/* SPDX-License-Identifier: MIT */
/*
 * Apple T6030 / J514s AOP internal microphone DSP compatibility wrappers.
 * Delegates directly to common/audio/AppleAopMicDspCore.{h,c}.
 */

#include "AppleAopT6030Core.h"

uint32_t ntasi_t6030_gain_db_to_q16(uint32_t gain_db)
{
    return ntasi_aop_mic_gain_db_to_q16(gain_db);
}

void ntasi_t6030_mic_dsp_init(struct ntasi_t6030_mic_dsp *dsp, uint32_t gain_db)
{
    ntasi_aop_mic_dsp_init(dsp, gain_db);
}

uint32_t ntasi_t6030_s32_to_f32bits(int32_t sample)
{
    return ntasi_aop_mic_s32_to_f32bits(sample);
}

uint32_t ntasi_t6030_scale_f32bits(uint32_t f32_bits, uint32_t gain_q16)
{
    return ntasi_aop_mic_scale_f32bits(f32_bits, gain_q16);
}

int32_t ntasi_t6030_soft_limit_s32(int64_t scaled)
{
    return ntasi_aop_mic_soft_limit_s32(scaled);
}

void ntasi_t6030_convert_hpai_frames(struct ntasi_t6030_mic_dsp *dsp,
                                     const uint32_t *src_3ch_f32,
                                     uint8_t *dst,
                                     size_t frames,
                                     uint32_t dst_channels,
                                     uint32_t dst_bits,
                                     bool dst_is_float)
{
    ntasi_aop_mic_convert_hpai_frames(dsp, src_3ch_f32, dst, frames,
                                      dst_channels, dst_bits, dst_is_float);
}
