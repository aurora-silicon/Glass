/* SPDX-License-Identifier: MIT */
/*
 * AvdVp9Core.c - Clean-room MIT C11 VP9 bitstream parser, Annex-B superframe
 * splitter, compressed-header boolean decoder, backward probability adaptation,
 * decoupled 8-ref/9-slot DPB manager, and Apple AVD rev3/rev4 instruction builder.
 */
#include "AvdVp9Core.h"
#include "AvdVp9Tables.h"

#include <string.h>

/* Normative VP9 binary syntax trees (VP9 Spec 9.3.1). */
static const int8_t kVp9Tree2[2] = { -0, -1 };
static const int8_t kVp9Tree3[4] = { -0, 2, -1, -2 };
static const int8_t kVp9Tree4[6] = { -0, 2, -1, 4, -2, -3 };
static const int8_t kVp9TreeInterMode[6] = { -2, 2, -0, 4, -1, -3 };
static const int8_t kVp9TreeIntraMode[18] = {
    -0,  2, -9,  4, -1,  6,  8, 12, -2, 10,
    -4, -5, -3, 14, -8, 16, -6, -7,
};
static const int8_t kVp9TreeMvClass[20] = {
    -0,  2, -1,  4,  6,  8, -2, -3, 10, 12,
    -4, -5, -6, 14, 16, 18, -7, -8, -9, -10,
};

/* VP9 Spec 6.2.8 literal_to_type[4] interpolation filter mapping. */
static const uint8_t kVp9InterpLiteralToType[4] = {
    AVD_VP9_INTERP_SMOOTH,
    AVD_VP9_INTERP_EIGHTTAP,
    AVD_VP9_INTERP_SHARP,
    AVD_VP9_INTERP_BILINEAR,
};

/* ---------------- Raw MSB-First Bit Reader (no EPB stripping) ---------------- */

typedef struct _AVD_VP9_BR {
    const uint8_t *Data;
    size_t         Size;
    size_t         BitPos;
    bool           Error;
} AVD_VP9_BR;

static void Vp9BrInit(AVD_VP9_BR *br, const uint8_t *data, size_t size)
{
    br->Data = data;
    br->Size = data ? size : 0u;
    br->BitPos = 0u;
    br->Error = false;
}

static uint32_t Vp9BrReadBits(AVD_VP9_BR *br, uint32_t n)
{
    if (n == 0u)
        return 0u;
    if (br->Error || n > 32u || br->BitPos > br->Size * 8u || n > br->Size * 8u - br->BitPos) {
        br->Error = true;
        return 0u;
    }
    uint32_t val = 0u;
    for (uint32_t i = 0; i < n; ++i) {
        size_t bp = br->BitPos++;
        uint32_t bit = (uint32_t)((br->Data[bp >> 3] >> (7u - (bp & 7u))) & 1u);
        val = (val << 1) | bit;
    }
    return val;
}

static uint32_t Vp9BrReadBit(AVD_VP9_BR *br)
{
    return Vp9BrReadBits(br, 1u);
}

/* VP9 Spec 6.2.9/6.2.10/6.2.11 signed integer: n-bit magnitude followed by 1-bit sign. */
static int32_t Vp9BrReadSigned(AVD_VP9_BR *br, uint32_t mag_bits)
{
    uint32_t mag = Vp9BrReadBits(br, mag_bits);
    uint32_t sign = Vp9BrReadBit(br);
    return sign ? -(int32_t)mag : (int32_t)mag;
}

static int8_t Vp9BrReadDeltaQ(AVD_VP9_BR *br)
{
    if (Vp9BrReadBit(br) != 0u)
        return (int8_t)Vp9BrReadSigned(br, 4u);
    return 0;
}

/* ---------------- Default Context & Lifecycle ---------------- */

static void Vp9ResetFrameCtxDefaults(AVD_VP9_FRAME_CTX *ctx)
{
    memset(ctx, 0, sizeof(*ctx));
    memcpy(ctx->Tx8, kVp9DefaultTxProbs8x8, sizeof(ctx->Tx8));
    memcpy(ctx->Tx16, kVp9DefaultTxProbs16x16, sizeof(ctx->Tx16));
    memcpy(ctx->Tx32, kVp9DefaultTxProbs32x32, sizeof(ctx->Tx32));

    memcpy(ctx->Coef[0], kVp9DefaultCoefProbs4x4, sizeof(kVp9DefaultCoefProbs4x4));
    memcpy(ctx->Coef[1], kVp9DefaultCoefProbs8x8, sizeof(kVp9DefaultCoefProbs8x8));
    memcpy(ctx->Coef[2], kVp9DefaultCoefProbs16x16, sizeof(kVp9DefaultCoefProbs16x16));
    memcpy(ctx->Coef[3], kVp9DefaultCoefProbs32x32, sizeof(kVp9DefaultCoefProbs32x32));

    memcpy(ctx->Skip, kVp9DefaultSkipProbs, sizeof(ctx->Skip));
    memcpy(ctx->InterMode, kVp9DefaultInterModeProbs, sizeof(ctx->InterMode));
    memcpy(ctx->InterpFilter, kVp9DefaultSwitchableInterpProbs, sizeof(ctx->InterpFilter));
    memcpy(ctx->IsInter, kVp9DefaultIsInterProbs, sizeof(ctx->IsInter));
    memcpy(ctx->CompMode, kVp9DefaultCompModeProbs, sizeof(ctx->CompMode));
    memcpy(ctx->SingleRef, kVp9DefaultSingleRefProbs, sizeof(ctx->SingleRef));
    memcpy(ctx->CompRef, kVp9DefaultCompRefProbs, sizeof(ctx->CompRef));
    memcpy(ctx->YMode, kVp9DefaultYModeProbs, sizeof(ctx->YMode));
    memcpy(ctx->UvMode, kVp9DefaultUvModeProbs, sizeof(ctx->UvMode));
    memcpy(ctx->Partition, kVp9DefaultPartitionProbs, sizeof(ctx->Partition));

    memcpy(ctx->MvJoint, kVp9DefaultNmvJoints, sizeof(ctx->MvJoint));
    for (uint32_t i = 0; i < 2u; ++i) {
        const uint8_t *c = kVp9DefaultNmvComponents[i];
        ctx->MvSign[i] = c[0];
        memcpy(ctx->MvClasses[i], &c[1], 10u);
        ctx->MvClass0Bit[i] = c[11];
        memcpy(ctx->MvBits[i], &c[12], 10u);
        memcpy(ctx->MvClass0Fr[i][0], &c[22], 3u);
        memcpy(ctx->MvClass0Fr[i][1], &c[25], 3u);
        memcpy(ctx->MvFr[i], &c[28], 3u);
        ctx->MvClass0Hp[i] = c[31];
        ctx->MvHp[i] = c[32];
    }
}

static void Vp9ResetPastIndependencePersist(int8_t ref_deltas[4], int8_t mode_deltas[2],
                                            uint8_t tree_probs[7], uint8_t pred_probs[3],
                                            bool *abs_delta, uint8_t feat_mask[8],
                                            int16_t feat_data[8][4])
{
    ref_deltas[0] = 1;
    ref_deltas[1] = 0;
    ref_deltas[2] = -1;
    ref_deltas[3] = -1;
    mode_deltas[0] = 0;
    mode_deltas[1] = 0;
    memset(tree_probs, 255, 7u);
    memset(pred_probs, 255, 3u);
    *abs_delta = false;
    memset(feat_mask, 0, 8u);
    memset(feat_data, 0, sizeof(int16_t) * 8u * 4u);
}

void AvdVp9ResetState(AVD_VP9_CTX *ctx)
{
    if (!ctx)
        return;
    for (uint32_t i = 0; i < 4u; ++i)
        Vp9ResetFrameCtxDefaults(&ctx->FrameCtx[i]);
    Vp9ResetFrameCtxDefaults(&ctx->WorkProbs);
    ctx->CtxInitialized = true;

    Vp9ResetPastIndependencePersist(ctx->PersistRefDeltas, ctx->PersistModeDeltas,
                                    ctx->PersistSegTreeProbs, ctx->PersistSegPredProbs,
                                    &ctx->PersistSegAbsDelta, ctx->PersistSegFeatureMask,
                                    ctx->PersistSegFeatureData);

    ctx->LastValid = false;
    ctx->LastKeyFrame = false;
    ctx->LastIntraOnly = false;
    ctx->LastShowFrame = false;
    ctx->LastSegEnabled = false;
    ctx->PendingSegReset = true;
    ctx->LastW = 0u;
    ctx->LastH = 0u;
    ctx->ColorIdx = 0u;
    ctx->LastColorIdx = 0u;

    for (uint32_t i = 0; i < AVD_VP9_NUM_REF_FRAMES; ++i)
        ctx->RefMap[i] = -1;
    for (uint32_t i = 0; i < AVD_VP9_MAX_DPB_SLOTS; ++i) {
        uint64_t ci = ctx->Dpb[i].CompIova;
        void *ck = ctx->Dpb[i].UserCookie;
        memset(&ctx->Dpb[i], 0, sizeof(ctx->Dpb[i]));
        ctx->Dpb[i].CompIova = ci;
        ctx->Dpb[i].UserCookie = ck;
    }
}

void AvdVp9Init(AVD_VP9_CTX *ctx, uint32_t quirks)
{
    if (!ctx)
        return;
    memset(ctx, 0, sizeof(*ctx));
    ctx->Quirks = quirks;
    AvdVp9ResetState(ctx);
}

/* ---------------- vpcC Extradata & Annex-B Superframe Splitter ---------------- */

