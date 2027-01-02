/* SPDX-License-Identifier: MIT */
/*
 * AvdHevcCore.c - Portable MIT C11 HEVC (H.265) bitstream parser, RPS/DPB
 * manager, and Apple AVD v4/v5 hardware instruction-stream builder.
 */
#include "AvdHevcCore.h"

#include <limits.h>
#include <string.h>

/* ITU-T H.265 Table 7-5 / 7-6 default scaling lists (in raster order). */
static const uint8_t kHevcDefault8x8Intra[64] = {
    16, 16, 16, 16, 17, 18, 21, 24,
    16, 16, 16, 16, 17, 19, 22, 25,
    16, 16, 17, 18, 20, 22, 25, 29,
    16, 16, 18, 21, 24, 27, 31, 36,
    17, 17, 20, 24, 30, 35, 41, 48,
    18, 19, 22, 27, 35, 44, 54, 65,
    21, 22, 25, 31, 41, 54, 70, 88,
    24, 25, 29, 36, 48, 65, 88, 115
};

static const uint8_t kHevcDefault8x8Inter[64] = {
    16, 16, 16, 16, 17, 18, 20, 24,
    16, 16, 16, 17, 18, 20, 24, 25,
    16, 16, 17, 18, 20, 24, 25, 28,
    16, 17, 18, 20, 24, 25, 28, 33,
    17, 18, 20, 24, 25, 28, 33, 41,
    18, 20, 24, 25, 28, 33, 41, 54,
    20, 24, 25, 28, 33, 41, 54, 71,
    24, 25, 28, 33, 41, 54, 71, 91
};

/* ITU-T H.265 6.5.3 up-right diagonal scan order for 4x4 and 8x8 blocks. */
static const uint8_t kHevcDiagScan4x4[16] = {
     0,  4,  1,  8,
     5,  2, 12,  9,
     6,  3, 13, 10,
     7, 14, 11, 15
};

static const uint8_t kHevcDiagScan8x8[64] = {
     0,  8,  1, 16,  9,  2, 24, 17,
    10,  3, 32, 25, 18, 11,  4, 40,
    33, 26, 19, 12,  5, 48, 41, 34,
    27, 20, 13,  6, 56, 49, 42, 35,
    28, 21, 14,  7, 57, 50, 43, 36,
    29, 22, 15, 58, 51, 44, 37, 30,
    23, 59, 52, 45, 38, 31, 60, 53,
    46, 39, 61, 54, 47, 62, 55, 63
};

static uint32_t AvdCeilLog2U32(uint32_t v)
{
    if (v <= 1u)
        return 0u;
    uint32_t bits = 0u;
    uint32_t x = v - 1u;
    while (x > 0u) {
        x >>= 1;
        bits++;
    }
    return bits;
}

static void AvdHevcInitDefaultScalingList(AVD_HEVC_SCALING_LIST *sl)
{
    memset(sl, 0, sizeof(*sl));
    for (uint32_t i = 0; i < 6u; ++i) {
        memset(sl->Sl4x4[i], 16, 16u);
        memcpy(sl->Sl8x8[i], (i < 3u) ? kHevcDefault8x8Intra : kHevcDefault8x8Inter, 64u);
        memcpy(sl->Sl16x16[i], (i < 3u) ? kHevcDefault8x8Intra : kHevcDefault8x8Inter, 64u);
        sl->Dc16x16[i] = 16u;
    }
    memcpy(sl->Sl32x32[0], kHevcDefault8x8Intra, 64u);
    memcpy(sl->Sl32x32[1], kHevcDefault8x8Inter, 64u);
    sl->Dc32x32[0] = 16u;
    sl->Dc32x32[1] = 16u;
}

static bool AvdHevcParseProfileTierLevel(AVD_BIT_READER *br, bool profile_present,
                                         uint8_t max_sub_layers_minus1,
                                         uint8_t *out_profile_idc, uint8_t *out_level_idc)
{
    if (profile_present) {
        (void)AvdBrReadBits(br, 2u); /* general_profile_space */
        (void)AvdBrReadBit(br);      /* general_tier_flag */
        uint32_t pidc = AvdBrReadBits(br, 5u);
        if (out_profile_idc)
            *out_profile_idc = (uint8_t)pidc;
        AvdBrSkipBits(br, 32u); /* general_profile_compatibility_flag[32] */
        AvdBrSkipBits(br, 48u); /* progressive/interlaced/non_packed/frame_only + 44 reserved */
    }
    uint32_t lvl = AvdBrReadBits(br, 8u);
    if (out_level_idc)
        *out_level_idc = (uint8_t)lvl;
    if (br->Error)
        return false;

    bool sub_prof[8] = {false};
    bool sub_lvl[8] = {false};
    for (uint8_t i = 0; i < max_sub_layers_minus1; ++i) {
        sub_prof[i] = AvdBrReadBit(br) != 0u;
        sub_lvl[i] = AvdBrReadBit(br) != 0u;
    }
    if (max_sub_layers_minus1 > 0u) {
        for (uint8_t i = max_sub_layers_minus1; i < 8u; ++i)
            AvdBrSkipBits(br, 2u);
    }
    for (uint8_t i = 0; i < max_sub_layers_minus1; ++i) {
        if (sub_prof[i])
            AvdBrSkipBits(br, 88u);
        if (sub_lvl[i])
            AvdBrSkipBits(br, 8u);
    }
    return !br->Error;
}

static bool AvdHevcParseScalingListData(AVD_BIT_READER *br, AVD_HEVC_SCALING_LIST *sl)
{
    AvdHevcInitDefaultScalingList(sl);

    for (uint32_t size_id = 0; size_id < 4u; ++size_id) {
        uint32_t step = (size_id == 3u) ? 3u : 1u;
        for (uint32_t matrix_id = 0; matrix_id < 6u; matrix_id += step) {
            uint8_t *dst = NULL;
            uint32_t cnt = (size_id == 0u) ? 16u : 64u;
            if (size_id == 0u) dst = sl->Sl4x4[matrix_id];
            else if (size_id == 1u) dst = sl->Sl8x8[matrix_id];
            else if (size_id == 2u) dst = sl->Sl16x16[matrix_id];
            else dst = sl->Sl32x32[matrix_id == 0u ? 0u : 1u];

            bool pred_mode = AvdBrReadBit(br) != 0u;
            if (br->Error)
                return false;

            if (!pred_mode) {
                uint32_t delta = AvdBrReadUe(br);
                if (br->Error)
                    return false;
                if (delta == 0u) {
                    /* Default matrix (already initialized). */
                    if (size_id == 3u)
                        sl->ExplicitMask |= (1u << (size_id * 6u + matrix_id));
                } else {
                    uint32_t step_d = delta * step;
                    if (step_d > matrix_id)
                        return false;
                    uint32_t ref_id = matrix_id - step_d;
                    if (size_id == 0u) memcpy(dst, sl->Sl4x4[ref_id], 16u);
                    else if (size_id == 1u) memcpy(dst, sl->Sl8x8[ref_id], 64u);
                    else if (size_id == 2u) {
                        memcpy(dst, sl->Sl16x16[ref_id], 64u);
                        sl->Dc16x16[matrix_id] = sl->Dc16x16[ref_id];
                    } else {
                        memcpy(dst, sl->Sl32x32[ref_id == 0u ? 0u : 1u], 64u);
                        sl->Dc32x32[matrix_id == 0u ? 0u : 1u] = sl->Dc32x32[ref_id == 0u ? 0u : 1u];
                    }
                    sl->ExplicitMask |= (1u << (size_id * 6u + matrix_id));
                }
            } else {
                int32_t next_coef = 8;
                if (size_id > 1u) {
                    int32_t dc_m8 = AvdBrReadSe(br);
                    if (br->Error || dc_m8 < -7 || dc_m8 > 247)
                        return false;
                    next_coef = dc_m8 + 8;
                    if (size_id == 2u)
                        sl->Dc16x16[matrix_id] = (uint8_t)next_coef;
                    else
                        sl->Dc32x32[matrix_id == 0u ? 0u : 1u] = (uint8_t)next_coef;
                }
                const uint8_t *scan = (size_id == 0u) ? kHevcDiagScan4x4 : kHevcDiagScan8x8;
                for (uint32_t i = 0; i < cnt; ++i) {
                    int32_t delta = AvdBrReadSe(br);
                    if (br->Error || delta < -128 || delta > 127)
                        return false;
                    next_coef = (next_coef + delta + 256) & 0xff;
                    if (next_coef == 0)
                        return false;
                    dst[scan[i]] = (uint8_t)next_coef;
                }
                sl->ExplicitMask |= (1u << (size_id * 6u + matrix_id));
            }
        }
    }
    return !br->Error;
}

/* ITU-T H.265 7.3.7 st_ref_pic_set() */
static bool AvdHevcParseStRps(AVD_BIT_READER *br, uint32_t st_rps_idx,
                              uint32_t num_st_rps_sps,
                              const AVD_HEVC_ST_RPS *sps_rps_table,
                              AVD_HEVC_ST_RPS *out)
{
    memset(out, 0, sizeof(*out));
    bool inter_pred = false;
    if (st_rps_idx != 0u)
        inter_pred = AvdBrReadBit(br) != 0u;
    if (br->Error)
        return false;

    if (inter_pred) {
        uint32_t delta_idx_m1 = 0u;
        if (st_rps_idx == num_st_rps_sps)
            delta_idx_m1 = AvdBrReadUe(br);
        if (br->Error || delta_idx_m1 + 1u > st_rps_idx)
            return false;
        uint32_t ref_idx = st_rps_idx - (delta_idx_m1 + 1u);
        const AVD_HEVC_ST_RPS *ref = &sps_rps_table[ref_idx];

        uint32_t sign = AvdBrReadBit(br);
        uint32_t abs_delta_m1 = AvdBrReadUe(br);
        if (br->Error || abs_delta_m1 > 32767u)
            return false;
        int32_t delta_rps = (sign ? -1 : 1) * (int32_t)(abs_delta_m1 + 1u);

        uint8_t used_by_curr[AVD_HEVC_MAX_REFS + 1u] = {0};
        uint8_t use_delta[AVD_HEVC_MAX_REFS + 1u] = {0};
        uint32_t ref_total = ref->NumDeltaPocs;
        if (ref_total > AVD_HEVC_MAX_REFS)
            return false;

        for (uint32_t j = 0; j <= ref_total; ++j) {
            used_by_curr[j] = (uint8_t)AvdBrReadBit(br);
            if (!used_by_curr[j])
                use_delta[j] = (uint8_t)AvdBrReadBit(br);
            else
                use_delta[j] = 1u;
            if (br->Error)
                return false;
        }

        /* Derive negative pics (S0) per H.265 equations (7-59) & (7-61). */
        uint32_t i = 0u;
        for (int32_t j = (int32_t)ref->NumPositivePics - 1; j >= 0; --j) {
            int32_t dpoc = ref->DeltaPocS1[j] + delta_rps;
            uint32_t rpos = (uint32_t)ref->NumNegativePics + (uint32_t)j;
            if (dpoc < 0 && use_delta[rpos]) {
                if (i >= AVD_HEVC_MAX_REFS) return false;
                out->DeltaPocS0[i] = dpoc;
                out->UsedByCurrPicS0[i] = used_by_curr[rpos];
                i++;
            }
        }
        if (delta_rps < 0 && use_delta[ref_total]) {
            if (i >= AVD_HEVC_MAX_REFS) return false;
            out->DeltaPocS0[i] = delta_rps;
            out->UsedByCurrPicS0[i] = used_by_curr[ref_total];
            i++;
        }
        for (uint32_t j = 0; j < ref->NumNegativePics; ++j) {
            int32_t dpoc = ref->DeltaPocS0[j] + delta_rps;
            if (dpoc < 0 && use_delta[j]) {
                if (i >= AVD_HEVC_MAX_REFS) return false;
                out->DeltaPocS0[i] = dpoc;
                out->UsedByCurrPicS0[i] = used_by_curr[j];
                i++;
            }
        }
        out->NumNegativePics = (uint8_t)i;

        /* Derive positive pics (S1) per H.265 equations (7-60) & (7-62). */
        i = 0u;
        for (int32_t j = (int32_t)ref->NumNegativePics - 1; j >= 0; --j) {
            int32_t dpoc = ref->DeltaPocS0[j] + delta_rps;
            if (dpoc > 0 && use_delta[j]) {
                if (i >= AVD_HEVC_MAX_REFS) return false;
                out->DeltaPocS1[i] = dpoc;
                out->UsedByCurrPicS1[i] = used_by_curr[j];
                i++;
            }
        }
        if (delta_rps > 0 && use_delta[ref_total]) {
            if (i >= AVD_HEVC_MAX_REFS) return false;
            out->DeltaPocS1[i] = delta_rps;
            out->UsedByCurrPicS1[i] = used_by_curr[ref_total];
            i++;
        }
        for (uint32_t j = 0; j < ref->NumPositivePics; ++j) {
            int32_t dpoc = ref->DeltaPocS1[j] + delta_rps;
            uint32_t rpos = (uint32_t)ref->NumNegativePics + j;
            if (dpoc > 0 && use_delta[rpos]) {
                if (i >= AVD_HEVC_MAX_REFS) return false;
                out->DeltaPocS1[i] = dpoc;
                out->UsedByCurrPicS1[i] = used_by_curr[rpos];
                i++;
            }
        }
        out->NumPositivePics = (uint8_t)i;
        if ((uint32_t)out->NumNegativePics + (uint32_t)out->NumPositivePics > AVD_HEVC_MAX_REFS)
            return false;
        out->NumDeltaPocs = (uint8_t)(out->NumNegativePics + out->NumPositivePics);
        return true;
    }

    uint32_t num_neg = AvdBrReadUe(br);
    uint32_t num_pos = AvdBrReadUe(br);
    if (br->Error || num_neg > AVD_HEVC_MAX_REFS || num_pos > AVD_HEVC_MAX_REFS ||
        num_neg + num_pos > AVD_HEVC_MAX_REFS)
        return false;

    out->NumNegativePics = (uint8_t)num_neg;
    out->NumPositivePics = (uint8_t)num_pos;
    out->NumDeltaPocs = (uint8_t)(num_neg + num_pos);

    int32_t prev = 0;
    for (uint32_t i = 0; i < num_neg; ++i) {
        uint32_t delta_m1 = AvdBrReadUe(br);
        uint32_t used = AvdBrReadBit(br);
        if (br->Error || delta_m1 > 32767u)
            return false;
        prev -= (int32_t)(delta_m1 + 1u);
        out->DeltaPocS0[i] = prev;
        out->UsedByCurrPicS0[i] = (uint8_t)used;
    }

    prev = 0;
    for (uint32_t i = 0; i < num_pos; ++i) {
        uint32_t delta_m1 = AvdBrReadUe(br);
        uint32_t used = AvdBrReadBit(br);
        if (br->Error || delta_m1 > 32767u)
            return false;
        prev += (int32_t)(delta_m1 + 1u);
        out->DeltaPocS1[i] = prev;
        out->UsedByCurrPicS1[i] = (uint8_t)used;
    }
    return !br->Error;
}

