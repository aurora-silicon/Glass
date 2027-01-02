/* SPDX-License-Identifier: MIT */
/*
 * AvdH264Core.c - Portable MIT C11 H.264 (AVC) parser, DPB manager, and
 * Apple AVD rev4/v5 hardware instruction-stream builder.
 */
#include "AvdH264Core.h"

#include <limits.h>
#include <string.h>

/* ITU-T H.264 Table 7-3 / 7-4 default scaling lists (in raster order). */
static const uint8_t kH264Default4x4Intra[16] = {
     6, 13, 20, 28,
    13, 20, 28, 32,
    20, 28, 32, 37,
    28, 32, 37, 42
};

static const uint8_t kH264Default4x4Inter[16] = {
    10, 14, 20, 24,
    14, 20, 24, 27,
    20, 24, 27, 30,
    24, 27, 30, 34
};

static const uint8_t kH264Default8x8Intra[64] = {
     6, 10, 13, 16, 18, 23, 25, 27,
    10, 11, 16, 18, 23, 25, 27, 29,
    13, 16, 18, 23, 25, 27, 29, 31,
    16, 18, 23, 25, 27, 29, 31, 33,
    18, 23, 25, 27, 29, 31, 33, 36,
    23, 25, 27, 29, 31, 33, 36, 38,
    25, 27, 29, 31, 33, 36, 38, 40,
    27, 29, 31, 33, 36, 38, 40, 42
};

static const uint8_t kH264Default8x8Inter[64] = {
     9, 13, 15, 17, 19, 21, 22, 24,
    13, 13, 17, 19, 21, 22, 24, 25,
    15, 17, 19, 21, 22, 24, 25, 27,
    17, 19, 21, 22, 24, 25, 27, 28,
    19, 21, 22, 24, 25, 27, 28, 30,
    21, 22, 24, 25, 27, 28, 30, 32,
    22, 24, 25, 27, 28, 30, 32, 33,
    24, 25, 27, 28, 30, 32, 33, 35
};

static const uint8_t kZigzag4x4[16] = {
     0,  1,  4,  8,
     5,  2,  3,  6,
     9, 12, 13, 10,
     7, 11, 14, 15
};

static const uint8_t kZigzag8x8[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63
};

static bool AvdH264IsHighProfile(uint8_t profile_idc)
{
    switch (profile_idc) {
    case 100: case 110: case 122: case 244: case 44:
    case 83:  case 86:  case 118: case 128: case 138:
    case 139: case 134: case 135:
        return true;
    default:
        return false;
    }
}

static bool AvdH264ParseScalingList(AVD_BIT_READER *br, uint8_t *dst_raster,
                                    uint32_t size, const uint8_t *default_list,
                                    bool *out_used_default)
{
    const uint8_t *scan = (size == 16u) ? kZigzag4x4 : kZigzag8x8;
    int32_t last_scale = 8;
    int32_t next_scale = 8;
    bool used_default = false;

    for (uint32_t j = 0; j < size; ++j) {
        if (next_scale != 0) {
            int32_t delta = AvdBrReadSe(br);
            if (br->Error)
                return false;
            next_scale = (last_scale + delta + 256) & 0xff;
            if (j == 0u && next_scale == 0) {
                used_default = true;
                break;
            }
        }
        last_scale = (next_scale == 0) ? last_scale : next_scale;
        dst_raster[scan[j]] = (uint8_t)last_scale;
    }

    if (used_default)
        memcpy(dst_raster, default_list, size);
    if (out_used_default)
        *out_used_default = used_default;
    return !br->Error;
}

static void AvdH264SkipHrdParams(AVD_BIT_READER *br)
{
    uint32_t cpb_cnt_minus1 = AvdBrReadUe(br);
    if (br->Error || cpb_cnt_minus1 >= 32u) {
        br->Error = true;
        return;
    }
    AvdBrSkipBits(br, 8u); /* bit_rate_scale(4) + cpb_size_scale(4) */
    for (uint32_t i = 0; i <= cpb_cnt_minus1 && !br->Error; ++i) {
        (void)AvdBrReadUe(br); /* bit_rate_value_minus1 */
        (void)AvdBrReadUe(br); /* cpb_size_value_minus1 */
        (void)AvdBrReadBit(br); /* cbr_flag */
    }
    AvdBrSkipBits(br, 20u); /* initial/dpb/time_offset lengths (5+5+5+5) */
}

static void AvdH264ParseVui(AVD_BIT_READER *br, AVD_H264_SPS *sps)
{
    if (AvdBrReadBit(br)) { /* aspect_ratio_info_present_flag */
        uint32_t ar_idc = AvdBrReadBits(br, 8u);
        if (ar_idc == 255u) {
            uint32_t sw = AvdBrReadBits(br, 16u);
            uint32_t sh = AvdBrReadBits(br, 16u);
            if (!br->Error && sw > 0u && sh > 0u) {
                sps->Vui.HasSar = true;
                sps->Vui.SarNum = sw;
                sps->Vui.SarDen = sh;
            }
        } else if (!br->Error) {
            uint32_t sn = 0u, sd = 0u;
            if (AvdLookupSarIdc(ar_idc, &sn, &sd)) {
                sps->Vui.HasSar = true;
                sps->Vui.SarNum = sn;
                sps->Vui.SarDen = sd;
            }
        }
    }
    if (AvdBrReadBit(br)) /* overscan_info_present_flag */
        (void)AvdBrReadBit(br);
    if (AvdBrReadBit(br)) { /* video_signal_type_present_flag */
        AvdBrSkipBits(br, 3u); /* video_format */
        bool full_range = AvdBrReadBit(br) != 0u;
        bool col_desc = AvdBrReadBit(br) != 0u;
        uint8_t prim = 2u, xfer = 2u, mat = 2u;
        if (col_desc) {
            prim = (uint8_t)AvdBrReadBits(br, 8u);
            xfer = (uint8_t)AvdBrReadBits(br, 8u);
            mat = (uint8_t)AvdBrReadBits(br, 8u);
        }
        if (!br->Error) {
            sps->Vui.HasColor = true;
            sps->Vui.VideoFullRange = full_range;
            sps->Vui.ColourPrimaries = prim;
            sps->Vui.TransferCharacteristics = xfer;
            sps->Vui.MatrixCoeffs = mat;
        }
    }
    if (AvdBrReadBit(br)) { /* chroma_loc_info_present_flag */
        (void)AvdBrReadUe(br);
        (void)AvdBrReadUe(br);
    }
    if (AvdBrReadBit(br)) { /* timing_info_present_flag */
        uint32_t num_units = AvdBrReadBits(br, 32u);
        uint32_t time_scale = AvdBrReadBits(br, 32u);
        (void)AvdBrReadBit(br); /* fixed_frame_rate_flag */
        /* H.264 Table E-6: frame rate = time_scale / (2 * num_units_in_tick). */
        if (!br->Error && num_units > 0u && time_scale > 0u) {
            uint32_t fn = time_scale;
            uint32_t fd = num_units;
            if ((fn & 1u) == 0u) {
                fn >>= 1;
            } else if (fd <= UINT32_MAX / 2u) {
                fd <<= 1;
            } else {
                fn >>= 1;
            }
            if (fn > 0u && fd > 0u) {
                sps->Vui.HasTiming = true;
                sps->Vui.FpsNum = fn;
                sps->Vui.FpsDen = fd;
            }
        }
    }
    bool nal_hrd = AvdBrReadBit(br) != 0u;
    if (nal_hrd)
        AvdH264SkipHrdParams(br);
    bool vcl_hrd = AvdBrReadBit(br) != 0u;
    if (vcl_hrd)
        AvdH264SkipHrdParams(br);
    if (nal_hrd || vcl_hrd)
        (void)AvdBrReadBit(br); /* low_delay_hrd_flag */
    (void)AvdBrReadBit(br);     /* pic_struct_present_flag */
    if (AvdBrReadBit(br)) {     /* bitstream_restriction_flag */
        (void)AvdBrReadBit(br); /* motion_vectors_over_pic_boundaries_flag */
        (void)AvdBrReadUe(br);  /* max_bytes_per_pic_denom */
        (void)AvdBrReadUe(br);  /* max_bits_per_mb_denom */
        (void)AvdBrReadUe(br);  /* log2_max_mv_length_horizontal */
        (void)AvdBrReadUe(br);  /* log2_max_mv_length_vertical */
        uint32_t reorder = AvdBrReadUe(br);
        uint32_t buffering = AvdBrReadUe(br);
        if (!br->Error) {
            sps->HasReorderLimit = true;
            sps->MaxNumReorderFrames = (reorder > 16u) ? 16u : (uint8_t)reorder;
            sps->MaxDecFrameBuffering = (buffering > 16u) ? 16u : (uint8_t)buffering;
        }
    }
}

void AvdH264Init(AVD_H264_CTX *ctx, uint32_t quirks)
{
    memset(ctx, 0, sizeof(*ctx));
    ctx->ActiveSpsId = -1;
    ctx->ActivePpsId = -1;
    ctx->MaxLongTermFrameIdx = -1;
    ctx->Quirks = quirks;
}

