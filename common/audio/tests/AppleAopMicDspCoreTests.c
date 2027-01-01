/* SPDX-License-Identifier: MIT */
/*
 * Host tests for common/audio/AppleAopMicDspCore.{h,c}.
 * Exercises gain table, IEEE-754 bit conversions, soft limiter, DC blocker,
 * 3-capsule hpai and N-channel downmix, discrete passthrough, and edge cases.
 */

#include "../AppleAopMicDspCore.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;

#define EXPECT_TRUE(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

#define EXPECT_EQ_U32(actual, expected) do { \
    uint32_t _a = (uint32_t)(actual); \
    uint32_t _e = (uint32_t)(expected); \
    if (_a != _e) { \
        fprintf(stderr, "FAIL %s:%d: %s = 0x%08X (%u), expected 0x%08X (%u)\n", \
                __FILE__, __LINE__, #actual, _a, _a, _e, _e); \
        g_failures++; \
    } \
} while (0)

#define EXPECT_EQ_S32(actual, expected) do { \
    int32_t _a = (int32_t)(actual); \
    int32_t _e = (int32_t)(expected); \
    if (_a != _e) { \
        fprintf(stderr, "FAIL %s:%d: %s = %d, expected %d\n", \
                __FILE__, __LINE__, #actual, _a, _e); \
        g_failures++; \
    } \
} while (0)

static uint32_t f32_to_bits(float v)
{
    uint32_t bits = 0u;
    memcpy(&bits, &v, sizeof(bits));
    return bits;
}

static float bits_to_f32(uint32_t bits)
{
    float v = 0.0f;
    memcpy(&v, &bits, sizeof(v));
    return v;
}

static void test_gain_table_and_init(void)
{
    struct ntasi_aop_mic_dsp dsp;
    uint32_t db;

    EXPECT_EQ_U32(ntasi_aop_mic_gain_db_to_q16(0u), 65536u);
    EXPECT_EQ_U32(ntasi_aop_mic_gain_db_to_q16(20u), 655360u);
    EXPECT_EQ_U32(ntasi_aop_mic_gain_db_to_q16(22u), 825049u);
    EXPECT_EQ_U32(ntasi_aop_mic_gain_db_to_q16(36u), 4135042u);
    EXPECT_EQ_U32(ntasi_aop_mic_gain_db_to_q16(99u), 4135042u);
    EXPECT_EQ_U32(ntasi_aop_mic_gain_db_to_q16(UINT32_MAX), 4135042u);

    /* Table must match round(65536 * 10^(db/20)) within +-1 LSB and be monotonic. */
    for (db = 0u; db <= NTASI_AOP_MIC_MAX_GAIN_DB; db++) {
        uint32_t q16 = ntasi_aop_mic_gain_db_to_q16(db);
        double ideal = 65536.0 * pow(10.0, (double)db / 20.0);
        double diff = fabs((double)q16 - ideal);
        EXPECT_TRUE(diff <= 1.0);
        if (db > 0u)
            EXPECT_TRUE(q16 > ntasi_aop_mic_gain_db_to_q16(db - 1u));
    }

    ntasi_aop_mic_dsp_init(NULL, 22u); /* must not crash */

    ntasi_aop_mic_dsp_init(&dsp, 0u);
    EXPECT_EQ_U32(dsp.gain_db, 0u);
    EXPECT_EQ_U32(dsp.gain_q16, NTASI_AOP_MIC_GAIN_Q16_UNITY);
    EXPECT_TRUE(!dsp.dc_block);
    EXPECT_TRUE(!dsp.dc_init);

    ntasi_aop_mic_dsp_init(&dsp, 22u);
    EXPECT_EQ_U32(dsp.gain_db, 22u);
    EXPECT_EQ_U32(dsp.gain_q16, 825049u);
    EXPECT_TRUE(dsp.dc_block);
    EXPECT_TRUE(!dsp.dc_init);

    ntasi_aop_mic_dsp_init(&dsp, 100u);
    EXPECT_EQ_U32(dsp.gain_db, NTASI_AOP_MIC_MAX_GAIN_DB);
    EXPECT_EQ_U32(dsp.gain_q16, 4135042u);
    EXPECT_TRUE(dsp.dc_block);
}