void AvdHevcInit(AVD_HEVC_CTX *ctx, uint32_t quirks)
{
    memset(ctx, 0, sizeof(*ctx));
    ctx->ActiveSpsId = -1;
    ctx->ActivePpsId = -1;
    ctx->Quirks = quirks;
    ctx->FirstPicAfterSeek = true;
}

void AvdHevcResetDpb(AVD_HEVC_CTX *ctx)
{
    for (uint32_t i = 0; i < AVD_HEVC_MAX_DPB_SLOTS; ++i) {
        uint64_t fi = ctx->Dpb[i].FrameIova;
        uint64_t yi = ctx->Dpb[i].YIova;
        uint64_t uvi = ctx->Dpb[i].UvIova;
        uint64_t ci = ctx->Dpb[i].CompIova;
        uint64_t mi = ctx->Dpb[i].MvIova;
        void *ck = ctx->Dpb[i].UserCookie;
        memset(&ctx->Dpb[i], 0, sizeof(ctx->Dpb[i]));
        ctx->Dpb[i].FrameIova = fi;
        ctx->Dpb[i].YIova = yi;
        ctx->Dpb[i].UvIova = uvi;
        ctx->Dpb[i].CompIova = ci;
        ctx->Dpb[i].MvIova = mi;
        ctx->Dpb[i].UserCookie = ck;
    }
    ctx->PrevTid0PicPoc = 0;
    ctx->LastPicWasIntra = false;
    ctx->FirstPicAfterSeek = true;
    ctx->NoRaslOutputFlag = false;
}

static bool AvdHevcExtradataNalCb(void *vctx, const uint8_t *nal, size_t size)
{
    AVD_HEVC_CTX *ctx = (AVD_HEVC_CTX *)vctx;
    if (!nal || size < 2u)
        return false;
    uint8_t ntype = (nal[0] >> 1) & 0x3fu;
    if (ntype == AVD_HEVC_NAL_VPS)
        return AvdHevcParseVps(ctx, nal, size, NULL);
    if (ntype == AVD_HEVC_NAL_SPS)
        return AvdHevcParseSps(ctx, nal, size, NULL);
    if (ntype == AVD_HEVC_NAL_PPS)
        return AvdHevcParsePps(ctx, nal, size, NULL);
    return true;
}

bool AvdHevcParseExtradata(AVD_HEVC_CTX *ctx, const uint8_t *data, size_t size)
{
    if (!ctx || !data || size == 0u)
        return false;

    if (AvdIsAnnexB(data, size)) {
        AVD_NAL_ITER it;
        AVD_NAL_SLICE nal;
        AvdNalIterInitAnnexB(&it, data, size);
        bool parsed_any = false;
        while (AvdNalIterNext(&it, &nal)) {
            if (nal.Size < 2u)
                continue;
            uint8_t ntype = (nal.Data[0] >> 1) & 0x3fu;
            if (ntype == AVD_HEVC_NAL_VPS) {
                if (!AvdHevcParseVps(ctx, nal.Data, nal.Size, NULL))
                    return false;
                parsed_any = true;
            } else if (ntype == AVD_HEVC_NAL_SPS) {
                if (!AvdHevcParseSps(ctx, nal.Data, nal.Size, NULL))
                    return false;
                parsed_any = true;
            } else if (ntype == AVD_HEVC_NAL_PPS) {
                if (!AvdHevcParsePps(ctx, nal.Data, nal.Size, NULL))
                    return false;
                parsed_any = true;
            }
        }
        ctx->NalLengthSize = 0u;
        return parsed_any;
    }

    uint8_t len_size = 0u;
    if (AvdParseHvccExtradata(data, size, &len_size, AvdHevcExtradataNalCb, ctx)) {
        ctx->NalLengthSize = len_size;
        return true;
    }

    /* Windows MF MPEG2VIDEOINFO HVC1 sequence header: 2-byte BE length-prefixed NALs. */
    if (AvdParseLen2Extradata(data, size, AvdHevcExtradataNalCb, ctx))
        return true;
    return false;
}

static bool AvdHevcParseNalHeader(const uint8_t *nal, size_t size,
                                  uint8_t *out_type, uint8_t *out_tid)
{
    if (!nal || size < 2u)
        return false;
    if ((nal[0] & 0x80u) != 0u)
        return false;
    uint8_t ntype = (nal[0] >> 1) & 0x3fu;
    uint8_t layer_id = (uint8_t)(((nal[0] & 0x01u) << 5) | ((nal[1] >> 3) & 0x1fu));
    uint8_t tid_plus1 = nal[1] & 0x07u;
    if (layer_id != 0u || tid_plus1 == 0u)
        return false;
    if (out_type) *out_type = ntype;
    if (out_tid) *out_tid = (uint8_t)(tid_plus1 - 1u);
    return true;
}

bool AvdHevcParseVps(AVD_HEVC_CTX *ctx, const uint8_t *nal, size_t size, uint8_t *out_vps_id)
{
    uint8_t ntype = 0u;
    if (!ctx || !AvdHevcParseNalHeader(nal, size, &ntype, NULL) || ntype != AVD_HEVC_NAL_VPS)
        return false;

    AVD_BIT_READER br;
    AvdBrInit(&br, nal + 2u, size - 2u);

    AVD_HEVC_VPS vps;
    memset(&vps, 0, sizeof(vps));
    vps.VpsId = (uint8_t)AvdBrReadBits(&br, 4u);
    AvdBrSkipBits(&br, 8u); /* base_layer_internal(1)+available(1)+max_layers_minus1(6) */
    vps.MaxSubLayersMinus1 = (uint8_t)AvdBrReadBits(&br, 3u);
    (void)AvdBrReadBit(&br); /* vps_temporal_id_nesting_flag */
    AvdBrSkipBits(&br, 16u); /* reserved_0xffff */
    if (br.Error || vps.MaxSubLayersMinus1 > 6u)
        return false;

    if (!AvdHevcParseProfileTierLevel(&br, true, vps.MaxSubLayersMinus1,
                                      &vps.GeneralProfileIdc, &vps.GeneralLevelIdc))
        return false;

    vps.Valid = true;
    ctx->Vps[vps.VpsId] = vps;
    if (out_vps_id)
        *out_vps_id = vps.VpsId;
    return true;
}

bool AvdHevcParseSps(AVD_HEVC_CTX *ctx, const uint8_t *nal, size_t size, uint8_t *out_sps_id)
{
    uint8_t ntype = 0u;
    if (!ctx || !AvdHevcParseNalHeader(nal, size, &ntype, NULL) || ntype != AVD_HEVC_NAL_SPS)
        return false;

    AVD_BIT_READER br;
    AvdBrInit(&br, nal + 2u, size - 2u);

    AVD_HEVC_SPS sps;
    memset(&sps, 0, sizeof(sps));
    AvdHevcInitDefaultScalingList(&sps.ScalingList);

    sps.VpsId = (uint8_t)AvdBrReadBits(&br, 4u);
    sps.MaxSubLayersMinus1 = (uint8_t)AvdBrReadBits(&br, 3u);
    (void)AvdBrReadBit(&br); /* sps_temporal_id_nesting_flag */
    if (br.Error || sps.MaxSubLayersMinus1 > 6u)
        return false;

    if (!AvdHevcParseProfileTierLevel(&br, true, sps.MaxSubLayersMinus1,
                                      &sps.GeneralProfileIdc, &sps.GeneralLevelIdc))
        return false;

    uint32_t sps_id = AvdBrReadUe(&br);
    uint32_t cf = AvdBrReadUe(&br);
    if (br.Error || sps_id >= AVD_HEVC_MAX_SPS || cf > 3u)
        return false;
    sps.SpsId = (uint8_t)sps_id;
    sps.ChromaFormatIdc = (uint8_t)cf;
    if (cf == 3u)
        sps.SeparateColourPlaneFlag = AvdBrReadBit(&br) != 0u;

    uint32_t w = AvdBrReadUe(&br);
    uint32_t h = AvdBrReadUe(&br);
    if (br.Error || w < AVD_MIN_CODED_DIM || w > AVD_MAX_CODED_WIDTH ||
        h < AVD_MIN_CODED_DIM || h > AVD_MAX_CODED_HEIGHT)
        return false;
    sps.PicWidthInLumaSamples = w;
    sps.PicHeightInLumaSamples = h;

    sps.ConformanceWindowFlag = AvdBrReadBit(&br) != 0u;
    if (sps.ConformanceWindowFlag) {
        sps.ConfWinLeft = AvdBrReadUe(&br);
        sps.ConfWinRight = AvdBrReadUe(&br);
        sps.ConfWinTop = AvdBrReadUe(&br);
        sps.ConfWinBottom = AvdBrReadUe(&br);
        if (br.Error)
            return false;
    }

    uint32_t bd_l = AvdBrReadUe(&br);
    uint32_t bd_c = AvdBrReadUe(&br);
    uint32_t log2_poc = AvdBrReadUe(&br);
    if (br.Error || bd_l > 6u || bd_c > 6u || log2_poc > 12u)
        return false;
    sps.BitDepthLumaMinus8 = (uint8_t)bd_l;
    sps.BitDepthChromaMinus8 = (uint8_t)bd_c;
    sps.Log2MaxPicOrderCntLsbMinus4 = (uint8_t)log2_poc;

    bool sub_ord = AvdBrReadBit(&br) != 0u;
    uint8_t start_sl = sub_ord ? 0u : sps.MaxSubLayersMinus1;
    for (uint8_t i = start_sl; i <= sps.MaxSubLayersMinus1; ++i) {
        uint32_t max_buf = AvdBrReadUe(&br);
        uint32_t max_reord = AvdBrReadUe(&br);
        (void)AvdBrReadUe(&br); /* max_latency_increase_plus1 */
        if (br.Error || max_buf > 15u || max_reord > 15u)
            return false;
        sps.MaxDecPicBufferingMinus1 = (uint8_t)max_buf;
        sps.MaxNumReorderPics = (uint8_t)max_reord;
    }

    uint32_t min_cb_m3 = AvdBrReadUe(&br);
    uint32_t diff_cb = AvdBrReadUe(&br);
    uint32_t min_tb_m2 = AvdBrReadUe(&br);
    uint32_t diff_tb = AvdBrReadUe(&br);
    uint32_t depth_inter = AvdBrReadUe(&br);
    uint32_t depth_intra = AvdBrReadUe(&br);
    if (br.Error || min_cb_m3 > 3u || diff_cb > 3u || min_tb_m2 > 3u || diff_tb > 3u ||
        depth_inter > 4u || depth_intra > 4u)
        return false;

    sps.Log2MinCbSizeMinus3 = (uint8_t)min_cb_m3;
    sps.Log2DiffMaxMinCbSize = (uint8_t)diff_cb;
    sps.Log2MinTbSizeMinus2 = (uint8_t)min_tb_m2;
    sps.Log2DiffMaxMinTbSize = (uint8_t)diff_tb;
    sps.MaxTransformHierarchyDepthInter = (uint8_t)depth_inter;
    sps.MaxTransformHierarchyDepthIntra = (uint8_t)depth_intra;

    sps.Log2MinCbSize = (uint8_t)(min_cb_m3 + 3u);
    sps.Log2CtbSize = (uint8_t)(sps.Log2MinCbSize + diff_cb);
    if (sps.Log2CtbSize < 4u || sps.Log2CtbSize > 6u)
        return false; /* H.265 7.4.3.2.1: CTB size must be 16, 32, or 64 */
    uint32_t min_cb = 1u << sps.Log2MinCbSize;
    if ((w % min_cb) != 0u || (h % min_cb) != 0u)
        return false;

    uint32_t ctb_sz = 1u << sps.Log2CtbSize;
    sps.CtbWidth = (w + ctb_sz - 1u) >> sps.Log2CtbSize;
    sps.CtbHeight = (h + ctb_sz - 1u) >> sps.Log2CtbSize;
    sps.PicSizeInCtbs = sps.CtbWidth * sps.CtbHeight;

    sps.ScalingListEnabledFlag = AvdBrReadBit(&br) != 0u;
    if (sps.ScalingListEnabledFlag) {
        sps.SpsScalingListDataPresentFlag = AvdBrReadBit(&br) != 0u;
        if (sps.SpsScalingListDataPresentFlag) {
            if (!AvdHevcParseScalingListData(&br, &sps.ScalingList))
                return false;
        }
    }

    sps.AmpEnabledFlag = AvdBrReadBit(&br) != 0u;
    sps.SaoEnabledFlag = AvdBrReadBit(&br) != 0u;
    sps.PcmEnabledFlag = AvdBrReadBit(&br) != 0u;
    if (sps.PcmEnabledFlag) {
        sps.PcmBitDepthLumaMinus1 = (uint8_t)AvdBrReadBits(&br, 4u);
        sps.PcmBitDepthChromaMinus1 = (uint8_t)AvdBrReadBits(&br, 4u);
        uint32_t min_pcm = AvdBrReadUe(&br);
        uint32_t diff_pcm = AvdBrReadUe(&br);
        sps.PcmLoopFilterDisabledFlag = AvdBrReadBit(&br) != 0u;
        if (br.Error || min_pcm > 3u || diff_pcm > 3u)
            return false;
        sps.Log2MinPcmCbSizeMinus3 = (uint8_t)min_pcm;
        sps.Log2DiffMaxMinPcmCbSize = (uint8_t)diff_pcm;
    }

    uint32_t num_st_rps = AvdBrReadUe(&br);
    if (br.Error || num_st_rps > 64u)
        return false;
    sps.NumShortTermRefPicSets = (uint8_t)num_st_rps;
    for (uint32_t i = 0; i < num_st_rps; ++i) {
        if (!AvdHevcParseStRps(&br, i, num_st_rps, sps.StRps, &sps.StRps[i]))
            return false;
    }

    sps.LongTermRefPicsPresentFlag = AvdBrReadBit(&br) != 0u;
    if (sps.LongTermRefPicsPresentFlag) {
        uint32_t num_lt = AvdBrReadUe(&br);
        if (br.Error || num_lt > AVD_HEVC_MAX_LT_SPS)
            return false;
        sps.NumLongTermRefPicsSps = (uint8_t)num_lt;
        uint32_t poc_bits = (uint32_t)sps.Log2MaxPicOrderCntLsbMinus4 + 4u;
        for (uint32_t i = 0; i < num_lt; ++i) {
            sps.LtRefPicPocLsbSps[i] = AvdBrReadBits(&br, poc_bits);
            sps.UsedByCurrPicLtSpsFlag[i] = (uint8_t)AvdBrReadBit(&br);
            if (br.Error)
                return false;
        }
    }

    sps.TemporalMvpEnabledFlag = AvdBrReadBit(&br) != 0u;
    sps.StrongIntraSmoothingEnabledFlag = AvdBrReadBit(&br) != 0u;
    if (br.Error)
        return false;

    /* Optional ITU-T H.265 E.2.1 vui_parameters() (SAR, colorimetry, timing). */
    if (AvdBrMoreRbspData(&br) && AvdBrReadBit(&br) != 0u) {
        if (AvdBrReadBit(&br)) { /* aspect_ratio_info_present_flag */
            uint32_t ar_idc = AvdBrReadBits(&br, 8u);
            if (ar_idc == 255u) {
                uint32_t sw = AvdBrReadBits(&br, 16u);
                uint32_t sh = AvdBrReadBits(&br, 16u);
                if (!br.Error && sw > 0u && sh > 0u) {
                    sps.Vui.HasSar = true;
                    sps.Vui.SarNum = sw;
                    sps.Vui.SarDen = sh;
                }
            } else if (!br.Error) {
                uint32_t sn = 0u, sd = 0u;
                if (AvdLookupSarIdc(ar_idc, &sn, &sd)) {
                    sps.Vui.HasSar = true;
                    sps.Vui.SarNum = sn;
                    sps.Vui.SarDen = sd;
                }
            }
        }
        if (AvdBrReadBit(&br)) /* overscan_info_present_flag */
            (void)AvdBrReadBit(&br);
        if (AvdBrReadBit(&br)) { /* video_signal_type_present_flag */
            AvdBrSkipBits(&br, 3u); /* video_format */
            bool full_range = AvdBrReadBit(&br) != 0u;
            bool col_desc = AvdBrReadBit(&br) != 0u;
            uint8_t prim = 2u, xfer = 2u, mat = 2u;
            if (col_desc) {
                prim = (uint8_t)AvdBrReadBits(&br, 8u);
                xfer = (uint8_t)AvdBrReadBits(&br, 8u);
                mat = (uint8_t)AvdBrReadBits(&br, 8u);
            }
            if (!br.Error) {
                sps.Vui.HasColor = true;
                sps.Vui.VideoFullRange = full_range;
                sps.Vui.ColourPrimaries = prim;
                sps.Vui.TransferCharacteristics = xfer;
                sps.Vui.MatrixCoeffs = mat;
            }
        }
        if (AvdBrReadBit(&br)) { /* chroma_loc_info_present_flag */
            (void)AvdBrReadUe(&br);
            (void)AvdBrReadUe(&br);
        }
        AvdBrSkipBits(&br, 3u); /* neutral_chroma, field_seq, frame_field_info */
        if (AvdBrReadBit(&br)) { /* default_display_window_flag */
            (void)AvdBrReadUe(&br);
            (void)AvdBrReadUe(&br);
            (void)AvdBrReadUe(&br);
            (void)AvdBrReadUe(&br);
        }
        if (AvdBrReadBit(&br)) { /* vui_timing_info_present_flag */
            uint32_t num_units = AvdBrReadBits(&br, 32u);
            uint32_t time_scale = AvdBrReadBits(&br, 32u);
            /* H.265 E.3.1: frame rate = vui_time_scale / vui_num_units_in_tick. */
            if (!br.Error && num_units > 0u && time_scale > 0u) {
                sps.Vui.HasTiming = true;
                sps.Vui.FpsNum = time_scale;
                sps.Vui.FpsDen = num_units;
            }
        }
    }

    /* Validate hardware-supported format: 4:2:0, equal 8-bit or 10-bit depth. */
    if (sps.ChromaFormatIdc != 1u || sps.SeparateColourPlaneFlag)
        return false;
    if (sps.BitDepthLumaMinus8 != sps.BitDepthChromaMinus8)
        return false;
    if (sps.BitDepthLumaMinus8 != 0u && sps.BitDepthLumaMinus8 != 2u)
        return false;

    if (sps.ConfWinLeft > (w / 2u) || sps.ConfWinRight > (w / 2u) ||
        sps.ConfWinTop > (h / 2u) || sps.ConfWinBottom > (h / 2u))
        return false;
    uint32_t cx = (sps.ConfWinLeft + sps.ConfWinRight) * 2u;
    uint32_t cy = (sps.ConfWinTop + sps.ConfWinBottom) * 2u;
    if (cx >= w || cy >= h)
        return false;
    sps.DisplayWidth = w - cx;
    sps.DisplayHeight = h - cy;

    sps.Valid = true;
    ctx->Sps[sps.SpsId] = sps;
    ctx->ActiveSpsId = (int32_t)sps.SpsId;
    if (out_sps_id)
        *out_sps_id = sps.SpsId;
    return true;
}