bool AvdVp9ParseVpcc(const uint8_t *data, size_t size, AVD_VP9_VPCC_INFO *out)
{
    if (!data || !out || size < 8u)
        return false;
    memset(out, 0, sizeof(*out));

    size_t off = 0u;
    if (size >= 20u && data[4] == 'v' && data[5] == 'p' && data[6] == 'c' && data[7] == 'C') {
        if (data[8] != 1u)
            return false;
        off = 12u;
    } else if (size >= 12u && data[0] == 1u && data[1] == 0u && data[2] == 0u && data[3] == 0u &&
               data[4] <= 3u &&
               (((data[6] >> 4) == 8u) || ((data[6] >> 4) == 10u) || ((data[6] >> 4) == 12u))) {
        off = 4u;
    } else if (data[0] <= 3u &&
               (((data[2] >> 4) == 8u) || ((data[2] >> 4) == 10u) || ((data[2] >> 4) == 12u))) {
        off = 0u;
    } else {
        return false;
    }

    if (size - off < 8u)
        return false;

    uint8_t profile = data[off + 0u];
    uint8_t level = data[off + 1u];
    uint8_t packed = data[off + 2u];
    uint8_t bit_depth = (uint8_t)(packed >> 4);
    uint8_t chroma_sub = (uint8_t)((packed >> 1) & 0x07u);
    bool full_range = (packed & 0x01u) != 0u;

    /* AVD VP9 hardware supports only Profile 0 (8-bit 4:2:0) and Profile 2 (10-bit 4:2:0). */
    if ((profile != 0u && profile != 2u) ||
        bit_depth != ((profile == 2u) ? 10u : 8u) ||
        chroma_sub > 1u)
        return false;

    out->Profile = profile;
    out->Level = level;
    out->BitDepth = bit_depth;
    out->ChromaSubsampling = chroma_sub;
    out->Vui.HasColor = true;
    out->Vui.VideoFullRange = full_range;
    out->Vui.ColourPrimaries = data[off + 3u];
    out->Vui.TransferCharacteristics = data[off + 4u];
    out->Vui.MatrixCoeffs = data[off + 5u];
    return true;
}

bool AvdVp9SplitSuperframe(const uint8_t *data, size_t size,
                           AVD_VP9_SUBFRAME out_frames[AVD_VP9_MAX_SUPERFRAME_FRAMES],
                           uint32_t *out_count)
{
    if (!data || size == 0u || !out_frames || !out_count)
        return false;

    uint8_t marker = data[size - 1u];
    if ((marker & 0xe0u) == 0xc0u) {
        uint32_t bytes_per_sz = ((marker >> 3) & 0x03u) + 1u;
        uint32_t num_frames = (marker & 0x07u) + 1u;
        size_t index_size = 2u + (size_t)num_frames * (size_t)bytes_per_sz;

        if (size >= index_size && data[size - index_size] == marker) {
            size_t payload_end = size - index_size;
            const uint8_t *idx_ptr = data + payload_end + 1u;
            size_t off = 0u;

            for (uint32_t i = 0; i < num_frames; ++i) {
                uint32_t fsz = 0u;
                for (uint32_t b = 0; b < bytes_per_sz; ++b)
                    fsz |= (uint32_t)idx_ptr[i * bytes_per_sz + b] << (b * 8u);
                if (fsz == 0u || (size_t)fsz > payload_end - off)
                    return false;
                out_frames[i].Data = data + off;
                out_frames[i].Size = (size_t)fsz;
                off += (size_t)fsz;
            }
            *out_count = num_frames;
            return true;
        }
    }

    out_frames[0].Data = data;
    out_frames[0].Size = size;
    *out_count = 1u;
    return true;
}

/* ---------------- Uncompressed Header Parser (VP9 Spec Section 6.2) ---------------- */

static bool Vp9ParseColorConfig(AVD_VP9_BR *br, uint8_t profile, AVD_VP9_FRAME_HDR *out)
{
    if (profile >= 2u) {
        bool twelve = Vp9BrReadBit(br) != 0u;
        out->BitDepth = twelve ? 12u : 10u;
    } else {
        out->BitDepth = 8u;
    }

    uint32_t cs = Vp9BrReadBits(br, 3u);
    if (br->Error || cs == 7u) /* CS_RGB unsupported on 4:2:0 hardware */
        return false;

    bool full_range = Vp9BrReadBit(br) != 0u;
    if (profile == 1u || profile == 3u) {
        uint32_t sx = Vp9BrReadBit(br);
        uint32_t sy = Vp9BrReadBit(br);
        uint32_t res = Vp9BrReadBit(br);
        if (br->Error || res != 0u || sx != 1u || sy != 1u)
            return false;
    }

    out->Vui.HasColor = true;
    out->Vui.VideoFullRange = full_range;
    switch (cs) {
    case 1u: /* CS_BT_601 */
    case 3u: /* CS_SMPTE_170 */
        out->Vui.ColourPrimaries = 6u;
        out->Vui.TransferCharacteristics = 6u;
        out->Vui.MatrixCoeffs = 6u;
        break;
    case 2u: /* CS_BT_709 */
        out->Vui.ColourPrimaries = 1u;
        out->Vui.TransferCharacteristics = 1u;
        out->Vui.MatrixCoeffs = 1u;
        break;
    case 4u: /* CS_SMPTE_240 */
        out->Vui.ColourPrimaries = 7u;
        out->Vui.TransferCharacteristics = 7u;
        out->Vui.MatrixCoeffs = 7u;
        break;
    case 5u: /* CS_BT_2020 */
        out->Vui.ColourPrimaries = 9u;
        out->Vui.TransferCharacteristics = 14u;
        out->Vui.MatrixCoeffs = 9u;
        break;
    default:
        out->Vui.ColourPrimaries = 2u;
        out->Vui.TransferCharacteristics = 2u;
        out->Vui.MatrixCoeffs = 2u;
        break;
    }
    return !br->Error;
}

static bool Vp9ParseFrameAndRenderSize(AVD_VP9_BR *br, bool read_frame_sz, AVD_VP9_FRAME_HDR *out)
{
    if (read_frame_sz) {
        out->Width = Vp9BrReadBits(br, 16u) + 1u;
        out->Height = Vp9BrReadBits(br, 16u) + 1u;
    }
    if (Vp9BrReadBit(br) != 0u) {
        out->RenderWidth = Vp9BrReadBits(br, 16u) + 1u;
        out->RenderHeight = Vp9BrReadBits(br, 16u) + 1u;
    } else {
        out->RenderWidth = out->Width;
        out->RenderHeight = out->Height;
    }
    return !br->Error;
}

