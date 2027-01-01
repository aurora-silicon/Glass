/* SPDX-License-Identifier: MIT */
/* Host unit tests for AppleAopT6030Core (pure-integer microphone DSP). */

#include "../AppleAopAudioCore.h"
#include "../AppleAopT6030Core.h"
#include "../AppleAopT8152Core.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint32_t float_to_bits(float v)
{
    uint32_t b = 0u;
    memcpy(&b, &v, sizeof(b));
    return b;
}

static float bits_to_float(uint32_t b)
{
    float v = 0.0f;
    memcpy(&v, &b, sizeof(v));
    return v;
}

static void test_gain_table(void)
{
    uint32_t prev = 0u;
    uint32_t db;

    assert(ntasi_t6030_gain_db_to_q16(0u) == 65536u);
    assert(ntasi_t6030_gain_db_to_q16(20u) == 655360u); /* exact 10x */
    assert(ntasi_t6030_gain_db_to_q16(22u) == 825049u); /* ~12.589x */
    assert(ntasi_t6030_gain_db_to_q16(36u) == 4135042u);
    assert(ntasi_t6030_gain_db_to_q16(99u) == 4135042u); /* clamps cleanly */

    for (db = 0u; db <= NTASI_T6030_MAX_MIC_GAIN_DB; db++) {
        uint32_t g = ntasi_t6030_gain_db_to_q16(db);
        double expected = 65536.0 * pow(10.0, (double)db / 20.0);
        double err = fabs((double)g - expected);
        assert(g > prev);
        assert(err <= 1.0);
        prev = g;
    }
}

static void test_s32_to_f32bits(void)
{
    const float probes[] = {
        0.0f, 0.5f, -0.5f, 0.25f, -0.25f, 0.1f, -0.1f,
        0.001f, -0.001f, 0.0001f, -0.0001f, 0.9999f, -0.9999f
    };
    size_t i;

    assert(ntasi_t6030_s32_to_f32bits(0) == 0u);
    assert(ntasi_t6030_s32_to_f32bits(INT32_MIN) == 0xBF800000u);
    assert(ntasi_t6030_s32_to_f32bits(INT32_MAX) == 0x3F800000u);
    assert(ntasi_t6030_s32_to_f32bits(0x40000000) == 0x3F000000u);
    assert(ntasi_t6030_s32_to_f32bits(-0x40000000) == 0xBF000000u);

    for (i = 0u; i < sizeof(probes) / sizeof(probes[0]); i++) {
        int32_t s = ntasi_t8152_f32bits_to_s32(float_to_bits(probes[i]));
        float rt = bits_to_float(ntasi_t6030_s32_to_f32bits(s));
        assert(fabsf(rt - probes[i]) < 1e-6f);
    }
}

static void test_scale_f32bits(void)
{
    uint32_t g10 = ntasi_t6030_gain_db_to_q16(20u); /* 10.0x */
    uint32_t b;

    /* Unity is bit-exact */
    b = float_to_bits(0.012345f);
    assert(ntasi_t6030_scale_f32bits(b, NTASI_T6030_GAIN_Q16_UNITY) == b);

    /* 0.05 * 10 = 0.5 */
    b = ntasi_t6030_scale_f32bits(float_to_bits(0.05f), g10);
    assert(fabsf(bits_to_float(b) - 0.5f) < 1e-6f);

    /* -0.025 * 10 = -0.25 */
    b = ntasi_t6030_scale_f32bits(float_to_bits(-0.025f), g10);
    assert(fabsf(bits_to_float(b) + 0.25f) < 1e-6f);

    /* Saturation to +-1.0f */
    assert(ntasi_t6030_scale_f32bits(float_to_bits(0.2f), g10) == 0x3F800000u);
    assert(ntasi_t6030_scale_f32bits(float_to_bits(-0.2f), g10) == 0xBF800000u);

    /* Zero, NaN, Inf */
    assert(ntasi_t6030_scale_f32bits(0u, g10) == 0u);
    assert(ntasi_t6030_scale_f32bits(0x7FC00000u, g10) == 0u);
    assert(ntasi_t6030_scale_f32bits(0x7F800000u, g10) == 0x3F800000u);
    assert(ntasi_t6030_scale_f32bits(0xFF800000u, g10) == 0xBF800000u);
}

