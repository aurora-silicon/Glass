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

/*
 * ADT-extracted T6030/T6031/T8132/T604x firmware, DAPF, sensor calibration,
 * audio-pdm2, and hfdc-2400000 configuration.
 */
#define NTASI_T6030_MAX_FW_SEGS          8u
#define NTASI_T6030_MAX_DAPF_WINS        16u
#define NTASI_T6030_HFDC_MAX_ADT_BYTES   4096u
#define NTASI_T6030_CAL_MAX_BYTES        128u

struct ntasi_t6030_fw_seg {
    uint64_t phys;
    uint64_t remap;
    uint32_t size;
};

struct ntasi_t6030_dapf_win {
    uint64_t start;
    uint64_t end;
};

struct ntasi_t6030_sensor_cal {
    uint32_t len;
    uint8_t  data[NTASI_T6030_CAL_MAX_BYTES];
};

struct ntasi_t6030_adt_data {
    struct ntasi_t6030_fw_seg     fw_segs[NTASI_T6030_MAX_FW_SEGS];
    uint32_t                      fw_seg_count;
    struct ntasi_t6030_dapf_win   dapf_wins[NTASI_T6030_MAX_DAPF_WINS];
    uint32_t                      dapf_win_count;
    uint32_t                      sensor_cal_mask;
    struct ntasi_t6030_sensor_cal accel_cal[3];
    struct ntasi_t6030_sensor_cal gyro_cal[3];

    /* audio-pdm2 ADT properties */
    bool                          adt_pdm_found;
    uint32_t                      pdm_bytes_per_sample;
    uint32_t                      pdm_clock_source;
    uint32_t                      pdm_frequency;
    uint32_t                      pdmc_frequency;
    uint32_t                      pdm_slow_clock_speed;
    uint32_t                      pdm_fast_clock_speed;
    uint32_t                      pdm_channel_polarity;
    uint32_t                      pdm_channel_phase;
    uint32_t                      pdm_mic_turn_on_ms;
    uint32_t                      pdm_mic_settle_ms;

    /* hfdc-2400000 ADT properties */
    bool                          adt_hfdc_found;
    uint32_t                      hfdc_latency;
    uint8_t                       hfdc_ratios[4];
    uint32_t                      hfdc_filter_lengths;
    uint32_t                      hfdc_coeff_bytes;
    uint8_t                       hfdc_coeffs[NTASI_T6030_HFDC_MAX_ADT_BYTES];
};

/*
 * Seed J514s PDM scalar defaults on first boot when no prior ADT data has been
 * loaded. Leaves previously loaded ADT data untouched across S4 reload attempts
 * so a failed live-ADT map cannot clobber prior parameters.
 */
void ntasi_t6030_adt_seed_defaults(struct ntasi_t6030_adt_data *adt);

/*
 * Validate and parse a mapped live ADT image into @adt.
 *
 * Resets accumulated counts, masks, arrays, and PDM/HFDC fields ONLY after
 * confirming @adt_bytes begins with a valid "device-tree" root node, so:
 *   - a failed or invalid reload leaves prior ADT data completely intact;
 *   - a successful S4 cold-restart reload picks up relocated carveout PAs
 *     without duplicating DAPF windows or leaving stale properties behind.
 *
 * Returns true if @adt was refreshed from @adt_bytes, false otherwise.
 */
bool ntasi_t6030_adt_load_bytes(struct ntasi_t6030_adt_data *adt,
                                const uint8_t *adt_bytes,
                                uint32_t adt_size);

/*
 * D3->D0 active capture stream auto-resume predicate.
 *
 * Returns true iff the AOP is booted, HFDC audio is configured, an ACX capture
 * stream is still marked Running across D3, and ADMAC DMA is not yet active.
 */
bool ntasi_t6030_should_resume_stream(bool aop_booted,
                                      bool audio_configured,
                                      bool stream_running,
                                      bool dma_active);

#ifdef __cplusplus
}
#endif

#endif /* NTASI_APPLE_AOP_T6030_CORE_H */