bool AvdVp9ParseUncompressedHeader(const AVD_VP9_CTX *ctx,
                                   const uint8_t *frame, size_t size,
                                   AVD_VP9_FRAME_HDR *out)
{
    if (!ctx || !frame || size == 0u || !out)
        return false;
    memset(out, 0, sizeof(*out));

    AVD_VP9_BR br;
    Vp9BrInit(&br, frame, size);

    if (Vp9BrReadBits(&br, 2u) != 2u) /* frame_marker must be 0b10 */
        return false;

    uint32_t prof_lo = Vp9BrReadBit(&br);
    uint32_t prof_hi = Vp9BrReadBit(&br);
    uint8_t profile = (uint8_t)((prof_hi << 1) | prof_lo);
    if (profile == 3u) {
        if (Vp9BrReadBit(&br) != 0u)
            return false;
    }
    if (br.Error || (profile != 0u && profile != 2u))
        return false; /* AVD hardware supports ONLY 4:2:0 Profile 0 (8b) and Profile 2 (10b) */
    out->Profile = profile;
    out->BitDepth = (profile == 2u) ? 10u : 8u;

    out->ShowExistingFrame = Vp9BrReadBit(&br) != 0u;
    if (out->ShowExistingFrame) {
        out->FrameToShowMapIdx = (uint8_t)Vp9BrReadBits(&br, 3u);
        return !br.Error;
    }

    out->FrameType = (uint8_t)Vp9BrReadBit(&br);
    out->ShowFrame = Vp9BrReadBit(&br) != 0u;
    out->ErrorResilientMode = Vp9BrReadBit(&br) != 0u;

    bool frame_is_intra = false;
    if (out->FrameType == 0u) {
        /* KEY_FRAME */
        if (Vp9BrReadBits(&br, 8u) != 0x49u ||
            Vp9BrReadBits(&br, 8u) != 0x83u ||
            Vp9BrReadBits(&br, 8u) != 0x42u)
            return false;
        if (!Vp9ParseColorConfig(&br, profile, out))
            return false;
        if (!Vp9ParseFrameAndRenderSize(&br, true, out))
            return false;
        out->RefreshFrameFlags = 0xffu;
        frame_is_intra = true;
    } else {
        out->IntraOnly = (!out->ShowFrame) ? (Vp9BrReadBit(&br) != 0u) : false;
        out->ResetFrameContext = (!out->ErrorResilientMode) ? (uint8_t)Vp9BrReadBits(&br, 2u) : 0u;
        if (out->IntraOnly) {
            if (Vp9BrReadBits(&br, 8u) != 0x49u ||
                Vp9BrReadBits(&br, 8u) != 0x83u ||
                Vp9BrReadBits(&br, 8u) != 0x42u)
                return false;
            if (profile > 0u) {
                if (!Vp9ParseColorConfig(&br, profile, out))
                    return false;
            } else {
                out->BitDepth = 8u;
                out->Vui.HasColor = true;
                out->Vui.ColourPrimaries = 6u;
                out->Vui.TransferCharacteristics = 6u;
                out->Vui.MatrixCoeffs = 6u;
            }
            out->RefreshFrameFlags = (uint8_t)Vp9BrReadBits(&br, 8u);
            if (!Vp9ParseFrameAndRenderSize(&br, true, out))
                return false;
            frame_is_intra = true;
        } else {
            out->RefreshFrameFlags = (uint8_t)Vp9BrReadBits(&br, 8u);
            for (uint32_t i = 0; i < 3u; ++i) {
                out->RefFrameIdx[i] = (uint8_t)Vp9BrReadBits(&br, 3u);
                out->RefFrameSignBias[i + 1u] = (uint8_t)Vp9BrReadBit(&br);
            }
            bool found_ref = false;
            for (uint32_t i = 0; i < 3u; ++i) {
                if (Vp9BrReadBit(&br) != 0u) {
                    int32_t slot = ctx->RefMap[out->RefFrameIdx[i]];
                    if (slot < 0 || slot >= (int32_t)AVD_VP9_MAX_DPB_SLOTS || !ctx->Dpb[slot].Valid)
                        return false;
                    out->Width = ctx->Dpb[slot].CodedWidth;
                    out->Height = ctx->Dpb[slot].CodedHeight;
                    found_ref = true;
                    break;
                }
            }
            if (!Vp9ParseFrameAndRenderSize(&br, !found_ref, out))
                return false;
            out->AllowHighPrecisionMv = Vp9BrReadBit(&br) != 0u;
            if (Vp9BrReadBit(&br) != 0u) {
                out->InterpFilter = AVD_VP9_INTERP_SWITCHABLE;
            } else {
                out->InterpFilter = kVp9InterpLiteralToType[Vp9BrReadBits(&br, 2u) & 3u];
            }
        }
    }

    if (br.Error)
        return false;
    if (out->BitDepth != ((profile == 2u) ? 10u : 8u))
        return false;
    if (out->Width < AVD_VP9_MIN_CODED_DIM || out->Width > AVD_MAX_CODED_WIDTH ||
        out->Height < AVD_VP9_MIN_CODED_DIM || out->Height > AVD_MAX_CODED_HEIGHT)
        return false;

    if (!out->ErrorResilientMode) {
        out->RefreshFrameContext = Vp9BrReadBit(&br) != 0u;
        out->FrameParallelDecodingMode = Vp9BrReadBit(&br) != 0u;
    } else {
        out->RefreshFrameContext = false;
        out->FrameParallelDecodingMode = true;
    }
    out->FrameContextIdx = (uint8_t)Vp9BrReadBits(&br, 2u);

    /* Initialize effective loop-filter & segmentation state from past-independence or ctx. */
    if (frame_is_intra || out->ErrorResilientMode) {
        Vp9ResetPastIndependencePersist(out->RefDeltas, out->ModeDeltas,
                                        out->SegTreeProbs, out->SegPredProbs,
                                        &out->SegAbsDelta, out->SegFeatureMask,
                                        out->SegFeatureData);
    } else {
        memcpy(out->RefDeltas, ctx->PersistRefDeltas, sizeof(out->RefDeltas));
        memcpy(out->ModeDeltas, ctx->PersistModeDeltas, sizeof(out->ModeDeltas));
        memcpy(out->SegTreeProbs, ctx->PersistSegTreeProbs, sizeof(out->SegTreeProbs));
        memcpy(out->SegPredProbs, ctx->PersistSegPredProbs, sizeof(out->SegPredProbs));
        out->SegAbsDelta = ctx->PersistSegAbsDelta;
        memcpy(out->SegFeatureMask, ctx->PersistSegFeatureMask, sizeof(out->SegFeatureMask));
        memcpy(out->SegFeatureData, ctx->PersistSegFeatureData, sizeof(out->SegFeatureData));
    }

    /* 6.2.9 loop_filter_params() */
    out->LoopFilterLevel = (uint8_t)Vp9BrReadBits(&br, 6u);
    out->LoopFilterSharpness = (uint8_t)Vp9BrReadBits(&br, 3u);
    out->LoopFilterDeltaEnabled = Vp9BrReadBit(&br) != 0u;
    if (out->LoopFilterDeltaEnabled) {
        if (Vp9BrReadBit(&br) != 0u) { /* loop_filter_delta_update */
            for (uint32_t i = 0; i < 4u; ++i) {
                if (Vp9BrReadBit(&br) != 0u)
                    out->RefDeltas[i] = (int8_t)Vp9BrReadSigned(&br, 6u);
            }
            for (uint32_t i = 0; i < 2u; ++i) {
                if (Vp9BrReadBit(&br) != 0u)
                    out->ModeDeltas[i] = (int8_t)Vp9BrReadSigned(&br, 6u);
            }
        }
    }

    /* 6.2.10 quantization_params() */
    out->BaseQIdx = (uint8_t)Vp9BrReadBits(&br, 8u);
    out->DeltaQYDc = Vp9BrReadDeltaQ(&br);
    out->DeltaQUvDc = Vp9BrReadDeltaQ(&br);
    out->DeltaQUvAc = Vp9BrReadDeltaQ(&br);

    /* 6.2.11 segmentation_params() */
    out->SegEnabled = Vp9BrReadBit(&br) != 0u;
    if (out->SegEnabled) {
        out->SegUpdateMap = Vp9BrReadBit(&br) != 0u;
        if (out->SegUpdateMap) {
            for (uint32_t i = 0; i < 7u; ++i)
                out->SegTreeProbs[i] = Vp9BrReadBit(&br) ? (uint8_t)Vp9BrReadBits(&br, 8u) : 255u;
            out->SegTemporalUpdate = Vp9BrReadBit(&br) != 0u;
            for (uint32_t i = 0; i < 3u; ++i) {
                out->SegPredProbs[i] = (out->SegTemporalUpdate && Vp9BrReadBit(&br))
                    ? (uint8_t)Vp9BrReadBits(&br, 8u) : 255u;
            }
        }
        out->SegUpdateData = Vp9BrReadBit(&br) != 0u;
        if (out->SegUpdateData) {
            out->SegAbsDelta = Vp9BrReadBit(&br) != 0u;
            memset(out->SegFeatureMask, 0, sizeof(out->SegFeatureMask));
            memset(out->SegFeatureData, 0, sizeof(out->SegFeatureData));
            for (uint32_t i = 0; i < 8u; ++i) {
                if (Vp9BrReadBit(&br) != 0u) {
                    out->SegFeatureMask[i] |= (1u << AVD_VP9_SEG_FEAT_ALT_Q);
                    out->SegFeatureData[i][AVD_VP9_SEG_FEAT_ALT_Q] = (int16_t)Vp9BrReadSigned(&br, 8u);
                }
                if (Vp9BrReadBit(&br) != 0u) {
                    out->SegFeatureMask[i] |= (1u << AVD_VP9_SEG_FEAT_ALT_L);
                    out->SegFeatureData[i][AVD_VP9_SEG_FEAT_ALT_L] = (int16_t)Vp9BrReadSigned(&br, 6u);
                }
                if (Vp9BrReadBit(&br) != 0u) {
                    out->SegFeatureMask[i] |= (1u << AVD_VP9_SEG_FEAT_REF_FRAME);
                    out->SegFeatureData[i][AVD_VP9_SEG_FEAT_REF_FRAME] = (int16_t)Vp9BrReadBits(&br, 2u);
                }
                if (Vp9BrReadBit(&br) != 0u) {
                    out->SegFeatureMask[i] |= (1u << AVD_VP9_SEG_FEAT_SKIP);
                    out->SegFeatureData[i][AVD_VP9_SEG_FEAT_SKIP] = 0;
                }
            }
        }
    }

    /* 6.2.12 / 6.2.14 tile_info(): compute uncapped VP9 spec min/max tile_cols_log2
     * BEFORE reading bits so 8K (8129..8192) frames with tile_cols_log2 == 4 still
     * consume the trailing 0 stop bit (max_log2_cols == 5 for sb64_cols == 128). */
    uint32_t sb64_cols = (out->Width + 63u) >> 6;
    uint32_t sb64_rows = (out->Height + 63u) >> 6;
    uint32_t min_log2_cols = 0u;
    while ((64u << min_log2_cols) < sb64_cols)
        min_log2_cols++;
    uint32_t max_log2_cols = 1u;
    while ((sb64_cols >> max_log2_cols) >= 4u)
        max_log2_cols++;
    max_log2_cols--;

    uint32_t tile_cols_log2 = min_log2_cols;
    while (tile_cols_log2 < max_log2_cols) {
        if (Vp9BrReadBit(&br) != 0u)
            tile_cols_log2++;
        else
            break;
    }
    uint32_t tile_rows_log2 = Vp9BrReadBit(&br);
    if (tile_rows_log2 != 0u)
        tile_rows_log2 += Vp9BrReadBit(&br);
    if (br.Error || tile_cols_log2 > 4u || tile_rows_log2 > 2u ||
        (1u << tile_rows_log2) > sb64_rows)
        return false;
    out->TileColsLog2 = (uint8_t)tile_cols_log2;
    out->TileRowsLog2 = (uint8_t)tile_rows_log2;

    /* Compressed header size (first_partition_size) */
    out->CompressedHeaderSize = Vp9BrReadBits(&br, 16u);
    if (br.Error)
        return false;

    /* Byte-align to end of uncompressed header */
    size_t uncomp_bytes = (br.BitPos + 7u) >> 3;
    if (uncomp_bytes > size || out->CompressedHeaderSize > size - uncomp_bytes)
        return false;
    out->UncompressedHeaderSize = (uint32_t)uncomp_bytes;
    return true;
}

/* ---------------- Buffer Sizing & DPB Slot Helpers ---------------- */

bool AvdVp9CalcFrameLayout(uint32_t width, uint32_t height, uint32_t bit_depth,
                           AVD_VP9_FRAME_LAYOUT *out)
{
    if (!out || width < AVD_VP9_MIN_CODED_DIM || width > AVD_MAX_CODED_WIDTH ||
        height < AVD_VP9_MIN_CODED_DIM || height > AVD_MAX_CODED_HEIGHT ||
        (bit_depth != 8u && bit_depth != 10u))
        return false;
    memset(out, 0, sizeof(*out));

    uint32_t aw = AvdAlignUpU32(width, 64u);
    uint32_t ah = AvdAlignUpU32(height, 16u);
    uint32_t bpc = (bit_depth > 8u) ? 2u : 1u;

    out->CodedWidth = width;
    out->CodedHeight = height;
    out->AlignedWidth = aw;
    out->AlignedHeight = ah;
    out->BitDepth = bit_depth;
    out->YStride = AvdAlignUpU32(aw * bpc, 128u);
    out->YSize = out->YStride * ah;
    out->UvSize = out->YStride * (ah / 2u);
    out->LinearBufSize = AvdAlignUpU32(out->YSize + out->UvSize, 16384u);

    AvdCalcComp420(aw, ah, bit_depth, &out->Comp);
    out->CompSlotBufSize = AvdAlignUpU32(out->Comp.TotalSize, 16384u);
    return true;
}

