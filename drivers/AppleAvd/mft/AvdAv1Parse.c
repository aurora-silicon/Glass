/* SPDX-License-Identifier: MIT */
/*
 * AvdAv1Parse.c - Clean-room MIT C11 AV1 OBU / av1C bitstream parser
 * (AV1 Spec Sections 4.10, 5.3, 5.5, 5.8, 5.9, 5.10, 5.11, and 7.8).
 */
#include "AvdAv1Parse.h"

#include <string.h>

#define AV1_SELECT_SCREEN_CONTENT_TOOLS 2u
#define AV1_SELECT_INTEGER_MV           2u

#define AV1_MAX_TILE_WIDTH  4096u
#define AV1_MAX_TILE_AREA   (4096u * 2304u)
#define AV1_MAX_TILE_COLS   64u
#define AV1_MAX_TILE_ROWS   64u

static const int8_t kDefaultRefDeltas[8] = { 1, 0, 0, 0, -1, 0, -1, -1 };
static const int8_t kDefaultModeDeltas[2] = { 0, 0 };
static const uint8_t kSegFeatureBits[8] = { 8u, 6u, 6u, 6u, 6u, 3u, 0u, 0u };
static const uint8_t kSegFeatureSigned[8] = { 1u, 1u, 1u, 1u, 1u, 0u, 0u, 0u };
static const int16_t kSegFeatureMax[8] = { 255, 63, 63, 63, 63, 7, 0, 0 };
static const uint8_t kRemapLrType[4] = {
    AVD_AV1_RESTORE_NONE,
    AVD_AV1_RESTORE_SWITCHABLE,
    AVD_AV1_RESTORE_WIENER,
    AVD_AV1_RESTORE_SGRPROJ,
};

/* =========================================================================
 * Bounds-Checked MSB-First Bit Reader (No EPB Stripping)
 * ========================================================================= */

typedef struct _AV1_BR {
    const uint8_t *Data;
    size_t         Size;
    size_t         BitPos;
    size_t         TotalBits;
    bool           Error;
} AV1_BR;

static void Av1BrInit(AV1_BR *br, const uint8_t *data, size_t size)
{
    br->Data = data;
    br->Size = size;
    br->BitPos = 0u;
    br->TotalBits = (size <= (SIZE_MAX / 8u)) ? (size * 8u) : SIZE_MAX;
    br->Error = (data == NULL && size != 0u);
}

static uint32_t Av1BrReadBit(AV1_BR *br)
{
    if (br->Error || br->BitPos >= br->TotalBits) {
        br->Error = true;
        return 0u;
    }
    size_t byte_idx = br->BitPos >> 3;
    uint32_t bit_shift = 7u - (uint32_t)(br->BitPos & 7u);
    br->BitPos++;
    return ((uint32_t)br->Data[byte_idx] >> bit_shift) & 1u;
}

static uint32_t Av1BrReadBits(AV1_BR *br, uint32_t n)
{
    if (n == 0u)
        return 0u;
    if (n > 32u || br->Error || br->BitPos > br->TotalBits || (br->TotalBits - br->BitPos) < (size_t)n) {
        br->Error = true;
        return 0u;
    }
    uint32_t val = 0u;
    uint32_t rem = n;
    while (rem > 0u) {
        size_t byte_idx = br->BitPos >> 3;
        uint32_t bit_in_byte = (uint32_t)(br->BitPos & 7u);
        uint32_t avail = 8u - bit_in_byte;
        uint32_t take = (rem < avail) ? rem : avail;
        uint32_t shift = avail - take;
        uint32_t mask = (1u << take) - 1u;
        uint32_t chunk = ((uint32_t)br->Data[byte_idx] >> shift) & mask;
        val = (val << take) | chunk;
        br->BitPos += (size_t)take;
        rem -= take;
    }
    return val;
}

static void Av1BrSkipBits(AV1_BR *br, uint32_t n)
{
    if (br->Error || br->BitPos > br->TotalBits || (br->TotalBits - br->BitPos) < (size_t)n) {
        br->Error = true;
        return;
    }
    br->BitPos += (size_t)n;
}

/* Spec 4.10.6 su(n): signed n-bit integer (1 <= n <= 32), zero UB. */
static int32_t Av1BrReadSu(AV1_BR *br, uint32_t n)
{
    if (n == 0u || n > 32u) {
        br->Error = true;
        return 0;
    }
    uint32_t v = Av1BrReadBits(br, n);
    if (br->Error)
        return 0;
    if (n == 32u)
        return (int32_t)v;
    uint32_t sign_mask = 1u << (n - 1u);
    if (v & sign_mask)
        return -(int32_t)((1u << n) - v);
    return (int32_t)v;
}

/* Spec 4.10.3 uvlc() */
static uint32_t Av1BrReadUvlc(AV1_BR *br)
{
    uint32_t leading_zeros = 0u;
    while (!br->Error) {
        uint32_t done = Av1BrReadBit(br);
        if (br->Error)
            return 0u;
        if (done)
            break;
        leading_zeros++;
        if (leading_zeros > 64u) {
            br->Error = true;
            return 0u;
        }
    }
    if (leading_zeros >= 32u)
        return 0xffffffffu;
    uint32_t val = Av1BrReadBits(br, leading_zeros);
    return val + ((1u << leading_zeros) - 1u);
}

static uint32_t Av1FloorLog2(uint32_t x)
{
    uint32_t s = 0u;
    while (x > 1u) {
        x >>= 1;
        s++;
    }
    return s;
}

/* Spec 4.10.7 ns(n) */
static uint32_t Av1BrReadNs(AV1_BR *br, uint32_t n)
{
    if (n == 0u || n > 0x7fffffffu) {
        br->Error = true;
        return 0u;
    }
    if (n == 1u)
        return 0u;
    uint32_t w = Av1FloorLog2(n) + 1u;
    uint32_t m = (1u << w) - n;
    uint32_t v = Av1BrReadBits(br, w - 1u);
    if (br->Error || v < m)
        return v;
    uint32_t extra = Av1BrReadBit(br);
    return (v << 1) - m + extra;
}

/* Spec 5.3.5 byte_alignment() */
static void Av1BrByteAlign(AV1_BR *br)
{
    uint32_t rem = (uint32_t)(br->BitPos & 7u);
    if (rem != 0u)
        Av1BrSkipBits(br, 8u - rem);
}

/* Spec 4.10.4 le(n) on byte-aligned data (1 <= n <= 4) */
static uint32_t Av1ReadLe(const uint8_t *p, uint32_t n)
{
    uint32_t t = 0u;
    for (uint32_t i = 0u; i < n; ++i)
        t |= ((uint32_t)p[i]) << (i * 8u);
    return t;
}

static inline uint32_t Av1TileLog2(uint32_t blk_size, uint32_t target)
{
    uint32_t k = 0u;
    while ((blk_size << k) < target && k < 31u)
        k++;
    return k;
}

static inline int32_t Av1ClampI32(int32_t v, int32_t lo, int32_t hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

static inline int32_t Av1ParseAsr32(int32_t v, uint32_t shift)
{
    if (shift == 0u)
        return v;
    if (v >= 0)
        return (int32_t)((uint32_t)v >> shift);
    return (int32_t)(~((~(uint32_t)v) >> shift));
}

static uint64_t Av1GcdU64(uint64_t a, uint64_t b)
{
    while (b != 0ULL) {
        uint64_t t = a % b;
        a = b;
        b = t;
    }
    return a ? a : 1ULL;
}

/* =========================================================================
 * OBU Header & LEB128 Framing (Spec 4.10.5, 5.3.1, 5.3.2)
 * ========================================================================= */

bool AvdAv1ReadLeb128(const uint8_t *data, size_t size, size_t *pos, uint32_t *out_val)
{
    if (!data || !pos || !out_val)
        return false;
    uint64_t val = 0ULL;
    size_t p = *pos;
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (p >= size)
            return false;
        uint8_t byte = data[p++];
        val |= ((uint64_t)(byte & 0x7fu)) << (i * 7u);
        if ((byte & 0x80u) == 0u) {
            if (val > 0xffffffffULL)
                return false;
            *pos = p;
            *out_val = (uint32_t)val;
            return true;
        }
    }
    return false;
}

typedef struct _AV1_OBU_SLICE {
    uint8_t        Type;
    uint8_t        TemporalId;
    uint8_t        SpatialId;
    const uint8_t *Payload;
    size_t         PayloadOff;
    size_t         PayloadSize;
} AV1_OBU_SLICE;

static bool Av1ReadNextObu(const uint8_t *data, size_t size, size_t *pos, AV1_OBU_SLICE *out)
{
    if (!data || !pos || !out || *pos >= size)
        return false;
    memset(out, 0, sizeof(*out));
    size_t p = *pos;
    uint8_t b0 = data[p++];
    if ((b0 & 0x80u) != 0u) /* obu_forbidden_bit must be 0 */
        return false;
    out->Type = (b0 >> 3) & 0x0fu;
    bool has_ext = ((b0 >> 2) & 1u) != 0u;
    bool has_size = ((b0 >> 1) & 1u) != 0u;

    if (has_ext) {
        if (p >= size)
            return false;
        uint8_t b1 = data[p++];
        out->TemporalId = (b1 >> 5) & 0x07u;
        out->SpatialId = (b1 >> 3) & 0x03u;
    }

    size_t obu_size = 0u;
    if (has_size) {
        uint32_t sz32 = 0u;
        if (!AvdAv1ReadLeb128(data, size, &p, &sz32))
            return false;
        obu_size = (size_t)sz32;
        if (obu_size > size - p)
            return false;
    } else {
        obu_size = size - p;
    }

    out->Payload = data + p;
    out->PayloadOff = p;
    out->PayloadSize = obu_size;
    *pos = p + obu_size;
    return true;
}

/* =========================================================================
 * OBU_SEQUENCE_HEADER (Spec 5.5.1, 5.5.2)
 * ========================================================================= */

