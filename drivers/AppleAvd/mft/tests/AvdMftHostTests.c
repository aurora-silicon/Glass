/* SPDX-License-Identifier: MIT */
/*
 * AvdMftHostTests.c - Host verification & fuzz test suite for the Apple AVD
 * MIT C11 codec cores (AvdBitReader, AvdH264Core, AvdHevcCore).
 *
 * Covers AVD-MFT-F1 through AVD-MFT-F16 from FAILURE-MODES-avd-mft.md under
 * both plain Clang and Clang ASan+UBSan.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../AvdBitReader.h"
#include "../AvdH264Core.h"
#include "../AvdHevcCore.h"
#include "../AvdInst.h"
#include "../../tools/avd-test-vec.h"
#include "../mft-test-vecs.h"

static uint32_t g_tests_passed = 0u;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

/* Reference builder copied verbatim in behavior from drivers/AppleAvd/tools/avd-test.c
 * to prove 100% word-exact parity for the 128x128 H.264 High CABAC IDR vector. */
static uint32_t BuildReferenceAvdTestIdrProg(uint32_t *out, uint64_t slice_iova,
                                             uint64_t dst_iova, uint64_t scratch_iova)
{
    uint32_t n = 0u;
    const uint32_t w = AVD_VEC_WIDTH;
    const uint32_t h_px = AVD_VEC_HEIGHT;
    const uint32_t bpl = w;
    AVD_COMP_LAYOUT comp;
    AvdCalcComp420(w, h_px, 8u, &comp);

    uint64_t y_iova = dst_iova;
    uint64_t uv_iova = y_iova + (uint64_t)bpl * h_px;
    uint64_t comp_iova = y_iova + AvdAlignUpU32(bpl * h_px * 3u / 2u, 256u);

    uint64_t above_info_iova    = scratch_iova + 0x0000u;
    uint64_t pipe_state_iova    = scratch_iova + 0x1000u;
    uint64_t ip_above_iova      = scratch_iova + 0x2000u;
    uint64_t lf_above_iova      = scratch_iova + 0x4000u;
    uint64_t lf_above_info_iova = scratch_iova + 0x8000u;

#define PUSH(v) do { out[n++] = (uint32_t)(v); } while (0)
#define PUSHA(a) do { PUSH((a) & 0xffffffffu); PUSH((a) >> 32); } while (0)

    PUSH(0x2b000200u);
    PUSH(0x2db00000u | (1u << 12) | (1u << 13) | 0x2e0u | (1u << 19));
    PUSH((APPLE_AVD_CODEC_H264 << 24));
    PUSH(((h_px - 1u) << 16) | (w - 1u));
    PUSH(0u);
    PUSH((((h_px - 1u) >> 3) << 16) | ((w - 1u) >> 3));
    PUSH((1u << 24) | (1u << 13) | (1u << 11) | (1u << 7) | 1u);
    PUSH((1u << 20));
    PUSH((((uint32_t)AVD_VEC_CB_QP_OFF & 0x1fu) << 5) | ((uint32_t)AVD_VEC_CR_QP_OFF & 0x1fu));
    PUSH((1u << 20) | (1u << 21) | 10u | (3u << 4));
    PUSH(0u);
    PUSH(0u);
    PUSHA(above_info_iova);
    PUSH(0u);
    PUSH(0u);
    PUSHA(pipe_state_iova);
    PUSHA(ip_above_iova);
    PUSHA(lf_above_iova);
    PUSHA(lf_above_info_iova);
    PUSH(0u);
    for (int i = 0; i < 4; ++i)
        PUSHA(comp_iova + comp.Offsets[i]);
    PUSHA(y_iova);
    PUSH(bpl);
    PUSHA(uv_iova);
    PUSH(bpl);
    PUSH(0u);
    PUSH(((h_px - 1u) << 16) | (w - 1u));
    PUSH(0u);

    uint64_t slc_va = slice_iova + AVD_VEC_SLICE_DATA_OFF;
    uint32_t slc_len = (uint32_t)sizeof(g_AvdVecH264Idr) - AVD_VEC_SLICE_DATA_OFF;
    PUSH(0x2d800000u | (uint32_t)((slc_va >> 32) & 0x1fffu));
    PUSH((uint32_t)(slc_va & 0xffffffffu));
    PUSH(slc_len);
    PUSH(0x2c000000u);
    PUSH(0x2d900000u | (AVD_VEC_QP << 10));
    PUSH(0x2da00000u | (1u << 17) | (1u << 16) |
         (((uint32_t)AVD_VEC_BETA_DIV2 & 0xfu) << 12) |
         (((uint32_t)AVD_VEC_ALPHA_DIV2 & 0xfu) << 8));
    PUSH(0x2a000000u);
    PUSH((((h_px / 16u) - 1u) << 12) | ((w / 16u) - 1u));
    PUSH(0x2d000000u | (1u << 17));
    PUSH(0x2b000400u);

#undef PUSH
#undef PUSHA
    return n;
}

static void TestBitReader(void)
{
    /* 1. EPB stripping + raw byte offset tracking (AVD-MFT-F2), including
     *    pending EPB 0x03 sitting directly at a slice-header byte boundary. */
    const uint8_t epb_stream[] = { 0x00, 0x00, 0x03, 0x01, 0xab, 0xcd };
    AVD_BIT_READER br;
    AvdBrInit(&br, epb_stream, sizeof(epb_stream));
    CHECK(AvdBrReadBits(&br, 8u) == 0x00u);
    CHECK(AvdBrReadBits(&br, 8u) == 0x00u);
    size_t raw_pos = 0u;
    uint32_t bit_off = 0u;
    /* Byte-aligned right before 0x03 after two 0x00 bytes: must advance past EPB to 0x01! */
    AvdBrGetRawPos(&br, &raw_pos, &bit_off);
    CHECK(raw_pos == 3u && bit_off == 0u);
    CHECK(AvdBrReadBits(&br, 8u) == 0x01u); /* skipped 0x03 EPB */
    AvdBrGetRawPos(&br, &raw_pos, &bit_off);
    CHECK(raw_pos == 4u && bit_off == 0u);  /* points directly at 0xab! */
    CHECK(AvdBrReadBits(&br, 8u) == 0xabu);
    CHECK(!br.Error);

    /* 1b. Consecutive 0x03 data byte after EPB (00 00 03 03 80): must skip ONLY the EPB. */
    const uint8_t epb_03_data[] = { 0x00, 0x00, 0x03, 0x03, 0x80 };
    AvdBrInit(&br, epb_03_data, sizeof(epb_03_data));
    CHECK(AvdBrReadBits(&br, 16u) == 0x0000u);
    AvdBrGetRawPos(&br, &raw_pos, &bit_off);
    CHECK(raw_pos == 3u && bit_off == 0u);
    CHECK(AvdBrMoreRbspData(&br));
    CHECK(AvdBrReadBits(&br, 8u) == 0x03u);
    CHECK(!AvdBrMoreRbspData(&br));
    CHECK(!br.Error);

    /* 2. Hostile Exp-Golomb (>= 32 leading zeros) must fail safely without UB (AVD-MFT-F1) */
    const uint8_t zeros[8] = {0};
    AvdBrInit(&br, zeros, sizeof(zeros));
    CHECK(AvdBrReadUe(&br) == 0u);
    CHECK(br.Error);

    /* 3. Empty/NULL buffer */
    AvdBrInit(&br, NULL, 0u);
    CHECK(AvdBrReadBit(&br) == 0u);
    CHECK(br.Error);
    CHECK(!AvdBrMoreRbspData(&br));

    /* 4. Exp-Golomb se(v) & ue(v) round-trip */
    /* ue: 0(1), 1(010), 2(011), 3(00100) -> bits: 1 010 011 00100 1000 = 0xA6, 0x48 */
    const uint8_t eg[] = { 0xa6, 0x48 };
    AvdBrInit(&br, eg, sizeof(eg));
    CHECK(AvdBrReadUe(&br) == 0u);
    CHECK(AvdBrReadSe(&br) == 1);
    CHECK(AvdBrReadSe(&br) == -1);
    CHECK(AvdBrReadSe(&br) == 2);
    CHECK(!br.Error);

    /* 5. Length-prefixed AVCC overflow rejection (AVD-MFT-F3) */
    const uint8_t bad_avcc[] = { 0xff, 0xff, 0xff, 0xff, 0x65, 0x88 };
    AVD_NAL_ITER it;
    AVD_NAL_SLICE sl;
    CHECK(AvdNalIterInitLengthPrefixed(&it, bad_avcc, sizeof(bad_avcc), 4u));
    CHECK(!AvdNalIterNext(&it, &sl));
    CHECK(it.Error);
    CHECK(!AvdNalIterInitLengthPrefixed(&it, bad_avcc, sizeof(bad_avcc), 3u));

    /* 6. Real avcC & hvcC extradata parsing */
    AVD_H264_CTX h264;
    AvdH264Init(&h264, 0u);
    CHECK(AvdH264ParseExtradata(&h264, g_MftVecH264Avcc, sizeof(g_MftVecH264Avcc)));
    CHECK(h264.NalLengthSize == 4u);
    CHECK(h264.ActiveSpsId >= 0 && h264.Sps[h264.ActiveSpsId].CodedWidth == 128u);
    CHECK(h264.ActivePpsId >= 0 && h264.Pps[h264.ActivePpsId].Valid);

    AVD_HEVC_CTX hevc;
    AvdHevcInit(&hevc, 0u);
    CHECK(AvdHevcParseExtradata(&hevc, g_MftVecHevcHvcc, sizeof(g_MftVecHevcHvcc)));
    CHECK(hevc.NalLengthSize == 4u);
    CHECK(hevc.ActiveSpsId >= 0 && hevc.Sps[hevc.ActiveSpsId].PicWidthInLumaSamples == 128u);
    CHECK(hevc.ActivePpsId >= 0 && hevc.Pps[hevc.ActivePpsId].Valid);

    g_tests_passed++;
    printf("  [PASS] TestBitReader (EPB, raw offsets, Exp-Golomb bounds, avcC/hvcC)\n");
}

