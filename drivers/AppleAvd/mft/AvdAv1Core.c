/* SPDX-License-Identifier: MIT */
/*
 * AvdAv1Core.c - Clean-room MIT C11 AV1 Main profile (4:2:0, 8-bit & 10-bit)
 * hardware core and instruction builder for Apple Silicon AVD (M3-M6).
 * Section numbers refer to the AV1 Bitstream & Decoding Process Specification.
 */
#include "AvdAv1Core.h"

#include <stdlib.h>
#include <string.h>

#define AVD_AV1_NEED_CDF_TABLES
#include "AvdAv1Tables.h"

/* Reference names (Spec 6.10.24). */
#define REF_LAST     1u
#define REF_LAST2    2u
#define REF_GOLDEN   4u
#define REF_BWDREF   5u
#define REF_ALTREF2  6u
#define REF_ALTREF   7u

/* Keeps affine shear products comfortably inside 64 bits. */
#define MAX_WARP_PARAM (1 << 23)

static inline uint32_t Av1Umin(uint32_t a, uint32_t b) { return a < b ? a : b; }
static inline uint32_t Av1Umax(uint32_t a, uint32_t b) { return a > b ? a : b; }
static inline uint32_t Av1DivUp(uint32_t v, uint32_t d) { return (v + d - 1u) / d; }

/* Portable arithmetic right shift without relying on negative signed >> UB. */
static inline int32_t Av1Asr32(int32_t v, uint32_t shift)
{
    if (shift == 0u)
        return v;
    if (v >= 0)
        return (int32_t)((uint32_t)v >> shift);
    return (int32_t)(~((~(uint32_t)v) >> shift));
}

static inline uint32_t Av1Bits(uint32_t v, uint32_t hi, uint32_t lo)
{
    return (v & (0xffffffffu >> (31u - (hi - lo)))) << lo;
}

static inline uint32_t Av1Bit(bool v, uint32_t pos)
{
    return (v ? 1u : 0u) << pos;
}

static inline bool Av1IsIntraType(uint32_t frame_type)
{
    return frame_type == AVD_AV1_KEY_FRAME || frame_type == AVD_AV1_INTRA_ONLY_FRAME;
}

/* MiCols and MiRows equality (Spec 5.9.9). */
static inline bool Av1SameMiSize(const AVD_AV1_FRAME *f, const AVD_AV1_PICTURE *p)
{
    return Av1DivUp(p->CodedW, 8u) == Av1DivUp(f->CodedW, 8u) &&
           Av1DivUp(p->CodedH, 8u) == Av1DivUp(f->CodedH, 8u);
}

/* get_relative_dist() (Spec 5.9.3) */
int32_t AvdAv1RelativeDist(uint32_t order_hint_bits, int32_t a, int32_t b)
{
    if (order_hint_bits == 0u || order_hint_bits > 8u)
        return 0;
    int32_t diff = a - b;
    int32_t m = 1 << (order_hint_bits - 1u);
    return (diff & (m - 1)) - (diff & m);
}

/* =========================================================================
 * Lifecycle & Decoupled DPB Management
 * ========================================================================= */

void AvdAv1ResetState(AVD_AV1_CTX *ctx)
{
    if (!ctx)
        return;
    for (uint32_t i = 0u; i < AVD_AV1_NUM_REF_SLOTS; ++i) {
        ctx->RefMap[i] = -1;
        ctx->RefValid[i] = false;
    }
    for (uint32_t i = 0u; i < AVD_AV1_MAX_DPB_SLOTS; ++i)
        ctx->Dpb[i].Pic.Valid = false;
    ctx->PrevFrameId = 0u;
    ctx->CurrentFrameId = 0u;
}

void AvdAv1Init(AVD_AV1_CTX *ctx, uint32_t quirks)
{
    if (!ctx)
        return;
    memset(ctx, 0, sizeof(*ctx));
    ctx->Quirks = quirks;
    AvdAv1ResetState(ctx);
}

bool AvdAv1SlotIsReferenced(const AVD_AV1_CTX *ctx, int32_t slot)
{
    if (!ctx || slot < 0 || slot >= (int32_t)AVD_AV1_MAX_DPB_SLOTS)
        return false;
    for (uint32_t i = 0u; i < AVD_AV1_NUM_REF_SLOTS; ++i) {
        if (ctx->RefMap[i] == slot)
            return true;
    }
    return false;
}

int32_t AvdAv1PickFreeSlot(const AVD_AV1_CTX *ctx)
{
    if (!ctx)
        return -1;
    for (int32_t s = 0; s < (int32_t)AVD_AV1_MAX_DPB_SLOTS; ++s) {
        if (!AvdAv1SlotIsReferenced(ctx, s))
            return s;
    }
    return -1;
}

void AvdAv1BindRefSlot(AVD_AV1_CTX *ctx, uint32_t slot, uint64_t slot_iova,
                       const AVD_AV1_FRAME_LAYOUT *flay, void *user_cookie)
{
    if (!ctx || !flay || slot >= AVD_AV1_MAX_DPB_SLOTS)
        return;
    AVD_AV1_DPB_SLOT *ds = &ctx->Dpb[slot];
    ds->Comp = flay->Comp;
    ds->CompIova = slot_iova;
    ds->MotionFieldIova = slot_iova + (uint64_t)flay->MotionFieldOff;
    ds->SegMapIova = slot_iova + (uint64_t)flay->SegMapOff;
    ds->SegMapOff = flay->SegMapOff;
    ds->SegMapSize = flay->SegMapSize;
    ds->UserCookie = user_cookie;
}

void AvdAv1EndFrame(AVD_AV1_CTX *ctx, const AVD_AV1_PIC_PARAMS *pic, int32_t curr_slot,
                    const AVD_AV1_CDFS *cdf_out)
{
    if (!ctx || !pic || curr_slot < 0 || curr_slot >= (int32_t)AVD_AV1_MAX_DPB_SLOTS)
        return;

    AVD_AV1_PICTURE *cur = &ctx->Dpb[curr_slot].Pic;
    if (cdf_out)
        memcpy(&cur->Cdfs, cdf_out, sizeof(cur->Cdfs));
    cur->Valid = true;

    for (uint32_t i = 0u; i < AVD_AV1_NUM_REF_SLOTS; ++i) {
        if ((pic->InvalidatedRefMask >> i) & 1u)
            ctx->RefValid[i] = false;
    }
    for (uint32_t i = 0u; i < AVD_AV1_NUM_REF_SLOTS; ++i) {
        if ((pic->RefreshFrameFlags >> i) & 1u) {
            ctx->RefMap[i] = curr_slot;
            ctx->RefValid[i] = true;
        }
    }
    ctx->PrevFrameId = ctx->CurrentFrameId;
    ctx->CurrentFrameId = pic->CurrentFrameId;
}

bool AvdAv1CommitShowExistingFrame(AVD_AV1_CTX *ctx, const AVD_AV1_PIC_PARAMS *pic,
                                   int32_t *out_slot)
{
    if (out_slot)
        *out_slot = -1;
    if (!ctx || !pic || !pic->ShowExistingFrame)
        return false;
    uint32_t map_idx = pic->FrameToShowMapIdx & 7u;
    int32_t slot = ctx->RefMap[map_idx];
    if (slot < 0 || slot >= (int32_t)AVD_AV1_MAX_DPB_SLOTS || !ctx->Dpb[slot].Pic.Valid)
        return false;

    if (ctx->Dpb[slot].Pic.FrameType == AVD_AV1_KEY_FRAME) {
        for (uint32_t i = 0u; i < AVD_AV1_NUM_REF_SLOTS; ++i) {
            ctx->RefMap[i] = slot;
            ctx->RefValid[i] = true;
        }
    }
    if (out_slot)
        *out_slot = slot;
    return true;
}

/* =========================================================================
 * Parameter & Reference Validation
 * ========================================================================= */