static void test_f32_s32_s16_edge_cases(void)
{
    /* +0.0, -0.0, subnormals, tiny values */
    EXPECT_EQ_S32(ntasi_aop_mic_f32bits_to_s32(0x00000000u), 0);
    EXPECT_EQ_S32(ntasi_aop_mic_f32bits_to_s32(0x80000000u), 0);
    EXPECT_EQ_S32(ntasi_aop_mic_f32bits_to_s32(0x00000001u), 0);
    EXPECT_EQ_S32(ntasi_aop_mic_f32bits_to_s32(0x807FFFFFu), 0);
    EXPECT_EQ_S32(ntasi_aop_mic_f32bits_to_s32(f32_to_bits(1e-12f)), 0);

    /* NaN -> 0; +-Inf -> saturate */
    EXPECT_EQ_S32(ntasi_aop_mic_f32bits_to_s32(0x7FC00000u), 0);
    EXPECT_EQ_S32(ntasi_aop_mic_f32bits_to_s32(0xFFC00001u), 0);
    EXPECT_EQ_S32(ntasi_aop_mic_f32bits_to_s32(0x7F800000u), INT32_MAX);
    EXPECT_EQ_S32(ntasi_aop_mic_f32bits_to_s32(0xFF800000u), INT32_MIN);

    /* +-1.0 and beyond -> saturate */
    EXPECT_EQ_S32(ntasi_aop_mic_f32bits_to_s32(f32_to_bits(1.0f)), INT32_MAX);
    EXPECT_EQ_S32(ntasi_aop_mic_f32bits_to_s32(f32_to_bits(-1.0f)), INT32_MIN);
    EXPECT_EQ_S32(ntasi_aop_mic_f32bits_to_s32(f32_to_bits(4.0f)), INT32_MAX);
    EXPECT_EQ_S32(ntasi_aop_mic_f32bits_to_s32(f32_to_bits(-4.0f)), INT32_MIN);

    /* Exact power-of-two fractions */
    EXPECT_EQ_S32(ntasi_aop_mic_f32bits_to_s32(f32_to_bits(0.5f)), 0x40000000);
    EXPECT_EQ_S32(ntasi_aop_mic_f32bits_to_s32(f32_to_bits(-0.5f)), -0x40000000);
    EXPECT_EQ_S32(ntasi_aop_mic_f32bits_to_s32(f32_to_bits(0.25f)), 0x20000000);

    /* s16 wrapper */
    EXPECT_EQ_S32(ntasi_aop_mic_f32bits_to_s16(f32_to_bits(0.5f)), 0x4000);
    EXPECT_EQ_S32(ntasi_aop_mic_f32bits_to_s16(f32_to_bits(-0.5f)), -0x4000);
    EXPECT_EQ_S32(ntasi_aop_mic_f32bits_to_s16(f32_to_bits(1.0f)), 32767);
    EXPECT_EQ_S32(ntasi_aop_mic_f32bits_to_s16(f32_to_bits(-1.0f)), -32768);
    EXPECT_EQ_S32(ntasi_aop_mic_f32bits_to_s16(0x7FC00000u), 0);

    /* s32 -> f32bits */
    EXPECT_EQ_U32(ntasi_aop_mic_s32_to_f32bits(0), 0u);
    EXPECT_EQ_U32(ntasi_aop_mic_s32_to_f32bits(INT32_MIN), f32_to_bits(-1.0f));
    EXPECT_EQ_U32(ntasi_aop_mic_s32_to_f32bits(INT32_MAX), f32_to_bits(1.0f));
    EXPECT_EQ_U32(ntasi_aop_mic_s32_to_f32bits(0x40000000), f32_to_bits(0.5f));
    EXPECT_EQ_U32(ntasi_aop_mic_s32_to_f32bits(-0x40000000), f32_to_bits(-0.5f));
    EXPECT_TRUE(fabsf(bits_to_f32(ntasi_aop_mic_s32_to_f32bits(1)) - ldexpf(1.0f, -31)) < 1e-12f);
    EXPECT_TRUE(fabsf(bits_to_f32(ntasi_aop_mic_s32_to_f32bits(-1)) + ldexpf(1.0f, -31)) < 1e-12f);
}