bool AvdHevcParsePps(AVD_HEVC_CTX *ctx, const uint8_t *nal, size_t size, uint8_t *out_pps_id)
{
    uint8_t ntype = 0u;
    if (!ctx || !AvdHevcParseNalHeader(nal, size, &ntype, NULL) || ntype != AVD_HEVC_NAL_PPS)
        return false;

    AVD_BIT_READER br;
    AvdBrInit(&br, nal + 2u, size - 2u);

    AVD_HEVC_PPS pps;
    memset(&pps, 0, sizeof(pps));
    AvdHevcInitDefaultScalingList(&pps.ScalingList);

    uint32_t pps_id = AvdBrReadUe(&br);
    uint32_t sps_id = AvdBrReadUe(&br);
    if (br.Error || pps_id >= AVD_HEVC_MAX_PPS || sps_id >= AVD_HEVC_MAX_SPS)
        return false;
    pps.PpsId = (uint8_t)pps_id;
    pps.SpsId = (uint8_t)sps_id;

    pps.DependentSliceSegmentsEnabledFlag = AvdBrReadBit(&br) != 0u;
    pps.OutputFlagPresentFlag = AvdBrReadBit(&br) != 0u;
    pps.NumExtraSliceHeaderBits = (uint8_t)AvdBrReadBits(&br, 3u);
    pps.SignDataHidingEnabledFlag = AvdBrReadBit(&br) != 0u;
    pps.CabacInitPresentFlag = AvdBrReadBit(&br) != 0u;

    uint32_t l0_def = AvdBrReadUe(&br);
    uint32_t l1_def = AvdBrReadUe(&br);
    int32_t init_qp = AvdBrReadSe(&br);
    if (br.Error || l0_def > 14u || l1_def > 14u || init_qp < -38 || init_qp > 25)
        return false;
    pps.NumRefIdxL0DefaultActiveMinus1 = (uint8_t)l0_def;
    pps.NumRefIdxL1DefaultActiveMinus1 = (uint8_t)l1_def;
    pps.InitQpMinus26 = (int8_t)init_qp;

    pps.ConstrainedIntraPredFlag = AvdBrReadBit(&br) != 0u;
    pps.TransformSkipEnabledFlag = AvdBrReadBit(&br) != 0u;
    pps.CuQpDeltaEnabledFlag = AvdBrReadBit(&br) != 0u;
    if (pps.CuQpDeltaEnabledFlag) {
        uint32_t d = AvdBrReadUe(&br);
        if (br.Error || d > 4u)
            return false;
        pps.DiffCuQpDeltaDepth = (uint8_t)d;
    }

    int32_t cb_off = AvdBrReadSe(&br);
    int32_t cr_off = AvdBrReadSe(&br);
    if (br.Error || cb_off < -12 || cb_off > 12 || cr_off < -12 || cr_off > 12)
        return false;
    pps.PpsCbQpOffset = (int8_t)cb_off;
    pps.PpsCrQpOffset = (int8_t)cr_off;

    pps.SliceChromaQpOffsetsPresentFlag = AvdBrReadBit(&br) != 0u;
    pps.WeightedPredFlag = AvdBrReadBit(&br) != 0u;
    pps.WeightedBipredFlag = AvdBrReadBit(&br) != 0u;
    pps.TransquantBypassEnabledFlag = AvdBrReadBit(&br) != 0u;
    pps.TilesEnabledFlag = AvdBrReadBit(&br) != 0u;
    pps.EntropyCodingSyncEnabledFlag = AvdBrReadBit(&br) != 0u;
    pps.LoopFilterAcrossTilesEnabledFlag = true;

    const AVD_HEVC_SPS *sps = ctx->Sps[sps_id].Valid ? &ctx->Sps[sps_id] : NULL;
    if (pps.TilesEnabledFlag) {
        uint32_t cols_m1 = AvdBrReadUe(&br);
        uint32_t rows_m1 = AvdBrReadUe(&br);
        if (br.Error || cols_m1 >= AVD_HEVC_MAX_TILE_COLS || rows_m1 >= AVD_HEVC_MAX_TILE_ROWS)
            return false;
        pps.NumTileColumnsMinus1 = (uint8_t)cols_m1;
        pps.NumTileRowsMinus1 = (uint8_t)rows_m1;
        uint32_t ncols = cols_m1 + 1u;
        uint32_t nrows = rows_m1 + 1u;

        pps.UniformSpacingFlag = AvdBrReadBit(&br) != 0u;
        if (!pps.UniformSpacingFlag) {
            uint32_t sum_c = 0u;
            for (uint32_t i = 0; i < cols_m1; ++i) {
                uint32_t cw_m1 = AvdBrReadUe(&br);
                if (br.Error || cw_m1 > 1024u)
                    return false;
                pps.ColumnWidth[i] = (uint16_t)(cw_m1 + 1u);
                sum_c += pps.ColumnWidth[i];
            }
            if (sps) {
                if (ncols > sps->CtbWidth || sum_c >= sps->CtbWidth)
                    return false;
                pps.ColumnWidth[cols_m1] = (uint16_t)(sps->CtbWidth - sum_c);
            }
            uint32_t sum_r = 0u;
            for (uint32_t i = 0; i < rows_m1; ++i) {
                uint32_t rh_m1 = AvdBrReadUe(&br);
                if (br.Error || rh_m1 > 1024u)
                    return false;
                pps.RowHeight[i] = (uint16_t)(rh_m1 + 1u);
                sum_r += pps.RowHeight[i];
            }
            if (sps) {
                if (nrows > sps->CtbHeight || sum_r >= sps->CtbHeight)
                    return false;
                pps.RowHeight[rows_m1] = (uint16_t)(sps->CtbHeight - sum_r);
            }
        } else if (sps) {
            if (ncols > sps->CtbWidth || nrows > sps->CtbHeight)
                return false;
            for (uint32_t i = 0; i < ncols; ++i) {
                pps.ColumnWidth[i] = (uint16_t)(((i + 1u) * sps->CtbWidth) / ncols -
                                                (i * sps->CtbWidth) / ncols);
            }
            for (uint32_t i = 0; i < nrows; ++i) {
                pps.RowHeight[i] = (uint16_t)(((i + 1u) * sps->CtbHeight) / nrows -
                                              (i * sps->CtbHeight) / nrows);
            }
        }
        pps.LoopFilterAcrossTilesEnabledFlag = AvdBrReadBit(&br) != 0u;
    }

    pps.PpsLoopFilterAcrossSlicesEnabledFlag = AvdBrReadBit(&br) != 0u;
    pps.DeblockingFilterControlPresentFlag = AvdBrReadBit(&br) != 0u;
    if (pps.DeblockingFilterControlPresentFlag) {
        pps.DeblockingFilterOverrideEnabledFlag = AvdBrReadBit(&br) != 0u;
        pps.PpsDeblockingFilterDisabledFlag = AvdBrReadBit(&br) != 0u;
        if (!pps.PpsDeblockingFilterDisabledFlag) {
            int32_t b = AvdBrReadSe(&br);
            int32_t tc = AvdBrReadSe(&br);
            if (br.Error || b < -6 || b > 6 || tc < -6 || tc > 6)
                return false;
            pps.PpsBetaOffsetDiv2 = (int8_t)b;
            pps.PpsTcOffsetDiv2 = (int8_t)tc;
        }
    }

    pps.PpsScalingListDataPresentFlag = AvdBrReadBit(&br) != 0u;
    if (pps.PpsScalingListDataPresentFlag) {
        if (!AvdHevcParseScalingListData(&br, &pps.ScalingList))
            return false;
    }

    pps.ListsModificationPresentFlag = AvdBrReadBit(&br) != 0u;
    uint32_t pml = AvdBrReadUe(&br);
    if (br.Error || pml > 4u)
        return false;
    pps.Log2ParallelMergeLevelMinus2 = (uint8_t)pml;
    pps.SliceSegmentHeaderExtensionPresentFlag = AvdBrReadBit(&br) != 0u;

    if (br.Error)
        return false;

    pps.Valid = true;
    ctx->Pps[pps.PpsId] = pps;
    ctx->ActivePpsId = (int32_t)pps.PpsId;
    if (out_pps_id)
        *out_pps_id = pps.PpsId;
    return true;
}

static bool AvdHevcParsePredWeightTable(AVD_BIT_READER *br, const AVD_HEVC_SPS *sps,
                                        AVD_HEVC_SLICE_HDR *sl)
{
    uint32_t luma_denom = AvdBrReadUe(br);
    if (br->Error || luma_denom > 7u)
        return false;
    int32_t chroma_denom = (int32_t)luma_denom;
    if (sps->ChromaFormatIdc != 0u) {
        int32_t delta_c = AvdBrReadSe(br);
        chroma_denom += delta_c;
        if (br->Error || chroma_denom < 0 || chroma_denom > 7)
            return false;
    }
    sl->HasWeights = true;
    sl->LumaLog2WeightDenom = (uint8_t)luma_denom;
    sl->ChromaLog2WeightDenom = (uint8_t)chroma_denom;

    int16_t def_l = (int16_t)(1 << luma_denom);
    int16_t def_c = (int16_t)(1 << chroma_denom);

    uint32_t num_lists = (sl->SliceType == AVD_HEVC_SLICE_B) ? 2u : 1u;
    for (uint32_t lx = 0; lx < num_lists; ++lx) {
        uint32_t nrefs = ((lx == 0u) ? sl->NumRefIdxL0ActiveMinus1 : sl->NumRefIdxL1ActiveMinus1) + 1u;
        for (uint32_t i = 0; i < nrefs; ++i)
            sl->LumaWeightFlag[lx][i] = (uint8_t)AvdBrReadBit(br);
        if (sps->ChromaFormatIdc != 0u) {
            for (uint32_t i = 0; i < nrefs; ++i)
                sl->ChromaWeightFlag[lx][i] = (uint8_t)AvdBrReadBit(br);
        }
        if (br->Error)
            return false;

        for (uint32_t i = 0; i < nrefs; ++i) {
            if (sl->LumaWeightFlag[lx][i]) {
                int32_t dw = AvdBrReadSe(br);
                int32_t o = AvdBrReadSe(br);
                if (br->Error || dw < -128 || dw > 127 || o < -128 || o > 127)
                    return false;
                sl->LumaWeight[lx][i] = (int16_t)(def_l + dw);
                sl->LumaOffset[lx][i] = (int16_t)o;
            } else {
                sl->LumaWeight[lx][i] = def_l;
                sl->LumaOffset[lx][i] = 0;
            }

            if (sps->ChromaFormatIdc != 0u && sl->ChromaWeightFlag[lx][i]) {
                for (uint32_t j = 0; j < 2u; ++j) {
                    int32_t dw = AvdBrReadSe(br);
                    int32_t doff = AvdBrReadSe(br);
                    if (br->Error || dw < -128 || dw > 127 || doff < -512 || doff > 511)
                        return false;
                    int32_t w = (int32_t)def_c + dw;
                    /* H.265 equation (7-57): ChromaOffset = Clip3(-128, 127, 128 + delta - ((128*w)>>denom)) */
                    int32_t pred = 128 - ((128 * w) >> chroma_denom);
                    int32_t off = doff + pred;
                    if (off < -128) off = -128;
                    if (off > 127) off = 127;
                    sl->ChromaWeight[lx][i][j] = (int16_t)w;
                    sl->ChromaOffset[lx][i][j] = (int16_t)off;
                }
            } else {
                sl->ChromaWeight[lx][i][0] = def_c;
                sl->ChromaWeight[lx][i][1] = def_c;
                sl->ChromaOffset[lx][i][0] = 0;
                sl->ChromaOffset[lx][i][1] = 0;
            }
        }
    }
    return !br->Error;
}