bool AvdVp9CalcScratchLayout(uint32_t width, uint32_t height, uint32_t bit_depth,
                             AVD_VP9_SCRATCH_LAYOUT *out)
{
    if (!out || width < AVD_VP9_MIN_CODED_DIM || width > AVD_MAX_CODED_WIDTH ||
        height < AVD_VP9_MIN_CODED_DIM || height > AVD_MAX_CODED_HEIGHT ||
        (bit_depth != 8u && bit_depth != 10u))
        return false;
    memset(out, 0, sizeof(*out));

    uint32_t aw = AvdAlignUpU32(width, 64u);
    uint32_t ah = AvdAlignUpU32(height, 16u);
    uint32_t off = 0u;

    out->AlignedWidth = aw;
    out->AlignedHeight = ah;
    out->BitDepth = bit_depth;

    out->PipeStateOff = off;
    off = AvdAlignUpU32(off + 0x200u, 256u);

    out->ProbsOff = off;
    off = AvdAlignUpU32(off + (uint32_t)sizeof(AVD_VP9_AVD_PROBS), 256u);

    out->CountsOff = off;
    off = AvdAlignUpU32(off + (uint32_t)sizeof(AVD_VP9_AVD_COUNTS), 256u);

    uint32_t color_sz = ((aw + 15u) / 16u) * ((ah + 63u) / 64u) * 144u;
    out->ColorOff[0] = off;
    off = AvdAlignUpU32(off + color_sz, 256u);
    out->ColorOff[1] = off;
    off = AvdAlignUpU32(off + color_sz, 256u);

    uint32_t seg_a = ((aw + 7u) / 8u) * 24u;
    uint32_t seg_b = ((aw + 7u) / 8u) * ((ah + 7u) / 8u);
    uint32_t seg_sz = (seg_a > seg_b) ? seg_a : seg_b;
    out->SegOff = off;
    out->SegSize = seg_sz;
    off = AvdAlignUpU32(off + seg_sz, 256u);

    uint32_t ip_above_sz = ((aw + 15u) / 16u) * 4u * bit_depth + 15u * 128u;
    out->IpAboveOff = off;
    off = AvdAlignUpU32(off + ip_above_sz, 256u);

    uint32_t lf_above_sz = ((aw + 7u) / 8u) * 16u * bit_depth;
    out->LfAboveOff = off;
    off = AvdAlignUpU32(off + lf_above_sz, 256u);

    uint32_t lf_left_sz = ((ah + 7u) / 8u) * 16u * bit_depth;
    out->LfLeftOff = off;
    off = AvdAlignUpU32(off + lf_left_sz, 256u);

    uint32_t lf_left_info_sz = ((ah + 63u) / 64u) * 16u;
    out->LfLeftInfoOff = off;
    off = AvdAlignUpU32(off + lf_left_info_sz, 256u);

    uint32_t az_left_sz = bit_depth * 36u * ((ah + 7u) / 8u) +
                          bit_depth * 18u * ((ah + 15u) / 16u);
    out->AzLeftOff = off;
    off = AvdAlignUpU32(off + az_left_sz, 256u);

    uint32_t above_info_sz = ((aw + 63u) / 64u) * 288u + 15u * 128u;
    out->AboveInfoOff = off;
    off = AvdAlignUpU32(off + above_info_sz, 256u);

    out->TotalSize = AvdAlignUpU32(off + 256u, 16384u);
    return true;
}

bool AvdVp9SlotIsReferenced(const AVD_VP9_CTX *ctx, int32_t slot)
{
    if (!ctx || slot < 0 || slot >= (int32_t)AVD_VP9_MAX_DPB_SLOTS)
        return false;
    for (uint32_t i = 0; i < AVD_VP9_NUM_REF_FRAMES; ++i) {
        if (ctx->RefMap[i] == slot)
            return true;
    }
    return false;
}

int32_t AvdVp9PickFreeSlot(const AVD_VP9_CTX *ctx)
{
    if (!ctx)
        return -1;
    for (uint32_t s = 0; s < AVD_VP9_MAX_DPB_SLOTS; ++s) {
        if (!AvdVp9SlotIsReferenced(ctx, (int32_t)s))
            return (int32_t)s;
    }
    return 0;
}

void AvdVp9BindCompSlot(AVD_VP9_CTX *ctx, uint32_t slot, uint64_t comp_iova,
                        uint32_t width, uint32_t height, uint32_t bit_depth,
                        const AVD_COMP_LAYOUT *comp, void *user_cookie)
{
    if (!ctx || !comp || slot >= AVD_VP9_MAX_DPB_SLOTS)
        return;
    AVD_VP9_DPB_SLOT *s = &ctx->Dpb[slot];
    s->CodedWidth = width;
    s->CodedHeight = height;
    s->BitDepth = bit_depth;
    s->Comp = *comp;
    s->CompIova = comp_iova;
    s->UserCookie = user_cookie;
    s->Valid = (comp_iova != 0ULL);
}

/* ---------------- Boolean Entropy Decoder (VP9 Spec Section 9.2) ---------------- */

typedef struct _AVD_VP9_BOOL_DEC {
    const uint8_t *Buf;
    size_t         Size;
    size_t         BitPos;
    uint32_t       Range;
    uint32_t       Value;
    bool           Overrun;
} AVD_VP9_BOOL_DEC;

static uint32_t Vp9BdReadBool(AVD_VP9_BOOL_DEC *bd, uint32_t prob)
{
    uint32_t split = 1u + (((bd->Range - 1u) * prob) >> 8);
    uint32_t bit;

    if (bd->Value < split) {
        bd->Range = split;
        bit = 0u;
    } else {
        bd->Range -= split;
        bd->Value -= split;
        bit = 1u;
    }

    while (bd->Range < 128u) {
        bd->Range <<= 1;
        uint32_t next_bit = 0u;
        if (bd->BitPos < bd->Size * 8u) {
            next_bit = (uint32_t)((bd->Buf[bd->BitPos >> 3] >> (7u - (bd->BitPos & 7u))) & 1u);
        } else {
            bd->Overrun = true;
        }
        bd->BitPos++;
        bd->Value = (bd->Value << 1) | next_bit;
    }
    return bit;
}

static uint32_t Vp9BdReadLiteral(AVD_VP9_BOOL_DEC *bd, uint32_t nbits)
{
    uint32_t v = 0u;
    for (uint32_t i = 0; i < nbits; ++i)
        v = (v << 1) | Vp9BdReadBool(bd, 128u);
    return v;
}

static bool Vp9BdInit(AVD_VP9_BOOL_DEC *bd, const uint8_t *data, size_t size)
{
    memset(bd, 0, sizeof(*bd));
    if (!data || size == 0u)
        return false;
    bd->Buf = data;
    bd->Size = size;
    bd->Range = 255u;
    bd->Value = data[0];
    bd->BitPos = 8u;
    if (Vp9BdReadBool(bd, 128u) != 0u)
        return false; /* VP9 Spec 9.2.1 mandatory leading 0 marker bit */
    return true;
}

static uint32_t Vp9DecodeTermSubexp(AVD_VP9_BOOL_DEC *bd)
{
    if (Vp9BdReadLiteral(bd, 1u) == 0u)
        return Vp9BdReadLiteral(bd, 4u);
    if (Vp9BdReadLiteral(bd, 1u) == 0u)
        return Vp9BdReadLiteral(bd, 4u) + 16u;
    if (Vp9BdReadLiteral(bd, 1u) == 0u)
        return Vp9BdReadLiteral(bd, 5u) + 32u;
    uint32_t v = Vp9BdReadLiteral(bd, 7u);
    if (v < 65u)
        return v + 64u;
    uint32_t bit = Vp9BdReadLiteral(bd, 1u);
    return (v << 1) - 1u + bit;
}

static uint32_t Vp9InvMapDelta(uint32_t idx)
{
    if (idx < 20u)
        return 7u + 13u * idx;
    if (idx >= 254u)
        return 0u;
    uint32_t rem = idx - 20u;
    if (rem < 6u)
        return rem + 1u;
    uint32_t block = (rem - 6u) / 12u;
    uint32_t off = (rem - 6u) % 12u;
    return 8u + block * 13u + off;
}

static uint32_t Vp9InvRecenterNonneg(uint32_t v, uint32_t m)
{
    if (v > 2u * m)
        return v;
    if ((v & 1u) != 0u)
        return m - ((v + 1u) >> 1);
    return m + (v >> 1);
}

static uint8_t Vp9InvRemapProb(uint32_t delta_prob, uint8_t prob)
{
    uint32_t m = (uint32_t)prob - 1u;
    uint32_t v = Vp9InvMapDelta(delta_prob);
    uint32_t out;
    if ((m << 1) <= 255u)
        out = 1u + Vp9InvRecenterNonneg(v, m);
    else
        out = 255u - Vp9InvRecenterNonneg(v, 254u - m);
    if (out < 1u) out = 1u;
    if (out > 255u) out = 255u;
    return (uint8_t)out;
}

static inline void Vp9DiffUpdateProb(AVD_VP9_BOOL_DEC *bd, uint8_t *prob)
{
    if (Vp9BdReadBool(bd, 252u) != 0u) {
        uint32_t delta = Vp9DecodeTermSubexp(bd);
        *prob = Vp9InvRemapProb(delta, *prob);
    }
}

static inline void Vp9UpdateMvProb(AVD_VP9_BOOL_DEC *bd, uint8_t *prob)
{
    if (Vp9BdReadBool(bd, 252u) != 0u)
        *prob = (uint8_t)((Vp9BdReadLiteral(bd, 7u) << 1) | 1u);
}

/* ---------------- Compressed Header & 1905B Probs Packer (VP9 Spec 6.3) ---------------- */