static void test_soft_limiter(void)
{
    int64_t x;
    int32_t prev = INT32_MIN;

    /* Exact linear below 0.75 FS */
    assert(ntasi_t6030_soft_limit_s32(0) == 0);
    assert(ntasi_t6030_soft_limit_s32(0x40000000LL) == 0x40000000);
    assert(ntasi_t6030_soft_limit_s32(-0x40000000LL) == -0x40000000);
    assert(ntasi_t6030_soft_limit_s32(0x60000000LL) == 0x60000000);
    assert(ntasi_t6030_soft_limit_s32(-0x60000000LL) == -0x60000000);

    /* Smooth compression above 0.75 FS, monotonically non-decreasing, never wraps */
    for (x = -0x200000000LL; x <= 0x200000000LL; x += 0x04000000LL) {
        int32_t y = ntasi_t6030_soft_limit_s32(x);
        assert(y >= prev);
        prev = y;
    }

    /* Extreme values clamp cleanly */
    assert(ntasi_t6030_soft_limit_s32((int64_t)100 * (int64_t)INT32_MAX) == INT32_MAX);
    assert(ntasi_t6030_soft_limit_s32(-(int64_t)100 * (int64_t)INT32_MAX) == INT32_MIN);
}

static void test_convert_2ch_and_dc_block(void)
{
    struct ntasi_t6030_mic_dsp dsp;
    uint32_t src[480 * 3];
    int16_t out16[480 * 2];
    int32_t out32[480 * 2];
    uint32_t outf[480 * 2];
    size_t i;

    /* Constant DC bias across all 3 capsules -> zero output immediately (no pop) */
    ntasi_t6030_mic_dsp_init(&dsp, 22u);
    for (i = 0u; i < 480u; i++) {
        src[i * 3u + 0u] = float_to_bits(0.0002f);
        src[i * 3u + 1u] = float_to_bits(0.0002f);
        src[i * 3u + 2u] = float_to_bits(0.0002f);
    }
    ntasi_t6030_convert_hpai_frames(&dsp, src, (uint8_t *)out16, 480u, 2u, 16u, false);
    for (i = 0u; i < 480u; i++) {
        assert(out16[i * 2u + 0u] == 0);
        assert(out16[i * 2u + 1u] == 0);
    }

    /* 1 kHz sine with asymmetric mic gains (0.01, 0.02, 0.015 -> avg 0.015) + DC bias:
     * At +20 dB (10x), peak should land right at ~0.15 FS (centered L == R) in all 2ch formats. */
    for (i = 0u; i < 480u; i++) {
        float s = sinf(2.0f * 3.14159265f * 1000.0f * (float)i / 48000.0f);
        src[i * 3u + 0u] = float_to_bits(0.0001f + 0.010f * s);
        src[i * 3u + 1u] = float_to_bits(0.0002f + 0.020f * s);
        src[i * 3u + 2u] = float_to_bits(0.00015f + 0.015f * s);
    }

    /* 2ch s16 */
    ntasi_t6030_mic_dsp_init(&dsp, 20u);
    ntasi_t6030_convert_hpai_frames(&dsp, src, (uint8_t *)out16, 480u, 2u, 16u, false);
    {
        int peak = 0;
        for (i = 0u; i < 480u; i++) {
            int v = out16[i * 2u + 0u];
            assert(out16[i * 2u + 0u] == out16[i * 2u + 1u]); /* L == R centered */
            if (v < 0) v = -v;
            if (v > peak) peak = v;
        }
        /* Expected peak: 0.15 * 32768 = 4915 */
        assert(peak >= 4800 && peak <= 5050);
    }

    /* 2ch s32 */
    ntasi_t6030_mic_dsp_init(&dsp, 20u);
    ntasi_t6030_convert_hpai_frames(&dsp, src, (uint8_t *)out32, 480u, 2u, 32u, false);
    for (i = 0u; i < 480u; i++) {
        assert(out32[i * 2u + 0u] == out32[i * 2u + 1u]);
    }

    /* 2ch f32 */
    ntasi_t6030_mic_dsp_init(&dsp, 20u);
    ntasi_t6030_convert_hpai_frames(&dsp, src, (uint8_t *)outf, 480u, 2u, 32u, true);
    {
        float peak = 0.0f;
        for (i = 0u; i < 480u; i++) {
            float v = bits_to_float(outf[i * 2u + 0u]);
            assert(outf[i * 2u + 0u] == outf[i * 2u + 1u]);
            if (fabsf(v) > peak) peak = fabsf(v);
        }
        assert(peak > 0.145f && peak < 0.155f);
    }
}