bool AvdHevcParseSliceHeader(const AVD_HEVC_CTX *ctx, const uint8_t *nal, size_t size,
                             const AVD_HEVC_SLICE_HDR *prev_indep_slice,
                             AVD_HEVC_SLICE_HDR *out)
{
    uint8_t ntype = 0u, tid = 0u;
    if (!ctx || !out || !AvdHevcParseNalHeader(nal, size, &ntype, &tid) ||
        !AvdHevcIsVclSliceNal(ntype))
        return false;

    memset(out, 0, sizeof(*out));
    out->NalUnitType = ntype;
    out->TemporalId = tid;
    out->PicOutputFlag = true;
    out->CollocatedFromL0Flag = true;

    AVD_BIT_READER br;
    AvdBrInit(&br, nal + 2u, size - 2u);

    out->FirstSliceSegmentInPicFlag = AvdBrReadBit(&br) != 0u;
    if (AvdHevcIsIrapNal(ntype))
        out->NoOutputOfPriorPicsFlag = AvdBrReadBit(&br) != 0u;

    uint32_t pps_id = AvdBrReadUe(&br);
    if (br.Error || pps_id >= AVD_HEVC_MAX_PPS || !ctx->Pps[pps_id].Valid)
        return false;
    const AVD_HEVC_PPS *pps = &ctx->Pps[pps_id];
    if (pps->SpsId >= AVD_HEVC_MAX_SPS || !ctx->Sps[pps->SpsId].Valid)
        return false;
    const AVD_HEVC_SPS *sps = &ctx->Sps[pps->SpsId];
    out->PpsId = (uint8_t)pps_id;

    if (!out->FirstSliceSegmentInPicFlag) {
        if (pps->DependentSliceSegmentsEnabledFlag)
            out->DependentSliceSegmentFlag = AvdBrReadBit(&br) != 0u;
        uint32_t addr_bits = AvdCeilLog2U32(sps->PicSizeInCtbs);
        out->SliceSegmentAddress = AvdBrReadBits(&br, addr_bits);
        if (br.Error || out->SliceSegmentAddress >= sps->PicSizeInCtbs)
            return false;
    }

    if (out->DependentSliceSegmentFlag) {
        if (!prev_indep_slice)
            return false;
        /* Inherit slice header fields from the preceding independent slice segment. */
        AVD_HEVC_SLICE_HDR saved = *out;
        *out = *prev_indep_slice;
        out->NalUnitType = saved.NalUnitType;
        out->TemporalId = saved.TemporalId;
        out->FirstSliceSegmentInPicFlag = saved.FirstSliceSegmentInPicFlag;
        out->NoOutputOfPriorPicsFlag = saved.NoOutputOfPriorPicsFlag;
        out->PpsId = saved.PpsId;
        out->DependentSliceSegmentFlag = true;
        out->SliceSegmentAddress = saved.SliceSegmentAddress;
        out->NumEntryPointOffsets = 0u;
    } else {
        AvdBrSkipBits(&br, pps->NumExtraSliceHeaderBits);
        uint32_t stype = AvdBrReadUe(&br);
        if (br.Error || stype > AVD_HEVC_SLICE_I)
            return false;
        out->SliceType = (uint8_t)stype;
        if (AvdHevcIsIrapNal(ntype) && stype != AVD_HEVC_SLICE_I)
            return false;

        if (pps->OutputFlagPresentFlag)
            out->PicOutputFlag = AvdBrReadBit(&br) != 0u;
        if (sps->SeparateColourPlaneFlag)
            AvdBrSkipBits(&br, 2u);

        uint32_t num_pic_total_curr = 0u;
        if (!AvdHevcIsIdrNal(ntype)) {
            uint32_t poc_bits = (uint32_t)sps->Log2MaxPicOrderCntLsbMinus4 + 4u;
            out->SlicePicOrderCntLsb = AvdBrReadBits(&br, poc_bits);

            bool st_from_sps = AvdBrReadBit(&br) != 0u;
            if (!st_from_sps) {
                if (!AvdHevcParseStRps(&br, sps->NumShortTermRefPicSets,
                                       sps->NumShortTermRefPicSets, sps->StRps,
                                       &out->ActiveStRps))
                    return false;
            } else if (sps->NumShortTermRefPicSets > 1u) {
                uint32_t idx_bits = AvdCeilLog2U32(sps->NumShortTermRefPicSets);
                uint32_t idx = AvdBrReadBits(&br, idx_bits);
                if (br.Error || idx >= sps->NumShortTermRefPicSets)
                    return false;
                out->ActiveStRps = sps->StRps[idx];
            } else if (sps->NumShortTermRefPicSets == 1u) {
                out->ActiveStRps = sps->StRps[0];
            } else {
                return false;
            }

            for (uint32_t i = 0; i < out->ActiveStRps.NumNegativePics; ++i)
                if (out->ActiveStRps.UsedByCurrPicS0[i]) num_pic_total_curr++;
            for (uint32_t i = 0; i < out->ActiveStRps.NumPositivePics; ++i)
                if (out->ActiveStRps.UsedByCurrPicS1[i]) num_pic_total_curr++;

            if (sps->LongTermRefPicsPresentFlag) {
                uint32_t n_lt_sps = (sps->NumLongTermRefPicsSps > 0u) ? AvdBrReadUe(&br) : 0u;
                uint32_t n_lt_pics = AvdBrReadUe(&br);
                if (br.Error || n_lt_sps > sps->NumLongTermRefPicsSps ||
                    n_lt_pics > AVD_HEVC_MAX_REFS ||
                    n_lt_sps > AVD_HEVC_MAX_REFS - n_lt_pics)
                    return false;
                out->NumLongTermPics = (uint8_t)(n_lt_sps + n_lt_pics);
                uint32_t prev_msb_cycle = 0u;
                uint32_t lt_idx_bits = AvdCeilLog2U32(sps->NumLongTermRefPicsSps);
                uint32_t max_poc_lsb = 1u << poc_bits;

                for (uint32_t i = 0; i < n_lt_sps + n_lt_pics; ++i) {
                    uint32_t lsb = 0u;
                    uint8_t used = 0u;
                    if (i < n_lt_sps) {
                        uint32_t lidx = (sps->NumLongTermRefPicsSps > 1u)
                            ? AvdBrReadBits(&br, lt_idx_bits) : 0u;
                        if (br.Error || lidx >= sps->NumLongTermRefPicsSps)
                            return false;
                        lsb = sps->LtRefPicPocLsbSps[lidx];
                        used = sps->UsedByCurrPicLtSpsFlag[lidx];
                    } else {
                        lsb = AvdBrReadBits(&br, poc_bits);
                        used = (uint8_t)AvdBrReadBit(&br);
                    }
                    bool msb_present = AvdBrReadBit(&br) != 0u;
                    uint32_t msb_cycle = 0u;
                    if (msb_present) {
                        uint32_t dcycle = AvdBrReadUe(&br);
                        if (br.Error)
                            return false;
                        if (i == 0u || i == n_lt_sps) {
                            msb_cycle = dcycle;
                        } else {
                            if (dcycle > UINT32_MAX - prev_msb_cycle)
                                return false;
                            msb_cycle = prev_msb_cycle + dcycle;
                        }
                        prev_msb_cycle = msb_cycle;
                    }
                    if (br.Error)
                        return false;
                    /* Store relative POC delta in int32_t with overflow protection. */
                    int64_t lt_delta = (int64_t)lsb - (int64_t)msb_cycle * (int64_t)max_poc_lsb;
                    if (lt_delta < (int64_t)INT32_MIN || lt_delta > (int64_t)INT32_MAX)
                        return false;
                    out->LtPoc[i] = (int32_t)lt_delta;
                    out->LtUsedByCurrPic[i] = used;
                    if (used) num_pic_total_curr++;
                }
            }

            if (sps->TemporalMvpEnabledFlag)
                out->TemporalMvpEnabledFlag = AvdBrReadBit(&br) != 0u;
        }

        if (sps->SaoEnabledFlag) {
            out->SaoLumaFlag = AvdBrReadBit(&br) != 0u;
            if (sps->ChromaFormatIdc != 0u)
                out->SaoChromaFlag = AvdBrReadBit(&br) != 0u;
        }

        out->NumRefIdxL0ActiveMinus1 = pps->NumRefIdxL0DefaultActiveMinus1;
        out->NumRefIdxL1ActiveMinus1 = pps->NumRefIdxL1DefaultActiveMinus1;

        if (out->SliceType == AVD_HEVC_SLICE_P || out->SliceType == AVD_HEVC_SLICE_B) {
            if (AvdBrReadBit(&br)) { /* num_ref_idx_active_override_flag */
                uint32_t l0 = AvdBrReadUe(&br);
                if (br.Error || l0 > 14u)
                    return false;
                out->NumRefIdxL0ActiveMinus1 = (uint8_t)l0;
                if (out->SliceType == AVD_HEVC_SLICE_B) {
                    uint32_t l1 = AvdBrReadUe(&br);
                    if (br.Error || l1 > 14u)
                        return false;
                    out->NumRefIdxL1ActiveMinus1 = (uint8_t)l1;
                }
            }
            if (pps->ListsModificationPresentFlag && num_pic_total_curr > 1u) {
                uint32_t entry_bits = AvdCeilLog2U32(num_pic_total_curr);
                out->RefPicListModFlagL0 = AvdBrReadBit(&br) != 0u;
                if (out->RefPicListModFlagL0) {
                    for (uint32_t i = 0; i <= out->NumRefIdxL0ActiveMinus1; ++i) {
                        uint32_t e = AvdBrReadBits(&br, entry_bits);
                        if (br.Error || e >= num_pic_total_curr)
                            return false;
                        out->ListEntryL0[i] = (uint8_t)e;
                    }
                }
                if (out->SliceType == AVD_HEVC_SLICE_B) {
                    out->RefPicListModFlagL1 = AvdBrReadBit(&br) != 0u;
                    if (out->RefPicListModFlagL1) {
                        for (uint32_t i = 0; i <= out->NumRefIdxL1ActiveMinus1; ++i) {
                            uint32_t e = AvdBrReadBits(&br, entry_bits);
                            if (br.Error || e >= num_pic_total_curr)
                                return false;
                            out->ListEntryL1[i] = (uint8_t)e;
                        }
                    }
                }
            }

            if (out->SliceType == AVD_HEVC_SLICE_B)
                out->MvdL1ZeroFlag = AvdBrReadBit(&br) != 0u;
            if (pps->CabacInitPresentFlag)
                out->CabacInitFlag = AvdBrReadBit(&br) != 0u;

            if (out->TemporalMvpEnabledFlag) {
                if (out->SliceType == AVD_HEVC_SLICE_B)
                    out->CollocatedFromL0Flag = AvdBrReadBit(&br) != 0u;
                else
                    out->CollocatedFromL0Flag = true;

                uint32_t active_m1 = out->CollocatedFromL0Flag
                    ? out->NumRefIdxL0ActiveMinus1 : out->NumRefIdxL1ActiveMinus1;
                if (active_m1 > 0u) {
                    uint32_t cidx = AvdBrReadUe(&br);
                    if (br.Error || cidx > active_m1)
                        return false;
                    out->CollocatedRefIdx = (uint8_t)cidx;
                }
            }

            if ((pps->WeightedPredFlag && out->SliceType == AVD_HEVC_SLICE_P) ||
                (pps->WeightedBipredFlag && out->SliceType == AVD_HEVC_SLICE_B)) {
                if (!AvdHevcParsePredWeightTable(&br, sps, out))
                    return false;
            }

            uint32_t five_m = AvdBrReadUe(&br);
            if (br.Error || five_m > 4u)
                return false;
            out->MaxNumMergeCand = (uint8_t)(5u - five_m);
        }

        out->SliceQpDelta = AvdBrReadSe(&br);
        int32_t qp = 26 + (int32_t)pps->InitQpMinus26 + out->SliceQpDelta;
        int32_t min_qp = -6 * (int32_t)sps->BitDepthLumaMinus8;
        if (br.Error || qp < min_qp || qp > 51)
            return false;

        if (pps->SliceChromaQpOffsetsPresentFlag) {
            int32_t cb = AvdBrReadSe(&br);
            int32_t cr = AvdBrReadSe(&br);
            if (br.Error || cb < -12 || cb > 12 || cr < -12 || cr > 12)
                return false;
            out->SliceCbQpOffset = (int8_t)cb;
            out->SliceCrQpOffset = (int8_t)cr;
        }

        out->SliceDeblockingFilterDisabledFlag = pps->PpsDeblockingFilterDisabledFlag;
        out->SliceBetaOffsetDiv2 = pps->PpsBetaOffsetDiv2;
        out->SliceTcOffsetDiv2 = pps->PpsTcOffsetDiv2;
        if (pps->DeblockingFilterOverrideEnabledFlag) {
            if (AvdBrReadBit(&br)) { /* deblocking_filter_override_flag */
                out->SliceDeblockingFilterDisabledFlag = AvdBrReadBit(&br) != 0u;
                if (!out->SliceDeblockingFilterDisabledFlag) {
                    int32_t b = AvdBrReadSe(&br);
                    int32_t tc = AvdBrReadSe(&br);
                    if (br.Error || b < -6 || b > 6 || tc < -6 || tc > 6)
                        return false;
                    out->SliceBetaOffsetDiv2 = (int8_t)b;
                    out->SliceTcOffsetDiv2 = (int8_t)tc;
                }
            }
        }

        if (pps->PpsLoopFilterAcrossSlicesEnabledFlag &&
            (out->SaoLumaFlag || out->SaoChromaFlag || !out->SliceDeblockingFilterDisabledFlag)) {
            out->SliceLoopFilterAcrossSlicesEnabledFlag = AvdBrReadBit(&br) != 0u;
        } else {
            out->SliceLoopFilterAcrossSlicesEnabledFlag = pps->PpsLoopFilterAcrossSlicesEnabledFlag;
        }
    }

    if (pps->TilesEnabledFlag || pps->EntropyCodingSyncEnabledFlag) {
        uint32_t num_ep = AvdBrReadUe(&br);
        if (br.Error || num_ep > AVD_HEVC_MAX_ENTRY_POINTS)
            return false;
        out->NumEntryPointOffsets = num_ep;
        if (num_ep > 0u) {
            uint32_t off_len_m1 = AvdBrReadUe(&br);
            if (br.Error || off_len_m1 > 31u)
                return false;
            for (uint32_t i = 0; i < num_ep; ++i) {
                uint32_t val = AvdBrReadBits(&br, off_len_m1 + 1u);
                if (br.Error || val == UINT32_MAX)
                    return false;
                out->EntryPointOffsets[i] = val + 1u;
            }
        }
    }

    if (pps->SliceSegmentHeaderExtensionPresentFlag) {
        uint32_t ext_len = AvdBrReadUe(&br);
        if (br.Error || ext_len > 256u)
            return false;
        AvdBrSkipBits(&br, ext_len * 8u);
    }

    if (!AvdBrHevcByteAlign(&br))
        return false;

    size_t raw_off = 0u;
    uint32_t bit_off = 0u;
    AvdBrGetRawPos(&br, &raw_off, &bit_off);
    size_t abs_off = 2u + raw_off;
    if (abs_off >= size || bit_off != 0u)
        return false;

    out->DataByteOffset = abs_off;
    out->DataByteLength = size - abs_off;
    return true;
}

