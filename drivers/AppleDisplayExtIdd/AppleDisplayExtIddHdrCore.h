/* SPDX-License-Identifier: MIT */
/*
 * AppleDisplayExtIddHdrCore.h -- Pure C11 host-testable HDR10 core for
 * AppleDisplayExtIdd (UMDF 2.33 / IddCx 1.10):
 *   - dcpext GET_COLOR_MODES SDR/HDR10 color mode selection
 *   - CTA-861 Rev 3 256-byte HDR10 EDID extension builder
 *   - Zero-libm ST 2084 PQ + sRGB OETF LUT generator
 *   - Fast FP16 scRGB (BT.709 linear) and R10G10B10A2 -> DCP W30R (X2R10G10B10)
 *     and FP16 scRGB -> BGRA8 SDR pixel converters + 10-bit aspect-fit scaler.
 */
#ifndef APPLE_DISPLAY_EXT_IDD_HDR_CORE_H_
#define APPLE_DISPLAY_EXT_IDD_HDR_CORE_H_

#include <stdint.h>
#include <stddef.h>
#include <string.h>

/* Use Clang native AArch64 SIMD vectors + __fp16 hardware FCVT/FCVTL without
 * pulling in <arm_neon.h>, which collides with WDK's km/crt/arm64_neon.h
 * typedefs when compiling UMDF drivers with clang-cl. */
#if defined(__clang__) && (defined(__aarch64__) || defined(_M_ARM64))
#define IDD_HDR_HAVE_ARM64_SIMD 1
typedef float    idd_f32x4_t __attribute__((ext_vector_type(4)));
typedef uint32_t idd_u32x4_t __attribute__((ext_vector_type(4)));
typedef int32_t  idd_i32x4_t __attribute__((ext_vector_type(4)));
#else
#define IDD_HDR_HAVE_ARM64_SIMD 0
#endif

#include "../AppleDisplayExt/AppleDisplayExtIoctl.h"

/* DCP iBoot surface formats / EOTF (matching AppleDcpIbootCore.h) */
#define IDD_DCP_FMT_BGRA        1u
#define IDD_DCP_FMT_W30R        9u
#define IDD_DCP_EOTF_SDR        1u
#define IDD_DCP_EOTF_HDR_PQ     2u
#define IDD_DCP_ENC_RGB         1u
#define IDD_DCP_ENC_YCBCR_444   3u
#define IDD_DCP_LAYER_CS_SDR    2u
#define IDD_DCP_LAYER_CS_BT2020 2u

#define IDD_EDID_SDR_SIZE       128u
#define IDD_EDID_HDR_SIZE       256u

/* Logarithmic float-bit LUT parameters:
 * Covers normalized floats in [2^-22, 1.0] (exponent 105..127 -> 23 decades,
 * 256 bins per decade = 5889 entries, ~11.5 KiB for PQ, fits in L1D cache,
 * giving < 0.6 LSB accuracy from 0.0024 nits to 10000 nits). */
#define IDD_LUT_MIN_EXP_BITS    0x34800000u /* 2^-22 = 2.3841858e-7 (~0.0024 nits at 10000 nit full scale) */
#define IDD_LUT_MAX_EXP_BITS    0x3F800000u /* 1.0f */
#define IDD_LUT_SHIFT           15u
#define IDD_LUT_SIZE            (((IDD_LUT_MAX_EXP_BITS - IDD_LUT_MIN_EXP_BITS) >> IDD_LUT_SHIFT) + 1u)

typedef struct _IDD_EXT_COLOR_CAPS {
    uint32_t HasColorInfo;
    uint32_t SdrColorIdx;
    uint32_t Sdr10Supported;
    uint32_t Sdr10ColorIdx;
    uint32_t HdrSupported;
    uint32_t HdrColorIdx;
    uint32_t HdrLayerColorspace;
    uint32_t HdrBpp;
} IDD_EXT_COLOR_CAPS;

typedef struct _IDD_EXT_HDR_LUTS {
    uint32_t Initialized;
    float    Fp16ToFloat[65536];
    uint16_t PqLut[IDD_LUT_SIZE];    /* linear [0, 1] (1.0 = 10000 nits) -> ST 2084 PQ [0..1023] */
    uint16_t Pq2Lut[IDD_LUT_SIZE];   /* linear [0, 1] -> PQ(PQ(y)) [0..1023] for dcpext iBoot SET_SURFACE(Eotf=2) */
    uint16_t Srgb10Lut[IDD_LUT_SIZE];/* linear [0, 1] (1.0 = SDR white)  -> 10-bit sRGB [0..1023] */
    uint16_t Pq10ToPq2[1024];        /* 10-bit ST 2084 PQ [0..1023]      -> PQ(pq) [0..1023] */
    uint16_t Srgb8ToPq2[256];        /* 8-bit sRGB [0..255] (80 nits)    -> PQ(PQ(y)) [0..1023] */
    uint8_t  SrgbLut[IDD_LUT_SIZE];  /* linear [0, 1] (1.0 = 80 nits)    -> 8-bit sRGB [0..255] */
} IDD_EXT_HDR_LUTS;

