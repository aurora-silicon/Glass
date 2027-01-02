/* SPDX-License-Identifier: MIT */
/*
 * AvdAv1Grain.c - Clean-room MIT C11 AV1 film grain synthesis (AV1 Spec 7.18.3)
 * with ARM64 NEON fast path and exact scalar reference for 8-bit NV12 and
 * 10-bit P010 4:2:0 pictures.
 *
 * Noise is generated and applied one 32-row stripe at a time; the two rows a
 * stripe shares with the following stripe (1 row for 4:2:0 chroma) are kept in
 * per-plane tail buffers.
 */
#include "AvdAv1Grain.h"

#include <string.h>

#define AVD_AV1_NEED_GRAIN_TABLE
#include "AvdAv1Tables.h"

#if defined(__aarch64__) && !defined(AVD_AV1_GRAIN_NO_VECTOR)
#include <arm_neon.h>
#define AVD_GRAIN_NEON 1
#else
#define AVD_GRAIN_NEON 0
#endif

#define GRAIN_LUMA_W    82
#define GRAIN_LUMA_H    73
#define GRAIN_CHROMA_W  44
#define GRAIN_CHROMA_H  38

#define GRAIN_STRIPE_ROWS 32u
#define GRAIN_BLOCK       34u /* 32 samples + 2 overlap rows/cols */

typedef struct _AVD_GRAIN_PLANE {
    int16_t *Stripe;
    int16_t *Tail;
} AVD_GRAIN_PLANE;

typedef struct _AVD_GRAIN_STATE {
    int16_t  Luma[GRAIN_LUMA_H][GRAIN_LUMA_W];
    int16_t  Chroma[2][GRAIN_CHROMA_H][GRAIN_CHROMA_W];
    uint8_t  Scaling[3][256];
    int32_t  MinVal;
    int32_t  MaxVal;
    uint32_t Stride;
    uint32_t ScalingShift;
    uint32_t BitDepth;
    int32_t  ClipMin;
    int32_t  ClipMaxY;
    int32_t  ClipMaxUv;
    struct {
        bool    On;
        bool    FromLuma;
        int32_t LumaMult;
        int32_t Mult;
        int32_t Offset;
    } Uv[2];
    AVD_GRAIN_PLANE Plane[3];
} AVD_GRAIN_STATE;

static inline uint32_t GrainMinU32(uint32_t a, uint32_t b) { return a < b ? a : b; }

static inline int32_t GrainRound2(int32_t v, uint32_t n)
{
    if (n == 0u)
        return v;
    int32_t sum = v + (1 << (n - 1u));
    if (sum >= 0)
        return (int32_t)((uint32_t)sum >> n);
    return (int32_t)(~((~(uint32_t)sum) >> n));
}