/* ---------------- Buffer Sizing (8-bit NV12 & 10-bit P010) ---------------- */

bool AvdHevcCalcBufferLayout(const AVD_HEVC_SPS *sps, const AVD_HEVC_PPS *pps,
                             uint32_t stride_override, AVD_HEVC_BUF_LAYOUT *out)
{
    if (!sps || !sps->Valid || !out)
        return false;
    memset(out, 0, sizeof(*out));

    uint32_t w = sps->PicWidthInLumaSamples;
    uint32_t h = sps->PicHeightInLumaSamples;
    if (w == 0u || h == 0u || w > AVD_MAX_CODED_WIDTH || h > AVD_MAX_CODED_HEIGHT)
        return false;
    uint32_t bd = 8u + sps->BitDepthLumaMinus8; /* 8 or 10 */
    uint32_t bpc = (bd > 8u) ? 2u : 1u;

    uint32_t stride = stride_override ? stride_override : AvdAlignUpU32(w * bpc, 128u);
    if (stride < w * bpc)
        return false;

    out->CodedWidth = w;
    out->CodedHeight = h;
    out->BitDepth = bd;
    out->YStride = stride;
    out->YSize = stride * AvdAlignUpU32(h, 16u);
    out->UvSize = stride * (AvdAlignUpU32(h, 16u) / 2u);
    out->CompOffset = AvdAlignUpU32(out->YSize + out->UvSize, 256u);
    AvdCalcComp420(w, h, bd, &out->Comp);

    /* Colocated MV buffer per picture (>= 32 KiB floor matching macOS AVD sps_tile). */
    uint32_t mv_units = ((w + 15u) / 16u) * ((h + 15u) / 16u);
    out->MvOffset = AvdAlignUpU32(out->CompOffset + out->Comp.TotalSize, 256u);
    uint32_t mv_raw = AvdAlignUpU32(mv_units * 64u + 16384u, 16384u);
    out->MvSize = (mv_raw < 0x8000u) ? 0x8000u : mv_raw;
    out->FrameBufSize = AvdAlignUpU32(out->MvOffset + out->MvSize, 16384u);

    /* Decoupled layout: ONE shared linear Y/UV buffer + Comp/MV-only DPB ref slots */
    out->LinearBufSize = AvdAlignUpU32(out->YSize + out->UvSize, 16384u);
    out->RefCompOffset = 0u;
    out->RefMvOffset = AvdAlignUpU32(out->Comp.TotalSize, 256u);
    out->RefSlotBufSize = AvdAlignUpU32(out->RefMvOffset + out->MvSize, 16384u);

    /* Tile-aware, bit-depth-scaled scratch buffer sizes (AVD-MFT-F14) with >= 32 KiB floor. */
    uint32_t ctb_sz = 1u << sps->Log2CtbSize;
    uint32_t max_row_px = AvdAlignUpU32(h, ctb_sz);
    uint32_t w_aligned = AvdAlignUpU32(w, ctb_sz);
    bool tiles = (pps && pps->Valid && pps->TilesEnabledFlag);

    uint32_t sz_pipe     = 0x8000u;
    uint32_t sz_az_above = AvdAlignUpU32(((w_aligned / 4u) * 2u * bd) + 0x4000u, 0x4000u);
    uint32_t sz_ip_above = AvdAlignUpU32((w_aligned * 4u * bpc) + 0x4000u, 0x4000u);
    uint32_t sz_lf_above = AvdAlignUpU32(((w_aligned / 4u) * 32u * bd / 8u) + 0x4000u, 0x4000u);
    uint32_t sz_lf_left  = tiles
        ? AvdAlignUpU32(((max_row_px / 16u) * 144u * bd / 8u) + 144u + 0x4000u, 0x4000u)
        : 0x8000u;
    uint32_t sz_lf_linfo = tiles
        ? AvdAlignUpU32(((max_row_px / 4u) * 16u) + 0x4000u, 0x4000u)
        : 0x8000u;
    uint32_t sz_lf_ainfo = AvdAlignUpU32(((w_aligned / 4u) * 16u) + 0x4000u, 0x4000u);
    uint32_t sz_sw_left  = tiles
        ? AvdAlignUpU32(((max_row_px / 4u) * 27u * bd) + 0x4000u, 0x4000u)
        : 0x8000u;
    uint32_t sz_ref_info = AvdAlignUpU32(((w_aligned / 4u) * 16u) + 0x4000u, 0x4000u);
    if (sz_az_above < 0x8000u) sz_az_above = 0x8000u;
    if (sz_ip_above < 0x8000u) sz_ip_above = 0x8000u;
    if (sz_lf_above < 0x8000u) sz_lf_above = 0x8000u;
    if (sz_lf_left  < 0x8000u) sz_lf_left  = 0x8000u;
    if (sz_lf_linfo < 0x8000u) sz_lf_linfo = 0x8000u;
    if (sz_lf_ainfo < 0x8000u) sz_lf_ainfo = 0x8000u;
    if (sz_sw_left  < 0x8000u) sz_sw_left  = 0x8000u;
    if (sz_ref_info < 0x8000u) sz_ref_info = 0x8000u;

    uint32_t off = 0u;
    out->PipeStateOff    = off; off += sz_pipe;
    out->AzAboveOff      = off; off += sz_az_above;
    out->IpAboveOff      = off; off += sz_ip_above;
    out->LfAboveOff      = off; off += sz_lf_above;
    out->LfLeftOff       = off; off += sz_lf_left;
    out->LfLeftInfoOff   = off; off += sz_lf_linfo;
    out->LfAboveInfoOff  = off; off += sz_lf_ainfo;
    out->SwLeftOff       = off; off += sz_sw_left;
    out->RefAboveInfoOff = off; off += sz_ref_info;
    out->ScratchBufSize = AvdAlignUpU32(off, 16384u);
    return true;
}

void AvdHevcFillScratchIovas(uint64_t scratch_base, const AVD_HEVC_BUF_LAYOUT *layout,
                             AVD_HEVC_SCRATCH_IOVAS *out)
{
    out->PipeState    = scratch_base + layout->PipeStateOff;
    out->AzAbove      = scratch_base + layout->AzAboveOff;
    out->IpAbove      = scratch_base + layout->IpAboveOff;
    out->LfAbove      = scratch_base + layout->LfAboveOff;
    out->LfLeft       = scratch_base + layout->LfLeftOff;
    out->LfLeftInfo   = scratch_base + layout->LfLeftInfoOff;
    out->LfAboveInfo  = scratch_base + layout->LfAboveInfoOff;
    out->SwLeft       = scratch_base + layout->SwLeftOff;
    out->RefAboveInfo = scratch_base + layout->RefAboveInfoOff;
}

void AvdHevcBindSlot(AVD_HEVC_CTX *ctx, uint32_t slot, uint64_t frame_iova,
                     const AVD_HEVC_BUF_LAYOUT *layout, void *user_cookie)
{
    if (!ctx || !layout || slot >= AVD_HEVC_MAX_DPB_SLOTS)
        return;
    AVD_HEVC_DPB_SLOT *s = &ctx->Dpb[slot];
    s->FrameIova = frame_iova;
    s->YIova = frame_iova;
    s->UvIova = frame_iova + layout->YSize;
    s->CompIova = frame_iova + layout->CompOffset;
    s->MvIova = frame_iova + layout->MvOffset;
    s->UserCookie = user_cookie;
    if (slot + 1u > ctx->DpbSlotCount)
        ctx->DpbSlotCount = slot + 1u;
}

void AvdHevcBindRefSlot(AVD_HEVC_CTX *ctx, uint32_t slot, uint64_t ref_iova,
                        uint64_t linear_y_iova, uint64_t linear_uv_iova,
                        const AVD_HEVC_BUF_LAYOUT *layout, void *user_cookie)
{
    if (!ctx || !layout || slot >= AVD_HEVC_MAX_DPB_SLOTS)
        return;
    AVD_HEVC_DPB_SLOT *s = &ctx->Dpb[slot];
    s->FrameIova = ref_iova;
    s->YIova = linear_y_iova;
    s->UvIova = linear_uv_iova;
    s->CompIova = ref_iova + layout->RefCompOffset;
    s->MvIova = ref_iova + layout->RefMvOffset;
    s->UserCookie = user_cookie;
    if (slot + 1u > ctx->DpbSlotCount)
        ctx->DpbSlotCount = slot + 1u;
}

/* ---------------- RPS & DPB Management ---------------- */

static int32_t AvdHevcComputePoc(const AVD_HEVC_CTX *ctx, const AVD_HEVC_SPS *sps,
                                 const AVD_HEVC_SLICE_HDR *sl)
{
    if (AvdHevcIsIdrNal(sl->NalUnitType))
        return 0;

    int32_t max_lsb = (int32_t)(1u << (sps->Log2MaxPicOrderCntLsbMinus4 + 4u));
    int32_t prev_lsb = ctx->PrevTid0PicPoc & (max_lsb - 1);
    int32_t prev_msb = ctx->PrevTid0PicPoc - prev_lsb;
    int32_t lsb = (int32_t)sl->SlicePicOrderCntLsb;
    int32_t msb;

    if ((lsb < prev_lsb) && ((prev_lsb - lsb) >= (max_lsb / 2)))
        msb = prev_msb + max_lsb;
    else if ((lsb > prev_lsb) && ((lsb - prev_lsb) > (max_lsb / 2)))
        msb = prev_msb - max_lsb;
    else
        msb = prev_msb;

    if (sl->NalUnitType == AVD_HEVC_NAL_BLA_W_LP ||
        sl->NalUnitType == AVD_HEVC_NAL_BLA_W_RADL ||
        sl->NalUnitType == AVD_HEVC_NAL_BLA_N_LP)
        msb = 0;

    return msb + lsb;
}

static int32_t AvdHevcFindSlotByPoc(const AVD_HEVC_CTX *ctx, int32_t poc, int32_t exclude_slot)
{
    uint32_t limit = (ctx->DpbSlotCount > 0u) ? ctx->DpbSlotCount : AVD_HEVC_MAX_DPB_SLOTS;
    for (uint32_t i = 0; i < limit; ++i) {
        if ((int32_t)i == exclude_slot)
            continue;
        if (ctx->Dpb[i].Allocated && (ctx->Dpb[i].IsShortTerm || ctx->Dpb[i].IsLongTerm) &&
            ctx->Dpb[i].Poc == poc)
            return (int32_t)i;
    }
    return -1;
}

static int32_t AvdHevcAllocFreeSlot(AVD_HEVC_CTX *ctx, bool is_idr)
{
    uint32_t limit = (ctx->DpbSlotCount > 0u) ? ctx->DpbSlotCount : AVD_HEVC_MAX_DPB_SLOTS;
    if (limit > AVD_HEVC_MAX_DPB_SLOTS)
        limit = AVD_HEVC_MAX_DPB_SLOTS;

    if (is_idr) {
        for (uint32_t i = 0; i < limit; ++i) {
            ctx->Dpb[i].IsShortTerm = false;
            ctx->Dpb[i].IsLongTerm = false;
            if (!ctx->Dpb[i].OutputNeeded)
                ctx->Dpb[i].Allocated = false;
        }
    }

    for (uint32_t i = 0; i < limit; ++i) {
        if (!ctx->Dpb[i].Allocated && !ctx->Dpb[i].IsShortTerm &&
            !ctx->Dpb[i].IsLongTerm && !ctx->Dpb[i].OutputNeeded)
            return (int32_t)i;
    }

    int32_t best = -1;
    uint64_t best_order = UINT64_MAX;
    for (uint32_t i = 0; i < limit; ++i) {
        if (!ctx->Dpb[i].OutputNeeded && ctx->Dpb[i].DecodeOrder < best_order) {
            best_order = ctx->Dpb[i].DecodeOrder;
            best = (int32_t)i;
        }
    }
    if (best >= 0) {
        ctx->Dpb[best].IsShortTerm = false;
        ctx->Dpb[best].IsLongTerm = false;
        ctx->Dpb[best].Allocated = false;
    }
    return best;
}

static int32_t AvdHevcAddHwRef(AVD_HEVC_FRAME_PREP *prep, int32_t dpb_slot)
{
    for (uint32_t i = 0; i < prep->RefCount; ++i) {
        if (prep->RefSlots[i] == dpb_slot)
            return (int32_t)i;
    }
    if (prep->RefCount >= AVD_HEVC_HW_MAX_REFS)
        return -1;
    int32_t idx = (int32_t)prep->RefCount;
    prep->RefSlots[prep->RefCount++] = dpb_slot;
    return idx;
}