static __inline uint32_t IddExtFloatToBits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static __inline float IddExtBitsToFloat(uint32_t u)
{
    float f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static __inline uint64_t IddExtDoubleToBits(double d)
{
    uint64_t u;
    memcpy(&u, &d, sizeof(u));
    return u;
}

static __inline double IddExtBitsToDouble(uint64_t u)
{
    double d;
    memcpy(&d, &u, sizeof(d));
    return d;
}

/*
 * Pure C11 IEEE-754 binary64 log2(x) for x > 0 (zero libm dependency).
 * Reduces x = m * 2^e with m in [sqrt(0.5), sqrt(2)], then evaluates the
 * rapidly convergent atanh series for ln(m) = 2*(t + t^3/3 + t^5/5 + ...),
 * where t = (m - 1) / (m + 1), |t| <= 0.1716 (13 terms -> full 53-bit precision).
 */
static __inline double IddExtLog2D(double x)
{
    uint64_t bits;
    int exp2_val;
    double m, t, t2, term, sum, ln_m;
    int k;

    if (x <= 0.0) {
        return -1024.0;
    }
    bits = IddExtDoubleToBits(x);
    exp2_val = (int)((bits >> 52) & 0x7FFu) - 1023;
    bits = (bits & 0x000FFFFFFFFFFFFFULL) | (1023ULL << 52);
    m = IddExtBitsToDouble(bits);
    if (m > 1.4142135623730950488) {
        m *= 0.5;
        exp2_val += 1;
    }
    t = (m - 1.0) / (m + 1.0);
    t2 = t * t;
    term = t;
    sum = 0.0;
    for (k = 1; k <= 25; k += 2) {
        sum += term / (double)k;
        term *= t2;
    }
    ln_m = 2.0 * sum;
    return (double)exp2_val + ln_m * 1.44269504088896340736; /* 1 / ln(2) */
}

/*
 * Pure C11 IEEE-754 binary64 exp2(y) (zero libm dependency).
 * Splits y = k + f with |f| <= 0.5, evaluates exp(f * ln(2)) via Taylor series
 * (16 terms -> full 53-bit precision), then scales by 2^k via IEEE-754 exponent.
 */
static __inline double IddExtExp2D(double y)
{
    int k;
    double f, z, term, sum;
    int i;
    uint64_t scale_bits;

    if (y <= -1022.0) {
        return 0.0;
    }
    if (y >= 1023.0) {
        return 1e300;
    }
    k = (y >= 0.0) ? (int)(y + 0.5) : (int)(y - 0.5);
    f = y - (double)k;
    z = f * 0.69314718055994530942; /* ln(2) */
    term = 1.0;
    sum = 1.0;
    for (i = 1; i <= 18; i++) {
        term *= z / (double)i;
        sum += term;
    }
    scale_bits = (uint64_t)(k + 1023) << 52;
    return sum * IddExtBitsToDouble(scale_bits);
}

static __inline double IddExtPowD(double base, double exp_val)
{
    if (base <= 0.0) {
        return 0.0;
    }
    return IddExtExp2D(exp_val * IddExtLog2D(base));
}

static __inline float IddExtDecodeFp16(uint16_t h)
{
    uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
    uint32_t exp  = (uint32_t)((h >> 10) & 0x1Fu);
    uint32_t mant = (uint32_t)(h & 0x03FFu);
    uint32_t out;

    if (exp == 0u) {
        if (mant == 0u) {
            return 0.0f;
        }
        /* Subnormal FP16 -> normalized FP32 */
        exp = 127u - 14u;
        while ((mant & 0x0400u) == 0u) {
            mant <<= 1;
            exp--;
        }
        mant &= 0x03FFu;
        out = sign | (exp << 23) | (mant << 13);
        return IddExtBitsToFloat(out);
    }
    if (exp == 31u) {
        if (mant != 0u) {
            return 0.0f; /* NaN -> 0 */
        }
        /* +/-Inf -> clamp to FP16 finite max */
        return sign ? -65504.0f : 65504.0f;
    }
    out = sign | ((exp + (127u - 15u)) << 23) | (mant << 13);
    return IddExtBitsToFloat(out);
}

/*
 * SMPTE ST 2084 (PQ) OETF: linear Y in [0, 1] (where 1.0 = 10000 nits) -> [0, 1].
 */
static __inline double IddExtSt2084PqOetfD(double y)
{
    static const double m1 = 2610.0 / 16384.0;      /* 0.1593017578125 */
    static const double m2 = 2523.0 / 4096.0 * 128.0; /* 78.84375 */
    static const double c1 = 3424.0 / 4096.0;       /* 0.8359375 */
    static const double c2 = 2413.0 / 4096.0 * 32.0; /* 18.8515625 */
    static const double c3 = 2392.0 / 4096.0 * 32.0; /* 18.6875 */
    double ym1, num, den, pq;

    if (y <= 0.0) {
        return 0.0;
    }
    if (y >= 1.0) {
        return 1.0;
    }
    ym1 = IddExtPowD(y, m1);
    num = c1 + c2 * ym1;
    den = 1.0 + c3 * ym1;
    pq = IddExtPowD(num / den, m2);
    if (pq < 0.0) pq = 0.0;
    if (pq > 1.0) pq = 1.0;
    return pq;
}

static __inline double IddExtSrgbOetfD(double y)
{
    double v;
    if (y <= 0.0) {
        return 0.0;
    }
    if (y >= 1.0) {
        return 1.0;
    }
    if (y <= 0.0031308) {
        v = 12.92 * y;
    } else {
        v = 1.055 * IddExtPowD(y, 1.0 / 2.4) - 0.055;
    }
    if (v < 0.0) v = 0.0;
    if (v > 1.0) v = 1.0;
    return v;
}

static __inline void IddExtInitHdrLuts(IDD_EXT_HDR_LUTS *Luts)
{
    uint32_t i;

    if (Luts == NULL || Luts->Initialized != 0u) {
        return;
    }
    for (i = 0u; i < 65536u; i++) {
        Luts->Fp16ToFloat[i] = IddExtDecodeFp16((uint16_t)i);
    }
    for (i = 0u; i < IDD_LUT_SIZE; i++) {
        uint32_t bits = IDD_LUT_MIN_EXP_BITS + (i << IDD_LUT_SHIFT);
        double y = (i == 0u) ? 0.0 : (double)IddExtBitsToFloat(bits);
        double pq = IddExtSt2084PqOetfD(y);
        /*
         * On Apple DCP external iBoot (disp0-service) firmware, SET_SURFACE
         * with layer.eotf = EOTF_GAMMA_HDR (2) decodes the layer through
         * ST 2084 PQ_EOTF without re-applying PQ_OETF on output. Pre-encoding
         * PQ(PQ(y)) cancels the input decode so the DisplayPort wire carries
         * exact ST 2084 PQ(y) across 0.005..10000 nits.
         */
        double pq2 = IddExtSt2084PqOetfD(pq);
        double sr = IddExtSrgbOetfD(y);
        int pq10  = (int)(pq  * 1023.0 + 0.5);
        int pq210 = (int)(pq2 * 1023.0 + 0.5);
        int sr10  = (int)(sr  * 1023.0 + 0.5);
        int sr8   = (int)(sr  * 255.0  + 0.5);
        if (pq10 < 0) pq10 = 0;
        if (pq10 > 1023) pq10 = 1023;
        if (pq210 < 0) pq210 = 0;
        if (pq210 > 1023) pq210 = 1023;
        if (sr10 < 0) sr10 = 0;
        if (sr10 > 1023) sr10 = 1023;
        if (sr8 < 0) sr8 = 0;
        if (sr8 > 255) sr8 = 255;
        Luts->PqLut[i] = (uint16_t)pq10;
        Luts->Pq2Lut[i] = (uint16_t)pq210;
        Luts->Srgb10Lut[i] = (uint16_t)sr10;
        Luts->SrgbLut[i] = (uint8_t)sr8;
    }
    for (i = 0u; i < 1024u; i++) {
        double p = (double)i / 1023.0;
        int pq2 = (int)(IddExtSt2084PqOetfD(p) * 1023.0 + 0.5);
        if (pq2 < 0) pq2 = 0;
        if (pq2 > 1023) pq2 = 1023;
        Luts->Pq10ToPq2[i] = (uint16_t)pq2;
    }
    for (i = 0u; i < 256u; i++) {
        double s = (double)i / 255.0;
        double lin = (s <= 0.04045) ? (s / 12.92) : IddExtPowD((s + 0.055) / 1.055, 2.4);
        double pq1 = IddExtSt2084PqOetfD(lin * (80.0 / 10000.0));
        int pq2 = (int)(IddExtSt2084PqOetfD(pq1) * 1023.0 + 0.5);
        if (pq2 < 0) pq2 = 0;
        if (pq2 > 1023) pq2 = 1023;
        Luts->Srgb8ToPq2[i] = (uint16_t)pq2;
    }
    Luts->PqLut[0] = 0u;
    Luts->PqLut[IDD_LUT_SIZE - 1u] = 1023u;
    Luts->Pq2Lut[0] = 0u;
    Luts->Pq2Lut[IDD_LUT_SIZE - 1u] = 1023u;
    Luts->Srgb10Lut[0] = 0u;
    Luts->Srgb10Lut[IDD_LUT_SIZE - 1u] = 1023u;
    Luts->Pq10ToPq2[0] = 0u;
    Luts->Pq10ToPq2[1023] = 1023u;
    Luts->Srgb8ToPq2[0] = 0u;
    Luts->SrgbLut[0] = 0u;
    Luts->SrgbLut[IDD_LUT_SIZE - 1u] = 255u;
    Luts->Initialized = 1u;
}

static __inline uint32_t IddExtLookupPq10(const IDD_EXT_HDR_LUTS *Luts, float y)
{
    uint32_t bits;
    if (y <= 0.0f) {
        return 0u;
    }
    if (y >= 1.0f) {
        return 1023u;
    }
    bits = IddExtFloatToBits(y);
    if (bits <= IDD_LUT_MIN_EXP_BITS) {
        /* Sub-0.0024 nit black floor: smooth linear ramp to LUT[1] */
        return (uint32_t)((y * (1.0f / 2.3841858e-7f)) * (float)Luts->PqLut[1] + 0.5f);
    }
    if (bits >= IDD_LUT_MAX_EXP_BITS) {
        return 1023u;
    }
    return (uint32_t)Luts->PqLut[(bits - IDD_LUT_MIN_EXP_BITS + (1u << (IDD_LUT_SHIFT - 1u))) >> IDD_LUT_SHIFT];
}

static __inline uint32_t IddExtLookupPq2(const IDD_EXT_HDR_LUTS *Luts, float y)
{
    uint32_t bits;
    if (y <= 0.0f) {
        return 0u;
    }
    if (y >= 1.0f) {
        return 1023u;
    }
    bits = IddExtFloatToBits(y);
    if (bits <= IDD_LUT_MIN_EXP_BITS) {
        return 0u;
    }
    if (bits >= IDD_LUT_MAX_EXP_BITS) {
        return 1023u;
    }
    return (uint32_t)Luts->Pq2Lut[(bits - IDD_LUT_MIN_EXP_BITS + (1u << (IDD_LUT_SHIFT - 1u))) >> IDD_LUT_SHIFT];
}

static __inline uint32_t IddExtLookupSrgb10(const IDD_EXT_HDR_LUTS *Luts, float y)
{
    uint32_t bits;
    if (y <= 0.0f) {
        return 0u;
    }
    if (y >= 1.0f) {
        return 1023u;
    }
    bits = IddExtFloatToBits(y);
    if (bits <= IDD_LUT_MIN_EXP_BITS) {
        return 0u;
    }
    if (bits >= IDD_LUT_MAX_EXP_BITS) {
        return 1023u;
    }
    return (uint32_t)Luts->Srgb10Lut[(bits - IDD_LUT_MIN_EXP_BITS + (1u << (IDD_LUT_SHIFT - 1u))) >> IDD_LUT_SHIFT];
}

static __inline uint32_t IddExtLookupSrgb8(const IDD_EXT_HDR_LUTS *Luts, float y)
{
    uint32_t bits;
    if (y <= 0.0f) {
        return 0u;
    }
    if (y >= 1.0f) {
        return 255u;
    }
    bits = IddExtFloatToBits(y);
    if (bits <= IDD_LUT_MIN_EXP_BITS) {
        return 0u;
    }
    if (bits >= IDD_LUT_MAX_EXP_BITS) {
        return 255u;
    }
    return (uint32_t)Luts->SrgbLut[(bits - IDD_LUT_MIN_EXP_BITS + (1u << (IDD_LUT_SHIFT - 1u))) >> IDD_LUT_SHIFT];
}

/*
 * Inspect dcpext GET_COLOR_INFO modes and pick the best SDR 8bpc RGB mode,
 * optional SDR 10bpc RGB mode (bpp=40), and best HDR10 PQ 10/12bpc RGB mode
 * (preferring 10bpc bpp=40 BT.2020 col=3 or col=2 for maximum 4K 144Hz DP
 * bandwidth headroom). Layer colorspace for BT.2020 HDR10 is always 2
 * (ASI_DCP_CLR_BT2020) because dcp_layer_t.colorspace uses enum
 * asi_dcp_colorimetry (2=BT.2020, 3=DCI-P3).
 */
static __inline void IddExtSelectColorModes(
    const APPLE_DISPEXT_COLOR_INFO *Info,
    IDD_EXT_COLOR_CAPS *Out)
{
    uint32_t i, count;
    uint32_t bestSdrScore = 0u, bestSdrIdx = 0u;
    uint32_t bestSdr10Score = 0u, bestSdr10Idx = 0u;
    uint32_t bestHdrScore = 0u, bestHdrIdx = 0u, bestHdrBpp = 0u;

    memset(Out, 0, sizeof(*Out));
    if (Info == NULL || Info->ColorModeCount == 0u) {
        return;
    }

    count = Info->ColorModeCount;
    if (count > 16u) {
        count = 16u;
    }
    Out->HasColorInfo = 1u;
    bestSdrIdx = (Info->ActiveColorIdx < count) ? Info->ActiveColorIdx : 0u;

    for (i = 0u; i < count; i++) {
        const APPLE_DISPEXT_COLOR_MODE *m = &Info->Modes[i];
        if (!m->Valid) {
            continue;
        }

        /* SDR 8bpc selection */
        {
            uint32_t s = 0u;
            if (m->Encoding == IDD_DCP_ENC_RGB && m->Eotf == IDD_DCP_EOTF_SDR) {
                if (m->Colorimetry == 1u && m->Bpp == 32u) s = 120u;
                else if (m->Bpp == 32u)                    s = 90u;
                else if (m->Bpp == 24u)                    s = 60u;
            } else if (m->Encoding == IDD_DCP_ENC_YCBCR_444 &&
                       m->Eotf == IDD_DCP_EOTF_SDR && m->Bpp == 32u) {
                s = 80u;
            }
            if (s > bestSdrScore) {
                bestSdrScore = s;
                bestSdrIdx = i;
            }
        }

        /* SDR 10bpc selection (RGB, EOTF=1, bpp=40, preferring BT.709 col=1) */
        if (m->Encoding == IDD_DCP_ENC_RGB &&
            m->Eotf == IDD_DCP_EOTF_SDR &&
            m->Bpp == 40u) {
            uint32_t s10 = (m->Colorimetry == 1u) ? 200u : 100u;
            if (s10 > bestSdr10Score) {
                bestSdr10Score = s10;
                bestSdr10Idx = i;
            }
        }

        /* HDR10 PQ selection: require RGB, EOTF=2 (ST 2084 PQ), >= 10bpc (bpp >= 40).
         * On macOS 26/27 DCP FW, BT.2020 color mode uses col=3 (older m1n1 FW uses col=2). */
        if (m->Encoding == IDD_DCP_ENC_RGB &&
            m->Eotf == IDD_DCP_EOTF_HDR_PQ &&
            m->Bpp >= 40u) {
            uint32_t h = 0u;
            if (m->Colorimetry == 3u) {
                h = (m->Bpp == 40u) ? 220u : 170u;
            } else if (m->Colorimetry == 2u) {
                h = (m->Bpp == 40u) ? 200u : 150u;
            } else if (m->Colorimetry == 1u) {
                h = (m->Bpp == 40u) ? 100u : 80u;
            }
            if (h > bestHdrScore) {
                bestHdrScore = h;
                bestHdrIdx = i;
                bestHdrBpp = m->Bpp;
            }
        }
    }

    Out->SdrColorIdx = bestSdrIdx;
    if (bestSdr10Score > 0u) {
        Out->Sdr10Supported = 1u;
        Out->Sdr10ColorIdx = bestSdr10Idx;
    }
    if (bestHdrScore > 0u) {
        Out->HdrSupported = 1u;
        Out->HdrColorIdx = bestHdrIdx;
        Out->HdrLayerColorspace = IDD_DCP_LAYER_CS_BT2020;
        Out->HdrBpp = bestHdrBpp;
    }
}

/*
 * Upgrade a 128-byte EDID 1.4 base block to a 256-byte CTA-861 Rev 3 HDR10 EDID
 * (10 bpc DisplayPort, BT.2020 + DCI-P3 colorimetry, SMPTE ST 2084 PQ static
 * metadata type 1) with valid checksums in both blocks.
 */
static __inline void IddExtAppendHdrCtaBlock(
    const uint8_t BaseEdid[IDD_EDID_SDR_SIZE],
    uint8_t OutEdid[IDD_EDID_HDR_SIZE])
{
    uint8_t *ext;
    uint32_t sum;
    uint32_t i;

    memcpy(OutEdid, BaseEdid, IDD_EDID_SDR_SIZE);
    /* Byte 20: digital (bit 7) | 10 bpc (011 << 4) | DisplayPort (0101) = 0xB5 */
    OutEdid[20] = 0xB5u;
    /* Byte 126: 1 CTA-861 extension block */
    OutEdid[126] = 1u;
    sum = 0u;
    for (i = 0u; i < 127u; i++) {
        sum += OutEdid[i];
    }
    OutEdid[127] = (uint8_t)((0x100u - (sum & 0xFFu)) & 0xFFu);

    /* Block 1 (bytes 128..255): CTA-861 Rev 3 extension block */
    ext = OutEdid + IDD_EDID_SDR_SIZE;
    memset(ext, 0, IDD_EDID_SDR_SIZE);
    ext[0] = 0x02u; /* CTA-861 extension tag */
    ext[1] = 0x03u; /* Revision 3 */
    ext[2] = 15u;   /* DTD offset (data blocks occupy bytes 4..14) */
    ext[3] = 0x00u; /* Basic audio/underscore flags: 0 native DTDs in ext */

    /* Extended Tag 0x05: Colorimetry Data Block (BT2020_RGB | BT2020_YCC | DCI-P3) */
    ext[4] = 0xE3u; /* Extended tag (7), length 3 */
    ext[5] = 0x05u; /* Colorimetry */
    ext[6] = 0xC0u; /* BT2020_RGB | BT2020_YCC */
    ext[7] = 0x80u; /* DCI-P3 */

    /* Extended Tag 0x06: HDR Static Metadata Data Block (SDR + ST 2084 PQ) */
    ext[8]  = 0xE6u; /* Extended tag (7), length 6 */
    ext[9]  = 0x06u; /* HDR Static Metadata */
    ext[10] = 0x05u; /* ET_0 (SDR) | ET_2 (SMPTE ST 2084 PQ) */
    ext[11] = 0x01u; /* SM_0 (Static Metadata Type 1) */
    ext[12] = 138u;  /* Max luminance ~1000 nits (50 * 2^(138/32) = 993.3 nits) */
    ext[13] = 115u;  /* Max FALL ~600 nits (50 * 2^(115/32) = 603.4 nits) */
    ext[14] = 5u;    /* Min luminance ~0.006 nits */

    sum = 0u;
    for (i = 0u; i < 127u; i++) {
        sum += ext[i];
    }
    ext[127] = (uint8_t)((0x100u - (sum & 0xFFu)) & 0xFFu);
}

/*
 * Convert DXGI_FORMAT_R10G10B10A2_UNORM (R=[9:0], G=[19:10], B=[29:20], A=[31:30])
 * to DCP W30R / X2R10G10B10 (B=[9:0], G=[19:10], R=[29:20], X=[31:30]=0x3).
 */
static __inline void IddExtConvertR10G10B10A2ToW30R(
    const uint8_t *Src, uint32_t SrcPitch,
    uint8_t *Dst, uint32_t DstPitch,
    uint32_t Width, uint32_t Height)
{
    uint32_t y, x;
    for (y = 0u; y < Height; y++) {
        const uint32_t *sRow = (const uint32_t *)(Src + (size_t)y * SrcPitch);
        uint32_t *dRow = (uint32_t *)(Dst + (size_t)y * DstPitch);
        x = 0u;
#if IDD_HDR_HAVE_ARM64_SIMD
        for (; x + 4u <= Width; x += 4u) {
            idd_u32x4_t p;
            idd_u32x4_t out;
            memcpy(&p, sRow + x, sizeof(p));
            out = (idd_u32x4_t){0xC0000000u, 0xC0000000u, 0xC0000000u, 0xC0000000u} |
                  ((p & 0x000003FFu) << 20) |
                  (p & 0x000FFC00u) |
                  ((p >> 20) & 0x000003FFu);
            memcpy(dRow + x, &out, sizeof(out));
        }
#endif
        for (; x < Width; x++) {
            uint32_t p = sRow[x];
            dRow[x] = 0xC0000000u |
                      ((p & 0x000003FFu) << 20) |
                      (p & 0x000FFC00u) |
                      ((p >> 20) & 0x000003FFu);
        }
    }
}

/*
 * Convert 8-bit BGRA (B=[7:0], G=[15:8], R=[23:16]) to 10-bit W30R (X2R10G10B10).
 */
static __inline void IddExtConvertBgraToW30R(
    const uint8_t *Src, uint32_t SrcPitch,
    uint8_t *Dst, uint32_t DstPitch,
    uint32_t Width, uint32_t Height)
{
    uint32_t y, x;
    for (y = 0u; y < Height; y++) {
        const uint32_t *sRow = (const uint32_t *)(Src + (size_t)y * SrcPitch);
        uint32_t *dRow = (uint32_t *)(Dst + (size_t)y * DstPitch);
        x = 0u;
#if IDD_HDR_HAVE_ARM64_SIMD
        for (; x + 4u <= Width; x += 4u) {
            idd_u32x4_t p, b, g, r, b10, g10, r10, out;
            memcpy(&p, sRow + x, sizeof(p));
            b = p & 0xFFu;
            g = (p >> 8) & 0xFFu;
            r = (p >> 16) & 0xFFu;
            b10 = (b << 2) | (b >> 6);
            g10 = (g << 2) | (g >> 6);
            r10 = (r << 2) | (r >> 6);
            out = (idd_u32x4_t){0xC0000000u, 0xC0000000u, 0xC0000000u, 0xC0000000u} |
                  (r10 << 20) | (g10 << 10) | b10;
            memcpy(dRow + x, &out, sizeof(out));
        }
#endif
        for (; x < Width; x++) {
            uint32_t p = sRow[x];
            uint32_t b = (p & 0xFFu);
            uint32_t g = ((p >> 8) & 0xFFu);
            uint32_t r = ((p >> 16) & 0xFFu);
            uint32_t b10 = (b << 2) | (b >> 6);
            uint32_t g10 = (g << 2) | (g >> 6);
            uint32_t r10 = (r << 2) | (r >> 6);
            dRow[x] = 0xC0000000u | (r10 << 20) | (g10 << 10) | b10;
        }
    }
}

/*
 * Convert 8-bit RGBA (R=[7:0], G=[15:8], B=[23:16]) to 8-bit BGRA (opaque alpha).
 */
static __inline void IddExtConvertRgbaToBgra(
    const uint8_t *Src, uint32_t SrcPitch,
    uint8_t *Dst, uint32_t DstPitch,
    uint32_t Width, uint32_t Height)
{
    uint32_t y, x;
    for (y = 0u; y < Height; y++) {
        const uint32_t *sRow = (const uint32_t *)(Src + (size_t)y * SrcPitch);
        uint32_t *dRow = (uint32_t *)(Dst + (size_t)y * DstPitch);
        for (x = 0u; x < Width; x++) {
            uint32_t p = sRow[x];
            dRow[x] = 0xFF000000u |
                      ((p & 0x000000FFu) << 16) |
                      (p & 0x0000FF00u) |
                      ((p >> 16) & 0x000000FFu);
        }
    }
}

#if IDD_HDR_HAVE_ARM64_SIMD
/* Branchless 4-lane hardware ARMv8 FCVT FP16 -> FP32 matching IddExtDecodeFp16. */
static __inline idd_f32x4_t IddExtArm64DecodeFp16x4(
    uint16_t h0, uint16_t h1, uint16_t h2, uint16_t h3)
{
    __fp16 a0, a1, a2, a3;
    idd_f32x4_t v;
    const idd_f32x4_t vZero = { 0.0f, 0.0f, 0.0f, 0.0f };
    const idd_f32x4_t vMax  = { 65504.0f, 65504.0f, 65504.0f, 65504.0f };
    const idd_f32x4_t vMin  = { -65504.0f, -65504.0f, -65504.0f, -65504.0f };
    memcpy(&a0, &h0, sizeof(a0));
    memcpy(&a1, &h1, sizeof(a1));
    memcpy(&a2, &h2, sizeof(a2));
    memcpy(&a3, &h3, sizeof(a3));
    v = (idd_f32x4_t){ (float)a0, (float)a1, (float)a2, (float)a3 };
    v = (v == v) ? v : vZero;
    v = (v > vMax) ? vMax : v;
    v = (v < vMin) ? vMin : v;
    return v;
}

static __inline idd_u32x4_t IddExtArm64LinearToLutIdx4(idd_f32x4_t y)
{
    const idd_f32x4_t vZero  = { 0.0f, 0.0f, 0.0f, 0.0f };
    const idd_f32x4_t vOne   = { 1.0f, 1.0f, 1.0f, 1.0f };
    const idd_u32x4_t vMin   = { IDD_LUT_MIN_EXP_BITS, IDD_LUT_MIN_EXP_BITS, IDD_LUT_MIN_EXP_BITS, IDD_LUT_MIN_EXP_BITS };
    const idd_u32x4_t vRound = { 1u << (IDD_LUT_SHIFT - 1u), 1u << (IDD_LUT_SHIFT - 1u), 1u << (IDD_LUT_SHIFT - 1u), 1u << (IDD_LUT_SHIFT - 1u) };
    const idd_u32x4_t vMaxI  = { IDD_LUT_SIZE - 1u, IDD_LUT_SIZE - 1u, IDD_LUT_SIZE - 1u, IDD_LUT_SIZE - 1u };
    const idd_u32x4_t vZeroU = { 0u, 0u, 0u, 0u };
    idd_f32x4_t cl;
    idd_u32x4_t bits, diff, idx;

    /* Branchless clamp: NaN/<=0 -> 0.0f, >=1.0f -> 1.0f */
    cl = (y > vZero) ? y : vZero;
    cl = (cl < vOne) ? cl : vOne;
    memcpy(&bits, &cl, sizeof(bits));
    diff = (bits > vMin) ? (bits - vMin) : vZeroU;
    idx  = (bits > vMin) ? ((diff + vRound) >> IDD_LUT_SHIFT) : vZeroU;
    idx  = (idx < vMaxI) ? idx : vMaxI;
    return idx;
}
#endif

/*
 * Convert Windows DWM scRGB FP16 (DXGI_FORMAT_R16G16B16A16_FLOAT, linear BT.709
 * where 1.0 = 80 nits, 125.0 = 10000 nits) to BT.2020 ST 2084 PQ W30R (X2R10G10B10).
 *
 * Pre-multiplies ITU-R BT.709->BT.2020 primary matrix by 80/10000 (= 0.008) so
 * each pixel requires only 3x3 FMAs + 3 L1-cached LUT lookups. Uses ARM64 SIMD
 * vectors + hardware FP16->FP32 conversion on AArch64.
 */
static __inline void IddExtConvertFp16ScRgbToW30RPq(
    const IDD_EXT_HDR_LUTS *Luts,
    const uint8_t *Src, uint32_t SrcPitch,
    uint8_t *Dst, uint32_t DstPitch,
    uint32_t Width, uint32_t Height)
{
    /* ITU-R BT.709 -> BT.2020 linear matrix scaled by 80.0 / 10000.0 (0.008) */
    static const float m00 = 0.0050192312f, m01 = 0.0026342640f, m02 = 0.0003465048f;
    static const float m10 = 0.0005527784f, m11 = 0.0073563232f, m12 = 0.0000908984f;
    static const float m20 = 0.0001311312f, m21 = 0.0007041064f, m22 = 0.0071647624f;
    const float *fp16 = Luts->Fp16ToFloat;
#if IDD_HDR_HAVE_ARM64_SIMD
    const uint16_t *pqLut = Luts->PqLut;
#endif
    uint32_t y, x;

    for (y = 0u; y < Height; y++) {
        const uint16_t *sRow = (const uint16_t *)(Src + (size_t)y * SrcPitch);
        uint32_t *dRow = (uint32_t *)(Dst + (size_t)y * DstPitch);
        x = 0u;
#if IDD_HDR_HAVE_ARM64_SIMD
        for (; x + 4u <= Width; x += 4u) {
            idd_f32x4_t r709 = IddExtArm64DecodeFp16x4(sRow[0], sRow[4], sRow[8],  sRow[12]);
            idd_f32x4_t g709 = IddExtArm64DecodeFp16x4(sRow[1], sRow[5], sRow[9],  sRow[13]);
            idd_f32x4_t b709 = IddExtArm64DecodeFp16x4(sRow[2], sRow[6], sRow[10], sRow[14]);
            idd_f32x4_t r2020 = r709 * m00 + g709 * m01 + b709 * m02;
            idd_f32x4_t g2020 = r709 * m10 + g709 * m11 + b709 * m12;
            idd_f32x4_t b2020 = r709 * m20 + g709 * m21 + b709 * m22;
            idd_u32x4_t ri = IddExtArm64LinearToLutIdx4(r2020);
            idd_u32x4_t gi = IddExtArm64LinearToLutIdx4(g2020);
            idd_u32x4_t bi = IddExtArm64LinearToLutIdx4(b2020);
            dRow[x + 0u] = 0xC0000000u | ((uint32_t)pqLut[ri[0]] << 20) | ((uint32_t)pqLut[gi[0]] << 10) | (uint32_t)pqLut[bi[0]];
            dRow[x + 1u] = 0xC0000000u | ((uint32_t)pqLut[ri[1]] << 20) | ((uint32_t)pqLut[gi[1]] << 10) | (uint32_t)pqLut[bi[1]];
            dRow[x + 2u] = 0xC0000000u | ((uint32_t)pqLut[ri[2]] << 20) | ((uint32_t)pqLut[gi[2]] << 10) | (uint32_t)pqLut[bi[2]];
            dRow[x + 3u] = 0xC0000000u | ((uint32_t)pqLut[ri[3]] << 20) | ((uint32_t)pqLut[gi[3]] << 10) | (uint32_t)pqLut[bi[3]];
            sRow += 16;
        }
#endif
        for (; x < Width; x++) {
            float r709 = fp16[sRow[0]];
            float g709 = fp16[sRow[1]];
            float b709 = fp16[sRow[2]];
            float r2020 = m00 * r709 + m01 * g709 + m02 * b709;
            float g2020 = m10 * r709 + m11 * g709 + m12 * b709;
            float b2020 = m20 * r709 + m21 * g709 + m22 * b709;
            uint32_t r10 = IddExtLookupPq10(Luts, r2020);
            uint32_t g10 = IddExtLookupPq10(Luts, g2020);
            uint32_t b10 = IddExtLookupPq10(Luts, b2020);
            dRow[x] = 0xC0000000u | (r10 << 20) | (g10 << 10) | b10;
            sRow += 4;
        }
    }
}

/*
 * Convert scRGB FP16 (linear BT.709, 1.0 = SDR white) to 8-bit sRGB BGRA.
 * Used when DWM supplies an FP16 surface while the monitor is in SDR/WCG mode.
 */
static __inline void IddExtConvertFp16ScRgbToBgraSdr(
    const IDD_EXT_HDR_LUTS *Luts,
    const uint8_t *Src, uint32_t SrcPitch,
    uint8_t *Dst, uint32_t DstPitch,
    uint32_t Width, uint32_t Height)
{
    const float *fp16 = Luts->Fp16ToFloat;
#if IDD_HDR_HAVE_ARM64_SIMD
    const uint8_t *srgbLut = Luts->SrgbLut;
#endif
    uint32_t y, x;

    for (y = 0u; y < Height; y++) {
        const uint16_t *sRow = (const uint16_t *)(Src + (size_t)y * SrcPitch);
        uint32_t *dRow = (uint32_t *)(Dst + (size_t)y * DstPitch);
        x = 0u;
#if IDD_HDR_HAVE_ARM64_SIMD
        for (; x + 4u <= Width; x += 4u) {
            idd_f32x4_t r709 = IddExtArm64DecodeFp16x4(sRow[0], sRow[4], sRow[8],  sRow[12]);
            idd_f32x4_t g709 = IddExtArm64DecodeFp16x4(sRow[1], sRow[5], sRow[9],  sRow[13]);
            idd_f32x4_t b709 = IddExtArm64DecodeFp16x4(sRow[2], sRow[6], sRow[10], sRow[14]);
            idd_u32x4_t ri = IddExtArm64LinearToLutIdx4(r709);
            idd_u32x4_t gi = IddExtArm64LinearToLutIdx4(g709);
            idd_u32x4_t bi = IddExtArm64LinearToLutIdx4(b709);
            dRow[x + 0u] = 0xFF000000u | ((uint32_t)srgbLut[ri[0]] << 16) | ((uint32_t)srgbLut[gi[0]] << 8) | (uint32_t)srgbLut[bi[0]];
            dRow[x + 1u] = 0xFF000000u | ((uint32_t)srgbLut[ri[1]] << 16) | ((uint32_t)srgbLut[gi[1]] << 8) | (uint32_t)srgbLut[bi[1]];
            dRow[x + 2u] = 0xFF000000u | ((uint32_t)srgbLut[ri[2]] << 16) | ((uint32_t)srgbLut[gi[2]] << 8) | (uint32_t)srgbLut[bi[2]];
            dRow[x + 3u] = 0xFF000000u | ((uint32_t)srgbLut[ri[3]] << 16) | ((uint32_t)srgbLut[gi[3]] << 8) | (uint32_t)srgbLut[bi[3]];
            sRow += 16;
        }
#endif
        for (; x < Width; x++) {
            uint32_t r8 = IddExtLookupSrgb8(Luts, fp16[sRow[0]]);
            uint32_t g8 = IddExtLookupSrgb8(Luts, fp16[sRow[1]]);
            uint32_t b8 = IddExtLookupSrgb8(Luts, fp16[sRow[2]]);
            dRow[x] = 0xFF000000u | (r8 << 16) | (g8 << 8) | b8;
            sRow += 4;
        }
    }
}

/*
 * Convert Windows DWM scRGB FP16 (linear BT.709, 1.0 = 80 nits, 125.0 = 10000 nits)
 * to DCP iBoot HDR10 W30R (BT.2020 double-PQ PQ(PQ(Y))) so dcpext's input
 * PQ_EOTF yields exact ST 2084 PQ(Y) on the DisplayPort wire.
 */
static __inline void IddExtConvertFp16ScRgbToW30RDcpHdr(
    const IDD_EXT_HDR_LUTS *Luts,
    const uint8_t *Src, uint32_t SrcPitch,
    uint8_t *Dst, uint32_t DstPitch,
    uint32_t Width, uint32_t Height)
{
    static const float m00 = 0.0050192312f, m01 = 0.0026342640f, m02 = 0.0003465048f;
    static const float m10 = 0.0005527784f, m11 = 0.0073563232f, m12 = 0.0000908984f;
    static const float m20 = 0.0001311312f, m21 = 0.0007041064f, m22 = 0.0071647624f;
    const float *fp16 = Luts->Fp16ToFloat;
#if IDD_HDR_HAVE_ARM64_SIMD
    const uint16_t *pq2Lut = Luts->Pq2Lut;
#endif
    uint32_t y, x;

    for (y = 0u; y < Height; y++) {
        const uint16_t *sRow = (const uint16_t *)(Src + (size_t)y * SrcPitch);
        uint32_t *dRow = (uint32_t *)(Dst + (size_t)y * DstPitch);
        x = 0u;
#if IDD_HDR_HAVE_ARM64_SIMD
        for (; x + 4u <= Width; x += 4u) {
            idd_f32x4_t r709 = IddExtArm64DecodeFp16x4(sRow[0], sRow[4], sRow[8],  sRow[12]);
            idd_f32x4_t g709 = IddExtArm64DecodeFp16x4(sRow[1], sRow[5], sRow[9],  sRow[13]);
            idd_f32x4_t b709 = IddExtArm64DecodeFp16x4(sRow[2], sRow[6], sRow[10], sRow[14]);
            idd_f32x4_t r2020 = r709 * m00 + g709 * m01 + b709 * m02;
            idd_f32x4_t g2020 = r709 * m10 + g709 * m11 + b709 * m12;
            idd_f32x4_t b2020 = r709 * m20 + g709 * m21 + b709 * m22;
            idd_u32x4_t ri = IddExtArm64LinearToLutIdx4(r2020);
            idd_u32x4_t gi = IddExtArm64LinearToLutIdx4(g2020);
            idd_u32x4_t bi = IddExtArm64LinearToLutIdx4(b2020);
            dRow[x + 0u] = 0xC0000000u | ((uint32_t)pq2Lut[ri[0]] << 20) | ((uint32_t)pq2Lut[gi[0]] << 10) | (uint32_t)pq2Lut[bi[0]];
            dRow[x + 1u] = 0xC0000000u | ((uint32_t)pq2Lut[ri[1]] << 20) | ((uint32_t)pq2Lut[gi[1]] << 10) | (uint32_t)pq2Lut[bi[1]];
            dRow[x + 2u] = 0xC0000000u | ((uint32_t)pq2Lut[ri[2]] << 20) | ((uint32_t)pq2Lut[gi[2]] << 10) | (uint32_t)pq2Lut[bi[2]];
            dRow[x + 3u] = 0xC0000000u | ((uint32_t)pq2Lut[ri[3]] << 20) | ((uint32_t)pq2Lut[gi[3]] << 10) | (uint32_t)pq2Lut[bi[3]];
            sRow += 16;
        }
#endif
        for (; x < Width; x++) {
            float r709 = fp16[sRow[0]];
            float g709 = fp16[sRow[1]];
            float b709 = fp16[sRow[2]];
            float r2020 = m00 * r709 + m01 * g709 + m02 * b709;
            float g2020 = m10 * r709 + m11 * g709 + m12 * b709;
            float b2020 = m20 * r709 + m21 * g709 + m22 * b709;
            uint32_t r10 = IddExtLookupPq2(Luts, r2020);
            uint32_t g10 = IddExtLookupPq2(Luts, g2020);
            uint32_t b10 = IddExtLookupPq2(Luts, b2020);
            dRow[x] = 0xC0000000u | (r10 << 20) | (g10 << 10) | b10;
            sRow += 4;
        }
    }
}

/*
 * Convert ST 2084 PQ R10G10B10A2_UNORM to DCP iBoot HDR10 W30R (double-PQ).
 */
static __inline void IddExtConvertR10G10B10A2PqToW30RDcpHdr(
    const IDD_EXT_HDR_LUTS *Luts,
    const uint8_t *Src, uint32_t SrcPitch,
    uint8_t *Dst, uint32_t DstPitch,
    uint32_t Width, uint32_t Height)
{
    const uint16_t *lut = Luts->Pq10ToPq2;
    uint32_t y, x;

    for (y = 0u; y < Height; y++) {
        const uint32_t *sRow = (const uint32_t *)(Src + (size_t)y * SrcPitch);
        uint32_t *dRow = (uint32_t *)(Dst + (size_t)y * DstPitch);
        for (x = 0u; x < Width; x++) {
            uint32_t p = sRow[x];
            uint32_t r10 = lut[p & 0x3FFu];
            uint32_t g10 = lut[(p >> 10) & 0x3FFu];
            uint32_t b10 = lut[(p >> 20) & 0x3FFu];
            dRow[x] = 0xC0000000u | (r10 << 20) | (g10 << 10) | b10;
        }
    }
}

/*
 * Convert 8-bit sRGB BGRA to DCP iBoot HDR10 W30R (80-nit double-PQ fallback).
 */
static __inline void IddExtConvertBgraToW30RDcpHdr(
    const IDD_EXT_HDR_LUTS *Luts,
    const uint8_t *Src, uint32_t SrcPitch,
    uint8_t *Dst, uint32_t DstPitch,
    uint32_t Width, uint32_t Height)
{
    const uint16_t *lut = Luts->Srgb8ToPq2;
    uint32_t y, x;

    for (y = 0u; y < Height; y++) {
        const uint32_t *sRow = (const uint32_t *)(Src + (size_t)y * SrcPitch);
        uint32_t *dRow = (uint32_t *)(Dst + (size_t)y * DstPitch);
        for (x = 0u; x < Width; x++) {
            uint32_t p = sRow[x];
            uint32_t b10 = lut[p & 0xFFu];
            uint32_t g10 = lut[(p >> 8) & 0xFFu];
            uint32_t r10 = lut[(p >> 16) & 0xFFu];
            dRow[x] = 0xC0000000u | (r10 << 20) | (g10 << 10) | b10;
        }
    }
}

/*
 * Convert scRGB FP16 (linear BT.709, 1.0 = SDR white) to 10-bit sRGB W30R
 * for 10-bit SDR / Auto Color Management (WCG) output.
 */
static __inline void IddExtConvertFp16ScRgbToW30RSdr(
    const IDD_EXT_HDR_LUTS *Luts,
    const uint8_t *Src, uint32_t SrcPitch,
    uint8_t *Dst, uint32_t DstPitch,
    uint32_t Width, uint32_t Height)
{
    const float *fp16 = Luts->Fp16ToFloat;
#if IDD_HDR_HAVE_ARM64_SIMD
    const uint16_t *srgb10Lut = Luts->Srgb10Lut;
#endif
    uint32_t y, x;

    for (y = 0u; y < Height; y++) {
        const uint16_t *sRow = (const uint16_t *)(Src + (size_t)y * SrcPitch);
        uint32_t *dRow = (uint32_t *)(Dst + (size_t)y * DstPitch);
        x = 0u;
#if IDD_HDR_HAVE_ARM64_SIMD
        for (; x + 4u <= Width; x += 4u) {
            idd_f32x4_t r709 = IddExtArm64DecodeFp16x4(sRow[0], sRow[4], sRow[8],  sRow[12]);
            idd_f32x4_t g709 = IddExtArm64DecodeFp16x4(sRow[1], sRow[5], sRow[9],  sRow[13]);
            idd_f32x4_t b709 = IddExtArm64DecodeFp16x4(sRow[2], sRow[6], sRow[10], sRow[14]);
            idd_u32x4_t ri = IddExtArm64LinearToLutIdx4(r709);
            idd_u32x4_t gi = IddExtArm64LinearToLutIdx4(g709);
            idd_u32x4_t bi = IddExtArm64LinearToLutIdx4(b709);
            dRow[x + 0u] = 0xC0000000u | ((uint32_t)srgb10Lut[ri[0]] << 20) | ((uint32_t)srgb10Lut[gi[0]] << 10) | (uint32_t)srgb10Lut[bi[0]];
            dRow[x + 1u] = 0xC0000000u | ((uint32_t)srgb10Lut[ri[1]] << 20) | ((uint32_t)srgb10Lut[gi[1]] << 10) | (uint32_t)srgb10Lut[bi[1]];
            dRow[x + 2u] = 0xC0000000u | ((uint32_t)srgb10Lut[ri[2]] << 20) | ((uint32_t)srgb10Lut[gi[2]] << 10) | (uint32_t)srgb10Lut[bi[2]];
            dRow[x + 3u] = 0xC0000000u | ((uint32_t)srgb10Lut[ri[3]] << 20) | ((uint32_t)srgb10Lut[gi[3]] << 10) | (uint32_t)srgb10Lut[bi[3]];
            sRow += 16;
        }
#endif
        for (; x < Width; x++) {
            uint32_t r10 = IddExtLookupSrgb10(Luts, fp16[sRow[0]]);
            uint32_t g10 = IddExtLookupSrgb10(Luts, fp16[sRow[1]]);
            uint32_t b10 = IddExtLookupSrgb10(Luts, fp16[sRow[2]]);
            dRow[x] = 0xC0000000u | (r10 << 20) | (g10 << 10) | b10;
            sRow += 4;
        }
    }
}

/*
 * Convert 8-bit RGBA (R=[7:0], G=[15:8], B=[23:16]) to 10-bit sRGB W30R.
 */
static __inline void IddExtConvertRgbaToW30R(
    const uint8_t *Src, uint32_t SrcPitch,
    uint8_t *Dst, uint32_t DstPitch,
    uint32_t Width, uint32_t Height)
{
    uint32_t y, x;
    for (y = 0u; y < Height; y++) {
        const uint32_t *sRow = (const uint32_t *)(Src + (size_t)y * SrcPitch);
        uint32_t *dRow = (uint32_t *)(Dst + (size_t)y * DstPitch);
        for (x = 0u; x < Width; x++) {
            uint32_t p = sRow[x];
            uint32_t r = p & 0xFFu;
            uint32_t g = (p >> 8) & 0xFFu;
            uint32_t b = (p >> 16) & 0xFFu;
            uint32_t r10 = (r << 2) | (r >> 6);
            uint32_t g10 = (g << 2) | (g >> 6);
            uint32_t b10 = (b << 2) | (b >> 6);
            dRow[x] = 0xC0000000u | (r10 << 20) | (g10 << 10) | b10;
        }
    }
}

/*
 * Compute the union vertical scanline band [OutMinY, OutMaxY) for a list of
 * dirty rectangles (given as {left, top, right, bottom} int32 quads) clamped
 * to [0, FrameHeight]. Returns 1 if any non-empty dirty area exists, 0 if the
 * frame has no pixel updates and may be skipped.
 */
static __inline int IddExtComputeDirtyBand(
    const int32_t *RectsLtrb,
    uint32_t RectCount,
    uint32_t FrameWidth,
    uint32_t FrameHeight,
    uint32_t *OutMinY,
    uint32_t *OutMaxY)
{
    uint32_t minY = FrameHeight;
    uint32_t maxY = 0u;
    uint32_t i;

    if (OutMinY == NULL || OutMaxY == NULL || FrameWidth == 0u || FrameHeight == 0u) {
        return 0;
    }
    if (RectsLtrb == NULL || RectCount == 0u) {
        *OutMinY = 0u;
        *OutMaxY = 0u;
        return 0;
    }
    for (i = 0u; i < RectCount; i++) {
        int32_t l = RectsLtrb[i * 4u + 0u];
        int32_t t = RectsLtrb[i * 4u + 1u];
        int32_t r = RectsLtrb[i * 4u + 2u];
        int32_t b = RectsLtrb[i * 4u + 3u];
        uint32_t ut, ub;
        if (r <= l || b <= t) {
            continue;
        }
        if (r <= 0 || b <= 0 || l >= (int32_t)FrameWidth || t >= (int32_t)FrameHeight) {
            continue;
        }
        ut = (t < 0) ? 0u : (uint32_t)t;
        ub = (b > (int32_t)FrameHeight) ? FrameHeight : (uint32_t)b;
        if (ut < minY) minY = ut;
        if (ub > maxY) maxY = ub;
    }
    if (minY >= maxY) {
        *OutMinY = 0u;
        *OutMaxY = 0u;
        return 0;
    }
    *OutMinY = minY;
    *OutMaxY = maxY;
    return 1;
}

/*
 * Aspect-fit bilinear scaler for 10-bit W30R (X2R10G10B10) frames (Duplicate/Clone
 * while HDR10 is active).
 */
static __inline void IddExtScaleW30RAspectFit(
    const uint8_t *Src, uint32_t SrcW, uint32_t SrcH, uint32_t SrcPitch,
    uint8_t *Dst, uint32_t DstW, uint32_t DstH)
{
    uint32_t dstStride = DstW * 4u;
    uint32_t fitW, fitH, offX, offY, y, x;

    for (y = 0u; y < DstH; y++) {
        uint32_t *Row = (uint32_t *)(Dst + (size_t)y * dstStride);
        for (x = 0u; x < DstW; x++) Row[x] = 0xC0000000u;
    }
    if (SrcW == 0u || SrcH == 0u || DstW == 0u || DstH == 0u) return;

    if ((uint64_t)SrcW * DstH >= (uint64_t)DstW * SrcH) {
        fitW = DstW;
        fitH = (uint32_t)(((uint64_t)DstW * SrcH) / SrcW);
    } else {
        fitH = DstH;
        fitW = (uint32_t)(((uint64_t)DstH * SrcW) / SrcH);
    }
    if (fitW == 0u) fitW = 1u;
    if (fitH == 0u) fitH = 1u;
    offX = (DstW - fitW) / 2u;
    offY = (DstH - fitH) / 2u;

    for (y = 0u; y < fitH; y++) {
        uint64_t fy = ((uint64_t)y * ((uint64_t)SrcH << 8)) / fitH;
        uint32_t sy0 = (uint32_t)(fy >> 8);
        uint32_t sy1 = (sy0 + 1u < SrcH) ? (sy0 + 1u) : (SrcH - 1u);
        uint32_t wy = (uint32_t)(fy & 0xFFu);
        uint32_t iwy = 256u - wy;
        const uint32_t *sRow0 = (const uint32_t *)(Src + (size_t)sy0 * SrcPitch);
        const uint32_t *sRow1 = (const uint32_t *)(Src + (size_t)sy1 * SrcPitch);
        uint32_t *dRow = (uint32_t *)(Dst + (size_t)(y + offY) * dstStride) + offX;
        for (x = 0u; x < fitW; x++) {
            uint64_t fx = ((uint64_t)x * ((uint64_t)SrcW << 8)) / fitW;
            uint32_t sx0 = (uint32_t)(fx >> 8);
            uint32_t sx1 = (sx0 + 1u < SrcW) ? (sx0 + 1u) : (SrcW - 1u);
            uint32_t wx = (uint32_t)(fx & 0xFFu);
            uint32_t iwx = 256u - wx;
            uint32_t p00 = sRow0[sx0], p01 = sRow0[sx1];
            uint32_t p10 = sRow1[sx0], p11 = sRow1[sx1];
            uint32_t r0 = (((p00 >> 20) & 0x3FFu) * iwx + ((p01 >> 20) & 0x3FFu) * wx) >> 8;
            uint32_t r1 = (((p10 >> 20) & 0x3FFu) * iwx + ((p11 >> 20) & 0x3FFu) * wx) >> 8;
            uint32_t r  = (r0 * iwy + r1 * wy) >> 8;
            uint32_t g0 = (((p00 >> 10) & 0x3FFu) * iwx + ((p01 >> 10) & 0x3FFu) * wx) >> 8;
            uint32_t g1 = (((p10 >> 10) & 0x3FFu) * iwx + ((p11 >> 10) & 0x3FFu) * wx) >> 8;
            uint32_t g  = (g0 * iwy + g1 * wy) >> 8;
            uint32_t b0 = ((p00 & 0x3FFu) * iwx + (p01 & 0x3FFu) * wx) >> 8;
            uint32_t b1 = ((p10 & 0x3FFu) * iwx + (p11 & 0x3FFu) * wx) >> 8;
            uint32_t b  = (b0 * iwy + b1 * wy) >> 8;
            dRow[x] = 0xC0000000u | (r << 20) | (g << 10) | b;
        }
    }
}

#endif /* APPLE_DISPLAY_EXT_IDD_HDR_CORE_H_ */
