/* SPDX-License-Identifier: MIT */
/*
 * Host unit tests for AppleDisplayExtIddHdrCore.h:
 *   - Color mode selection (live T6050 4K 144Hz DP table, legacy col=2 table, SDR-only)
 *   - CTA-861 Rev 3 256-byte HDR10 EDID generation & checksums
 *   - Pure-C pow/log2/exp2 accuracy vs <math.h> pow()
 *   - ST 2084 PQ LUT accuracy across 0..10000 nits
 *   - FP16 scRGB -> BT.2020 ST 2084 PQ W30R and sRGB BGRA8 conversions
 *   - R10G10B10A2 -> W30R swap and W30R aspect-fit scaling
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include "../AppleDisplayExtIddHdrCore.h"

static int g_Fail = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
        g_Fail++; \
    } \
} while (0)

static uint16_t FloatToFp16(float f)
{
    uint32_t bits;
    uint32_t sign, exp, mant;
    memcpy(&bits, &f, sizeof(bits));
    sign = (bits >> 16) & 0x8000u;
    exp = (bits >> 23) & 0xFFu;
    mant = bits & 0x7FFFFFu;
    if (exp == 0u) return (uint16_t)sign;
    if (exp == 0xFFu) return (uint16_t)(sign | 0x7C00u | (mant ? 1u : 0u));
    int e16 = (int)exp - 127 + 15;
    if (e16 <= 0) {
        if (e16 < -10) return (uint16_t)sign;
        mant |= 0x800000u;
        uint32_t shift = (uint32_t)(14 - e16);
        return (uint16_t)(sign | (mant >> shift));
    }
    if (e16 >= 31) return (uint16_t)(sign | 0x7BFFu);
    return (uint16_t)(sign | ((uint32_t)e16 << 10) | ((mant + 0x1000u) >> 13));
}

static double RefPqOetf(double y)
{
    const double m1 = 2610.0 / 16384.0;
    const double m2 = 2523.0 / 4096.0 * 128.0;
    const double c1 = 3424.0 / 4096.0;
    const double c2 = 2413.0 / 4096.0 * 32.0;
    const double c3 = 2392.0 / 4096.0 * 32.0;
    if (y <= 0.0) return 0.0;
    if (y >= 1.0) return 1.0;
    double ym1 = pow(y, m1);
    return pow((c1 + c2 * ym1) / (1.0 + c3 * ym1), m2);
}

static double RefPqEotf(double v)
{
    const double m1 = 2610.0 / 16384.0;
    const double m2 = 2523.0 / 4096.0 * 128.0;
    const double c1 = 3424.0 / 4096.0;
    const double c2 = 2413.0 / 4096.0 * 32.0;
    const double c3 = 2392.0 / 4096.0 * 32.0;
    if (v <= 0.0) return 0.0;
    if (v >= 1.0) return 1.0;
    double vp = pow(v, 1.0 / m2);
    double num = (vp > c1) ? (vp - c1) : 0.0;
    double den = c2 - c3 * vp;
    return pow(num / den, 1.0 / m1);
}

static void TestColorModeSelection(void)
{
    APPLE_DISPEXT_COLOR_INFO info;
    IDD_EXT_COLOR_CAPS caps;

    /* Vector 1: live J714s 4K 144Hz DP monitor (DCP FW 27.2, col=3 for BT.2020) */
    memset(&info, 0, sizeof(info));
    info.ActiveColorIdx = 4u;
    info.ColorModeCount = 16u;
    info.Modes[0]  = (APPLE_DISPEXT_COLOR_MODE){1, 1, 2, 1, 48, 0};
    info.Modes[1]  = (APPLE_DISPEXT_COLOR_MODE){1, 3, 2, 1, 48, 0};
    info.Modes[2]  = (APPLE_DISPEXT_COLOR_MODE){1, 3, 1, 1, 48, 0};
    info.Modes[3]  = (APPLE_DISPEXT_COLOR_MODE){1, 1, 1, 1, 48, 0};
    info.Modes[4]  = (APPLE_DISPEXT_COLOR_MODE){1, 1, 1, 1, 32, 0};
    info.Modes[8]  = (APPLE_DISPEXT_COLOR_MODE){1, 3, 2, 1, 40, 0};
    info.Modes[9]  = (APPLE_DISPEXT_COLOR_MODE){1, 3, 1, 1, 40, 0};
    info.Modes[11] = (APPLE_DISPEXT_COLOR_MODE){1, 1, 1, 1, 40, 0};
    info.Modes[12] = (APPLE_DISPEXT_COLOR_MODE){1, 1, 2, 1, 40, 0};
    info.Modes[14] = (APPLE_DISPEXT_COLOR_MODE){1, 3, 2, 4, 48, 0};

    IddExtSelectColorModes(&info, &caps);
    CHECK(caps.HasColorInfo == 1u, "live 4K144 has color info");
    CHECK(caps.SdrColorIdx == 4u, "live 4K144 selects SDR idx 4");
    CHECK(caps.Sdr10Supported == 1u, "live 4K144 supports 10bpc SDR");
    CHECK(caps.Sdr10ColorIdx == 11u, "live 4K144 prefers BT.709 col=1 10bpc SDR idx 11 over idx 9");
    CHECK(caps.HdrSupported == 1u, "live 4K144 supports HDR10");
    CHECK(caps.HdrColorIdx == 8u, "live 4K144 prefers 10bpc bpp=40 col=3 idx 8 over 12bpc idx 1");
    CHECK(caps.HdrLayerColorspace == 2u, "live 4K144 layer colorspace = 2 (ASI_DCP_CLR_BT2020)");
    CHECK(caps.HdrBpp == 40u, "live 4K144 HDR bpp = 40");

    /* Vector 2: legacy DCP FW where BT.2020 is col=2 */
    memset(&info, 0, sizeof(info));
    info.ActiveColorIdx = 0u;
    info.ColorModeCount = 2u;
    info.Modes[0] = (APPLE_DISPEXT_COLOR_MODE){1, 1, 1, 1, 32, 0};
    info.Modes[1] = (APPLE_DISPEXT_COLOR_MODE){1, 2, 2, 1, 40, 0};
    IddExtSelectColorModes(&info, &caps);
    CHECK(caps.Sdr10Supported == 0u, "legacy col=2 without 40bpp SDR has Sdr10Supported=0");
    CHECK(caps.HdrSupported == 1u, "legacy col=2 supports HDR");
    CHECK(caps.HdrColorIdx == 1u, "legacy col=2 selects idx 1");
    CHECK(caps.HdrLayerColorspace == 2u, "legacy col=2 layer cs = 2");

    /* Vector 3: SDR-only monitor */
    memset(&info, 0, sizeof(info));
    info.ActiveColorIdx = 0u;
    info.ColorModeCount = 2u;
    info.Modes[0] = (APPLE_DISPEXT_COLOR_MODE){1, 1, 1, 1, 32, 0};
    info.Modes[1] = (APPLE_DISPEXT_COLOR_MODE){1, 1, 1, 3, 32, 0};
    IddExtSelectColorModes(&info, &caps);
    CHECK(caps.Sdr10Supported == 0u, "SDR-only monitor has Sdr10Supported=0");
    CHECK(caps.HdrSupported == 0u, "SDR-only monitor has HdrSupported=0");
    CHECK(caps.SdrColorIdx == 0u, "SDR-only selects idx 0");
}