bool AvdHevcBeginFrame(AVD_HEVC_CTX *ctx, const AVD_HEVC_SLICE_INPUT *slices, uint32_t num_slices,
                       int64_t pts, int64_t duration, AVD_HEVC_FRAME_PREP *prep)
{
    if (!ctx || !slices || num_slices == 0u || num_slices > AVD_HEVC_MAX_SLICES || !prep)
        return false;
    memset(prep, 0, sizeof(*prep));
    prep->CurrSlot = -1;

    const AVD_HEVC_SLICE_HDR *s0 = &slices[0].Hdr;
    if (!s0->FirstSliceSegmentInPicFlag)
        return false;
    if (s0->PpsId >= AVD_HEVC_MAX_PPS || !ctx->Pps[s0->PpsId].Valid)
        return false;
    const AVD_HEVC_PPS *pps = &ctx->Pps[s0->PpsId];
    if (pps->SpsId >= AVD_HEVC_MAX_SPS || !ctx->Sps[pps->SpsId].Valid)
        return false;
    const AVD_HEVC_SPS *sps = &ctx->Sps[pps->SpsId];

    /* Check ALL slices so a picture starting with I-slice followed by P/B loads refs (AVD-MFT-F15). */
    bool all_intra = true;
    for (uint32_t i = 0; i < num_slices; ++i) {
        if (slices[i].Hdr.PpsId != s0->PpsId)
            return false;
        if (slices[i].Hdr.SliceType != AVD_HEVC_SLICE_I)
            all_intra = false;
    }

    bool is_idr = AvdHevcIsIdrNal(s0->NalUnitType);
    bool is_bla = AvdHevcIsBlaNal(s0->NalUnitType);
    bool is_cra = (s0->NalUnitType == AVD_HEVC_NAL_CRA_NUT);
    bool is_irap = AvdHevcIsIrapNal(s0->NalUnitType);
    if (is_irap && !all_intra)
        return false;

    /* H.265 8.1.3: CRA/BLA NoRaslOutputFlag — skip unreferenceable leading RASL pictures. */
    if (AvdHevcIsRaslNal(s0->NalUnitType) && ctx->NoRaslOutputFlag)
        return false;

    bool next_no_rasl = ctx->NoRaslOutputFlag;
    if (is_idr || is_bla) {
        next_no_rasl = true;
    } else if (is_cra) {
        next_no_rasl = ctx->FirstPicAfterSeek;
    } else if (s0->NalUnitType != AVD_HEVC_NAL_RADL_N &&
               s0->NalUnitType != AVD_HEVC_NAL_RADL_R &&
               !AvdHevcIsRaslNal(s0->NalUnitType)) {
        next_no_rasl = false;
    }

    bool flush_refs = is_idr || is_bla || (is_cra && next_no_rasl);
    int32_t curr_poc = AvdHevcComputePoc(ctx, sps, s0);

    /* Apply RPS marking before allocating current slot so retired refs can be reused. */
    uint32_t limit = (ctx->DpbSlotCount > 0u) ? ctx->DpbSlotCount : AVD_HEVC_MAX_DPB_SLOTS;
    int32_t st_bef[AVD_HEVC_MAX_REFS], st_aft[AVD_HEVC_MAX_REFS], lt_curr[AVD_HEVC_MAX_REFS];
    uint32_t n_bef = 0u, n_aft = 0u, n_lt = 0u;
    bool keep_ref[AVD_HEVC_MAX_DPB_SLOTS] = {false};

    if (!flush_refs) {
        const AVD_HEVC_ST_RPS *rps = &s0->ActiveStRps;
        for (uint32_t i = 0; i < rps->NumNegativePics; ++i) {
            int64_t ref_poc = (int64_t)curr_poc + (int64_t)rps->DeltaPocS0[i];
            if (ref_poc < (int64_t)INT32_MIN || ref_poc > (int64_t)INT32_MAX)
                continue;
            int32_t slot = AvdHevcFindSlotByPoc(ctx, (int32_t)ref_poc, -1);
            if (slot >= 0) {
                keep_ref[slot] = true;
                if (rps->UsedByCurrPicS0[i] && n_bef < AVD_HEVC_MAX_REFS)
                    st_bef[n_bef++] = slot;
            }
        }
        for (uint32_t i = 0; i < rps->NumPositivePics; ++i) {
            int64_t ref_poc = (int64_t)curr_poc + (int64_t)rps->DeltaPocS1[i];
            if (ref_poc < (int64_t)INT32_MIN || ref_poc > (int64_t)INT32_MAX)
                continue;
            int32_t slot = AvdHevcFindSlotByPoc(ctx, (int32_t)ref_poc, -1);
            if (slot >= 0) {
                keep_ref[slot] = true;
                if (rps->UsedByCurrPicS1[i] && n_aft < AVD_HEVC_MAX_REFS)
                    st_aft[n_aft++] = slot;
            }
        }
        int64_t max_lsb = (int64_t)1 << (sps->Log2MaxPicOrderCntLsbMinus4 + 4u);
        int64_t curr_msb = (int64_t)curr_poc - ((int64_t)curr_poc & (max_lsb - 1));
        for (uint32_t i = 0; i < s0->NumLongTermPics; ++i) {
            int64_t lt_poc = curr_msb + (int64_t)s0->LtPoc[i];
            if (lt_poc < (int64_t)INT32_MIN || lt_poc > (int64_t)INT32_MAX)
                continue;
            int32_t slot = AvdHevcFindSlotByPoc(ctx, (int32_t)lt_poc, -1);
            if (slot >= 0) {
                keep_ref[slot] = true;
                ctx->Dpb[slot].IsLongTerm = true;
                ctx->Dpb[slot].IsShortTerm = false;
                if (s0->LtUsedByCurrPic[i] && n_lt < AVD_HEVC_MAX_REFS)
                    lt_curr[n_lt++] = slot;
            }
        }

        for (uint32_t i = 0; i < limit; ++i) {
            if (!keep_ref[i]) {
                ctx->Dpb[i].IsShortTerm = false;
                ctx->Dpb[i].IsLongTerm = false;
                if (!ctx->Dpb[i].OutputNeeded)
                    ctx->Dpb[i].Allocated = false;
            }
        }
    }

    int32_t curr_slot = AvdHevcAllocFreeSlot(ctx, flush_refs);
    if (curr_slot < 0)
        return false;

    prep->CurrSlot = curr_slot;
    prep->CurrPoc = curr_poc;
    prep->IsIdr = is_idr;
    prep->IsBla = is_bla;
    prep->IsIrap = is_irap;
    prep->IsAllIntra = all_intra;
    prep->NextNoRaslOutputFlag = next_no_rasl;

    /* Build L0 / L1 reference lists and AVD hardware DPB ref table (max 8 entries). */
    for (uint32_t si = 0; si < num_slices; ++si) {
        const AVD_HEVC_SLICE_HDR *sl = &slices[si].Hdr;
        if (sl->SliceType == AVD_HEVC_SLICE_I)
            continue;

        /* Assemble candidate list (StCurrBefore, StCurrAfter, LtCurr) for L0 and
         * (StCurrAfter, StCurrBefore, LtCurr) for L1 per H.265 8.3.4. */
        int32_t cand0[AVD_HEVC_MAX_REFS * 3u];
        int32_t cand1[AVD_HEVC_MAX_REFS * 3u];
        uint32_t nc0 = 0u, nc1 = 0u;
        for (uint32_t i = 0; i < n_bef; ++i) cand0[nc0++] = st_bef[i];
        for (uint32_t i = 0; i < n_aft; ++i) cand0[nc0++] = st_aft[i];
        for (uint32_t i = 0; i < n_lt;  ++i) cand0[nc0++] = lt_curr[i];

        for (uint32_t i = 0; i < n_aft; ++i) cand1[nc1++] = st_aft[i];
        for (uint32_t i = 0; i < n_bef; ++i) cand1[nc1++] = st_bef[i];
        for (uint32_t i = 0; i < n_lt;  ++i) cand1[nc1++] = lt_curr[i];

        if (nc0 == 0u)
            return false; /* AVD-MFT-F15: refuse P/B slice with zero available references */

        uint32_t act0 = (uint32_t)sl->NumRefIdxL0ActiveMinus1 + 1u;
        prep->List0Len[si] = act0;
        for (uint32_t i = 0; i < act0; ++i) {
            int32_t dpb_slot = sl->RefPicListModFlagL0
                ? cand0[sl->ListEntryL0[i] % nc0]
                : cand0[i % nc0];
            int32_t hwi = AvdHevcAddHwRef(prep, dpb_slot);
            if (hwi < 0)
                return false;
            prep->List0HwIdx[si][i] = (uint8_t)hwi;
            prep->List0DpbSlot[si][i] = dpb_slot;
        }

        if (sl->SliceType == AVD_HEVC_SLICE_B) {
            uint32_t act1 = (uint32_t)sl->NumRefIdxL1ActiveMinus1 + 1u;
            prep->List1Len[si] = act1;
            for (uint32_t i = 0; i < act1; ++i) {
                int32_t dpb_slot = sl->RefPicListModFlagL1
                    ? cand1[sl->ListEntryL1[i] % nc1]
                    : cand1[i % nc1];
                int32_t hwi = AvdHevcAddHwRef(prep, dpb_slot);
                if (hwi < 0)
                    return false;
                prep->List1HwIdx[si][i] = (uint8_t)hwi;
                prep->List1DpbSlot[si][i] = dpb_slot;
            }
        }
    }

    AVD_HEVC_DPB_SLOT *cur = &ctx->Dpb[curr_slot];
    cur->Allocated = true;
    /* Marked as short-term reference only in AvdHevcEndFrame once decode succeeds,
     * so AvdHevcReleaseOutputSlot on build/submit error frees the slot cleanly. */
    cur->IsShortTerm = false;
    cur->IsLongTerm = false;
    cur->OutputNeeded = s0->PicOutputFlag;
    cur->IsIrap = is_irap;
    cur->Poc = curr_poc;
    cur->DecodeOrder = ctx->DecodeCounter++;
    cur->Pts = pts;
    cur->Duration = duration;
    return true;
}

void AvdHevcEndFrame(AVD_HEVC_CTX *ctx, const AVD_HEVC_SLICE_HDR *first_slice,
                     const AVD_HEVC_FRAME_PREP *prep)
{
    if (!ctx || !first_slice || !prep)
        return;

    if (prep->CurrSlot >= 0 && (uint32_t)prep->CurrSlot < AVD_HEVC_MAX_DPB_SLOTS)
        ctx->Dpb[prep->CurrSlot].IsShortTerm = true;

    /* H.265 8.3.1: update PrevTid0Pic only for TemporalId == 0 non-RASL/RADL/SLNR pictures. */
    uint8_t nt = first_slice->NalUnitType;
    bool is_slnr = (nt == AVD_HEVC_NAL_TRAIL_N || nt == AVD_HEVC_NAL_TSA_N ||
                    nt == AVD_HEVC_NAL_STSA_N || nt == AVD_HEVC_NAL_RADL_N ||
                    nt == AVD_HEVC_NAL_RASL_N);
    bool is_radl_rasl = (nt >= AVD_HEVC_NAL_RADL_N && nt <= AVD_HEVC_NAL_RASL_R);
    if (first_slice->TemporalId == 0u && !is_slnr && !is_radl_rasl)
        ctx->PrevTid0PicPoc = prep->CurrPoc;

    ctx->LastPicWasIntra = prep->IsAllIntra;
    ctx->NoRaslOutputFlag = prep->NextNoRaslOutputFlag;
    ctx->FirstPicAfterSeek = false;
}

int32_t AvdHevcPopOutput(AVD_HEVC_CTX *ctx, bool drain)
{
    if (!ctx)
        return -1;

    uint32_t limit = (ctx->DpbSlotCount > 0u) ? ctx->DpbSlotCount : AVD_HEVC_MAX_DPB_SLOTS;
    uint32_t pending = 0u;
    int32_t best = -1;

    for (uint32_t i = 0; i < limit; ++i) {
        if (!ctx->Dpb[i].OutputNeeded)
            continue;
        pending++;
        if (best < 0 ||
            ctx->Dpb[i].Poc < ctx->Dpb[best].Poc ||
            (ctx->Dpb[i].Poc == ctx->Dpb[best].Poc &&
             ctx->Dpb[i].DecodeOrder < ctx->Dpb[best].DecodeOrder)) {
            best = (int32_t)i;
        }
    }
    if (best < 0)
        return -1;

    if (!drain) {
        uint32_t reorder = 0u;
        if (!ctx->LowLatency && ctx->ActiveSpsId >= 0 && ctx->Sps[ctx->ActiveSpsId].Valid)
            reorder = ctx->Sps[ctx->ActiveSpsId].MaxNumReorderPics;
        if (pending <= reorder)
            return -1;
    }

    ctx->Dpb[best].OutputNeeded = false;
    return best;
}

void AvdHevcReleaseOutputSlot(AVD_HEVC_CTX *ctx, int32_t slot)
{
    if (!ctx || slot < 0 || (uint32_t)slot >= AVD_HEVC_MAX_DPB_SLOTS)
        return;
    ctx->Dpb[slot].OutputNeeded = false;
    if (!ctx->Dpb[slot].IsShortTerm && !ctx->Dpb[slot].IsLongTerm)
        ctx->Dpb[slot].Allocated = false;
}

/* ---------------- Hardware Instruction Stream Builder ---------------- */

static void AvdHevcEmitScalingListBody(AVD_PROG_BUILDER *pb, const AVD_HEVC_SCALING_LIST *sl,
                                       uint32_t mask)
{
    /* DC coefficients (4 words): 16x16[0..2], 16x16[3..5], 32x32[0..2], 32x32[3..5] */
    AvdProgPush(pb, ((uint32_t)sl->Dc16x16[0] << 16) | ((uint32_t)sl->Dc16x16[1] << 8) | sl->Dc16x16[2]);
    AvdProgPush(pb, ((uint32_t)sl->Dc16x16[3] << 16) | ((uint32_t)sl->Dc16x16[4] << 8) | sl->Dc16x16[5]);
    AvdProgPush(pb, ((uint32_t)sl->Dc32x32[0] << 16));
    AvdProgPush(pb, ((uint32_t)sl->Dc32x32[1] << 16));

    /* 4x4: transposed in stride 4 */
    for (uint32_t i = 0; i < 6u; ++i) {
        if ((mask & (1u << i)) == 0u)
            continue;
        for (uint32_t j = 0; j < 4u; ++j) {
            uint32_t w = ((uint32_t)sl->Sl4x4[i][j + 0u] << 24) |
                         ((uint32_t)sl->Sl4x4[i][j + 4u] << 16) |
                         ((uint32_t)sl->Sl4x4[i][j + 8u] << 8)  |
                         ((uint32_t)sl->Sl4x4[i][j + 12u]);
            AvdProgPush(pb, w);
        }
    }

    /* 8x8: transposed in stride 8 */
    for (uint32_t i = 0; i < 6u; ++i) {
        if ((mask & (1u << (6u + i))) == 0u)
            continue;
        for (uint32_t j = 0; j < 2u; ++j) {
            for (uint32_t k = 0; k < 8u; ++k) {
                uint32_t base = j * 32u + k;
                uint32_t w = ((uint32_t)sl->Sl8x8[i][base + 0u] << 24) |
                             ((uint32_t)sl->Sl8x8[i][base + 8u] << 16) |
                             ((uint32_t)sl->Sl8x8[i][base + 16u] << 8) |
                             ((uint32_t)sl->Sl8x8[i][base + 24u]);
                AvdProgPush(pb, w);
            }
        }
    }

    /* 16x16: transposed in stride 8 */
    for (uint32_t i = 0; i < 6u; ++i) {
        if ((mask & (1u << (12u + i))) == 0u)
            continue;
        for (uint32_t j = 0; j < 2u; ++j) {
            for (uint32_t k = 0; k < 8u; ++k) {
                uint32_t base = j * 32u + k;
                uint32_t w = ((uint32_t)sl->Sl16x16[i][base + 0u] << 24) |
                             ((uint32_t)sl->Sl16x16[i][base + 8u] << 16) |
                             ((uint32_t)sl->Sl16x16[i][base + 16u] << 8) |
                             ((uint32_t)sl->Sl16x16[i][base + 24u]);
                AvdProgPush(pb, w);
            }
        }
    }

    /* 32x32 (matrixId 0 and 3): transposed in stride 8 */
    for (uint32_t idx = 0; idx < 2u; ++idx) {
        uint32_t mid = (idx == 0u) ? 0u : 3u;
        if ((mask & (1u << (18u + mid))) == 0u)
            continue;
        for (uint32_t j = 0; j < 2u; ++j) {
            for (uint32_t k = 0; k < 8u; ++k) {
                uint32_t base = j * 32u + k;
                uint32_t w = ((uint32_t)sl->Sl32x32[idx][base + 0u] << 24) |
                             ((uint32_t)sl->Sl32x32[idx][base + 8u] << 16) |
                             ((uint32_t)sl->Sl32x32[idx][base + 16u] << 8) |
                             ((uint32_t)sl->Sl32x32[idx][base + 24u]);
                AvdProgPush(pb, w);
            }
        }
    }
}