static bool Av1CheckTileDim(const uint16_t *sizes, uint32_t tiles, uint32_t frame_size,
                            uint32_t sb_size, uint16_t start[AVD_AV1_MAX_TILE_DIM + 1u])
{
    uint32_t sbs = Av1DivUp(AvdAlignUpU32(frame_size, 8u), sb_size);
    uint32_t pos = 0u;

    if (tiles == 0u || tiles > AVD_AV1_MAX_TILE_DIM)
        return false;
    for (uint32_t i = 0u; i < tiles; ++i) {
        if (sizes[i] == 0u || sizes[i] > sbs - pos)
            return false;
        start[i] = (uint16_t)pos;
        pos += sizes[i];
    }
    start[tiles] = (uint16_t)pos;
    return pos == sbs;
}

const char *AvdAv1CheckFrame(const AVD_AV1_PIC_PARAMS *pic,
                             const AVD_AV1_TILE_ENTRY *tiles, uint32_t tile_count,
                             size_t bitstream_size, AVD_AV1_FRAME *frame)
{
    if (!frame)
        return "null frame output";
    memset(frame, 0, sizeof(*frame));
    if (!pic)
        return "null picture parameters";
    frame->Pic = *pic;

    /* Main profile 4:2:0 only: High/Professional/4:4:4/monochrome/12-bit hang AVD. */
    if (pic->SeqProfile != 0u)
        return "not Main profile";
    if (pic->BitDepth != 8u && pic->BitDepth != 10u)
        return "bit depth is not 8 or 10";
    if (pic->MonoChrome || !pic->SubsamplingX || !pic->SubsamplingY)
        return "not 4:2:0";
    if (pic->OrderHintBits > 8u)
        return "bad order hint size";
    if (pic->TxMode > AVD_AV1_TX_SELECT)
        return "bad transform mode";
    if (pic->PrimaryRefFrame > AVD_AV1_PRIMARY_NONE)
        return "bad primary reference";
    if (pic->InterpFilter > 4u)
        return "bad interpolation filter";

    /* Width is given after super-resolution (Spec 5.9.8). */
    if (pic->Width > AVD_AV1_MAX_FRAME_DIM || pic->Height > AVD_AV1_MAX_FRAME_DIM)
        return "frame too large";
    frame->UpscaledW = pic->Width;
    frame->CodedW = pic->Width;
    frame->CodedH = pic->Height;
    if (pic->Superres) {
        if (pic->SuperresDenom < 9u || pic->SuperresDenom > 16u)
            return "bad super-resolution denominator";
        frame->CodedW = (pic->Width * 8u + (uint32_t)pic->SuperresDenom / 2u) /
                        (uint32_t)pic->SuperresDenom;
    }
    if (frame->CodedW < AVD_AV1_MIN_FRAME_DIM || frame->CodedH < AVD_AV1_MIN_FRAME_DIM)
        return "frame smaller than 16 pixels";

    frame->BitDepth = pic->BitDepth;
    frame->Intra = Av1IsIntraType(pic->FrameType);
    frame->Intrabc = frame->Intra && pic->Intrabc;
    if (pic->Intrabc && !frame->Intra)
        return "intra block copy in an inter frame";

    /* Verify surface/linear buffers fit within AppleAvd.sys 64 MiB per-buffer cap. */
    AVD_AV1_FRAME_LAYOUT flay;
    if (!AvdAv1CalcFrameLayout(frame->UpscaledW, frame->CodedH, frame->BitDepth, &flay))
        return "frame buffers exceed 64 MiB hardware limit";

    for (uint32_t p = 0u; p < 3u; ++p) {
        if (pic->FrameRestorationType[p] > 3u)
            return "bad loop restoration type";
        if (pic->FrameRestorationType[p] != 0u &&
            (pic->Log2RestorationUnitSize[p] < 5u || pic->Log2RestorationUnitSize[p] > 8u))
            return "bad loop restoration unit";
    }

    for (uint32_t i = 0u; i < AVD_AV1_REFS; ++i) {
        uint8_t slot = pic->FrameRefs[i].Index;
        uint8_t surface =
            slot < AVD_AV1_NUM_REF_SLOTS ? pic->RefSlotMap[slot] : AVD_AV1_NO_SURFACE;
        if (frame->Intra || surface == pic->CurrSlot)
            surface = AVD_AV1_NO_SURFACE;
        frame->RefSurface[i] = surface;
        if (frame->Intra)
            continue;
        for (uint32_t k = 0u; k < 6u; ++k) {
            if (pic->FrameRefs[i].WmMat[k] <= -MAX_WARP_PARAM ||
                pic->FrameRefs[i].WmMat[k] >= MAX_WARP_PARAM)
                return "bad global motion";
        }
    }

    uint32_t sb_size = pic->Use128x128Superblock ? 128u : 64u;
    frame->TileCols = pic->TileCols;
    frame->TileRows = pic->TileRows;
    if (!Av1CheckTileDim(pic->TileWidths, frame->TileCols, frame->CodedW, sb_size,
                         frame->ColStart) ||
        !Av1CheckTileDim(pic->TileHeights, frame->TileRows, frame->CodedH, sb_size,
                         frame->RowStart))
        return "tiles do not cover the frame";

    uint32_t count = frame->TileCols * frame->TileRows;
    if (count > AVD_AV1_MAX_TILES)
        return "too many tiles";
    if (pic->ContextUpdateId >= count)
        return "bad context update tile";
    if (!tiles || tile_count < count)
        return "tile list too short";

    for (uint32_t i = 0u; i < count; ++i) {
        const AVD_AV1_TILE_ENTRY *te = &tiles[i];
        if (te->Row >= frame->TileRows || te->Column >= frame->TileCols)
            return "tile outside the frame";
        if (te->DataSize == 0u || (size_t)te->DataOffset > bitstream_size ||
            (size_t)te->DataSize > bitstream_size - (size_t)te->DataOffset)
            return "tile data outside the bitstream";
        AVD_AV1_TILE *t = &frame->Tiles[(uint32_t)te->Row * frame->TileCols + (uint32_t)te->Column];
        if (t->Size != 0u)
            return "tile listed twice";
        t->Offset = te->DataOffset;
        t->Size = te->DataSize;
    }

    AVD_AV1_WORK_LAYOUT wl;
    AvdAv1WorkLayout(frame, &wl);
    if (wl.Total == 0u || wl.Total > AVD_AV1_MAX_BUF_BYTES)
        return "work buffer exceeds 64 MiB hardware limit";

    return NULL;
}

const char *AvdAv1CheckRef(const AVD_AV1_FRAME *frame, const AVD_AV1_PICTURE *ref)
{
    if (!frame || !ref || !ref->Valid)
        return "invalid reference picture";
    if (ref->BitDepth != frame->BitDepth)
        return "reference has another bit depth";
    /* Spec 6.8.6: reference within [1/2x, 16x] of current coded dimensions. */
    if (2u * frame->CodedW < ref->UpscaledW || frame->CodedW > 16u * ref->UpscaledW ||
        2u * frame->CodedH < ref->CodedH || frame->CodedH > 16u * ref->CodedH)
        return "reference size out of range";
    return NULL;
}

/* =========================================================================
 * Picture State & 9166-Byte CDF Initialization
 * ========================================================================= */