static void test_convert_3ch_discrete(void)
{
    struct ntasi_t6030_mic_dsp dsp;
    uint32_t src[3] = {
        float_to_bits(0.01f),
        float_to_bits(-0.02f),
        float_to_bits(0.03f)
    };
    uint32_t out[3] = { 0u, 0u, 0u };

    /* 0 dB -> bit-exact passthrough */
    ntasi_t6030_mic_dsp_init(&dsp, 0u);
    ntasi_t6030_convert_hpai_frames(&dsp, src, (uint8_t *)out, 1u, 3u, 32u, true);
    assert(out[0] == src[0] && out[1] == src[1] && out[2] == src[2]);

    /* +20 dB -> discrete 10x per channel */
    ntasi_t6030_mic_dsp_init(&dsp, 20u);
    ntasi_t6030_convert_hpai_frames(&dsp, src, (uint8_t *)out, 1u, 3u, 32u, true);
    assert(fabsf(bits_to_float(out[0]) - 0.10f) < 1e-5f);
    assert(fabsf(bits_to_float(out[1]) + 0.20f) < 1e-5f);
    assert(fabsf(bits_to_float(out[2]) - 0.30f) < 1e-5f);
}

/* ---- Synthetic ADT builder for S4 reload & preservation tests ---------- */

struct test_adt_buf {
    uint8_t  data[8192];
    uint32_t len;
};

static void adt_put32(struct test_adt_buf *b, uint32_t v)
{
    assert(b->len + 4u <= sizeof(b->data));
    b->data[b->len + 0u] = (uint8_t)(v & 0xFFu);
    b->data[b->len + 1u] = (uint8_t)((v >> 8) & 0xFFu);
    b->data[b->len + 2u] = (uint8_t)((v >> 16) & 0xFFu);
    b->data[b->len + 3u] = (uint8_t)((v >> 24) & 0xFFu);
    b->len += 4u;
}

static void adt_put64_at(uint8_t *dst, uint64_t v)
{
    uint32_t i;
    for (i = 0u; i < 8u; i++)
        dst[i] = (uint8_t)((v >> (8u * i)) & 0xFFu);
}