static void AvdHevcEmitScalingLists(AVD_PROG_BUILDER *pb, const AVD_HEVC_SPS *sps,
                                    const AVD_HEVC_PPS *pps)
{
    if (!sps->ScalingListEnabledFlag) {
        AvdProgPush(pb, 0u);
        return;
    }

    if (pps->PpsScalingListDataPresentFlag) {
        uint32_t mask = 0x0027ffffu; /* all 4x4, 8x8, 16x16, plus 32x32[0,3] */
        AvdProgPush(pb, 0x01000000u | mask);
        AvdHevcEmitScalingListBody(pb, &pps->ScalingList, mask);
    } else if (sps->SpsScalingListDataPresentFlag) {
        uint32_t mask = sps->ScalingList.ExplicitMask & 0x0027ffffu;
        AvdProgPush(pb, 0x01000000u | mask);
        AvdHevcEmitScalingListBody(pb, &sps->ScalingList, mask);
    } else {
        /* Default scaling lists enabled */
        AvdProgPush(pb, 0x01000000u);
        AvdHevcEmitScalingListBody(pb, &sps->ScalingList, 0u);
    }
}

static void AvdHevcEmitWeights(AVD_PROG_BUILDER *pb, const AVD_HEVC_PPS *pps,
                               const AVD_HEVC_SLICE_HDR *sl)
{
    uint32_t hdr = AVD_OP_WEIGHTS_HDR;
    if (!sl->HasWeights) {
        AvdProgPush(pb, hdr);
        return;
    }

    if ((sl->SliceType == AVD_HEVC_SLICE_P && pps->WeightedPredFlag) ||
        (sl->SliceType == AVD_HEVC_SLICE_B && pps->WeightedBipredFlag)) {
        hdr |= AVD_OP_WEIGHTS_HDR_FLAG0(1u) |
               AVD_OP_WEIGHTS_HDR_LUMA(sl->LumaLog2WeightDenom) |
               AVD_OP_WEIGHTS_HDR_CHROMA(sl->ChromaLog2WeightDenom);
    } else {
        AvdProgPush(pb, hdr);
        return;
    }
    AvdProgPush(pb, hdr);

    /* AVD HEVC shifts AVD_OP_OFFSETS_OFFSET internally; pass raw syntax offsets. */
    uint32_t num_lists = (sl->SliceType == AVD_HEVC_SLICE_B) ? 2u : 1u;
    for (uint32_t lx = 0; lx < num_lists; ++lx) {
        uint32_t nrefs = ((lx == 0u) ? sl->NumRefIdxL0ActiveMinus1 : sl->NumRefIdxL1ActiveMinus1) + 1u;
        for (uint32_t i = 0; i < nrefs; ++i) {
            if (sl->LumaWeightFlag[lx][i]) {
                AvdProgPush(pb, AVD_OP_WEIGHTS | AVD_OP_WEIGHTS_IDENT(1u) |
                            AVD_OP_WEIGHTS_LIST_IDX(lx) | AVD_OP_WEIGHTS_INDEX(i) |
                            AVD_OP_WEIGHTS_WEIGHT((uint32_t)sl->LumaWeight[lx][i]));
                AvdProgPush(pb, AVD_OP_OFFSETS | AVD_OP_OFFSETS_OFFSET((uint32_t)sl->LumaOffset[lx][i]));
            }
            if (sl->ChromaWeightFlag[lx][i]) {
                for (uint32_t j = 0; j < 2u; ++j) {
                    AvdProgPush(pb, AVD_OP_WEIGHTS | AVD_OP_WEIGHTS_IDENT(2u + j) |
                                AVD_OP_WEIGHTS_LIST_IDX(lx) | AVD_OP_WEIGHTS_INDEX(i) |
                                AVD_OP_WEIGHTS_WEIGHT((uint32_t)sl->ChromaWeight[lx][i][j]));
                    AvdProgPush(pb, AVD_OP_OFFSETS | AVD_OP_OFFSETS_OFFSET((uint32_t)sl->ChromaOffset[lx][i][j]));
                }
            }
        }
    }
}