static void Vp9PackAvdProbs(AVD_VP9_AVD_PROBS *dst, const AVD_VP9_FRAME_CTX *probs,
                            const AVD_VP9_FRAME_HDR *hdr, bool frame_is_intra)
{
    memset(dst, 0, sizeof(*dst));

    memcpy(dst->SegTreeProbs, hdr->SegTreeProbs, sizeof(dst->SegTreeProbs));
    if (hdr->SegEnabled && hdr->SegTemporalUpdate)
        memcpy(dst->SegPredProbs, hdr->SegPredProbs, sizeof(dst->SegPredProbs));
    else
        memset(dst->SegPredProbs, 255, sizeof(dst->SegPredProbs));

    memcpy(dst->Tx8, probs->Tx8, sizeof(dst->Tx8));
    memcpy(dst->Tx16, probs->Tx16, sizeof(dst->Tx16));
    memcpy(dst->Tx32, probs->Tx32, sizeof(dst->Tx32));

    uint32_t pos = 0u;
    for (uint32_t t = 0; t < 4u; ++t) {
        for (uint32_t pl = 0; pl < 2u; ++pl) {
            for (uint32_t r = 0; r < 2u; ++r) {
                for (uint32_t b = 0; b < 6u; ++b) {
                    uint32_t max_ctx = (b == 0u) ? 3u : 6u;
                    for (uint32_t c = 0; c < max_ctx; ++c) {
                        dst->Coef[pos++] = probs->Coef[t][pl][r][b][c][0];
                        dst->Coef[pos++] = probs->Coef[t][pl][r][b][c][1];
                        dst->Coef[pos++] = probs->Coef[t][pl][r][b][c][2];
                    }
                }
            }
        }
    }

    memcpy(dst->Skip, probs->Skip, sizeof(dst->Skip));
    memcpy(dst->InterMode, probs->InterMode, sizeof(dst->InterMode));
    memcpy(dst->InterpFilter, probs->InterpFilter, sizeof(dst->InterpFilter));
    memcpy(dst->IsInter, probs->IsInter, sizeof(dst->IsInter));
    memcpy(dst->CompMode, probs->CompMode, sizeof(dst->CompMode));
    memcpy(dst->SingleRef, probs->SingleRef, sizeof(dst->SingleRef));
    memcpy(dst->CompRef, probs->CompRef, sizeof(dst->CompRef));
    memcpy(dst->YMode, probs->YMode, sizeof(dst->YMode));

    memcpy(dst->UvMode, frame_is_intra ? kVp9KfUvModeProbs : probs->UvMode, sizeof(dst->UvMode));
    memcpy(dst->Partition, frame_is_intra ? kVp9KfPartitionProbs : probs->Partition,
           sizeof(dst->Partition));

    memcpy(dst->MvJoint, probs->MvJoint, sizeof(dst->MvJoint));
    for (uint32_t i = 0; i < 2u; ++i) {
        dst->MvComp[i].Sign = probs->MvSign[i];
        memcpy(dst->MvComp[i].Classes, probs->MvClasses[i], sizeof(dst->MvComp[i].Classes));
        dst->MvComp[i].Class0Bit = probs->MvClass0Bit[i];
        memcpy(dst->MvComp[i].Bits, probs->MvBits[i], sizeof(dst->MvComp[i].Bits));
        memcpy(dst->MvFr[i].Class0Fr, probs->MvClass0Fr[i], sizeof(dst->MvFr[i].Class0Fr));
        memcpy(dst->MvFr[i].Fr, probs->MvFr[i], sizeof(dst->MvFr[i].Fr));
        dst->MvHp[i].Class0Hp = probs->MvClass0Hp[i];
        dst->MvHp[i].Hp = probs->MvHp[i];
    }
}

bool AvdVp9PrepareProbs(AVD_VP9_CTX *ctx, const AVD_VP9_FRAME_HDR *hdr,
                        const uint8_t *comp_hdr, size_t comp_hdr_size,
                        AVD_VP9_AVD_PROBS *out_probs,
                        uint8_t *out_tx_mode, uint8_t *out_ref_mode,
                        uint8_t *out_active_ctx)
{
    if (!ctx || !hdr || !out_probs || !out_tx_mode || !out_ref_mode || !out_active_ctx)
        return false;

    bool key_frame = (hdr->FrameType == 0u);
    bool intra_only = hdr->IntraOnly;
    bool frame_is_intra = key_frame || intra_only;
    bool err_res = hdr->ErrorResilientMode;
    uint8_t active_ctx = (uint8_t)(hdr->FrameContextIdx & 3u);

    if (!ctx->CtxInitialized) {
        for (uint32_t i = 0; i < 4u; ++i)
            Vp9ResetFrameCtxDefaults(&ctx->FrameCtx[i]);
        ctx->CtxInitialized = true;
    }

    /* VP9 Spec 6.1.2 / 6.2 (matching v4l2_vp9_reset_frame_ctx):
     * Apply reset_frame_context to FrameCtx[], switch active_ctx to 0 on intra/error-resilient,
     * and ALWAYS load WorkProbs from FrameCtx[active_ctx] so intra_only frames with
     * reset_frame_context in {0, 1} (or 2 with FrameContextIdx != 0) preserve context 0! */
    if (frame_is_intra || err_res) {
        if (key_frame || err_res || hdr->ResetFrameContext == 3u) {
            for (uint32_t i = 0; i < 4u; ++i)
                Vp9ResetFrameCtxDefaults(&ctx->FrameCtx[i]);
        } else if (hdr->ResetFrameContext == 2u) {
            Vp9ResetFrameCtxDefaults(&ctx->FrameCtx[active_ctx]);
        }
        active_ctx = 0u;
    }
    ctx->WorkProbs = ctx->FrameCtx[active_ctx];

    AVD_VP9_FRAME_CTX *p = &ctx->WorkProbs;
    uint8_t tx_mode = AVD_VP9_TX_ONLY_4X4;
    uint8_t ref_mode = AVD_VP9_REF_SINGLE;

    if (comp_hdr_size > 0u) {
        AVD_VP9_BOOL_DEC bd;
        if (!Vp9BdInit(&bd, comp_hdr, comp_hdr_size))
            return false;

        bool lossless = (hdr->BaseQIdx == 0u) &&
                        (hdr->DeltaQYDc == 0) &&
                        (hdr->DeltaQUvDc == 0) &&
                        (hdr->DeltaQUvAc == 0);
        if (lossless) {
            tx_mode = AVD_VP9_TX_ONLY_4X4;
        } else {
            tx_mode = (uint8_t)Vp9BdReadLiteral(&bd, 2u);
            if (tx_mode == AVD_VP9_TX_ALLOW_32X32)
                tx_mode = (uint8_t)(tx_mode + Vp9BdReadLiteral(&bd, 1u));
        }

        if (tx_mode == AVD_VP9_TX_MODE_SELECT) {
            for (uint32_t i = 0; i < 2u; ++i)
                Vp9DiffUpdateProb(&bd, &p->Tx8[i][0]);
            for (uint32_t i = 0; i < 2u; ++i)
                for (uint32_t j = 0; j < 2u; ++j)
                    Vp9DiffUpdateProb(&bd, &p->Tx16[i][j]);
            for (uint32_t i = 0; i < 2u; ++i)
                for (uint32_t j = 0; j < 3u; ++j)
                    Vp9DiffUpdateProb(&bd, &p->Tx32[i][j]);
        }

        uint8_t max_tx = (tx_mode > 3u) ? 3u : tx_mode;
        for (uint8_t t = 0; t <= max_tx; ++t) {
            if (Vp9BdReadLiteral(&bd, 1u) != 0u) {
                for (uint32_t pl = 0; pl < 2u; ++pl) {
                    for (uint32_t r = 0; r < 2u; ++r) {
                        for (uint32_t b = 0; b < 6u; ++b) {
                            uint32_t max_ctx = (b == 0u) ? 3u : 6u;
                            for (uint32_t c = 0; c < max_ctx; ++c) {
                                for (uint32_t k = 0; k < 3u; ++k)
                                    Vp9DiffUpdateProb(&bd, &p->Coef[t][pl][r][b][c][k]);
                            }
                        }
                    }
                }
            }
        }

        for (uint32_t i = 0; i < 3u; ++i)
            Vp9DiffUpdateProb(&bd, &p->Skip[i]);

        if (!frame_is_intra) {
            for (uint32_t i = 0; i < 7u; ++i)
                for (uint32_t j = 0; j < 3u; ++j)
                    Vp9DiffUpdateProb(&bd, &p->InterMode[i][j]);

            if (hdr->InterpFilter == AVD_VP9_INTERP_SWITCHABLE) {
                for (uint32_t i = 0; i < 4u; ++i)
                    for (uint32_t j = 0; j < 2u; ++j)
                        Vp9DiffUpdateProb(&bd, &p->InterpFilter[i][j]);
            }

            for (uint32_t i = 0; i < 4u; ++i)
                Vp9DiffUpdateProb(&bd, &p->IsInter[i]);

            bool compound_allowed =
                (hdr->RefFrameSignBias[1] != hdr->RefFrameSignBias[2]) ||
                (hdr->RefFrameSignBias[1] != hdr->RefFrameSignBias[3]);
            if (compound_allowed) {
                if (Vp9BdReadLiteral(&bd, 1u) != 0u) {
                    ref_mode = Vp9BdReadLiteral(&bd, 1u) ? AVD_VP9_REF_SELECT
                                                         : AVD_VP9_REF_COMPOUND;
                } else {
                    ref_mode = AVD_VP9_REF_SINGLE;
                }
            } else {
                ref_mode = AVD_VP9_REF_SINGLE;
            }

            if (ref_mode == AVD_VP9_REF_SELECT) {
                for (uint32_t i = 0; i < 5u; ++i)
                    Vp9DiffUpdateProb(&bd, &p->CompMode[i]);
            }
            if (ref_mode != AVD_VP9_REF_COMPOUND) {
                for (uint32_t i = 0; i < 5u; ++i) {
                    Vp9DiffUpdateProb(&bd, &p->SingleRef[i][0]);
                    Vp9DiffUpdateProb(&bd, &p->SingleRef[i][1]);
                }
            }
            if (ref_mode != AVD_VP9_REF_SINGLE) {
                for (uint32_t i = 0; i < 5u; ++i)
                    Vp9DiffUpdateProb(&bd, &p->CompRef[i]);
            }

            for (uint32_t i = 0; i < 4u; ++i)
                for (uint32_t j = 0; j < 9u; ++j)
                    Vp9DiffUpdateProb(&bd, &p->YMode[i][j]);

            for (uint32_t i = 0; i < 16u; ++i)
                for (uint32_t j = 0; j < 3u; ++j)
                    Vp9DiffUpdateProb(&bd, &p->Partition[i][j]);

            for (uint32_t j = 0; j < 3u; ++j)
                Vp9UpdateMvProb(&bd, &p->MvJoint[j]);
            for (uint32_t i = 0; i < 2u; ++i) {
                Vp9UpdateMvProb(&bd, &p->MvSign[i]);
                for (uint32_t j = 0; j < 10u; ++j)
                    Vp9UpdateMvProb(&bd, &p->MvClasses[i][j]);
                Vp9UpdateMvProb(&bd, &p->MvClass0Bit[i]);
                for (uint32_t j = 0; j < 10u; ++j)
                    Vp9UpdateMvProb(&bd, &p->MvBits[i][j]);
            }
            for (uint32_t i = 0; i < 2u; ++i) {
                for (uint32_t j = 0; j < 2u; ++j)
                    for (uint32_t k = 0; k < 3u; ++k)
                        Vp9UpdateMvProb(&bd, &p->MvClass0Fr[i][j][k]);
                for (uint32_t k = 0; k < 3u; ++k)
                    Vp9UpdateMvProb(&bd, &p->MvFr[i][k]);
            }
            if (hdr->AllowHighPrecisionMv) {
                for (uint32_t i = 0; i < 2u; ++i) {
                    Vp9UpdateMvProb(&bd, &p->MvClass0Hp[i]);
                    Vp9UpdateMvProb(&bd, &p->MvHp[i]);
                }
            }
        }
    }

    Vp9PackAvdProbs(out_probs, p, hdr, frame_is_intra);
    *out_tx_mode = tx_mode;
    *out_ref_mode = ref_mode;
    *out_active_ctx = active_ctx;
    return true;
}