static void adt_put32_at(uint8_t *dst, uint32_t v)
{
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
    dst[2] = (uint8_t)((v >> 16) & 0xFFu);
    dst[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void adt_node_hdr(struct test_adt_buf *b, uint32_t n_props, uint32_t n_children)
{
    adt_put32(b, n_props);
    adt_put32(b, n_children);
}

static void adt_prop(struct test_adt_buf *b, const char *name,
                     const void *val, uint32_t val_len)
{
    uint32_t aligned = (val_len + 3u) & ~3u;
    size_t nlen = strlen(name);
    assert(nlen < 32u);
    assert(b->len + 36u + aligned <= sizeof(b->data));

    memset(b->data + b->len, 0, 32u);
    memcpy(b->data + b->len, name, nlen);
    b->len += 32u;
    adt_put32(b, val_len);
    if (val_len > 0u)
        memcpy(b->data + b->len, val, val_len);
    if (aligned > val_len)
        memset(b->data + b->len + val_len, 0, aligned - val_len);
    b->len += aligned;
}

static void adt_prop_str(struct test_adt_buf *b, const char *name, const char *s)
{
    adt_prop(b, name, s, (uint32_t)(strlen(s) + 1u));
}

static void adt_prop_u32(struct test_adt_buf *b, const char *name, uint32_t v)
{
    uint8_t raw[4];
    adt_put32_at(raw, v);
    adt_prop(b, name, raw, 4u);
}

static void make_seg_entry(uint8_t out[32], uint64_t phys, uint64_t remap, uint32_t size)
{
    memset(out, 0, 32u);
    adt_put64_at(out + 0u, phys);
    adt_put64_at(out + 16u, remap);
    adt_put32_at(out + 24u, size);
}

static void make_dapf_entry(uint8_t out[52], uint64_t start, uint64_t end)
{
    memset(out, 0, 52u);
    adt_put64_at(out + 0u, start);
    adt_put64_at(out + 8u, end);
}

static uint32_t make_cal_blob(uint8_t *out, size_t cap, const uint8_t *payload, uint32_t plen)
{
    assert(4u + 8u + plen <= cap);
    out[0] = 0u;
    out[1] = 0u;
    out[2] = 1u; /* packet count = 1 */
    out[3] = 1u; /* version = 1 */
    adt_put32_at(out + 4u, 0u);   /* loc = 0 */
    adt_put32_at(out + 8u, plen); /* len */
    memcpy(out + 12u, payload, plen);
    return 12u + plen;
}

static void build_adt_image(struct test_adt_buf *b, bool relocated_s4)
{
    uint8_t segs[64];
    uint8_t dup_seg[32];
    uint8_t dapf[104];
    uint8_t cal_buf[32];
    uint32_t cal_len;

    memset(b, 0, sizeof(*b));

    /* /device-tree (1 prop: name, 1 child: arm-io) */
    adt_node_hdr(b, 1u, 1u);
    adt_prop_str(b, "name", "device-tree");

    /* /device-tree/arm-io (1 prop: name, 2 children: aop, dart-aop) */
    adt_node_hdr(b, 1u, 2u);
    adt_prop_str(b, "name", "arm-io");

    /* /device-tree/arm-io/aop (2 props: name, segment-ranges; 1 child: iop-aop-nub) */
    adt_node_hdr(b, 2u, 1u);
    adt_prop_str(b, "name", "aop");
    if (!relocated_s4) {
        make_seg_entry(segs + 0u,  0x10080000000ULL, 0x10000000000ULL, 0x40000u);
        make_seg_entry(segs + 32u, 0x10080040000ULL, 0x10000040000ULL, 0x20000u);
    } else {
        make_seg_entry(segs + 0u,  0x10090000000ULL, 0x10000000000ULL, 0x40000u);
        make_seg_entry(segs + 32u, 0x10090040000ULL, 0x10000040000ULL, 0x20000u);
    }
    adt_prop(b, "segment-ranges", segs, sizeof(segs));

    if (!relocated_s4) {
        /* iop-aop-nub: 2 props (name + dup segment-ranges), 4 children */
        adt_node_hdr(b, 2u, 4u);
        adt_prop_str(b, "name", "iop-aop-nub");
        make_seg_entry(dup_seg, 0x10080000000ULL, 0x10000000000ULL, 0x40000u);
        adt_prop(b, "segment-ranges", dup_seg, sizeof(dup_seg));

        /* accel (3 props: name + 2 cal blobs) */
        {
            const uint8_t p0[8] = { 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8 };
            const uint8_t p1[6] = { 0xB1, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6 };
            adt_node_hdr(b, 3u, 0u);
            adt_prop_str(b, "name", "accel");
            cal_len = make_cal_blob(cal_buf, sizeof(cal_buf), p0, sizeof(p0));
            adt_prop(b, "accel-range-intr-cal", cal_buf, cal_len);
            cal_len = make_cal_blob(cal_buf, sizeof(cal_buf), p1, sizeof(p1));
            adt_prop(b, "accel-nominal-extr-cal", cal_buf, cal_len);
        }

        /* gyro (2 props: name + 1 cal blob) */
        {
            const uint8_t g0[4] = { 0xC1, 0xC2, 0xC3, 0xC4 };
            adt_node_hdr(b, 2u, 0u);
            adt_prop_str(b, "name", "gyro");
            cal_len = make_cal_blob(cal_buf, sizeof(cal_buf), g0, sizeof(g0));
            adt_prop(b, "gyro-range-intr-cal", cal_buf, cal_len);
        }

        /* audio-pdm2 (custom non-J514s scalars) */
        adt_node_hdr(b, 7u, 0u);
        adt_prop_str(b, "name", "audio-pdm2");
        adt_prop_u32(b, "bytesPerSample", 4u);
        adt_prop_u32(b, "pdmFrequency", 3072000u);
        adt_prop_u32(b, "channelPolaritySelect", 512u);
        adt_prop_u32(b, "channelPhaseSelect", 1u);
        adt_prop_u32(b, "micTurnOnTimeMs", 35u);
        adt_prop_u32(b, "micSettleTimeMs", 75u);

        /* hfdc-2400000 (16-byte coefficients) */
        {
            const uint8_t ratios[3] = { 2u, 4u, 8u };
            const uint8_t coeffs[16] = {
                0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18,
                0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28
            };
            adt_node_hdr(b, 5u, 0u);
            adt_prop_str(b, "name", "hfdc-2400000");
            adt_prop_u32(b, "latency", 12u);
            adt_prop(b, "ratios", ratios, sizeof(ratios));
            adt_prop_u32(b, "filterLengths", 0x01020304u);
            adt_prop(b, "coefficients", coeffs, sizeof(coeffs));
        }
    } else {
        /* Relocated S4 ADT: omit accel[1], gyro, and optional PDM scalars;
         * shrink HFDC coeffs from 16 -> 8 bytes to verify full reset. */
        adt_node_hdr(b, 1u, 3u);
        adt_prop_str(b, "name", "iop-aop-nub");

        /* accel (only accel-range-intr-cal) */
        {
            const uint8_t p0[4] = { 0xD1, 0xD2, 0xD3, 0xD4 };
            adt_node_hdr(b, 2u, 0u);
            adt_prop_str(b, "name", "accel");
            cal_len = make_cal_blob(cal_buf, sizeof(cal_buf), p0, sizeof(p0));
            adt_prop(b, "accel-range-intr-cal", cal_buf, cal_len);
        }

        /* audio-pdm2 (only bytesPerSample + pdmFrequency; omitted fields must reset to defaults) */
        adt_node_hdr(b, 3u, 0u);
        adt_prop_str(b, "name", "audio-pdm2");
        adt_prop_u32(b, "bytesPerSample", 3u);
        adt_prop_u32(b, "pdmFrequency", 2400000u);

        /* hfdc-2400000 (shorter 8-byte coefficients) */
        {
            const uint8_t ratios[3] = { 1u, 2u, 4u };
            const uint8_t coeffs[8] = { 0x91, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98 };
            adt_node_hdr(b, 5u, 0u);
            adt_prop_str(b, "name", "hfdc-2400000");
            adt_prop_u32(b, "latency", 7u);
            adt_prop(b, "ratios", ratios, sizeof(ratios));
            adt_prop_u32(b, "filterLengths", 0x05060708u);
            adt_prop(b, "coefficients", coeffs, sizeof(coeffs));
        }
    }

    /* /device-tree/arm-io/dart-aop (2 props: name, dapf-instance-0) */
    adt_node_hdr(b, 2u, 0u);
    adt_prop_str(b, "name", "dart-aop");
    if (!relocated_s4) {
        make_dapf_entry(dapf + 0u,  0x200000000ULL, 0x200003FFFULL);
        make_dapf_entry(dapf + 52u, 0x200010000ULL, 0x200013FFFULL);
    } else {
        make_dapf_entry(dapf + 0u,  0x200020000ULL, 0x200023FFFULL);
        make_dapf_entry(dapf + 52u, 0x200030000ULL, 0x200033FFFULL);
    }
    adt_prop(b, "dapf-instance-0", dapf, sizeof(dapf));
}

static void test_adt_s4_reload_and_failure_preservation(void)
{
    struct ntasi_t6030_adt_data adt;
    struct ntasi_t6030_adt_data saved;
    struct test_adt_buf adt1;
    struct test_adt_buf adt2;
    const uint8_t garbage[64] = { 0xFF, 0xFF, 0xFF, 0xFF };
    uint32_t i;

    memset(&adt, 0, sizeof(adt));
    build_adt_image(&adt1, false);
    build_adt_image(&adt2, true);

    /* 1. Initial boot seeds J514s PDM defaults even if ADT map fails. */
    ntasi_t6030_adt_seed_defaults(&adt);
    assert(adt.pdm_bytes_per_sample == 3u);
    assert(adt.pdm_clock_source == NTASI_AOP_PDM_CLOCK_SOURCE);
    assert(adt.pdm_frequency == 2400000u);
    assert(adt.pdm_mic_turn_on_ms == 20u);
    assert(adt.pdm_mic_settle_ms == 50u);
    assert(!ntasi_t6030_adt_load_bytes(&adt, NULL, 0u));
    assert(!ntasi_t6030_adt_load_bytes(&adt, garbage, sizeof(garbage)));
    assert(adt.pdm_bytes_per_sample == 3u);
    assert(adt.fw_seg_count == 0u);

    /* 2. Initial valid ADT load populates FW segs (deduped), DAPF, cal, PDM, HFDC. */
    assert(ntasi_t6030_adt_load_bytes(&adt, adt1.data, adt1.len));
    assert(adt.fw_seg_count == 2u);
    assert(adt.fw_segs[0].phys == 0x10080000000ULL);
    assert(adt.fw_segs[0].remap == 0x10000000000ULL);
    assert(adt.fw_segs[1].phys == 0x10080040000ULL);
    assert(adt.dapf_win_count == 2u);
    assert(adt.dapf_wins[0].start == 0x200000000ULL);
    assert(adt.dapf_wins[1].start == 0x200010000ULL);
    assert(adt.sensor_cal_mask == ((1u << 0) | (1u << 1) | (1u << 3)));
    assert(adt.accel_cal[0].len == 8u && adt.accel_cal[0].data[0] == 0xA1u);
    assert(adt.accel_cal[1].len == 6u && adt.accel_cal[1].data[0] == 0xB1u);
    assert(adt.gyro_cal[0].len == 4u && adt.gyro_cal[0].data[0] == 0xC1u);
    assert(adt.adt_pdm_found);
    assert(adt.pdm_bytes_per_sample == 4u);
    assert(adt.pdm_frequency == 3072000u);
    assert(adt.pdm_channel_polarity == 512u);
    assert(adt.pdm_channel_phase == 1u);
    assert(adt.pdm_mic_turn_on_ms == 35u);
    assert(adt.pdm_mic_settle_ms == 75u);
    assert(adt.adt_hfdc_found);
    assert(adt.hfdc_latency == 12u);
    assert(adt.hfdc_ratios[0] == 2u && adt.hfdc_ratios[1] == 4u && adt.hfdc_ratios[2] == 8u);
    assert(adt.hfdc_filter_lengths == 0x01020304u);
    assert(adt.hfdc_coeff_bytes == 16u);
    assert(adt.hfdc_coeffs[0] == 0x11u && adt.hfdc_coeffs[15] == 0x28u);

    /* 3. Failed ADT map on S4 reload MUST NOT wipe or overwrite prior ADT data. */
    saved = adt;
    ntasi_t6030_adt_seed_defaults(&adt);
    assert(!ntasi_t6030_adt_load_bytes(&adt, NULL, 0u));
    assert(memcmp(&adt, &saved, sizeof(adt)) == 0);
    assert(!ntasi_t6030_adt_load_bytes(&adt, garbage, sizeof(garbage)));
    assert(memcmp(&adt, &saved, sizeof(adt)) == 0);

    /* 4. Successful S4 reload picks up relocated PAs with zero DAPF/seg duplication
     *    and clears omitted cal/PDM/HFDC fields cleanly. */
    ntasi_t6030_adt_seed_defaults(&adt);
    assert(ntasi_t6030_adt_load_bytes(&adt, adt2.data, adt2.len));
    assert(adt.fw_seg_count == 2u);
    assert(adt.fw_segs[0].phys == 0x10090000000ULL);
    assert(adt.fw_segs[1].phys == 0x10090040000ULL);
    assert(adt.dapf_win_count == 2u);
    assert(adt.dapf_wins[0].start == 0x200020000ULL);
    assert(adt.dapf_wins[1].start == 0x200030000ULL);
    assert(adt.sensor_cal_mask == (1u << 0));
    assert(adt.accel_cal[0].len == 4u && adt.accel_cal[0].data[0] == 0xD1u);
    assert(adt.accel_cal[1].len == 0u && adt.accel_cal[1].data[0] == 0u);
    assert(adt.gyro_cal[0].len == 0u && adt.gyro_cal[0].data[0] == 0u);
    assert(adt.adt_pdm_found);
    assert(adt.pdm_bytes_per_sample == 3u);
    assert(adt.pdm_frequency == 2400000u);
    assert(adt.pdm_channel_polarity == 256u);
    assert(adt.pdm_channel_phase == 0u);
    assert(adt.pdm_mic_turn_on_ms == 20u);
    assert(adt.pdm_mic_settle_ms == 50u);
    assert(adt.adt_hfdc_found);
    assert(adt.hfdc_latency == 7u);
    assert(adt.hfdc_ratios[0] == 1u && adt.hfdc_ratios[1] == 2u && adt.hfdc_ratios[2] == 4u);
    assert(adt.hfdc_filter_lengths == 0x05060708u);
    assert(adt.hfdc_coeff_bytes == 8u);
    assert(adt.hfdc_coeffs[0] == 0x91u && adt.hfdc_coeffs[7] == 0x98u);
    for (i = 8u; i < 16u; i++)
        assert(adt.hfdc_coeffs[i] == 0u);

    /* 5. Repeated S4 reloads never grow FwSegCount or DapfWinCount. */
    for (i = 0u; i < 10u; i++) {
        assert(ntasi_t6030_adt_load_bytes(&adt, adt2.data, adt2.len));
        assert(adt.fw_seg_count == 2u);
        assert(adt.dapf_win_count == 2u);
    }
}

static void test_should_resume_stream(void)
{
    unsigned mask;

    /* Exhaustively check all 16 combinations of
     * (aop_booted, audio_configured, stream_running, dma_active). */
    for (mask = 0u; mask < 16u; mask++) {
        bool aop_booted = (mask & 1u) != 0u;
        bool audio_configured = (mask & 2u) != 0u;
        bool stream_running = (mask & 4u) != 0u;
        bool dma_active = (mask & 8u) != 0u;
        bool expected = aop_booted && audio_configured && stream_running && !dma_active;

        assert(ntasi_t6030_should_resume_stream(
                   aop_booted, audio_configured, stream_running, dma_active) == expected);
    }

    /* Key named D3->D0 scenarios */
    assert(ntasi_t6030_should_resume_stream(true, true, true, false));   /* active stream resumes */
    assert(!ntasi_t6030_should_resume_stream(true, true, true, true));   /* already active -> skip */
    assert(!ntasi_t6030_should_resume_stream(true, true, false, false)); /* idle/paused -> skip */
    assert(!ntasi_t6030_should_resume_stream(true, false, true, false)); /* audio unconfigured -> skip */
    assert(!ntasi_t6030_should_resume_stream(false, false, true, false));/* RESUME_LOST / boot fail */
}

int main(void)
{
    test_gain_table();
    test_s32_to_f32bits();
    test_scale_f32bits();
    test_soft_limiter();
    test_convert_2ch_and_dc_block();
    test_convert_3ch_discrete();
    test_adt_s4_reload_and_failure_preservation();
    test_should_resume_stream();
    printf("AppleAopT6030CoreTests: all tests passed\n");
    return 0;
}