void AvdAv1InitPicture(const AVD_AV1_FRAME *frame,
                       const AVD_AV1_PICTURE *const ref[AVD_AV1_REFS],
                       AVD_AV1_PICTURE *cur)
{
    cur->CodedW = frame->CodedW;
    cur->CodedH = frame->CodedH;
    cur->UpscaledW = frame->UpscaledW;
    cur->RenderW = frame->Pic.RenderWidth ? frame->Pic.RenderWidth : frame->UpscaledW;
    cur->RenderH = frame->Pic.RenderHeight ? frame->Pic.RenderHeight : frame->CodedH;
    cur->BitDepth = (uint8_t)frame->BitDepth;
    cur->FrameType = frame->Pic.FrameType;
    cur->OrderHint = frame->Pic.OrderHint;
    cur->FrameId = frame->Pic.CurrentFrameId;
    cur->OrderHints[0] = 0u;
    for (uint32_t i = 0u; i < AVD_AV1_REFS; ++i)
        cur->OrderHints[i + 1u] = ref[i] ? ref[i]->OrderHint : cur->OrderHint;

    memcpy(cur->SavedRefDeltas, frame->Pic.RefDeltas, sizeof(cur->SavedRefDeltas));
    memcpy(cur->SavedModeDeltas, frame->Pic.ModeDeltas, sizeof(cur->SavedModeDeltas));
    memcpy(cur->SavedSegFeatureMask, frame->Pic.SegFeatureMask, sizeof(cur->SavedSegFeatureMask));
    memcpy(cur->SavedSegFeatureData, frame->Pic.SegFeatureData, sizeof(cur->SavedSegFeatureData));
    for (uint32_t i = 0u; i < AVD_AV1_REFS; ++i)
        memcpy(cur->SavedGmParams[i], frame->Pic.FrameRefs[i].WmMat, sizeof(cur->SavedGmParams[i]));
    cur->SavedFilmGrain = frame->Pic.FilmGrain;
}

#define AV1_COPY_TABLE(dst, src)                                        \
    do {                                                                \
        _Static_assert(sizeof(dst) == sizeof(src), "CDF table size");   \
        memcpy((dst), (src), sizeof(dst));                              \
    } while (0)

void AvdAv1DefaultCdfs(AVD_AV1_CDFS *c, uint32_t base_qindex)
{
    AV1_COPY_TABLE(c->YMode, defaultIfYModeCdf);
    AV1_COPY_TABLE(c->UvModeNoCfl, defaultUvModeCdf0);
    AV1_COPY_TABLE(c->UvModeCfl, defaultUvModeCdf1);
    AV1_COPY_TABLE(c->AngleDelta, defaultAngleDeltaCdf);
    AV1_COPY_TABLE(c->Intrabc, defaultIntrabcCdf);
    AV1_COPY_TABLE(c->Partition8x8, defaultPartitionCdf8x8);
    AV1_COPY_TABLE(c->Partition, defaultPartitionCdfNxN);
    AV1_COPY_TABLE(c->Partition128x128, defaultPartitionCdf128x128);
    AV1_COPY_TABLE(c->TxSize8x8, defaultTxSizeCdf0);
    AV1_COPY_TABLE(c->TxSize, defaultTxSizeCdf);
    AV1_COPY_TABLE(c->TxfmPartition, defaultTxfmPartitionCdf);
    AV1_COPY_TABLE(c->FilterIntraMode, defaultFilterIntraModeCdf);
    AV1_COPY_TABLE(c->FilterIntra, default_filter_intra_cdfs);
    AV1_COPY_TABLE(c->SegmentId, defaultSpatialPredSegTreeCdf);
    AV1_COPY_TABLE(c->SegmentIdPredicted, defaultSegmentPredCdf);
    AV1_COPY_TABLE(c->SegmentPred, defaultSegmentPredCdf);

    for (uint32_t i = 0u; i < 2u; ++i) {
        AV1_COPY_TABLE(c->MvClass0Hp[i], defaultClass0HpCdf);
        AV1_COPY_TABLE(c->MvHp[i], defaultHpCdf);
        AV1_COPY_TABLE(c->MvSign[i], defaultSignCdf);
        AV1_COPY_TABLE(c->MvBits[i], defaultBitsCdf);
        AV1_COPY_TABLE(c->MvClass0[i], defaultClass0Cdf);
        AV1_COPY_TABLE(c->MvJoint[i], defaultJointCdf);
        AV1_COPY_TABLE(c->MvClass[i], defaultClassesCdf);
        AV1_COPY_TABLE(c->MvClass0Fr[i], defaultClass0FpCdf);
        AV1_COPY_TABLE(c->MvFr[i], defaultFpCdf);
    }

    AV1_COPY_TABLE(c->NewMv, defaultNewmvCdf);
    AV1_COPY_TABLE(c->ZeroMv, defaultZeromvCdf);
    AV1_COPY_TABLE(c->RefMv, defaultRefmvCdf);
    AV1_COPY_TABLE(c->DrlMode, defaultDrlCdf);
    AV1_COPY_TABLE(c->IsInter, defaultIntraInterCdf);
    AV1_COPY_TABLE(c->CompMode, defaultCompInterCdf);
    AV1_COPY_TABLE(c->SkipMode, defaultSkipModeCdfs);
    AV1_COPY_TABLE(c->Skip, defaultSkipCdfs);
    AV1_COPY_TABLE(c->CompRef, defaultCompRefCdf);
    AV1_COPY_TABLE(c->CompBwdRef, defaultCompBwdrefCdf);
    AV1_COPY_TABLE(c->SingleRef, defaultSingleRefCdf);
    AV1_COPY_TABLE(c->CompoundMode, defaultInterCompoundModeCdf);
    AV1_COPY_TABLE(c->InterpFilter, defaultSwitchableInterpCdf);
    AV1_COPY_TABLE(c->MotionMode, defaultMotionModeCdf);

    AV1_COPY_TABLE(c->PaletteYSize, defaultPaletteYSizeCdf);
    AV1_COPY_TABLE(c->PaletteUvSize, defaultPaletteUvSizeCdf);
    AV1_COPY_TABLE(c->Palette2YColor, defaultPaletteYColorIndexCdf0);
    AV1_COPY_TABLE(c->Palette3YColor, defaultPaletteYColorIndexCdf1);
    AV1_COPY_TABLE(c->Palette4YColor, defaultPaletteYColorIndexCdf2);
    AV1_COPY_TABLE(c->Palette5YColor, defaultPaletteYColorIndexCdf3);
    AV1_COPY_TABLE(c->Palette6YColor, defaultPaletteYColorIndexCdf4);
    AV1_COPY_TABLE(c->Palette7YColor, defaultPaletteYColorIndexCdf5);
    AV1_COPY_TABLE(c->Palette8YColor, defaultPaletteYColorIndexCdf6);
    AV1_COPY_TABLE(c->Palette2UvColor, defaultPaletteUvColorIndexCdf0);
    AV1_COPY_TABLE(c->Palette3UvColor, defaultPaletteUvColorIndexCdf1);
    AV1_COPY_TABLE(c->Palette4UvColor, defaultPaletteUvColorIndexCdf2);
    AV1_COPY_TABLE(c->Palette5UvColor, defaultPaletteUvColorIndexCdf3);
    AV1_COPY_TABLE(c->Palette6UvColor, defaultPaletteUvColorIndexCdf4);
    AV1_COPY_TABLE(c->Palette7UvColor, defaultPaletteUvColorIndexCdf5);
    AV1_COPY_TABLE(c->Palette8UvColor, defaultPaletteUvColorIndexCdf6);
    AV1_COPY_TABLE(c->PaletteYMode, defaultPaletteYModeCdf);
    AV1_COPY_TABLE(c->PaletteUvMode, defaultPaletteUvModeCdf);

    AV1_COPY_TABLE(c->DeltaQ, defaultDeltaQCdf);
    AV1_COPY_TABLE(c->DeltaLfMulti, defaultDeltaLfMultiCdf);
    AV1_COPY_TABLE(c->DeltaLf, defaultDeltaLfCdf);

    _Static_assert(sizeof(c->IntraTxSet1) == 2u * sizeof(defaultIntraExtTxCdf1[0]) &&
                   sizeof(c->IntraTxSet2) == 3u * sizeof(defaultIntraExtTxCdf2[0]) &&
                   sizeof(c->InterTxSet1) == 2u * sizeof(defaultInterExtTxCdf1[0]),
                   "CDF table size");
    memcpy(c->IntraTxSet1, defaultIntraExtTxCdf1, sizeof(c->IntraTxSet1));
    memcpy(c->IntraTxSet2, defaultIntraExtTxCdf2, sizeof(c->IntraTxSet2));
    memcpy(c->InterTxSet1, defaultInterExtTxCdf1, sizeof(c->InterTxSet1));
    AV1_COPY_TABLE(c->InterTxSet2, defaultInterExtTxCdf2[2]);
    AV1_COPY_TABLE(c->InterTxSet3, defaultInterExtTxCdf3);

    AV1_COPY_TABLE(c->CompoundIdx, defaultCompoundIdxCdfs);
    AV1_COPY_TABLE(c->CompGroupIdx, defaultCompGroupIdxCdfs);
    memcpy(c->CompoundType, &defaultCompoundTypeCdf[3], sizeof(c->CompoundType));
    memcpy(c->Interintra, &defaultInterintraCdf[1], sizeof(c->Interintra));
    memcpy(c->InterintraMode, &defaultInterintraModeCdf[1], sizeof(c->InterintraMode));
    AV1_COPY_TABLE(c->WedgeIndex, defaultWedgeIdxCdf);
    AV1_COPY_TABLE(c->WedgeInterintra, defaultWedgeInterintraCdf);
    AV1_COPY_TABLE(c->UseObmc, defaultObmcCdf);
    AV1_COPY_TABLE(c->CompRefType, defaultCompRefTypeCdf);
    AV1_COPY_TABLE(c->UniCompRef, defaultUniCompRefCdf);
    AV1_COPY_TABLE(c->CflAlphaSigns, defaultCflSignCdf);
    AV1_COPY_TABLE(c->CflAlpha, defaultCflAlphaCdf);
    c->UseWiener = defaultWienerRestoreCdf[0];
    c->UseSgrproj = defaultSgrprojRestoreCdf[0];
    AV1_COPY_TABLE(c->RestorationType, defaultSwitchableRestoreCdf);

    /* init_coeff_cdfs() (Spec 7.20): four sets by quantizer. */
    uint32_t q = base_qindex <= 20u ? 0u : base_qindex <= 60u ? 1u : base_qindex <= 120u ? 2u : 3u;
    AV1_COPY_TABLE(c->AllZero, av1DefaultTxbSkipCdfs[q]);
    AV1_COPY_TABLE(c->EobPt16, av1DefaultEobMulti16Cdfs[q]);
    AV1_COPY_TABLE(c->EobPt32, av1DefaultEobMulti32Cdfs[q]);
    AV1_COPY_TABLE(c->EobPt64, av1DefaultEobMulti64Cdfs[q]);
    AV1_COPY_TABLE(c->EobPt128, av1DefaultEobMulti128Cdfs[q]);
    AV1_COPY_TABLE(c->EobPt256, av1DefaultEobMulti256Cdfs[q]);
    for (uint32_t plane = 0u; plane < 2u; ++plane) {
        AV1_COPY_TABLE(c->EobPt512[plane], av1DefaultEobMulti512Cdfs[q][plane][0]);
        AV1_COPY_TABLE(c->EobPt1024[plane], av1DefaultEobMulti1024Cdfs[q][plane][0]);
    }
    AV1_COPY_TABLE(c->EobExtra, av1DefaultEobExtraCdfs[q]);
    AV1_COPY_TABLE(c->DcSign, av1DefaultDcSignCdfs[q]);
    AV1_COPY_TABLE(c->CoeffBaseEob, av1DefaultCoeffBaseEobMultiCdfs[q]);
    AV1_COPY_TABLE(c->CoeffBr, av1DefaultCoeffLpsMultiCdfs[q]);
    AV1_COPY_TABLE(c->CoeffBase, av1DefaultCoeffBaseMultiCdfs[q]);
}