static void test_scale_f32bits(void)
{
    uint32_t g20 = ntasi_aop_mic_gain_db_to_q16(20u); /* 10x */
    uint32_t bits;

    /* Unity gain is bit-exact passthrough (including -0.0 and NaN payload). */
    EXPECT_EQ_U32(ntasi_aop_mic_scale_f32bits(0x80000000u, 65536u), 0x80000000u);
    EXPECT_EQ_U32(ntasi_aop_mic_scale_f32bits(0x3DCCCCCDu, 65536u), 0x3DCCCCCDu);

    /* Zero, subnormal, NaN, Inf, zero gain */
    EXPECT_EQ_U32(ntasi_aop_mic_scale_f32bits(0x00000000u, g20), 0u);
    EXPECT_EQ_U32(ntasi_aop_mic_scale_f32bits(0x80000000u, g20), 0u);
    EXPECT_EQ_U32(ntasi_aop_mic_scale_f32bits(0x00000001u, g20), 0u);
    EXPECT_EQ_U32(ntasi_aop_mic_scale_f32bits(0x7FC00000u, g20), 0u);
    EXPECT_EQ_U32(ntasi_aop_mic_scale_f32bits(0x7F800000u, g20), f32_to_bits(1.0f));
    EXPECT_EQ_U32(ntasi_aop_mic_scale_f32bits(0xFF800000u, g20), f32_to_bits(-1.0f));
    EXPECT_EQ_U32(ntasi_aop_mic_scale_f32bits(f32_to_bits(0.5f), 0u), 0u);

    /* +20 dB (10x): 0.02 -> 0.2, -0.02 -> -0.2; 0.25 -> clamped to +1.0 */
    bits = ntasi_aop_mic_scale_f32bits(f32_to_bits(0.02f), g20);
    EXPECT_TRUE(fabsf(bits_to_f32(bits) - 0.2f) < 1e-4f);
    bits = ntasi_aop_mic_scale_f32bits(f32_to_bits(-0.02f), g20);
    EXPECT_TRUE(fabsf(bits_to_f32(bits) + 0.2f) < 1e-4f);
    EXPECT_EQ_U32(ntasi_aop_mic_scale_f32bits(f32_to_bits(0.25f), g20), f32_to_bits(1.0f));
    EXPECT_EQ_U32(ntasi_aop_mic_scale_f32bits(f32_to_bits(-0.25f), g20), f32_to_bits(-1.0f));

    /* Huge gain_q16 must clamp safely without uint64 overflow. */
    EXPECT_EQ_U32(ntasi_aop_mic_scale_f32bits(f32_to_bits(0.1f), UINT32_MAX),
                  f32_to_bits(1.0f));
}