AVD_AV1_PARSE_RESULT AvdAv1ParseSequenceHeader(const uint8_t *payload, size_t size,
                                               AVD_AV1_SEQ_HDR *out)
{
    if (!payload || size == 0u || !out)
        return AVD_AV1_PARSE_ERROR;

    AVD_AV1_SEQ_HDR seq;
    memset(&seq, 0, sizeof(seq));

    AV1_BR br;
    Av1BrInit(&br, payload, size);

    seq.SeqProfile = (uint8_t)Av1BrReadBits(&br, 3u);
    seq.StillPicture = Av1BrReadBit(&br) != 0u;
    seq.ReducedStillPictureHeader = Av1BrReadBit(&br) != 0u;

    if (seq.ReducedStillPictureHeader) {
        seq.TimingInfoPresent = false;
        seq.DecoderModelInfoPresent = false;
        seq.OperatingPointsCntMinus1 = 0u;
        seq.OperatingPointIdc[0] = 0u;
        (void)Av1BrReadBits(&br, 5u); /* seq_level_idx[0] */
        seq.DecoderModelPresentForOp[0] = false;
    } else {
        seq.TimingInfoPresent = Av1BrReadBit(&br) != 0u;
        if (seq.TimingInfoPresent) {
            uint32_t num_units = Av1BrReadBits(&br, 32u);
            uint32_t time_scale = Av1BrReadBits(&br, 32u);
            seq.EqualPictureInterval = Av1BrReadBit(&br) != 0u;
            uint32_t ticks_m1 = 0u;
            if (seq.EqualPictureInterval)
                ticks_m1 = Av1BrReadUvlc(&br);
            if (seq.EqualPictureInterval && num_units > 0u && time_scale > 0u &&
                ticks_m1 < 0xffffffffu) {
                uint64_t num = (uint64_t)time_scale;
                uint64_t den = (uint64_t)num_units * ((uint64_t)ticks_m1 + 1ULL);
                if (den > 0ULL) {
                    uint64_t g = Av1GcdU64(num, den);
                    num /= g;
                    den /= g;
                    if (num > 0ULL && den > 0ULL && num <= 0xffffffffULL && den <= 0xffffffffULL) {
                        seq.Vui.HasTiming = true;
                        seq.Vui.FpsNum = (uint32_t)num;
                        seq.Vui.FpsDen = (uint32_t)den;
                    }
                }
            }
            seq.DecoderModelInfoPresent = Av1BrReadBit(&br) != 0u;
            if (seq.DecoderModelInfoPresent) {
                seq.BufferDelayLengthMinus1 = (uint8_t)Av1BrReadBits(&br, 5u);
                (void)Av1BrReadBits(&br, 32u); /* num_units_in_decoding_tick */
                seq.BufferRemovalTimeLengthMinus1 = (uint8_t)Av1BrReadBits(&br, 5u);
                seq.FramePresentationTimeLengthMinus1 = (uint8_t)Av1BrReadBits(&br, 5u);
            }
        }
        bool initial_display_delay_present = Av1BrReadBit(&br) != 0u;
        seq.OperatingPointsCntMinus1 = (uint8_t)Av1BrReadBits(&br, 5u);
        for (uint32_t i = 0u; i <= (uint32_t)seq.OperatingPointsCntMinus1; ++i) {
            seq.OperatingPointIdc[i] = (uint16_t)Av1BrReadBits(&br, 12u);
            uint32_t level_idx = Av1BrReadBits(&br, 5u);
            if (level_idx > 7u)
                (void)Av1BrReadBit(&br); /* seq_tier[i] */
            if (seq.DecoderModelInfoPresent) {
                seq.DecoderModelPresentForOp[i] = Av1BrReadBit(&br) != 0u;
                if (seq.DecoderModelPresentForOp[i]) {
                    uint32_t n = (uint32_t)seq.BufferDelayLengthMinus1 + 1u;
                    Av1BrSkipBits(&br, n); /* decoder_buffer_delay */
                    Av1BrSkipBits(&br, n); /* encoder_buffer_delay */
                    (void)Av1BrReadBit(&br); /* low_delay_mode_flag */
                }
            }
            if (initial_display_delay_present) {
                if (Av1BrReadBit(&br))
                    (void)Av1BrReadBits(&br, 4u); /* initial_display_delay_minus_1 */
            }
        }
    }

    seq.FrameWidthBitsMinus1 = (uint8_t)Av1BrReadBits(&br, 4u);
    seq.FrameHeightBitsMinus1 = (uint8_t)Av1BrReadBits(&br, 4u);
    seq.MaxFrameWidth = Av1BrReadBits(&br, (uint32_t)seq.FrameWidthBitsMinus1 + 1u) + 1u;
    seq.MaxFrameHeight = Av1BrReadBits(&br, (uint32_t)seq.FrameHeightBitsMinus1 + 1u) + 1u;

    if (!seq.ReducedStillPictureHeader) {
        seq.FrameIdNumbersPresent = Av1BrReadBit(&br) != 0u;
        if (seq.FrameIdNumbersPresent) {
            seq.DeltaFrameIdLengthMinus2 = (uint8_t)Av1BrReadBits(&br, 4u);
            seq.AdditionalFrameIdLengthMinus1 = (uint8_t)Av1BrReadBits(&br, 3u);
        }
    }

    seq.Use128x128Superblock = Av1BrReadBit(&br) != 0u;
    seq.EnableFilterIntra = Av1BrReadBit(&br) != 0u;
    seq.EnableIntraEdgeFilter = Av1BrReadBit(&br) != 0u;

    if (seq.ReducedStillPictureHeader) {
        seq.SeqForceScreenContentTools = AV1_SELECT_SCREEN_CONTENT_TOOLS;
        seq.SeqForceIntegerMv = AV1_SELECT_INTEGER_MV;
        seq.OrderHintBits = 0u;
    } else {
        seq.EnableInterintraCompound = Av1BrReadBit(&br) != 0u;
        seq.EnableMaskedCompound = Av1BrReadBit(&br) != 0u;
        seq.EnableWarpedMotion = Av1BrReadBit(&br) != 0u;
        seq.EnableDualFilter = Av1BrReadBit(&br) != 0u;
        seq.EnableOrderHint = Av1BrReadBit(&br) != 0u;
        if (seq.EnableOrderHint) {
            seq.EnableJntComp = Av1BrReadBit(&br) != 0u;
            seq.EnableRefFrameMvs = Av1BrReadBit(&br) != 0u;
        }
        bool choose_sct = Av1BrReadBit(&br) != 0u;
        seq.SeqForceScreenContentTools = choose_sct
            ? AV1_SELECT_SCREEN_CONTENT_TOOLS
            : (uint8_t)Av1BrReadBit(&br);
        if (seq.SeqForceScreenContentTools > 0u) {
            bool choose_imv = Av1BrReadBit(&br) != 0u;
            seq.SeqForceIntegerMv = choose_imv
                ? AV1_SELECT_INTEGER_MV
                : (uint8_t)Av1BrReadBit(&br);
        } else {
            seq.SeqForceIntegerMv = AV1_SELECT_INTEGER_MV;
        }
        if (seq.EnableOrderHint)
            seq.OrderHintBits = (uint8_t)(Av1BrReadBits(&br, 3u) + 1u);
        else
            seq.OrderHintBits = 0u;
    }

    seq.EnableSuperres = Av1BrReadBit(&br) != 0u;
    seq.EnableCdef = Av1BrReadBit(&br) != 0u;
    seq.EnableRestoration = Av1BrReadBit(&br) != 0u;

    /* color_config() (Spec 5.5.2) */
    bool high_bd = Av1BrReadBit(&br) != 0u;
    if (seq.SeqProfile == 2u && high_bd) {
        bool twelve_bit = Av1BrReadBit(&br) != 0u;
        seq.BitDepth = twelve_bit ? 12u : 10u;
    } else if (seq.SeqProfile <= 2u) {
        seq.BitDepth = high_bd ? 10u : 8u;
    } else {
        seq.BitDepth = 8u;
    }

    if (seq.SeqProfile == 1u)
        seq.MonoChrome = false;
    else
        seq.MonoChrome = Av1BrReadBit(&br) != 0u;

    bool color_desc = Av1BrReadBit(&br) != 0u;
    uint8_t cp = 2u, tc = 2u, mc = 2u;
    if (color_desc) {
        cp = (uint8_t)Av1BrReadBits(&br, 8u);
        tc = (uint8_t)Av1BrReadBits(&br, 8u);
        mc = (uint8_t)Av1BrReadBits(&br, 8u);
    }

    bool color_range = false;
    if (seq.MonoChrome) {
        color_range = Av1BrReadBit(&br) != 0u;
        seq.SubsamplingX = true;
        seq.SubsamplingY = true;
        seq.SeparateUvDeltaQ = false;
    } else if (cp == 1u && tc == 13u && mc == 0u) {
        color_range = true;
        seq.SubsamplingX = false;
        seq.SubsamplingY = false;
        seq.SeparateUvDeltaQ = Av1BrReadBit(&br) != 0u;
    } else {
        color_range = Av1BrReadBit(&br) != 0u;
        if (seq.SeqProfile == 0u) {
            seq.SubsamplingX = true;
            seq.SubsamplingY = true;
        } else if (seq.SeqProfile == 1u) {
            seq.SubsamplingX = false;
            seq.SubsamplingY = false;
        } else if (seq.BitDepth == 12u) {
            seq.SubsamplingX = Av1BrReadBit(&br) != 0u;
            seq.SubsamplingY = seq.SubsamplingX ? (Av1BrReadBit(&br) != 0u) : false;
        } else {
            seq.SubsamplingX = true;
            seq.SubsamplingY = false;
        }
        if (seq.SubsamplingX && seq.SubsamplingY)
            (void)Av1BrReadBits(&br, 2u); /* chroma_sample_position */
        seq.SeparateUvDeltaQ = Av1BrReadBit(&br) != 0u;
    }

    seq.FilmGrainParamsPresent = Av1BrReadBit(&br) != 0u;
    if (br.Error)
        return AVD_AV1_PARSE_ERROR;

    seq.MatrixCoeffs = mc;
    if (color_desc || color_range) {
        seq.Vui.HasColor = true;
        seq.Vui.VideoFullRange = color_range;
        seq.Vui.ColourPrimaries = cp;
        seq.Vui.TransferCharacteristics = tc;
        seq.Vui.MatrixCoeffs = mc;
    }

    /* Hardware capability check: Main profile 4:2:0 8-bit or 10-bit only. */
    if (seq.SeqProfile != 0u || seq.MonoChrome || !seq.SubsamplingX || !seq.SubsamplingY ||
        (seq.BitDepth != 8u && seq.BitDepth != 10u))
        return AVD_AV1_PARSE_UNSUPPORTED;

    *out = seq;
    return AVD_AV1_PARSE_FRAME;
}

/* =========================================================================
 * OBU_METADATA (Spec 5.8 - HDR10 CLL & MDCV)
 * ========================================================================= */