void AvdAv1LoadCdfs(const AVD_AV1_FRAME *frame,
                    const AVD_AV1_PICTURE *const ref[AVD_AV1_REFS],
                    AVD_AV1_CDFS *cdfs)
{
    uint32_t primary = frame->Pic.PrimaryRefFrame;
    if (!frame->Intra && primary < AVD_AV1_REFS && ref[primary])
        memcpy(cdfs, &ref[primary]->Cdfs, sizeof(*cdfs));
    else
        AvdAv1DefaultCdfs(cdfs, frame->Pic.BaseQIndex);
}

int AvdAv1PrevSegmentRef(const AVD_AV1_FRAME *frame,
                         const AVD_AV1_PICTURE *const ref[AVD_AV1_REFS])
{
    uint32_t primary = frame->Pic.PrimaryRefFrame;
    /* load_previous_segment_ids() (Spec 7.21) */
    if (primary < AVD_AV1_REFS && ref[primary] && Av1SameMiSize(frame, ref[primary]))
        return (int)primary;
    return -1;
}

/* =========================================================================
 * Buffer & Scratch Work Layouts
 * ========================================================================= */

uint32_t AvdAv1SegmentMapSize(uint32_t coded_w, uint32_t coded_h)
{
    /* 3 bits per 4x4 block, in rows of 128x128 superblocks. */
    uint64_t sz = ((uint64_t)AvdAlignUpU32(coded_w, 128u) *
                   (uint64_t)AvdAlignUpU32(coded_h, 128u)) / 128ULL * 3ULL;
    return AvdAlignUpU32((uint32_t)sz, 256u);
}

uint32_t AvdAv1MotionFieldSize(uint32_t coded_w, uint32_t coded_h)
{
    uint64_t sz = ((uint64_t)AvdAlignUpU32(coded_w, 128u) *
                   (uint64_t)AvdAlignUpU32(coded_h, 128u)) / 16ULL;
    return (uint32_t)sz;
}

bool AvdAv1CalcFrameLayout(uint32_t upscaled_w, uint32_t coded_h, uint32_t bit_depth,
                           AVD_AV1_FRAME_LAYOUT *out)
{
    if (!out || upscaled_w < AVD_AV1_MIN_FRAME_DIM || upscaled_w > AVD_AV1_MAX_FRAME_DIM ||
        coded_h < AVD_AV1_MIN_FRAME_DIM || coded_h > AVD_AV1_MAX_FRAME_DIM ||
        (bit_depth != 8u && bit_depth != 10u))
        return false;
    memset(out, 0, sizeof(*out));

    uint32_t aw = AvdAlignUpU32(upscaled_w, 64u);
    uint32_t ah = AvdAlignUpU32(coded_h, 16u);
    uint32_t bpc = (bit_depth > 8u) ? 2u : 1u;
    uint32_t y_stride = AvdAlignUpU32(aw * bpc, 128u);
    uint64_t y_size = (uint64_t)y_stride * (uint64_t)ah;
    uint64_t uv_size = (uint64_t)y_stride * (uint64_t)(ah / 2u);
    uint64_t linear_total = AvdAlignUpU64(y_size + uv_size, 16384ULL);
    if (linear_total > (uint64_t)AVD_AV1_MAX_BUF_BYTES)
        return false;

    AVD_COMP_LAYOUT comp;
    AvdCalcComp420(aw, ah, bit_depth, &comp);
    uint64_t mf_off = AvdAlignUpU64((uint64_t)comp.TotalSize, 256ULL);
    uint64_t mf_size = AvdAlignUpU64((uint64_t)AvdAv1MotionFieldSize(upscaled_w, coded_h), 256ULL);
    uint64_t seg_off = AvdAlignUpU64(mf_off + mf_size, 256ULL);
    uint64_t seg_size = (uint64_t)AvdAv1SegmentMapSize(upscaled_w, coded_h);
    uint64_t slot_total = AvdAlignUpU64(seg_off + seg_size + 256ULL, 16384ULL);
    if (slot_total > (uint64_t)AVD_AV1_MAX_BUF_BYTES)
        return false;

    out->UpscaledWidth = upscaled_w;
    out->CodedHeight = coded_h;
    out->AlignedWidth = aw;
    out->AlignedHeight = ah;
    out->BitDepth = bit_depth;
    out->YStride = y_stride;
    out->YSize = (uint32_t)y_size;
    out->UvSize = (uint32_t)uv_size;
    out->LinearBufSize = (uint32_t)linear_total;
    out->Comp = comp;
    out->MotionFieldOff = (uint32_t)mf_off;
    out->MotionFieldSize = (uint32_t)mf_size;
    out->SegMapOff = (uint32_t)seg_off;
    out->SegMapSize = (uint32_t)seg_size;
    out->RefSlotBufSize = (uint32_t)slot_total;
    return true;
}