/* ---------------- Backward Probability Adaptation (VP9 Spec 6.1.2 & 8.4) ---------------- */

static inline uint8_t Vp9MergeProb(uint8_t pre_prob, uint32_t ct0, uint32_t ct1,
                                   uint32_t count_sat, uint32_t max_uf)
{
    uint64_t den = (uint64_t)ct0 + (uint64_t)ct1;
    uint32_t prob;
    if (den == 0ULL) {
        prob = 128u;
    } else {
        uint64_t p = ((uint64_t)ct0 * 256ULL + (den >> 1)) / den;
        if (p < 1ULL) p = 1ULL;
        if (p > 255ULL) p = 255ULL;
        prob = (uint32_t)p;
    }
    uint32_t count = (den > (uint64_t)count_sat) ? count_sat : (uint32_t)den;
    uint32_t factor = (max_uf * count) / count_sat;
    uint32_t out = ((uint32_t)pre_prob * (256u - factor) + prob * factor + 128u) >> 8;
    return (uint8_t)out;
}

static uint32_t Vp9AdaptTreeNode(const int8_t *tree, int node, uint8_t *probs,
                                 const uint32_t *counts, uint32_t count_sat, uint32_t max_uf)
{
    int8_t left = tree[node];
    int8_t right = tree[node + 1];
    uint32_t ct0 = (left <= 0)
        ? counts[-left]
        : Vp9AdaptTreeNode(tree, left, probs, counts, count_sat, max_uf);
    uint32_t ct1 = (right <= 0)
        ? counts[-right]
        : Vp9AdaptTreeNode(tree, right, probs, counts, count_sat, max_uf);
    probs[node >> 1] = Vp9MergeProb(probs[node >> 1], ct0, ct1, count_sat, max_uf);
    return ct0 + ct1;
}

static inline void Vp9AdaptTree(const int8_t *tree, uint8_t *probs, const uint32_t *counts)
{
    (void)Vp9AdaptTreeNode(tree, 0, probs, counts, 20u, 128u);
}

static inline void Vp9AdaptBinary(uint8_t *prob, const uint32_t counts[2])
{
    *prob = Vp9MergeProb(*prob, counts[0], counts[1], 20u, 128u);
}

static void Vp9AdaptCoefProbs(AVD_VP9_FRAME_CTX *probs, const AVD_VP9_AVD_COUNTS *cnts,
                              bool prev_was_key, bool frame_is_intra)
{
    uint32_t max_uf = (!frame_is_intra && prev_was_key) ? 128u : 112u;
    uint32_t idx = 0u;

    for (uint32_t t = 0; t < 4u; ++t) {
        for (uint32_t pl = 0; pl < 2u; ++pl) {
            for (uint32_t r = 0; r < 2u; ++r) {
                for (uint32_t b = 0; b < 6u; ++b) {
                    uint32_t max_ctx = (b == 0u) ? 3u : 6u;
                    for (uint32_t c = 0; c < max_ctx; ++c) {
                        uint8_t *p = probs->Coef[t][pl][r][b][c];
                        const uint32_t *rc = &cnts->RefCnt[idx * 4u];
                        uint32_t eob_total = cnts->Eob0[idx];
                        uint32_t eob_taken = rc[3];
                        uint32_t more_ct = (eob_total >= eob_taken) ? (eob_total - eob_taken) : 0u;

                        p[0] = Vp9MergeProb(p[0], eob_taken, more_ct, 24u, max_uf);
                        p[1] = Vp9MergeProb(p[1], rc[0], rc[1] + rc[2], 24u, max_uf);
                        p[2] = Vp9MergeProb(p[2], rc[1], rc[2], 24u, max_uf);
                        idx++;
                    }
                }
            }
        }
    }
}

static void Vp9AdaptNonCoefProbs(AVD_VP9_FRAME_CTX *probs, const AVD_VP9_AVD_COUNTS *cnts,
                                 uint8_t ref_mode, uint8_t interp_filter,
                                 uint8_t tx_mode, bool high_prec_mv)
{
    if (tx_mode == AVD_VP9_TX_MODE_SELECT) {
        for (uint32_t i = 0; i < 2u; ++i) {
            Vp9AdaptTree(kVp9Tree2, probs->Tx8[i], cnts->Tx8p[i]);
            Vp9AdaptTree(kVp9Tree3, probs->Tx16[i], cnts->Tx16p[i]);
            Vp9AdaptTree(kVp9Tree4, probs->Tx32[i], cnts->Tx32p[i]);
        }
    }

    for (uint32_t i = 0; i < 3u; ++i)
        Vp9AdaptBinary(&probs->Skip[i], cnts->Skip[i]);

    for (uint32_t i = 0; i < 7u; ++i)
        Vp9AdaptTree(kVp9TreeInterMode, probs->InterMode[i], cnts->MvMode[i]);

    if (interp_filter == AVD_VP9_INTERP_SWITCHABLE) {
        for (uint32_t i = 0; i < 4u; ++i)
            Vp9AdaptTree(kVp9Tree3, probs->InterpFilter[i], cnts->Filter[i]);
    }

    for (uint32_t i = 0; i < 4u; ++i)
        Vp9AdaptBinary(&probs->IsInter[i], cnts->IntraInter[i]);

    if (ref_mode == AVD_VP9_REF_SELECT) {
        for (uint32_t i = 0; i < 5u; ++i)
            Vp9AdaptBinary(&probs->CompMode[i], cnts->Comp[i]);
    }
    if (ref_mode != AVD_VP9_REF_COMPOUND) {
        for (uint32_t i = 0; i < 5u; ++i) {
            Vp9AdaptBinary(&probs->SingleRef[i][0], cnts->SingleRef[i][0]);
            Vp9AdaptBinary(&probs->SingleRef[i][1], cnts->SingleRef[i][1]);
        }
    }
    if (ref_mode != AVD_VP9_REF_SINGLE) {
        for (uint32_t i = 0; i < 5u; ++i)
            Vp9AdaptBinary(&probs->CompRef[i], cnts->CompRef[i]);
    }

    for (uint32_t i = 0; i < 4u; ++i)
        Vp9AdaptTree(kVp9TreeIntraMode, probs->YMode[i], cnts->YMode[i]);

    for (uint32_t i = 0; i < 10u; ++i)
        Vp9AdaptTree(kVp9TreeIntraMode, probs->UvMode[i], cnts->UvMode[i]);

    for (uint32_t i = 0; i < 16u; ++i)
        Vp9AdaptTree(kVp9Tree4, probs->Partition[i], cnts->Partition[i]);

    Vp9AdaptTree(kVp9Tree4, probs->MvJoint, cnts->MvJoint);
    for (uint32_t i = 0; i < 2u; ++i) {
        Vp9AdaptBinary(&probs->MvSign[i], cnts->MvComp[i].Sign);
        Vp9AdaptTree(kVp9TreeMvClass, probs->MvClasses[i], cnts->MvComp[i].Classes);
        Vp9AdaptBinary(&probs->MvClass0Bit[i], cnts->MvComp[i].Class0);
        for (uint32_t j = 0; j < 10u; ++j)
            Vp9AdaptBinary(&probs->MvBits[i][j], cnts->MvComp[i].Bits[j]);
        for (uint32_t j = 0; j < 2u; ++j)
            Vp9AdaptTree(kVp9Tree4, probs->MvClass0Fr[i][j], cnts->MvFr[i].Class0Fr[j]);
        Vp9AdaptTree(kVp9Tree4, probs->MvFr[i], cnts->MvFr[i].Fr);
        if (high_prec_mv) {
            Vp9AdaptBinary(&probs->MvClass0Hp[i], cnts->MvHp[i].Class0Hp);
            Vp9AdaptBinary(&probs->MvHp[i], cnts->MvHp[i].Hp);
        }
    }
}

/* ---------------- Hardware Instruction Builder (APPLE_AVD_CODEC_VP9) ---------------- */