bool AvdHevcBuildProgram(const AVD_HEVC_CTX *ctx, const AVD_HEVC_BUF_LAYOUT *layout,
                         const AVD_HEVC_SCRATCH_IOVAS *scratch,
                         const AVD_HEVC_SLICE_INPUT *slices, uint32_t num_slices,
                         const AVD_HEVC_FRAME_PREP *prep,
                         AVD_PROG_BUILDER *pb, uint32_t *out_pp_kicks)
{
    if (!ctx || !layout || !scratch || !slices || num_slices == 0u ||
        num_slices > AVD_HEVC_MAX_SLICES || !prep || !pb || prep->CurrSlot < 0)
        return false;

    const AVD_HEVC_SLICE_HDR *s0 = &slices[0].Hdr;
    const AVD_HEVC_PPS *pps = &ctx->Pps[s0->PpsId];
    const AVD_HEVC_SPS *sps = &ctx->Sps[pps->SpsId];
    const AVD_HEVC_DPB_SLOT *cur = &ctx->Dpb[prep->CurrSlot];

    uint32_t w = layout->CodedWidth;
    uint32_t h = layout->CodedHeight;
    uint32_t bpl = layout->YStride;
    bool intra_hdr = prep->IsAllIntra;
    bool v5_hdr = (ctx->Quirks & APPLE_AVD_QUIRK_HEVC_V5_HEADER) != 0u;
    uint32_t dma_cfg = v5_hdr ? AVD_HEVC_DMA_CONFIG : 0u;

    /* Word 0: Leading AVD_OP_EXEC (REV3 vs REV4 from HwVersion; 0 defaults to REV4) */
    AvdProgPush(pb, AVD_OP_EXEC | AvdExecStartFlag(ctx->HwVersion) | AVD_OP_EXEC_FIFO_IDX(0u));

    /* Word 1..17: Picture Header (unpacked NV12/P010 linear output, PACKED=0) */
    AvdProgPush(pb, AVD_OP_HDR | AVD_OP_HDR_FLAG_DECOMP(1u) |
                AVD_OP_HDR_FLAG_INTRA(intra_hdr) | AVD_OP_HDR_CONST |
                AVD_OP_HDR_FLAG_PIPE_STATE(1u));
    AvdProgPush(pb, AVD_HDR_CODEC_MODE(APPLE_AVD_CODEC_HEVC));
    AvdProgPush(pb, AVD_HDR_HEIGHT(h - 1u) | AVD_HDR_WIDTH(w - 1u));
    AvdProgPush(pb, 0u);
    AvdProgPush(pb, AVD_HDR_HEIGHT((h - 1u) >> 3) | AVD_HDR_WIDTH((w - 1u) >> 3));

    /* Word 6: SPS transform / block sizes / bit depth / chroma format (Linux avd-hevc.c:340-360) */
    uint32_t max_cb_m3 = (uint32_t)sps->Log2MinCbSizeMinus3 + (uint32_t)sps->Log2DiffMaxMinCbSize;
    uint32_t max_tb_m2 = (uint32_t)sps->Log2MinTbSizeMinus2 + (uint32_t)sps->Log2DiffMaxMinTbSize;
    uint32_t sps_txfm = AVD_HDR_COMMON_CHROMA_FORMAT(sps->ChromaFormatIdc) |
                        AVD_HDR_COMMON_BIT_DEPTH_C(sps->BitDepthChromaMinus8) |
                        AVD_HDR_COMMON_BIT_DEPTH_L(sps->BitDepthLumaMinus8) |
                        AVD_HDR_COMMON_MIN_LUMA_CBS(sps->Log2MinCbSizeMinus3) |
                        AVD_HDR_COMMON_LUMA_CBS(max_cb_m3) |
                        AVD_HDR_COMMON_MIN_LUMA_TBS(sps->Log2MinTbSizeMinus2) |
                        AVD_HDR_COMMON_LUMA_TBS(max_tb_m2) |
                        AVD_HDR_COMMON_TR_INTER(sps->MaxTransformHierarchyDepthInter) |
                        AVD_HDR_COMMON_TR_INTRA(sps->MaxTransformHierarchyDepthIntra) |
                        AVD_HDR_COMMON_FLAG0(sps->AmpEnabledFlag);
    AvdProgPush(pb, sps_txfm);

    /* Word 7: SPS PCM (Linux avd-hevc.c:21-25, 243-253) */
    uint32_t sps_pcm = 0u;
    if (sps->PcmEnabledFlag) {
        uint32_t max_pcm = (uint32_t)sps->Log2MinPcmCbSizeMinus3 +
                           (uint32_t)sps->Log2DiffMaxMinPcmCbSize;
        sps_pcm = (1u << 12) |
                  (((uint32_t)sps->PcmBitDepthLumaMinus1 & 0x0fu) << 8) |
                  (((uint32_t)sps->PcmBitDepthChromaMinus1 & 0x0fu) << 4) |
                  (((uint32_t)sps->Log2MinPcmCbSizeMinus3 & 0x03u) << 2) |
                  (max_pcm & 0x03u);
    }
    AvdProgPush(pb, sps_pcm);

    /* Word 8: SPS flags */
    uint32_t sps_flags = (1u << 3) |
                         (sps->StrongIntraSmoothingEnabledFlag ? (1u << 9) : 0u);
    AvdProgPush(pb, sps_flags);

    /* Word 9: PPS flags — validate DiffCuQpDeltaDepth bounds before subtraction. */
    if (pps->DiffCuQpDeltaDepth > sps->Log2DiffMaxMinCbSize ||
        sps->Log2CtbSize < (uint32_t)pps->DiffCuQpDeltaDepth + 3u)
        return false;
    uint32_t pps_flags = ((uint32_t)(sps->Log2CtbSize - 3u) << 3) |
                         ((uint32_t)(pps->Log2ParallelMergeLevelMinus2 & 0x07u) << 9) |
                         (pps->EntropyCodingSyncEnabledFlag ? (1u << 12) : 0u) |
                         (pps->TilesEnabledFlag ? (1u << 13) : 0u) |
                         (pps->TransquantBypassEnabledFlag ? (1u << 14) : 0u) |
                         (((uint32_t)(sps->Log2CtbSize - pps->DiffCuQpDeltaDepth - 3u) & 0x03u) << 15) |
                         (pps->CuQpDeltaEnabledFlag ? (1u << 17) : 0u) |
                         (pps->TransformSkipEnabledFlag ? (1u << 18) : 0u) |
                         (pps->ConstrainedIntraPredFlag ? (1u << 19) : 0u) |
                         (pps->SignDataHidingEnabledFlag ? (1u << 20) : 0u) |
                         ((!prep->IsIdr && sps->TemporalMvpEnabledFlag) ? (1u << 21) : 0u);
    AvdProgPush(pb, pps_flags);

    /* Word 10: PPS chroma QP offsets */
    AvdProgPush(pb, AVD_HDR_H26X_QP_OFFSET_CB((uint32_t)pps->PpsCbQpOffset) |
                    AVD_HDR_H26X_QP_OFFSET_CR((uint32_t)pps->PpsCrQpOffset));

    /* Words 11..16: 6 zero words */
    for (uint32_t i = 0; i < 6u; ++i)
        AvdProgPush(pb, 0u);

    /* Word 17: FEAT (H26X | COMMON | PIPE_STATE_EN) */
    AvdProgPush(pb, AVD_HDR_FEAT_H26X | AVD_HDR_FEAT_COMMON | AVD_HDR_FEAT_PIPE_STATE_EN(1u));

    /* Words 18..21: 4 DMA config words on BOTH v4 (0,0,0,0) and v5 (1<<26, 0, 1<<26, 1<<26)
     * matching Linux avd-hevc.c:366-376. */
    AvdProgPush(pb, dma_cfg);
    AvdProgPush(pb, 0u);
    AvdProgPush(pb, dma_cfg);
    AvdProgPush(pb, dma_cfg);

    /* Scratch table pointers in exact hardware order (Linux avd-hevc.c:380-407):
     *   [0] PipeState
     *   [1] IpAbove
     *   [2] LfAbove
     *   [3] LfAboveInfo
     *   [4] LfLeft      (non-zero when TilesEnabledFlag || !v5_hdr)
     *   [5] LfLeftInfo  (non-zero when TilesEnabledFlag || !v5_hdr)
     *   [v5 only] reserved scratch slot (0, 0)
     *   [8] AzAbove
     *   [9] SwLeft      (non-zero when TilesEnabledFlag || !v5_hdr)
     */
    AvdProgPushAddr(pb, scratch->PipeState);
    AvdProgPushAddr(pb, scratch->IpAbove);
    AvdProgPushAddr(pb, scratch->LfAbove);
    AvdProgPushAddr(pb, scratch->LfAboveInfo);
    if (pps->TilesEnabledFlag || !v5_hdr) {
        AvdProgPushAddr(pb, scratch->LfLeft);
        AvdProgPushAddr(pb, scratch->LfLeftInfo);
        if (v5_hdr)
            AvdProgPushAddr(pb, 0ULL);
        AvdProgPushAddr(pb, scratch->AzAbove);
        AvdProgPushAddr(pb, scratch->SwLeft);
    } else {
        AvdProgPushAddr(pb, 0ULL);
        AvdProgPushAddr(pb, 0ULL);
        AvdProgPushAddr(pb, 0ULL); /* v5 reserved scratch slot */
        AvdProgPushAddr(pb, scratch->AzAbove);
        AvdProgPushAddr(pb, 0ULL);
    }

    /* DMA config 5 */
    AvdProgPush(pb, 0u);

    /* Current picture compressed tile + aux zero pointer + linear Y/UV output */
    AvdProgPushComp(pb, cur->CompIova, layout->Comp.Offsets);
    AvdProgPushAddr(pb, 0ULL); /* color/end-of-ref slot */
    AvdProgPushAddr(pb, cur->YIova);
    AvdProgPush(pb, bpl);
    AvdProgPushAddr(pb, cur->UvIova);
    AvdProgPush(pb, bpl);
    AvdProgPush(pb, 0u);
    AvdProgPush(pb, AVD_HDR_HEIGHT(h - 1u) | AVD_HDR_WIDTH(w - 1u));

    /* Reference picture header table (emitted whenever any slice in picture is inter) */
    if (!intra_hdr) {
        AvdProgPush(pb, dma_cfg); /* 1<<26 on v5, 0 on v4 (Linux avd-hevc.c:127) */
        AvdProgPushAddr(pb, scratch->RefAboveInfo);
        AvdProgPushAddr(pb, cur->MvIova);
        AvdProgPush(pb, 0u);
        AvdProgPush(pb, 0u);
        AvdProgPush(pb, 0u);
        AvdProgPush(pb, 0u);

        for (uint32_t n = 0; n < prep->RefCount; ++n) {
            const AVD_HEVC_DPB_SLOT *ref = &ctx->Dpb[prep->RefSlots[n]];
            int32_t delta_poc = prep->CurrPoc - ref->Poc;
            uint32_t ref_hdr = AVD_REF_NUM(prep->RefCount - 1u) |
                               AVD_REF_FLAG_CONST |
                               AVD_REF_FLAG_LONG(ref->IsLongTerm) |
                               AVD_REF_DELTA_POC((uint32_t)delta_poc);
            AvdProgPush(pb, ref_hdr);
            AvdProgPushComp(pb, ref->CompIova, layout->Comp.Offsets);
        }
    }

    /* Scaling lists */
    AvdHevcEmitScalingLists(pb, sps, pps);

    /* Tile boundary table */
    uint32_t num_tile_cols = pps->TilesEnabledFlag ? ((uint32_t)pps->NumTileColumnsMinus1 + 1u) : 1u;
    uint32_t num_tile_rows = pps->TilesEnabledFlag ? ((uint32_t)pps->NumTileRowsMinus1 + 1u) : 1u;
    uint32_t col_bd[AVD_HEVC_MAX_TILE_COLS + 1u] = {0};
    uint32_t row_bd[AVD_HEVC_MAX_TILE_ROWS + 1u] = {0};

    if (pps->TilesEnabledFlag) {
        for (uint32_t i = 0; i < num_tile_cols; ++i)
            col_bd[i + 1u] = col_bd[i] + pps->ColumnWidth[i];
        for (uint32_t i = 0; i < num_tile_rows; ++i)
            row_bd[i + 1u] = row_bd[i] + pps->RowHeight[i];
        if (col_bd[num_tile_cols] != sps->CtbWidth || row_bd[num_tile_rows] != sps->CtbHeight)
            return false;
    } else {
        col_bd[1] = sps->CtbWidth;
        row_bd[1] = sps->CtbHeight;
    }

    /* Slice + tile segment loop */
    uint32_t pos = 0u;
    uint32_t c0x = 0u;
    int32_t last_ctx_row = 0, last_ctx_col = 0;
    int32_t last_q1_row = -1, last_q1_col = -1;
    int32_t last_dep = 0;
    bool has_tiles = pps->TilesEnabledFlag;
    uint32_t total_kicks = 0u;
    uint32_t total_tiles = num_tile_cols * num_tile_rows;

    for (uint32_t si = 0; si < num_slices; ++si) {
        const AVD_HEVC_SLICE_HDR *sl = &slices[si].Hdr;
        uint32_t num_ep = has_tiles ? sl->NumEntryPointOffsets : 0u;
        uint32_t seg_count = num_ep + 1u;
        size_t seg_off = 0u;

        for (uint32_t n = 0; n < seg_count; ++n) {
            size_t seg_len;
            if (has_tiles && num_ep > 0u && n < num_ep) {
                seg_len = sl->EntryPointOffsets[n];
                if (seg_len == 0u || seg_off + seg_len >= sl->DataByteLength)
                    return false;
            } else {
                if (seg_off >= sl->DataByteLength)
                    return false;
                seg_len = sl->DataByteLength - seg_off;
            }

            uint32_t t;
            if (n > 0u) t = 1u;
            else if (sl->FirstSliceSegmentInPicFlag) t = 3u;
            else if (sl->DependentSliceSegmentFlag && !has_tiles) t = 0u;
            else if (sl->DependentSliceSegmentFlag && last_dep == 0) t = 1u;
            else if (!has_tiles) t = 2u;
            else if (sl->DependentSliceSegmentFlag) t = 0u;
            else t = 3u;

            uint64_t seg_va = slices[si].NalIova + (uint64_t)(sl->DataByteOffset + seg_off);
            AvdProgPushCodedData(pb, seg_va, AVD_OP_CODED_DATA_TYPE(t), (uint32_t)seg_len);
            seg_off += seg_len;

            if (has_tiles && pos >= total_tiles)
                return false; /* AVD-MFT-F16: guard tile row/col boundary underflow */

            uint32_t sx = has_tiles ? (pos / num_tile_cols) : 0u;
            uint32_t sy = has_tiles ? (pos % num_tile_cols) : 0u;
            uint32_t rx, cy;
            if (n > 0u || (has_tiles && !sl->DependentSliceSegmentFlag)) {
                rx = row_bd[sx];
                cy = col_bd[sy];
            } else if (!sl->FirstSliceSegmentInPicFlag) {
                rx = sl->SliceSegmentAddress / sps->CtbWidth;
                cy = sl->SliceSegmentAddress % sps->CtbWidth;
            } else {
                rx = 0u;
                cy = 0u;
            }
            uint32_t mxy = ((rx & 0x0fffu) << 12) | (cy & 0x0fffu);
            uint32_t cxy = (n == 0u && sl->DependentSliceSegmentFlag) ? c0x : mxy;

            if (n == 0u) {
                AvdProgPush(pb, AVD_OP_SL_LOC | cxy);
                c0x = cxy;

                /* QP command */
                int32_t qp = 26 + (int32_t)pps->InitQpMinus26 + sl->SliceQpDelta;
                int32_t cb_qp = (int32_t)pps->PpsCbQpOffset + (int32_t)sl->SliceCbQpOffset;
                int32_t cr_qp = (int32_t)pps->PpsCrQpOffset + (int32_t)sl->SliceCrQpOffset;
                AvdProgPush(pb, AVD_OP_QP |
                            AVD_OP_QP_VAL((uint32_t)qp) |
                            AVD_OP_QP_CB_OFF((uint32_t)cb_qp) |
                            AVD_OP_QP_CR_OFF((uint32_t)cr_qp));

                /* Deblocking filter (AVD-MFT-F12): EN gated solely on !disabled_flag,
                 * signed 4-bit offsets masked via AVD_OP_DBLK_OFF0/OFF1. */
                uint32_t dblk = AVD_OP_DBLK |
                                AVD_OP_DBLK_FLAG_SAO_CHROMA(sl->SaoChromaFlag) |
                                AVD_OP_DBLK_FLAG_SAO_LUMA(sl->SaoLumaFlag) |
                                AVD_OP_DBLK_FLAG_FULL_EN(sl->SliceLoopFilterAcrossSlicesEnabledFlag) |
                                AVD_OP_DBLK_FLAG_TILES_EN(!pps->TilesEnabledFlag || pps->LoopFilterAcrossTilesEnabledFlag) |
                                AVD_OP_DBLK_FLAG_PCM_EN(sps->PcmEnabledFlag && !sps->PcmLoopFilterDisabledFlag);
                if (!sl->SliceDeblockingFilterDisabledFlag) {
                    dblk |= AVD_OP_DBLK_FLAG_EN(1u) |
                            AVD_OP_DBLK_OFF0((uint32_t)sl->SliceTcOffsetDiv2) |
                            AVD_OP_DBLK_OFF1((uint32_t)sl->SliceBetaOffsetDiv2);
                }
                AvdProgPush(pb, dblk);

                if (sl->SliceType == AVD_HEVC_SLICE_P || sl->SliceType == AVD_HEVC_SLICE_B) {
                    for (uint32_t i = 0; i < prep->List0Len[si]; ++i) {
                        AvdProgPush(pb, AVD_OP_REF | AVD_OP_REF_LIST_IDX(0u) |
                                    AVD_OP_REF_LOOP_IDX(i) |
                                    AVD_OP_REF_DBP_IDX(prep->List0HwIdx[si][i]));
                    }
                    if (sl->SliceType == AVD_HEVC_SLICE_B) {
                        for (uint32_t i = 0; i < prep->List1Len[si]; ++i) {
                            AvdProgPush(pb, AVD_OP_REF | AVD_OP_REF_LIST_IDX(1u) |
                                        AVD_OP_REF_LOOP_IDX(i) |
                                        AVD_OP_REF_DBP_IDX(prep->List1HwIdx[si][i]));
                        }
                    }
                    AvdHevcEmitWeights(pb, pps, sl);
                }
            }

            bool emit_ctb_dim = (n > 0u) ||
                ((has_tiles || sl->FirstSliceSegmentInPicFlag) &&
                 !(sl->DependentSliceSegmentFlag && last_dep != 0));
            if (emit_ctb_dim) {
                uint32_t start_xy = (n > 0u || sl->DependentSliceSegmentFlag) ? mxy : cxy;
                AvdProgPush(pb, AVD_OP_SL_DIM_START | start_xy);

                uint32_t end_y, end_x, qx = 0u;
                if (n > 0u || has_tiles) {
                    end_y = row_bd[sx + 1u] - 1u;
                    end_x = col_bd[sy + 1u] - 1u;
                    if (((int32_t)sy >= last_ctx_col && (int32_t)sx > last_ctx_row) ||
                        (last_q1_col >= 0 && (int32_t)sy <= last_q1_col &&
                         (int32_t)sx > last_q1_row)) {
                        qx |= 8u;
                    }
                    if (n > 0u) {
                        if (sx > 0u && (int32_t)sx == last_ctx_row + 1) {
                            qx |= 4u;
                            if ((qx & 8u) == 0u) {
                                last_q1_row = (int32_t)sx;
                                last_q1_col = (int32_t)sy;
                            }
                        }
                    } else {
                        last_ctx_row = (int32_t)sx;
                        last_ctx_col = (int32_t)sy;
                        last_q1_row = -1;
                        last_q1_col = -1;
                    }
                } else {
                    end_y = sps->CtbHeight - 1u;
                    end_x = sps->CtbWidth - 1u;
                    qx = 0u;
                }
                AvdProgPush(pb, AVD_SL_DIM_END_ROW(qx) | AVD_SL_DIM_END_COL(sy) |
                            AVD_SL_DIM_END_Y(end_y) | AVD_SL_DIM_END_X(end_x));
            }

            if (n > 0u || !(sl->DependentSliceSegmentFlag && last_dep != 0))
                pos++;
            last_dep = emit_ctb_dim ? 1 : 0;

            if (n == 0u) {
                uint32_t sl_ref = AVD_OP_SL_REF;
                bool emit_coloc = false;
                uint64_t coloc_mv_iova = 0ULL;

                if (sl->SliceType == AVD_HEVC_SLICE_I) {
                    sl_ref |= AVD_OP_SL_REF_SLICE_I(1u);
                } else {
                    if (sl->SliceType == AVD_HEVC_SLICE_P)
                        sl_ref |= AVD_OP_SL_REF_SLICE_P(1u);

                    sl_ref |= AVD_OP_SL_REF_MAX_MERGE(sl->MaxNumMergeCand);
                    if (sl->TemporalMvpEnabledFlag && !sl->CollocatedFromL0Flag)
                        sl_ref |= AVD_OP_SL_REF_FLAG0(1u);
                    if (sl->CabacInitFlag)
                        sl_ref |= AVD_OP_SL_REF_FLAG_CABAC(1u);
                    /* AVD-MFT-F13: mvd_l1_zero bit ONLY on B-slices, never P-slices! */
                    if (sl->SliceType == AVD_HEVC_SLICE_B) {
                        if (!sl->MvdL1ZeroFlag)
                            sl_ref |= AVD_OP_SL_REF_FLAG1(1u);
                        sl_ref |= AVD_OP_SL_REF_NUM_L1(sl->NumRefIdxL1ActiveMinus1);
                    }
                    sl_ref |= AVD_OP_SL_REF_NUM_L0(sl->NumRefIdxL0ActiveMinus1);
                    if (sl->TemporalMvpEnabledFlag || sl->DependentSliceSegmentFlag)
                        sl_ref |= AVD_OP_SL_REF_FLAG2(1u);

                    bool can_coloc = !sl->DependentSliceSegmentFlag &&
                                     sl->TemporalMvpEnabledFlag &&
                                     sl->FirstSliceSegmentInPicFlag &&
                                     !(sl->SliceType == AVD_HEVC_SLICE_P && ctx->LastPicWasIntra);
                    if (can_coloc) {
                        bool use_l0 = (sl->SliceType == AVD_HEVC_SLICE_P) || sl->CollocatedFromL0Flag;
                        uint32_t cidx = sl->CollocatedRefIdx;
                        int32_t ref_slot = -1;
                        if (use_l0 && cidx < prep->List0Len[si])
                            ref_slot = prep->List0DpbSlot[si][cidx];
                        else if (!use_l0 && cidx < prep->List1Len[si])
                            ref_slot = prep->List1DpbSlot[si][cidx];
                        if (ref_slot >= 0 && !ctx->Dpb[ref_slot].IsIrap) {
                            sl_ref |= AVD_OP_SL_REF_SLICE_B(1u);
                            emit_coloc = true;
                            coloc_mv_iova = ctx->Dpb[ref_slot].MvIova;
                        }
                    }
                }
                AvdProgPush(pb, sl_ref);
                if (emit_coloc)
                    AvdProgPushAddr(pb, coloc_mv_iova);
            }

            /* Motion-vector window origin (column 1 | mxy) */
            AvdProgPush(pb, (1u << 24) | mxy);

            bool is_very_last = (si + 1u == num_slices) && (n + 1u == seg_count);
            AvdProgPush(pb, AVD_OP_EXEC | AVD_OP_EXEC_FIFO_IDX(0u) |
                        AVD_OP_EXEC_FLAG_END(is_very_last));
            total_kicks++;
        }
    }

    if (out_pp_kicks)
        *out_pp_kicks = (total_kicks > 0u) ? total_kicks : 1u;
    return !pb->Overflow;
}