static void TestHdrEdid(void)
{
    uint8_t base[128];
    uint8_t hdr[256];
    uint32_t sum0 = 0u, sum1 = 0u, i;

    memset(base, 0, sizeof(base));
    base[0] = 0x00u; base[1] = 0xFFu; base[2] = 0xFFu; base[3] = 0xFFu;
    base[4] = 0xFFu; base[5] = 0xFFu; base[6] = 0xFFu; base[7] = 0x00u;
    base[12] = 2u;   /* port 1 serial */
    base[18] = 1u; base[19] = 4u;
    base[20] = 0xA5u; /* 8bpc DP */

    IddExtAppendHdrCtaBlock(base, hdr);
    CHECK(hdr[12] == 2u, "serial number preserved");
    CHECK(hdr[20] == 0xB5u, "upgraded to 10bpc DisplayPort");
    CHECK(hdr[126] == 1u, "1 CTA-861 extension block");
    for (i = 0u; i < 128u; i++) {
        sum0 += hdr[i];
        sum1 += hdr[128u + i];
    }
    CHECK((sum0 & 0xFFu) == 0u, "EDID block 0 checksum valid");
    CHECK((sum1 & 0xFFu) == 0u, "CTA-861 block 1 checksum valid");
    CHECK(hdr[128] == 0x02u && hdr[129] == 0x03u, "CTA-861 Rev 3 header");
    CHECK(hdr[132] == 0xE3u && hdr[133] == 0x05u && hdr[134] == 0xC0u, "BT.2020 colorimetry block");
    CHECK(hdr[136] == 0xE6u && hdr[137] == 0x06u && hdr[138] == 0x05u && hdr[139] == 0x01u,
          "HDR10 ST2084 static metadata block");
}