bool AvdVp9BuildProgram(const AVD_VP9_CTX *ctx, const AVD_VP9_FRAME_HDR *hdr,
                        int32_t curr_slot, uint8_t tx_mode, uint8_t ref_mode,
                        uint64_t scratch_iova, const AVD_VP9_SCRATCH_LAYOUT *slay,
                        uint64_t linear_y_iova, uint64_t linear_uv_iova, uint32_t linear_stride,
                        const uint8_t *frame_cpu, size_t frame_size, uint64_t frame_iova,
                        bool *out_seg_reset, AVD_PROG_BUILDER *pb, uint32_t *out_pp_kicks)
{
    if (!ctx || !hdr || !slay || !frame_cpu || !pb || hdr->ShowExistingFrame ||
        curr_slot < 0 || curr_slot >= (int32_t)AVD_VP9_MAX_DPB_SLOTS ||
        !ctx->Dpb[curr_slot].Valid)
        return false;

    uint32_t coded_w = hdr->Width;
    uint32_t coded_h = hdr->Height;
    uint32_t bit_depth = hdr->BitDepth;
    if (coded_w < AVD_VP9_MIN_CODED_DIM || coded_w > AVD_MAX_CODED_WIDTH ||
        coded_h < AVD_VP9_MIN_CODED_DIM || coded_h > AVD_MAX_CODED_HEIGHT)
        return false;
    if ((uint64_t)hdr->UncompressedHeaderSize + (uint64_t)hdr->CompressedHeaderSize > frame_size)
        return false;

    const AVD_VP9_DPB_SLOT *dst = &ctx->Dpb[curr_slot];
    bool key_frame = (hdr->FrameType == 0u);
    bool intra_only = hdr->IntraOnly;
    bool is_intra = key_frame || intra_only;

    const AVD_VP9_DPB_SLOT *refs[3] = { dst, dst, dst };
    if (!is_intra) {
        for (uint32_t i = 0; i < 3u; ++i) {
            int32_t rslot = ctx->RefMap[hdr->RefFrameIdx[i]];
            if (rslot < 0 || rslot >= (int32_t)AVD_VP9_MAX_DPB_SLOTS || !ctx->Dpb[rslot].Valid)
                return false;
            const AVD_VP9_DPB_SLOT *r = &ctx->Dpb[rslot];
            uint64_t rw = r->CodedWidth;
            uint64_t rh = r->CodedHeight;
            /* Enforce VP9 reference bit-depth match and [1/2, 16] scale-ratio bounds. */
            if (r->BitDepth != bit_depth || rw == 0ULL || rh == 0ULL ||
                2ULL * (uint64_t)coded_w < rw || (uint64_t)coded_w > 16ULL * rw ||
                2ULL * (uint64_t)coded_h < rh || (uint64_t)coded_h > 16ULL * rh)
                return false;
            refs[i] = r;
        }
    }

    bool use_prev_mv = !hdr->ErrorResilientMode && !is_intra &&
                       ctx->LastValid && ctx->LastShowFrame &&
                       !ctx->LastKeyFrame && !ctx->LastIntraOnly &&
                       ctx->LastW == coded_w && ctx->LastH == coded_h;

    bool seg_en = hdr->SegEnabled;
    bool seg_map_invalid = key_frame || intra_only || hdr->ErrorResilientMode ||
                           !ctx->LastValid || ctx->PendingSegReset ||
                           ctx->LastW != coded_w || ctx->LastH != coded_h;
    bool seg_reset = seg_en && seg_map_invalid;
    if (out_seg_reset)
        *out_seg_reset = seg_reset;

    uint32_t slot1 = (refs[1] == refs[0]) ? 1u : 2u;
    uint32_t slot2 = (refs[2] == refs[0]) ? 1u : ((refs[2] == refs[1]) ? 2u : 3u);
    uint32_t flags1 = 1u; /* LAST slot = 1 */
    if (hdr->RefFrameSignBias[1] != 0u) flags1 |= (1u << 3);
    flags1 |= slot1 << 4;
    if (hdr->RefFrameSignBias[2] != 0u) flags1 |= (1u << 7);
    flags1 |= slot2 << 8;
    if (hdr->RefFrameSignBias[3] != 0u) flags1 |= (1u << 11);
    flags1 |= ((uint32_t)ref_mode & 3u) << 12;
    if (hdr->FrameParallelDecodingMode) flags1 |= (1u << 14);
    if (hdr->RefreshFrameContext)       flags1 |= (1u << 15);
    flags1 |= ((uint32_t)hdr->InterpFilter & 7u) << 16;
    if (hdr->AllowHighPrecisionMv)      flags1 |= (1u << 19);
    if (hdr->ErrorResilientMode)        flags1 |= (1u << 20);
    if (use_prev_mv)                    flags1 |= (1u << 21);
    if (seg_en && hdr->SegAbsDelta)     flags1 |= (1u << 22);
    if (seg_en && hdr->SegUpdateMap && hdr->SegTemporalUpdate)
        flags1 |= (1u << 23);
    if (seg_en && hdr->SegUpdateMap)    flags1 |= (1u << 24);
    if (seg_en)                         flags1 |= (1u << 25);
    if (seg_reset)                      flags1 |= (1u << 26);

    uint32_t dim = AVD_HDR_HEIGHT(coded_h - 1u) | AVD_HDR_WIDTH(coded_w - 1u);

    /* Word 0: Leading AVD_OP_EXEC (REV3 vs REV4 from HwVersion) */
    AvdProgPush(pb, AVD_OP_EXEC | AvdExecStartFlag(ctx->HwVersion) | AVD_OP_EXEC_FIFO_IDX(0u));

    /* Picture Header (matches Linux avd-vp9.c & Mesa aurora_video.c) */
    AvdProgPush(pb, AVD_OP_HDR | AVD_OP_HDR_FLAG_DECOMP(1u) |
                AVD_OP_HDR_FLAG_INTRA(is_intra) | AVD_OP_HDR_CONST |
                AVD_OP_HDR_FLAG_PIPE_STATE(1u));
    AvdProgPush(pb, AVD_HDR_CODEC_MODE(APPLE_AVD_CODEC_VP9));
    AvdProgPush(pb, dim);
    AvdProgPush(pb, 0u);
    AvdProgPush(pb, dim);
    AvdProgPush(pb, AVD_HDR_COMMON_CHROMA_FORMAT(1u) |
                    AVD_HDR_COMMON_BIT_DEPTH_C(hdr->Profile) |
                    AVD_HDR_COMMON_BIT_DEPTH_L(bit_depth - 8u) |
                    AVD_HDR_COMMON_LUMA_CBS(3u) |
                    AVD_HDR_COMMON_LUMA_TBS((tx_mode < 3u) ? tx_mode : 3u) |
                    AVD_HDR_COMMON_FLAG0(tx_mode == AVD_VP9_TX_MODE_SELECT));
    AvdProgPush(pb, flags1);

    /* 8 segment feature words (must be zero when segmentation is disabled) */
    for (uint32_t s = 0; s < 8u; ++s) {
        if (!seg_en) {
            AvdProgPush(pb, 0u);
            continue;
        }
        uint8_t mask = hdr->SegFeatureMask[s];
        uint32_t fval = 0u;
        if ((mask & (1u << AVD_VP9_SEG_FEAT_ALT_Q)) != 0u)
            fval |= (1u << 21);
        fval |= ((uint32_t)(int32_t)hdr->SegFeatureData[s][AVD_VP9_SEG_FEAT_ALT_Q] & 0x1ffu) << 12;
        if ((mask & (1u << AVD_VP9_SEG_FEAT_ALT_L)) != 0u)
            fval |= (1u << 11);
        fval |= ((uint32_t)(int32_t)hdr->SegFeatureData[s][AVD_VP9_SEG_FEAT_ALT_L] & 0x7fu) << 4;
        if ((mask & (1u << AVD_VP9_SEG_FEAT_REF_FRAME)) != 0u)
            fval |= (1u << 3);
        fval |= ((uint32_t)(int32_t)hdr->SegFeatureData[s][AVD_VP9_SEG_FEAT_REF_FRAME] & 0x03u) << 1;
        if ((mask & (1u << AVD_VP9_SEG_FEAT_SKIP)) != 0u)
            fval |= 1u;
        AvdProgPush(pb, fval);
    }

    AvdProgPush(pb, AVD_HDR_FEAT_VP9);
    AvdProgPush(pb, 0u);
    AvdProgPush(pb, 0u);

    /* Entropy, above, segment, and double-buffered temporal MV (color) scratch pointers */
    AvdProgPushAddr(pb, scratch_iova + slay->CountsOff);
    AvdProgPushAddr(pb, scratch_iova + slay->ProbsOff);
    AvdProgPushAddr(pb, scratch_iova + slay->AboveInfoOff);
    AvdProgPushAddr(pb, scratch_iova + slay->SegOff);
    AvdProgPushAddr(pb, scratch_iova + slay->SegOff);

    uint64_t color_cur = scratch_iova + slay->ColorOff[ctx->ColorIdx & 1u];
    uint64_t color_prev = scratch_iova + slay->ColorOff[ctx->LastColorIdx & 1u];
    AvdProgPushAddr(pb, color_cur);
    AvdProgPushAddr(pb, use_prev_mv ? color_prev : color_cur);

    /* Quantization & loop filter parameters */
    AvdProgPush(pb, (((uint32_t)hdr->BaseQIdx & 0xffu) << 15) |
                    (((uint32_t)(int32_t)hdr->DeltaQYDc & 0x1fu) << 10) |
                    (((uint32_t)(int32_t)hdr->DeltaQUvDc & 0x1fu) << 5) |
                    ((uint32_t)(int32_t)hdr->DeltaQUvAc & 0x1fu));

    uint32_t lf1 = ((uint32_t)hdr->LoopFilterSharpness & 0x0fu) << 28;
    uint32_t lf2 = ((uint32_t)hdr->LoopFilterLevel & 0x3fu) << 14;
    if (hdr->LoopFilterDeltaEnabled) {
        lf1 |= (((uint32_t)(int32_t)hdr->RefDeltas[0] & 0x7fu) << 21) |
               (((uint32_t)(int32_t)hdr->RefDeltas[1] & 0x7fu) << 14) |
               (((uint32_t)(int32_t)hdr->RefDeltas[2] & 0x7fu) << 7) |
               ((uint32_t)(int32_t)hdr->RefDeltas[3] & 0x7fu);
        lf2 |= (((uint32_t)(int32_t)hdr->ModeDeltas[0] & 0x7fu) << 7) |
               ((uint32_t)(int32_t)hdr->ModeDeltas[1] & 0x7fu);
    }
    AvdProgPush(pb, lf1);
    AvdProgPush(pb, lf2);
    AvdProgPush(pb, 0u);
    AvdProgPush(pb, 0u);

    /* Pipe state & spatial scratch pointers */
    AvdProgPushAddr(pb, scratch_iova + slay->PipeStateOff);
    AvdProgPushAddr(pb, scratch_iova + slay->IpAboveOff);
    AvdProgPushAddr(pb, scratch_iova + slay->LfAboveOff);
    AvdProgPushAddr(pb, 0ULL);
    AvdProgPushAddr(pb, scratch_iova + slay->LfLeftOff);
    AvdProgPushAddr(pb, scratch_iova + slay->LfLeftInfoOff);
    AvdProgPushAddr(pb, scratch_iova + slay->AzLeftOff);
    AvdProgPush(pb, 0u);

    /* Destination compressed reference tiles + decoupled shared linear Y/UV output */
    AvdProgPushComp(pb, dst->CompIova, dst->Comp.Offsets);
    AvdProgPushAddr(pb, 0ULL);
    AvdProgPushAddr(pb, linear_y_iova);
    AvdProgPush(pb, linear_stride);
    AvdProgPushAddr(pb, linear_uv_iova);
    AvdProgPush(pb, linear_stride);
    AvdProgPush(pb, 0u);
    AvdProgPush(pb, dim);

    /* Inter reference frames: yscale in [31:16], xscale in [15:0] (AVD_HDR_HEIGHT(yscale) | AVD_HDR_WIDTH(xscale)) */
    if (!is_intra) {
        AvdProgPush(pb, 0u);
        AvdProgPush(pb, 0u);
        AvdProgPush(pb, 0u);
        for (uint32_t i = 0; i < 3u; ++i) {
            uint32_t rw = refs[i]->CodedWidth;
            uint32_t rh = refs[i]->CodedHeight;
            uint32_t xscale = (rw << 14) / coded_w;
            uint32_t yscale = (rh << 14) / coded_h;
            AvdProgPush(pb, AVD_REF_FLAG_CONST);
            AvdProgPush(pb, AVD_HDR_HEIGHT(rh - 1u) | AVD_HDR_WIDTH(rw - 1u));
            AvdProgPush(pb, AVD_HDR_HEIGHT(yscale) | AVD_HDR_WIDTH(xscale));
            AvdProgPushComp(pb, refs[i]->CompIova, refs[i]->Comp.Offsets);
        }
    }

    /* Tile segments (4-byte BE size prefix before every tile except the last). */
    uint32_t log2_rows = hdr->TileRowsLog2;
    uint32_t log2_cols = hdr->TileColsLog2;
    uint32_t num_tile_rows = 1u << log2_rows;
    uint32_t num_tile_cols = 1u << log2_cols;
    uint32_t sb64_cols = (coded_w + 63u) >> 6;
    uint32_t sb64_rows = (coded_h + 63u) >> 6;

    /* Identify the last non-empty tile so AVD_OP_EXEC_FLAG_END is exact even on small frames. */
    uint32_t last_r = 0u, last_c = 0u;
    bool have_any = false;
    for (uint32_t row = 0; row < num_tile_rows; ++row) {
        uint32_t y0 = (row * sb64_rows) >> log2_rows;
        uint32_t y1 = ((row + 1u) * sb64_rows) >> log2_rows;
        if (y1 <= y0)
            continue;
        for (uint32_t col = 0; col < num_tile_cols; ++col) {
            uint32_t x0 = (col * sb64_cols) >> log2_cols;
            uint32_t x1 = ((col + 1u) * sb64_cols) >> log2_cols;
            if (x1 <= x0)
                continue;
            last_r = row;
            last_c = col;
            have_any = true;
        }
    }
    if (!have_any)
        return false;

    size_t tile_off = (size_t)hdr->UncompressedHeaderSize + (size_t)hdr->CompressedHeaderSize;
    size_t tile_rem = frame_size - tile_off;
    uint32_t tiles_emitted = 0u;

    for (uint32_t row = 0; row < num_tile_rows; ++row) {
        uint32_t y0 = (row * sb64_rows) >> log2_rows;
        uint32_t y1 = ((row + 1u) * sb64_rows) >> log2_rows;
        if (y1 <= y0)
            continue;
        for (uint32_t col = 0; col < num_tile_cols; ++col) {
            uint32_t x0 = (col * sb64_cols) >> log2_cols;
            uint32_t x1 = ((col + 1u) * sb64_cols) >> log2_cols;
            if (x1 <= x0)
                continue;
            if (tiles_emitted >= AVD_VP9_MAX_TILES)
                return false;

            bool is_last = (row == last_r) && (col == last_c);
            uint32_t tile_size = 0u;
            if (is_last) {
                if (tile_rem == 0u || tile_rem > UINT32_MAX)
                    return false;
                tile_size = (uint32_t)tile_rem;
            } else {
                if (tile_rem < 4u)
                    return false;
                const uint8_t *p4 = frame_cpu + tile_off;
                tile_size = ((uint32_t)p4[0] << 24) | ((uint32_t)p4[1] << 16) |
                            ((uint32_t)p4[2] << 8)  | (uint32_t)p4[3];
                tile_off += 4u;
                tile_rem -= 4u;
                if (tile_size == 0u || (size_t)tile_size > tile_rem)
                    return false;
            }

            AvdProgPushCodedData(pb, frame_iova + (uint64_t)tile_off, 0u, tile_size);
            AvdProgPush(pb, AVD_OP_SL_DIM_START | AVD_OP_SL_DIM_START_Y(y0) | AVD_OP_SL_DIM_START_X(x0));
            AvdProgPush(pb, AVD_SL_DIM_END_COL(col) | AVD_SL_DIM_END_Y(y1 - 1u) | AVD_SL_DIM_END_X(x1 - 1u));
            AvdProgPush(pb, AVD_OP_EXEC | AVD_OP_EXEC_FIFO_IDX(0u) | AVD_OP_EXEC_FLAG_END(is_last));

            tile_off += (size_t)tile_size;
            tile_rem -= (size_t)tile_size;
            tiles_emitted++;
        }
    }

    if (tiles_emitted == 0u || pb->Overflow)
        return false;
    if (out_pp_kicks)
        *out_pp_kicks = tiles_emitted;
    return true;
}

