/* SPDX-License-Identifier: MIT */
/*
 * Host tests for shared codec register safety helpers in
 * common/audio/AppleTas2764Regs.h and common/audio/AppleCs42l84Regs.h.
 */

#include "../AppleCs42l84Regs.h"
#include "../AppleTas2764Regs.h"

#include <limits.h>
#include <stdio.h>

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
        fprintf(stderr, "FAIL %s:%d: %s = 0x%X (%u), expected 0x%X (%u)\n", \
                __FILE__, __LINE__, #actual, _a, _a, _e, _e); \
        g_failures++; \
    } \
} while (0)

static void test_tas2764_dvc_safety(void)
{
    /* Floor clamp must NEVER return a value below NTASI_TAS2764_DVC_FLOOR (40). */
    EXPECT_EQ_U32(ntasi_tas2764_clamp_dvc_floor(0u, 0u), NTASI_TAS2764_DVC_FLOOR);
    EXPECT_EQ_U32(ntasi_tas2764_clamp_dvc_floor(20u, 10u), NTASI_TAS2764_DVC_FLOOR);
    EXPECT_EQ_U32(ntasi_tas2764_clamp_dvc_floor(40u, 40u), 40u);
    EXPECT_EQ_U32(ntasi_tas2764_clamp_dvc_floor(45u, 60u), 60u);
    EXPECT_EQ_U32(ntasi_tas2764_clamp_dvc_floor(120u, 60u), 120u);
    EXPECT_EQ_U32(ntasi_tas2764_clamp_dvc_floor(255u, 40u), NTASI_TAS2764_DVC_CHIP_MAX);
    EXPECT_EQ_U32(ntasi_tas2764_clamp_dvc_floor(10u, 500u), NTASI_TAS2764_DVC_CHIP_MAX);

    /* Ceiling -> DVC conversion rounds toward quieter attenuation and handles INT32_MIN. */
    EXPECT_EQ_U32(ntasi_tas2764_dvc_for_ceiling_range(0, 40u, NTASI_TAS2764_DVC_CHIP_MAX), 40u);
    EXPECT_EQ_U32(ntasi_tas2764_dvc_for_ceiling_range(500, 0u, NTASI_TAS2764_DVC_CHIP_MAX), 40u);
    EXPECT_EQ_U32(ntasi_tas2764_dvc_for_ceiling_range(-2000, 40u, NTASI_TAS2764_DVC_CHIP_MAX), 40u);
    EXPECT_EQ_U32(ntasi_tas2764_dvc_for_ceiling_range(-2001, 40u, NTASI_TAS2764_DVC_CHIP_MAX), 41u);
    EXPECT_EQ_U32(ntasi_tas2764_dvc_for_ceiling_range(-3050, 40u, NTASI_TAS2764_DVC_LOCKED), 61u);
    EXPECT_EQ_U32(ntasi_tas2764_dvc_for_ceiling_range(INT32_MIN, 40u, NTASI_TAS2764_DVC_CHIP_MAX),
                  NTASI_TAS2764_DVC_CHIP_MAX);
    EXPECT_EQ_U32(ntasi_tas2764_dvc_for_ceiling_range(INT32_MIN, 40u, NTASI_TAS2764_DVC_LOCKED),
                  NTASI_TAS2764_DVC_LOCKED);
    /* If caller passes dvc_max < floor, floor wins safely. */
    EXPECT_EQ_U32(ntasi_tas2764_dvc_for_ceiling_range(-5000, 60u, 20u), 60u);
}

static void test_cs42l84_dac_vol_safety(void)
{
    uint8_t lsb = 0xAAu;
    uint8_t msb = 0xAAu;

    /* Stereo DAC bus routing constant must match ASP_RX_CH2<<4 | ASP_RX_CH1 (0xED). */
    EXPECT_EQ_U32(NTASI_CS42L84_BUS_DAC_SRC_STEREO, 0xEDu);

    /* Positive digital boost must be strictly clamped to 0.0 dB (0x00, 0x00). */
    ntasi_cs42l84_encode_dac_vol_half_db(12, &lsb, &msb);
    EXPECT_EQ_U32(lsb, 0x00u);
    EXPECT_EQ_U32(msb, 0x00u);
    EXPECT_TRUE(!ntasi_cs42l84_dac_vol_is_positive(lsb, msb));

    ntasi_cs42l84_encode_dac_vol_half_db(INT32_MAX, &lsb, &msb);
    EXPECT_EQ_U32(lsb, 0x00u);
    EXPECT_EQ_U32(msb, 0x00u);

    /* -0.5 dB (-1) -> 9-bit two's complement 0x1FF -> lsb=0xFF, msb=0x01. */
    ntasi_cs42l84_encode_dac_vol_half_db(-1, &lsb, &msb);
    EXPECT_EQ_U32(lsb, 0xFFu);
    EXPECT_EQ_U32(msb, 0x01u);
    EXPECT_TRUE(!ntasi_cs42l84_dac_vol_is_positive(lsb, msb));

    /* -20.0 dB (-40) -> 0x1D8 -> lsb=0xD8, msb=0x01. */
    ntasi_cs42l84_encode_dac_vol_half_db(-40, &lsb, &msb);
    EXPECT_EQ_U32(lsb, 0xD8u);
    EXPECT_EQ_U32(msb, 0x01u);
    EXPECT_TRUE(!ntasi_cs42l84_dac_vol_is_positive(lsb, msb));

    /* INT32_MIN clamps to -255 -> 0x101 -> lsb=0x01, msb=0x01. */
    ntasi_cs42l84_encode_dac_vol_half_db(INT32_MIN, &lsb, &msb);
    EXPECT_EQ_U32(lsb, 0x01u);
    EXPECT_EQ_U32(msb, 0x01u);
    EXPECT_TRUE(!ntasi_cs42l84_dac_vol_is_positive(lsb, msb));

    /* NULL output pointers must be tolerated. */
    ntasi_cs42l84_encode_dac_vol_half_db(-40, NULL, NULL);

    /* Positive boost detector catches every > 0.0 dB pair and allows 0 / negative. */
    EXPECT_TRUE(!ntasi_cs42l84_dac_vol_is_positive(0x00u, 0x00u));
    EXPECT_TRUE(ntasi_cs42l84_dac_vol_is_positive(0x01u, 0x00u));
    EXPECT_TRUE(ntasi_cs42l84_dac_vol_is_positive(0x18u, 0x00u));
    EXPECT_TRUE(ntasi_cs42l84_dac_vol_is_positive(0x01u, 0xFEu));
    EXPECT_TRUE(!ntasi_cs42l84_dac_vol_is_positive(0x01u, 0x01u));
    EXPECT_TRUE(!ntasi_cs42l84_dac_vol_is_positive(0xFFu, 0x01u));
}

int main(void)
{
    test_tas2764_dvc_safety();
    test_cs42l84_dac_vol_safety();

    if (g_failures != 0) {
        fprintf(stderr, "AppleAudioRegsTests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("AppleAudioRegsTests: PASS\n");
    return 0;
}