static uint32_t Av1Place(uint32_t *end, uint32_t size)
{
    uint32_t off = *end;
    *end = AvdAlignUpU32(off + size, 256u);
    return off;
}

void AvdAv1WorkLayout(const AVD_AV1_FRAME *frame, AVD_AV1_WORK_LAYOUT *l)
{
    uint32_t sb64 = frame->Pic.Use128x128Superblock ? 2u : 1u;
    uint32_t bd = frame->BitDepth;
    uint32_t cols = 0u, rows = 0u, lf_info = 0u, rf_info = 0u;
    uint32_t end = 0u;

    for (uint32_t i = 0u; i < frame->TileCols; ++i) {
        uint32_t w = (uint32_t)(frame->ColStart[i + 1u] - frame->ColStart[i]) * sb64;
        cols = Av1Umax(cols, w);
        lf_info += AvdAlignUpU32(w * 44u, 128u);
        rf_info += AvdAlignUpU32(w * 12u, 128u);
    }
    for (uint32_t i = 0u; i < frame->TileRows; ++i) {
        uint32_t h = (uint32_t)(frame->RowStart[i + 1u] - frame->RowStart[i]) * sb64;
        rows = Av1Umax(rows, h);
    }

    memset(l, 0, sizeof(*l));
    l->PipeState = Av1Place(&end, 0x200u);
    l->CdfIn = Av1Place(&end, (uint32_t)sizeof(AVD_AV1_CDFS));
    l->CdfOut = Av1Place(&end, (uint32_t)sizeof(AVD_AV1_CDFS));
    l->NoPrevSeg = Av1Place(&end, AvdAv1SegmentMapSize(frame->CodedW, frame->CodedH));
    l->MvAboveInfo = Av1Place(&end, cols * 80u);
    l->AboveInfo = Av1Place(&end, cols * 400u);
    l->IpAbove = Av1Place(&end, cols * bd * 22u);
    l->LfAbove = Av1Place(&end, AvdAlignUpU32(AvdAlignUpU32(frame->CodedW, 8u) * bd * 2u +
                                              frame->TileCols * bd * 16u, 128u));
    l->LfAboveInfo = Av1Place(&end, lf_info);
    l->RfAboveInfo = Av1Place(&end, rf_info);

    if (frame->TileCols > 1u) {
        bool superres = frame->Pic.Superres;
        uint32_t lines = rows * 64u + 16u;
        uint32_t rf = lines * (superres ? 48u : 36u);

        l->HasLeft = true;
        l->LfLeft = Av1Place(&end, (rows * 72u + 10u) * 2u * bd);
        l->LfLeftInfo = Av1Place(&end, rows * 72u);
        l->SrLeft = Av1Place(&end, Av1DivUp(lines * bd * 108u, 64u));
        l->RfLeft = Av1Place(&end, bd > 8u ? (rf / 3u) * 4u : rf);
        l->RfLeftInfo = Av1Place(&end, rows * 24u);
        if (superres) {
            l->HasSuperresLeft = true;
            l->SuperresLeft = Av1Place(&end, Av1DivUp(lines * bd * 220u, 64u));
        }
    }
    l->Total = AvdAlignUpU32(end, 4096u);
}

/* =========================================================================
 * Hardware Instruction Stream Builder (APPLE_AVD_CODEC_AV1)
 * ========================================================================= */

static void Av1PushZeros(AVD_PROG_BUILDER *pb, uint32_t count)
{
    while (count--)
        AvdProgPush(pb, 0u);
}

static inline uint32_t Av1SizeWord(uint32_t w, uint32_t h)
{
    return Av1Bits(h, 31u, 16u) | Av1Bits(w, 15u, 0u);
}

static int32_t Av1DistToCur(const AVD_AV1_PROGRAM_INFO *in, uint32_t name)
{
    return AvdAv1RelativeDist(in->Frame->Pic.OrderHintBits,
                              (int32_t)in->Cur->OrderHints[name],
                              (int32_t)in->Cur->OrderHint);
}

/* skip_mode_params() (Spec 5.9.22) */
static bool Av1SkipModeRefs(const AVD_AV1_PROGRAM_INFO *in, uint32_t names[2])
{
    const AVD_AV1_PIC_PARAMS *pic = &in->Frame->Pic;
    const uint8_t *hint = in->Cur->OrderHints;
    uint32_t obits = pic->OrderHintBits;
    uint32_t fwd = 0u, bwd = 0u, fwd2 = 0u;

    if (in->Frame->Intra || !pic->ReferenceMode || obits == 0u)
        return false;

    for (uint32_t i = REF_LAST; i <= REF_ALTREF; ++i) {
        int32_t d = Av1DistToCur(in, i);
        if (d < 0) {
            if (!fwd || AvdAv1RelativeDist(obits, (int32_t)hint[i], (int32_t)hint[fwd]) > 0)
                fwd = i;
        } else if (d > 0) {
            if (!bwd || AvdAv1RelativeDist(obits, (int32_t)hint[i], (int32_t)hint[bwd]) < 0)
                bwd = i;
        }
    }
    if (!fwd)
        return false;
    if (!bwd) {
        for (uint32_t i = REF_LAST; i <= REF_ALTREF; ++i) {
            if (AvdAv1RelativeDist(obits, (int32_t)hint[i], (int32_t)hint[fwd]) < 0 &&
                (!fwd2 || AvdAv1RelativeDist(obits, (int32_t)hint[i], (int32_t)hint[fwd2]) > 0))
                fwd2 = i;
        }
        if (!fwd2)
            return false;
        bwd = fwd2;
    }
    names[0] = Av1Umin(fwd, bwd);
    names[1] = Av1Umax(fwd, bwd);
    return true;
}

/* Projected motion field reference selection (Spec 7.9). */
static void Av1MotionFieldRefs(const AVD_AV1_PROGRAM_INFO *in, uint32_t sel[3])
{
    const AVD_AV1_FRAME *f = in->Frame;
    uint32_t n = 0u;
    int32_t stamp = 2;

    sel[0] = sel[1] = sel[2] = 0u;
    if (f->Intra || (!f->Pic.OrderHintBits && !f->Pic.EnableRefFrameMvs))
        return;

#define AV1_MF_USABLE(name)                                                  \
    (in->Ref[(name) - 1u] && Av1SameMiSize(f, in->Ref[(name) - 1u]) &&       \
     !Av1IsIntraType(in->Ref[(name) - 1u]->FrameType))

    if (in->Ref[REF_LAST - 1u]) {
        if (in->Ref[REF_LAST - 1u]->OrderHints[REF_ALTREF] !=
                in->Cur->OrderHints[REF_GOLDEN] && AV1_MF_USABLE(REF_LAST))
            sel[n++] = REF_LAST;
        stamp--;
    }
    if (Av1DistToCur(in, REF_BWDREF) > 0 && AV1_MF_USABLE(REF_BWDREF)) {
        sel[n++] = REF_BWDREF;
        stamp--;
    }
    if (Av1DistToCur(in, REF_ALTREF2) > 0 && AV1_MF_USABLE(REF_ALTREF2)) {
        sel[n++] = REF_ALTREF2;
        stamp--;
    }
    if (stamp >= 0 && Av1DistToCur(in, REF_ALTREF) > 0 && AV1_MF_USABLE(REF_ALTREF) && n < 3u) {
        sel[n++] = REF_ALTREF;
        stamp--;
    }
    if (stamp >= 0 && AV1_MF_USABLE(REF_LAST2) && n < 3u)
        sel[n++] = REF_LAST2;
#undef AV1_MF_USABLE
}