void AvdVp9EndFrame(AVD_VP9_CTX *ctx, const AVD_VP9_FRAME_HDR *hdr, int32_t curr_slot,
                    const AVD_VP9_AVD_COUNTS *counts,
                    uint8_t tx_mode, uint8_t ref_mode, uint8_t active_ctx)
{
    if (!ctx || !hdr || hdr->ShowExistingFrame)
        return;

    bool key_frame = (hdr->FrameType == 0u);
    bool intra_only = hdr->IntraOnly;
    bool frame_is_intra = key_frame || intra_only;

    /* 6.1.2 refresh_probs(): backward adaptation when refresh && !err_res */
    if (hdr->RefreshFrameContext && !hdr->ErrorResilientMode) {
        uint8_t idx = active_ctx & 3u;
        if (!hdr->FrameParallelDecodingMode && counts != NULL) {
            uint8_t saved_tx8[2][1];
            uint8_t saved_tx16[2][2];
            uint8_t saved_tx32[2][3];
            uint8_t saved_skip[3];

            if (frame_is_intra) {
                memcpy(saved_tx8, ctx->WorkProbs.Tx8, sizeof(saved_tx8));
                memcpy(saved_tx16, ctx->WorkProbs.Tx16, sizeof(saved_tx16));
                memcpy(saved_tx32, ctx->WorkProbs.Tx32, sizeof(saved_tx32));
                memcpy(saved_skip, ctx->WorkProbs.Skip, sizeof(saved_skip));
            }

            ctx->WorkProbs = ctx->FrameCtx[idx];

            if (frame_is_intra) {
                memcpy(ctx->WorkProbs.Tx8, saved_tx8, sizeof(saved_tx8));
                memcpy(ctx->WorkProbs.Tx16, saved_tx16, sizeof(saved_tx16));
                memcpy(ctx->WorkProbs.Tx32, saved_tx32, sizeof(saved_tx32));
                memcpy(ctx->WorkProbs.Skip, saved_skip, sizeof(saved_skip));
            }

            bool prev_was_key = !ctx->LastValid || ctx->LastKeyFrame;
            Vp9AdaptCoefProbs(&ctx->WorkProbs, counts, prev_was_key, frame_is_intra);
            if (!frame_is_intra) {
                Vp9AdaptNonCoefProbs(&ctx->WorkProbs, counts, ref_mode,
                                     hdr->InterpFilter, tx_mode, hdr->AllowHighPrecisionMv);
            }
        }
        ctx->FrameCtx[idx] = ctx->WorkProbs;
    }

    /* Commit persistent loop filter & segmentation state */
    memcpy(ctx->PersistRefDeltas, hdr->RefDeltas, sizeof(ctx->PersistRefDeltas));
    memcpy(ctx->PersistModeDeltas, hdr->ModeDeltas, sizeof(ctx->PersistModeDeltas));
    memcpy(ctx->PersistSegTreeProbs, hdr->SegTreeProbs, sizeof(ctx->PersistSegTreeProbs));
    memcpy(ctx->PersistSegPredProbs, hdr->SegPredProbs, sizeof(ctx->PersistSegPredProbs));
    ctx->PersistSegAbsDelta = hdr->SegAbsDelta;
    memcpy(ctx->PersistSegFeatureMask, hdr->SegFeatureMask, sizeof(ctx->PersistSegFeatureMask));
    memcpy(ctx->PersistSegFeatureData, hdr->SegFeatureData, sizeof(ctx->PersistSegFeatureData));

    /* Update 8-slot virtual reference map */
    if (curr_slot >= 0 && curr_slot < (int32_t)AVD_VP9_MAX_DPB_SLOTS) {
        for (uint32_t i = 0; i < AVD_VP9_NUM_REF_FRAMES; ++i) {
            if ((hdr->RefreshFrameFlags & (1u << i)) != 0u)
                ctx->RefMap[i] = curr_slot;
        }
    }

    /* Latch seg-map invalidation across intermediate unsegmented frames until a
     * segmented frame consumes seg_reset = true (VP9 Spec 6.2.11 / Linux avd-vp9.c). */
    bool seg_invalidated = key_frame || intra_only || hdr->ErrorResilientMode ||
                           !ctx->LastValid || ctx->LastW != hdr->Width || ctx->LastH != hdr->Height;
    if (hdr->SegEnabled)
        ctx->PendingSegReset = false;
    else if (seg_invalidated)
        ctx->PendingSegReset = true;

    ctx->LastValid = true;
    ctx->LastKeyFrame = key_frame;
    ctx->LastIntraOnly = intra_only;
    ctx->LastShowFrame = hdr->ShowFrame;
    ctx->LastSegEnabled = hdr->SegEnabled;
    ctx->LastW = hdr->Width;
    ctx->LastH = hdr->Height;
    ctx->LastColorIdx = ctx->ColorIdx;
    ctx->ColorIdx ^= 1u;
}