static void test_soft_limiter_monotonic_and_extremes(void)
{
    int64_t probes[] = {
        INT64_MIN,
        -(1LL << 45),
        -(1LL << 36),
        -(int64_t)0xC0000000LL,
        -(int64_t)0x7FFFFFFFLL,
        -(int64_t)0x60000001LL,
        -(int64_t)0x60000000LL,
        -0x20000000LL,
        0LL,
        0x20000000LL,
        0x60000000LL,
        0x60000001LL,
        0x7FFFFFFFLL,
        0xC0000000LL,
        (1LL << 36),
        (1LL << 45),
        INT64_MAX
    };
    size_t i;
    int32_t prev = INT32_MIN;

    /* Linear below 0.75 FS */
    EXPECT_EQ_S32(ntasi_aop_mic_soft_limit_s32(0), 0);
    EXPECT_EQ_S32(ntasi_aop_mic_soft_limit_s32(0x60000000LL), 0x60000000);
    EXPECT_EQ_S32(ntasi_aop_mic_soft_limit_s32(-0x60000000LL), -0x60000000);

    /* Extreme values must never overflow or trigger UB */
    EXPECT_EQ_S32(ntasi_aop_mic_soft_limit_s32(INT64_MIN), INT32_MIN);
    EXPECT_EQ_S32(ntasi_aop_mic_soft_limit_s32(INT64_MAX), INT32_MAX);

    /* Strictly non-decreasing across entire range; smooth compression in knee. */
    for (i = 0u; i < sizeof(probes) / sizeof(probes[0]); i++) {
        int32_t out = ntasi_aop_mic_soft_limit_s32(probes[i]);
        EXPECT_TRUE(out >= prev);
        prev = out;
    }

    /* At 2.0 FS input, output must be strictly between 0.75 FS and 1.0 FS. */
    {
        int32_t knee = ntasi_aop_mic_soft_limit_s32(0x100000000LL);
        EXPECT_TRUE(knee > 0x60000000 && knee < INT32_MAX);
        EXPECT_EQ_S32(ntasi_aop_mic_soft_limit_s32(-0x100000000LL), -knee);
    }
}

static void test_dc_blocker_and_hpai_preamp(void)
{
    struct ntasi_aop_mic_dsp dsp;
    uint32_t src[16 * 3];
    uint32_t long_src[2048 * 3];
    int16_t dst_s16[16 * 2];
    int16_t long_s16[2048 * 2];
    int32_t dst_s32[16];
    uint32_t dst_f32[16 * 2];
    size_t i;

    /* Constant DC offset across 3 capsules must produce ZERO startup pop! */
    ntasi_aop_mic_dsp_init(&dsp, NTASI_AOP_MIC_DEFAULT_GAIN_DB);
    for (i = 0u; i < 16u; i++) {
        src[i * 3u + 0u] = f32_to_bits(0.01f);
        src[i * 3u + 1u] = f32_to_bits(0.01f);
        src[i * 3u + 2u] = f32_to_bits(0.01f);
    }
    ntasi_aop_mic_convert_hpai_frames(&dsp, src, (uint8_t *)dst_s16, 16u, 2u, 16u, false);
    for (i = 0u; i < 16u; i++) {
        EXPECT_EQ_S32(dst_s16[i * 2u + 0u], 0);
        EXPECT_EQ_S32(dst_s16[i * 2u + 1u], 0);
    }

    /* Alternating AC wave with +0.02 DC bias and uneven capsules:
     * avg(0.005, 0.010, 0.015) = 0.010 AC -> * 12.59 (+22 dB) ~= 0.1259 FS (~4125 in s16).
     * After DC blocker settles (~2048 frames), DC bias is rejected and L == R. */
    ntasi_aop_mic_dsp_init(&dsp, 22u);
    for (i = 0u; i < 2048u; i++) {
        float sign = ((i & 1u) == 0u) ? 1.0f : -1.0f;
        long_src[i * 3u + 0u] = f32_to_bits(0.02f + sign * 0.005f);
        long_src[i * 3u + 1u] = f32_to_bits(0.02f + sign * 0.010f);
        long_src[i * 3u + 2u] = f32_to_bits(0.02f + sign * 0.015f);
    }
    ntasi_aop_mic_convert_hpai_frames(&dsp, long_src, (uint8_t *)long_s16, 2048u, 2u, 16u, false);
    for (i = 0u; i < 2048u; i++) {
        EXPECT_EQ_S32(long_s16[i * 2u + 0u], long_s16[i * 2u + 1u]);
    }
    EXPECT_TRUE(long_s16[2046 * 2] > 3800 && long_s16[2046 * 2] < 4450);
    EXPECT_TRUE(long_s16[2047 * 2] < -3800 && long_s16[2047 * 2] > -4450);

    /* Mono s32 and stereo f32 outputs starting at zero crossing (frame 0 == 0.0)
     * produce matching +20 dB (10x) amplitude immediately. */
    for (i = 0u; i < 16u; i++) {
        float v = (i == 0u) ? 0.0f : (((i & 1u) == 0u) ? 0.01f : -0.01f);
        src[i * 3u + 0u] = f32_to_bits(v);
        src[i * 3u + 1u] = f32_to_bits(v);
        src[i * 3u + 2u] = f32_to_bits(v);
    }
    ntasi_aop_mic_dsp_init(&dsp, 20u); /* 10x */
    ntasi_aop_mic_convert_hpai_frames(&dsp, src, (uint8_t *)dst_s32, 16u, 1u, 32u, false);
    EXPECT_TRUE(dst_s32[4] > 190000000 && dst_s32[4] < 235000000);

    ntasi_aop_mic_dsp_init(&dsp, 20u);
    ntasi_aop_mic_convert_hpai_frames(&dsp, src, (uint8_t *)dst_f32, 16u, 2u, 32u, true);
    EXPECT_EQ_U32(dst_f32[4 * 2], dst_f32[4 * 2 + 1]);
    EXPECT_TRUE(fabsf(bits_to_f32(dst_f32[4 * 2]) - 0.1f) < 0.01f);
}