static inline int32_t GrainClip(int32_t v, int32_t lo, int32_t hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

/* get_random_number() (Spec 7.18.3.2) */
static inline uint32_t GrainRandomBits(uint16_t *reg, uint32_t bits)
{
    uint32_t r = *reg;
    uint32_t b = (r ^ (r >> 1) ^ (r >> 3) ^ (r >> 12)) & 1u;
    r = (r >> 1) | (b << 15);
    *reg = (uint16_t)r;
    return (r >> (16u - bits)) & ((1u << bits) - 1u);
}

static bool GrainPointsValid(const uint8_t points[][2], uint32_t count, uint32_t max_pts)
{
    if (count > max_pts)
        return false;
    for (uint32_t i = 1u; i < count; ++i) {
        if (points[i][0] <= points[i - 1u][0])
            return false;
    }
    return true;
}

/* Scaling lookup table initialization (Spec 7.18.3.5) */
static void GrainMakeScaling(uint8_t lut[256], const uint8_t points[][2], uint32_t count)
{
    if (count == 0u) {
        memset(lut, 0, 256u);
        return;
    }
    memset(lut, points[0][1], points[0][0]);
    for (uint32_t i = 0u; i + 1u < count; ++i) {
        int32_t dx = (int32_t)points[i + 1u][0] - (int32_t)points[i][0];
        int32_t dy = (int32_t)points[i + 1u][1] - (int32_t)points[i][1];
        int32_t delta = dy * ((65536 + (dx >> 1)) / dx);
        for (int32_t x = 0; x < dx; ++x)
            lut[points[i][0] + (uint32_t)x] =
                (uint8_t)((int32_t)points[i][1] + ((x * delta + 32768) >> 16));
    }
    uint32_t last = points[count - 1u][0];
    memset(lut + last, points[count - 1u][1], 256u - last);
}

/* Gaussian noise template seed fill (Spec 7.18.3.3) */
static void GrainMakeNoise(int16_t *out, uint32_t count, uint16_t seed, uint32_t shift, bool on)
{
    if (!on) {
        memset(out, 0, (size_t)count * sizeof(*out));
        return;
    }
    for (uint32_t i = 0u; i < count; ++i)
        out[i] = (int16_t)GrainRound2((int32_t)kAvdAv1GaussianSequence[GrainRandomBits(&seed, 11u)],
                                      shift);
}

static void GrainMakeTemplates(AVD_GRAIN_STATE *s, const AVD_AV1_FILM_GRAIN *fg)
{
    const int lag = (int)fg->ArCoeffLag;
    const uint32_t ar_shift = (uint32_t)fg->ArCoeffShiftMinus6 + 6u;
    const uint32_t shift = 12u - s->BitDepth + (uint32_t)fg->GrainScaleShift;
    const uint16_t seed = fg->GrainSeed;
    const bool luma_on = fg->NumYPoints != 0u;

    GrainMakeNoise(&s->Luma[0][0], (uint32_t)(GRAIN_LUMA_H * GRAIN_LUMA_W), seed, shift, luma_on);
    if (luma_on) {
        for (int y = 3; y < GRAIN_LUMA_H; ++y) {
            for (int x = 3; x < GRAIN_LUMA_W - 3; ++x) {
                const uint8_t *c = fg->ArCoeffsY;
                int32_t sum = 0;
                for (int dy = -lag; dy <= 0; ++dy) {
                    for (int dx = -lag; dx <= lag && (dy < 0 || dx < 0); ++dx)
                        sum += ((int32_t)(*c++) - 128) * (int32_t)s->Luma[y + dy][x + dx];
                }
                s->Luma[y][x] = (int16_t)GrainClip(
                    (int32_t)s->Luma[y][x] + GrainRound2(sum, ar_shift), s->MinVal, s->MaxVal);
            }
        }
    }

    for (uint32_t p = 0u; p < 2u; ++p) {
        GrainMakeNoise(&s->Chroma[p][0][0], (uint32_t)(GRAIN_CHROMA_H * GRAIN_CHROMA_W),
                       (uint16_t)(seed ^ (p == 0u ? 0xb524u : 0x49d8u)), shift, s->Uv[p].On);
        if (!s->Uv[p].On)
            continue;
        for (int y = 3; y < GRAIN_CHROMA_H; ++y) {
            for (int x = 3; x < GRAIN_CHROMA_W - 3; ++x) {
                const uint8_t *c = (p == 0u) ? fg->ArCoeffsCb : fg->ArCoeffsCr;
                int32_t sum = 0;
                for (int dy = -lag; dy <= 0; ++dy) {
                    for (int dx = -lag; dx <= lag && (dy < 0 || dx < 0); ++dx)
                        sum += ((int32_t)(*c++) - 128) * (int32_t)s->Chroma[p][y + dy][x + dx];
                }
                if (luma_on) {
                    const int16_t *l = &s->Luma[(y - 3) * 2 + 3][(x - 3) * 2 + 3];
                    int32_t lsum = (int32_t)l[0] + (int32_t)l[1] +
                                   (int32_t)l[GRAIN_LUMA_W] + (int32_t)l[GRAIN_LUMA_W + 1];
                    sum += ((int32_t)(*c) - 128) * GrainRound2(lsum, 2u);
                }
                s->Chroma[p][y][x] = (int16_t)GrainClip(
                    (int32_t)s->Chroma[p][y][x] + GrainRound2(sum, ar_shift),
                    s->MinVal, s->MaxVal);
            }
        }
    }
}

static void GrainPutBlock(const AVD_GRAIN_STATE *s, int16_t *dst, const int16_t *tmpl,
                          uint32_t tmpl_stride, uint32_t rows, uint32_t cols, bool blend)
{
    for (uint32_t y = 0u; y < rows; ++y) {
        int32_t a = dst[0], b = dst[1];
        memcpy(dst, tmpl, (size_t)cols * sizeof(*dst));
        if (blend && cols == GRAIN_BLOCK) {
            dst[0] = (int16_t)GrainClip(GrainRound2(a * 27 + (int32_t)tmpl[0] * 17, 5u),
                                        s->MinVal, s->MaxVal);
            dst[1] = (int16_t)GrainClip(GrainRound2(b * 17 + (int32_t)tmpl[1] * 27, 5u),
                                        s->MinVal, s->MaxVal);
        } else if (blend) {
            dst[0] = (int16_t)GrainClip(GrainRound2(a * 23 + (int32_t)tmpl[0] * 22, 5u),
                                        s->MinVal, s->MaxVal);
        }
        dst += s->Stride;
        tmpl += tmpl_stride;
    }
}

static void GrainMakeStripe(AVD_GRAIN_STATE *s, const AVD_AV1_FILM_GRAIN *fg,
                            uint32_t width, uint32_t number)
{
    const bool overlap = fg->OverlapFlag;
    uint16_t reg = fg->GrainSeed;
    reg ^= (uint16_t)(((number * 37u + 178u) & 255u) << 8);
    reg ^= (uint16_t)((number * 173u + 105u) & 255u);

    for (uint32_t x = 0u; x < (width + 1u) / 2u; x += 16u) {
        uint32_t r = GrainRandomBits(&reg, 8u);
        uint32_t ox = r >> 4, oy = r & 15u;
        bool blend = overlap && x > 0u;
        GrainPutBlock(s, s->Plane[0].Stripe + x * 2u, &s->Luma[9u + oy * 2u][9u + ox * 2u],
                      GRAIN_LUMA_W, GRAIN_BLOCK, GRAIN_BLOCK, blend);
        for (uint32_t p = 0u; p < 2u; ++p) {
            GrainPutBlock(s, s->Plane[1u + p].Stripe + x, &s->Chroma[p][6u + oy][6u + ox],
                          GRAIN_CHROMA_W, GRAIN_BLOCK / 2u, GRAIN_BLOCK / 2u, blend);
        }
    }

    for (uint32_t p = 0u; p < 3u; ++p) {
        const uint32_t shared = (p == 0u) ? 2u : 1u;
        const uint32_t cols = (p == 0u) ? width : (width + 1u) / 2u;
        int16_t *stripe = s->Plane[p].Stripe;
        int16_t *tail = s->Plane[p].Tail;
        for (uint32_t y = 0u; y < shared; ++y) {
            int16_t *row = stripe + (size_t)y * s->Stride;
            const int16_t *old = tail + (size_t)y * s->Stride;
            const int32_t wo = (p != 0u) ? 23 : (y == 0u ? 27 : 17);
            const int32_t wn = (p != 0u) ? 22 : (y == 0u ? 17 : 27);
            if (overlap && number > 0u) {
                for (uint32_t x = 0u; x < cols; ++x) {
                    row[x] = (int16_t)GrainClip(
                        GrainRound2((int32_t)old[x] * wo + (int32_t)row[x] * wn, 5u),
                        s->MinVal, s->MaxVal);
                }
            }
        }
        memcpy(tail, stripe + (size_t)((GRAIN_BLOCK - 2u) / (p == 0u ? 1u : 2u)) * s->Stride,
               (size_t)shared * s->Stride * sizeof(*tail));
    }
}

static inline int32_t GrainScaleLut(const uint8_t lut[256], int32_t v, uint32_t bit_depth)
{
    uint32_t shift = bit_depth - 8u;
    uint32_t i = (uint32_t)v >> shift;
    int32_t rem = v & ((1 << shift) - 1);
    int32_t a = (int32_t)lut[i];
    int32_t b = (int32_t)lut[i < 255u ? i + 1u : 255u];
    return a + GrainRound2((b - a) * rem, shift);
}

static inline int32_t GrainLoadSample(const uint8_t *row, uint32_t x, uint32_t bit_depth)
{
    if (bit_depth == 8u)
        return (int32_t)row[x];
    uint16_t tmp = 0u;
    memcpy(&tmp, row + (size_t)x * 2u, sizeof(tmp));
    return (int32_t)(tmp >> 6);
}

static inline void GrainStoreSample(uint8_t *row, uint32_t x, uint32_t bit_depth, int32_t v)
{
    if (bit_depth == 8u) {
        row[x] = (uint8_t)v;
    } else {
        uint16_t tmp = (uint16_t)((uint32_t)v << 6);
        memcpy(row + (size_t)x * 2u, &tmp, sizeof(tmp));
    }
}

#if AVD_GRAIN_NEON
typedef struct _AVD_GRAIN_LUT_VEC {
    uint8x16x4_t T[4];
} AVD_GRAIN_LUT_VEC;

static inline AVD_GRAIN_LUT_VEC GrainLutLoad(const uint8_t lut[256])
{
    AVD_GRAIN_LUT_VEC v;
    for (uint32_t i = 0u; i < 4u; ++i)
        v.T[i] = vld1q_u8_x4(lut + i * 64u);
    return v;
}

static inline uint8x8_t GrainLutGet(const AVD_GRAIN_LUT_VEC *v, uint8x8_t i)
{
    const uint8x8_t step = vdup_n_u8(64);
    uint8x8_t r = vqtbl4_u8(v->T[0], i);
    for (uint32_t n = 1u; n < 4u; ++n) {
        i = vsub_u8(i, step);
        r = vqtbx4_u8(r, v->T[n], i);
    }
    return r;
}

static inline int16x8_t GrainNoiseGetNeon(const AVD_GRAIN_LUT_VEC *lut, uint16x8_t v,
                                          int16x8_t noise, bool ten, int16x8_t up)
{
    int16x8_t scale;
    if (ten) {
        uint8x8_t i = vshrn_n_u16(v, 2);
        int16x8_t a = vreinterpretq_s16_u16(vmovl_u8(GrainLutGet(lut, i)));
        int16x8_t b = vreinterpretq_s16_u16(
            vmovl_u8(GrainLutGet(lut, vqadd_u8(i, vdup_n_u8(1)))));
        int16x8_t rem = vreinterpretq_s16_u16(vandq_u16(v, vdupq_n_u16(3)));
        scale = vaddq_s16(a, vrshrq_n_s16(vmulq_s16(vsubq_s16(b, a), rem), 2));
    } else {
        scale = vreinterpretq_s16_u16(vmovl_u8(GrainLutGet(lut, vmovn_u16(v))));
    }
    return vqrdmulhq_s16(vshlq_s16(scale, up), noise);
}

static inline uint16x8_t GrainAddNoiseNeon(uint16x8_t v, int16x8_t noise,
                                           int16x8_t lo, int16x8_t hi)
{
    int16x8_t r = vaddq_s16(vreinterpretq_s16_u16(v), noise);
    return vreinterpretq_u16_s16(vmaxq_s16(lo, vminq_s16(hi, r)));
}
#endif

static void GrainLumaRow(const AVD_GRAIN_STATE *s, const uint8_t *src, uint8_t *dst,
                         const int16_t *noise, uint32_t width, bool use_neon)
{
    uint32_t x = 0u;
#if AVD_GRAIN_NEON
    if (use_neon && (s->BitDepth == 8u || (((uintptr_t)src | (uintptr_t)dst) & 1u) == 0u)) {
        const bool ten = (s->BitDepth == 10u);
        const AVD_GRAIN_LUT_VEC lut = GrainLutLoad(s->Scaling[0]);
        const int16x8_t up = vdupq_n_s16((int16_t)(15 - (int)s->ScalingShift));
        const int16x8_t lo = vdupq_n_s16((int16_t)s->ClipMin);
        const int16x8_t hi = vdupq_n_s16((int16_t)s->ClipMaxY);
        for (; x + 8u <= width; x += 8u) {
            uint16x8_t v = ten ? vshrq_n_u16(vld1q_u16((const uint16_t *)src + x), 6)
                               : vmovl_u8(vld1_u8(src + x));
            v = GrainAddNoiseNeon(v, GrainNoiseGetNeon(&lut, v, vld1q_s16(noise + x), ten, up),
                                  lo, hi);
            if (ten)
                vst1q_u16((uint16_t *)dst + x, vshlq_n_u16(v, 6));
            else
                vst1_u8(dst + x, vmovn_u16(v));
        }
    }
#else
    (void)use_neon;
#endif
    for (; x < width; ++x) {
        int32_t v = GrainLoadSample(src, x, s->BitDepth);
        int32_t n = GrainRound2(GrainScaleLut(s->Scaling[0], v, s->BitDepth) * (int32_t)noise[x],
                                s->ScalingShift);
        GrainStoreSample(dst, x, s->BitDepth, GrainClip(v + n, s->ClipMin, s->ClipMaxY));
    }
}

static void GrainChromaRow(const AVD_GRAIN_STATE *s, const uint8_t *luma, const uint8_t *src,
                           uint8_t *dst, const int16_t *const noise[2], uint32_t width,
                           bool use_neon)
{
    const uint32_t cols = (width + 1u) / 2u;
    const int32_t top = (1 << s->BitDepth) - 1;
    uint32_t x = 0u;
#if AVD_GRAIN_NEON
    if (use_neon && (s->BitDepth == 8u ||
                     (((uintptr_t)luma | (uintptr_t)src | (uintptr_t)dst) & 1u) == 0u)) {
        const bool ten = (s->BitDepth == 10u);
        const AVD_GRAIN_LUT_VEC lut[2] = {
            GrainLutLoad(s->Scaling[1]), GrainLutLoad(s->Scaling[2])
        };
        const int16x8_t up = vdupq_n_s16((int16_t)(15 - (int)s->ScalingShift));
        const int16x8_t lo = vdupq_n_s16((int16_t)s->ClipMin);
        const int16x8_t hi = vdupq_n_s16((int16_t)s->ClipMaxUv);
        for (; x * 2u + 16u <= width; x += 8u) {
            uint16x8_t avg;
            uint16x8x2_t c;
            if (ten) {
                uint16x8x2_t l = vld2q_u16((const uint16_t *)luma + x * 2u);
                avg = vrhaddq_u16(vshrq_n_u16(l.val[0], 6), vshrq_n_u16(l.val[1], 6));
                c = vld2q_u16((const uint16_t *)src + x * 2u);
                c.val[0] = vshrq_n_u16(c.val[0], 6);
                c.val[1] = vshrq_n_u16(c.val[1], 6);
            } else {
                uint8x8x2_t l = vld2_u8(luma + x * 2u);
                uint8x8x2_t n = vld2_u8(src + x * 2u);
                avg = vmovl_u8(vrhadd_u8(l.val[0], l.val[1]));
                c.val[0] = vmovl_u8(n.val[0]);
                c.val[1] = vmovl_u8(n.val[1]);
            }
            for (uint32_t p = 0u; p < 2u; ++p) {
                if (!s->Uv[p].On)
                    continue;
                uint16x8_t v = avg;
                if (!s->Uv[p].FromLuma) {
                    int16x8_t a = vreinterpretq_s16_u16(avg);
                    int16x8_t o = vreinterpretq_s16_u16(c.val[p]);
                    int16_t ml = (int16_t)s->Uv[p].LumaMult;
                    int16_t mc = (int16_t)s->Uv[p].Mult;
                    int32x4_t lv = vmlal_n_s16(vmull_n_s16(vget_low_s16(a), ml),
                                               vget_low_s16(o), mc);
                    int32x4_t hv = vmlal_n_s16(vmull_n_s16(vget_high_s16(a), ml),
                                               vget_high_s16(o), mc);
                    int16x8_t m = vcombine_s16(vshrn_n_s32(lv, 6), vshrn_n_s32(hv, 6));
                    m = vaddq_s16(m, vdupq_n_s16((int16_t)s->Uv[p].Offset));
                    m = vmaxq_s16(vdupq_n_s16(0), vminq_s16(vdupq_n_s16((int16_t)top), m));
                    v = vreinterpretq_u16_s16(m);
                }
                c.val[p] = GrainAddNoiseNeon(
                    c.val[p], GrainNoiseGetNeon(&lut[p], v, vld1q_s16(noise[p] + x), ten, up),
                    lo, hi);
            }
            if (ten) {
                c.val[0] = vshlq_n_u16(c.val[0], 6);
                c.val[1] = vshlq_n_u16(c.val[1], 6);
                vst2q_u16((uint16_t *)dst + x * 2u, c);
            } else {
                uint8x8x2_t n = { { vmovn_u16(c.val[0]), vmovn_u16(c.val[1]) } };
                vst2_u8(dst + x * 2u, n);
            }
        }
    }
#else
    (void)use_neon;
#endif
    for (; x < cols; ++x) {
        int32_t l0 = GrainLoadSample(luma, x * 2u, s->BitDepth);
        int32_t l1 = GrainLoadSample(luma, GrainMinU32(x * 2u + 1u, width - 1u), s->BitDepth);
        int32_t avg = (l0 + l1 + 1) >> 1;
        for (uint32_t p = 0u; p < 2u; ++p) {
            int32_t o = GrainLoadSample(src, x * 2u + p, s->BitDepth);
            if (s->Uv[p].On) {
                int32_t v = avg;
                if (!s->Uv[p].FromLuma) {
                    int32_t prod = avg * s->Uv[p].LumaMult + o * s->Uv[p].Mult;
                    int32_t scaled = (prod >= 0) ? (int32_t)((uint32_t)prod >> 6)
                                                 : (int32_t)(~((~(uint32_t)prod) >> 6));
                    v = GrainClip(scaled + s->Uv[p].Offset, 0, top);
                }
                o += GrainRound2(
                    GrainScaleLut(s->Scaling[1u + p], v, s->BitDepth) * (int32_t)noise[p][x],
                    s->ScalingShift);
                o = GrainClip(o, s->ClipMin, s->ClipMaxUv);
            }
            GrainStoreSample(dst, x * 2u + p, s->BitDepth, o);
        }
    }
}

static uint32_t GrainStripeStride(uint32_t width)
{
    return AvdAlignUpU32(width + GRAIN_BLOCK, 32u);
}

size_t AvdAv1GrainWorkSize(uint32_t width)
{
    const size_t rows = (size_t)(GRAIN_BLOCK + 2u) + 2u * (size_t)(GRAIN_BLOCK / 2u + 1u);
    return AvdAlignUpU64(sizeof(AVD_GRAIN_STATE), 16ULL) +
           rows * (size_t)GrainStripeStride(width) * sizeof(int16_t);
}

static bool AvdAv1ApplyGrainImpl(const AVD_AV1_FILM_GRAIN *fg, uint32_t bit_depth,
                                 uint32_t width, uint32_t height,
                                 const AVD_AV1_GRAIN_IMAGE *src,
                                 const AVD_AV1_GRAIN_IMAGE *dst, void *work,
                                 bool use_neon)
{
    if (!fg || !src || !dst || !work || !src->Y || !src->Uv || !dst->Y || !dst->Uv)
        return false;
    if ((bit_depth != 8u && bit_depth != 10u) || width == 0u || height == 0u ||
        width > AVD_AV1_MAX_FRAME_DIM || height > AVD_AV1_MAX_FRAME_DIM)
        return false;
    if (fg->ScalingShiftMinus8 > 3u || fg->ArCoeffLag > 3u ||
        fg->ArCoeffShiftMinus6 > 3u || fg->GrainScaleShift > 3u)
        return false;
    if (!GrainPointsValid(fg->ScalingPointsY, fg->NumYPoints, 14u) ||
        !GrainPointsValid(fg->ScalingPointsCb, fg->NumCbPoints, 10u) ||
        !GrainPointsValid(fg->ScalingPointsCr, fg->NumCrPoints, 10u))
        return false;

    const size_t bytes = (size_t)width << (bit_depth > 8u ? 1u : 0u);
    const size_t uv_bytes = (size_t)((width + 1u) & ~1u) << (bit_depth > 8u ? 1u : 0u);
    if (src->Pitch < uv_bytes || dst->Pitch < uv_bytes)
        return false;

    AVD_GRAIN_STATE *s = (AVD_GRAIN_STATE *)work;
    const bool from_luma = fg->ChromaScalingFromLuma;
    const uint32_t up = bit_depth - 8u;
    s->BitDepth = bit_depth;
    s->ScalingShift = (uint32_t)fg->ScalingShiftMinus8 + 8u;
    s->MinVal = -(128 << up);
    s->MaxVal = (128 << up) - 1;
    if (fg->ClipToRestrictedRange) {
        s->ClipMin = 16 << up;
        s->ClipMaxY = 235 << up;
        s->ClipMaxUv = (fg->MatrixCoeffIsIdentity ? 235 : 240) << up;
    } else {
        s->ClipMin = 0;
        s->ClipMaxY = s->ClipMaxUv = (256 << up) - 1;
    }

    const bool luma_on = fg->NumYPoints != 0u;
    GrainMakeScaling(s->Scaling[0], fg->ScalingPointsY, fg->NumYPoints);
    for (uint32_t p = 0u; p < 2u; ++p) {
        const bool cb = (p == 0u);
        const uint32_t pts = cb ? fg->NumCbPoints : fg->NumCrPoints;
        s->Uv[p].On = (pts != 0u) || from_luma;
        s->Uv[p].FromLuma = from_luma;
        s->Uv[p].LumaMult = (int32_t)(cb ? fg->CbLumaMult : fg->CrLumaMult) - 128;
        s->Uv[p].Mult = (int32_t)(cb ? fg->CbMult : fg->CrMult) - 128;
        s->Uv[p].Offset =
            (((int32_t)((cb ? fg->CbOffset : fg->CrOffset) & 0x1ffu)) - 256) * (1 << up);
        if (from_luma) {
            memcpy(s->Scaling[1u + p], s->Scaling[0], sizeof(s->Scaling[0]));
        } else {
            GrainMakeScaling(s->Scaling[1u + p],
                             cb ? fg->ScalingPointsCb : fg->ScalingPointsCr, pts);
        }
    }
    GrainMakeTemplates(s, fg);

    s->Stride = GrainStripeStride(width);
    int16_t *mem = (int16_t *)((uint8_t *)work + AvdAlignUpU64(sizeof(AVD_GRAIN_STATE), 16ULL));
    for (uint32_t p = 0u; p < 3u; ++p) {
        s->Plane[p].Stripe = mem;
        mem += (size_t)(p == 0u ? GRAIN_BLOCK : GRAIN_BLOCK / 2u) * (size_t)s->Stride;
        s->Plane[p].Tail = mem;
        mem += (size_t)(p == 0u ? 2u : 1u) * (size_t)s->Stride;
    }

    for (uint32_t top = 0u, number = 0u; top < height; top += GRAIN_STRIPE_ROWS, ++number) {
        GrainMakeStripe(s, fg, width, number);
        const uint32_t rows = GrainMinU32(GRAIN_STRIPE_ROWS, height - top);
        for (uint32_t y = 0u; y < rows; ++y) {
            const uint8_t *in = src->Y + (size_t)(top + y) * src->Pitch;
            uint8_t *out = dst->Y + (size_t)(top + y) * dst->Pitch;
            if (luma_on)
                GrainLumaRow(s, in, out, s->Plane[0].Stripe + (size_t)y * s->Stride, width, use_neon);
            else
                memcpy(out, in, bytes);
        }
        for (uint32_t y = 0u; y < (rows + 1u) / 2u; ++y) {
            const uint32_t line = top / 2u + y;
            const uint8_t *in = src->Uv + (size_t)line * src->Pitch;
            uint8_t *out = dst->Uv + (size_t)line * dst->Pitch;
            const int16_t *const noise[2] = {
                s->Plane[1].Stripe + (size_t)y * s->Stride,
                s->Plane[2].Stripe + (size_t)y * s->Stride
            };
            if (s->Uv[0].On || s->Uv[1].On) {
                GrainChromaRow(s, src->Y + (size_t)line * 2u * src->Pitch,
                               in, out, noise, width, use_neon);
            } else {
                memcpy(out, in, uv_bytes);
            }
        }
    }
    return true;
}

bool AvdAv1ApplyGrain(const AVD_AV1_FILM_GRAIN *fg, uint32_t bit_depth,
                      uint32_t width, uint32_t height,
                      const AVD_AV1_GRAIN_IMAGE *src,
                      const AVD_AV1_GRAIN_IMAGE *dst, void *work)
{
    return AvdAv1ApplyGrainImpl(fg, bit_depth, width, height, src, dst, work, true);
}

bool AvdAv1ApplyGrainScalar(const AVD_AV1_FILM_GRAIN *fg, uint32_t bit_depth,
                            uint32_t width, uint32_t height,
                            const AVD_AV1_GRAIN_IMAGE *src,
                            const AVD_AV1_GRAIN_IMAGE *dst, void *work)
{
    return AvdAv1ApplyGrainImpl(fg, bit_depth, width, height, src, dst, work, false);
}