static void TestH264BitExactParityWithAvdTest(void)
{
    AVD_H264_CTX ctx;
    AvdH264Init(&ctx, APPLE_AVD_QUIRK_H264_MV_128 | APPLE_AVD_QUIRK_HEVC_V5_HEADER);

    uint8_t sps_id = 0xffu, pps_id = 0xffu;
    CHECK(AvdH264ParseSps(&ctx, g_AvdVecIdrSps, sizeof(g_AvdVecIdrSps), &sps_id));
    CHECK(AvdH264ParsePps(&ctx, g_AvdVecIdrPps, sizeof(g_AvdVecIdrPps), &pps_id));
    CHECK(sps_id == 0u && pps_id == 0u);

    AVD_H264_SLICE_INPUT sin;
    memset(&sin, 0, sizeof(sin));
    CHECK(AvdH264ParseSliceHeader(&ctx, g_AvdVecH264Idr, sizeof(g_AvdVecH264Idr), &sin.Hdr));
    CHECK(sin.Hdr.IsIdr);
    CHECK(sin.Hdr.SliceType == AVD_H264_SLICE_I);
    CHECK(sin.Hdr.DataByteOffset == AVD_VEC_SLICE_DATA_OFF);
    CHECK(sin.Hdr.DataBitOffset == 0u);
    CHECK(sin.Hdr.DataByteLength == sizeof(g_AvdVecH264Idr) - AVD_VEC_SLICE_DATA_OFF);

    const uint64_t slice_iova   = 0x00100000ULL;
    const uint64_t dst_iova     = 0x00200000ULL;
    const uint64_t scratch_iova = 0x00300000ULL;
    sin.NalIova = slice_iova;

    AVD_H264_BUF_LAYOUT layout;
    CHECK(AvdH264CalcBufferLayout(&ctx.Sps[0], ctx.Quirks, 128u, &layout));
    AvdH264BindSlot(&ctx, 0u, dst_iova, &layout, NULL);

    /* Use the exact scratch offsets of avd-test.c build_idr_prog() for bit-exact word parity! */
    AVD_H264_SCRATCH_IOVAS scratch;
    scratch.AboveInfo    = scratch_iova + 0x0000u;
    scratch.PipeState    = scratch_iova + 0x1000u;
    scratch.IpAbove      = scratch_iova + 0x2000u;
    scratch.LfAbove      = scratch_iova + 0x4000u;
    scratch.LfAboveInfo  = scratch_iova + 0x8000u;
    scratch.RefAboveInfo = scratch_iova + 0xc000u;

    AVD_H264_FRAME_PREP prep;
    CHECK(AvdH264BeginFrame(&ctx, &sin, 1u, 0, 333333, &prep));
    CHECK(prep.CurrSlot == 0 && prep.CurrPoc == 0 && prep.IsIdr);

    uint32_t got_words[512] = {0};
    AVD_PROG_BUILDER pb;
    AvdProgInit(&pb, got_words, 512u);
    uint32_t pp_kicks = 0u;
    CHECK(AvdH264BuildProgram(&ctx, &layout, &scratch, &sin, 1u, &prep, &pb, &pp_kicks));
    CHECK(pp_kicks == 1u);

    uint32_t ref_words[512] = {0};
    uint32_t ref_n = BuildReferenceAvdTestIdrProg(ref_words, slice_iova, dst_iova, scratch_iova);
    CHECK(pb.Count == ref_n);
    for (uint32_t i = 0; i < ref_n; ++i) {
        if (got_words[i] != ref_words[i]) {
            fprintf(stderr, "H264 IDR parity mismatch at word %u: got=0x%08x ref=0x%08x\n",
                    i, got_words[i], ref_words[i]);
            exit(1);
        }
    }

    g_tests_passed++;
    printf("  [PASS] TestH264BitExactParityWithAvdTest (%u/%u words bit-exact!)\n", pb.Count, ref_n);
}