static void test_n_channel_downmix_and_discrete_passthrough(void)
{
    struct ntasi_aop_mic_dsp dsp;
    uint32_t src_max[NTASI_AOP_MIC_MAX_SRC_CHANNELS];
    uint32_t raw_in[6];
    uint32_t raw_out[6];
    int32_t mono_out = 0;
    uint32_t c;

    /* 16 channels all at +1.0 must average in int64 without int32 overflow. */
    ntasi_aop_mic_dsp_init(&dsp, 0u);
    for (c = 0u; c < NTASI_AOP_MIC_MAX_SRC_CHANNELS; c++)
        src_max[c] = f32_to_bits(1.0f);
    ntasi_aop_mic_convert_frames(&dsp, src_max, NTASI_AOP_MIC_MAX_SRC_CHANNELS,
                                 (uint8_t *)&mono_out, 1u, 1u, 32u, false);
    EXPECT_EQ_S32(mono_out, INT32_MAX);

    /* 16 channels all at -1.0 must average to INT32_MIN without overflow. */
    for (c = 0u; c < NTASI_AOP_MIC_MAX_SRC_CHANNELS; c++)
        src_max[c] = f32_to_bits(-1.0f);
    ntasi_aop_mic_convert_frames(&dsp, src_max, NTASI_AOP_MIC_MAX_SRC_CHANNELS,
                                 (uint8_t *)&mono_out, 1u, 1u, 32u, false);
    EXPECT_EQ_S32(mono_out, INT32_MIN);

    /* Discrete 3ch float32 at 0 dB is bit-exact passthrough. */
    raw_in[0] = f32_to_bits(0.125f);
    raw_in[1] = f32_to_bits(-0.25f);
    raw_in[2] = 0x80000000u; /* -0.0f preserved bit-exact */
    raw_in[3] = f32_to_bits(0.05f);
    raw_in[4] = f32_to_bits(-0.05f);
    raw_in[5] = f32_to_bits(0.5f);
    ntasi_aop_mic_dsp_init(&dsp, 0u);
    ntasi_aop_mic_convert_hpai_frames(&dsp, raw_in, (uint8_t *)raw_out, 2u, 3u, 32u, true);
    EXPECT_TRUE(memcmp(raw_in, raw_out, sizeof(raw_in)) == 0);

    /* Discrete 3ch float32 at +20 dB scales channels independently and clips. */
    ntasi_aop_mic_dsp_init(&dsp, 20u);
    ntasi_aop_mic_convert_hpai_frames(&dsp, raw_in, (uint8_t *)raw_out, 2u, 3u, 32u, true);
    EXPECT_EQ_U32(raw_out[0], f32_to_bits(1.0f));
    EXPECT_EQ_U32(raw_out[1], f32_to_bits(-1.0f));
    EXPECT_EQ_U32(raw_out[2], 0u);
    EXPECT_TRUE(fabsf(bits_to_f32(raw_out[3]) - 0.5f) < 1e-4f);
    EXPECT_TRUE(fabsf(bits_to_f32(raw_out[4]) + 0.5f) < 1e-4f);
    EXPECT_EQ_U32(raw_out[5], f32_to_bits(1.0f));
}