static void TestPqAndConversions(void)
{
    static IDD_EXT_HDR_LUTS luts;
    const double testY[] = { 0.0, 1e-6, 1e-5, 1e-4, 0.0005, 0.008, 0.025, 0.1, 0.4, 0.8, 1.0 };
    size_t i;

    memset(&luts, 0, sizeof(luts));
    IddExtInitHdrLuts(&luts);

    /* Verify pure-C pow accuracy vs libm pow */
    for (i = 1u; i < sizeof(testY) / sizeof(testY[0]); i++) {
        double ref = pow(testY[i], 2610.0 / 16384.0);
        double got = IddExtPowD(testY[i], 2610.0 / 16384.0);
        CHECK(fabs(ref - got) < 1e-9, "IddExtPowD matches libm pow to 1e-9");
    }

    /* Verify ST 2084 PQ LUT accuracy (< 1.5 LSB across entire 0..10000 nit curve) */
    for (i = 0u; i < sizeof(testY) / sizeof(testY[0]); i++) {
        double ref10 = RefPqOetf(testY[i]) * 1023.0;
        uint32_t got10 = IddExtLookupPq10(&luts, (float)testY[i]);
        CHECK(fabs((double)got10 - ref10) <= 1.5, "PQ LUT within 1.5 LSB of ST 2084");

        /* Verify double-PQ compensation: PQ_EOTF(Pq2Lut[y]/1023) recovers PQ_OETF(y) */
        uint32_t gotPq2 = IddExtLookupPq2(&luts, (float)testY[i]);
        double wirePq = RefPqEotf((double)gotPq2 / 1023.0);
        CHECK(fabs(wirePq - RefPqOetf(testY[i])) <= 0.005,
              "Pq2Lut roundtrips through dcpext PQ_EOTF to exact ST 2084 wire PQ");
    }

    /* Verify DCP iBoot HDR10 double-PQ FP16, R10A2, BGRA, and 10-bit SDR conversions */
    {
        uint16_t src[4 * 4];
        uint32_t dst[4];
        float vals[4][3] = {
            { 0.0f, 0.0f, 0.0f },
            { 1.0f, 1.0f, 1.0f },     /* 80 nits -> ~945/1023 PQ2 */
            { 12.5f, 12.5f, 12.5f },  /* 1000 nits -> ~992/1023 PQ2 */
            { 125.0f, 125.0f, 125.0f }/* 10000 nits -> 1023/1023 PQ2 */
        };
        for (i = 0u; i < 4u; i++) {
            src[i * 4 + 0] = FloatToFp16(vals[i][0]);
            src[i * 4 + 1] = FloatToFp16(vals[i][1]);
            src[i * 4 + 2] = FloatToFp16(vals[i][2]);
            src[i * 4 + 3] = FloatToFp16(1.0f);
        }
        IddExtConvertFp16ScRgbToW30RDcpHdr(&luts, (const uint8_t *)src, sizeof(src),
                                           (uint8_t *)dst, sizeof(dst), 4u, 1u);
        CHECK(dst[0] == 0xC0000000u, "DCP HDR black -> W30R 0");
        {
            uint32_t r80 = (dst[1] >> 20) & 0x3FFu;
            uint32_t r1k = (dst[2] >> 20) & 0x3FFu;
            CHECK(r80 >= 943u && r80 <= 947u, "DCP HDR 80-nit white -> ~945/1023 PQ2");
            CHECK(r1k >= 990u && r1k <= 994u, "DCP HDR 1000-nit white -> ~992/1023 PQ2");
        }
        CHECK(dst[3] == 0xFFFFFFFFu, "DCP HDR 10000-nit white -> 1023/1023/1023 PQ2");

        /* R10A2 PQ (769 = 1000 nits) -> W30R PQ2 (~992) */
        uint32_t r10Src = (3u << 30) | (769u << 20) | (497u << 10) | 0u; /* R=0, G=497, B=769 */
        uint32_t r10Dst = 0u;
        IddExtConvertR10G10B10A2PqToW30RDcpHdr(&luts, (const uint8_t *)&r10Src, 4u,
                                               (uint8_t *)&r10Dst, 4u, 1u, 1u);
        CHECK(((r10Dst >> 20) & 0x3FFu) == 0u &&
              ((r10Dst >> 10) & 0x3FFu) >= 943u && ((r10Dst >> 10) & 0x3FFu) <= 947u &&
              (r10Dst & 0x3FFu) >= 990u && (r10Dst & 0x3FFu) <= 994u,
              "R10A2 PQ -> DCP HDR W30R double-PQ accurate");

        /* BGRA white (80 nits) -> W30R PQ2 (~945) */
        uint32_t bgraW = 0xFFFFFFFFu;
        uint32_t bgraDst = 0u;
        IddExtConvertBgraToW30RDcpHdr(&luts, (const uint8_t *)&bgraW, 4u,
                                      (uint8_t *)&bgraDst, 4u, 1u, 1u);
        CHECK(((bgraDst >> 20) & 0x3FFu) >= 943u && ((bgraDst >> 20) & 0x3FFu) <= 947u,
              "BGRA white -> DCP HDR 80-nit PQ2");

        /* FP16 SDR -> 10-bit sRGB W30R */
        uint16_t sdrSrc[2 * 4] = {
            FloatToFp16(0.0f), FloatToFp16(0.0f), FloatToFp16(0.0f), FloatToFp16(1.0f),
            FloatToFp16(0.5f), FloatToFp16(1.0f), FloatToFp16(0.25f), FloatToFp16(1.0f),
        };
        uint32_t sdrDst[2];
        IddExtConvertFp16ScRgbToW30RSdr(&luts, (const uint8_t *)sdrSrc, sizeof(sdrSrc),
                                        (uint8_t *)sdrDst, sizeof(sdrDst), 2u, 1u);
        CHECK(sdrDst[0] == 0xC0000000u, "FP16 10-bit SDR black -> 0xC0000000");
        CHECK(((sdrDst[1] >> 20) & 0x3FFu) >= 750u && ((sdrDst[1] >> 20) & 0x3FFu) <= 758u &&
              ((sdrDst[1] >> 10) & 0x3FFu) == 1023u &&
              (sdrDst[1] & 0x3FFu) >= 546u && (sdrDst[1] & 0x3FFu) <= 554u,
              "FP16 10-bit SDR sRGB curve accurate");
    }

    /* Verify scRGB FP16 -> BT.2020 ST 2084 PQ W30R pixel conversion:
     * Pixel 0: black (0,0,0) -> (0,0,0)
     * Pixel 1: SDR white (1.0,1.0,1.0 = 80 nits) -> ~493/1023 on all 3 channels
     * Pixel 2: 1000-nit white (12.5,12.5,12.5) -> ~769/1023 on all 3 channels
     * Pixel 3: 10000-nit white (125.0,125.0,125.0) -> 1023/1023 on all 3 channels
     * Pixel 4: pure BT.709 red (12.5, 0, 0) -> R > G > B in BT.2020 */
    {
        uint16_t src[5 * 4];
        uint32_t dst[5];
        float vals[5][3] = {
            { 0.0f, 0.0f, 0.0f },
            { 1.0f, 1.0f, 1.0f },
            { 12.5f, 12.5f, 12.5f },
            { 125.0f, 125.0f, 125.0f },
            { 12.5f, 0.0f, 0.0f },
        };
        for (i = 0u; i < 5u; i++) {
            src[i * 4 + 0] = FloatToFp16(vals[i][0]);
            src[i * 4 + 1] = FloatToFp16(vals[i][1]);
            src[i * 4 + 2] = FloatToFp16(vals[i][2]);
            src[i * 4 + 3] = FloatToFp16(1.0f);
        }
        IddExtConvertFp16ScRgbToW30RPq(&luts, (const uint8_t *)src, sizeof(src),
                                       (uint8_t *)dst, sizeof(dst), 5u, 1u);
        CHECK(dst[0] == 0xC0000000u, "scRGB black -> W30R 0");
        {
            uint32_t r = (dst[1] >> 20) & 0x3FFu;
            uint32_t g = (dst[1] >> 10) & 0x3FFu;
            uint32_t b = dst[1] & 0x3FFu;
            CHECK(r >= 496u && r <= 498u && r == g && g == b, "80-nit scRGB white -> ~497/1023 PQ");
        }
        {
            uint32_t r = (dst[2] >> 20) & 0x3FFu;
            uint32_t g = (dst[2] >> 10) & 0x3FFu;
            uint32_t b = dst[2] & 0x3FFu;
            CHECK(r >= 767u && r <= 771u && r == g && g == b, "1000-nit scRGB white -> ~769/1023 PQ");
        }
        CHECK(dst[3] == 0xFFFFFFFFu, "10000-nit scRGB white -> 1023/1023/1023 PQ");
        {
            uint32_t r = (dst[4] >> 20) & 0x3FFu;
            uint32_t g = (dst[4] >> 10) & 0x3FFu;
            uint32_t b = dst[4] & 0x3FFu;
            CHECK(r > 700u && g > 450u && g < 550u && b > 300u && b < 420u && r > g && g > b,
                  "BT.709 red maps accurately into BT.2020 primaries");
        }
    }

    /* Verify R10G10B10A2 -> W30R R<->B swap */
    {
        uint32_t srcPx = (0x3u << 30) | (1u << 20) | (512u << 10) | 1023u; /* R=1023, G=512, B=1 */
        uint32_t dstPx = 0u;
        IddExtConvertR10G10B10A2ToW30R((const uint8_t *)&srcPx, 4u, (uint8_t *)&dstPx, 4u, 1u, 1u);
        CHECK(((dstPx >> 20) & 0x3FFu) == 1023u &&
              ((dstPx >> 10) & 0x3FFu) == 512u &&
              (dstPx & 0x3FFu) == 1u &&
              (dstPx >> 30) == 3u,
              "R10G10B10A2 -> W30R swaps R and B accurately");
    }

    /* Verify FP16 scRGB -> BGRA8 SDR fallback */
    {
        uint16_t src[3 * 4] = {
            FloatToFp16(0.0f), FloatToFp16(0.0f), FloatToFp16(0.0f), FloatToFp16(1.0f),
            FloatToFp16(0.5f), FloatToFp16(0.5f), FloatToFp16(0.5f), FloatToFp16(1.0f),
            FloatToFp16(1.0f), FloatToFp16(-0.2f), FloatToFp16(2.0f), FloatToFp16(1.0f),
        };
        uint32_t dst[3];
        IddExtConvertFp16ScRgbToBgraSdr(&luts, (const uint8_t *)src, sizeof(src),
                                        (uint8_t *)dst, sizeof(dst), 3u, 1u);
        CHECK(dst[0] == 0xFF000000u, "FP16 SDR black -> 0xFF000000");
        {
            uint32_t r = (dst[1] >> 16) & 0xFFu;
            CHECK(r >= 186u && r <= 190u, "FP16 0.5 linear -> ~188 sRGB");
        }
        CHECK(dst[2] == 0xFFFF00FFu, "FP16 clamped R=255 G=0 B=255");
    }

    /* Verify RGBA8 -> BGRA8 swap */
    {
        uint32_t srcPx = 0x11223344u; /* R=0x44, G=0x33, B=0x22, A=0x11 */
        uint32_t dstPx = 0u;
        IddExtConvertRgbaToBgra((const uint8_t *)&srcPx, 4u, (uint8_t *)&dstPx, 4u, 1u, 1u);
        CHECK(dstPx == 0xFF443322u, "RGBA8 -> BGRA8 swaps R and B with opaque alpha");
    }

    /* Verify dirty-rect scanline band computation */
    {
        int32_t emptyRect[4] = { 0, 0, 0, 0 };
        int32_t rects[8] = { 100, 200, 400, 350, 50, 120, 3900, 2200 };
        uint32_t minY = 999u, maxY = 999u;
        CHECK(IddExtComputeDirtyBand(emptyRect, 1u, 3840u, 2160u, &minY, &maxY) == 0 &&
              minY == 0u && maxY == 0u,
              "zero-area dirty rect reports empty band");
        CHECK(IddExtComputeDirtyBand(rects, 2u, 3840u, 2160u, &minY, &maxY) == 1 &&
              minY == 120u && maxY == 2160u,
              "multi dirty rects merge and clamp to frame height");
    }

    /* Verify 10-bit W30R aspect-fit scaler */
    {
        uint32_t src[2 * 2] = {
            0xC0000000u | (1000u << 20) | (500u << 10) | 200u,
            0xC0000000u | (1000u << 20) | (500u << 10) | 200u,
            0xC0000000u | (1000u << 20) | (500u << 10) | 200u,
            0xC0000000u | (1000u << 20) | (500u << 10) | 200u,
        };
        uint32_t dst[4 * 2];
        IddExtScaleW30RAspectFit((const uint8_t *)src, 2u, 2u, 8u, (uint8_t *)dst, 4u, 2u);
        /* 2x2 fitted into 4x2 -> fitW=2, fitH=2, offX=1, offY=0 */
        CHECK(dst[0] == 0xC0000000u && dst[3] == 0xC0000000u, "W30R pillarbox margins black");
        CHECK(((dst[1] >> 20) & 0x3FFu) == 1000u &&
              ((dst[1] >> 10) & 0x3FFu) == 500u &&
              (dst[1] & 0x3FFu) == 200u,
              "W30R scaled interior preserves 10-bit channels");
    }
}

int main(void)
{
    TestColorModeSelection();
    TestHdrEdid();
    TestPqAndConversions();
    if (g_Fail == 0) {
        printf("AppleDisplayExtIddHdrTests: ALL PASSED\n");
        return 0;
    }
    fprintf(stderr, "AppleDisplayExtIddHdrTests: %d FAILED\n", g_Fail);
    return 1;
}