static void TestH264MultiFrameGopAndQuirks(void)
{
    AVD_H264_CTX ctx;
    AvdH264Init(&ctx, APPLE_AVD_QUIRK_H264_MV_128);

    AVD_H264_BUF_LAYOUT layout_m5, layout_m3;
    AVD_H264_SCRATCH_IOVAS scratch;
    bool layout_ready = false;

    int32_t decode_pocs[MFT_VEC_H264_GOP_FRAMES] = {0};
    uint8_t decode_types[MFT_VEC_H264_GOP_FRAMES] = {0};
    int32_t display_pocs[MFT_VEC_H264_GOP_FRAMES] = {0};
    uint32_t display_cnt = 0u;

    for (uint32_t au = 0; au < MFT_VEC_H264_GOP_FRAMES; ++au) {
        const uint8_t *au_ptr = g_MftVecH264GopEs + g_MftVecH264GopAuOff[au];
        size_t au_len = g_MftVecH264GopAuLen[au];

        AVD_NAL_ITER it;
        AVD_NAL_SLICE nal;
        AvdNalIterInitAnnexB(&it, au_ptr, au_len);

        AVD_H264_SLICE_INPUT slices[4];
        uint32_t nslices = 0u;

        while (AvdNalIterNext(&it, &nal)) {
            if (nal.Size == 0u) continue;
            uint8_t ntype = nal.Data[0] & 0x1fu;
            if (ntype == AVD_H264_NAL_SPS) {
                CHECK(AvdH264ParseSps(&ctx, nal.Data, nal.Size, NULL));
                if (!layout_ready) {
                    CHECK(AvdH264CalcBufferLayout(&ctx.Sps[ctx.ActiveSpsId],
                                                  APPLE_AVD_QUIRK_H264_MV_128, 0u, &layout_m5));
                    CHECK(AvdH264CalcBufferLayout(&ctx.Sps[ctx.ActiveSpsId],
                                                  0u, 0u, &layout_m3));
                    /* Verify >= 32 KiB macOS hardware floor on 128x128 and AVD-MFT-F5 MV_128
                     * scaling (128 B/MB vs 64 B/MB) at 1080p where MV size exceeds the floor. */
                    CHECK(layout_m5.MvSize >= 0x8000u && layout_m3.MvSize >= 0x8000u);
                    AVD_H264_SPS sps1080 = ctx.Sps[ctx.ActiveSpsId];
                    sps1080.PicWidthInMbs = 120u;
                    sps1080.PicHeightInMapUnits = 68u;
                    sps1080.CodedWidth = 1920u;
                    sps1080.CodedHeight = 1088u;
                    AVD_H264_BUF_LAYOUT l1080_m5, l1080_m3;
                    CHECK(AvdH264CalcBufferLayout(&sps1080, APPLE_AVD_QUIRK_H264_MV_128, 0u, &l1080_m5));
                    CHECK(AvdH264CalcBufferLayout(&sps1080, 0u, 0u, &l1080_m3));
                    CHECK(l1080_m5.MvSize > l1080_m3.MvSize);
                    CHECK(l1080_m5.MvSize >= 120u * 68u * 128u);
                    for (uint32_t s = 0; s < AVD_H264_MAX_DPB_SLOTS; ++s) {
                        AvdH264BindSlot(&ctx, s, 0x01000000ULL + (uint64_t)s * layout_m5.FrameBufSize,
                                        &layout_m5, NULL);
                    }
                    AvdH264FillScratchIovas(0x00400000ULL, &layout_m5, &scratch);
                    layout_ready = true;
                }
            } else if (ntype == AVD_H264_NAL_PPS) {
                CHECK(AvdH264ParsePps(&ctx, nal.Data, nal.Size, NULL));
            } else if (ntype == AVD_H264_NAL_SLICE || ntype == AVD_H264_NAL_SLICE_IDR) {
                CHECK(nslices < 4u);
                CHECK(AvdH264ParseSliceHeader(&ctx, nal.Data, nal.Size, &slices[nslices].Hdr));
                slices[nslices].NalIova = 0x00800000ULL + (uint64_t)(nal.Data - au_ptr);
                nslices++;
            }
        }
        CHECK(layout_ready && nslices >= 1u);

        AVD_H264_FRAME_PREP prep;
        CHECK(AvdH264BeginFrame(&ctx, slices, nslices, (int64_t)au * 333333, 333333, &prep));
        decode_pocs[au] = prep.CurrPoc;
        decode_types[au] = slices[0].Hdr.SliceType;

        uint32_t words[2048];
        AVD_PROG_BUILDER pb;
        AvdProgInit(&pb, words, 2048u);
        uint32_t kicks = 0u;
        CHECK(AvdH264BuildProgram(&ctx, &layout_m5, &scratch, slices, nslices, &prep, &pb, &kicks));
        CHECK(pb.Count > 40u && kicks == nslices);
        CHECK(words[pb.Count - 1u] == (AVD_OP_EXEC | AVD_OP_EXEC_FLAG_END(1u)));

        AvdH264EndFrame(&ctx, &slices[0].Hdr, &prep);

        int32_t out_slot;
        while ((out_slot = AvdH264PopOutput(&ctx, false)) >= 0) {
            CHECK(display_cnt < MFT_VEC_H264_GOP_FRAMES);
            display_pocs[display_cnt++] = ctx.Dpb[out_slot].Poc;
            AvdH264ReleaseOutputSlot(&ctx, out_slot);
        }
    }

    int32_t out_slot;
    while ((out_slot = AvdH264PopOutput(&ctx, true)) >= 0) {
        CHECK(display_cnt < MFT_VEC_H264_GOP_FRAMES);
        display_pocs[display_cnt++] = ctx.Dpb[out_slot].Poc;
        AvdH264ReleaseOutputSlot(&ctx, out_slot);
    }

    /* Expect 5 frames total, containing I, P, and B slices, reordered to strictly ascending POCs! */
    CHECK(display_cnt == MFT_VEC_H264_GOP_FRAMES);
    CHECK(decode_types[0] == AVD_H264_SLICE_I);
    bool saw_p = false, saw_b = false;
    for (uint32_t i = 0; i < MFT_VEC_H264_GOP_FRAMES; ++i) {
        if (decode_types[i] == AVD_H264_SLICE_P) saw_p = true;
        if (decode_types[i] == AVD_H264_SLICE_B) saw_b = true;
    }
    CHECK(saw_p && saw_b);
    /* Verify decode order had reordering (B POC < preceding P POC) and display order is sorted! */
    CHECK(decode_pocs[2] < decode_pocs[1]);
    for (uint32_t i = 1u; i < display_cnt; ++i)
        CHECK(display_pocs[i] > display_pocs[i - 1u]);

    /* Test negative deblocking beta offset (-6) does NOT set BIT(16) when disabled (AVD-MFT-F7) */
    AVD_H264_SLICE_INPUT dblk_test;
    memset(&dblk_test, 0, sizeof(dblk_test));
    CHECK(AvdH264ParseSps(&ctx, g_AvdVecIdrSps, sizeof(g_AvdVecIdrSps), NULL));
    CHECK(AvdH264ParsePps(&ctx, g_AvdVecIdrPps, sizeof(g_AvdVecIdrPps), NULL));
    CHECK(AvdH264ParseSliceHeader(&ctx, g_AvdVecH264Idr, sizeof(g_AvdVecH264Idr), &dblk_test.Hdr));
    dblk_test.NalIova = 0x00800000ULL;
    dblk_test.Hdr.DisableDeblockingFilterIdc = 1u;
    dblk_test.Hdr.SliceBetaOffsetDiv2 = -6;
    dblk_test.Hdr.SliceAlphaC0OffsetDiv2 = -6;
    AVD_H264_FRAME_PREP dprep;
    CHECK(AvdH264BeginFrame(&ctx, &dblk_test, 1u, 0, 0, &dprep));
    uint32_t dwords[512];
    AVD_PROG_BUILDER dpb;
    AvdProgInit(&dpb, dwords, 512u);
    CHECK(AvdH264BuildProgram(&ctx, &layout_m5, &scratch, &dblk_test, 1u, &dprep, &dpb, NULL));
    bool found_dblk = false;
    for (uint32_t i = 0; i < dpb.Count; ++i) {
        if ((dwords[i] & 0xfff00000u) == AVD_OP_DBLK) {
            CHECK((dwords[i] & (1u << 16)) == 0u);
            CHECK((dwords[i] & (1u << 17)) == 0u);
            found_dblk = true;
        }
    }
    CHECK(found_dblk);

    /* Test multi-slice (2 slices) emits PpKicks == 2 and END only on slice 2 */
    AVD_H264_SLICE_INPUT ms[2] = { dblk_test, dblk_test };
    ms[1].Hdr.FirstMbInSlice = 32u;
    AVD_H264_FRAME_PREP mprep;
    CHECK(AvdH264BeginFrame(&ctx, ms, 2u, 0, 0, &mprep));
    AvdProgInit(&dpb, dwords, 512u);
    uint32_t mkicks = 0u;
    CHECK(AvdH264BuildProgram(&ctx, &layout_m5, &scratch, ms, 2u, &mprep, &dpb, &mkicks));
    CHECK(mkicks == 2u);
    CHECK(dwords[dpb.Count - 1u] == (AVD_OP_EXEC | AVD_OP_EXEC_FLAG_END(1u)));

    /* Test inter slice under IDR header is rejected (AVD-MFT-F6) */
    ms[1].Hdr.SliceType = AVD_H264_SLICE_P;
    CHECK(!AvdH264BeginFrame(&ctx, ms, 2u, 0, 0, &mprep));

    /* Test partial SPS scaling lists emit the full 56 words (6x4 + 2x16) declared by dims=0x0100027f */
    uint32_t base_words = dpb.Count;
    {
        AVD_H264_CTX sc_ctx = ctx;
        AVD_H264_SPS *sc_sps = &sc_ctx.Sps[sc_ctx.ActiveSpsId];
        AVD_H264_PPS *sc_pps = &sc_ctx.Pps[sc_ctx.ActivePpsId];
        sc_pps->PicScalingMatrixPresentFlag = false;
        sc_sps->SeqScalingMatrixPresentFlag = false;
        sc_sps->SeqScalingExplicitMask = 0u;

        AVD_H264_FRAME_PREP sprep;
        AvdH264ResetDpb(&sc_ctx);
        CHECK(AvdH264BeginFrame(&sc_ctx, &dblk_test, 1u, 0, 0, &sprep));
        uint32_t w_no_sc[512];
        AVD_PROG_BUILDER pb_no_sc;
        AvdProgInit(&pb_no_sc, w_no_sc, 512u);
        CHECK(AvdH264BuildProgram(&sc_ctx, &layout_m5, &scratch, &dblk_test, 1u, &sprep, &pb_no_sc, NULL));
        base_words = pb_no_sc.Count;

        /* Enable partial SPS scaling list (only 4x4 list 0 explicitly present). */
        sc_sps->SeqScalingMatrixPresentFlag = true;
        sc_sps->SeqScalingExplicitMask = 0x01u;
        for (uint32_t i = 0; i < 6u; ++i)
            memset(sc_sps->SeqScalingList4x4[i], (int)(16u + i), 16u);
        memset(sc_sps->SeqScalingList8x8[0], 24, 64u);
        memset(sc_sps->SeqScalingList8x8[1], 32, 64u);

        for (int t8 = 0; t8 < 2; ++t8) {
            sc_pps->Transform8x8ModeFlag = (t8 != 0);
            AvdH264ResetDpb(&sc_ctx);
            CHECK(AvdH264BeginFrame(&sc_ctx, &dblk_test, 1u, 0, 0, &sprep));
            uint32_t w_sc[512];
            AVD_PROG_BUILDER pb_sc;
            AvdProgInit(&pb_sc, w_sc, 512u);
            CHECK(AvdH264BuildProgram(&sc_ctx, &layout_m5, &scratch, &dblk_test, 1u, &sprep, &pb_sc, NULL));
            /* Exact 56 payload words (6*4 + 2*16) must follow dims=0x0100027f. */
            CHECK(pb_sc.Count == base_words + 56u);
            bool saw_dims = false;
            for (uint32_t i = 0; i < pb_sc.Count; ++i) {
                if (w_sc[i] == 0x0100027fu) {
                    saw_dims = true;
                    break;
                }
            }
            CHECK(saw_dims);
        }

        /* Open-GOP non-IDR I-frame after seek (RefCount == 0) must set AVD_OP_HDR_FLAG_INTRA. */
        sc_sps->SeqScalingMatrixPresentFlag = false;
        sc_sps->SeqScalingExplicitMask = 0u;
        AVD_H264_SLICE_INPUT open_i = dblk_test;
        open_i.Hdr.IsIdr = false;
        open_i.Hdr.NalUnitType = AVD_H264_NAL_SLICE;
        open_i.Hdr.SliceType = AVD_H264_SLICE_I;
        AvdH264ResetDpb(&sc_ctx);
        CHECK(AvdH264BeginFrame(&sc_ctx, &open_i, 1u, 0, 0, &sprep));
        CHECK(sprep.RefCount == 0u && sprep.IsAllIntra && !sprep.IsIdr);
        uint32_t w_oi[512];
        AVD_PROG_BUILDER pb_oi;
        AvdProgInit(&pb_oi, w_oi, 512u);
        CHECK(AvdH264BuildProgram(&sc_ctx, &layout_m5, &scratch, &open_i, 1u, &sprep, &pb_oi, NULL));
        CHECK((w_oi[1] & AVD_OP_HDR_FLAG_INTRA(1u)) != 0u);

        /* Hostile POC type 1 + extreme MMCO Arg0 must not trigger signed overflow UB. */
        sc_sps->PicOrderCntType = 1u;
        sc_sps->NumRefFramesInPocCycle = 2u;
        sc_sps->OffsetForRefFrame[0] = INT32_MAX;
        sc_sps->OffsetForRefFrame[1] = INT32_MAX;
        sc_sps->OffsetForNonRefPic = INT32_MAX;
        open_i.Hdr.FrameNum = 10u;
        open_i.Hdr.DeltaPicOrderCnt[0] = INT32_MAX;
        open_i.Hdr.AdaptiveRefPicMarkingModeFlag = true;
        open_i.Hdr.MmcoCount = 3u;
        open_i.Hdr.Mmco[0].Op = 1u; open_i.Hdr.Mmco[0].Arg0 = UINT32_MAX;
        open_i.Hdr.Mmco[1].Op = 3u; open_i.Hdr.Mmco[1].Arg0 = UINT32_MAX; open_i.Hdr.Mmco[1].Arg1 = 0u;
        open_i.Hdr.Mmco[2].Op = 4u; open_i.Hdr.Mmco[2].Arg0 = UINT32_MAX;
        AvdH264ResetDpb(&sc_ctx);
        CHECK(AvdH264BeginFrame(&sc_ctx, &open_i, 1u, 0, 0, &sprep));
        AvdH264EndFrame(&sc_ctx, &open_i.Hdr, &sprep);
    }

    g_tests_passed++;
    printf("  [PASS] TestH264MultiFrameGopAndQuirks (I/P/B DPB reorder, MV_128, scaling56, open-GOP, dblk mask)\n");
}