static void Av1ParseMetadata(AVD_AV1_CTX *ctx, const uint8_t *payload, size_t size)
{
    if (!ctx || !payload || size == 0u)
        return;
    size_t pos = 0u;
    uint32_t mtype = 0u;
    if (!AvdAv1ReadLeb128(payload, size, &pos, &mtype))
        return;

    size_t rem = size - pos;
    const uint8_t *p = payload + pos;
    if (mtype == AVD_AV1_META_HDR_CLL && rem >= 4u) {
        ctx->HdrMeta.MaxCll = (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
        ctx->HdrMeta.MaxFall = (uint16_t)(((uint16_t)p[2] << 8) | p[3]);
        ctx->HdrMeta.HasCll = true;
    } else if (mtype == AVD_AV1_META_HDR_MDCV && rem >= 24u) {
        for (uint32_t i = 0u; i < 3u; ++i) {
            ctx->HdrMeta.PrimaryX[i] = (uint16_t)(((uint16_t)p[i * 4u + 0u] << 8) | p[i * 4u + 1u]);
            ctx->HdrMeta.PrimaryY[i] = (uint16_t)(((uint16_t)p[i * 4u + 2u] << 8) | p[i * 4u + 3u]);
        }
        ctx->HdrMeta.WhiteX = (uint16_t)(((uint16_t)p[12] << 8) | p[13]);
        ctx->HdrMeta.WhiteY = (uint16_t)(((uint16_t)p[14] << 8) | p[15]);
        ctx->HdrMeta.LuminanceMax = ((uint32_t)p[16] << 24) | ((uint32_t)p[17] << 16) |
                                    ((uint32_t)p[18] << 8) | (uint32_t)p[19];
        ctx->HdrMeta.LuminanceMin = ((uint32_t)p[20] << 24) | ((uint32_t)p[21] << 16) |
                                    ((uint32_t)p[22] << 8) | (uint32_t)p[23];
        ctx->HdrMeta.HasMdcv = true;
    }
}

/* =========================================================================
 * av1C / Raw Sequence Header Extradata Parser
 * ========================================================================= */

AVD_AV1_PARSE_RESULT AvdAv1ParseExtradata(AVD_AV1_CTX *ctx, const uint8_t *data, size_t size,
                                          AVD_AV1_AV1C_INFO *out)
{
    if (!ctx || !data || size == 0u || !out)
        return AVD_AV1_PARSE_ERROR;
    memset(out, 0, sizeof(*out));

    size_t obu_pos = 0u;
    if (size >= 4u && data[0] == 0x81u) {
        uint8_t b1 = data[1];
        uint8_t b2 = data[2];
        out->Profile = (b1 >> 5) & 0x07u;
        out->Level = b1 & 0x1fu;
        out->Tier = (b2 >> 7) & 0x01u;
        bool high_bd = ((b2 >> 6) & 1u) != 0u;
        bool twelve_bit = ((b2 >> 5) & 1u) != 0u;
        out->MonoChrome = ((b2 >> 4) & 1u) != 0u;
        out->SubsamplingX = ((b2 >> 3) & 1u) != 0u;
        out->SubsamplingY = ((b2 >> 2) & 1u) != 0u;
        out->BitDepth = twelve_bit ? 12u : (high_bd ? 10u : 8u);

        if (out->Profile != 0u || twelve_bit || out->MonoChrome ||
            !out->SubsamplingX || !out->SubsamplingY)
            return AVD_AV1_PARSE_UNSUPPORTED;

        obu_pos = 4u;
    } else if ((data[0] & 0x80u) != 0u) {
        return AVD_AV1_PARSE_ERROR;
    }

    while (obu_pos < size) {
        AV1_OBU_SLICE obu;
        if (!Av1ReadNextObu(data, size, &obu_pos, &obu))
            return AVD_AV1_PARSE_ERROR;
        if (obu.Type == AVD_AV1_OBU_TILE_LIST)
            return AVD_AV1_PARSE_UNSUPPORTED;
        if (obu.Type == AVD_AV1_OBU_SEQUENCE_HEADER) {
            AVD_AV1_PARSE_RESULT r = AvdAv1ParseSequenceHeader(obu.Payload, obu.PayloadSize, &out->SeqHdr);
            if (r != AVD_AV1_PARSE_FRAME)
                return r;
            out->HasSeqHdr = true;
            out->Profile = out->SeqHdr.SeqProfile;
            out->BitDepth = out->SeqHdr.BitDepth;
            out->MonoChrome = out->SeqHdr.MonoChrome;
            out->SubsamplingX = out->SeqHdr.SubsamplingX;
            out->SubsamplingY = out->SeqHdr.SubsamplingY;
            ctx->SeqHdr = out->SeqHdr;
            ctx->HasSeqHdr = true;
        } else if (obu.Type == AVD_AV1_OBU_METADATA) {
            Av1ParseMetadata(ctx, obu.Payload, obu.PayloadSize);
        }
    }

    if (size >= 4u && data[0] == 0x81u)
        return AVD_AV1_PARSE_FRAME;
    return out->HasSeqHdr ? AVD_AV1_PARSE_FRAME : AVD_AV1_PARSE_ERROR;
}

/* =========================================================================
 * Spec 7.8 set_frame_refs()
 * ========================================================================= */

void AvdAv1SetFrameRefs(uint8_t order_hint_bits, uint8_t order_hint,
                        uint8_t last_frame_idx, uint8_t gold_frame_idx,
                        const uint8_t ref_order_hint[AVD_AV1_NUM_REF_SLOTS],
                        uint8_t out_ref_frame_idx[AVD_AV1_REFS])
{
    int32_t refs[AVD_AV1_REFS];
    bool used[AVD_AV1_NUM_REF_SLOTS];
    int32_t shifted[AVD_AV1_NUM_REF_SLOTS];

    for (uint32_t i = 0u; i < AVD_AV1_REFS; ++i)
        refs[i] = -1;
    for (uint32_t i = 0u; i < AVD_AV1_NUM_REF_SLOTS; ++i)
        used[i] = false;

    uint8_t last_i = last_frame_idx & 7u;
    uint8_t gold_i = gold_frame_idx & 7u;
    refs[0] = (int32_t)last_i; /* LAST_FRAME */
    refs[3] = (int32_t)gold_i; /* GOLDEN_FRAME */
    used[last_i] = true;
    used[gold_i] = true;

    int32_t cur_hint = (order_hint_bits > 0u && order_hint_bits <= 8u)
        ? (1 << (order_hint_bits - 1u)) : 0;
    for (uint32_t i = 0u; i < AVD_AV1_NUM_REF_SLOTS; ++i) {
        shifted[i] = cur_hint + AvdAv1RelativeDist(order_hint_bits,
                                                   (int32_t)ref_order_hint[i],
                                                   (int32_t)order_hint);
    }

    /* 1. ALTREF_FRAME (index 6): find_latest_backward() */
    {
        int32_t best = -1, best_hint = 0;
        for (int32_t i = 0; i < (int32_t)AVD_AV1_NUM_REF_SLOTS; ++i) {
            if (!used[i] && shifted[i] >= cur_hint && (best < 0 || shifted[i] >= best_hint)) {
                best = i;
                best_hint = shifted[i];
            }
        }
        if (best >= 0) {
            refs[6] = best;
            used[best] = true;
        }
    }

    /* 2. BWDREF_FRAME (index 4) & ALTREF2_FRAME (index 5): find_earliest_backward() */
    static const uint32_t kBwdSlots[2] = { 4u, 5u };
    for (uint32_t k = 0u; k < 2u; ++k) {
        int32_t best = -1, best_hint = 0;
        for (int32_t i = 0; i < (int32_t)AVD_AV1_NUM_REF_SLOTS; ++i) {
            if (!used[i] && shifted[i] >= cur_hint && (best < 0 || shifted[i] < best_hint)) {
                best = i;
                best_hint = shifted[i];
            }
        }
        if (best >= 0) {
            refs[kBwdSlots[k]] = best;
            used[best] = true;
        }
    }

    /* 3. Remaining slots in Ref_Frame_List = [LAST2, LAST3, BWDREF, ALTREF2, ALTREF]:
     * find_latest_forward() */
    static const uint32_t kRefList[5] = { 1u, 2u, 4u, 5u, 6u };
    for (uint32_t k = 0u; k < 5u; ++k) {
        uint32_t rf = kRefList[k];
        if (refs[rf] < 0) {
            int32_t best = -1, best_hint = 0;
            for (int32_t i = 0; i < (int32_t)AVD_AV1_NUM_REF_SLOTS; ++i) {
                if (!used[i] && shifted[i] < cur_hint && (best < 0 || shifted[i] >= best_hint)) {
                    best = i;
                    best_hint = shifted[i];
                }
            }
            if (best >= 0) {
                refs[rf] = best;
                used[best] = true;
            }
        }
    }

    /* 4. Final fallback: earliest shifted order hint across all 8 slots. */
    int32_t earliest = 0;
    for (int32_t i = 1; i < (int32_t)AVD_AV1_NUM_REF_SLOTS; ++i) {
        if (shifted[i] < shifted[earliest])
            earliest = i;
    }
    for (uint32_t i = 0u; i < AVD_AV1_REFS; ++i)
        out_ref_frame_idx[i] = (uint8_t)((refs[i] >= 0) ? refs[i] : earliest);
}

/* =========================================================================
 * Global Motion Sub-Exp Decoding (Spec 5.9.24 - 5.9.29)
 * ========================================================================= */

static uint32_t Av1DecodeSubexp(AV1_BR *br, uint32_t num_syms)
{
    uint32_t i = 0u;
    uint32_t mk = 0u;
    const uint32_t k = 3u;

    while (!br->Error) {
        uint32_t b2 = i ? (k + i - 1u) : k;
        if (b2 >= 30u) {
            br->Error = true;
            return 0u;
        }
        uint32_t a = 1u << b2;
        if (num_syms <= mk + 3u * a)
            return Av1BrReadNs(br, num_syms - mk) + mk;
        if (Av1BrReadBit(br)) {
            i++;
            mk += a;
        } else {
            return Av1BrReadBits(br, b2) + mk;
        }
    }
    return 0u;
}

static uint32_t Av1InverseRecenter(uint32_t r, uint32_t v)
{
    if (v > 2u * r)
        return v;
    if (v & 1u)
        return r - ((v + 1u) >> 1);
    return r + (v >> 1);
}

static uint32_t Av1DecodeUnsignedSubexpWithRef(AV1_BR *br, uint32_t mx, uint32_t r)
{
    uint32_t v = Av1DecodeSubexp(br, mx);
    if ((r << 1) <= mx)
        return Av1InverseRecenter(r, v);
    return mx - 1u - Av1InverseRecenter(mx - 1u - r, v);
}

static int32_t Av1DecodeSignedSubexpWithRef(AV1_BR *br, int32_t low, int32_t high, int32_t r)
{
    if (high <= low) {
        br->Error = true;
        return low;
    }
    int32_t cr = Av1ClampI32(r, low, high - 1);
    uint32_t mx = (uint32_t)(high - low);
    uint32_t x = Av1DecodeUnsignedSubexpWithRef(br, mx, (uint32_t)(cr - low));
    return (int32_t)x + low;
}

static int32_t Av1ReadGlobalParam(AV1_BR *br, uint32_t type, uint32_t idx,
                                  int32_t prev_param, bool high_prec_mv)
{
    int32_t abs_bits = 12;
    int32_t prec_bits = 15;
    if (idx < 2u) {
        if (type == AVD_AV1_GM_TRANSLATION) {
            abs_bits = 9 - (high_prec_mv ? 0 : 1);
            prec_bits = 3 - (high_prec_mv ? 0 : 1);
        } else {
            abs_bits = 12;
            prec_bits = 6;
        }
    }
    uint32_t prec_diff = (uint32_t)(16 - prec_bits);
    int32_t round = ((idx % 3u) == 2u) ? (1 << 16) : 0;
    int32_t sub = ((idx % 3u) == 2u) ? (1 << prec_bits) : 0;
    int32_t mx = 1 << abs_bits;
    int32_t r = Av1ParseAsr32(prev_param, prec_diff) - sub;
    int32_t v = Av1DecodeSignedSubexpWithRef(br, -mx, mx + 1, r);
    /* Shift safely in unsigned arithmetic to avoid signed left-shift UB on negative v. */
    int32_t shifted = (int32_t)((uint32_t)v << prec_diff);
    return shifted + round;
}

/* =========================================================================
 * Frame Header & Uncompressed Header Sub-Parsers (Spec 5.9)
 * ========================================================================= */

static void Av1ParseSuperresAndSize(AV1_BR *br, const AVD_AV1_SEQ_HDR *seq,
                                    uint32_t *upscaled_w, uint32_t *coded_w,
                                    bool *use_superres, uint8_t *superres_denom)
{
    bool sr = seq->EnableSuperres ? (Av1BrReadBit(br) != 0u) : false;
    uint32_t denom = 8u;
    if (sr)
        denom = Av1BrReadBits(br, 3u) + 9u;
    *use_superres = sr;
    *superres_denom = (uint8_t)denom;
    *coded_w = (*upscaled_w * 8u + denom / 2u) / denom;
}

static void Av1ParseFrameSize(AV1_BR *br, const AVD_AV1_SEQ_HDR *seq, bool override_flag,
                              uint32_t *upscaled_w, uint32_t *coded_w, uint32_t *coded_h,
                              bool *use_superres, uint8_t *superres_denom)
{
    uint32_t w, h;
    if (override_flag) {
        w = Av1BrReadBits(br, (uint32_t)seq->FrameWidthBitsMinus1 + 1u) + 1u;
        h = Av1BrReadBits(br, (uint32_t)seq->FrameHeightBitsMinus1 + 1u) + 1u;
    } else {
        w = seq->MaxFrameWidth;
        h = seq->MaxFrameHeight;
    }
    *upscaled_w = w;
    *coded_h = h;
    Av1ParseSuperresAndSize(br, seq, upscaled_w, coded_w, use_superres, superres_denom);
}

static void Av1ParseRenderSize(AV1_BR *br, uint32_t upscaled_w, uint32_t coded_h,
                               uint32_t *render_w, uint32_t *render_h)
{
    if (Av1BrReadBit(br)) {
        *render_w = Av1BrReadBits(br, 16u) + 1u;
        *render_h = Av1BrReadBits(br, 16u) + 1u;
    } else {
        *render_w = upscaled_w;
        *render_h = coded_h;
    }
}

static int8_t Av1ReadDeltaQ(AV1_BR *br)
{
    if (Av1BrReadBit(br))
        return (int8_t)Av1BrReadSu(br, 7u);
    return 0;
}

static bool Av1ParseTileInfo(AV1_BR *br, const AVD_AV1_SEQ_HDR *seq,
                             uint32_t coded_w, uint32_t coded_h,
                             AVD_AV1_PIC_PARAMS *pic,
                             uint32_t *out_cols_log2, uint32_t *out_rows_log2,
                             uint32_t *out_tile_size_bytes)
{
    uint32_t mi_cols = 2u * ((coded_w + 7u) >> 3);
    uint32_t mi_rows = 2u * ((coded_h + 7u) >> 3);
    uint32_t sb_shift = seq->Use128x128Superblock ? 5u : 4u;
    uint32_t sb_size = sb_shift + 2u;
    uint32_t sb_cols = seq->Use128x128Superblock ? ((mi_cols + 31u) >> 5) : ((mi_cols + 15u) >> 4);
    uint32_t sb_rows = seq->Use128x128Superblock ? ((mi_rows + 31u) >> 5) : ((mi_rows + 15u) >> 4);
    if (sb_cols == 0u || sb_rows == 0u)
        return false;

    uint32_t max_tile_w_sb = AV1_MAX_TILE_WIDTH >> sb_size;
    uint32_t max_tile_area_sb = AV1_MAX_TILE_AREA >> (2u * sb_size);
    uint32_t min_log2_cols = Av1TileLog2(max_tile_w_sb, sb_cols);
    uint32_t max_log2_cols = Av1TileLog2(1u, sb_cols < AV1_MAX_TILE_COLS ? sb_cols : AV1_MAX_TILE_COLS);
    uint32_t max_log2_rows = Av1TileLog2(1u, sb_rows < AV1_MAX_TILE_ROWS ? sb_rows : AV1_MAX_TILE_ROWS);
    uint32_t min_log2_area = Av1TileLog2(max_tile_area_sb, sb_rows * sb_cols);
    uint32_t min_log2_tiles = (min_log2_cols > min_log2_area) ? min_log2_cols : min_log2_area;

    uint32_t tile_cols = 0u, tile_rows = 0u;
    uint32_t cols_log2 = 0u, rows_log2 = 0u;

    bool uniform = Av1BrReadBit(br) != 0u;
    if (uniform) {
        cols_log2 = min_log2_cols;
        while (cols_log2 < max_log2_cols && Av1BrReadBit(br))
            cols_log2++;
        uint32_t tile_w_sb = (sb_cols + (1u << cols_log2) - 1u) >> cols_log2;
        if (tile_w_sb == 0u)
            return false;
        for (uint32_t start = 0u; start < sb_cols; start += tile_w_sb) {
            if (tile_cols >= AVD_AV1_MAX_TILE_DIM)
                return false;
            uint32_t rem = sb_cols - start;
            pic->TileWidths[tile_cols++] = (uint16_t)(tile_w_sb < rem ? tile_w_sb : rem);
        }

        uint32_t min_log2_rows = (min_log2_tiles > cols_log2) ? (min_log2_tiles - cols_log2) : 0u;
        rows_log2 = min_log2_rows;
        while (rows_log2 < max_log2_rows && Av1BrReadBit(br))
            rows_log2++;
        uint32_t tile_h_sb = (sb_rows + (1u << rows_log2) - 1u) >> rows_log2;
        if (tile_h_sb == 0u)
            return false;
        for (uint32_t start = 0u; start < sb_rows; start += tile_h_sb) {
            if (tile_rows >= AVD_AV1_MAX_TILE_DIM)
                return false;
            uint32_t rem = sb_rows - start;
            pic->TileHeights[tile_rows++] = (uint16_t)(tile_h_sb < rem ? tile_h_sb : rem);
        }
    } else {
        uint32_t widest = 0u;
        for (uint32_t start = 0u; start < sb_cols; ) {
            if (tile_cols >= AVD_AV1_MAX_TILE_DIM || br->Error)
                return false;
            uint32_t rem = sb_cols - start;
            uint32_t max_w = (rem < max_tile_w_sb) ? rem : max_tile_w_sb;
            uint32_t sz = Av1BrReadNs(br, max_w) + 1u;
            if (br->Error || sz > rem)
                return false;
            pic->TileWidths[tile_cols++] = (uint16_t)sz;
            if (sz > widest)
                widest = sz;
            start += sz;
        }
        cols_log2 = Av1TileLog2(1u, tile_cols);

        uint32_t area_sb = (min_log2_tiles > 0u)
            ? ((sb_rows * sb_cols) >> (min_log2_tiles + 1u))
            : (sb_rows * sb_cols);
        uint32_t max_tile_h_sb = (widest > 0u && area_sb / widest > 1u) ? (area_sb / widest) : 1u;
        for (uint32_t start = 0u; start < sb_rows; ) {
            if (tile_rows >= AVD_AV1_MAX_TILE_DIM || br->Error)
                return false;
            uint32_t rem = sb_rows - start;
            uint32_t max_h = (rem < max_tile_h_sb) ? rem : max_tile_h_sb;
            uint32_t sz = Av1BrReadNs(br, max_h) + 1u;
            if (br->Error || sz > rem)
                return false;
            pic->TileHeights[tile_rows++] = (uint16_t)sz;
            start += sz;
        }
        rows_log2 = Av1TileLog2(1u, tile_rows);
    }

    if (br->Error || tile_cols == 0u || tile_rows == 0u ||
        tile_cols * tile_rows > AVD_AV1_MAX_TILES)
        return false;

    pic->TileCols = (uint8_t)tile_cols;
    pic->TileRows = (uint8_t)tile_rows;

    if (cols_log2 > 0u || rows_log2 > 0u) {
        pic->ContextUpdateId = (uint16_t)Av1BrReadBits(br, cols_log2 + rows_log2);
        *out_tile_size_bytes = Av1BrReadBits(br, 2u) + 1u;
    } else {
        pic->ContextUpdateId = 0u;
        *out_tile_size_bytes = 0u;
    }

    *out_cols_log2 = cols_log2;
    *out_rows_log2 = rows_log2;
    return !br->Error && pic->ContextUpdateId < tile_cols * tile_rows;
}

static bool Av1CheckSkipModeAllowed(bool is_intra, bool ref_select, uint8_t oh_bits,
                                    uint8_t cur_oh, const uint8_t ref_oh[AVD_AV1_REFS])
{
    if (is_intra || !ref_select || oh_bits == 0u)
        return false;
    int32_t fwd_idx = -1, bwd_idx = -1, fwd2_idx = -1;
    for (int32_t i = 0; i < (int32_t)AVD_AV1_REFS; ++i) {
        int32_t d = AvdAv1RelativeDist(oh_bits, (int32_t)ref_oh[i], (int32_t)cur_oh);
        if (d < 0) {
            if (fwd_idx < 0 || AvdAv1RelativeDist(oh_bits, (int32_t)ref_oh[i], (int32_t)ref_oh[fwd_idx]) > 0)
                fwd_idx = i;
        } else if (d > 0) {
            if (bwd_idx < 0 || AvdAv1RelativeDist(oh_bits, (int32_t)ref_oh[i], (int32_t)ref_oh[bwd_idx]) < 0)
                bwd_idx = i;
        }
    }
    if (fwd_idx < 0)
        return false;
    if (bwd_idx >= 0)
        return true;
    for (int32_t i = 0; i < (int32_t)AVD_AV1_REFS; ++i) {
        if (AvdAv1RelativeDist(oh_bits, (int32_t)ref_oh[i], (int32_t)ref_oh[fwd_idx]) < 0 &&
            (fwd2_idx < 0 || AvdAv1RelativeDist(oh_bits, (int32_t)ref_oh[i], (int32_t)ref_oh[fwd2_idx]) > 0))
            fwd2_idx = i;
    }
    return fwd2_idx >= 0;
}

static bool Av1ParseFilmGrain(AV1_BR *br, const AVD_AV1_CTX *ctx,
                              const AVD_AV1_SEQ_HDR *seq, AVD_AV1_PIC_PARAMS *pic)
{
    AVD_AV1_FILM_GRAIN *fg = &pic->FilmGrain;
    memset(fg, 0, sizeof(*fg));
    fg->MatrixCoeffIsIdentity = (seq->MatrixCoeffs == 0u);

    if (!seq->FilmGrainParamsPresent || (!pic->ShowFrame && !pic->ShowableFrame))
        return true;

    fg->ApplyGrain = Av1BrReadBit(br) != 0u;
    if (!fg->ApplyGrain)
        return !br->Error;

    uint16_t seed = (uint16_t)Av1BrReadBits(br, 16u);
    bool update_grain = (pic->FrameType == AVD_AV1_INTER_FRAME)
        ? (Av1BrReadBit(br) != 0u) : true;
    if (!update_grain) {
        uint32_t ref_idx = Av1BrReadBits(br, 3u);
        if (br->Error)
            return false;
        int32_t slot = ctx->RefMap[ref_idx & 7u];
        if (slot < 0 || slot >= (int32_t)AVD_AV1_MAX_DPB_SLOTS || !ctx->Dpb[slot].Pic.Valid)
            return false;
        *fg = ctx->Dpb[slot].Pic.SavedFilmGrain;
        fg->ApplyGrain = true;
        fg->GrainSeed = seed;
        fg->MatrixCoeffIsIdentity = (seq->MatrixCoeffs == 0u);
        return true;
    }

    fg->GrainSeed = seed;
    fg->NumYPoints = (uint8_t)Av1BrReadBits(br, 4u);
    if (fg->NumYPoints > 14u)
        return false;
    for (uint32_t i = 0u; i < fg->NumYPoints; ++i) {
        fg->ScalingPointsY[i][0] = (uint8_t)Av1BrReadBits(br, 8u);
        fg->ScalingPointsY[i][1] = (uint8_t)Av1BrReadBits(br, 8u);
        if (i > 0u && fg->ScalingPointsY[i][0] <= fg->ScalingPointsY[i - 1u][0])
            return false;
    }

    fg->ChromaScalingFromLuma = seq->MonoChrome ? false : (Av1BrReadBit(br) != 0u);
    if (seq->MonoChrome || fg->ChromaScalingFromLuma ||
        (seq->SubsamplingX && seq->SubsamplingY && fg->NumYPoints == 0u)) {
        fg->NumCbPoints = 0u;
        fg->NumCrPoints = 0u;
    } else {
        fg->NumCbPoints = (uint8_t)Av1BrReadBits(br, 4u);
        if (fg->NumCbPoints > 10u)
            return false;
        for (uint32_t i = 0u; i < fg->NumCbPoints; ++i) {
            fg->ScalingPointsCb[i][0] = (uint8_t)Av1BrReadBits(br, 8u);
            fg->ScalingPointsCb[i][1] = (uint8_t)Av1BrReadBits(br, 8u);
            if (i > 0u && fg->ScalingPointsCb[i][0] <= fg->ScalingPointsCb[i - 1u][0])
                return false;
        }
        fg->NumCrPoints = (uint8_t)Av1BrReadBits(br, 4u);
        if (fg->NumCrPoints > 10u)
            return false;
        for (uint32_t i = 0u; i < fg->NumCrPoints; ++i) {
            fg->ScalingPointsCr[i][0] = (uint8_t)Av1BrReadBits(br, 8u);
            fg->ScalingPointsCr[i][1] = (uint8_t)Av1BrReadBits(br, 8u);
            if (i > 0u && fg->ScalingPointsCr[i][0] <= fg->ScalingPointsCr[i - 1u][0])
                return false;
        }
    }

    fg->ScalingShiftMinus8 = (uint8_t)Av1BrReadBits(br, 2u);
    fg->ArCoeffLag = (uint8_t)Av1BrReadBits(br, 2u);
    uint32_t num_pos_luma = 2u * (uint32_t)fg->ArCoeffLag * ((uint32_t)fg->ArCoeffLag + 1u);
    uint32_t num_pos_chroma = num_pos_luma;
    if (fg->NumYPoints > 0u) {
        num_pos_chroma = num_pos_luma + 1u;
        for (uint32_t i = 0u; i < num_pos_luma; ++i)
            fg->ArCoeffsY[i] = (uint8_t)Av1BrReadBits(br, 8u);
    }
    if (fg->ChromaScalingFromLuma || fg->NumCbPoints > 0u) {
        for (uint32_t i = 0u; i < num_pos_chroma; ++i)
            fg->ArCoeffsCb[i] = (uint8_t)Av1BrReadBits(br, 8u);
    }
    if (fg->ChromaScalingFromLuma || fg->NumCrPoints > 0u) {
        for (uint32_t i = 0u; i < num_pos_chroma; ++i)
            fg->ArCoeffsCr[i] = (uint8_t)Av1BrReadBits(br, 8u);
    }

    fg->ArCoeffShiftMinus6 = (uint8_t)Av1BrReadBits(br, 2u);
    fg->GrainScaleShift = (uint8_t)Av1BrReadBits(br, 2u);
    if (fg->NumCbPoints > 0u) {
        fg->CbMult = (uint8_t)Av1BrReadBits(br, 8u);
        fg->CbLumaMult = (uint8_t)Av1BrReadBits(br, 8u);
        fg->CbOffset = (uint16_t)Av1BrReadBits(br, 9u);
    }
    if (fg->NumCrPoints > 0u) {
        fg->CrMult = (uint8_t)Av1BrReadBits(br, 8u);
        fg->CrLumaMult = (uint8_t)Av1BrReadBits(br, 8u);
        fg->CrOffset = (uint16_t)Av1BrReadBits(br, 9u);
    }
    fg->OverlapFlag = Av1BrReadBit(br) != 0u;
    fg->ClipToRestrictedRange = Av1BrReadBit(br) != 0u;
    return !br->Error;
}

static AVD_AV1_PARSE_RESULT Av1ParseUncompressedHeader(
    const AVD_AV1_CTX *ctx, AV1_BR *br,
    uint8_t temporal_id, uint8_t spatial_id,
    AVD_AV1_PIC_PARAMS *pic,
    uint32_t *out_cols_log2, uint32_t *out_rows_log2,
    uint32_t *out_tile_size_bytes)
{
    if (!ctx->HasSeqHdr)
        return AVD_AV1_PARSE_ERROR;
    const AVD_AV1_SEQ_HDR *seq = &ctx->SeqHdr;

    memset(pic, 0, sizeof(*pic));
    pic->SeqProfile = seq->SeqProfile;
    pic->BitDepth = seq->BitDepth;
    pic->SubsamplingX = seq->SubsamplingX;
    pic->SubsamplingY = seq->SubsamplingY;
    pic->MonoChrome = seq->MonoChrome;
    pic->OrderHintBits = seq->OrderHintBits;
    pic->Use128x128Superblock = seq->Use128x128Superblock;
    pic->IntraEdgeFilter = seq->EnableIntraEdgeFilter;
    pic->InterintraCompound = seq->EnableInterintraCompound;
    pic->MaskedCompound = seq->EnableMaskedCompound;
    pic->DualFilter = seq->EnableDualFilter;
    pic->JntComp = seq->EnableJntComp;
    pic->Cdef = seq->EnableCdef;
    pic->Restoration = seq->EnableRestoration;
    pic->FilmGrainPresent = seq->FilmGrainParamsPresent;
    pic->FilterIntra = seq->EnableFilterIntra;
    pic->EnableRefFrameMvs = seq->EnableRefFrameMvs;
    pic->SuperresDenom = 8u;
    pic->QmY = pic->QmU = pic->QmV = 0xffu;

    for (uint32_t i = 0u; i < AVD_AV1_NUM_REF_SLOTS; ++i) {
        int32_t slot = ctx->RefMap[i];
        pic->RefSlotMap[i] = (slot >= 0 && slot < (int32_t)AVD_AV1_MAX_DPB_SLOTS &&
                              ctx->Dpb[slot].Pic.Valid)
            ? (uint8_t)slot : AVD_AV1_NO_SURFACE;
    }

    /* Initialize identity global motion for all 7 refs. */
    for (uint32_t i = 0u; i < AVD_AV1_REFS; ++i) {
        pic->FrameRefs[i].WmType = AVD_AV1_GM_IDENTITY;
        pic->FrameRefs[i].WmMat[2] = 1 << 16;
        pic->FrameRefs[i].WmMat[5] = 1 << 16;
    }

    uint32_t id_len = 0u;
    if (seq->FrameIdNumbersPresent) {
        id_len = (uint32_t)seq->AdditionalFrameIdLengthMinus1 +
                 (uint32_t)seq->DeltaFrameIdLengthMinus2 + 3u;
        if (id_len > 25u)
            return AVD_AV1_PARSE_ERROR;
    }

    bool frame_is_intra = false;
    bool error_resilient = false;

    if (seq->ReducedStillPictureHeader) {
        pic->ShowExistingFrame = false;
        pic->FrameType = AVD_AV1_KEY_FRAME;
        frame_is_intra = true;
        pic->ShowFrame = true;
        pic->ShowableFrame = false;
        error_resilient = false;
    } else {
        pic->ShowExistingFrame = Av1BrReadBit(br) != 0u;
        if (pic->ShowExistingFrame) {
            pic->FrameToShowMapIdx = (uint8_t)Av1BrReadBits(br, 3u);
            if (seq->DecoderModelInfoPresent && !seq->EqualPictureInterval)
                Av1BrSkipBits(br, (uint32_t)seq->FramePresentationTimeLengthMinus1 + 1u);
            pic->RefreshFrameFlags = 0u;
            if (seq->FrameIdNumbersPresent)
                (void)Av1BrReadBits(br, id_len); /* display_frame_id */
            if (br->Error)
                return AVD_AV1_PARSE_ERROR;

            int32_t slot = ctx->RefMap[pic->FrameToShowMapIdx & 7u];
            if (slot >= 0 && slot < (int32_t)AVD_AV1_MAX_DPB_SLOTS && ctx->Dpb[slot].Pic.Valid) {
                const AVD_AV1_PICTURE *rp = &ctx->Dpb[slot].Pic;
                pic->FrameType = rp->FrameType;
                pic->Width = rp->UpscaledW;
                pic->Height = rp->CodedH;
                pic->RenderWidth = rp->RenderW;
                pic->RenderHeight = rp->RenderH;
                pic->BitDepth = rp->BitDepth;
                if (rp->FrameType == AVD_AV1_KEY_FRAME)
                    pic->RefreshFrameFlags = 0xffu;
                if (seq->FilmGrainParamsPresent)
                    pic->FilmGrain = rp->SavedFilmGrain;
            }
            return AVD_AV1_PARSE_FRAME;
        }

        pic->FrameType = (uint8_t)Av1BrReadBits(br, 2u);
        frame_is_intra = (pic->FrameType == AVD_AV1_KEY_FRAME ||
                          pic->FrameType == AVD_AV1_INTRA_ONLY_FRAME);
        pic->ShowFrame = Av1BrReadBit(br) != 0u;
        if (pic->ShowFrame && seq->DecoderModelInfoPresent && !seq->EqualPictureInterval)
            Av1BrSkipBits(br, (uint32_t)seq->FramePresentationTimeLengthMinus1 + 1u);
        if (pic->ShowFrame)
            pic->ShowableFrame = (pic->FrameType != AVD_AV1_KEY_FRAME);
        else
            pic->ShowableFrame = Av1BrReadBit(br) != 0u;

        if (pic->FrameType == AVD_AV1_SWITCH_FRAME ||
            (pic->FrameType == AVD_AV1_KEY_FRAME && pic->ShowFrame))
            error_resilient = true;
        else
            error_resilient = Av1BrReadBit(br) != 0u;
    }

    bool reset_key_show = (pic->FrameType == AVD_AV1_KEY_FRAME && pic->ShowFrame);
    if (reset_key_show)
        pic->InvalidatedRefMask = 0xffu;

    pic->DisableCdfUpdate = Av1BrReadBit(br) != 0u;

    if (seq->SeqForceScreenContentTools == AV1_SELECT_SCREEN_CONTENT_TOOLS)
        pic->ScreenContentTools = Av1BrReadBit(br) != 0u;
    else
        pic->ScreenContentTools = seq->SeqForceScreenContentTools != 0u;

    if (pic->ScreenContentTools) {
        if (seq->SeqForceIntegerMv == AV1_SELECT_INTEGER_MV)
            pic->IntegerMv = Av1BrReadBit(br) != 0u;
        else
            pic->IntegerMv = seq->SeqForceIntegerMv != 0u;
    } else {
        pic->IntegerMv = false;
    }
    if (frame_is_intra)
        pic->IntegerMv = true;

    if (seq->FrameIdNumbersPresent) {
        pic->CurrentFrameId = Av1BrReadBits(br, id_len);
        if (!reset_key_show) {
            uint32_t diff_len = (uint32_t)seq->DeltaFrameIdLengthMinus2 + 2u;
            for (uint32_t i = 0u; i < AVD_AV1_NUM_REF_SLOTS; ++i) {
                int32_t slot = ctx->RefMap[i];
                if (slot < 0 || !ctx->Dpb[slot].Pic.Valid)
                    continue;
                uint32_t ref_id = ctx->Dpb[slot].Pic.FrameId;
                if (pic->CurrentFrameId > (1u << diff_len)) {
                    if (ref_id > pic->CurrentFrameId || ref_id < (pic->CurrentFrameId - (1u << diff_len)))
                        pic->InvalidatedRefMask |= (uint8_t)(1u << i);
                } else {
                    if (ref_id > pic->CurrentFrameId &&
                        ref_id < ((1u << id_len) + pic->CurrentFrameId - (1u << diff_len)))
                        pic->InvalidatedRefMask |= (uint8_t)(1u << i);
                }
            }
        }
    }

    bool frame_size_override = false;
    if (pic->FrameType == AVD_AV1_SWITCH_FRAME)
        frame_size_override = true;
    else if (seq->ReducedStillPictureHeader)
        frame_size_override = false;
    else
        frame_size_override = Av1BrReadBit(br) != 0u;

    pic->OrderHint = (uint8_t)Av1BrReadBits(br, seq->OrderHintBits);

    if (frame_is_intra || error_resilient)
        pic->PrimaryRefFrame = AVD_AV1_PRIMARY_NONE;
    else
        pic->PrimaryRefFrame = (uint8_t)Av1BrReadBits(br, 3u);

    if (seq->DecoderModelInfoPresent) {
        bool buf_rem_present = Av1BrReadBit(br) != 0u;
        if (buf_rem_present) {
            uint32_t n = (uint32_t)seq->BufferRemovalTimeLengthMinus1 + 1u;
            for (uint32_t op = 0u; op <= (uint32_t)seq->OperatingPointsCntMinus1; ++op) {
                if (seq->DecoderModelPresentForOp[op]) {
                    uint16_t idc = seq->OperatingPointIdc[op];
                    bool in_t = ((idc >> temporal_id) & 1u) != 0u;
                    bool in_s = ((idc >> (spatial_id + 8u)) & 1u) != 0u;
                    if (idc == 0u || (in_t && in_s))
                        Av1BrSkipBits(br, n);
                }
            }
        }
    }

    pic->HighPrecisionMv = false;
    pic->UseRefFrameMvs = false;
    pic->Intrabc = false;

    if (pic->FrameType == AVD_AV1_SWITCH_FRAME || reset_key_show)
        pic->RefreshFrameFlags = 0xffu;
    else
        pic->RefreshFrameFlags = (uint8_t)Av1BrReadBits(br, 8u);

    uint8_t ref_order_hint[AVD_AV1_NUM_REF_SLOTS];
    for (uint32_t i = 0u; i < AVD_AV1_NUM_REF_SLOTS; ++i) {
        int32_t slot = ctx->RefMap[i];
        ref_order_hint[i] = (!reset_key_show && slot >= 0 && ctx->Dpb[slot].Pic.Valid)
            ? ctx->Dpb[slot].Pic.OrderHint : 0u;
    }

    if (!frame_is_intra || pic->RefreshFrameFlags != 0xffu) {
        if (error_resilient && seq->EnableOrderHint) {
            for (uint32_t i = 0u; i < AVD_AV1_NUM_REF_SLOTS; ++i) {
                uint8_t oh = (uint8_t)Av1BrReadBits(br, seq->OrderHintBits);
                if (oh != ref_order_hint[i])
                    pic->InvalidatedRefMask |= (uint8_t)(1u << i);
                ref_order_hint[i] = oh;
            }
        }
    }

    uint32_t upscaled_w = 0u, coded_w = 0u, coded_h = 0u;
    uint32_t render_w = 0u, render_h = 0u;

    if (frame_is_intra) {
        Av1ParseFrameSize(br, seq, frame_size_override,
                          &upscaled_w, &coded_w, &coded_h,
                          &pic->Superres, &pic->SuperresDenom);
        Av1ParseRenderSize(br, upscaled_w, coded_h, &render_w, &render_h);
        if (pic->ScreenContentTools && upscaled_w == coded_w)
            pic->Intrabc = Av1BrReadBit(br) != 0u;
    } else {
        bool short_sig = false;
        if (seq->EnableOrderHint) {
            short_sig = Av1BrReadBit(br) != 0u;
            if (short_sig) {
                uint8_t last_idx = (uint8_t)Av1BrReadBits(br, 3u);
                uint8_t gold_idx = (uint8_t)Av1BrReadBits(br, 3u);
                uint8_t derived[AVD_AV1_REFS];
                AvdAv1SetFrameRefs(seq->OrderHintBits, pic->OrderHint,
                                   last_idx, gold_idx, ref_order_hint, derived);
                for (uint32_t i = 0u; i < AVD_AV1_REFS; ++i)
                    pic->FrameRefs[i].Index = derived[i];
            }
        }
        for (uint32_t i = 0u; i < AVD_AV1_REFS; ++i) {
            if (!short_sig)
                pic->FrameRefs[i].Index = (uint8_t)Av1BrReadBits(br, 3u);
            if (seq->FrameIdNumbersPresent) {
                uint32_t n = (uint32_t)seq->DeltaFrameIdLengthMinus2 + 2u;
                Av1BrSkipBits(br, n); /* delta_frame_id_minus_1 */
            }
        }
        if (frame_size_override && !error_resilient) {
            bool found_ref = false;
            for (uint32_t i = 0u; i < AVD_AV1_REFS; ++i) {
                if (Av1BrReadBit(br)) {
                    uint8_t rslot = pic->RefSlotMap[pic->FrameRefs[i].Index & 7u];
                    if (rslot >= AVD_AV1_MAX_DPB_SLOTS || !ctx->Dpb[rslot].Pic.Valid)
                        return AVD_AV1_PARSE_ERROR;
                    const AVD_AV1_PICTURE *rp = &ctx->Dpb[rslot].Pic;
                    upscaled_w = rp->UpscaledW;
                    coded_h = rp->CodedH;
                    render_w = rp->RenderW;
                    render_h = rp->RenderH;
                    found_ref = true;
                    break;
                }
            }
            if (!found_ref) {
                Av1ParseFrameSize(br, seq, true, &upscaled_w, &coded_w, &coded_h,
                                  &pic->Superres, &pic->SuperresDenom);
                Av1ParseRenderSize(br, upscaled_w, coded_h, &render_w, &render_h);
            } else {
                Av1ParseSuperresAndSize(br, seq, &upscaled_w, &coded_w,
                                        &pic->Superres, &pic->SuperresDenom);
            }
        } else {
            Av1ParseFrameSize(br, seq, frame_size_override, &upscaled_w, &coded_w, &coded_h,
                              &pic->Superres, &pic->SuperresDenom);
            Av1ParseRenderSize(br, upscaled_w, coded_h, &render_w, &render_h);
        }

        pic->HighPrecisionMv = pic->IntegerMv ? false : (Av1BrReadBit(br) != 0u);
        bool switchable_interp = Av1BrReadBit(br) != 0u;
        pic->InterpFilter = switchable_interp ? 4u : (uint8_t)Av1BrReadBits(br, 2u);
        pic->SwitchableMotionMode = Av1BrReadBit(br) != 0u;
        pic->UseRefFrameMvs = (error_resilient || !seq->EnableRefFrameMvs)
            ? false : (Av1BrReadBit(br) != 0u);
    }

    if (br->Error)
        return AVD_AV1_PARSE_ERROR;
    if (upscaled_w > AVD_AV1_MAX_FRAME_DIM || coded_h > AVD_AV1_MAX_FRAME_DIM ||
        coded_w < AVD_AV1_MIN_FRAME_DIM || coded_h < AVD_AV1_MIN_FRAME_DIM)
        return AVD_AV1_PARSE_UNSUPPORTED;

    pic->Width = upscaled_w;
    pic->Height = coded_h;
    pic->RenderWidth = render_w;
    pic->RenderHeight = render_h;

    if (seq->ReducedStillPictureHeader || pic->DisableCdfUpdate)
        pic->DisableFrameEndUpdateCdf = true;
    else
        pic->DisableFrameEndUpdateCdf = Av1BrReadBit(br) != 0u;

    /* Resolve primary reference picture (if present) for loop-filter / seg / GM inheritance. */
    const AVD_AV1_PICTURE *primary_pic = NULL;
    if (!frame_is_intra && pic->PrimaryRefFrame < AVD_AV1_REFS) {
        uint8_t ref_map_idx = pic->FrameRefs[pic->PrimaryRefFrame].Index & 7u;
        uint8_t dpb_slot = pic->RefSlotMap[ref_map_idx];
        if (dpb_slot < AVD_AV1_MAX_DPB_SLOTS && ctx->Dpb[dpb_slot].Pic.Valid)
            primary_pic = &ctx->Dpb[dpb_slot].Pic;
    }

    /* tile_info() (Spec 5.9.15) */
    if (!Av1ParseTileInfo(br, seq, coded_w, coded_h, pic,
                          out_cols_log2, out_rows_log2, out_tile_size_bytes))
        return br->Error ? AVD_AV1_PARSE_ERROR : AVD_AV1_PARSE_UNSUPPORTED;

    /* quantization_params() (Spec 5.9.12) */
    pic->BaseQIndex = (uint8_t)Av1BrReadBits(br, 8u);
    pic->YDcDeltaQ = Av1ReadDeltaQ(br);
    if (!seq->MonoChrome) {
        bool diff_uv = seq->SeparateUvDeltaQ ? (Av1BrReadBit(br) != 0u) : false;
        pic->UDcDeltaQ = Av1ReadDeltaQ(br);
        pic->UAcDeltaQ = Av1ReadDeltaQ(br);
        if (diff_uv) {
            pic->VDcDeltaQ = Av1ReadDeltaQ(br);
            pic->VAcDeltaQ = Av1ReadDeltaQ(br);
        } else {
            pic->VDcDeltaQ = pic->UDcDeltaQ;
            pic->VAcDeltaQ = pic->UAcDeltaQ;
        }
    }
    if (Av1BrReadBit(br)) { /* using_qmatrix */
        pic->QmY = (uint8_t)Av1BrReadBits(br, 4u);
        pic->QmU = (uint8_t)Av1BrReadBits(br, 4u);
        pic->QmV = seq->SeparateUvDeltaQ ? (uint8_t)Av1BrReadBits(br, 4u) : pic->QmU;
    } else {
        pic->QmY = pic->QmU = pic->QmV = 0xffu;
    }

    /* segmentation_params() (Spec 5.9.14) */
    pic->SegEnabled = Av1BrReadBit(br) != 0u;
    if (pic->SegEnabled) {
        if (pic->PrimaryRefFrame == AVD_AV1_PRIMARY_NONE) {
            pic->SegUpdateMap = true;
            pic->SegTemporalUpdate = false;
            pic->SegUpdateData = true;
        } else {
            pic->SegUpdateMap = Av1BrReadBit(br) != 0u;
            pic->SegTemporalUpdate = pic->SegUpdateMap ? (Av1BrReadBit(br) != 0u) : false;
            pic->SegUpdateData = Av1BrReadBit(br) != 0u;
        }
        if (pic->SegUpdateData) {
            for (uint32_t i = 0u; i < 8u; ++i) {
                pic->SegFeatureMask[i] = 0u;
                for (uint32_t j = 0u; j < 8u; ++j) {
                    if (Av1BrReadBit(br)) {
                        pic->SegFeatureMask[i] |= (uint8_t)(1u << j);
                        uint32_t bits_to_read = kSegFeatureBits[j];
                        int32_t lim = kSegFeatureMax[j];
                        int32_t val = 0;
                        if (kSegFeatureSigned[j]) {
                            val = Av1BrReadSu(br, bits_to_read + 1u);
                            val = Av1ClampI32(val, -lim, lim);
                        } else if (bits_to_read > 0u) {
                            val = (int32_t)Av1BrReadBits(br, bits_to_read);
                            val = Av1ClampI32(val, 0, lim);
                        }
                        pic->SegFeatureData[i][j] = (int16_t)val;
                    } else {
                        pic->SegFeatureData[i][j] = 0;
                    }
                }
            }
        } else if (primary_pic) {
            memcpy(pic->SegFeatureMask, primary_pic->SavedSegFeatureMask, sizeof(pic->SegFeatureMask));
            memcpy(pic->SegFeatureData, primary_pic->SavedSegFeatureData, sizeof(pic->SegFeatureData));
        }
    }

    /* CodedLossless & AllLossless (Spec 5.9.2 / 5.9.14) */
    bool coded_lossless = true;
    for (uint32_t i = 0u; i < 8u; ++i) {
        int32_t qidx = (int32_t)pic->BaseQIndex;
        if (pic->SegEnabled && (pic->SegFeatureMask[i] & 0x01u))
            qidx = Av1ClampI32(qidx + (int32_t)pic->SegFeatureData[i][0], 0, 255);
        if (qidx != 0 || pic->YDcDeltaQ != 0 || pic->UAcDeltaQ != 0 || pic->UDcDeltaQ != 0 ||
            pic->VAcDeltaQ != 0 || pic->VDcDeltaQ != 0) {
            coded_lossless = false;
            break;
        }
    }
    bool all_lossless = coded_lossless && (coded_w == upscaled_w);

    /* delta_q_params() (Spec 5.9.17) */
    if (pic->BaseQIndex > 0u) {
        pic->DeltaQPresent = Av1BrReadBit(br) != 0u;
        if (pic->DeltaQPresent)
            pic->DeltaQRes = (uint8_t)Av1BrReadBits(br, 2u);
    }

    /* delta_lf_params() (Spec 5.9.18) */
    if (pic->DeltaQPresent && !pic->Intrabc) {
        pic->DeltaLfPresent = Av1BrReadBit(br) != 0u;
        if (pic->DeltaLfPresent) {
            pic->DeltaLfRes = (uint8_t)Av1BrReadBits(br, 2u);
            pic->DeltaLfMulti = Av1BrReadBit(br) != 0u;
        }
    }

    /* loop_filter_params() (Spec 5.9.11) */
    if (primary_pic && pic->PrimaryRefFrame != AVD_AV1_PRIMARY_NONE) {
        memcpy(pic->RefDeltas, primary_pic->SavedRefDeltas, sizeof(pic->RefDeltas));
        memcpy(pic->ModeDeltas, primary_pic->SavedModeDeltas, sizeof(pic->ModeDeltas));
    } else {
        memcpy(pic->RefDeltas, kDefaultRefDeltas, sizeof(pic->RefDeltas));
        memcpy(pic->ModeDeltas, kDefaultModeDeltas, sizeof(pic->ModeDeltas));
    }
    if (coded_lossless || pic->Intrabc) {
        pic->FilterLevel[0] = pic->FilterLevel[1] = 0u;
        pic->FilterLevelU = pic->FilterLevelV = 0u;
        memcpy(pic->RefDeltas, kDefaultRefDeltas, sizeof(pic->RefDeltas));
        memcpy(pic->ModeDeltas, kDefaultModeDeltas, sizeof(pic->ModeDeltas));
    } else {
        pic->FilterLevel[0] = (uint8_t)Av1BrReadBits(br, 6u);
        pic->FilterLevel[1] = (uint8_t)Av1BrReadBits(br, 6u);
        if (!seq->MonoChrome && (pic->FilterLevel[0] || pic->FilterLevel[1])) {
            pic->FilterLevelU = (uint8_t)Av1BrReadBits(br, 6u);
            pic->FilterLevelV = (uint8_t)Av1BrReadBits(br, 6u);
        }
        pic->SharpnessLevel = (uint8_t)Av1BrReadBits(br, 3u);
        pic->ModeRefDeltaEnabled = Av1BrReadBit(br) != 0u;
        if (pic->ModeRefDeltaEnabled) {
            pic->ModeRefDeltaUpdate = Av1BrReadBit(br) != 0u;
            if (pic->ModeRefDeltaUpdate) {
                for (uint32_t i = 0u; i < 8u; ++i) {
                    if (Av1BrReadBit(br))
                        pic->RefDeltas[i] = (int8_t)Av1BrReadSu(br, 7u);
                }
                for (uint32_t i = 0u; i < 2u; ++i) {
                    if (Av1BrReadBit(br))
                        pic->ModeDeltas[i] = (int8_t)Av1BrReadSu(br, 7u);
                }
            }
        }
    }

    /* cdef_params() (Spec 5.9.19) */
    if (!coded_lossless && !pic->Intrabc && seq->EnableCdef) {
        pic->CdefDamping = (uint8_t)Av1BrReadBits(br, 2u);
        pic->CdefBits = (uint8_t)Av1BrReadBits(br, 2u);
        uint32_t n = 1u << pic->CdefBits;
        for (uint32_t i = 0u; i < n; ++i) {
            pic->CdefYPri[i] = (uint8_t)Av1BrReadBits(br, 4u);
            pic->CdefYSec[i] = (uint8_t)Av1BrReadBits(br, 2u);
            if (!seq->MonoChrome) {
                pic->CdefUvPri[i] = (uint8_t)Av1BrReadBits(br, 4u);
                pic->CdefUvSec[i] = (uint8_t)Av1BrReadBits(br, 2u);
            }
        }
    }

    /* lr_params() (Spec 5.9.20) */
    if (!all_lossless && !pic->Intrabc && seq->EnableRestoration) {
        bool uses_lr = false, uses_chroma_lr = false;
        uint32_t num_planes = seq->MonoChrome ? 1u : 3u;
        for (uint32_t i = 0u; i < num_planes; ++i) {
            uint32_t lr_type = Av1BrReadBits(br, 2u);
            pic->FrameRestorationType[i] = kRemapLrType[lr_type & 3u];
            if (pic->FrameRestorationType[i] != AVD_AV1_RESTORE_NONE) {
                uses_lr = true;
                if (i > 0u)
                    uses_chroma_lr = true;
            }
        }
        if (uses_lr) {
            uint32_t unit_shift = Av1BrReadBit(br);
            if (seq->Use128x128Superblock) {
                unit_shift++;
            } else if (unit_shift) {
                unit_shift += Av1BrReadBit(br);
            }
            uint32_t uv_shift = (seq->SubsamplingX && seq->SubsamplingY && uses_chroma_lr)
                ? Av1BrReadBit(br) : 0u;
            pic->Log2RestorationUnitSize[0] = (uint16_t)(6u + unit_shift);
            pic->Log2RestorationUnitSize[1] = (uint16_t)(6u + unit_shift - uv_shift);
            pic->Log2RestorationUnitSize[2] = pic->Log2RestorationUnitSize[1];
        }
    }

    /* read_tx_mode() (Spec 5.9.21) */
    if (coded_lossless)
        pic->TxMode = AVD_AV1_TX_ONLY_4X4;
    else
        pic->TxMode = Av1BrReadBit(br) ? AVD_AV1_TX_SELECT : AVD_AV1_TX_LARGEST;

    /* frame_reference_mode() (Spec 5.9.23) */
    pic->ReferenceMode = frame_is_intra ? false : (Av1BrReadBit(br) != 0u);

    /* skip_mode_params() (Spec 5.9.22) */
    uint8_t active_ref_oh[AVD_AV1_REFS];
    for (uint32_t i = 0u; i < AVD_AV1_REFS; ++i) {
        uint8_t slot = pic->RefSlotMap[pic->FrameRefs[i].Index & 7u];
        active_ref_oh[i] = (slot < AVD_AV1_MAX_DPB_SLOTS && ctx->Dpb[slot].Pic.Valid)
            ? ctx->Dpb[slot].Pic.OrderHint : pic->OrderHint;
    }
    bool skip_allowed = Av1CheckSkipModeAllowed(frame_is_intra, pic->ReferenceMode,
                                                seq->OrderHintBits, pic->OrderHint,
                                                active_ref_oh);
    pic->SkipMode = skip_allowed ? (Av1BrReadBit(br) != 0u) : false;

    /* allow_warped_motion & reduced_tx_set */
    if (frame_is_intra || error_resilient || !seq->EnableWarpedMotion)
        pic->WarpedMotion = false;
    else
        pic->WarpedMotion = Av1BrReadBit(br) != 0u;
    pic->ReducedTxSet = Av1BrReadBit(br) != 0u;

    /* global_motion_params() (Spec 5.9.24) */
    if (!frame_is_intra) {
        for (uint32_t ref = 0u; ref < AVD_AV1_REFS; ++ref) {
            uint8_t type = AVD_AV1_GM_IDENTITY;
            if (Av1BrReadBit(br)) {
                if (Av1BrReadBit(br))
                    type = AVD_AV1_GM_ROTZOOM;
                else
                    type = Av1BrReadBit(br) ? AVD_AV1_GM_TRANSLATION : AVD_AV1_GM_AFFINE;
            }
            pic->FrameRefs[ref].WmType = type;
            int32_t prev[6] = { 0, 0, 1 << 16, 0, 0, 1 << 16 };
            if (primary_pic && pic->PrimaryRefFrame != AVD_AV1_PRIMARY_NONE)
                memcpy(prev, primary_pic->SavedGmParams[ref], sizeof(prev));

            int32_t *m = pic->FrameRefs[ref].WmMat;
            if (type >= AVD_AV1_GM_ROTZOOM) {
                m[2] = Av1ReadGlobalParam(br, type, 2u, prev[2], pic->HighPrecisionMv);
                m[3] = Av1ReadGlobalParam(br, type, 3u, prev[3], pic->HighPrecisionMv);
                if (type == AVD_AV1_GM_AFFINE) {
                    m[4] = Av1ReadGlobalParam(br, type, 4u, prev[4], pic->HighPrecisionMv);
                    m[5] = Av1ReadGlobalParam(br, type, 5u, prev[5], pic->HighPrecisionMv);
                } else {
                    m[4] = -m[3];
                    m[5] = m[2];
                }
            }
            if (type >= AVD_AV1_GM_TRANSLATION) {
                m[0] = Av1ReadGlobalParam(br, type, 0u, prev[0], pic->HighPrecisionMv);
                m[1] = Av1ReadGlobalParam(br, type, 1u, prev[1], pic->HighPrecisionMv);
            }
        }
    }

    /* film_grain_params() (Spec 5.9.30) */
    if (!Av1ParseFilmGrain(br, ctx, seq, pic))
        return AVD_AV1_PARSE_ERROR;

    return br->Error ? AVD_AV1_PARSE_ERROR : AVD_AV1_PARSE_FRAME;
}

/* =========================================================================
 * tile_group_obu() (Spec 5.11.1)
 * ========================================================================= */

static bool Av1ParseTileGroup(const uint8_t *obu_payload, size_t obu_tu_off, size_t obu_size,
                              size_t start_byte_off, const AVD_AV1_PIC_PARAMS *pic,
                              uint32_t cols_log2, uint32_t rows_log2, uint32_t tile_size_bytes,
                              AVD_AV1_PARSED_FRAME *out, bool seen_tile[AVD_AV1_MAX_TILES],
                              bool *out_last_group)
{
    *out_last_group = false;
    if (start_byte_off >= obu_size)
        return false;

    uint32_t num_tiles = (uint32_t)pic->TileCols * (uint32_t)pic->TileRows;
    if (num_tiles == 0u || num_tiles > AVD_AV1_MAX_TILES)
        return false;

    AV1_BR br;
    Av1BrInit(&br, obu_payload + start_byte_off, obu_size - start_byte_off);

    uint32_t tg_start = 0u;
    uint32_t tg_end = num_tiles - 1u;
    bool start_end_present = (num_tiles > 1u) ? (Av1BrReadBit(&br) != 0u) : false;
    if (start_end_present) {
        uint32_t tile_bits = cols_log2 + rows_log2;
        tg_start = Av1BrReadBits(&br, tile_bits);
        tg_end = Av1BrReadBits(&br, tile_bits);
        if (br.Error || tg_start > tg_end || tg_end >= num_tiles)
            return false;
    }
    Av1BrByteAlign(&br);
    if (br.Error)
        return false;

    size_t rel_pos = start_byte_off + (br.BitPos >> 3);
    if (rel_pos > obu_size)
        return false;
    size_t rem = obu_size - rel_pos;

    for (uint32_t tn = tg_start; tn <= tg_end; ++tn) {
        bool last_tile = (tn == tg_end);
        uint32_t tile_sz = 0u;
        if (last_tile) {
            if (rem == 0u || rem > 0xffffffffu)
                return false;
            tile_sz = (uint32_t)rem;
        } else {
            if (tile_size_bytes == 0u || tile_size_bytes > 4u || rem < (size_t)tile_size_bytes)
                return false;
            uint32_t sz_m1 = Av1ReadLe(obu_payload + rel_pos, tile_size_bytes);
            if (sz_m1 == 0xffffffffu)
                return false;
            tile_sz = sz_m1 + 1u;
            rel_pos += (size_t)tile_size_bytes;
            rem -= (size_t)tile_size_bytes;
            if ((size_t)tile_sz > rem)
                return false;
        }
        if (tile_sz == 0u || seen_tile[tn] || out->TileCount >= AVD_AV1_MAX_TILES)
            return false;
        size_t abs_off = obu_tu_off + rel_pos;
        if (abs_off > 0xffffffffu)
            return false;

        AVD_AV1_TILE_ENTRY *te = &out->Tiles[out->TileCount++];
        te->DataOffset = (uint32_t)abs_off;
        te->DataSize = tile_sz;
        te->Row = (uint16_t)(tn / pic->TileCols);
        te->Column = (uint16_t)(tn % pic->TileCols);
        seen_tile[tn] = true;

        rel_pos += (size_t)tile_sz;
        rem -= (size_t)tile_sz;
    }

    *out_last_group = (tg_end == num_tiles - 1u);
    return true;
}

/* =========================================================================
 * Streaming Temporal Unit Frame Parser
 * ========================================================================= */

void AvdAv1TuIterInit(AVD_AV1_TU_ITER *it, const uint8_t *data, size_t size)
{
    if (!it)
        return;
    it->Data = data;
    it->Size = size;
    it->Pos = 0u;
    it->Error = (data == NULL && size != 0u);
}

AVD_AV1_PARSE_RESULT AvdAv1ParseNextFrame(AVD_AV1_CTX *ctx, AVD_AV1_TU_ITER *it,
                                          AVD_AV1_PARSED_FRAME *out)
{
    if (!ctx || !it || !out || it->Error)
        return AVD_AV1_PARSE_ERROR;

    memset(out, 0, sizeof(*out));
    bool have_header = false;
    uint32_t cols_log2 = 0u, rows_log2 = 0u, tile_size_bytes = 0u;
    bool seen_tile[AVD_AV1_MAX_TILES];
    memset(seen_tile, 0, sizeof(seen_tile));

    while (it->Pos < it->Size) {
        AV1_OBU_SLICE obu;
        if (!Av1ReadNextObu(it->Data, it->Size, &it->Pos, &obu)) {
            it->Error = true;
            return AVD_AV1_PARSE_ERROR;
        }

        switch (obu.Type) {
        case AVD_AV1_OBU_TEMPORAL_DELIMITER:
        case AVD_AV1_OBU_PADDING:
            break;

        case AVD_AV1_OBU_TILE_LIST:
            it->Error = true;
            return AVD_AV1_PARSE_UNSUPPORTED;

        case AVD_AV1_OBU_SEQUENCE_HEADER: {
            AVD_AV1_SEQ_HDR seq;
            AVD_AV1_PARSE_RESULT r = AvdAv1ParseSequenceHeader(obu.Payload, obu.PayloadSize, &seq);
            if (r != AVD_AV1_PARSE_FRAME) {
                it->Error = true;
                return r;
            }
            ctx->SeqHdr = seq;
            ctx->HasSeqHdr = true;
            break;
        }

        case AVD_AV1_OBU_METADATA:
            Av1ParseMetadata(ctx, obu.Payload, obu.PayloadSize);
            break;

        case AVD_AV1_OBU_REDUNDANT_FRAME_HEADER:
            if (have_header)
                break;
            /* fallthrough if no header seen yet */
        case AVD_AV1_OBU_FRAME_HEADER:
        case AVD_AV1_OBU_FRAME: {
            if (have_header) {
                /* Previous frame header never received its tiles. */
                it->Error = true;
                return AVD_AV1_PARSE_ERROR;
            }
            AV1_BR br;
            Av1BrInit(&br, obu.Payload, obu.PayloadSize);
            AVD_AV1_PARSE_RESULT r = Av1ParseUncompressedHeader(
                ctx, &br, obu.TemporalId, obu.SpatialId, &out->Pic,
                &cols_log2, &rows_log2, &tile_size_bytes);
            if (r != AVD_AV1_PARSE_FRAME) {
                it->Error = true;
                return r;
            }
            if (ctx->HasSeqHdr) {
                out->Vui = ctx->SeqHdr.Vui;
                out->HasVui = ctx->SeqHdr.Vui.HasColor || ctx->SeqHdr.Vui.HasTiming;
            }
            if (out->Pic.ShowExistingFrame)
                return AVD_AV1_PARSE_FRAME;

            have_header = true;
            out->TileCount = 0u;
            memset(seen_tile, 0, sizeof(seen_tile));

            if (obu.Type == AVD_AV1_OBU_FRAME) {
                Av1BrByteAlign(&br);
                if (br.Error) {
                    it->Error = true;
                    return AVD_AV1_PARSE_ERROR;
                }
                size_t tg_off = br.BitPos >> 3;
                bool last_group = false;
                if (!Av1ParseTileGroup(obu.Payload, obu.PayloadOff, obu.PayloadSize, tg_off,
                                       &out->Pic, cols_log2, rows_log2, tile_size_bytes,
                                       out, seen_tile, &last_group)) {
                    it->Error = true;
                    return AVD_AV1_PARSE_ERROR;
                }
                if (last_group) {
                    uint32_t expected = (uint32_t)out->Pic.TileCols * (uint32_t)out->Pic.TileRows;
                    if (out->TileCount != expected) {
                        it->Error = true;
                        return AVD_AV1_PARSE_ERROR;
                    }
                    return AVD_AV1_PARSE_FRAME;
                }
            }
            break;
        }

        case AVD_AV1_OBU_TILE_GROUP: {
            if (!have_header) {
                it->Error = true;
                return AVD_AV1_PARSE_ERROR;
            }
            bool last_group = false;
            if (!Av1ParseTileGroup(obu.Payload, obu.PayloadOff, obu.PayloadSize, 0u,
                                   &out->Pic, cols_log2, rows_log2, tile_size_bytes,
                                   out, seen_tile, &last_group)) {
                it->Error = true;
                return AVD_AV1_PARSE_ERROR;
            }
            if (last_group) {
                uint32_t expected = (uint32_t)out->Pic.TileCols * (uint32_t)out->Pic.TileRows;
                if (out->TileCount != expected) {
                    it->Error = true;
                    return AVD_AV1_PARSE_ERROR;
                }
                return AVD_AV1_PARSE_FRAME;
            }
            break;
        }

        default:
            /* Reserved OBU types are ignored per AV1 Spec 5.3.1. */
            break;
        }
    }

    if (have_header) {
        it->Error = true;
        return AVD_AV1_PARSE_ERROR;
    }
    return AVD_AV1_PARSE_EOF;
}
