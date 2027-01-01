/* SPDX-License-Identifier: MIT */
/*
 * Apple T6030 / J514s AOP pure-C core helpers:
 *   - Microphone DSP compatibility wrappers (delegating to common/audio/AppleAopMicDspCore)
 *   - Live-ADT parsing & S4 reload reset/preservation
 *   - D3->D0 capture stream auto-resume predicate
 */

#include "AppleAopAudioCore.h"
#include "AppleAopT6030Core.h"
#include "../../common/adt/AppleAdtCore.h"

#include <string.h>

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

static void t6030_adt_set_pdm_defaults(struct ntasi_t6030_adt_data *adt)
{
    adt->pdm_bytes_per_sample = 3u;
    adt->pdm_clock_source = NTASI_AOP_PDM_CLOCK_SOURCE;
    adt->pdm_frequency = 2400000u;
    adt->pdmc_frequency = 24000000u;
    adt->pdm_slow_clock_speed = 24000000u;
    adt->pdm_fast_clock_speed = 24000000u;
    adt->pdm_channel_polarity = 256u;
    adt->pdm_channel_phase = 0u;
    adt->pdm_mic_turn_on_ms = 20u;
    adt->pdm_mic_settle_ms = 50u;
}

void ntasi_t6030_adt_seed_defaults(struct ntasi_t6030_adt_data *adt)
{
    if (adt == NULL)
        return;

    if (!adt->adt_pdm_found &&
        adt->fw_seg_count == 0u &&
        adt->dapf_win_count == 0u &&
        !adt->adt_hfdc_found &&
        adt->sensor_cal_mask == 0u) {
        t6030_adt_set_pdm_defaults(adt);
    }
}

static bool t6030_adt_root_valid(const uint8_t *buf, uint32_t size)
{
    uint32_t n_props, n_children, cursor, i;
    bool found_root_name = false;

    if (buf == NULL || size < 8u)
        return false;

    n_props = AppleAdtRd32(buf + 0u);
    n_children = AppleAdtRd32(buf + 4u);
    if (n_props > 512u || n_children > 512u)
        return false;

    cursor = 8u;
    for (i = 0u; i < n_props; i++) {
        const char *p_name;
        uint32_t p_size, p_aligned;

        if (size - cursor < 36u)
            return false;
        p_name = (const char *)(buf + cursor);
        p_size = AppleAdtRd32(buf + cursor + 32u) & 0x7fffffffu;
        if (p_size > size - (cursor + 36u))
            return false;
        p_aligned = (p_size + 3u) & ~3u;
        if (p_aligned < p_size || p_aligned > size - (cursor + 36u))
            return false;
        if (AppleAdtStrEq(p_name, 32u, "name")) {
            found_root_name =
                (AppleAdtStrEq((const char *)(buf + cursor + 36u), p_size, "device-tree") != 0);
        }
        cursor += 36u + p_aligned;
    }

    return found_root_name;
}

static bool t6030_extract_loc0_packet(const uint8_t *prop, uint32_t prop_len,
                                      struct ntasi_t6030_sensor_cal *out)
{
    uint32_t at, count, i;

    if (prop_len < 4u || prop[3] != 1u)
        return false;
    count = prop[2];
    at = 4u;
    for (i = 0u; i < count; i++) {
        uint32_t loc, len;
        if (prop_len - at < 8u)
            return false;
        loc = AppleAdtRd32(prop + at);
        len = AppleAdtRd32(prop + at + 4u);
        if (len > prop_len - (at + 8u))
            return false;
        if (loc == 0u) {
            if (len == 0u || len > NTASI_T6030_CAL_MAX_BYTES)
                return false;
            memcpy(out->data, prop + at + 8u, len);
            out->len = len;
            return true;
        }
        at += 8u + len;
    }
    return false;
}