void AvdH264ResetDpb(AVD_H264_CTX *ctx)
{
    for (uint32_t i = 0; i < AVD_H264_MAX_DPB_SLOTS; ++i) {
        /* Preserve bound DMA addresses/cookies while clearing picture state. */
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
    ctx->PrevPicOrderCntMsb = 0;
    ctx->PrevPicOrderCntLsb = 0u;
    ctx->PrevFrameNum = 0u;
    ctx->PrevFrameNumOffset = 0;
    ctx->MaxLongTermFrameIdx = -1;
}

static bool AvdH264ExtradataNalCb(void *vctx, const uint8_t *nal, size_t size)
{
    AVD_H264_CTX *ctx = (AVD_H264_CTX *)vctx;
    if (!nal || size == 0u)
        return false;
    uint8_t ntype = nal[0] & 0x1fu;
    if (ntype == AVD_H264_NAL_SPS)
        return AvdH264ParseSps(ctx, nal, size, NULL);
    if (ntype == AVD_H264_NAL_PPS)
        return AvdH264ParsePps(ctx, nal, size, NULL);
    return true;
}

bool AvdH264ParseExtradata(AVD_H264_CTX *ctx, const uint8_t *data, size_t size)
{
    if (!ctx || !data || size == 0u)
        return false;

    if (AvdIsAnnexB(data, size)) {
        AVD_NAL_ITER it;
        AVD_NAL_SLICE nal;
        AvdNalIterInitAnnexB(&it, data, size);
        bool parsed_any = false;
        while (AvdNalIterNext(&it, &nal)) {
            if (nal.Size == 0u)
                continue;
            uint8_t ntype = nal.Data[0] & 0x1fu;
            if (ntype == AVD_H264_NAL_SPS) {
                if (!AvdH264ParseSps(ctx, nal.Data, nal.Size, NULL))
                    return false;
                parsed_any = true;
            } else if (ntype == AVD_H264_NAL_PPS) {
                if (!AvdH264ParsePps(ctx, nal.Data, nal.Size, NULL))
                    return false;
                parsed_any = true;
            }
        }
        ctx->NalLengthSize = 0u;
        return parsed_any;
    }

    uint8_t len_size = 0u;
    if (AvdParseAvccExtradata(data, size, &len_size, AvdH264ExtradataNalCb, ctx)) {
        ctx->NalLengthSize = len_size;
        return true;
    }

    /* Windows MF MPEG2VIDEOINFO AVC1 sequence header: 2-byte BE length-prefixed NALs. */
    if (AvdParseLen2Extradata(data, size, AvdH264ExtradataNalCb, ctx))
        return true;
    return false;
}

bool AvdH264ParseSps(AVD_H264_CTX *ctx, const uint8_t *nal, size_t size, uint8_t *out_sps_id)
{
    if (!ctx || !nal || size < 4u)
        return false;
    if ((nal[0] & 0x80u) != 0u || (nal[0] & 0x1fu) != AVD_H264_NAL_SPS)
        return false;

    AVD_BIT_READER br;
    AvdBrInit(&br, nal + 1u, size - 1u);

    AVD_H264_SPS sps;
    memset(&sps, 0, sizeof(sps));
    sps.ChromaFormatIdc = 1u; /* default 4:2:0 */

    /* Initialize default scaling lists (H.264 7.3.2.1.1.1). */
    for (uint32_t i = 0; i < 6u; ++i)
        memcpy(sps.SeqScalingList4x4[i], (i < 3u) ? kH264Default4x4Intra : kH264Default4x4Inter, 16u);
    for (uint32_t i = 0; i < 6u; ++i)
        memcpy(sps.SeqScalingList8x8[i], ((i & 1u) == 0u) ? kH264Default8x8Intra : kH264Default8x8Inter, 64u);

    sps.ProfileIdc = (uint8_t)AvdBrReadBits(&br, 8u);
    sps.ConstraintFlags = (uint8_t)AvdBrReadBits(&br, 8u);
    sps.LevelIdc = (uint8_t)AvdBrReadBits(&br, 8u);
    uint32_t sps_id = AvdBrReadUe(&br);
    if (br.Error || sps_id >= AVD_H264_MAX_SPS)
        return false;
    sps.SpsId = (uint8_t)sps_id;

    if (AvdH264IsHighProfile(sps.ProfileIdc)) {
        uint32_t cf = AvdBrReadUe(&br);
        if (br.Error || cf > 3u)
            return false;
        sps.ChromaFormatIdc = (uint8_t)cf;
        if (cf == 3u)
            sps.SeparateColourPlaneFlag = AvdBrReadBit(&br) != 0u;

        uint32_t bd_l = AvdBrReadUe(&br);
        uint32_t bd_c = AvdBrReadUe(&br);
        if (br.Error || bd_l > 6u || bd_c > 6u)
            return false;
        sps.BitDepthLumaMinus8 = (uint8_t)bd_l;
        sps.BitDepthChromaMinus8 = (uint8_t)bd_c;
        (void)AvdBrReadBit(&br); /* qpprime_y_zero_transform_bypass_flag */

        sps.SeqScalingMatrixPresentFlag = AvdBrReadBit(&br) != 0u;
        if (sps.SeqScalingMatrixPresentFlag) {
            uint32_t count = (sps.ChromaFormatIdc != 3u) ? 8u : 12u;
            for (uint32_t i = 0; i < count; ++i) {
                bool present = AvdBrReadBit(&br) != 0u;
                if (br.Error)
                    return false;
                if (i < 6u) {
                    const uint8_t *def = (i < 3u) ? kH264Default4x4Intra : kH264Default4x4Inter;
                    if (present) {
                        bool used_def = false;
                        if (!AvdH264ParseScalingList(&br, sps.SeqScalingList4x4[i], 16u, def, &used_def))
                            return false;
                        if (!used_def)
                            sps.SeqScalingExplicitMask |= (uint16_t)(1u << i);
                    } else {
                        if (i == 0u || i == 3u)
                            memcpy(sps.SeqScalingList4x4[i], def, 16u);
                        else
                            memcpy(sps.SeqScalingList4x4[i], sps.SeqScalingList4x4[i - 1u], 16u);
                    }
                } else {
                    uint32_t idx8 = i - 6u;
                    const uint8_t *def = ((idx8 & 1u) == 0u) ? kH264Default8x8Intra : kH264Default8x8Inter;
                    if (present) {
                        bool used_def = false;
                        if (!AvdH264ParseScalingList(&br, sps.SeqScalingList8x8[idx8], 64u, def, &used_def))
                            return false;
                        if (!used_def)
                            sps.SeqScalingExplicitMask |= (uint16_t)(1u << i);
                    } else {
                        if (idx8 < 2u)
                            memcpy(sps.SeqScalingList8x8[idx8], def, 64u);
                        else
                            memcpy(sps.SeqScalingList8x8[idx8], sps.SeqScalingList8x8[idx8 - 2u], 64u);
                    }
                }
            }
        }
    }

    uint32_t log2_fn = AvdBrReadUe(&br);
    uint32_t poc_type = AvdBrReadUe(&br);
    if (br.Error || log2_fn > 12u || poc_type > 2u)
        return false;
    sps.Log2MaxFrameNumMinus4 = (uint8_t)log2_fn;
    sps.PicOrderCntType = (uint8_t)poc_type;

    if (poc_type == 0u) {
        uint32_t log2_poc = AvdBrReadUe(&br);
        if (br.Error || log2_poc > 12u)
            return false;
        sps.Log2MaxPicOrderCntLsbMinus4 = (uint8_t)log2_poc;
    } else if (poc_type == 1u) {
        sps.DeltaPicOrderAlwaysZeroFlag = AvdBrReadBit(&br) != 0u;
        sps.OffsetForNonRefPic = AvdBrReadSe(&br);
        sps.OffsetForTopToBottomField = AvdBrReadSe(&br);
        uint32_t ncycle = AvdBrReadUe(&br);
        if (br.Error || ncycle > 255u)
            return false;
        sps.NumRefFramesInPocCycle = (uint8_t)ncycle;
        for (uint32_t i = 0; i < ncycle; ++i) {
            sps.OffsetForRefFrame[i] = AvdBrReadSe(&br);
            if (br.Error)
                return false;
        }
    }

    uint32_t max_refs = AvdBrReadUe(&br);
    if (br.Error || max_refs > AVD_H264_MAX_REFS)
        return false;
    sps.MaxNumRefFrames = (uint8_t)max_refs;
    sps.GapsInFrameNumAllowedFlag = AvdBrReadBit(&br) != 0u;

    uint32_t w_mbs_m1 = AvdBrReadUe(&br);
    uint32_t h_map_m1 = AvdBrReadUe(&br);
    if (br.Error || w_mbs_m1 >= (AVD_MAX_CODED_WIDTH / 16u) ||
        h_map_m1 >= (AVD_MAX_CODED_HEIGHT / 16u))
        return false;
    sps.PicWidthInMbs = w_mbs_m1 + 1u;
    sps.PicHeightInMapUnits = h_map_m1 + 1u;

    sps.FrameMbsOnlyFlag = AvdBrReadBit(&br) != 0u;
    if (!sps.FrameMbsOnlyFlag)
        sps.MbAdaptiveFrameFieldFlag = AvdBrReadBit(&br) != 0u;

    sps.Direct8x8InferenceFlag = AvdBrReadBit(&br) != 0u;
    sps.FrameCroppingFlag = AvdBrReadBit(&br) != 0u;
    if (sps.FrameCroppingFlag) {
        sps.CropLeft = AvdBrReadUe(&br);
        sps.CropRight = AvdBrReadUe(&br);
        sps.CropTop = AvdBrReadUe(&br);
        sps.CropBottom = AvdBrReadUe(&br);
        if (br.Error)
            return false;
    }

    if (AvdBrReadBit(&br)) { /* vui_parameters_present_flag */
        AvdH264ParseVui(&br, &sps);
        if (br.Error)
            return false;
    }

    if (br.Error)
        return false;

    /* Validate hardware-supported geometry: progressive 4:2:0 8-bit, [16..4096]. */
    if (!sps.FrameMbsOnlyFlag)
        return false;
    if (sps.ChromaFormatIdc != 1u || sps.SeparateColourPlaneFlag)
        return false;
    if (sps.BitDepthLumaMinus8 != sps.BitDepthChromaMinus8 || sps.BitDepthLumaMinus8 != 0u)
        return false;

    sps.CodedWidth = sps.PicWidthInMbs * 16u;
    sps.CodedHeight = sps.PicHeightInMapUnits * 16u;
    if (sps.CodedWidth < AVD_MIN_CODED_DIM || sps.CodedWidth > AVD_MAX_CODED_WIDTH ||
        sps.CodedHeight < AVD_MIN_CODED_DIM || sps.CodedHeight > AVD_MAX_CODED_HEIGHT)
        return false;

    /* 4:2:0 progressive crop unit is (2, 2). Guard against overflow/invalid crop. */
    if (sps.CropLeft > (sps.CodedWidth / 2u) || sps.CropRight > (sps.CodedWidth / 2u) ||
        sps.CropTop > (sps.CodedHeight / 2u) || sps.CropBottom > (sps.CodedHeight / 2u))
        return false;
    uint32_t cx = (sps.CropLeft + sps.CropRight) * 2u;
    uint32_t cy = (sps.CropTop + sps.CropBottom) * 2u;
    if (cx >= sps.CodedWidth || cy >= sps.CodedHeight)
        return false;
    sps.DisplayWidth = sps.CodedWidth - cx;
    sps.DisplayHeight = sps.CodedHeight - cy;

    sps.Valid = true;
    ctx->Sps[sps.SpsId] = sps;
    ctx->ActiveSpsId = (int32_t)sps.SpsId;
    if (out_sps_id)
        *out_sps_id = sps.SpsId;
    return true;
}

bool AvdH264ParsePps(AVD_H264_CTX *ctx, const uint8_t *nal, size_t size, uint8_t *out_pps_id)
{
    if (!ctx || !nal || size < 2u)
        return false;
    if ((nal[0] & 0x80u) != 0u || (nal[0] & 0x1fu) != AVD_H264_NAL_PPS)
        return false;

    AVD_BIT_READER br;
    AvdBrInit(&br, nal + 1u, size - 1u);

    AVD_H264_PPS pps;
    memset(&pps, 0, sizeof(pps));

    uint32_t pps_id = AvdBrReadUe(&br);
    uint32_t sps_id = AvdBrReadUe(&br);
    if (br.Error || pps_id >= AVD_H264_MAX_PPS || sps_id >= AVD_H264_MAX_SPS)
        return false;
    pps.PpsId = (uint8_t)pps_id;
    pps.SpsId = (uint8_t)sps_id;

    pps.EntropyCodingModeFlag = AvdBrReadBit(&br) != 0u;
    pps.BottomFieldPicOrderInFramePresentFlag = AvdBrReadBit(&br) != 0u;

    uint32_t num_sg_m1 = AvdBrReadUe(&br);
    if (br.Error || num_sg_m1 != 0u) /* FMO slice groups unsupported on AVD */
        return false;

    uint32_t l0_def = AvdBrReadUe(&br);
    uint32_t l1_def = AvdBrReadUe(&br);
    if (br.Error || l0_def >= 32u || l1_def >= 32u)
        return false;
    pps.NumRefIdxL0DefaultActiveMinus1 = (uint8_t)l0_def;
    pps.NumRefIdxL1DefaultActiveMinus1 = (uint8_t)l1_def;

    pps.WeightedPredFlag = AvdBrReadBit(&br) != 0u;
    pps.WeightedBipredIdc = (uint8_t)AvdBrReadBits(&br, 2u);
    if (pps.WeightedBipredIdc > 2u)
        return false;

    int32_t init_qp = AvdBrReadSe(&br);
    int32_t init_qs = AvdBrReadSe(&br);
    int32_t c_qp = AvdBrReadSe(&br);
    if (br.Error || init_qp < -26 || init_qp > 25 || init_qs < -26 || init_qs > 25 ||
        c_qp < -12 || c_qp > 12)
        return false;
    pps.PicInitQpMinus26 = (int8_t)init_qp;
    pps.PicInitQsMinus26 = (int8_t)init_qs;
    pps.ChromaQpIndexOffset = (int8_t)c_qp;
    pps.SecondChromaQpIndexOffset = (int8_t)c_qp;

    pps.DeblockingFilterControlPresentFlag = AvdBrReadBit(&br) != 0u;
    pps.ConstrainedIntraPredFlag = AvdBrReadBit(&br) != 0u;
    pps.RedundantPicCntPresentFlag = AvdBrReadBit(&br) != 0u;
    if (br.Error)
        return false;

    const AVD_H264_SPS *sps = ctx->Sps[sps_id].Valid ? &ctx->Sps[sps_id] : NULL;
    for (uint32_t i = 0; i < 6u; ++i) {
        const uint8_t *src = sps ? sps->SeqScalingList4x4[i]
                                 : ((i < 3u) ? kH264Default4x4Intra : kH264Default4x4Inter);
        memcpy(pps.PicScalingList4x4[i], src, 16u);
    }
    for (uint32_t i = 0; i < 6u; ++i) {
        const uint8_t *src = sps ? sps->SeqScalingList8x8[i]
                                 : (((i & 1u) == 0u) ? kH264Default8x8Intra : kH264Default8x8Inter);
        memcpy(pps.PicScalingList8x8[i], src, 64u);
    }

    if (AvdBrMoreRbspData(&br)) {
        pps.Transform8x8ModeFlag = AvdBrReadBit(&br) != 0u;
        pps.PicScalingMatrixPresentFlag = AvdBrReadBit(&br) != 0u;
        if (pps.PicScalingMatrixPresentFlag) {
            uint32_t extra = pps.Transform8x8ModeFlag ? 2u : 0u;
            uint32_t count = 6u + extra;
            for (uint32_t i = 0; i < count; ++i) {
                bool present = AvdBrReadBit(&br) != 0u;
                if (br.Error)
                    return false;
                if (i < 6u) {
                    const uint8_t *def = (i < 3u) ? kH264Default4x4Intra : kH264Default4x4Inter;
                    if (present) {
                        if (!AvdH264ParseScalingList(&br, pps.PicScalingList4x4[i], 16u, def, NULL))
                            return false;
                        pps.PicScalingPresentMask |= (uint16_t)(1u << i);
                    } else if (sps && sps->SeqScalingMatrixPresentFlag) {
                        /* Fall-back Rule B */
                        if (i == 0u || i == 3u)
                            memcpy(pps.PicScalingList4x4[i], sps->SeqScalingList4x4[i], 16u);
                        else
                            memcpy(pps.PicScalingList4x4[i], pps.PicScalingList4x4[i - 1u], 16u);
                    } else {
                        /* Fall-back Rule A */
                        if (i == 0u || i == 3u)
                            memcpy(pps.PicScalingList4x4[i], def, 16u);
                        else
                            memcpy(pps.PicScalingList4x4[i], pps.PicScalingList4x4[i - 1u], 16u);
                    }
                } else {
                    uint32_t idx8 = i - 6u;
                    const uint8_t *def = ((idx8 & 1u) == 0u) ? kH264Default8x8Intra : kH264Default8x8Inter;
                    if (present) {
                        if (!AvdH264ParseScalingList(&br, pps.PicScalingList8x8[idx8], 64u, def, NULL))
                            return false;
                        pps.PicScalingPresentMask |= (uint16_t)(1u << i);
                    } else if (sps && sps->SeqScalingMatrixPresentFlag) {
                        memcpy(pps.PicScalingList8x8[idx8], sps->SeqScalingList8x8[idx8], 64u);
                    } else {
                        memcpy(pps.PicScalingList8x8[idx8], def, 64u);
                    }
                }
            }
        }
        int32_t c2_qp = AvdBrReadSe(&br);
        if (br.Error || c2_qp < -12 || c2_qp > 12)
            return false;
        pps.SecondChromaQpIndexOffset = (int8_t)c2_qp;
    }

    if (br.Error)
        return false;

    pps.Valid = true;
    ctx->Pps[pps.PpsId] = pps;
    ctx->ActivePpsId = (int32_t)pps.PpsId;
    if (out_pps_id)
        *out_pps_id = pps.PpsId;
    return true;
}

static bool AvdH264ParseRefModList(AVD_BIT_READER *br, AVD_H264_MOD_OP *ops, uint8_t *out_count)
{
    *out_count = 0u;
    if (!AvdBrReadBit(br)) /* ref_pic_list_modification_flag_lX */
        return !br->Error;

    for (;;) {
        uint32_t idc = AvdBrReadUe(br);
        if (br->Error || idc > 3u)
            return false;
        if (idc == 3u)
            break;
        uint32_t val = AvdBrReadUe(br);
        if (br->Error)
            return false;
        if (*out_count >= AVD_H264_MAX_MOD_OPS)
            return false;
        ops[*out_count].Idc = (uint8_t)idc;
        ops[*out_count].Val = val;
        (*out_count)++;
    }
    return !br->Error;
}

static bool AvdH264ParsePredWeightTable(AVD_BIT_READER *br, const AVD_H264_SPS *sps,
                                        AVD_H264_SLICE_HDR *sl)
{
    uint32_t luma_denom = AvdBrReadUe(br);
    if (br->Error || luma_denom > 7u)
        return false;
    sl->LumaLog2WeightDenom = (uint8_t)luma_denom;

    uint32_t chroma_denom = 0u;
    if (sps->ChromaFormatIdc != 0u) {
        chroma_denom = AvdBrReadUe(br);
        if (br->Error || chroma_denom > 7u)
            return false;
    }
    sl->ChromaLog2WeightDenom = (uint8_t)chroma_denom;
    sl->HasExplicitWeights = true;

    int16_t def_luma = (int16_t)(1 << luma_denom);
    int16_t def_chroma = (int16_t)(1 << chroma_denom);

    uint32_t num_lists = (sl->SliceType == AVD_H264_SLICE_B) ? 2u : 1u;
    for (uint32_t lx = 0; lx < num_lists; ++lx) {
        uint32_t nrefs = ((lx == 0u) ? sl->NumRefIdxL0ActiveMinus1 : sl->NumRefIdxL1ActiveMinus1) + 1u;
        for (uint32_t i = 0; i < nrefs; ++i) {
            uint32_t lf = AvdBrReadBit(br);
            sl->LumaWeightFlag[lx][i] = (uint8_t)lf;
            if (lf) {
                int32_t w = AvdBrReadSe(br);
                int32_t o = AvdBrReadSe(br);
                if (br->Error || w < -128 || w > 127 || o < -128 || o > 127)
                    return false;
                sl->LumaWeight[lx][i] = (int16_t)w;
                sl->LumaOffset[lx][i] = (int16_t)o;
            } else {
                sl->LumaWeight[lx][i] = def_luma;
                sl->LumaOffset[lx][i] = 0;
            }

            if (sps->ChromaFormatIdc != 0u) {
                uint32_t cf = AvdBrReadBit(br);
                sl->ChromaWeightFlag[lx][i] = (uint8_t)cf;
                if (cf) {
                    for (uint32_t j = 0; j < 2u; ++j) {
                        int32_t w = AvdBrReadSe(br);
                        int32_t o = AvdBrReadSe(br);
                        if (br->Error || w < -128 || w > 127 || o < -128 || o > 127)
                            return false;
                        sl->ChromaWeight[lx][i][j] = (int16_t)w;
                        sl->ChromaOffset[lx][i][j] = (int16_t)o;
                    }
                } else {
                    sl->ChromaWeight[lx][i][0] = def_chroma;
                    sl->ChromaWeight[lx][i][1] = def_chroma;
                    sl->ChromaOffset[lx][i][0] = 0;
                    sl->ChromaOffset[lx][i][1] = 0;
                }
            }
        }
    }
    return !br->Error;
}

bool AvdH264ParseSliceHeader(const AVD_H264_CTX *ctx, const uint8_t *nal, size_t size,
                             AVD_H264_SLICE_HDR *out)
{
    if (!ctx || !nal || !out || size < 2u)
        return false;
    memset(out, 0, sizeof(*out));

    if ((nal[0] & 0x80u) != 0u)
        return false;
    uint8_t nal_ref_idc = (nal[0] >> 5) & 0x03u;
    uint8_t nal_type = nal[0] & 0x1fu;
    if (nal_type != AVD_H264_NAL_SLICE && nal_type != AVD_H264_NAL_SLICE_IDR)
        return false;
    if (nal_type == AVD_H264_NAL_SLICE_IDR && nal_ref_idc == 0u)
        return false; /* H.264 7.4.1: IDR must have nal_ref_idc != 0 */

    out->NalRefIdc = nal_ref_idc;
    out->NalUnitType = nal_type;
    out->IsIdr = (nal_type == AVD_H264_NAL_SLICE_IDR);

    AVD_BIT_READER br;
    AvdBrInit(&br, nal + 1u, size - 1u);

    uint32_t first_mb = AvdBrReadUe(&br);
    uint32_t raw_stype = AvdBrReadUe(&br);
    uint32_t pps_id = AvdBrReadUe(&br);
    if (br.Error || raw_stype > 9u || pps_id >= AVD_H264_MAX_PPS)
        return false;

    uint8_t stype = (uint8_t)(raw_stype % 5u);
    if (stype != AVD_H264_SLICE_I && stype != AVD_H264_SLICE_P && stype != AVD_H264_SLICE_B)
        return false; /* SI/SP unsupported */
    if (out->IsIdr && stype != AVD_H264_SLICE_I)
        return false; /* IDR picture cannot contain P/B slice */

    const AVD_H264_PPS *pps = &ctx->Pps[pps_id];
    if (!pps->Valid || pps->SpsId >= AVD_H264_MAX_SPS)
        return false;
    const AVD_H264_SPS *sps = &ctx->Sps[pps->SpsId];
    if (!sps->Valid)
        return false;

    uint32_t total_mbs = sps->PicWidthInMbs * sps->PicHeightInMapUnits;
    if (first_mb >= total_mbs)
        return false;

    out->FirstMbInSlice = first_mb;
    out->SliceType = stype;
    out->PpsId = (uint8_t)pps_id;

    uint32_t fn_bits = (uint32_t)sps->Log2MaxFrameNumMinus4 + 4u;
    out->FrameNum = AvdBrReadBits(&br, fn_bits);
    if (br.Error)
        return false;

    if (!sps->FrameMbsOnlyFlag)
        return false; /* progressive only */

    if (out->IsIdr) {
        out->IdrPicId = AvdBrReadUe(&br);
        if (br.Error)
            return false;
    }

    if (sps->PicOrderCntType == 0u) {
        uint32_t poc_bits = (uint32_t)sps->Log2MaxPicOrderCntLsbMinus4 + 4u;
        out->PicOrderCntLsb = AvdBrReadBits(&br, poc_bits);
        if (pps->BottomFieldPicOrderInFramePresentFlag)
            out->DeltaPicOrderCntBottom = AvdBrReadSe(&br);
    } else if (sps->PicOrderCntType == 1u && !sps->DeltaPicOrderAlwaysZeroFlag) {
        out->DeltaPicOrderCnt[0] = AvdBrReadSe(&br);
        if (pps->BottomFieldPicOrderInFramePresentFlag)
            out->DeltaPicOrderCnt[1] = AvdBrReadSe(&br);
    }
    if (br.Error)
        return false;

    if (pps->RedundantPicCntPresentFlag) {
        (void)AvdBrReadUe(&br);
        if (br.Error)
            return false;
    }

    if (stype == AVD_H264_SLICE_B)
        out->DirectSpatialMbPredFlag = AvdBrReadBit(&br) != 0u;

    out->NumRefIdxL0ActiveMinus1 = pps->NumRefIdxL0DefaultActiveMinus1;
    out->NumRefIdxL1ActiveMinus1 = pps->NumRefIdxL1DefaultActiveMinus1;
    if (stype == AVD_H264_SLICE_P || stype == AVD_H264_SLICE_B) {
        if (AvdBrReadBit(&br)) { /* num_ref_idx_active_override_flag */
            uint32_t l0 = AvdBrReadUe(&br);
            if (br.Error || l0 >= AVD_H264_MAX_REFS)
                return false;
            out->NumRefIdxL0ActiveMinus1 = (uint8_t)l0;
            if (stype == AVD_H264_SLICE_B) {
                uint32_t l1 = AvdBrReadUe(&br);
                if (br.Error || l1 >= AVD_H264_MAX_REFS)
                    return false;
                out->NumRefIdxL1ActiveMinus1 = (uint8_t)l1;
            }
        }
        /* Reject progressive active ref counts > 16 even from PPS defaults (AVD-MFT-F6). */
        if (out->NumRefIdxL0ActiveMinus1 >= AVD_H264_MAX_REFS)
            return false;
        if (stype == AVD_H264_SLICE_B && out->NumRefIdxL1ActiveMinus1 >= AVD_H264_MAX_REFS)
            return false;
    }

    if (stype == AVD_H264_SLICE_P || stype == AVD_H264_SLICE_B) {
        if (!AvdH264ParseRefModList(&br, out->ModL0, &out->ModCountL0))
            return false;
        if (stype == AVD_H264_SLICE_B) {
            if (!AvdH264ParseRefModList(&br, out->ModL1, &out->ModCountL1))
                return false;
        }
    }

    if ((pps->WeightedPredFlag && stype == AVD_H264_SLICE_P) ||
        (pps->WeightedBipredIdc == 1u && stype == AVD_H264_SLICE_B)) {
        if (!AvdH264ParsePredWeightTable(&br, sps, out))
            return false;
    }

    if (nal_ref_idc != 0u) {
        if (out->IsIdr) {
            out->NoOutputOfPriorPicsFlag = AvdBrReadBit(&br) != 0u;
            out->LongTermReferenceFlag = AvdBrReadBit(&br) != 0u;
        } else {
            out->AdaptiveRefPicMarkingModeFlag = AvdBrReadBit(&br) != 0u;
            if (out->AdaptiveRefPicMarkingModeFlag) {
                for (;;) {
                    uint32_t op = AvdBrReadUe(&br);
                    if (br.Error || op > 6u)
                        return false;
                    if (op == 0u)
                        break;
                    if (out->MmcoCount >= AVD_H264_MAX_MMCO_OPS)
                        return false;
                    AVD_H264_MMCO_OP *m = &out->Mmco[out->MmcoCount++];
                    m->Op = (uint8_t)op;
                    if (op == 1u || op == 3u)
                        m->Arg0 = AvdBrReadUe(&br);
                    if (op == 2u)
                        m->Arg0 = AvdBrReadUe(&br);
                    if (op == 3u || op == 6u)
                        m->Arg1 = AvdBrReadUe(&br);
                    if (op == 4u)
                        m->Arg0 = AvdBrReadUe(&br);
                    if (br.Error)
                        return false;
                }
            }
        }
    }

    if (pps->EntropyCodingModeFlag && stype != AVD_H264_SLICE_I) {
        uint32_t cidc = AvdBrReadUe(&br);
        if (br.Error || cidc > 2u)
            return false;
        out->CabacInitIdc = (uint8_t)cidc;
    }

    out->SliceQpDelta = AvdBrReadSe(&br);
    int32_t qp = 26 + (int32_t)pps->PicInitQpMinus26 + out->SliceQpDelta;
    int32_t max_qp = 51 + 6 * (int32_t)sps->BitDepthLumaMinus8;
    if (br.Error || qp < 0 || qp > max_qp)
        return false;

    if (pps->DeblockingFilterControlPresentFlag) {
        uint32_t didc = AvdBrReadUe(&br);
        if (br.Error || didc > 2u)
            return false;
        out->DisableDeblockingFilterIdc = (uint8_t)didc;
        if (didc != 1u) {
            int32_t a = AvdBrReadSe(&br);
            int32_t b = AvdBrReadSe(&br);
            if (br.Error || a < -6 || a > 6 || b < -6 || b > 6)
                return false;
            out->SliceAlphaC0OffsetDiv2 = (int8_t)a;
            out->SliceBetaOffsetDiv2 = (int8_t)b;
        }
    }

    if (pps->EntropyCodingModeFlag) {
        /* H.264 7.3.2.8: CABAC slice data starts after cabac_alignment_one_bit(s). */
        (void)AvdBrByteAlign(&br, true);
    }

    if (br.Error)
        return false;

    size_t raw_off = 0u;
    uint32_t bit_off = 0u;
    AvdBrGetRawPos(&br, &raw_off, &bit_off);
    size_t abs_off = 1u + raw_off; /* +1 for NAL header byte */
    if (abs_off >= size)
        return false;

    out->DataByteOffset = abs_off;
    out->DataBitOffset = bit_off;
    out->DataByteLength = size - abs_off;
    return true;
}

/* ---------------- Buffer Sizing & Layout ---------------- */

bool AvdH264CalcBufferLayout(const AVD_H264_SPS *sps, uint32_t quirks, uint32_t stride_override,
                             AVD_H264_BUF_LAYOUT *out)
{
    if (!sps || !sps->Valid || !out)
        return false;
    memset(out, 0, sizeof(*out));

    uint32_t w = sps->CodedWidth;
    uint32_t h = sps->CodedHeight;
    if (w == 0u || h == 0u || w > AVD_MAX_CODED_WIDTH || h > AVD_MAX_CODED_HEIGHT)
        return false;
    uint32_t bd = 8u + sps->BitDepthLumaMinus8;
    uint32_t bpc = (bd > 8u) ? 2u : 1u;

    uint32_t stride = stride_override ? stride_override : AvdAlignUpU32(w * bpc, 128u);
    if (stride < w * bpc)
        return false;

    out->CodedWidth = w;
    out->CodedHeight = h;
    out->BitDepth = bd;
    out->YStride = stride;
    out->YSize = stride * h;
    out->UvSize = stride * (h / 2u);
    out->CompOffset = AvdAlignUpU32(out->YSize + out->UvSize, 256u);
    AvdCalcComp420(w, h, bd, &out->Comp);

    /* Colocated MV buffer: 128 B/MB on M5+ (APPLE_AVD_QUIRK_H264_MV_128), 64 B/MB on M3/M4.
     * Keep a >= 32 KiB floor matching macOS AVD sps_tile allocations. */
    uint32_t mbs = sps->PicWidthInMbs * sps->PicHeightInMapUnits;
    uint32_t mv_per_mb = ((quirks & APPLE_AVD_QUIRK_H264_MV_128) != 0u) ? 128u : 64u;
    out->MvOffset = AvdAlignUpU32(out->CompOffset + out->Comp.TotalSize, 256u);
    uint32_t mv_raw = AvdAlignUpU32(mbs * mv_per_mb + 4096u, 4096u);
    out->MvSize = (mv_raw < 0x8000u) ? 0x8000u : mv_raw;
    out->FrameBufSize = AvdAlignUpU32(out->MvOffset + out->MvSize, 16384u);

    /* Decoupled layout: ONE shared linear Y/UV buffer + Comp/MV-only DPB ref slots */
    out->LinearBufSize = AvdAlignUpU32(out->YSize + out->UvSize, 16384u);
    out->RefCompOffset = 0u;
    out->RefMvOffset = AvdAlignUpU32(out->Comp.TotalSize, 256u);
    out->RefSlotBufSize = AvdAlignUpU32(out->RefMvOffset + out->MvSize, 16384u);

    /* Per-stream scratch buffer (>= 32 KiB per region, matching macOS AVD pps_tile floor). */
    uint32_t mb_w = sps->PicWidthInMbs;
    uint32_t sz_above = AvdAlignUpU32(mb_w * 256u + 0x1000u, 0x4000u);
    uint32_t sz_pipe  = 0x8000u;
    uint32_t sz_ip    = AvdAlignUpU32(mb_w * 64u * bpc + 0x1000u, 0x4000u);
    uint32_t sz_lf    = AvdAlignUpU32(mb_w * 128u * bpc + 0x2000u, 0x4000u);
    uint32_t sz_lfi   = AvdAlignUpU32(mb_w * 64u + 0x1000u, 0x4000u);
    uint32_t sz_ref   = AvdAlignUpU32(mb_w * 64u + 0x1000u, 0x4000u);
    if (sz_above < 0x8000u) sz_above = 0x8000u;
    if (sz_ip    < 0x8000u) sz_ip    = 0x8000u;
    if (sz_lf    < 0x8000u) sz_lf    = 0x8000u;
    if (sz_lfi   < 0x8000u) sz_lfi   = 0x8000u;
    if (sz_ref   < 0x8000u) sz_ref   = 0x8000u;

    uint32_t off = 0u;
    out->AboveInfoOff = off;    off += sz_above;
    out->PipeStateOff = off;    off += sz_pipe;
    out->IpAboveOff = off;      off += sz_ip;
    out->LfAboveOff = off;      off += sz_lf;
    out->LfAboveInfoOff = off;  off += sz_lfi;
    out->RefAboveInfoOff = off; off += sz_ref;
    out->ScratchBufSize = AvdAlignUpU32(off, 16384u);
    return true;
}

void AvdH264FillScratchIovas(uint64_t scratch_base, const AVD_H264_BUF_LAYOUT *layout,
                             AVD_H264_SCRATCH_IOVAS *out)
{
    out->AboveInfo    = scratch_base + layout->AboveInfoOff;
    out->PipeState    = scratch_base + layout->PipeStateOff;
    out->IpAbove      = scratch_base + layout->IpAboveOff;
    out->LfAbove      = scratch_base + layout->LfAboveOff;
    out->LfAboveInfo  = scratch_base + layout->LfAboveInfoOff;
    out->RefAboveInfo = scratch_base + layout->RefAboveInfoOff;
}

void AvdH264BindSlot(AVD_H264_CTX *ctx, uint32_t slot, uint64_t frame_iova,
                     const AVD_H264_BUF_LAYOUT *layout, void *user_cookie)
{
    if (!ctx || !layout || slot >= AVD_H264_MAX_DPB_SLOTS)
        return;
    AVD_H264_DPB_SLOT *s = &ctx->Dpb[slot];
    s->FrameIova = frame_iova;
    s->YIova = frame_iova;
    s->UvIova = frame_iova + layout->YSize;
    s->CompIova = frame_iova + layout->CompOffset;
    s->MvIova = frame_iova + layout->MvOffset;
    s->UserCookie = user_cookie;
    if (slot + 1u > ctx->DpbSlotCount)
        ctx->DpbSlotCount = slot + 1u;
}

void AvdH264BindRefSlot(AVD_H264_CTX *ctx, uint32_t slot, uint64_t ref_iova,
                        uint64_t linear_y_iova, uint64_t linear_uv_iova,
                        const AVD_H264_BUF_LAYOUT *layout, void *user_cookie)
{
    if (!ctx || !layout || slot >= AVD_H264_MAX_DPB_SLOTS)
        return;
    AVD_H264_DPB_SLOT *s = &ctx->Dpb[slot];
    s->FrameIova = ref_iova;
    s->YIova = linear_y_iova;
    s->UvIova = linear_uv_iova;
    s->CompIova = ref_iova + layout->RefCompOffset;
    s->MvIova = ref_iova + layout->RefMvOffset;
    s->UserCookie = user_cookie;
    if (slot + 1u > ctx->DpbSlotCount)
        ctx->DpbSlotCount = slot + 1u;
}

/* ---------------- DPB & Reference List Management ---------------- */

static int32_t AvdH264ComputePoc(AVD_H264_CTX *ctx, const AVD_H264_SPS *sps,
                                 const AVD_H264_SLICE_HDR *sl)
{
    if (sl->IsIdr) {
        ctx->PrevPicOrderCntMsb = 0;
        ctx->PrevPicOrderCntLsb = 0u;
        ctx->PrevFrameNum = 0u;
        ctx->PrevFrameNumOffset = 0;
        return 0;
    }

    uint32_t max_fn = 1u << (sps->Log2MaxFrameNumMinus4 + 4u);
    if (sps->PicOrderCntType == 0u) {
        int32_t max_lsb = (int32_t)(1u << (sps->Log2MaxPicOrderCntLsbMinus4 + 4u));
        int32_t lsb = (int32_t)sl->PicOrderCntLsb;
        int32_t prev_lsb = (int32_t)ctx->PrevPicOrderCntLsb;
        int32_t msb;
        if ((lsb < prev_lsb) && ((prev_lsb - lsb) >= (max_lsb / 2)))
            msb = ctx->PrevPicOrderCntMsb + max_lsb;
        else if ((lsb > prev_lsb) && ((lsb - prev_lsb) > (max_lsb / 2)))
            msb = ctx->PrevPicOrderCntMsb - max_lsb;
        else
            msb = ctx->PrevPicOrderCntMsb;
        return msb + lsb;
    }

    int64_t fn_off = (sl->FrameNum < ctx->PrevFrameNum)
        ? ((int64_t)ctx->PrevFrameNumOffset + (int64_t)max_fn)
        : (int64_t)ctx->PrevFrameNumOffset;

    if (sps->PicOrderCntType == 1u) {
        int64_t abs_fn = (sps->NumRefFramesInPocCycle != 0u) ? (fn_off + (int64_t)sl->FrameNum) : 0;
        if (sl->NalRefIdc == 0u && abs_fn > 0)
            abs_fn--;
        uint64_t expected_poc_u = 0u;
        if (abs_fn > 0 && sps->NumRefFramesInPocCycle != 0u) {
            int64_t cycle_sum = 0;
            for (uint32_t i = 0; i < sps->NumRefFramesInPocCycle; ++i)
                cycle_sum += (int64_t)sps->OffsetForRefFrame[i];
            int64_t cycles = (abs_fn - 1) / (int64_t)sps->NumRefFramesInPocCycle;
            int64_t rem = (abs_fn - 1) % (int64_t)sps->NumRefFramesInPocCycle;
            expected_poc_u = (uint64_t)cycles * (uint64_t)cycle_sum;
            for (int64_t i = 0; i <= rem; ++i)
                expected_poc_u += (uint64_t)(int64_t)sps->OffsetForRefFrame[i];
        }
        if (sl->NalRefIdc == 0u)
            expected_poc_u += (uint64_t)(int64_t)sps->OffsetForNonRefPic;
        expected_poc_u += (uint64_t)(int64_t)sl->DeltaPicOrderCnt[0];
        return (int32_t)(uint32_t)expected_poc_u;
    }

    /* PicOrderCntType == 2 */
    int64_t temp = fn_off + (int64_t)sl->FrameNum;
    int64_t poc2 = (sl->NalRefIdc == 0u) ? (2 * temp - 1) : (2 * temp);
    return (int32_t)(uint32_t)poc2;
}

static int32_t AvdH264AllocFreeSlot(AVD_H264_CTX *ctx, bool is_idr)
{
    uint32_t limit = (ctx->DpbSlotCount > 0u) ? ctx->DpbSlotCount : AVD_H264_MAX_DPB_SLOTS;
    if (limit > AVD_H264_MAX_DPB_SLOTS)
        limit = AVD_H264_MAX_DPB_SLOTS;

    if (is_idr) {
        /* IDR invalidates all previous references; keep OutputNeeded slots until popped. */
        for (uint32_t i = 0; i < limit; ++i) {
            ctx->Dpb[i].IsShortTerm = false;
            ctx->Dpb[i].IsLongTerm = false;
            if (!ctx->Dpb[i].OutputNeeded)
                ctx->Dpb[i].Allocated = false;
        }
        ctx->MaxLongTermFrameIdx = -1;
    }

    for (uint32_t i = 0; i < limit; ++i) {
        if (!ctx->Dpb[i].Allocated && !ctx->Dpb[i].IsShortTerm &&
            !ctx->Dpb[i].IsLongTerm && !ctx->Dpb[i].OutputNeeded) {
            return (int32_t)i;
        }
    }

    /* Evict oldest non-output-pending short-term ref if DPB is full. */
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

static void AvdH264ApplyRefMod(const AVD_H264_CTX *ctx, const AVD_H264_SPS *sps,
                               int32_t curr_pic_num, const AVD_H264_MOD_OP *ops, uint8_t op_cnt,
                               int32_t *list, uint32_t *list_len, uint32_t active_len)
{
    int32_t max_pic_num = (int32_t)(1u << (sps->Log2MaxFrameNumMinus4 + 4u));
    int32_t pred = curr_pic_num;
    uint32_t ref_idx = 0u;
    uint32_t cur_len = *list_len;

    for (uint8_t k = 0; k < op_cnt && ref_idx < active_len; ++k) {
        int32_t target_slot = -1;
        if (ops[k].Idc == 0u || ops[k].Idc == 1u) {
            if (ops[k].Val >= (uint32_t)max_pic_num)
                continue;
            int32_t diff = (int32_t)(ops[k].Val + 1u);
            if (ops[k].Idc == 0u) {
                pred -= diff;
                if (pred < 0) pred += max_pic_num;
            } else {
                pred += diff;
                if (pred >= max_pic_num) pred -= max_pic_num;
            }
            int32_t pic_num = (pred > curr_pic_num) ? (pred - max_pic_num) : pred;
            for (uint32_t s = 0; s < AVD_H264_MAX_DPB_SLOTS; ++s) {
                if (ctx->Dpb[s].IsShortTerm && ctx->Dpb[s].PicNum == pic_num) {
                    target_slot = (int32_t)s;
                    break;
                }
            }
        } else if (ops[k].Idc == 2u) {
            uint32_t lt_num = ops[k].Val;
            for (uint32_t s = 0; s < AVD_H264_MAX_DPB_SLOTS; ++s) {
                if (ctx->Dpb[s].IsLongTerm && ctx->Dpb[s].LongTermFrameIdx == lt_num) {
                    target_slot = (int32_t)s;
                    break;
                }
            }
        }
        if (target_slot < 0)
            continue;

        /* Insert target_slot at ref_idx and remove duplicate later entry (H.264 8.2.4.3). */
        uint32_t shift_top = (cur_len < active_len) ? cur_len : active_len;
        if (shift_top >= AVD_H264_MAX_REFS)
            shift_top = AVD_H264_MAX_REFS - 1u;
        for (uint32_t c = shift_top; c > ref_idx; --c)
            list[c] = list[c - 1u];
        list[ref_idx] = target_slot;
        if (cur_len <= shift_top)
            cur_len = shift_top + 1u;

        uint32_t w = ref_idx + 1u;
        for (uint32_t c = ref_idx + 1u; c < cur_len; ++c) {
            if (list[c] != target_slot)
                list[w++] = list[c];
        }
        cur_len = w;
        if (cur_len > active_len)
            cur_len = active_len;
        ref_idx++;
    }
    *list_len = cur_len;
}

static int32_t AvdH264FindHwRefIdx(const AVD_H264_FRAME_PREP *prep, int32_t dpb_slot)
{
    for (uint32_t i = 0; i < prep->RefCount; ++i) {
        if (prep->RefSlots[i] == dpb_slot)
            return (int32_t)i;
    }
    return -1;
}

bool AvdH264BeginFrame(AVD_H264_CTX *ctx, const AVD_H264_SLICE_INPUT *slices, uint32_t num_slices,
                       int64_t pts, int64_t duration, AVD_H264_FRAME_PREP *prep)
{
    if (!ctx || !slices || num_slices == 0u || num_slices > AVD_H264_MAX_SLICES || !prep)
        return false;
    memset(prep, 0, sizeof(*prep));
    prep->CurrSlot = -1;

    const AVD_H264_SLICE_HDR *s0 = &slices[0].Hdr;
    if (s0->PpsId >= AVD_H264_MAX_PPS || !ctx->Pps[s0->PpsId].Valid)
        return false;
    const AVD_H264_PPS *pps = &ctx->Pps[s0->PpsId];
    if (pps->SpsId >= AVD_H264_MAX_SPS || !ctx->Sps[pps->SpsId].Valid)
        return false;
    const AVD_H264_SPS *sps = &ctx->Sps[pps->SpsId];

    bool all_intra = true;
    for (uint32_t i = 0; i < num_slices; ++i) {
        if (slices[i].Hdr.PpsId != s0->PpsId)
            return false;
        if (s0->IsIdr && slices[i].Hdr.SliceType != AVD_H264_SLICE_I)
            return false; /* AVD-MFT-F6: inter slice under IDR header */
        if (slices[i].Hdr.SliceType != AVD_H264_SLICE_I)
            all_intra = false;
    }

    int32_t curr_poc = AvdH264ComputePoc(ctx, sps, s0);
    int32_t curr_slot = AvdH264AllocFreeSlot(ctx, s0->IsIdr);
    if (curr_slot < 0)
        return false;

    /* Update FrameNumWrap & PicNum for all active short-term references (H.264 8.2.4.1). */
    int32_t max_fn = (int32_t)(1u << (sps->Log2MaxFrameNumMinus4 + 4u));
    int32_t curr_fn = (int32_t)s0->FrameNum;
    uint32_t limit = (ctx->DpbSlotCount > 0u) ? ctx->DpbSlotCount : AVD_H264_MAX_DPB_SLOTS;

    prep->CurrSlot = curr_slot;
    prep->CurrPoc = curr_poc;
    prep->IsIdr = s0->IsIdr;
    prep->IsAllIntra = all_intra;

    if (!s0->IsIdr) {
        for (uint32_t i = 0; i < limit; ++i) {
            if ((int32_t)i == curr_slot)
                continue;
            AVD_H264_DPB_SLOT *r = &ctx->Dpb[i];
            if (r->IsShortTerm) {
                r->FrameNumWrap = ((int32_t)r->FrameNum > curr_fn)
                    ? ((int32_t)r->FrameNum - max_fn)
                    : (int32_t)r->FrameNum;
                r->PicNum = r->FrameNumWrap;
                if (prep->RefCount < AVD_H264_MAX_REFS)
                    prep->RefSlots[prep->RefCount++] = (int32_t)i;
            } else if (r->IsLongTerm) {
                r->PicNum = (int32_t)r->LongTermFrameIdx;
                if (prep->RefCount < AVD_H264_MAX_REFS)
                    prep->RefSlots[prep->RefCount++] = (int32_t)i;
            }
        }
    }

    /* Build L0 / L1 reference lists per slice. */
    for (uint32_t si = 0; si < num_slices; ++si) {
        const AVD_H264_SLICE_HDR *sl = &slices[si].Hdr;
        prep->List1FirstSlot[si] = -1;
        if (sl->SliceType == AVD_H264_SLICE_I)
            continue;
        if (prep->RefCount == 0u)
            return false; /* Inter slice with no available references */

        int32_t l0[AVD_H264_MAX_REFS];
        int32_t l1[AVD_H264_MAX_REFS];
        uint32_t l0_len = 0u, l1_len = 0u;

        if (sl->SliceType == AVD_H264_SLICE_P) {
            /* Short-term descending PicNum, then long-term ascending LongTermFrameIdx. */
            int32_t st[AVD_H264_MAX_REFS], lt[AVD_H264_MAX_REFS];
            uint32_t nst = 0u, nlt = 0u;
            for (uint32_t r = 0; r < prep->RefCount; ++r) {
                int32_t sidx = prep->RefSlots[r];
                if (ctx->Dpb[sidx].IsShortTerm) st[nst++] = sidx;
                else if (ctx->Dpb[sidx].IsLongTerm) lt[nlt++] = sidx;
            }
            for (uint32_t a = 0; a < nst; ++a)
                for (uint32_t b = a + 1u; b < nst; ++b)
                    if (ctx->Dpb[st[b]].PicNum > ctx->Dpb[st[a]].PicNum) {
                        int32_t t = st[a]; st[a] = st[b]; st[b] = t;
                    }
            for (uint32_t a = 0; a < nlt; ++a)
                for (uint32_t b = a + 1u; b < nlt; ++b)
                    if (ctx->Dpb[lt[b]].LongTermFrameIdx < ctx->Dpb[lt[a]].LongTermFrameIdx) {
                        int32_t t = lt[a]; lt[a] = lt[b]; lt[b] = t;
                    }
            for (uint32_t a = 0; a < nst && l0_len < AVD_H264_MAX_REFS; ++a) l0[l0_len++] = st[a];
            for (uint32_t a = 0; a < nlt && l0_len < AVD_H264_MAX_REFS; ++a) l0[l0_len++] = lt[a];

            uint32_t act0 = (uint32_t)sl->NumRefIdxL0ActiveMinus1 + 1u;
            if (sl->ModCountL0 > 0u)
                AvdH264ApplyRefMod(ctx, sps, curr_fn, sl->ModL0, sl->ModCountL0, l0, &l0_len, act0);
            if (l0_len == 0u)
                return false;
            while (l0_len < act0 && l0_len < AVD_H264_MAX_REFS)
                l0[l0_len++] = l0[0];
            l0_len = act0;
        } else {
            /* B-slice (H.264 8.2.4.2.3): L0 = ST(poc < curr) desc + ST(poc >= curr) asc + LT asc
             *                            L1 = ST(poc > curr) asc  + ST(poc <= curr) desc + LT asc */
            int32_t bef[AVD_H264_MAX_REFS], aft[AVD_H264_MAX_REFS], lt[AVD_H264_MAX_REFS];
            uint32_t nbef = 0u, naft = 0u, nlt = 0u;
            for (uint32_t r = 0; r < prep->RefCount; ++r) {
                int32_t sidx = prep->RefSlots[r];
                if (ctx->Dpb[sidx].IsShortTerm) {
                    if (ctx->Dpb[sidx].Poc < curr_poc) bef[nbef++] = sidx;
                    else aft[naft++] = sidx;
                } else if (ctx->Dpb[sidx].IsLongTerm) {
                    lt[nlt++] = sidx;
                }
            }
            for (uint32_t a = 0; a < nbef; ++a)
                for (uint32_t b = a + 1u; b < nbef; ++b)
                    if (ctx->Dpb[bef[b]].Poc > ctx->Dpb[bef[a]].Poc) {
                        int32_t t = bef[a]; bef[a] = bef[b]; bef[b] = t;
                    }
            for (uint32_t a = 0; a < naft; ++a)
                for (uint32_t b = a + 1u; b < naft; ++b)
                    if (ctx->Dpb[aft[b]].Poc < ctx->Dpb[aft[a]].Poc) {
                        int32_t t = aft[a]; aft[a] = aft[b]; aft[b] = t;
                    }
            for (uint32_t a = 0; a < nlt; ++a)
                for (uint32_t b = a + 1u; b < nlt; ++b)
                    if (ctx->Dpb[lt[b]].LongTermFrameIdx < ctx->Dpb[lt[a]].LongTermFrameIdx) {
                        int32_t t = lt[a]; lt[a] = lt[b]; lt[b] = t;
                    }

            for (uint32_t a = 0; a < nbef && l0_len < AVD_H264_MAX_REFS; ++a) l0[l0_len++] = bef[a];
            for (uint32_t a = 0; a < naft && l0_len < AVD_H264_MAX_REFS; ++a) l0[l0_len++] = aft[a];
            for (uint32_t a = 0; a < nlt  && l0_len < AVD_H264_MAX_REFS; ++a) l0[l0_len++] = lt[a];

            for (uint32_t a = 0; a < naft && l1_len < AVD_H264_MAX_REFS; ++a) l1[l1_len++] = aft[a];
            for (uint32_t a = 0; a < nbef && l1_len < AVD_H264_MAX_REFS; ++a) l1[l1_len++] = bef[a];
            for (uint32_t a = 0; a < nlt  && l1_len < AVD_H264_MAX_REFS; ++a) l1[l1_len++] = lt[a];

            /* H.264 8.2.4.2.3: if L1 has >1 entries and equals L0 identically, swap L1[0] and L1[1]. */
            if (l1_len > 1u && l1_len == l0_len && memcmp(l0, l1, l1_len * sizeof(int32_t)) == 0) {
                int32_t t = l1[0]; l1[0] = l1[1]; l1[1] = t;
            }

            uint32_t act0 = (uint32_t)sl->NumRefIdxL0ActiveMinus1 + 1u;
            uint32_t act1 = (uint32_t)sl->NumRefIdxL1ActiveMinus1 + 1u;
            if (sl->ModCountL0 > 0u)
                AvdH264ApplyRefMod(ctx, sps, curr_fn, sl->ModL0, sl->ModCountL0, l0, &l0_len, act0);
            if (sl->ModCountL1 > 0u)
                AvdH264ApplyRefMod(ctx, sps, curr_fn, sl->ModL1, sl->ModCountL1, l1, &l1_len, act1);
            if (l0_len == 0u || l1_len == 0u)
                return false;
            while (l0_len < act0 && l0_len < AVD_H264_MAX_REFS)
                l0[l0_len++] = l0[0];
            while (l1_len < act1 && l1_len < AVD_H264_MAX_REFS)
                l1[l1_len++] = l1[0];
            l0_len = act0;
            l1_len = act1;
        }

        prep->List0Len[si] = l0_len;
        for (uint32_t i = 0; i < l0_len; ++i) {
            int32_t hwi = AvdH264FindHwRefIdx(prep, l0[i]);
            if (hwi < 0)
                return false;
            prep->List0HwIdx[si][i] = (uint8_t)hwi;
        }
        if (sl->SliceType == AVD_H264_SLICE_B) {
            prep->List1Len[si] = l1_len;
            prep->List1FirstSlot[si] = l1[0];
            for (uint32_t i = 0; i < l1_len; ++i) {
                int32_t hwi = AvdH264FindHwRefIdx(prep, l1[i]);
                if (hwi < 0)
                    return false;
                prep->List1HwIdx[si][i] = (uint8_t)hwi;
            }
        }
    }

    /* Populate current DPB slot metadata (marked into reference lists on EndFrame). */
    AVD_H264_DPB_SLOT *cur = &ctx->Dpb[curr_slot];
    cur->Allocated = true;
    cur->IsShortTerm = false;
    cur->IsLongTerm = false;
    cur->OutputNeeded = true;
    cur->IsAllIntra = all_intra;
    cur->FrameNum = s0->FrameNum;
    cur->FrameNumWrap = (int32_t)s0->FrameNum;
    cur->PicNum = (int32_t)s0->FrameNum;
    cur->Poc = curr_poc;
    cur->DecodeOrder = ctx->DecodeCounter++;
    cur->Pts = pts;
    cur->Duration = duration;
    return true;
}

void AvdH264EndFrame(AVD_H264_CTX *ctx, const AVD_H264_SLICE_HDR *sl,
                     const AVD_H264_FRAME_PREP *prep)
{
    if (!ctx || !sl || !prep || prep->CurrSlot < 0 ||
        (uint32_t)prep->CurrSlot >= AVD_H264_MAX_DPB_SLOTS)
        return;

    const AVD_H264_PPS *pps = &ctx->Pps[sl->PpsId];
    const AVD_H264_SPS *sps = &ctx->Sps[pps->SpsId];
    AVD_H264_DPB_SLOT *cur = &ctx->Dpb[prep->CurrSlot];
    uint32_t limit = (ctx->DpbSlotCount > 0u) ? ctx->DpbSlotCount : AVD_H264_MAX_DPB_SLOTS;

    /* Update POC state for next picture. */
    uint32_t max_fn = 1u << (sps->Log2MaxFrameNumMinus4 + 4u);
    if (sl->IsIdr) {
        ctx->PrevPicOrderCntMsb = 0;
        ctx->PrevPicOrderCntLsb = 0u;
        ctx->PrevFrameNum = 0u;
        ctx->PrevFrameNumOffset = 0;
    } else {
        if (sl->FrameNum < ctx->PrevFrameNum)
            ctx->PrevFrameNumOffset += (int32_t)max_fn;
        ctx->PrevFrameNum = sl->FrameNum;
        if (sl->NalRefIdc != 0u && sps->PicOrderCntType == 0u) {
            int32_t max_lsb = (int32_t)(1u << (sps->Log2MaxPicOrderCntLsbMinus4 + 4u));
            int32_t lsb = (int32_t)sl->PicOrderCntLsb;
            int32_t prev_lsb = (int32_t)ctx->PrevPicOrderCntLsb;
            if ((lsb < prev_lsb) && ((prev_lsb - lsb) >= (max_lsb / 2)))
                ctx->PrevPicOrderCntMsb += max_lsb;
            else if ((lsb > prev_lsb) && ((lsb - prev_lsb) > (max_lsb / 2)))
                ctx->PrevPicOrderCntMsb -= max_lsb;
            ctx->PrevPicOrderCntLsb = sl->PicOrderCntLsb;
        }
    }

    if (sl->NalRefIdc == 0u)
        return; /* Non-reference picture: keep OutputNeeded only */

    bool curr_marked_lt = false;
    if (sl->IsIdr) {
        if (sl->LongTermReferenceFlag) {
            cur->IsLongTerm = true;
            cur->LongTermFrameIdx = 0u;
            ctx->MaxLongTermFrameIdx = 0;
            curr_marked_lt = true;
        } else {
            cur->IsShortTerm = true;
            ctx->MaxLongTermFrameIdx = -1;
        }
        return;
    }

    if (sl->AdaptiveRefPicMarkingModeFlag) {
        for (uint8_t k = 0; k < sl->MmcoCount; ++k) {
            const AVD_H264_MMCO_OP *m = &sl->Mmco[k];
            if (m->Op == 1u) {
                /* Mark short-term pic unused for reference. */
                if (m->Arg0 >= max_fn)
                    continue;
                int32_t pic_num = (int32_t)sl->FrameNum - (int32_t)(m->Arg0 + 1u);
                for (uint32_t i = 0; i < limit; ++i) {
                    if (ctx->Dpb[i].IsShortTerm && ctx->Dpb[i].PicNum == pic_num) {
                        ctx->Dpb[i].IsShortTerm = false;
                        if (!ctx->Dpb[i].OutputNeeded)
                            ctx->Dpb[i].Allocated = false;
                    }
                }
            } else if (m->Op == 2u) {
                /* Mark long-term pic unused for reference. */
                for (uint32_t i = 0; i < limit; ++i) {
                    if (ctx->Dpb[i].IsLongTerm && ctx->Dpb[i].LongTermFrameIdx == m->Arg0) {
                        ctx->Dpb[i].IsLongTerm = false;
                        if (!ctx->Dpb[i].OutputNeeded)
                            ctx->Dpb[i].Allocated = false;
                    }
                }
            } else if (m->Op == 3u) {
                /* Assign LongTermFrameIdx to short-term ref. */
                if (m->Arg0 >= max_fn)
                    continue;
                int32_t pic_num = (int32_t)sl->FrameNum - (int32_t)(m->Arg0 + 1u);
                uint32_t lt_idx = m->Arg1;
                for (uint32_t i = 0; i < limit; ++i) {
                    if (ctx->Dpb[i].IsLongTerm && ctx->Dpb[i].LongTermFrameIdx == lt_idx) {
                        ctx->Dpb[i].IsLongTerm = false;
                        if (!ctx->Dpb[i].OutputNeeded)
                            ctx->Dpb[i].Allocated = false;
                    }
                }
                for (uint32_t i = 0; i < limit; ++i) {
                    if (ctx->Dpb[i].IsShortTerm && ctx->Dpb[i].PicNum == pic_num) {
                        ctx->Dpb[i].IsShortTerm = false;
                        ctx->Dpb[i].IsLongTerm = true;
                        ctx->Dpb[i].LongTermFrameIdx = lt_idx;
                    }
                }
            } else if (m->Op == 4u) {
                /* Set max_long_term_frame_idx_plus1. */
                if (m->Arg0 > (uint32_t)INT32_MAX)
                    continue;
                ctx->MaxLongTermFrameIdx = (int32_t)m->Arg0 - 1;
                for (uint32_t i = 0; i < limit; ++i) {
                    if (ctx->Dpb[i].IsLongTerm &&
                        (int32_t)ctx->Dpb[i].LongTermFrameIdx > ctx->MaxLongTermFrameIdx) {
                        ctx->Dpb[i].IsLongTerm = false;
                        if (!ctx->Dpb[i].OutputNeeded)
                            ctx->Dpb[i].Allocated = false;
                    }
                }
            } else if (m->Op == 5u) {
                /* Mark all refs unused and reset POC state. */
                for (uint32_t i = 0; i < limit; ++i) {
                    ctx->Dpb[i].IsShortTerm = false;
                    ctx->Dpb[i].IsLongTerm = false;
                    if (!ctx->Dpb[i].OutputNeeded)
                        ctx->Dpb[i].Allocated = false;
                }
                ctx->MaxLongTermFrameIdx = -1;
                ctx->PrevPicOrderCntMsb = 0;
                ctx->PrevPicOrderCntLsb = 0u;
                ctx->PrevFrameNum = 0u;
                ctx->PrevFrameNumOffset = 0;
            } else if (m->Op == 6u) {
                /* Mark current picture as long-term. */
                uint32_t lt_idx = m->Arg1;
                for (uint32_t i = 0; i < limit; ++i) {
                    if (ctx->Dpb[i].IsLongTerm && ctx->Dpb[i].LongTermFrameIdx == lt_idx) {
                        ctx->Dpb[i].IsLongTerm = false;
                        if (!ctx->Dpb[i].OutputNeeded)
                            ctx->Dpb[i].Allocated = false;
                    }
                }
                cur->IsLongTerm = true;
                cur->LongTermFrameIdx = lt_idx;
                curr_marked_lt = true;
            }
        }
    } else {
        /* Sliding window reference picture marking (H.264 8.2.5.3). */
        uint32_t ref_count = 0u;
        int32_t oldest_st = -1;
        int32_t oldest_fnw = INT32_MAX;
        for (uint32_t i = 0; i < limit; ++i) {
            if (ctx->Dpb[i].IsShortTerm || ctx->Dpb[i].IsLongTerm) {
                ref_count++;
                if (ctx->Dpb[i].IsShortTerm && ctx->Dpb[i].FrameNumWrap < oldest_fnw) {
                    oldest_fnw = ctx->Dpb[i].FrameNumWrap;
                    oldest_st = (int32_t)i;
                }
            }
        }
        uint32_t max_refs = (sps->MaxNumRefFrames > 0u) ? sps->MaxNumRefFrames : 1u;
        if (ref_count >= max_refs && oldest_st >= 0) {
            ctx->Dpb[oldest_st].IsShortTerm = false;
            if (!ctx->Dpb[oldest_st].OutputNeeded)
                ctx->Dpb[oldest_st].Allocated = false;
        }
    }

    if (!curr_marked_lt)
        cur->IsShortTerm = true;
}

int32_t AvdH264PopOutput(AVD_H264_CTX *ctx, bool drain)
{
    if (!ctx)
        return -1;

    uint32_t limit = (ctx->DpbSlotCount > 0u) ? ctx->DpbSlotCount : AVD_H264_MAX_DPB_SLOTS;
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
        if (ctx->LowLatency) {
            reorder = 0u;
        } else if (ctx->ActiveSpsId >= 0 && ctx->Sps[ctx->ActiveSpsId].Valid) {
            const AVD_H264_SPS *sps = &ctx->Sps[ctx->ActiveSpsId];
            if (sps->HasReorderLimit) {
                reorder = sps->MaxNumReorderFrames;
            } else if (sps->PicOrderCntType == 2u ||
                       sps->ProfileIdc == 66u ||
                       (sps->ConstraintFlags & 0x80u) != 0u ||
                       (sps->ProfileIdc == 100u && (sps->ConstraintFlags & 0x04u) != 0u)) {
                /* Baseline / Constrained Baseline / Constrained High / POC type 2: no B-frames */
                reorder = 0u;
            } else {
                reorder = (sps->MaxNumRefFrames > 0u) ? sps->MaxNumRefFrames : 0u;
            }
        }
        if (pending <= reorder)
            return -1;
    }

    ctx->Dpb[best].OutputNeeded = false;
    return best;
}

void AvdH264ReleaseOutputSlot(AVD_H264_CTX *ctx, int32_t slot)
{
    if (!ctx || slot < 0 || (uint32_t)slot >= AVD_H264_MAX_DPB_SLOTS)
        return;
    ctx->Dpb[slot].OutputNeeded = false;
    if (!ctx->Dpb[slot].IsShortTerm && !ctx->Dpb[slot].IsLongTerm)
        ctx->Dpb[slot].Allocated = false;
}

/* ---------------- Hardware Instruction Stream Builder ---------------- */

static void AvdH264EmitScaling4x4(AVD_PROG_BUILDER *pb, const uint8_t mat[16])
{
    for (uint32_t j = 0; j < 4u; ++j) {
        uint32_t y = j * 4u;
        uint32_t w = ((uint32_t)mat[y + 0u] << 24) |
                     ((uint32_t)mat[y + 1u] << 16) |
                     ((uint32_t)mat[y + 2u] << 8)  |
                     ((uint32_t)mat[y + 3u]);
        AvdProgPush(pb, w);
    }
}

static void AvdH264EmitScaling8x8(AVD_PROG_BUILDER *pb, const uint8_t mat[64])
{
    /* AVD expects 8x8 matrices grouped in four 4x4 quadrants: (0,0), (0,4), (4,0), (4,4). */
    for (uint32_t qy = 0; qy < 8u; qy += 4u) {
        for (uint32_t qx = 0; qx < 8u; qx += 4u) {
            for (uint32_t r = 0; r < 4u; ++r) {
                const uint8_t *row = &mat[(qy + r) * 8u + qx];
                uint32_t w = ((uint32_t)row[0] << 24) |
                             ((uint32_t)row[1] << 16) |
                             ((uint32_t)row[2] << 8)  |
                             ((uint32_t)row[3]);
                AvdProgPush(pb, w);
            }
        }
    }
}

static void AvdH264EmitScalingLists(AVD_PROG_BUILDER *pb, const AVD_H264_SPS *sps,
                                    const AVD_H264_PPS *pps)
{
    if (!pps->PicScalingMatrixPresentFlag && !sps->SeqScalingMatrixPresentFlag) {
        AvdProgPush(pb, 0u);
        return;
    }

    uint32_t dims = 0x01000000u;
    if (pps->PicScalingMatrixPresentFlag) {
        dims |= ((64u / 4u) << 5) | (((16u / 4u) << 5) - 1u);
        AvdProgPush(pb, dims);
        for (uint32_t i = 0; i < 6u; ++i)
            AvdH264EmitScaling4x4(pb, pps->PicScalingList4x4[i]);
        if (pps->Transform8x8ModeFlag) {
            AvdH264EmitScaling8x8(pb, pps->PicScalingList8x8[0]);
            AvdH264EmitScaling8x8(pb, pps->PicScalingList8x8[1]);
        } else {
            AvdH264EmitScaling8x8(pb, kH264Default8x8Intra);
            AvdH264EmitScaling8x8(pb, kH264Default8x8Inter);
        }
    } else if (sps->SeqScalingMatrixPresentFlag) {
        if (sps->SeqScalingExplicitMask != 0u)
            dims |= ((64u / 4u) << 5) | (((16u / 4u) << 5) - 1u);
        AvdProgPush(pb, dims);
        if (sps->SeqScalingExplicitMask != 0u) {
            /* dims=0x0100027f declares all 6 4x4 + 2 8x8 = 56 words; AvdH264ParseSps
             * populates all fallback entries so emit the full set unconditionally. */
            for (uint32_t i = 0; i < 6u; ++i)
                AvdH264EmitScaling4x4(pb, sps->SeqScalingList4x4[i]);
            if (pps->Transform8x8ModeFlag) {
                AvdH264EmitScaling8x8(pb, sps->SeqScalingList8x8[0]);
                AvdH264EmitScaling8x8(pb, sps->SeqScalingList8x8[1]);
            } else {
                AvdH264EmitScaling8x8(pb, kH264Default8x8Intra);
                AvdH264EmitScaling8x8(pb, kH264Default8x8Inter);
            }
        }
    }
}

static void AvdH264EmitWeights(AVD_PROG_BUILDER *pb, const AVD_H264_SPS *sps,
                               const AVD_H264_PPS *pps, const AVD_H264_SLICE_HDR *sl)
{
    uint32_t hdr = AVD_OP_WEIGHTS_HDR;
    if (sl->SliceType == AVD_H264_SLICE_P && pps->WeightedPredFlag) {
        hdr |= AVD_OP_WEIGHTS_HDR_FLAG0(1u) |
               AVD_OP_WEIGHTS_HDR_LUMA(sl->LumaLog2WeightDenom) |
               AVD_OP_WEIGHTS_HDR_CHROMA(sl->ChromaLog2WeightDenom);
    } else if (sl->SliceType == AVD_H264_SLICE_B && pps->WeightedBipredIdc == 1u) {
        hdr |= AVD_OP_WEIGHTS_HDR_FLAG0(1u) |
               AVD_OP_WEIGHTS_HDR_LUMA(sl->LumaLog2WeightDenom) |
               AVD_OP_WEIGHTS_HDR_CHROMA(sl->ChromaLog2WeightDenom);
    } else if (sl->SliceType == AVD_H264_SLICE_B && pps->WeightedBipredIdc == 2u) {
        /* Implicit weighted bi-prediction: FLAG1=1, default denom 5/5 (0xad). */
        hdr |= AVD_OP_WEIGHTS_HDR_FLAG1(1u) |
               AVD_OP_WEIGHTS_HDR_LUMA(5u) |
               AVD_OP_WEIGHTS_HDR_CHROMA(5u);
        AvdProgPush(pb, hdr);
        return;
    } else {
        AvdProgPush(pb, hdr);
        return;
    }

    AvdProgPush(pb, hdr);
    if (!sl->HasExplicitWeights)
        return;

    /* AVD H.264 consumes weighted prediction offsets at native sample precision (AVD-MFT-F8). */
    uint32_t l_shift = sps->BitDepthLumaMinus8;
    uint32_t c_shift = sps->BitDepthChromaMinus8;
    uint32_t num_lists = (sl->SliceType == AVD_H264_SLICE_B) ? 2u : 1u;

    for (uint32_t lx = 0; lx < num_lists; ++lx) {
        uint32_t nrefs = ((lx == 0u) ? sl->NumRefIdxL0ActiveMinus1 : sl->NumRefIdxL1ActiveMinus1) + 1u;
        for (uint32_t i = 0; i < nrefs; ++i) {
            if (sl->LumaWeightFlag[lx][i]) {
                int32_t off_scaled = (int32_t)sl->LumaOffset[lx][i] * (1 << l_shift);
                AvdProgPush(pb, AVD_OP_WEIGHTS | AVD_OP_WEIGHTS_IDENT(1u) |
                            AVD_OP_WEIGHTS_LIST_IDX(lx) | AVD_OP_WEIGHTS_INDEX(i) |
                            AVD_OP_WEIGHTS_WEIGHT((uint32_t)sl->LumaWeight[lx][i]));
                AvdProgPush(pb, AVD_OP_OFFSETS | AVD_OP_OFFSETS_OFFSET((uint32_t)off_scaled));
            }
            if (sl->ChromaWeightFlag[lx][i]) {
                for (uint32_t j = 0; j < 2u; ++j) {
                    int32_t off_scaled = (int32_t)sl->ChromaOffset[lx][i][j] * (1 << c_shift);
                    AvdProgPush(pb, AVD_OP_WEIGHTS | AVD_OP_WEIGHTS_IDENT(2u + j) |
                                AVD_OP_WEIGHTS_LIST_IDX(lx) | AVD_OP_WEIGHTS_INDEX(i) |
                                AVD_OP_WEIGHTS_WEIGHT((uint32_t)sl->ChromaWeight[lx][i][j]));
                    AvdProgPush(pb, AVD_OP_OFFSETS | AVD_OP_OFFSETS_OFFSET((uint32_t)off_scaled));
                }
            }
        }
    }
}

bool AvdH264BuildProgram(const AVD_H264_CTX *ctx, const AVD_H264_BUF_LAYOUT *layout,
                         const AVD_H264_SCRATCH_IOVAS *scratch,
                         const AVD_H264_SLICE_INPUT *slices, uint32_t num_slices,
                         const AVD_H264_FRAME_PREP *prep,
                         AVD_PROG_BUILDER *pb, uint32_t *out_pp_kicks)
{
    if (!ctx || !layout || !scratch || !slices || num_slices == 0u ||
        num_slices > AVD_H264_MAX_SLICES || !prep || !pb || prep->CurrSlot < 0)
        return false;

    const AVD_H264_SLICE_HDR *s0 = &slices[0].Hdr;
    const AVD_H264_PPS *pps = &ctx->Pps[s0->PpsId];
    const AVD_H264_SPS *sps = &ctx->Sps[pps->SpsId];
    const AVD_H264_DPB_SLOT *cur = &ctx->Dpb[prep->CurrSlot];

    uint32_t w = layout->CodedWidth;
    uint32_t h = layout->CodedHeight;
    uint32_t bpl = layout->YStride;
    bool intra_hdr = prep->IsIdr || (prep->IsAllIntra && prep->RefCount == 0u);

    /* Leading AVD_OP_EXEC (REV3 vs REV4 from HwVersion; 0 defaults to REV4 matching avd-test.c) */
    AvdProgPush(pb, AVD_OP_EXEC | AvdExecStartFlag(ctx->HwVersion) | AVD_OP_EXEC_FIFO_IDX(0u));

    /* Picture Header (AVD rev4/v5 non-LSR layout) */
    AvdProgPush(pb, AVD_OP_HDR | AVD_OP_HDR_FLAG_DECOMP(1u) |
                AVD_OP_HDR_FLAG_INTRA(intra_hdr) | AVD_OP_HDR_CONST |
                AVD_OP_HDR_FLAG_PIPE_STATE(1u));
    AvdProgPush(pb, AVD_HDR_CODEC_MODE(APPLE_AVD_CODEC_H264));
    AvdProgPush(pb, AVD_HDR_HEIGHT(h - 1u) | AVD_HDR_WIDTH(w - 1u));
    AvdProgPush(pb, 0u);
    AvdProgPush(pb, AVD_HDR_HEIGHT((h - 1u) >> 3) | AVD_HDR_WIDTH((w - 1u) >> 3));

    /* SPS common parameters */
    uint32_t sps_param = AVD_HDR_COMMON_CHROMA_FORMAT(sps->ChromaFormatIdc) |
                         AVD_HDR_COMMON_BIT_DEPTH_C(sps->BitDepthChromaMinus8) |
                         AVD_HDR_COMMON_BIT_DEPTH_L(sps->BitDepthLumaMinus8) |
                         AVD_HDR_COMMON_MIN_LUMA_CBS(1u) |
                         AVD_HDR_COMMON_LUMA_CBS(1u) |
                         (pps->Transform8x8ModeFlag ? (1u << 7) : 0u) |
                         (sps->Direct8x8InferenceFlag ? 1u : 0u);
    AvdProgPush(pb, sps_param);

    /* Picture flags */
    uint32_t flags = (pps->EntropyCodingModeFlag ? (1u << 20) : 0u) |
                     (!intra_hdr ? (1u << 21) : 0u) |
                     (pps->ConstrainedIntraPredFlag ? (1u << 19) : 0u);
    AvdProgPush(pb, flags);

    /* Chroma QP offsets */
    AvdProgPush(pb, AVD_HDR_H26X_QP_OFFSET_CB((uint32_t)pps->ChromaQpIndexOffset) |
                    AVD_HDR_H26X_QP_OFFSET_CR((uint32_t)pps->SecondChromaQpIndexOffset));

    /* Features word: FEAT_H26X | FEAT_COMMON | FEAT_H264 | FEAT_PIPE_STATE_EN */
    AvdProgPush(pb, AVD_HDR_FEAT_H26X | AVD_HDR_FEAT_COMMON |
                    AVD_HDR_FEAT_H264 | AVD_HDR_FEAT_PIPE_STATE_EN(1u));

    /* Scratch & current picture DMA pointers */
    AvdProgPush(pb, 0u);
    AvdProgPush(pb, 0u);
    AvdProgPushAddr(pb, scratch->AboveInfo);
    AvdProgPush(pb, 0u);
    AvdProgPush(pb, 0u);
    AvdProgPushAddr(pb, scratch->PipeState);
    AvdProgPushAddr(pb, scratch->IpAbove);
    AvdProgPushAddr(pb, scratch->LfAbove);
    AvdProgPushAddr(pb, scratch->LfAboveInfo);
    AvdProgPush(pb, 0u);

    /* Current picture compressed tile + linear NV12 output */
    AvdProgPushComp(pb, cur->CompIova, layout->Comp.Offsets);
    AvdProgPushAddr(pb, cur->YIova);
    AvdProgPush(pb, bpl);
    AvdProgPushAddr(pb, cur->UvIova);
    AvdProgPush(pb, bpl);
    AvdProgPush(pb, 0u);
    AvdProgPush(pb, AVD_HDR_HEIGHT(h - 1u) | AVD_HDR_WIDTH(w - 1u));

    /* Non-IDR reference header table */
    if (!intra_hdr) {
        AvdProgPush(pb, 0u);
        AvdProgPushAddr(pb, scratch->RefAboveInfo);
        AvdProgPushAddr(pb, cur->MvIova);
        AvdProgPush(pb, 0u);
        AvdProgPush(pb, 0u);
        AvdProgPush(pb, 0u);
        AvdProgPush(pb, 0u);

        for (uint32_t n = 0; n < prep->RefCount; ++n) {
            const AVD_H264_DPB_SLOT *ref = &ctx->Dpb[prep->RefSlots[n]];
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
    AvdH264EmitScalingLists(pb, sps, pps);

    /* Slice segments */
    uint32_t mb_w = sps->PicWidthInMbs;
    uint32_t mb_h = sps->PicHeightInMapUnits;
    for (uint32_t si = 0; si < num_slices; ++si) {
        const AVD_H264_SLICE_HDR *sl = &slices[si].Hdr;
        uint64_t slc_va = slices[si].NalIova + (uint64_t)sl->DataByteOffset;
        uint32_t slc_flags = pps->EntropyCodingModeFlag
            ? 0u : AVD_OP_CODED_DATA_BIT_OFF(sl->DataBitOffset);

        AvdProgPushCodedData(pb, slc_va, slc_flags, (uint32_t)sl->DataByteLength);

        uint32_t mb_x = sl->FirstMbInSlice % mb_w;
        uint32_t mb_y = sl->FirstMbInSlice / mb_w;
        AvdProgPush(pb, AVD_OP_SL_LOC | AVD_OP_SL_LOC_Y(mb_y) | AVD_OP_SL_LOC_X(mb_x));

        int32_t qp = 26 + (int32_t)pps->PicInitQpMinus26 + sl->SliceQpDelta;
        AvdProgPush(pb, AVD_OP_QP | AVD_OP_QP_VAL((uint32_t)qp));

        /* Deblocking filter: mask 4-bit signed offsets with & 0xf so negative values
         * never bleed into BIT(16) (AVD-MFT-F7). */
        uint32_t dblk = AVD_OP_DBLK;
        if (sl->DisableDeblockingFilterIdc == 0u)
            dblk |= AVD_OP_DBLK_FLAG_FULL_EN(1u);
        if (sl->DisableDeblockingFilterIdc != 1u) {
            dblk |= AVD_OP_DBLK_FLAG_EN(1u) |
                    AVD_OP_DBLK_OFF1((uint32_t)sl->SliceBetaOffsetDiv2) |
                    AVD_OP_DBLK_OFF0((uint32_t)sl->SliceAlphaC0OffsetDiv2);
        }
        AvdProgPush(pb, dblk);

        if (sl->SliceType == AVD_H264_SLICE_P || sl->SliceType == AVD_H264_SLICE_B) {
            for (uint32_t i = 0; i < prep->List0Len[si]; ++i) {
                AvdProgPush(pb, AVD_OP_REF | AVD_OP_REF_LIST_IDX(0u) |
                            AVD_OP_REF_LOOP_IDX(i) | AVD_OP_REF_DBP_IDX(prep->List0HwIdx[si][i]));
            }
            if (sl->SliceType == AVD_H264_SLICE_B) {
                for (uint32_t i = 0; i < prep->List1Len[si]; ++i) {
                    AvdProgPush(pb, AVD_OP_REF | AVD_OP_REF_LIST_IDX(1u) |
                                AVD_OP_REF_LOOP_IDX(i) | AVD_OP_REF_DBP_IDX(prep->List1HwIdx[si][i]));
                }
            }
            AvdH264EmitWeights(pb, sps, pps, sl);
        }

        AvdProgPush(pb, AVD_OP_SL_DIM_START);
        AvdProgPush(pb, AVD_SL_DIM_END_Y(mb_h - 1u) | AVD_SL_DIM_END_X(mb_w - 1u));

        uint32_t sl_ref = AVD_OP_SL_REF;
        bool emit_coloc_mv = false;
        uint64_t coloc_mv_iova = 0ULL;

        if (sl->SliceType == AVD_H264_SLICE_I) {
            sl_ref |= AVD_OP_SL_REF_SLICE_I(1u);
        } else if (sl->SliceType == AVD_H264_SLICE_P) {
            sl_ref |= AVD_OP_SL_REF_SLICE_P(1u);
        } else {
            /* B-slice: emit colocated MV address only when L1[0] is not all-I (AVD-MFT-F8). */
            int32_t l1_slot = prep->List1FirstSlot[si];
            if (l1_slot >= 0 && !ctx->Dpb[l1_slot].IsAllIntra) {
                sl_ref |= AVD_OP_SL_REF_SLICE_B(1u);
                emit_coloc_mv = true;
                coloc_mv_iova = ctx->Dpb[l1_slot].MvIova;
            }
        }

        if (sl->SliceType == AVD_H264_SLICE_P || sl->SliceType == AVD_H264_SLICE_B) {
            if (pps->EntropyCodingModeFlag)
                sl_ref |= AVD_OP_SL_REF_CABAC_IDC(sl->CabacInitIdc);
            sl_ref |= AVD_OP_SL_REF_NUM_L0(sl->NumRefIdxL0ActiveMinus1);
            if (sl->SliceType == AVD_H264_SLICE_B) {
                sl_ref |= AVD_OP_SL_REF_NUM_L1(sl->NumRefIdxL1ActiveMinus1);
                if (!sl->DirectSpatialMbPredFlag)
                    sl_ref |= AVD_OP_SL_REF_FLAG2(1u);
            }
        }

        AvdProgPush(pb, sl_ref);
        if (emit_coloc_mv)
            AvdProgPushAddr(pb, coloc_mv_iova);

        bool is_last = (si + 1u == num_slices);
        AvdProgPush(pb, AVD_OP_EXEC | AVD_OP_EXEC_FIFO_IDX(0u) | AVD_OP_EXEC_FLAG_END(is_last));
    }

    if (out_pp_kicks)
        *out_pp_kicks = num_slices;
    return !pb->Overflow;
}