static uint32_t Av1FrameFlagsWord(const AVD_AV1_PROGRAM_INFO *in)
{
    const AVD_AV1_FRAME *f = in->Frame;
    const AVD_AV1_PIC_PARAMS *pic = &f->Pic;
    uint32_t names[2] = { 0u, 0u };
    uint32_t skip0 = 7u, skip1 = 7u;

    if (Av1SkipModeRefs(in, names)) {
        skip0 = names[0] - 1u;
        skip1 = names[1] - 1u;
    }
    return Av1Bit(pic->TxMode == AVD_AV1_TX_LARGEST, 0u) |
           Av1Bit(pic->TxMode == AVD_AV1_TX_SELECT, 1u) |
           Av1Bit(pic->ReducedTxSet, 2u) |
           Av1Bit(pic->WarpedMotion, 3u) |
           Av1Bit(pic->SkipMode, 4u) |
           Av1Bit(pic->SwitchableMotionMode, 5u) |
           Av1Bit(f->Intrabc, 6u) |
           Av1Bit(pic->IntegerMv, 7u) |
           Av1Bit(pic->DisableCdfUpdate, 8u) |
           Av1Bit(pic->TxMode == AVD_AV1_TX_ONLY_4X4, 9u) |
           Av1Bit(pic->HighPrecisionMv, 10u) |
           Av1Bit(pic->UseRefFrameMvs, 12u) |
           Av1Bit(pic->SegTemporalUpdate, 13u) |
           Av1Bit(pic->SegUpdateMap, 14u) |
           Av1Bit(pic->SegEnabled, 15u) |
           Av1Bit(pic->SegUpdateData, 16u) |
           Av1Bits(skip1, 19u, 17u) |
           Av1Bits(skip0, 22u, 20u) |
           Av1Bits(pic->OrderHint, 30u, 23u) |
           Av1Bit(f->Intra, 31u);
}

static uint32_t Av1ReferenceWord(const AVD_AV1_PROGRAM_INFO *in)
{
    const AVD_AV1_FRAME *f = in->Frame;
    uint32_t w = Av1Bit(f->Pic.ReferenceMode, 28u) | Av1Bits(f->Pic.InterpFilter, 31u, 29u);

    for (uint32_t i = 0u; i < AVD_AV1_REFS; ++i) {
        uint32_t first = i;
        for (uint32_t j = 0u; j < i; ++j) {
            if (f->RefSurface[j] == f->RefSurface[i]) {
                first = j;
                break;
            }
        }
        uint32_t pos = AVD_AV1_REFS - 1u - i;
        w |= Av1Bit(Av1DistToCur(in, i + 1u) > 0, pos);
        w |= (first + 1u) << (7u + pos * 3u);
    }
    return w;
}

static void Av1PushSegments(AVD_PROG_BUILDER *pb, const AVD_AV1_PIC_PARAMS *pic)
{
    for (uint32_t s = 0u; s < 8u; ++s) {
        uint32_t mask = pic->SegEnabled ? pic->SegFeatureMask[s] : 0u;
        uint32_t v[8];
        for (uint32_t k = 0u; k < 8u; ++k)
            v[k] = ((mask >> k) & 1u) ? (uint32_t)(int32_t)pic->SegFeatureData[s][k] : 0u;

        AvdProgPush(pb, Av1Bits(v[0], 8u, 0u) | Av1Bit((mask & 0x01u) != 0u, 9u) |
                        Av1Bits(v[5], 12u, 10u) | Av1Bit((mask & 0x20u) != 0u, 13u) |
                        Av1Bit((mask & 0x40u) != 0u, 14u) | Av1Bit((mask & 0x80u) != 0u, 15u) |
                        Av1Bit(pic->TxMode == AVD_AV1_TX_ONLY_4X4, 16u));
        AvdProgPush(pb, Av1Bits(v[4], 6u, 0u) | Av1Bit((mask & 0x10u) != 0u, 7u) |
                        Av1Bits(v[3], 14u, 8u) | Av1Bit((mask & 0x08u) != 0u, 15u) |
                        Av1Bits(v[2], 22u, 16u) | Av1Bit((mask & 0x04u) != 0u, 23u) |
                        Av1Bits(v[1], 30u, 24u) | Av1Bit((mask & 0x02u) != 0u, 31u));
    }
}

static uint32_t Av1CdefStrengths(const AVD_AV1_PIC_PARAMS *pic, uint32_t i)
{
    return Av1Bits(pic->CdefYPri[i], 11u, 8u) |
           Av1Bits(pic->CdefYSec[i], 7u, 6u) |
           Av1Bits(pic->CdefUvPri[i], 5u, 2u) |
           Av1Bits(pic->CdefUvSec[i], 1u, 0u);
}

/* Upscaling process (Spec 7.16). */
static uint32_t Av1UpscaleWord(uint32_t coded_w, uint32_t upscaled_w, uint32_t sub_x)
{
    int32_t down = (int32_t)((coded_w + sub_x) >> sub_x);
    int32_t up = (int32_t)((upscaled_w + sub_x) >> sub_x);
    int32_t step = ((down << 14) + up / 2) / up;
    int32_t err = up * step - (down << 14);
    int32_t first = (-((up - down) * (1 << 13)) + up / 2) / up + (1 << 7) - err / 2;

    return Av1Bits((uint32_t)first, 27u, 14u) | Av1Bits((uint32_t)step, 13u, 0u);
}

static int64_t Av1Round2Signed(int64_t v, uint32_t n)
{
    int64_t half = n ? ((int64_t)1 << (n - 1u)) : 0;
    return v < 0 ? -((-v + half) >> n) : (v + half) >> n;
}

static int32_t Av1ClampS16(int64_t v)
{
    return v < -32768 ? -32768 : v > 32767 ? 32767 : (int32_t)v;
}

/* setup_shear() (Spec 7.11.3.6). */
static bool Av1ShearParams(const int32_t m[6], int32_t out[4])
{
    memset(out, 0, 4u * sizeof(out[0]));
    if (m[2] <= 0)
        return false;

    uint32_t d = (uint32_t)m[2];
    uint32_t n = 0u;
    while (d >> (n + 1u))
        n++;
    uint32_t e = d - (1u << n);
    uint32_t f = n > 8u ? (uint32_t)Av1Round2Signed((int64_t)e, n - 8u) : (e << (8u - n));
    int64_t factor = (int64_t)(((1u << 22) + (256u + f) / 2u) / (256u + f));
    uint32_t shift = n + 14u;

    int64_t v = (int64_t)m[4] * 65536;
    int64_t w = (int64_t)m[3] * (int64_t)m[4];
    out[0] = Av1ClampS16((int64_t)m[2] - 65536);
    out[1] = Av1ClampS16((int64_t)m[3]);
    out[2] = Av1ClampS16(Av1Round2Signed(v * factor, shift));
    out[3] = Av1ClampS16((int64_t)m[5] - Av1Round2Signed(w * factor, shift) - 65536);
    for (uint32_t i = 0u; i < 4u; ++i)
        out[i] = (int32_t)Av1Round2Signed((int64_t)out[i], 6u) * 64;
    return 4 * abs(out[0]) + 7 * abs(out[1]) < 65536 &&
           4 * abs(out[2]) + 4 * abs(out[3]) < 65536;
}