static void test_invalid_argument_guards(void)
{
    struct ntasi_aop_mic_dsp dsp;
    uint32_t src[3] = { f32_to_bits(0.25f), f32_to_bits(0.25f), f32_to_bits(0.25f) };
    uint32_t sentinel = 0xDEADBEEFu;

    ntasi_aop_mic_dsp_init(&dsp, 0u);

    /* src_channels == 0 or > 16 must be safe no-ops without modifying dst. */
    ntasi_aop_mic_convert_frames(&dsp, src, 0u, (uint8_t *)&sentinel, 1u, 1u, 32u, false);
    EXPECT_EQ_U32(sentinel, 0xDEADBEEFu);
    ntasi_aop_mic_convert_frames(&dsp, src, 17u, (uint8_t *)&sentinel, 1u, 1u, 32u, false);
    EXPECT_EQ_U32(sentinel, 0xDEADBEEFu);

    /* NULL src/dst or frames == 0 or unsupported dst_channels must not crash. */
    ntasi_aop_mic_convert_frames(&dsp, NULL, 3u, (uint8_t *)&sentinel, 1u, 1u, 32u, false);
    ntasi_aop_mic_convert_frames(&dsp, src, 3u, NULL, 1u, 1u, 32u, false);
    ntasi_aop_mic_convert_frames(&dsp, src, 3u, (uint8_t *)&sentinel, 0u, 1u, 32u, false);
    ntasi_aop_mic_convert_frames(&dsp, src, 3u, (uint8_t *)&sentinel, 1u, 5u, 32u, false);
    EXPECT_EQ_U32(sentinel, 0xDEADBEEFu);

    /* NULL dsp falls back cleanly to default +22 dB DSP without crashing. */
    {
        uint32_t ac[6] = {
            f32_to_bits(0.01f), f32_to_bits(0.01f), f32_to_bits(0.01f),
            f32_to_bits(-0.01f), f32_to_bits(-0.01f), f32_to_bits(-0.01f)
        };
        int16_t out[4] = { 0, 0, 0, 0 };
        ntasi_aop_mic_convert_hpai_frames(NULL, ac, (uint8_t *)out, 2u, 2u, 16u, false);
        EXPECT_EQ_S32(out[0], 0);
        EXPECT_TRUE(out[2] < -4000);
        EXPECT_EQ_S32(out[2], out[3]);
    }
}

int main(void)
{
    test_gain_table_and_init();
    test_f32_s32_s16_edge_cases();
    test_scale_f32bits();
    test_soft_limiter_monotonic_and_extremes();
    test_dc_blocker_and_hpai_preamp();
    test_n_channel_downmix_and_discrete_passthrough();
    test_invalid_argument_guards();

    if (g_failures != 0) {
        fprintf(stderr, "AppleAopMicDspCoreTests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("AppleAopMicDspCoreTests: PASS\n");
    return 0;
}