static void TestHevcMultiFrameV4VsV5And10Bit(void)
{
    /* Decode real 4-frame HEVC Main 8-bit I/P/B GOP under BOTH v5 (M4/M5/M6) and v4 (M3)! */
    AVD_HEVC_CTX ctx_v5, ctx_v4;
    AvdHevcInit(&ctx_v5, APPLE_AVD_QUIRK_HEVC_V5_HEADER);
    AvdHevcInit(&ctx_v4, 0u);

    AVD_HEVC_BUF_LAYOUT layout8;
    AVD_HEVC_SCRATCH_IOVAS scratch;
    bool ready = false;

    int32_t decode_pocs[MFT_VEC_HEVC_GOP_FRAMES] = {0};
    int32_t display_pocs[MFT_VEC_HEVC_GOP_FRAMES] = {0};
    uint32_t display_cnt = 0u;

    for (uint32_t au = 0; au < MFT_VEC_HEVC_GOP_FRAMES; ++au) {
        const uint8_t *au_ptr = g_MftVecHevcGopEs + g_MftVecHevcGopAuOff[au];
        size_t au_len = g_MftVecHevcGopAuLen[au];

        AVD_NAL_ITER it;
        AVD_NAL_SLICE nal;
        AvdNalIterInitAnnexB(&it, au_ptr, au_len);

        AVD_HEVC_SLICE_INPUT slices[4];
        uint32_t nslices = 0u;

        while (AvdNalIterNext(&it, &nal)) {
            if (nal.Size < 2u) continue;
            uint8_t ntype = (nal.Data[0] >> 1) & 0x3fu;
            if (ntype == AVD_HEVC_NAL_VPS) {
                CHECK(AvdHevcParseVps(&ctx_v5, nal.Data, nal.Size, NULL));
                CHECK(AvdHevcParseVps(&ctx_v4, nal.Data, nal.Size, NULL));
            } else if (ntype == AVD_HEVC_NAL_SPS) {
                CHECK(AvdHevcParseSps(&ctx_v5, nal.Data, nal.Size, NULL));
                CHECK(AvdHevcParseSps(&ctx_v4, nal.Data, nal.Size, NULL));
            } else if (ntype == AVD_HEVC_NAL_PPS) {
                CHECK(AvdHevcParsePps(&ctx_v5, nal.Data, nal.Size, NULL));
                CHECK(AvdHevcParsePps(&ctx_v4, nal.Data, nal.Size, NULL));
                if (!ready) {
                    const AVD_HEVC_SPS *sps = &ctx_v5.Sps[ctx_v5.ActiveSpsId];
                    const AVD_HEVC_PPS *pps = &ctx_v5.Pps[ctx_v5.ActivePpsId];
                    CHECK(AvdHevcCalcBufferLayout(sps, pps, 0u, &layout8));
                    for (uint32_t s = 0; s < AVD_HEVC_MAX_DPB_SLOTS; ++s) {
                        uint64_t faddr = 0x02000000ULL + (uint64_t)s * layout8.FrameBufSize;
                        AvdHevcBindSlot(&ctx_v5, s, faddr, &layout8, NULL);
                        AvdHevcBindSlot(&ctx_v4, s, faddr, &layout8, NULL);
                    }
                    AvdHevcFillScratchIovas(0x00500000ULL, &layout8, &scratch);
                    ready = true;
                }
            } else if (AvdHevcIsVclSliceNal(ntype)) {
                CHECK(nslices < 4u);
                const AVD_HEVC_SLICE_HDR *prev = (nslices > 0u) ? &slices[nslices - 1u].Hdr : NULL;
                CHECK(AvdHevcParseSliceHeader(&ctx_v5, nal.Data, nal.Size, prev, &slices[nslices].Hdr));
                slices[nslices].NalIova = 0x00900000ULL + (uint64_t)(nal.Data - au_ptr);
                nslices++;
            }
        }
        CHECK(ready && nslices >= 1u);

        AVD_HEVC_FRAME_PREP prep_v5, prep_v4;
        CHECK(AvdHevcBeginFrame(&ctx_v5, slices, nslices, (int64_t)au * 333333, 333333, &prep_v5));
        CHECK(AvdHevcBeginFrame(&ctx_v4, slices, nslices, (int64_t)au * 333333, 333333, &prep_v4));
        decode_pocs[au] = prep_v5.CurrPoc;

        uint32_t w_v5[2048], w_v4[2048];
        AVD_PROG_BUILDER pb5, pb4;
        AvdProgInit(&pb5, w_v5, 2048u);
        AvdProgInit(&pb4, w_v4, 2048u);
        uint32_t k5 = 0u, k4 = 0u;
        CHECK(AvdHevcBuildProgram(&ctx_v5, &layout8, &scratch, slices, nslices, &prep_v5, &pb5, &k5));
        CHECK(AvdHevcBuildProgram(&ctx_v4, &layout8, &scratch, slices, nslices, &prep_v4, &pb4, &k4));
        CHECK(k5 == 1u && k4 == 1u);

        /* AVD-MFT-F11: Verify exact v5 vs v4 header quirk delta (+4 words: +2 DMA + 2 reserved slot)
         * and verify v5 word indices match MIT avd-fw/src/irq.c tansy_emit_hevc_first()! */
        CHECK(pb5.Count == pb4.Count + 4u);
        CHECK(w_v5[0] == (AVD_OP_EXEC | AVD_OP_EXEC_FLAG_START_REV4(1u)));
        CHECK(w_v5[17] == (AVD_HDR_FEAT_H26X | AVD_HDR_FEAT_COMMON | AVD_HDR_FEAT_PIPE_STATE_EN(1u)));
        /* Words 18..21 in v5 are 4 DMA config zeros; words 22..23 are pipe_state! */
        CHECK(w_v5[18] == 0u && w_v5[19] == 0u && w_v5[20] == 0u && w_v5[21] == 0u);
        CHECK(w_v5[22] == (uint32_t)(scratch.PipeState & 0xffffffffu));
        CHECK(w_v4[20] == (uint32_t)(scratch.PipeState & 0xffffffffu));
        /* Words 34..35 in v5 are the reserved slot (0, 0), followed by lf_above_info at 36..37! */
        CHECK(w_v5[34] == 0u && w_v5[35] == 0u);
        CHECK(w_v5[36] == (uint32_t)(scratch.LfAboveInfo & 0xffffffffu));
        CHECK(w_v4[32] == (uint32_t)(scratch.LfAboveInfo & 0xffffffffu));
        /* Word 51 in v5 is y_iova_lo, word 53 is y_bpl, word 58 is height_width! */
        CHECK(w_v5[51] == (uint32_t)(ctx_v5.Dpb[prep_v5.CurrSlot].YIova & 0xffffffffu));
        CHECK(w_v5[53] == layout8.YStride);
        CHECK(w_v5[58] == ((127u << 16) | 127u));
        if (!prep_v5.IsAllIntra) {
            /* Word 59 = 0, 60..61 = ref_above_info, 62..63 = mv_iova, 64..67 = 0,0,0,0, 68 = ref_hdr[0]! */
            CHECK(w_v5[59] == 0u);
            CHECK(w_v5[60] == (uint32_t)(scratch.RefAboveInfo & 0xffffffffu));
            CHECK(w_v5[62] == (uint32_t)(ctx_v5.Dpb[prep_v5.CurrSlot].MvIova & 0xffffffffu));
            CHECK(w_v5[64] == 0u && w_v5[65] == 0u && w_v5[66] == 0u && w_v5[67] == 0u);
            CHECK((w_v5[68] & AVD_REF_FLAG_CONST) != 0u);
        }

        /* Verify AVD-MFT-F13: P-slice never sets mvd_l1_zero bit (BIT(6)) in AVD_OP_SL_REF! */
        if (slices[0].Hdr.SliceType == AVD_HEVC_SLICE_P) {
            bool checked_slref = false;
            for (uint32_t i = 0; i < pb5.Count; ++i) {
                if ((w_v5[i] & 0xfff00000u) == AVD_OP_SL_REF && (w_v5[i] & AVD_OP_SL_REF_SLICE_P(1u))) {
                    CHECK((w_v5[i] & AVD_OP_SL_REF_FLAG1(1u)) == 0u);
                    checked_slref = true;
                }
            }
            CHECK(checked_slref);
        }

        AvdHevcEndFrame(&ctx_v5, &slices[0].Hdr, &prep_v5);
        AvdHevcEndFrame(&ctx_v4, &slices[0].Hdr, &prep_v4);

        int32_t os;
        while ((os = AvdHevcPopOutput(&ctx_v5, false)) >= 0) {
            CHECK(display_cnt < MFT_VEC_HEVC_GOP_FRAMES);
            display_pocs[display_cnt++] = ctx_v5.Dpb[os].Poc;
            AvdHevcReleaseOutputSlot(&ctx_v5, os);
        }
    }

    int32_t os;
    while ((os = AvdHevcPopOutput(&ctx_v5, true)) >= 0) {
        CHECK(display_cnt < MFT_VEC_HEVC_GOP_FRAMES);
        display_pocs[display_cnt++] = ctx_v5.Dpb[os].Poc;
        AvdHevcReleaseOutputSlot(&ctx_v5, os);
    }
    CHECK(display_cnt == MFT_VEC_HEVC_GOP_FRAMES);
    CHECK(decode_pocs[2] < decode_pocs[1]);
    for (uint32_t i = 1u; i < display_cnt; ++i)
        CHECK(display_pocs[i] > display_pocs[i - 1u]);

    /* Verify HEVC Main10 10-bit P010 parsing + 10-bit scratch/comp layout (AVD-MFT-F14) */
    AVD_HEVC_CTX ctx10;
    AvdHevcInit(&ctx10, APPLE_AVD_QUIRK_HEVC_V5_HEADER);
    AVD_NAL_ITER it10;
    AVD_NAL_SLICE nal10;
    AvdNalIterInitAnnexB(&it10, g_MftVecHevc10GopEs, g_MftVecHevc10GopAuLen[0]);
    AVD_HEVC_SLICE_INPUT s10;
    bool got_s10 = false;
    while (AvdNalIterNext(&it10, &nal10)) {
        if (nal10.Size < 2u) continue;
        uint8_t nt = (nal10.Data[0] >> 1) & 0x3fu;
        if (nt == AVD_HEVC_NAL_VPS) CHECK(AvdHevcParseVps(&ctx10, nal10.Data, nal10.Size, NULL));
        else if (nt == AVD_HEVC_NAL_SPS) CHECK(AvdHevcParseSps(&ctx10, nal10.Data, nal10.Size, NULL));
        else if (nt == AVD_HEVC_NAL_PPS) CHECK(AvdHevcParsePps(&ctx10, nal10.Data, nal10.Size, NULL));
        else if (AvdHevcIsVclSliceNal(nt)) {
            CHECK(AvdHevcParseSliceHeader(&ctx10, nal10.Data, nal10.Size, NULL, &s10.Hdr));
            s10.NalIova = 0x00900000ULL;
            got_s10 = true;
        }
    }
    CHECK(got_s10);
    const AVD_HEVC_SPS *sps10 = &ctx10.Sps[ctx10.ActiveSpsId];
    const AVD_HEVC_PPS *pps10 = &ctx10.Pps[ctx10.ActivePpsId];
    CHECK(sps10->BitDepthLumaMinus8 == 2u && sps10->BitDepthChromaMinus8 == 2u);
    AVD_HEVC_BUF_LAYOUT layout10;
    CHECK(AvdHevcCalcBufferLayout(sps10, pps10, 0u, &layout10));
    CHECK(layout10.BitDepth == 10u);
    CHECK(layout10.YStride == 256u); /* 128 * 2 bytes */
    CHECK(layout10.Comp.TotalSize > layout8.Comp.TotalSize); /* 2048/768 vs 1024/512 tiles */

    /* Verify AVD-MFT-F12: HEVC deblocking enabled when disabled_flag == 0 even if SAO=0 & SIS=0,
     * and negative beta (-6) does NOT set BIT(16) when disabled_flag == 1! */
    AVD_HEVC_PPS pps_mod = *pps10;
    AVD_HEVC_SPS sps_mod = *sps10;
    sps_mod.StrongIntraSmoothingEnabledFlag = false;
    ctx10.Sps[ctx10.ActiveSpsId] = sps_mod;
    ctx10.Pps[ctx10.ActivePpsId] = pps_mod;
    AvdHevcBindSlot(&ctx10, 0u, 0x03000000ULL, &layout10, NULL);
    AvdHevcFillScratchIovas(0x00600000ULL, &layout10, &scratch);

    s10.Hdr.SaoLumaFlag = false;
    s10.Hdr.SaoChromaFlag = false;
    s10.Hdr.SliceDeblockingFilterDisabledFlag = false;
    s10.Hdr.SliceBetaOffsetDiv2 = -6;
    AVD_HEVC_FRAME_PREP p10;
    CHECK(AvdHevcBeginFrame(&ctx10, &s10, 1u, 0, 0, &p10));
    uint32_t w10[512];
    AVD_PROG_BUILDER pb10;
    AvdProgInit(&pb10, w10, 512u);
    CHECK(AvdHevcBuildProgram(&ctx10, &layout10, &scratch, &s10, 1u, &p10, &pb10, NULL));
    bool saw_dblk_en = false;
    for (uint32_t i = 0; i < pb10.Count; ++i) {
        if ((w10[i] & 0xfff00000u) == AVD_OP_DBLK) {
            CHECK((w10[i] & AVD_OP_DBLK_FLAG_EN(1u)) != 0u);
            saw_dblk_en = true;
        }
    }
    CHECK(saw_dblk_en);

    s10.Hdr.SliceDeblockingFilterDisabledFlag = true;
    s10.Hdr.SliceBetaOffsetDiv2 = -6;
    AvdHevcResetDpb(&ctx10);
    CHECK(AvdHevcBeginFrame(&ctx10, &s10, 1u, 0, 0, &p10));
    AvdProgInit(&pb10, w10, 512u);
    CHECK(AvdHevcBuildProgram(&ctx10, &layout10, &scratch, &s10, 1u, &p10, &pb10, NULL));
    bool saw_dblk_dis = false;
    for (uint32_t i = 0; i < pb10.Count; ++i) {
        if ((w10[i] & 0xfff00000u) == AVD_OP_DBLK) {
            CHECK((w10[i] & AVD_OP_DBLK_FLAG_EN(1u)) == 0u);
            saw_dblk_dis = true;
        }
    }
    CHECK(saw_dblk_dis);

    /* Verify AVD-MFT-F15: P-slice with zero available refs in DPB is rejected cleanly */
    AvdHevcResetDpb(&ctx10);
    s10.Hdr.NalUnitType = AVD_HEVC_NAL_TRAIL_R;
    s10.Hdr.SliceType = AVD_HEVC_SLICE_P;
    CHECK(!AvdHevcBeginFrame(&ctx10, &s10, 1u, 0, 0, &p10));

    /* Verify failed HEVC frame release does NOT leak DPB slot or poison short-term refs */
    AvdHevcResetDpb(&ctx10);
    s10.Hdr.NalUnitType = AVD_HEVC_NAL_IDR_W_RADL;
    s10.Hdr.SliceType = AVD_HEVC_SLICE_I;
    CHECK(AvdHevcBeginFrame(&ctx10, &s10, 1u, 0, 0, &p10));
    int32_t fail_slot = p10.CurrSlot;
    CHECK(fail_slot >= 0);
    CHECK(ctx10.Dpb[fail_slot].Allocated);
    CHECK(!ctx10.Dpb[fail_slot].IsShortTerm); /* Must remain non-ref until AvdHevcEndFrame */
    AvdHevcReleaseOutputSlot(&ctx10, fail_slot);
    CHECK(!ctx10.Dpb[fail_slot].Allocated);
    CHECK(!ctx10.Dpb[fail_slot].IsShortTerm);
    CHECK(!ctx10.Dpb[fail_slot].OutputNeeded);

    /* Subsequent BeginFrame reuses the freed slot, and EndFrame promotes it to short-term ref. */
    CHECK(AvdHevcBeginFrame(&ctx10, &s10, 1u, 0, 0, &p10));
    CHECK(p10.CurrSlot == fail_slot);
    AvdHevcEndFrame(&ctx10, &s10.Hdr, &p10);
    CHECK(ctx10.Dpb[fail_slot].IsShortTerm);

    /* Verify DiffCuQpDeltaDepth out-of-range is rejected cleanly before subtraction */
    {
        AVD_HEVC_CTX bad_ctx = ctx10;
        bad_ctx.Pps[bad_ctx.ActivePpsId].DiffCuQpDeltaDepth =
            (uint8_t)(bad_ctx.Sps[bad_ctx.ActiveSpsId].Log2DiffMaxMinCbSize + 1u);
        AvdProgInit(&pb10, w10, 512u);
        CHECK(!AvdHevcBuildProgram(&bad_ctx, &layout10, &scratch, &s10, 1u, &p10, &pb10, NULL));
    }

    /* Verify hostile LT POC delta + negative curr_poc causes zero signed overflow UB */
    {
        AVD_HEVC_CTX lt_ctx = ctx10;
        AvdHevcBindSlot(&lt_ctx, 1u, 0x03200000ULL, &layout10, NULL);
        lt_ctx.PrevTid0PicPoc = -1000;
        AVD_HEVC_SLICE_INPUT lt_sl = s10;
        lt_sl.Hdr.NalUnitType = AVD_HEVC_NAL_TRAIL_R;
        lt_sl.Hdr.SliceType = AVD_HEVC_SLICE_I;
        lt_sl.Hdr.NumLongTermPics = 1u;
        lt_sl.Hdr.LtPoc[0] = INT32_MIN;
        lt_sl.Hdr.LtUsedByCurrPic[0] = 1u;
        CHECK(AvdHevcBeginFrame(&lt_ctx, &lt_sl, 1u, 0, 0, &p10));
    }

    g_tests_passed++;
    printf("  [PASS] TestHevcMultiFrameV4VsV5And10Bit (I/P/B RPS/DPB, v4 vs v5, 10-bit P010, fail-slot, bounds)\n");
}