static void Av1PushGlobalMotion(AVD_PROG_BUILDER *pb, const AVD_AV1_FRAME *f, uint32_t i)
{
    const AVD_AV1_REF_ENTRY *gm = &f->Pic.FrameRefs[i];
    uint32_t shift = 10u;
    int32_t shear[4];
    bool valid = Av1ShearParams(gm->WmMat, shear);

    if (gm->WmType == AVD_AV1_GM_TRANSLATION)
        shift = f->Pic.HighPrecisionMv ? 13u : 14u;

    AvdProgPush(pb, Av1Bits(gm->WmType, 31u, 30u) |
                    Av1Bits((uint32_t)Av1Asr32(gm->WmMat[0], shift), 29u, 15u) |
                    Av1Bits((uint32_t)Av1Asr32(gm->WmMat[1], shift), 14u, 0u));
    AvdProgPush(pb, Av1Bit(valid, 30u) |
                    Av1Bits((uint32_t)(int32_t)Av1Round2Signed((int64_t)gm->WmMat[2], 1u), 29u, 15u) |
                    Av1Bits((uint32_t)(int32_t)Av1Round2Signed((int64_t)gm->WmMat[3], 1u), 14u, 0u));
    AvdProgPush(pb, Av1Bits((uint32_t)Av1Asr32(gm->WmMat[4], 1u), 29u, 15u) |
                    Av1Bits((uint32_t)Av1Asr32(gm->WmMat[5], 1u), 14u, 0u));
    AvdProgPush(pb, Av1Bits((uint32_t)shear[0], 31u, 16u) | Av1Bits((uint32_t)shear[1], 15u, 0u));
    AvdProgPush(pb, Av1Bits((uint32_t)shear[2], 31u, 16u) | Av1Bits((uint32_t)shear[3], 15u, 0u));
}

static void Av1PushReferences(AVD_PROG_BUILDER *pb, const AVD_AV1_PROGRAM_INFO *in)
{
    const AVD_AV1_FRAME *f = in->Frame;

    AvdProgPush(pb, 0u);
    AvdProgPushAddr(pb, in->Work + (uint64_t)in->WorkLayout->MvAboveInfo);
    Av1PushZeros(pb, 4u);

    for (uint32_t i = 0u; i < (f->Intrabc ? 1u : AVD_AV1_REFS); ++i) {
        bool self = f->Intrabc || !in->Ref[i];
        const AVD_AV1_PICTURE *ref = self ? in->Cur : in->Ref[i];
        const AVD_AV1_SURFACE_ADDR *addr = self ? &in->CurAddr : &in->RefAddr[i];

        if (!f->Intrabc)
            Av1PushGlobalMotion(pb, f, i);
        AvdProgPush(pb, AVD_REF_FLAG_CONST | (f->Intrabc ? 0u : (uint32_t)in->Cur->OrderHints[i + 1u]));
        /* References are stored after super-resolution. */
        AvdProgPush(pb, Av1SizeWord(ref->UpscaledW - 1u, ref->CodedH - 1u));
        AvdProgPush(pb, Av1Bits(((ref->CodedH << 14) + f->CodedH / 2u) / f->CodedH, 31u, 16u) |
                        Av1Bits(((ref->UpscaledW << 14) + f->CodedW / 2u) / f->CodedW, 15u, 0u));
        for (uint32_t k = 0u; k < 4u; ++k)
            AvdProgPushAddr(pb, addr->Comp[k]);
    }
}