static int t6030_adt_prop_cb(const char *const *path,
                             const uint32_t *path_len,
                             uint32_t depth,
                             const char *prop_name,
                             const uint8_t *prop_val,
                             uint32_t prop_size,
                             uint32_t prop_raw_size,
                             void *user_ctx)
{
    struct ntasi_t6030_adt_data *adt = (struct ntasi_t6030_adt_data *)user_ctx;
    const char *node_name = path[depth];
    uint32_t node_name_len = path_len[depth];
    bool in_aop_nub = false;
    uint32_t d;

    (void)prop_raw_size;

    for (d = 0u; d < depth; d++) {
        if (AppleAdtStrEq(path[d], path_len[d], "iop-aop-nub")) {
            in_aop_nub = true;
            break;
        }
    }

    if ((AppleAdtStrEq(node_name, node_name_len, "aop") ||
         AppleAdtStrEq(node_name, node_name_len, "iop-aop-nub")) &&
        AppleAdtStrEq(prop_name, 32u, "segment-ranges") && (prop_size % 32u) == 0u) {
        uint32_t cnt = prop_size / 32u;
        uint32_t s;
        for (s = 0u; s < cnt && adt->fw_seg_count < NTASI_T6030_MAX_FW_SEGS; s++) {
            const uint8_t *e = prop_val + (size_t)s * 32u;
            uint64_t phys = AppleAdtRd64(e + 0u);
            uint64_t remap = AppleAdtRd64(e + 16u);
            uint32_t sz = AppleAdtRd32(e + 24u);
            if (phys >= 0x10000000000ULL && sz > 0u) {
                bool dup = false;
                uint32_t k;
                for (k = 0u; k < adt->fw_seg_count; k++) {
                    if (adt->fw_segs[k].phys == phys && adt->fw_segs[k].remap == remap) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    adt->fw_segs[adt->fw_seg_count].phys = phys;
                    adt->fw_segs[adt->fw_seg_count].remap = remap;
                    adt->fw_segs[adt->fw_seg_count].size = sz;
                    adt->fw_seg_count++;
                }
            }
        }
    } else if (AppleAdtStrEq(node_name, node_name_len, "dart-aop") &&
               AppleAdtStrEq(prop_name, 32u, "dapf-instance-0") &&
               ((prop_size % 52u) == 0u || (prop_size % 56u) == 0u)) {
        uint32_t stride = ((prop_size % 52u) == 0u) ? 52u : 56u;
        uint32_t cnt = prop_size / stride;
        uint32_t s;
        for (s = 0u; s < cnt && adt->dapf_win_count < NTASI_T6030_MAX_DAPF_WINS; s++) {
            const uint8_t *e = prop_val + (size_t)s * stride;
            uint64_t start = AppleAdtRd64(e + 0u);
            uint64_t end = AppleAdtRd64(e + 8u);
            if (start > 0ULL && end >= start && start < 0x10000000000ULL) {
                adt->dapf_wins[adt->dapf_win_count].start = start;
                adt->dapf_wins[adt->dapf_win_count].end = end;
                adt->dapf_win_count++;
            }
        }
    } else if (in_aop_nub && AppleAdtStrEq(node_name, node_name_len, "accel")) {
        if (AppleAdtStrEq(prop_name, 32u, "accel-range-intr-cal") &&
            t6030_extract_loc0_packet(prop_val, prop_size, &adt->accel_cal[0]))
            adt->sensor_cal_mask |= (1u << 0);
        else if (AppleAdtStrEq(prop_name, 32u, "accel-nominal-extr-cal") &&
                 t6030_extract_loc0_packet(prop_val, prop_size, &adt->accel_cal[1]))
            adt->sensor_cal_mask |= (1u << 1);
        else if (AppleAdtStrEq(prop_name, 32u, "accel-range-extr-cal") &&
                 t6030_extract_loc0_packet(prop_val, prop_size, &adt->accel_cal[2]))
            adt->sensor_cal_mask |= (1u << 2);
    } else if (in_aop_nub && AppleAdtStrEq(node_name, node_name_len, "gyro")) {
        if (AppleAdtStrEq(prop_name, 32u, "gyro-range-intr-cal") &&
            t6030_extract_loc0_packet(prop_val, prop_size, &adt->gyro_cal[0]))
            adt->sensor_cal_mask |= (1u << 3);
        else if (AppleAdtStrEq(prop_name, 32u, "gyro-nominal-extr-cal") &&
                 t6030_extract_loc0_packet(prop_val, prop_size, &adt->gyro_cal[1]))
            adt->sensor_cal_mask |= (1u << 4);
        else if (AppleAdtStrEq(prop_name, 32u, "gyro-range-extr-cal") &&
                 t6030_extract_loc0_packet(prop_val, prop_size, &adt->gyro_cal[2]))
            adt->sensor_cal_mask |= (1u << 5);
    } else if (in_aop_nub && AppleAdtStrEq(node_name, node_name_len, "audio-pdm2") &&
               prop_size == 4u) {
        uint32_t v = AppleAdtRd32(prop_val);
        if (AppleAdtStrEq(prop_name, 32u, "bytesPerSample")) {
            adt->pdm_bytes_per_sample = v;
            adt->adt_pdm_found = true;
        } else if (AppleAdtStrEq(prop_name, 32u, "clockSource")) {
            adt->pdm_clock_source = v;
        } else if (AppleAdtStrEq(prop_name, 32u, "pdmFrequency")) {
            adt->pdm_frequency = v;
        } else if (AppleAdtStrEq(prop_name, 32u, "pdmcFrequency")) {
            adt->pdmc_frequency = v;
        } else if (AppleAdtStrEq(prop_name, 32u, "slowClockSpeed")) {
            adt->pdm_slow_clock_speed = v;
        } else if (AppleAdtStrEq(prop_name, 32u, "fastClockSpeed")) {
            adt->pdm_fast_clock_speed = v;
        } else if (AppleAdtStrEq(prop_name, 32u, "channelPolaritySelect")) {
            adt->pdm_channel_polarity = v;
        } else if (AppleAdtStrEq(prop_name, 32u, "channelPhaseSelect")) {
            adt->pdm_channel_phase = v;
        } else if (AppleAdtStrEq(prop_name, 32u, "micTurnOnTimeMs")) {
            adt->pdm_mic_turn_on_ms = v;
        } else if (AppleAdtStrEq(prop_name, 32u, "micSettleTimeMs")) {
            adt->pdm_mic_settle_ms = v;
        }
    } else if (in_aop_nub && AppleAdtStrEq(node_name, node_name_len, "hfdc-2400000")) {
        if (AppleAdtStrEq(prop_name, 32u, "latency") && prop_size == 4u) {
            adt->hfdc_latency = AppleAdtRd32(prop_val);
        } else if (AppleAdtStrEq(prop_name, 32u, "ratios") && prop_size >= 3u) {
            adt->hfdc_ratios[0] = prop_val[0];
            adt->hfdc_ratios[1] = prop_val[1];
            adt->hfdc_ratios[2] = prop_val[2];
            adt->hfdc_ratios[3] = 0u;
        } else if (AppleAdtStrEq(prop_name, 32u, "filterLengths") && prop_size == 4u) {
            adt->hfdc_filter_lengths = AppleAdtRd32(prop_val);
        } else if (AppleAdtStrEq(prop_name, 32u, "coefficients") &&
                   prop_size >= 8u && prop_size <= NTASI_T6030_HFDC_MAX_ADT_BYTES) {
            memcpy(adt->hfdc_coeffs, prop_val, prop_size);
            adt->hfdc_coeff_bytes = prop_size;
            adt->adt_hfdc_found = true;
        }
    }

    return 1;
}

bool ntasi_t6030_adt_load_bytes(struct ntasi_t6030_adt_data *adt,
                                const uint8_t *adt_bytes,
                                uint32_t adt_size)
{
    if (adt == NULL || !t6030_adt_root_valid(adt_bytes, adt_size))
        return false;

    memset(adt, 0, sizeof(*adt));
    t6030_adt_set_pdm_defaults(adt);

    (void)AppleAdtWalkProps(adt_bytes, adt_size, t6030_adt_prop_cb, adt);
    return true;
}

bool ntasi_t6030_should_resume_stream(bool aop_booted,
                                      bool audio_configured,
                                      bool stream_running,
                                      bool dma_active)
{
    return aop_booted && audio_configured && stream_running && !dma_active;
}