static uint32_t XorShift32(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static void TestMalformedAndTruncatedFuzz(void)
{
    /* Seed valid contexts so slice parsers also get exercised deeply on hostile slices. */
    AVD_H264_CTX h264;
    AvdH264Init(&h264, APPLE_AVD_QUIRK_H264_MV_128);
    CHECK(AvdH264ParseSps(&h264, g_AvdVecIdrSps, sizeof(g_AvdVecIdrSps), NULL));
    CHECK(AvdH264ParsePps(&h264, g_AvdVecIdrPps, sizeof(g_AvdVecIdrPps), NULL));

    AVD_HEVC_CTX hevc;
    AvdHevcInit(&hevc, APPLE_AVD_QUIRK_HEVC_V5_HEADER);
    CHECK(AvdHevcParseExtradata(&hevc, g_MftVecHevcHvcc, sizeof(g_MftVecHevcHvcc)));

    /* Exhaustive prefix truncations of real H.264 & HEVC streams */
    for (size_t cut = 0; cut <= sizeof(g_AvdVecIdrSps); ++cut)
        (void)AvdH264ParseSps(&h264, g_AvdVecIdrSps, cut, NULL);
    for (size_t cut = 0; cut <= sizeof(g_AvdVecIdrPps); ++cut)
        (void)AvdH264ParsePps(&h264, g_AvdVecIdrPps, cut, NULL);
    for (size_t cut = 0; cut < 32u; ++cut) {
        AVD_H264_SLICE_HDR sh;
        (void)AvdH264ParseSliceHeader(&h264, g_AvdVecH264Idr, cut, &sh);
    }
    for (size_t cut = 0; cut <= sizeof(g_MftVecH264Avcc); ++cut)
        (void)AvdH264ParseExtradata(&h264, g_MftVecH264Avcc, cut);
    for (size_t cut = 0; cut <= sizeof(g_MftVecHevcHvcc); ++cut)
        (void)AvdHevcParseExtradata(&hevc, g_MftVecHevcHvcc, cut);

    /* 20,000 deterministic PRNG mutation + random fuzz iterations across H.264 & HEVC */
    uint32_t rng = 0x51a7c0deu;
    uint8_t buf[256];
    for (uint32_t iter = 0; iter < 20000u; ++iter) {
        size_t len = XorShift32(&rng) % sizeof(buf);
        if ((iter & 3u) == 0u) {
            /* Mutate valid H.264 GOP slice bytes */
            size_t base_len = (sizeof(g_MftVecH264GopEs) < sizeof(buf)) ? sizeof(g_MftVecH264GopEs) : sizeof(buf);
            if (len > base_len) len = base_len;
            memcpy(buf, g_MftVecH264GopEs, len);
            if (len > 0u) buf[XorShift32(&rng) % len] ^= (uint8_t)(XorShift32(&rng) & 0xffu);
        } else if ((iter & 3u) == 1u) {
            /* Mutate valid HEVC GOP bytes */
            size_t base_len = (sizeof(g_MftVecHevcGopEs) < sizeof(buf)) ? sizeof(g_MftVecHevcGopEs) : sizeof(buf);
            if (len > base_len) len = base_len;
            memcpy(buf, g_MftVecHevcGopEs, len);
            if (len > 0u) buf[XorShift32(&rng) % len] ^= (uint8_t)(XorShift32(&rng) & 0xffu);
        } else {
            /* Pure random bytes */
            for (size_t j = 0; j < len; ++j)
                buf[j] = (uint8_t)(XorShift32(&rng) & 0xffu);
        }

        /* Re-seed valid SPS/PPS on clean scratch contexts so mutations don't stall on missing PS */
        AVD_H264_CTX fh264 = h264;
        AVD_HEVC_CTX fhevc = hevc;

        (void)AvdH264ParseSps(&fh264, buf, len, NULL);
        (void)AvdH264ParsePps(&fh264, buf, len, NULL);
        AVD_H264_SLICE_HDR hsh;
        (void)AvdH264ParseSliceHeader(&fh264, buf, len, &hsh);
        (void)AvdH264ParseExtradata(&fh264, buf, len);

        (void)AvdHevcParseVps(&fhevc, buf, len, NULL);
        (void)AvdHevcParseSps(&fhevc, buf, len, NULL);
        (void)AvdHevcParsePps(&fhevc, buf, len, NULL);
        AVD_HEVC_SLICE_HDR esh;
        (void)AvdHevcParseSliceHeader(&fhevc, buf, len, NULL, &esh);
        (void)AvdHevcParseExtradata(&fhevc, buf, len);

        AVD_NAL_ITER it;
        AVD_NAL_SLICE nl;
        AvdNalIterInitAnnexB(&it, buf, len);
        while (AvdNalIterNext(&it, &nl)) { (void)nl.Size; }
        if (AvdNalIterInitLengthPrefixed(&it, buf, len, (iter & 1u) ? 4u : 2u)) {
            while (AvdNalIterNext(&it, &nl)) { (void)nl.Size; }
        }
    }

    g_tests_passed++;
    printf("  [PASS] TestMalformedAndTruncatedFuzz (20,000 H.264/HEVC/NAL fuzz iterations, 0 crashes/UB)\n");
}

typedef struct _SIM_DART_BUF {
    bool     Mapped;
    uint64_t Iova;
    uint64_t Size;
    uint8_t *Data;
} SIM_DART_BUF;

static void SimDartAlloc(SIM_DART_BUF *table, uint32_t max_entries, uint64_t *next_iova,
                         uint64_t size, SIM_DART_BUF **out_ref)
{
    uint64_t aligned = AvdAlignUpU64(size, 16384ULL);
    for (uint32_t i = 0; i < max_entries; ++i) {
        if (!table[i].Mapped) {
            table[i].Mapped = true;
            table[i].Iova = *next_iova;
            table[i].Size = aligned;
            table[i].Data = (uint8_t *)calloc(1u, (size_t)aligned);
            CHECK(table[i].Data != NULL);
            *next_iova += aligned + 16384ULL; /* guard page between mappings */
            *out_ref = &table[i];
            return;
        }
    }
    CHECK(false);
}

static void SimDartFree(SIM_DART_BUF **ref)
{
    if (*ref && (*ref)->Mapped) {
        free((*ref)->Data);
        memset(*ref, 0, sizeof(**ref));
    }
    *ref = NULL;
}

static const SIM_DART_BUF *SimDartCheckMapped(const SIM_DART_BUF *table, uint32_t max_entries,
                                              uint64_t iova, uint64_t len)
{
    for (uint32_t i = 0; i < max_entries; ++i) {
        if (!table[i].Mapped)
            continue;
        if (iova >= table[i].Iova &&
            iova - table[i].Iova <= table[i].Size &&
            len <= table[i].Size - (iova - table[i].Iova))
            return &table[i];
    }
    return NULL;
}

/*
 * Regression test for live-M5 slice-buffer unmap bug:
 * Verifies that staging slice NALs in slice_buf BEFORE allocating scratch/DPB
 * buffers leaves slice_buf mapped in DART and that every AVD_OP_CODED_DATA
 * IOVA, scratch pointer, comp pointer, and Y/UV/MV pointer emitted for BOTH
 * H.264 (proven IDR + 5-frame GOP) and HEVC (4-frame GOP) resolves to a live,
 * in-bounds DART mapping with the exact expected slice payload bytes!
 */
static void TestDartIovaLifecycleAndSubmissionAudit(void)
{
    SIM_DART_BUF dart[64];
    memset(dart, 0, sizeof(dart));
    uint64_t next_iova = 0x00400000ULL;

    /* --- 1. H.264 exact MFT decode order: stage slice_buf -> allocate frame/scratch -> submit --- */
    AVD_H264_CTX hctx;
    AvdH264Init(&hctx, APPLE_AVD_QUIRK_H264_MV_128);
    CHECK(AvdH264ParseSps(&hctx, g_AvdVecIdrSps, sizeof(g_AvdVecIdrSps), NULL));
    CHECK(AvdH264ParsePps(&hctx, g_AvdVecIdrPps, sizeof(g_AvdVecIdrPps), NULL));

    SIM_DART_BUF *slice_buf = NULL, *scratch_buf = NULL, *slots[4] = {NULL};
    SimDartAlloc(dart, 64u, &next_iova, 256u * 1024u, &slice_buf);

    AVD_H264_SLICE_INPUT hsl;
    memset(&hsl, 0, sizeof(hsl));
    CHECK(AvdH264ParseSliceHeader(&hctx, g_AvdVecH264Idr, sizeof(g_AvdVecH264Idr), &hsl.Hdr));
    memcpy(slice_buf->Data, g_AvdVecH264Idr, sizeof(g_AvdVecH264Idr));
    hsl.NalIova = slice_buf->Iova;

    /* Allocate scratch + DPB slots AFTER staging slice_buf (preserving slice_buf!). */
    const AVD_H264_SPS *hsps = &hctx.Sps[hctx.ActiveSpsId];
    AVD_H264_BUF_LAYOUT hlay;
    CHECK(AvdH264CalcBufferLayout(hsps, hctx.Quirks, 0u, &hlay));
    CHECK(hlay.MvSize >= 0x8000u);
    CHECK(hlay.ScratchBufSize >= 6u * 0x8000u);
    SimDartAlloc(dart, 64u, &next_iova, hlay.ScratchBufSize, &scratch_buf);
    AVD_H264_SCRATCH_IOVAS hscr;
    AvdH264FillScratchIovas(scratch_buf->Iova, &hlay, &hscr);
    for (uint32_t i = 0; i < 4u; ++i) {
        SimDartAlloc(dart, 64u, &next_iova, hlay.FrameBufSize, &slots[i]);
        AvdH264BindSlot(&hctx, i, slots[i]->Iova, &hlay, slots[i]);
    }

    AVD_H264_FRAME_PREP hprep;
    CHECK(AvdH264BeginFrame(&hctx, &hsl, 1u, 0, 0, &hprep));
    uint32_t hwords[512];
    AVD_PROG_BUILDER hpb;
    AvdProgInit(&hpb, hwords, 512u);
    CHECK(AvdH264BuildProgram(&hctx, &hlay, &hscr, &hsl, 1u, &hprep, &hpb, NULL));

    /* Verify every AVD_OP_CODED_DATA IOVA in the emitted H.264 program points into mapped slice_buf
     * with the exact expected slice payload bytes at offset AVD_VEC_SLICE_DATA_OFF! */
    bool checked_coded = false;
    for (uint32_t i = 0; i + 2u < hpb.Count; ++i) {
        if ((hwords[i] & 0xfff00000u) == AVD_OP_CODED_DATA) {
            uint64_t hi = (uint64_t)(hwords[i] & 0x1fffu);
            uint64_t va = (hi << 32) | (uint64_t)hwords[i + 1u];
            uint32_t len = hwords[i + 2u];
            const SIM_DART_BUF *b = SimDartCheckMapped(dart, 64u, va, len);
            CHECK(b == slice_buf);
            CHECK(len == sizeof(g_AvdVecH264Idr) - AVD_VEC_SLICE_DATA_OFF);
            CHECK(memcmp(b->Data + (va - b->Iova),
                         g_AvdVecH264Idr + AVD_VEC_SLICE_DATA_OFF, len) == 0);
            checked_coded = true;
        }
    }
    CHECK(checked_coded);
    CHECK(SimDartCheckMapped(dart, 64u, hscr.AboveInfo, 0x8000u) == scratch_buf);
    CHECK(SimDartCheckMapped(dart, 64u, hscr.PipeState, 0x8000u) == scratch_buf);
    CHECK(SimDartCheckMapped(dart, 64u, hscr.IpAbove, 0x8000u) == scratch_buf);
    CHECK(SimDartCheckMapped(dart, 64u, hscr.LfAbove, 0x8000u) == scratch_buf);
    CHECK(SimDartCheckMapped(dart, 64u, hscr.LfAboveInfo, 0x8000u) == scratch_buf);
    CHECK(SimDartCheckMapped(dart, 64u, hscr.RefAboveInfo, 0x8000u) == scratch_buf);
    CHECK(SimDartCheckMapped(dart, 64u, hctx.Dpb[hprep.CurrSlot].YIova, hlay.YSize) == slots[hprep.CurrSlot]);
    CHECK(SimDartCheckMapped(dart, 64u, hctx.Dpb[hprep.CurrSlot].UvIova, hlay.UvSize) == slots[hprep.CurrSlot]);
    CHECK(SimDartCheckMapped(dart, 64u, hctx.Dpb[hprep.CurrSlot].CompIova, hlay.Comp.TotalSize) == slots[hprep.CurrSlot]);
    CHECK(SimDartCheckMapped(dart, 64u, hctx.Dpb[hprep.CurrSlot].MvIova, hlay.MvSize) == slots[hprep.CurrSlot]);

    SimDartFree(&scratch_buf);
    for (uint32_t i = 0; i < 4u; ++i) SimDartFree(&slots[i]);

    /* --- 2. HEVC v5 exact MFT decode order: stage slice_buf -> allocate frame/scratch -> submit --- */
    AVD_HEVC_CTX ectx;
    AvdHevcInit(&ectx, APPLE_AVD_QUIRK_HEVC_V5_HEADER);
    AVD_NAL_ITER it;
    AVD_NAL_SLICE nal;
    AvdNalIterInitAnnexB(&it, g_MftVecHevcGopEs, g_MftVecHevcGopAuLen[0]);
    AVD_HEVC_SLICE_INPUT esl;
    memset(&esl, 0, sizeof(esl));
    bool got_esl = false;
    while (AvdNalIterNext(&it, &nal)) {
        if (nal.Size < 2u) continue;
        uint8_t nt = (nal.Data[0] >> 1) & 0x3fu;
        if (nt == AVD_HEVC_NAL_VPS) CHECK(AvdHevcParseVps(&ectx, nal.Data, nal.Size, NULL));
        else if (nt == AVD_HEVC_NAL_SPS) CHECK(AvdHevcParseSps(&ectx, nal.Data, nal.Size, NULL));
        else if (nt == AVD_HEVC_NAL_PPS) CHECK(AvdHevcParsePps(&ectx, nal.Data, nal.Size, NULL));
        else if (AvdHevcIsVclSliceNal(nt)) {
            CHECK(AvdHevcParseSliceHeader(&ectx, nal.Data, nal.Size, NULL, &esl.Hdr));
            memcpy(slice_buf->Data, nal.Data, nal.Size);
            memset(slice_buf->Data + nal.Size, 0, 64u);
            esl.NalIova = slice_buf->Iova;
            got_esl = true;
        }
    }
    CHECK(got_esl);

    const AVD_HEVC_SPS *esps = &ectx.Sps[ectx.ActiveSpsId];
    const AVD_HEVC_PPS *epps = &ectx.Pps[ectx.ActivePpsId];
    AVD_HEVC_BUF_LAYOUT elay;
    CHECK(AvdHevcCalcBufferLayout(esps, epps, 0u, &elay));
    CHECK(elay.MvSize >= 0x8000u);
    CHECK(elay.ScratchBufSize >= 9u * 0x8000u);
    SimDartAlloc(dart, 64u, &next_iova, elay.ScratchBufSize, &scratch_buf);
    AVD_HEVC_SCRATCH_IOVAS escr;
    AvdHevcFillScratchIovas(scratch_buf->Iova, &elay, &escr);
    SIM_DART_BUF *eslots[6] = {NULL};
    for (uint32_t i = 0; i < 6u; ++i) {
        SimDartAlloc(dart, 64u, &next_iova, elay.FrameBufSize, &eslots[i]);
        AvdHevcBindSlot(&ectx, i, eslots[i]->Iova, &elay, eslots[i]);
    }

    AVD_HEVC_FRAME_PREP eprep;
    CHECK(AvdHevcBeginFrame(&ectx, &esl, 1u, 0, 0, &eprep));
    uint32_t ewords[512];
    AVD_PROG_BUILDER epb;
    AvdProgInit(&epb, ewords, 512u);
    CHECK(AvdHevcBuildProgram(&ectx, &elay, &escr, &esl, 1u, &eprep, &epb, NULL));

    checked_coded = false;
    for (uint32_t i = 0; i + 2u < epb.Count; ++i) {
        if ((ewords[i] & 0xfff00000u) == AVD_OP_CODED_DATA) {
            uint64_t hi = (uint64_t)(ewords[i] & 0x1fffu);
            uint64_t va = (hi << 32) | (uint64_t)ewords[i + 1u];
            uint32_t len = ewords[i + 2u];
            const SIM_DART_BUF *b = SimDartCheckMapped(dart, 64u, va, len);
            CHECK(b == slice_buf);
            CHECK(len == esl.Hdr.DataByteLength);
            checked_coded = true;
        }
    }
    CHECK(checked_coded);
    CHECK(SimDartCheckMapped(dart, 64u, escr.PipeState, 0x8000u) == scratch_buf);
    CHECK(SimDartCheckMapped(dart, 64u, escr.AzAbove, 0x8000u) == scratch_buf);
    CHECK(SimDartCheckMapped(dart, 64u, escr.IpAbove, 0x8000u) == scratch_buf);
    CHECK(SimDartCheckMapped(dart, 64u, escr.LfAbove, 0x8000u) == scratch_buf);
    CHECK(SimDartCheckMapped(dart, 64u, escr.LfAboveInfo, 0x8000u) == scratch_buf);
    CHECK(SimDartCheckMapped(dart, 64u, ectx.Dpb[eprep.CurrSlot].YIova, elay.YSize) == eslots[eprep.CurrSlot]);
    CHECK(SimDartCheckMapped(dart, 64u, ectx.Dpb[eprep.CurrSlot].UvIova, elay.UvSize) == eslots[eprep.CurrSlot]);
    CHECK(SimDartCheckMapped(dart, 64u, ectx.Dpb[eprep.CurrSlot].CompIova, elay.Comp.TotalSize) == eslots[eprep.CurrSlot]);
    CHECK(SimDartCheckMapped(dart, 64u, ectx.Dpb[eprep.CurrSlot].MvIova, elay.MvSize) == eslots[eprep.CurrSlot]);

    SimDartFree(&scratch_buf);
    for (uint32_t i = 0; i < 6u; ++i) SimDartFree(&eslots[i]);
    SimDartFree(&slice_buf);

    g_tests_passed++;
    printf("  [PASS] TestDartIovaLifecycleAndSubmissionAudit (H.264 + HEVC DART IOVAs & 32K scratch floor)\n");
}

int main(void)
{
    printf("=== AppleAvd MFT Codec Core Host Tests ===\n");
    TestBitReader();
    TestH264BitExactParityWithAvdTest();
    TestH264MultiFrameGopAndQuirks();
    TestHevcMultiFrameV4VsV5And10Bit();
    TestMalformedAndTruncatedFuzz();
    TestDartIovaLifecycleAndSubmissionAudit();
    printf("ALL %u HOST TEST SUITES PASSED!\n", g_tests_passed);
    return 0;
}