static void Av1PushHeader(AVD_PROG_BUILDER *pb, const AVD_AV1_PROGRAM_INFO *in)
{
    const AVD_AV1_FRAME *f = in->Frame;
    const AVD_AV1_PIC_PARAMS *pic = &f->Pic;
    const AVD_AV1_WORK_LAYOUT *l = in->WorkLayout;
    bool order_hint = pic->OrderHintBits != 0u;
    bool only_4x4 = pic->TxMode == AVD_AV1_TX_ONLY_4X4;
    uint32_t sel[3];

    AvdProgPush(pb, AVD_OP_HDR | AVD_OP_HDR_CONST | AVD_OP_HDR_FLAG_DECOMP(1u) |
                    AVD_OP_HDR_FLAG_PIPE_STATE(1u) |
                    AVD_OP_HDR_FLAG_INTRA(f->Intra && !f->Intrabc));
    AvdProgPush(pb, AVD_HDR_CODEC_MODE(APPLE_AVD_CODEC_AV1) | Av1Bit(f->Intrabc, 28u));
    /* Stored picture dimensions, then coded frame dimensions. */
    AvdProgPush(pb, Av1SizeWord(f->UpscaledW - 1u, f->CodedH - 1u));
    AvdProgPush(pb, 0u);
    AvdProgPush(pb, Av1SizeWord(f->CodedW - 1u, f->CodedH - 1u));

    AvdProgPush(pb, AVD_HDR_COMMON_CHROMA_FORMAT(1u) |
                    AVD_HDR_COMMON_BIT_DEPTH_C(f->BitDepth - 8u) |
                    AVD_HDR_COMMON_BIT_DEPTH_L(f->BitDepth - 8u) |
                    Av1Bit(pic->JntComp, 0u) |
                    (order_hint ? Av1Bits((uint32_t)pic->OrderHintBits - 1u, 3u, 1u) : 0u) |
                    Av1Bit(order_hint, 4u) |
                    Av1Bit(pic->DualFilter, 5u) |
                    Av1Bit(pic->MaskedCompound, 6u) |
                    Av1Bit(pic->InterintraCompound, 7u) |
                    Av1Bit(pic->IntraEdgeFilter, 8u) |
                    Av1Bit(pic->FilterIntra, 9u) |
                    Av1Bit(pic->Use128x128Superblock, 10u) |
                    Av1Bit(pic->ScreenContentTools, 11u));
    AvdProgPush(pb, Av1FrameFlagsWord(in));
    AvdProgPush(pb, Av1ReferenceWord(in));
    Av1PushSegments(pb, pic);
    AvdProgPush(pb, AVD_HDR_FEAT_VP9);

    Av1MotionFieldRefs(in, sel);
    for (uint32_t i = 0u; i < 3u; ++i) {
        if (!sel[i]) {
            Av1PushZeros(pb, 2u);
            continue;
        }
        const uint8_t *oh = in->Ref[sel[i] - 1u]->OrderHints;
        AvdProgPush(pb, (uint32_t)oh[3] | ((uint32_t)oh[2] << 8) | ((uint32_t)oh[1] << 16) |
                        Av1Bits(pic->UseRefFrameMvs ? sel[i] : 0u, 31u, 29u));
        AvdProgPush(pb, (uint32_t)oh[7] | ((uint32_t)oh[6] << 8) |
                        ((uint32_t)oh[5] << 16) | ((uint32_t)oh[4] << 24));
    }
    Av1PushZeros(pb, 2u);

    AvdProgPushAddr(pb, in->Work + (uint64_t)l->CdfOut);
    AvdProgPushAddr(pb, in->Work + (uint64_t)l->CdfIn);
    AvdProgPushAddr(pb, in->Work + (uint64_t)l->AboveInfo);
    AvdProgPushAddr(pb, in->Seg);
    AvdProgPushAddr(pb, in->PrevSeg);
    AvdProgPushAddr(pb, in->CurAddr.MotionField);
    for (uint32_t i = 0u; i < 3u; ++i)
        AvdProgPushAddr(pb, sel[i] ? in->RefAddr[sel[i] - 1u].MotionField : 0ULL);

    bool qmatrix = pic->QmY != 0xffu;
    AvdProgPush(pb, Av1Bit(pic->DeltaQPresent, 31u) |
                    Av1Bits(pic->DeltaQRes, 30u, 29u) |
                    Av1Bits(pic->BaseQIndex, 28u, 21u) |
                    Av1Bits((uint32_t)(int32_t)pic->YDcDeltaQ, 20u, 14u) |
                    Av1Bits((uint32_t)(int32_t)pic->UDcDeltaQ, 13u, 7u) |
                    Av1Bits((uint32_t)(int32_t)pic->UAcDeltaQ, 6u, 0u));
    AvdProgPush(pb, Av1Bits((uint32_t)(int32_t)pic->VDcDeltaQ, 26u, 20u) |
                    Av1Bits((uint32_t)(int32_t)pic->VAcDeltaQ, 19u, 13u) |
                    Av1Bit(qmatrix, 12u) |
                    (qmatrix ? (Av1Bits(pic->QmY, 11u, 8u) |
                                Av1Bits(pic->QmU, 7u, 4u) |
                                Av1Bits(pic->QmV, 3u, 0u)) : 0u));

    const int8_t *rd = pic->RefDeltas;
    AvdProgPush(pb, Av1Bit(pic->DeltaLfPresent, 31u) |
                    Av1Bits(pic->DeltaLfRes, 30u, 29u) |
                    Av1Bit(pic->DeltaLfMulti, 28u) |
                    Av1Bit(pic->ModeRefDeltaEnabled, 27u) |
                    Av1Bits(pic->SharpnessLevel, 26u, 24u) |
                    Av1Bits(pic->FilterLevel[0], 23u, 18u) |
                    Av1Bits(pic->FilterLevel[1], 17u, 12u) |
                    Av1Bits(pic->FilterLevelU, 11u, 6u) |
                    Av1Bits(pic->FilterLevelV, 5u, 0u));
    for (uint32_t i = 0u; i < 8u; i += 4u) {
        AvdProgPush(pb, Av1Bits((uint32_t)(int32_t)rd[i], 27u, 21u) |
                        Av1Bits((uint32_t)(int32_t)rd[i + 1u], 20u, 14u) |
                        Av1Bits((uint32_t)(int32_t)rd[i + 2u], 13u, 7u) |
                        Av1Bits((uint32_t)(int32_t)rd[i + 3u], 6u, 0u));
    }
    AvdProgPush(pb, Av1Bits((uint32_t)(int32_t)pic->ModeDeltas[0], 13u, 7u) |
                    Av1Bits((uint32_t)(int32_t)pic->ModeDeltas[1], 6u, 0u));

    for (uint32_t i = 0u; i < 4u; ++i) {
        AvdProgPush(pb, (i == 0u ? (Av1Bit(pic->Cdef && !f->Intrabc && !only_4x4, 28u) |
                                    Av1Bits(pic->CdefDamping, 27u, 26u) |
                                    Av1Bits(pic->CdefBits, 25u, 24u)) : 0u) |
                        (Av1CdefStrengths(pic, 2u * i) << 12) |
                        Av1CdefStrengths(pic, 2u * i + 1u));
    }

    AvdProgPush(pb, Av1Bit(pic->Superres, 31u) |
                    (pic->Superres ? Av1Bits((uint32_t)pic->SuperresDenom - 1u, 30u, 28u) : 0u) |
                    Av1Bits(f->UpscaledW - 1u, 16u, 0u));
    AvdProgPush(pb, Av1UpscaleWord(f->CodedW, f->UpscaledW, 0u));
    AvdProgPush(pb, Av1UpscaleWord(f->CodedW, f->UpscaledW, 1u));

    const uint8_t *lr = pic->FrameRestorationType;
    uint32_t unit[3] = { 3u, 3u, 3u };
    if (lr[0] || lr[1] || lr[2]) {
        for (uint32_t i = 0u; i < 3u; ++i) {
            if (pic->Log2RestorationUnitSize[i] >= 5u)
                unit[i] = (uint32_t)pic->Log2RestorationUnitSize[i] - 5u;
        }
    }
    AvdProgPush(pb, Av1Bits(lr[0], 11u, 10u) | Av1Bits(lr[1], 9u, 8u) | Av1Bits(lr[2], 7u, 6u) |
                    Av1Bits(unit[0], 5u, 4u) | Av1Bits(unit[1], 3u, 2u) | Av1Bits(unit[2], 1u, 0u));
    Av1PushZeros(pb, 2u);

    AvdProgPushAddr(pb, in->Work + (uint64_t)l->PipeState);
    AvdProgPushAddr(pb, in->Work + (uint64_t)l->IpAbove);
    AvdProgPushAddr(pb, in->Work + (uint64_t)l->LfAbove);
    AvdProgPushAddr(pb, in->Work + (uint64_t)l->LfAboveInfo);
    AvdProgPushAddr(pb, l->HasLeft ? in->Work + (uint64_t)l->LfLeft : 0ULL);
    AvdProgPushAddr(pb, l->HasLeft ? in->Work + (uint64_t)l->LfLeftInfo : 0ULL);
    AvdProgPushAddr(pb, l->HasSuperresLeft ? in->Work + (uint64_t)l->SuperresLeft : 0ULL);
    AvdProgPushAddr(pb, in->Work + (uint64_t)l->RfAboveInfo);
    AvdProgPushAddr(pb, l->HasLeft ? in->Work + (uint64_t)l->SrLeft : 0ULL);
    AvdProgPushAddr(pb, l->HasLeft ? in->Work + (uint64_t)l->RfLeftInfo : 0ULL);
    AvdProgPushAddr(pb, l->HasLeft ? in->Work + (uint64_t)l->RfLeft : 0ULL);
    AvdProgPush(pb, 0u);

    for (uint32_t i = 0u; i < 4u; ++i)
        AvdProgPushAddr(pb, in->CurAddr.Comp[i]);
    AvdProgPushAddr(pb, 0ULL);
    AvdProgPushAddr(pb, in->Y);
    AvdProgPush(pb, in->BytesPerLine);
    AvdProgPushAddr(pb, in->Uv);
    AvdProgPush(pb, in->BytesPerLine);
    AvdProgPush(pb, 0u);
    AvdProgPush(pb, Av1SizeWord(f->UpscaledW, f->CodedH));

    if (!f->Intra || f->Intrabc)
        Av1PushReferences(pb, in);
}

static void Av1PushTiles(AVD_PROG_BUILDER *pb, const AVD_AV1_PROGRAM_INFO *in)
{
    const AVD_AV1_FRAME *f = in->Frame;
    uint32_t count = f->TileCols * f->TileRows;

    for (uint32_t i = 0u; i < count; ++i) {
        uint32_t col = i % f->TileCols;
        uint32_t row = i / f->TileCols;
        uint64_t data = in->Bitstream + (uint64_t)f->Tiles[i].Offset;
        bool save = !f->Pic.DisableFrameEndUpdateCdf && i == f->Pic.ContextUpdateId;

        AvdProgPushCodedData(pb, data, 0u, f->Tiles[i].Size);
        AvdProgPush(pb, AVD_OP_SL_DIM_START |
                        AVD_OP_SL_DIM_START_Y(f->RowStart[row]) |
                        AVD_OP_SL_DIM_START_X(f->ColStart[col]));
        AvdProgPush(pb, Av1Bit(save, 31u) | Av1Bits(col, 27u, 24u) |
                        Av1Bits((uint32_t)f->RowStart[row + 1u] - 1u, 23u, 12u) |
                        Av1Bits((uint32_t)f->ColStart[col + 1u] - 1u, 11u, 0u));
        AvdProgPush(pb, AVD_OP_EXEC | AVD_OP_EXEC_FLAG_END(i + 1u == count));
    }
}

uint32_t AvdAv1BuildProgram(const AVD_AV1_PROGRAM_INFO *info,
                            uint32_t *words, uint32_t max_words,
                            uint32_t *out_pp_kicks)
{
    if (!info || !info->Frame || !info->Cur || !info->WorkLayout || !words || max_words == 0u)
        return 0u;

    AVD_PROG_BUILDER pb;
    AvdProgInit(&pb, words, max_words);

    AvdProgPush(&pb, AVD_OP_EXEC | AvdExecStartFlag(info->HwVersion));
    Av1PushHeader(&pb, info);
    Av1PushTiles(&pb, info);

    if (pb.Overflow)
        return 0u;
    if (out_pp_kicks)
        *out_pp_kicks = info->Frame->TileCols * info->Frame->TileRows;
    return pb.Count;
}
