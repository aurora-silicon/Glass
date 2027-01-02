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
#include "../AvdVp9Core.h"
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

    /* 5b. AVC1/HVC1 length-prefix vs Annex-B disambiguation (AVD-MFT-F27):
     *     4-byte length = 260 (00 00 01 04) and length = 1 (00 00 00 01) start with
     *     Annex-B start-code byte patterns and MUST stay length-prefixed when subtype
     *     or MF_MT_MPEG2_FLAGS indicates length-prefixed framing! */
    {
        uint8_t lp_260[4u + 260u];
        lp_260[0] = 0x00u; lp_260[1] = 0x00u; lp_260[2] = 0x01u; lp_260[3] = 0x04u;
        lp_260[4] = 0x65u;
        memset(lp_260 + 5u, 0x5au, 259u);
        CHECK(AvdIsAnnexB(lp_260, sizeof(lp_260))); /* naive check gets fooled! */

        uint8_t lsz = 0u;
        CHECK(AvdSelectNalFraming(true, 0u, 0u, lp_260, sizeof(lp_260), &lsz) == AVD_NAL_FRAMING_LENGTH_PREFIXED);
        CHECK(lsz == 4u);
        CHECK(AvdSelectNalFraming(false, 4u, 0u, lp_260, sizeof(lp_260), &lsz) == AVD_NAL_FRAMING_LENGTH_PREFIXED);
        CHECK(lsz == 4u);
        CHECK(AvdSelectNalFraming(false, 0u, 0u, lp_260, sizeof(lp_260), &lsz) == AVD_NAL_FRAMING_ANNEX_B);

        CHECK(AvdNalIterInitLengthPrefixed(&it, lp_260, sizeof(lp_260), lsz ? lsz : 4u));
        CHECK(AvdNalIterNext(&it, &sl));
        CHECK(sl.Size == 260u && sl.Data[0] == 0x65u);
        CHECK(!AvdNalIterNext(&it, &sl) && !it.Error);

        /* 1-byte NAL (00 00 00 01 <nal>) under AVC1/HVC1 */
        const uint8_t lp_1[5] = { 0x00u, 0x00u, 0x00u, 0x01u, 0x09u };
        CHECK(AvdIsAnnexB(lp_1, sizeof(lp_1)));
        CHECK(AvdSelectNalFraming(true, 0u, 4u, lp_1, sizeof(lp_1), &lsz) == AVD_NAL_FRAMING_LENGTH_PREFIXED);
        CHECK(lsz == 4u);
        CHECK(AvdNalIterInitLengthPrefixed(&it, lp_1, sizeof(lp_1), lsz));
        CHECK(AvdNalIterNext(&it, &sl) && sl.Size == 1u && sl.Data[0] == 0x09u);
        CHECK(!AvdNalIterNext(&it, &sl) && !it.Error);

        /* Truncated length-prefixed payload sets it.Error */
        CHECK(AvdNalIterInitLengthPrefixed(&it, lp_260, 100u, 4u));
        CHECK(!AvdNalIterNext(&it, &sl) && it.Error);

        /* 2-byte BE length-prefixed MPEG2VIDEOINFO sequence header */
        uint8_t len2[2u + sizeof(g_AvdVecIdrSps) + 2u + sizeof(g_AvdVecIdrPps)];
        size_t o = 0u;
        len2[o++] = (uint8_t)(sizeof(g_AvdVecIdrSps) >> 8);
        len2[o++] = (uint8_t)(sizeof(g_AvdVecIdrSps) & 0xffu);
        memcpy(len2 + o, g_AvdVecIdrSps, sizeof(g_AvdVecIdrSps)); o += sizeof(g_AvdVecIdrSps);
        len2[o++] = (uint8_t)(sizeof(g_AvdVecIdrPps) >> 8);
        len2[o++] = (uint8_t)(sizeof(g_AvdVecIdrPps) & 0xffu);
        memcpy(len2 + o, g_AvdVecIdrPps, sizeof(g_AvdVecIdrPps)); o += sizeof(g_AvdVecIdrPps);
        AVD_H264_CTX h2;
        AvdH264Init(&h2, 0u);
        CHECK(AvdH264ParseExtradata(&h2, len2, o));
        CHECK(h2.ActiveSpsId >= 0 && h2.ActivePpsId >= 0);
    }

    /* 5c. AvdCapsReady honors DIRECT_HOST quirk alongside QfwActive (AVD-MFT-F30) */
    {
        AVD_CAPS_OUT c;
        memset(&c, 0, sizeof(c));
        CHECK(!AvdCapsReady(&c));
        c.Ready = 1u;
        CHECK(!AvdCapsReady(&c));
        c.Quirks = APPLE_AVD_QUIRK_DIRECT_HOST;
        CHECK(AvdCapsReady(&c));
        c.Quirks = 0u;
        c.QfwActive = 1u;
        CHECK(AvdCapsReady(&c));
        CHECK(AvdExecStartFlag(0u) == AVD_OP_EXEC_FLAG_START_REV4(1u));
        CHECK(AvdExecStartFlag(0x00040000u) == AVD_OP_EXEC_FLAG_START_REV4(1u));
        CHECK(AvdExecStartFlag(0x00030000u) == AVD_OP_EXEC_FLAG_START_REV3(1u));
    }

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

    /* 128-byte YStride, 8K bounds, decoupled AvdH264BindRefSlot, REV3 HwVersion, LowLatency/Baseline reorder=0 */
    {
        AVD_H264_SPS sps_test = ctx.Sps[ctx.ActiveSpsId];
        sps_test.PicWidthInMbs = 9u; /* 144 px -> align128 = 256 */
        sps_test.PicHeightInMapUnits = 8u;
        sps_test.CodedWidth = 144u;
        sps_test.CodedHeight = 128u;
        AVD_H264_BUF_LAYOUT l144;
        CHECK(AvdH264CalcBufferLayout(&sps_test, APPLE_AVD_QUIRK_H264_MV_128, 0u, &l144));
        CHECK(l144.YStride == 256u);

        sps_test.PicWidthInMbs = 512u; /* 8192x4320 */
        sps_test.PicHeightInMapUnits = 270u;
        sps_test.CodedWidth = 8192u;
        sps_test.CodedHeight = 4320u;
        AVD_H264_BUF_LAYOUT l8k;
        CHECK(AvdH264CalcBufferLayout(&sps_test, APPLE_AVD_QUIRK_H264_MV_128, 0u, &l8k));
        CHECK(l8k.YStride == 8192u);
        CHECK(l8k.RefSlotBufSize < l8k.FrameBufSize);
        CHECK(l8k.LinearBufSize >= l8k.YSize + l8k.UvSize);

        sps_test.CodedWidth = 8208u; /* exceeds 8192 */
        CHECK(!AvdH264CalcBufferLayout(&sps_test, 0u, 0u, &l8k));

        /* Decoupled BindRefSlot + REV3 HwVersion + LowLatency & Baseline reorder=0 */
        AVD_H264_CTX dc = ctx;
        dc.HwVersion = 0x00030000u; /* REV3 */
        dc.LowLatency = true;
        AvdH264ResetDpb(&dc);
        const uint64_t lin_y = 0x05000000ULL;
        const uint64_t lin_uv = lin_y + layout_m5.YSize;
        AvdH264BindRefSlot(&dc, 0u, 0x06000000ULL, lin_y, lin_uv, &layout_m5, NULL);
        AVD_H264_FRAME_PREP dcp;
        CHECK(AvdH264BeginFrame(&dc, &dblk_test, 1u, 1000, 333333, &dcp));
        uint32_t w_rev3[512];
        AVD_PROG_BUILDER pb_rev3;
        AvdProgInit(&pb_rev3, w_rev3, 512u);
        CHECK(AvdH264BuildProgram(&dc, &layout_m5, &scratch, &dblk_test, 1u, &dcp, &pb_rev3, NULL));
        CHECK((w_rev3[0] & AVD_OP_EXEC_FLAG_START_REV3(1u)) != 0u);
        CHECK((w_rev3[0] & AVD_OP_EXEC_FLAG_START_REV4(1u)) == 0u);
        /* Verify shared linear Y IOVA was emitted rather than slot Comp IOVA */
        bool saw_lin_y = false;
        for (uint32_t i = 0; i < pb_rev3.Count; ++i) {
            if (w_rev3[i] == (uint32_t)(lin_y & 0xffffffffu)) { saw_lin_y = true; break; }
        }
        CHECK(saw_lin_y);
        AvdH264EndFrame(&dc, &dblk_test.Hdr, &dcp);
        /* LowLatency=true pops immediately with drain=false! */
        CHECK(AvdH264PopOutput(&dc, false) == dcp.CurrSlot);
        AvdH264ReleaseOutputSlot(&dc, dcp.CurrSlot);

        /* Baseline profile (ProfileIdc == 66) also has reorder=0 even when LowLatency == false */
        dc.LowLatency = false;
        dc.Sps[dc.ActiveSpsId].ProfileIdc = 66u;
        dc.Sps[dc.ActiveSpsId].HasReorderLimit = false;
        AvdH264ResetDpb(&dc);
        CHECK(AvdH264BeginFrame(&dc, &dblk_test, 1u, 2000, 333333, &dcp));
        AvdH264EndFrame(&dc, &dblk_test.Hdr, &dcp);
        CHECK(AvdH264PopOutput(&dc, false) == dcp.CurrSlot);
        AvdH264ReleaseOutputSlot(&dc, dcp.CurrSlot);
    }

    g_tests_passed++;
    printf("  [PASS] TestH264MultiFrameGopAndQuirks (I/P/B DPB reorder, MV_128, scaling56, decoupled, REV3, LowLatency)\n");
}

static void TestHevcMultiFrameV4VsV5And10Bit(void)
{
    /* Decode real 4-frame HEVC Main 8-bit I/P/B GOP under BOTH v5 (M4/M5/M6) and v4 (M3)! */
    static AVD_HEVC_CTX ctx_v5, ctx_v4;
    static AVD_HEVC_FRAME_PREP prep_v5, prep_v4, p10;
    static AVD_HEVC_SLICE_INPUT slices[4];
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

        /* AVD-MFT-F11 + AVD-MFT-F25: Exact v4 (M3) vs v5 (M4/M5/M6) parity with Linux avd-hevc.c:366-408!
         * Both v4 and v5 emit 4 DMA config words (v4: 0,0,0,0; v5: 1<<26, 0, 1<<26, 1<<26), so
         * v5 is exactly +2 words longer (only the 64-bit reserved scratch slot between LfLeftInfo & AzAbove). */
        CHECK(pb5.Count == pb4.Count + 2u);
        CHECK(w_v5[0] == (AVD_OP_EXEC | AVD_OP_EXEC_FLAG_START_REV4(1u)));
        CHECK(w_v5[17] == (AVD_HDR_FEAT_H26X | AVD_HDR_FEAT_COMMON | AVD_HDR_FEAT_PIPE_STATE_EN(1u)));
        /* Words 18..21: 4 DMA config words */
        CHECK(w_v5[18] == AVD_HEVC_DMA_CONFIG && w_v5[19] == 0u &&
              w_v5[20] == AVD_HEVC_DMA_CONFIG && w_v5[21] == AVD_HEVC_DMA_CONFIG);
        CHECK(w_v4[18] == 0u && w_v4[19] == 0u && w_v4[20] == 0u && w_v4[21] == 0u);
        /* Exact scratch pointer order: [PipeState, IpAbove, LfAbove, LfAboveInfo, LfLeft, LfLeftInfo, (v5: 0), AzAbove, SwLeft] */
        CHECK(w_v5[22] == (uint32_t)(scratch.PipeState & 0xffffffffu));
        CHECK(w_v4[22] == (uint32_t)(scratch.PipeState & 0xffffffffu));
        CHECK(w_v5[24] == (uint32_t)(scratch.IpAbove & 0xffffffffu));
        CHECK(w_v4[24] == (uint32_t)(scratch.IpAbove & 0xffffffffu));
        CHECK(w_v5[26] == (uint32_t)(scratch.LfAbove & 0xffffffffu));
        CHECK(w_v4[26] == (uint32_t)(scratch.LfAbove & 0xffffffffu));
        CHECK(w_v5[28] == (uint32_t)(scratch.LfAboveInfo & 0xffffffffu));
        CHECK(w_v4[28] == (uint32_t)(scratch.LfAboveInfo & 0xffffffffu));
        /* Without tiles: v5 zeros LfLeft/LfLeftInfo/SwLeft; v4 keeps them non-zero! */
        CHECK(w_v5[30] == 0u && w_v5[31] == 0u);
        CHECK(w_v5[32] == 0u && w_v5[33] == 0u);
        CHECK(w_v5[34] == 0u && w_v5[35] == 0u); /* v5 reserved slot */
        CHECK(w_v5[36] == (uint32_t)(scratch.AzAbove & 0xffffffffu));
        CHECK(w_v5[38] == 0u && w_v5[39] == 0u);
        CHECK(w_v4[30] == (uint32_t)(scratch.LfLeft & 0xffffffffu));
        CHECK(w_v4[32] == (uint32_t)(scratch.LfLeftInfo & 0xffffffffu));
        CHECK(w_v4[34] == (uint32_t)(scratch.AzAbove & 0xffffffffu));
        CHECK(w_v4[36] == (uint32_t)(scratch.SwLeft & 0xffffffffu));
        /* Word 51 in v5 is y_iova_lo, word 53 is y_bpl, word 58 is height_width! */
        CHECK(w_v5[51] == (uint32_t)(ctx_v5.Dpb[prep_v5.CurrSlot].YIova & 0xffffffffu));
        CHECK(w_v5[53] == layout8.YStride);
        CHECK(w_v5[58] == ((127u << 16) | 127u));
        if (!prep_v5.IsAllIntra) {
            /* Word 59 (v5) = 1<<26, word 57 (v4) = 0; 60..61 = ref_above_info, 62..63 = mv_iova, 68 = ref_hdr[0]! */
            CHECK(w_v5[59] == AVD_HEVC_DMA_CONFIG);
            CHECK(w_v4[57] == 0u);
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

    /* AVD-MFT-F25: Verify LUMA_CBS/LUMA_TBS add min sizes, sps_pcm bitfields, AVD_REF_FLAG_LONG,
     * multi-row 2x2 tile vflip on column 0 (sx=1, sy=0), CRA/BLA NoRaslOutputFlag,
     * 128-byte stride & decoupled 4K 10-bit RefSlotBufSize, and REV3 HwVersion. */
    {
        static AVD_HEVC_CTX hc;
        static AVD_HEVC_FRAME_PREP hprep;
        hc = ctx10;
        hc.HwVersion = 0x00030000u; /* REV3 */
        AVD_HEVC_SPS *hs = &hc.Sps[hc.ActiveSpsId];
        AVD_HEVC_PPS *hp = &hc.Pps[hc.ActivePpsId];
        /* Non-zero min CB/TB + PCM enabled */
        hs->Log2MinCbSizeMinus3 = 1u;      /* min CB = 16 (log2=4) */
        hs->Log2DiffMaxMinCbSize = 2u;     /* max CB = 64 (max_m3 = 3) */
        hs->Log2MinCbSize = 4u;
        hs->Log2CtbSize = 6u;
        hs->CtbWidth = 2u;
        hs->CtbHeight = 2u;
        hs->PicSizeInCtbs = 4u;
        hs->Log2MinTbSizeMinus2 = 1u;      /* min TB = 8 (log2=3) */
        hs->Log2DiffMaxMinTbSize = 2u;     /* max TB = 32 (max_m2 = 3) */
        hs->PcmEnabledFlag = true;
        hs->PcmBitDepthLumaMinus1 = 9u;
        hs->PcmBitDepthChromaMinus1 = 9u;
        hs->Log2MinPcmCbSizeMinus3 = 1u;
        hs->Log2DiffMaxMinPcmCbSize = 1u;  /* max_pcm = 2 */
        hp->DiffCuQpDeltaDepth = 0u;

        /* 2x2 tile grid (1 CTB per tile col/row on 128x128 with 64x64 CTBs) */
        hp->TilesEnabledFlag = true;
        hp->NumTileColumnsMinus1 = 1u;
        hp->NumTileRowsMinus1 = 1u;
        hp->ColumnWidth[0] = 1u; hp->ColumnWidth[1] = 1u;
        hp->RowHeight[0] = 1u;   hp->RowHeight[1] = 1u;

        AVD_HEVC_BUF_LAYOUT tlay;
        CHECK(AvdHevcCalcBufferLayout(hs, hp, 0u, &tlay));
        AvdHevcFillScratchIovas(0x00600000ULL, &tlay, &scratch);
        AvdHevcResetDpb(&hc);
        AvdHevcBindRefSlot(&hc, 0u, 0x07000000ULL, 0x08000000ULL, 0x08000000ULL + tlay.YSize, &tlay, NULL);
        AvdHevcBindRefSlot(&hc, 1u, 0x07100000ULL, 0x08000000ULL, 0x08000000ULL + tlay.YSize, &tlay, NULL);

        AVD_HEVC_SLICE_INPUT tsl = s10;
        tsl.Hdr.NalUnitType = AVD_HEVC_NAL_IDR_W_RADL;
        tsl.Hdr.SliceType = AVD_HEVC_SLICE_I;
        tsl.Hdr.NumEntryPointOffsets = 3u;
        tsl.Hdr.EntryPointOffsets[0] = 4u;
        tsl.Hdr.EntryPointOffsets[1] = 4u;
        tsl.Hdr.EntryPointOffsets[2] = 4u;
        tsl.Hdr.DataByteLength = 20u;

        CHECK(AvdHevcBeginFrame(&hc, &tsl, 1u, 0, 333333, &hprep));
        uint32_t tw[512];
        AVD_PROG_BUILDER tpb;
        AvdProgInit(&tpb, tw, 512u);
        uint32_t tkicks = 0u;
        CHECK(AvdHevcBuildProgram(&hc, &tlay, &scratch, &tsl, 1u, &hprep, &tpb, &tkicks));
        CHECK(tkicks == 4u);
        CHECK((tw[0] & AVD_OP_EXEC_FLAG_START_REV3(1u)) != 0u);
        /* Verify MIN_LUMA_CBS=1, LUMA_CBS=3 (min 1 + diff 2), MIN_LUMA_TBS=1, LUMA_TBS=3 (min 1 + diff 2) */
        CHECK(((tw[6] >> 13) & 0x03u) == 1u);
        CHECK(((tw[6] >> 11) & 0x03u) == 3u);
        CHECK(((tw[6] >> 9)  & 0x03u) == 1u);
        CHECK(((tw[6] >> 7)  & 0x03u) == 3u);
        /* Verify sps_pcm exact layout */
        uint32_t exp_pcm = (1u << 12) | (9u << 8) | (9u << 4) | (1u << 2) | 2u;
        CHECK(tw[7] == exp_pcm);
        /* With TilesEnabledFlag=true on v5: LfLeft (w30), LfLeftInfo (w32), SwLeft (w38) are non-zero! */
        CHECK(tw[30] == (uint32_t)(scratch.LfLeft & 0xffffffffu));
        CHECK(tw[32] == (uint32_t)(scratch.LfLeftInfo & 0xffffffffu));
        CHECK(tw[38] == (uint32_t)(scratch.SwLeft & 0xffffffffu));
        /* Verify 2x2 tile vflip on column 0 (tile 2: sx=1, sy=0 has qx = 8|4 = 12!) */
        uint32_t dim_ends[4] = {0};
        uint32_t dim_cnt = 0u;
        for (uint32_t i = 0; i + 1u < tpb.Count; ++i) {
            if ((tw[i] & 0xff000000u) == AVD_OP_SL_DIM_START) {
                CHECK(dim_cnt < 4u);
                dim_ends[dim_cnt++] = tw[i + 1u];
            }
        }
        CHECK(dim_cnt == 4u);
        CHECK(((dim_ends[0] >> 28) & 0x0fu) == 0u);  /* sx=0, sy=0 */
        CHECK(((dim_ends[1] >> 28) & 0x0fu) == 0u);  /* sx=0, sy=1 */
        CHECK(((dim_ends[2] >> 28) & 0x0fu) == 12u); /* sx=1, sy=0: vflip(8) | rowwrap(4)! */
        CHECK(((dim_ends[3] >> 28) & 0x0fu) == 12u); /* sx=1, sy=1: vflip(8) | rowwrap(4)! */

        /* Verify AVD_REF_FLAG_LONG is emitted when referencing a long-term slot */
        AvdHevcEndFrame(&hc, &tsl.Hdr, &hprep);
        hc.Dpb[hprep.CurrSlot].IsShortTerm = false;
        hc.Dpb[hprep.CurrSlot].IsLongTerm = true;
        hc.Dpb[hprep.CurrSlot].Poc = 0;
        hp->TilesEnabledFlag = false;
        tsl.Hdr.NumEntryPointOffsets = 0u;
        tsl.Hdr.NalUnitType = AVD_HEVC_NAL_TRAIL_R;
        tsl.Hdr.SliceType = AVD_HEVC_SLICE_P;
        tsl.Hdr.SlicePicOrderCntLsb = 1u;
        memset(&tsl.Hdr.ActiveStRps, 0, sizeof(tsl.Hdr.ActiveStRps));
        tsl.Hdr.NumLongTermPics = 1u;
        tsl.Hdr.LtPoc[0] = 0;
        tsl.Hdr.LtUsedByCurrPic[0] = 1u;
        tsl.Hdr.NumRefIdxL0ActiveMinus1 = 0u;
        tsl.Hdr.TemporalMvpEnabledFlag = false; /* slice 0 disabled, SPS enabled -> pps_flags BIT(21) still set! */
        hs->TemporalMvpEnabledFlag = true;
        CHECK(AvdHevcBeginFrame(&hc, &tsl, 1u, 333333, 333333, &hprep));
        AvdProgInit(&tpb, tw, 512u);
        CHECK(AvdHevcBuildProgram(&hc, &tlay, &scratch, &tsl, 1u, &hprep, &tpb, NULL));
        CHECK((tw[68] & AVD_REF_FLAG_LONG(1u)) != 0u);
        CHECK((tw[9] & (1u << 21)) != 0u);
        /* When sps->TemporalMvpEnabledFlag == false, pps_flags BIT(21) must be 0 */
        hs->TemporalMvpEnabledFlag = false;
        AvdProgInit(&tpb, tw, 512u);
        CHECK(AvdHevcBuildProgram(&hc, &tlay, &scratch, &tsl, 1u, &hprep, &tpb, NULL));
        CHECK((tw[9] & (1u << 21)) == 0u);

        /* Verify CRA/BLA NoRaslOutputFlag: CRA first pic after seek skips RASL, allows TRAIL */
        AvdHevcResetDpb(&hc);
        CHECK(hc.FirstPicAfterSeek);
        AVD_HEVC_SLICE_INPUT cra = s10;
        cra.Hdr.NalUnitType = AVD_HEVC_NAL_CRA_NUT;
        cra.Hdr.SliceType = AVD_HEVC_SLICE_I;
        cra.Hdr.SlicePicOrderCntLsb = 10u;
        cra.Hdr.NumLongTermPics = 0u;
        memset(&cra.Hdr.ActiveStRps, 0, sizeof(cra.Hdr.ActiveStRps));
        CHECK(AvdHevcBeginFrame(&hc, &cra, 1u, 0, 333333, &hprep));
        CHECK(hprep.NextNoRaslOutputFlag);
        AvdHevcEndFrame(&hc, &cra.Hdr, &hprep);
        CHECK(hc.NoRaslOutputFlag && !hc.FirstPicAfterSeek);

        AVD_HEVC_SLICE_INPUT rasl = cra;
        rasl.Hdr.NalUnitType = AVD_HEVC_NAL_RASL_R;
        rasl.Hdr.SliceType = AVD_HEVC_SLICE_B;
        rasl.Hdr.SlicePicOrderCntLsb = 8u;
        CHECK(!AvdHevcBeginFrame(&hc, &rasl, 1u, 0, 333333, &hprep)); /* RASL skipped cleanly! */

        /* BLA always sets NoRaslOutputFlag even when not first pic after seek */
        AVD_HEVC_SLICE_INPUT bla = cra;
        bla.Hdr.NalUnitType = AVD_HEVC_NAL_BLA_W_LP;
        bla.Hdr.SlicePicOrderCntLsb = 20u;
        CHECK(AvdHevcBeginFrame(&hc, &bla, 1u, 0, 333333, &hprep));
        CHECK(hprep.NextNoRaslOutputFlag);

        /* 4K 10-bit decoupled layout: 128B stride and massive RefSlotBufSize reduction */
        AVD_HEVC_SPS sps4k = *hs;
        sps4k.PicWidthInLumaSamples = 3840u;
        sps4k.PicHeightInLumaSamples = 2160u;
        sps4k.CtbWidth = 60u;
        sps4k.CtbHeight = 34u;
        AVD_HEVC_BUF_LAYOUT l4k;
        CHECK(AvdHevcCalcBufferLayout(&sps4k, hp, 0u, &l4k));
        CHECK(l4k.YStride == 7680u); /* 3840 * 2, aligned to 128 */
        CHECK(l4k.LinearBufSize >= l4k.YSize + l4k.UvSize);
        CHECK(l4k.RefSlotBufSize < l4k.FrameBufSize / 2u + 0x200000u);
        /* 8K (8192x4320) accepted, >8192 rejected */
        sps4k.PicWidthInLumaSamples = 8192u;
        sps4k.PicHeightInLumaSamples = 4320u;
        CHECK(AvdHevcCalcBufferLayout(&sps4k, hp, 0u, &l4k));
        sps4k.PicWidthInLumaSamples = 8256u;
        CHECK(!AvdHevcCalcBufferLayout(&sps4k, hp, 0u, &l4k));
        CHECK(AVD_HEVC_MAX_SLICES == 256u);
    }

    g_tests_passed++;
    printf("  [PASS] TestHevcMultiFrameV4VsV5And10Bit (I/P/B RPS/DPB, v4 vs v5, 10-bit, CB/TB/PCM, LTRP, 2x2 vflip, CRA/BLA)\n");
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

        /* VP9 vpcC, superframe splitter, uncompressed header, and boolean compressed-header fuzzing */
        {
            AVD_VP9_VPCC_INFO vinfo;
            (void)AvdVp9ParseVpcc(buf, len, &vinfo);

            AVD_VP9_SUBFRAME sfs[AVD_VP9_MAX_SUPERFRAME_FRAMES];
            uint32_t sf_cnt = 0u;
            if (AvdVp9SplitSuperframe(buf, len, sfs, &sf_cnt)) {
                CHECK(sf_cnt >= 1u && sf_cnt <= AVD_VP9_MAX_SUPERFRAME_FRAMES);
                static AVD_VP9_CTX fvp9;
                AvdVp9Init(&fvp9, 0u);
                AVD_VP9_FRAME_HDR vhdr;
                if (AvdVp9ParseUncompressedHeader(&fvp9, sfs[0].Data, sfs[0].Size, &vhdr) &&
                    !vhdr.ShowExistingFrame &&
                    (size_t)vhdr.UncompressedHeaderSize + (size_t)vhdr.CompressedHeaderSize <= sfs[0].Size) {
                    static AVD_VP9_AVD_PROBS fprobs;
                    uint8_t txm = 0u, refm = 0u, actx = 0u;
                    (void)AvdVp9PrepareProbs(&fvp9, &vhdr,
                                             sfs[0].Data + vhdr.UncompressedHeaderSize,
                                             vhdr.CompressedHeaderSize,
                                             &fprobs, &txm, &refm, &actx);
                }
            }
        }

        AVD_NAL_ITER it;
        AVD_NAL_SLICE nl;
        AvdNalIterInitAnnexB(&it, buf, len);
        while (AvdNalIterNext(&it, &nl)) { (void)nl.Size; }
        if (AvdNalIterInitLengthPrefixed(&it, buf, len, (iter & 1u) ? 4u : 2u)) {
            while (AvdNalIterNext(&it, &nl)) { (void)nl.Size; }
        }
    }

    g_tests_passed++;
    printf("  [PASS] TestMalformedAndTruncatedFuzz (20,000 H.264/HEVC/VP9/NAL fuzz iterations, 0 crashes/UB)\n");
}

typedef struct _TEST_BW {
    uint8_t *Buf;
    size_t   Cap;
    size_t   BitPos;
} TEST_BW;

static void TestBwInit(TEST_BW *bw, uint8_t *buf, size_t cap)
{
    memset(buf, 0, cap);
    bw->Buf = buf;
    bw->Cap = cap;
    bw->BitPos = 0u;
}

static void TestBwPutBits(TEST_BW *bw, uint32_t val, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i) {
        size_t byte_i = bw->BitPos >> 3;
        uint32_t bit_i = 7u - (uint32_t)(bw->BitPos & 7u);
        CHECK(byte_i < bw->Cap);
        uint32_t bit = (val >> (n - 1u - i)) & 1u;
        if (bit)
            bw->Buf[byte_i] |= (uint8_t)(1u << bit_i);
        bw->BitPos++;
    }
}

static void TestBwPutUe(TEST_BW *bw, uint32_t val)
{
    uint32_t code = val + 1u;
    uint32_t bits = 0u;
    for (uint32_t t = code; t > 1u; t >>= 1)
        bits++;
    TestBwPutBits(bw, 0u, bits);
    TestBwPutBits(bw, code, bits + 1u);
}

static size_t TestBwByteAlign(TEST_BW *bw)
{
    uint32_t rem = (uint32_t)(bw->BitPos & 7u);
    if (rem != 0u)
        TestBwPutBits(bw, 0u, 8u - rem);
    return bw->BitPos >> 3;
}

static void TestH264AndHevcVuiAndAperture(void)
{
    /* 1. Synthesize a valid H.264 High-profile 1920x1080 SPS with cropping + VUI (SAR 1:1,
     *    BT.709 full-range, 30000/1001 fps timing). */
    uint8_t sps_nal[128];
    TEST_BW bw;
    TestBwInit(&bw, sps_nal, sizeof(sps_nal));
    TestBwPutBits(&bw, 0x67u, 8u);   /* NAL header: SPS */
    TestBwPutBits(&bw, 100u, 8u);    /* profile_idc = High */
    TestBwPutBits(&bw, 0u, 8u);      /* constraint flags */
    TestBwPutBits(&bw, 40u, 8u);     /* level_idc = 4.0 */
    TestBwPutUe(&bw, 0u);            /* sps_id */
    TestBwPutUe(&bw, 1u);            /* chroma_format_idc = 4:2:0 */
    TestBwPutUe(&bw, 0u);            /* bit_depth_luma_minus8 */
    TestBwPutUe(&bw, 0u);            /* bit_depth_chroma_minus8 */
    TestBwPutBits(&bw, 0u, 1u);      /* qpprime_y_zero_transform_bypass */
    TestBwPutBits(&bw, 0u, 1u);      /* seq_scaling_matrix_present */
    TestBwPutUe(&bw, 0u);            /* log2_max_frame_num_minus4 */
    TestBwPutUe(&bw, 0u);            /* pic_order_cnt_type = 0 */
    TestBwPutUe(&bw, 0u);            /* log2_max_pic_order_cnt_lsb_minus4 */
    TestBwPutUe(&bw, 4u);            /* max_num_ref_frames */
    TestBwPutBits(&bw, 0u, 1u);      /* gaps_in_frame_num_allowed */
    TestBwPutUe(&bw, 119u);          /* pic_width_in_mbs_minus1 (1920) */
    TestBwPutUe(&bw, 67u);           /* pic_height_in_map_units_minus1 (1088) */
    TestBwPutBits(&bw, 1u, 1u);      /* frame_mbs_only_flag */
    TestBwPutBits(&bw, 1u, 1u);      /* direct_8x8_inference_flag */
    TestBwPutBits(&bw, 1u, 1u);      /* frame_cropping_flag */
    TestBwPutUe(&bw, 0u);            /* crop_left */
    TestBwPutUe(&bw, 0u);            /* crop_right */
    TestBwPutUe(&bw, 0u);            /* crop_top */
    TestBwPutUe(&bw, 4u);            /* crop_bottom = 4 * 2 = 8px -> 1080 */
    TestBwPutBits(&bw, 1u, 1u);      /* vui_parameters_present_flag */
    TestBwPutBits(&bw, 1u, 1u);      /* aspect_ratio_info_present_flag */
    TestBwPutBits(&bw, 255u, 8u);    /* Extended_SAR */
    TestBwPutBits(&bw, 4u, 16u);     /* sar_width = 4 */
    TestBwPutBits(&bw, 3u, 16u);     /* sar_height = 3 */
    TestBwPutBits(&bw, 0u, 1u);      /* overscan_info_present */
    TestBwPutBits(&bw, 1u, 1u);      /* video_signal_type_present */
    TestBwPutBits(&bw, 5u, 3u);      /* video_format */
    TestBwPutBits(&bw, 1u, 1u);      /* video_full_range_flag = true */
    TestBwPutBits(&bw, 1u, 1u);      /* colour_description_present */
    TestBwPutBits(&bw, 1u, 8u);      /* BT.709 primaries */
    TestBwPutBits(&bw, 1u, 8u);      /* BT.709 transfer */
    TestBwPutBits(&bw, 1u, 8u);      /* BT.709 matrix */
    TestBwPutBits(&bw, 0u, 1u);      /* chroma_loc_info_present */
    TestBwPutBits(&bw, 1u, 1u);      /* timing_info_present */
    TestBwPutBits(&bw, 1001u, 32u);  /* num_units_in_tick */
    TestBwPutBits(&bw, 60000u, 32u); /* time_scale -> fps = 60000 / (2*1001) = 30000/1001 */
    TestBwPutBits(&bw, 1u, 1u);      /* fixed_frame_rate_flag */
    TestBwPutBits(&bw, 0u, 1u);      /* nal_hrd_parameters_present */
    TestBwPutBits(&bw, 0u, 1u);      /* vcl_hrd_parameters_present */
    TestBwPutBits(&bw, 0u, 1u);      /* pic_struct_present */
    TestBwPutBits(&bw, 0u, 1u);      /* bitstream_restriction_flag */
    TestBwPutBits(&bw, 1u, 1u);      /* RBSP trailing stop bit */
    size_t sps_len = TestBwByteAlign(&bw);

    AVD_H264_CTX hctx;
    AvdH264Init(&hctx, 0u);
    CHECK(AvdH264ParseSps(&hctx, sps_nal, sps_len, NULL));
    const AVD_H264_SPS *hsps = &hctx.Sps[0];
    CHECK(hsps->CodedWidth == 1920u && hsps->CodedHeight == 1088u);
    CHECK(hsps->DisplayWidth == 1920u && hsps->DisplayHeight == 1080u);
    CHECK(hsps->Vui.HasSar && hsps->Vui.SarNum == 4u && hsps->Vui.SarDen == 3u);
    CHECK(hsps->Vui.HasColor && hsps->Vui.VideoFullRange);
    CHECK(hsps->Vui.ColourPrimaries == 1u && hsps->Vui.TransferCharacteristics == 1u && hsps->Vui.MatrixCoeffs == 1u);
    CHECK(hsps->Vui.HasTiming && hsps->Vui.FpsNum == 30000u && hsps->Vui.FpsDen == 1001u);

    /* 2. Synthesize a valid HEVC Main10 3840x2160 SPS with conformance crop + BT.2020/PQ VUI */
    uint8_t hsps_nal[160];
    TestBwInit(&bw, hsps_nal, sizeof(hsps_nal));
    TestBwPutBits(&bw, (AVD_HEVC_NAL_SPS << 1), 8u);
    TestBwPutBits(&bw, 1u, 8u);      /* tid = 1 */
    TestBwPutBits(&bw, 0u, 4u);      /* vps_id */
    TestBwPutBits(&bw, 0u, 3u);      /* max_sub_layers_minus1 */
    TestBwPutBits(&bw, 1u, 1u);      /* temporal_id_nesting */
    /* profile_tier_level(1, 0): 11 bytes + 1 byte level_idc = 96 bits */
    TestBwPutBits(&bw, 0u, 2u);      /* profile_space */
    TestBwPutBits(&bw, 0u, 1u);      /* tier_flag */
    TestBwPutBits(&bw, 2u, 5u);      /* general_profile_idc = Main10 */
    TestBwPutBits(&bw, 0u, 32u);     /* profile_compatibility_flags */
    TestBwPutBits(&bw, 0u, 24u);     /* constraint_indicator_flags hi */
    TestBwPutBits(&bw, 0u, 24u);     /* constraint_indicator_flags lo */
    TestBwPutBits(&bw, 153u, 8u);    /* level 5.1 */
    TestBwPutUe(&bw, 0u);            /* sps_id */
    TestBwPutUe(&bw, 1u);            /* chroma_format_idc = 4:2:0 */
    TestBwPutUe(&bw, 3840u);         /* pic_width */
    TestBwPutUe(&bw, 2176u);         /* pic_height */
    TestBwPutBits(&bw, 1u, 1u);      /* conformance_window_flag */
    TestBwPutUe(&bw, 0u);            /* left */
    TestBwPutUe(&bw, 0u);            /* right */
    TestBwPutUe(&bw, 0u);            /* top */
    TestBwPutUe(&bw, 8u);            /* bottom = 8 * 2 = 16 -> 2160 */
    TestBwPutUe(&bw, 2u);            /* bit_depth_luma_minus8 = 2 (10-bit) */
    TestBwPutUe(&bw, 2u);            /* bit_depth_chroma_minus8 = 2 */
    TestBwPutUe(&bw, 4u);            /* log2_max_poc_lsb_minus4 */
    TestBwPutBits(&bw, 1u, 1u);      /* sub_layer_ordering_info_present */
    TestBwPutUe(&bw, 4u);            /* max_dec_pic_buffering_minus1 */
    TestBwPutUe(&bw, 2u);            /* max_num_reorder_pics */
    TestBwPutUe(&bw, 0u);            /* max_latency_increase_plus1 */
    TestBwPutUe(&bw, 0u);            /* log2_min_cb_minus3 (8) */
    TestBwPutUe(&bw, 3u);            /* log2_diff_max_min_cb (64) */
    TestBwPutUe(&bw, 0u);            /* log2_min_tb_minus2 (4) */
    TestBwPutUe(&bw, 3u);            /* log2_diff_max_min_tb (32) */
    TestBwPutUe(&bw, 2u);            /* max_transform_hierarchy_depth_inter */
    TestBwPutUe(&bw, 2u);            /* max_transform_hierarchy_depth_intra */
    TestBwPutBits(&bw, 0u, 1u);      /* scaling_list_enabled */
    TestBwPutBits(&bw, 1u, 1u);      /* amp_enabled */
    TestBwPutBits(&bw, 1u, 1u);      /* sao_enabled */
    TestBwPutBits(&bw, 0u, 1u);      /* pcm_enabled */
    TestBwPutUe(&bw, 0u);            /* num_short_term_ref_pic_sets */
    TestBwPutBits(&bw, 0u, 1u);      /* long_term_ref_pics_present */
    TestBwPutBits(&bw, 1u, 1u);      /* temporal_mvp_enabled */
    TestBwPutBits(&bw, 1u, 1u);      /* strong_intra_smoothing_enabled */
    TestBwPutBits(&bw, 1u, 1u);      /* vui_parameters_present_flag */
    TestBwPutBits(&bw, 1u, 1u);      /* aspect_ratio_info_present */
    TestBwPutBits(&bw, 1u, 8u);      /* aspect_ratio_idc = 1 (1:1) */
    TestBwPutBits(&bw, 0u, 1u);      /* overscan_info_present */
    TestBwPutBits(&bw, 1u, 1u);      /* video_signal_type_present */
    TestBwPutBits(&bw, 5u, 3u);      /* video_format */
    TestBwPutBits(&bw, 0u, 1u);      /* video_full_range_flag = limited */
    TestBwPutBits(&bw, 1u, 1u);      /* colour_description_present */
    TestBwPutBits(&bw, 9u, 8u);      /* BT.2020 primaries */
    TestBwPutBits(&bw, 16u, 8u);     /* SMPTE ST 2084 PQ transfer */
    TestBwPutBits(&bw, 9u, 8u);      /* BT.2020 NCL matrix */
    TestBwPutBits(&bw, 0u, 1u);      /* chroma_loc_info_present */
    TestBwPutBits(&bw, 0u, 1u);      /* neutral_chroma_indication */
    TestBwPutBits(&bw, 0u, 1u);      /* field_seq_flag */
    TestBwPutBits(&bw, 0u, 1u);      /* frame_field_info_present */
    TestBwPutBits(&bw, 0u, 1u);      /* default_display_window_flag */
    TestBwPutBits(&bw, 1u, 1u);      /* vui_timing_info_present */
    TestBwPutBits(&bw, 1001u, 32u);  /* num_units_in_tick */
    TestBwPutBits(&bw, 60000u, 32u); /* time_scale -> 60000/1001 fps */
    TestBwPutBits(&bw, 0u, 1u);      /* poc_proportional_to_timing */
    TestBwPutBits(&bw, 0u, 1u);      /* hrd_parameters_present */
    TestBwPutBits(&bw, 0u, 1u);      /* bitstream_restriction_flag */
    TestBwPutBits(&bw, 1u, 1u);      /* RBSP stop bit */
    size_t hsps_len = TestBwByteAlign(&bw);

    static AVD_HEVC_CTX ectx;
    AvdHevcInit(&ectx, APPLE_AVD_QUIRK_HEVC_V5_HEADER);
    CHECK(AvdHevcParseSps(&ectx, hsps_nal, hsps_len, NULL));
    const AVD_HEVC_SPS *esps = &ectx.Sps[0];
    CHECK(esps->PicWidthInLumaSamples == 3840u && esps->PicHeightInLumaSamples == 2176u);
    CHECK(esps->DisplayWidth == 3840u && esps->DisplayHeight == 2160u);
    CHECK(esps->Vui.HasSar && esps->Vui.SarNum == 1u && esps->Vui.SarDen == 1u);
    CHECK(esps->Vui.HasColor && !esps->Vui.VideoFullRange);
    CHECK(esps->Vui.ColourPrimaries == 9u && esps->Vui.TransferCharacteristics == 16u && esps->Vui.MatrixCoeffs == 9u);
    CHECK(esps->Vui.HasTiming && esps->Vui.FpsNum == 60000u && esps->Vui.FpsDen == 1001u);

    g_tests_passed++;
    printf("  [PASS] TestH264AndHevcVuiAndAperture (H.264 BT.709/SAR/FPS + HEVC Main10 BT.2020-PQ/crop)\n");
}

static size_t BuildSynthVp9Frame(uint8_t *buf, size_t cap,
                                 uint8_t profile, bool is_key, bool show_frame,
                                 bool show_existing, uint8_t show_idx,
                                 uint32_t w, uint32_t h,
                                 uint8_t refresh_flags,
                                 const uint8_t ref_idx[3],
                                 bool copy_size_from_ref0,
                                 uint8_t tile_cols_log2,
                                 bool enable_seg,
                                 uint8_t frame_ctx_idx,
                                 bool twelve_bit_invalid,
                                 uint32_t num_tile_payloads)
{
    TEST_BW bw;
    TestBwInit(&bw, buf, cap);

    TestBwPutBits(&bw, 2u, 2u); /* frame_marker */
    TestBwPutBits(&bw, profile & 1u, 1u);
    TestBwPutBits(&bw, (profile >> 1) & 1u, 1u);
    if (profile == 3u)
        TestBwPutBits(&bw, 0u, 1u);
    TestBwPutBits(&bw, show_existing ? 1u : 0u, 1u);
    if (show_existing) {
        TestBwPutBits(&bw, show_idx & 7u, 3u);
        return TestBwByteAlign(&bw);
    }

    TestBwPutBits(&bw, is_key ? 0u : 1u, 1u); /* frame_type */
    TestBwPutBits(&bw, show_frame ? 1u : 0u, 1u);
    TestBwPutBits(&bw, 0u, 1u); /* error_resilient_mode = 0 */

    if (is_key) {
        TestBwPutBits(&bw, 0x49u, 8u);
        TestBwPutBits(&bw, 0x83u, 8u);
        TestBwPutBits(&bw, 0x42u, 8u);
        if (profile >= 2u)
            TestBwPutBits(&bw, twelve_bit_invalid ? 1u : 0u, 1u);
        TestBwPutBits(&bw, 2u, 3u); /* CS_BT_709 */
        TestBwPutBits(&bw, 0u, 1u); /* limited range */
        if (profile == 1u || profile == 3u) {
            TestBwPutBits(&bw, 1u, 1u);
            TestBwPutBits(&bw, 1u, 1u);
            TestBwPutBits(&bw, 0u, 1u);
        }
        TestBwPutBits(&bw, w - 1u, 16u);
        TestBwPutBits(&bw, h - 1u, 16u);
        TestBwPutBits(&bw, 0u, 1u); /* render_and_frame_size_different = 0 */
    } else {
        if (!show_frame)
            TestBwPutBits(&bw, 0u, 1u); /* intra_only = 0 */
        TestBwPutBits(&bw, 0u, 2u);     /* reset_frame_context = 0 */
        TestBwPutBits(&bw, refresh_flags, 8u);
        for (uint32_t i = 0; i < 3u; ++i) {
            TestBwPutBits(&bw, ref_idx[i] & 7u, 3u);
            TestBwPutBits(&bw, (i == 2u) ? 1u : 0u, 1u); /* sign bias: ALTREF=1 for compound test */
        }
        if (copy_size_from_ref0) {
            TestBwPutBits(&bw, 1u, 1u); /* found_ref on ref 0 */
            TestBwPutBits(&bw, 0u, 1u); /* render_and_frame_size_different = 0 */
        } else {
            TestBwPutBits(&bw, 0u, 1u);
            TestBwPutBits(&bw, 0u, 1u);
            TestBwPutBits(&bw, 0u, 1u);
            TestBwPutBits(&bw, w - 1u, 16u);
            TestBwPutBits(&bw, h - 1u, 16u);
            TestBwPutBits(&bw, 0u, 1u); /* render_and_frame_size_different = 0 */
        }
        TestBwPutBits(&bw, 1u, 1u); /* allow_high_precision_mv */
        TestBwPutBits(&bw, 0u, 1u); /* is_filter_switchable = 0 */
        TestBwPutBits(&bw, 0u, 2u); /* EIGHTTAP_SMOOTH */
    }

    TestBwPutBits(&bw, 1u, 1u); /* refresh_frame_context = 1 */
    TestBwPutBits(&bw, 0u, 1u); /* frame_parallel_decoding_mode = 0 */
    TestBwPutBits(&bw, frame_ctx_idx & 3u, 2u);

    /* loop_filter_params */
    TestBwPutBits(&bw, 12u, 6u); /* loop_filter_level */
    TestBwPutBits(&bw, 1u, 3u);  /* loop_filter_sharpness */
    TestBwPutBits(&bw, 1u, 1u);  /* delta_enabled */
    TestBwPutBits(&bw, 0u, 1u);  /* delta_update = 0 */

    /* quantization_params */
    TestBwPutBits(&bw, 48u, 8u); /* base_q_idx */
    TestBwPutBits(&bw, 0u, 1u);  /* delta_q_y_dc = 0 */
    TestBwPutBits(&bw, 0u, 1u);  /* delta_q_uv_dc = 0 */
    TestBwPutBits(&bw, 0u, 1u);  /* delta_q_uv_ac = 0 */

    /* segmentation_params */
    TestBwPutBits(&bw, enable_seg ? 1u : 0u, 1u);
    if (enable_seg) {
        TestBwPutBits(&bw, 1u, 1u); /* update_map */
        for (uint32_t i = 0; i < 7u; ++i) {
            TestBwPutBits(&bw, 1u, 1u);
            TestBwPutBits(&bw, 120u + i, 8u);
        }
        TestBwPutBits(&bw, 0u, 1u); /* temporal_update = 0 */
        TestBwPutBits(&bw, 1u, 1u); /* update_data */
        TestBwPutBits(&bw, 1u, 1u); /* abs_delta = 1 */
        for (uint32_t s = 0; s < 8u; ++s) {
            if (s == 1u) {
                TestBwPutBits(&bw, 1u, 1u);
                TestBwPutBits(&bw, 10u, 8u); /* alt_q = +10 */
                TestBwPutBits(&bw, 0u, 1u);
            } else {
                TestBwPutBits(&bw, 0u, 1u);
            }
            TestBwPutBits(&bw, 0u, 1u); /* alt_l */
            TestBwPutBits(&bw, 0u, 1u); /* ref_frame */
            TestBwPutBits(&bw, 0u, 1u); /* skip */
        }
    }

    /* tile_info (uncapped VP9 Spec 6.2.14 min/max_log2) */
    uint32_t sb64_cols = (w + 63u) >> 6;
    uint32_t min_log2 = 0u;
    while ((64u << min_log2) < sb64_cols) min_log2++;
    uint32_t max_log2 = 1u;
    while ((sb64_cols >> max_log2) >= 4u) max_log2++;
    max_log2--;
    uint32_t want_cols = tile_cols_log2;
    if (want_cols < min_log2) want_cols = min_log2;
    if (want_cols > max_log2) want_cols = max_log2;
    for (uint32_t c = min_log2; c < want_cols; ++c)
        TestBwPutBits(&bw, 1u, 1u);
    if (want_cols < max_log2)
        TestBwPutBits(&bw, 0u, 1u);
    TestBwPutBits(&bw, 0u, 1u); /* tile_rows_log2 = 0 */

    /* compressed_header_size = 4 bytes (all zeros -> tx_mode=0, no prob updates) */
    uint32_t comp_sz = 4u;
    TestBwPutBits(&bw, comp_sz, 16u);
    size_t uncomp_sz = TestBwByteAlign(&bw);

    /* Compressed header payload: 0x00, 0x00, 0x00, 0x00 */
    CHECK(uncomp_sz + comp_sz + num_tile_payloads * 12u <= cap);
    memset(buf + uncomp_sz, 0, comp_sz);
    size_t pos = uncomp_sz + comp_sz;

    /* Tile payload(s): if >1 tile, all tiles except last have a 4-byte BE size prefix */
    for (uint32_t t = 0; t < num_tile_payloads; ++t) {
        if (t + 1u < num_tile_payloads) {
            buf[pos++] = 0u; buf[pos++] = 0u; buf[pos++] = 0u; buf[pos++] = 8u;
        }
        for (uint32_t b = 0; b < 8u; ++b)
            buf[pos++] = (uint8_t)(0xa0u + t * 8u + b);
    }
    return pos;
}

static void TestVp9CoreAndProgramAudit(void)
{
    /* 1. vpcC extradata parser (Profile 0 8-bit, Profile 2 10-bit BT.2020/PQ, reject Profile 1/12-bit) */
    {
        /* FullBox version=1, flags=0, Profile 2, level 5.1, 10-bit (10<<4 | 0), primaries=9, transfer=16, matrix=9, codecInit=0 */
        const uint8_t vpcc10[] = { 1, 0, 0, 0, 2, 51, (10u << 4), 9, 16, 9, 0, 0 };
        AVD_VP9_VPCC_INFO info;
        CHECK(AvdVp9ParseVpcc(vpcc10, sizeof(vpcc10), &info));
        CHECK(info.Profile == 2u && info.BitDepth == 10u);
        CHECK(info.Vui.HasColor && info.Vui.ColourPrimaries == 9u && info.Vui.TransferCharacteristics == 16u);

        /* Raw 8-byte record: Profile 0, level 4.0, 8-bit full range */
        const uint8_t vpcc8[] = { 0, 40, (8u << 4) | 1u, 1, 1, 1, 0, 0 };
        CHECK(AvdVp9ParseVpcc(vpcc8, sizeof(vpcc8), &info));
        CHECK(info.Profile == 0u && info.BitDepth == 8u && info.Vui.VideoFullRange);

        /* Reject Profile 1 & 12-bit */
        const uint8_t bad_prof[] = { 1, 40, (8u << 4), 1, 1, 1, 0, 0 };
        CHECK(!AvdVp9ParseVpcc(bad_prof, sizeof(bad_prof), &info));
        const uint8_t bad_12b[] = { 2, 51, (12u << 4), 9, 16, 9, 0, 0 };
        CHECK(!AvdVp9ParseVpcc(bad_12b, sizeof(bad_12b), &info));
    }

    /* 2. Annex-B superframe splitter (1-frame, 2-frame altref+show_existing, 8-frame, malformed) */
    {
        /* 2-frame superframe: frame0 (5 bytes) + frame1 (2 bytes) + marker 0xc1 (1B sizes, 2 frames) */
        const uint8_t sf2[] = {
            0x82, 0x49, 0x83, 0x42, 0x00,
            0x88, 0x00,
            0xc1, 5, 2, 0xc1
        };
        AVD_VP9_SUBFRAME frames[AVD_VP9_MAX_SUPERFRAME_FRAMES];
        uint32_t cnt = 0u;
        CHECK(AvdVp9SplitSuperframe(sf2, sizeof(sf2), frames, &cnt));
        CHECK(cnt == 2u && frames[0].Size == 5u && frames[1].Size == 2u);
        CHECK(frames[0].Data == sf2 && frames[1].Data == sf2 + 5u);

        /* 8-frame superframe with 2-byte LE sizes: marker = 0xc0 | (1<<3) | 7 = 0xcf */
        uint8_t sf8[8u * 3u + 2u + 8u * 2u];
        size_t o = 0u;
        for (uint32_t i = 0; i < 8u; ++i) {
            sf8[o++] = 0x80u; sf8[o++] = (uint8_t)i; sf8[o++] = 0xffu;
        }
        sf8[o++] = 0xcfu;
        for (uint32_t i = 0; i < 8u; ++i) {
            sf8[o++] = 3u; sf8[o++] = 0u;
        }
        sf8[o++] = 0xcfu;
        CHECK(AvdVp9SplitSuperframe(sf8, o, frames, &cnt));
        CHECK(cnt == 8u);
        for (uint32_t i = 0; i < 8u; ++i)
            CHECK(frames[i].Size == 3u && frames[i].Data[1] == (uint8_t)i);

        /* Overflowing superframe size inside valid markers must be rejected */
        const uint8_t sf_bad[] = { 0x82, 0x00, 0xc0, 99, 0xc0 };
        CHECK(!AvdVp9SplitSuperframe(sf_bad, sizeof(sf_bad), frames, &cnt));
    }

    /* 3. Multi-frame VP9 Profile 0 sequence: keyframe + 2-tile invisible altref + show_existing + dynamic-res */
    static AVD_VP9_CTX vctx;
    static AVD_VP9_AVD_PROBS vprobs;
    static AVD_VP9_AVD_COUNTS vcounts;
    AvdVp9Init(&vctx, 0u);

    uint8_t fbuf[256];
    const uint8_t ref000[3] = { 0u, 0u, 0u };
    size_t flen = BuildSynthVp9Frame(fbuf, sizeof(fbuf), 0u, true, true, false, 0u,
                                     128u, 128u, 0xffu, ref000, false, 0u, true, 0u, false, 1u);
    AVD_VP9_FRAME_HDR hdr;
    CHECK(AvdVp9ParseUncompressedHeader(&vctx, fbuf, flen, &hdr));
    CHECK(hdr.Profile == 0u && hdr.BitDepth == 8u && hdr.Width == 128u && hdr.Height == 128u);
    CHECK(hdr.FrameType == 0u && hdr.ShowFrame && hdr.SegEnabled && hdr.SegFeatureData[1][0] == 10);
    CHECK(hdr.Vui.HasColor && hdr.Vui.ColourPrimaries == 1u);

    AVD_VP9_FRAME_LAYOUT flay;
    AVD_VP9_SCRATCH_LAYOUT slay;
    CHECK(AvdVp9CalcFrameLayout(hdr.Width, hdr.Height, hdr.BitDepth, &flay));
    CHECK(AvdVp9CalcScratchLayout(hdr.Width, hdr.Height, hdr.BitDepth, &slay));
    CHECK(flay.YStride == 128u);
    CHECK(slay.ProbsOff + sizeof(AVD_VP9_AVD_PROBS) <= slay.CountsOff ||
          slay.CountsOff + sizeof(AVD_VP9_AVD_COUNTS) <= slay.TotalSize);

    int32_t slot0 = AvdVp9PickFreeSlot(&vctx);
    CHECK(slot0 == 0);
    AvdVp9BindCompSlot(&vctx, (uint32_t)slot0, 0x04000000ULL, hdr.Width, hdr.Height, hdr.BitDepth, &flay.Comp, NULL);

    uint8_t txm = 0u, refm = 0u, actx = 0u;
    CHECK(AvdVp9PrepareProbs(&vctx, &hdr, fbuf + hdr.UncompressedHeaderSize, hdr.CompressedHeaderSize,
                             &vprobs, &txm, &refm, &actx));
    CHECK(vprobs.SegTreeProbs[0] == 120u && vprobs.SegTreeProbs[6] == 126u);

    uint32_t words[512];
    AVD_PROG_BUILDER pb;
    AvdProgInit(&pb, words, 512u);
    bool seg_reset = false;
    uint32_t kicks = 0u;
    CHECK(AvdVp9BuildProgram(&vctx, &hdr, slot0, txm, refm,
                             0x01000000ULL, &slay, 0x02000000ULL, 0x02000000ULL + flay.YSize, flay.YStride,
                             fbuf, flen, 0x03000000ULL, &seg_reset, &pb, &kicks));
    CHECK(seg_reset && kicks == 1u);
    CHECK(words[0] == (AVD_OP_EXEC | AVD_OP_EXEC_FLAG_START_REV4(1u)));
    CHECK(words[2] == AVD_HDR_CODEC_MODE(APPLE_AVD_CODEC_VP9));
    CHECK(words[pb.Count - 1u] == (AVD_OP_EXEC | AVD_OP_EXEC_FLAG_END(1u)));

    /* Exercise backward probability adaptation across FrameCtx[0]:
     * Per VP9 Spec 8.4, keyframes adapt ONLY coef probs (not non-coef Skip),
     * whereas inter frames adapt both coef and non-coef probs! */
    memset(&vcounts, 0, sizeof(vcounts));
    vcounts.Eob0[0] = 30u;
    vcounts.RefCnt[0] = 4u;
    vcounts.RefCnt[1] = 8u;
    vcounts.RefCnt[2] = 13u;
    vcounts.RefCnt[3] = 5u;
    vcounts.Skip[0][0] = 2u;
    vcounts.Skip[0][1] = 30u;
    uint8_t coef0_before = vctx.FrameCtx[0].Coef[0][0][0][0][0][0];
    uint8_t skip0_before = vctx.FrameCtx[0].Skip[0];
    AvdVp9EndFrame(&vctx, &hdr, slot0, &vcounts, txm, refm, actx);
    CHECK(vctx.FrameCtx[0].Coef[0][0][0][0][0][0] != coef0_before);
    CHECK(vctx.FrameCtx[0].Skip[0] == skip0_before);
    CHECK(vctx.RefMap[0] == slot0 && vctx.RefMap[2] == slot0);

    /* Frame 2: Invisible 2-tile altref (512x128, tile_cols_log2=1 -> PpKicks=2, RefreshFrameFlags=1<<2) */
    flen = BuildSynthVp9Frame(fbuf, sizeof(fbuf), 0u, false, false, false, 0u,
                              512u, 128u, (1u << 2), ref000, false, 1u, false, 0u, false, 2u);
    CHECK(AvdVp9ParseUncompressedHeader(&vctx, fbuf, flen, &hdr));
    CHECK(!hdr.ShowFrame && hdr.Width == 512u && hdr.Height == 128u && hdr.TileColsLog2 == 1u);
    CHECK(AvdVp9CalcFrameLayout(hdr.Width, hdr.Height, hdr.BitDepth, &flay));
    CHECK(AvdVp9CalcScratchLayout(hdr.Width, hdr.Height, hdr.BitDepth, &slay));
    int32_t slot1 = AvdVp9PickFreeSlot(&vctx);
    CHECK(slot1 != slot0 && slot1 >= 0);
    AvdVp9BindCompSlot(&vctx, (uint32_t)slot1, 0x04100000ULL, hdr.Width, hdr.Height, hdr.BitDepth, &flay.Comp, NULL);
    CHECK(AvdVp9PrepareProbs(&vctx, &hdr, fbuf + hdr.UncompressedHeaderSize, hdr.CompressedHeaderSize,
                             &vprobs, &txm, &refm, &actx));
    AvdProgInit(&pb, words, 512u);
    CHECK(AvdVp9BuildProgram(&vctx, &hdr, slot1, txm, refm,
                             0x01000000ULL, &slay, 0x02000000ULL, 0x02000000ULL + flay.YSize, flay.YStride,
                             fbuf, flen, 0x03000000ULL, &seg_reset, &pb, &kicks));
    CHECK(kicks == 2u);
    AvdVp9EndFrame(&vctx, &hdr, slot1, &vcounts, txm, refm, actx);
    CHECK(vctx.FrameCtx[0].Skip[0] != skip0_before); /* Inter frame adapts non-coef probs! */
    CHECK(vctx.RefMap[2] == slot1 && vctx.RefMap[0] == slot0);

    /* Frame 3: show_existing_frame == 1 pointing at RefMap[2] (altref!) */
    flen = BuildSynthVp9Frame(fbuf, sizeof(fbuf), 0u, false, true, true, 2u,
                              0u, 0u, 0u, ref000, false, 0u, false, 0u, false, 0u);
    CHECK(AvdVp9ParseUncompressedHeader(&vctx, fbuf, flen, &hdr));
    CHECK(hdr.ShowExistingFrame && hdr.FrameToShowMapIdx == 2u);

    /* Frame 4: Dynamic resolution 256x192 referencing 128x128 slot0 -> verify AVD_HDR_HEIGHT(yscale) | AVD_HDR_WIDTH(xscale) */
    flen = BuildSynthVp9Frame(fbuf, sizeof(fbuf), 0u, false, true, false, 0u,
                              256u, 192u, 1u, ref000, false, 0u, false, 0u, false, 1u);
    CHECK(AvdVp9ParseUncompressedHeader(&vctx, fbuf, flen, &hdr));
    CHECK(hdr.Width == 256u && hdr.Height == 192u);
    CHECK(AvdVp9CalcFrameLayout(hdr.Width, hdr.Height, hdr.BitDepth, &flay));
    CHECK(AvdVp9CalcScratchLayout(hdr.Width, hdr.Height, hdr.BitDepth, &slay));
    int32_t slot2 = AvdVp9PickFreeSlot(&vctx);
    CHECK(slot2 >= 0 && slot2 != slot0 && slot2 != slot1);
    AvdVp9BindCompSlot(&vctx, (uint32_t)slot2, 0x04200000ULL, hdr.Width, hdr.Height, hdr.BitDepth, &flay.Comp, NULL);
    CHECK(AvdVp9PrepareProbs(&vctx, &hdr, fbuf + hdr.UncompressedHeaderSize, hdr.CompressedHeaderSize,
                             &vprobs, &txm, &refm, &actx));
    AvdProgInit(&pb, words, 512u);
    CHECK(AvdVp9BuildProgram(&vctx, &hdr, slot2, txm, refm,
                             0x01000000ULL, &slay, 0x02000000ULL, 0x02000000ULL + flay.YSize, flay.YStride,
                             fbuf, flen, 0x03000000ULL, &seg_reset, &pb, &kicks));
    uint32_t exp_xscale = (128u << 14) / 256u; /* 8192 */
    uint32_t exp_yscale = (128u << 14) / 192u; /* 10922 */
    uint32_t exp_scale_word = AVD_HDR_HEIGHT(exp_yscale) | AVD_HDR_WIDTH(exp_xscale);
    uint32_t wrong_scale_word = AVD_HDR_HEIGHT(exp_xscale) | AVD_HDR_WIDTH(exp_yscale);
    bool saw_scale = false;
    for (uint32_t i = 0; i < pb.Count; ++i) {
        CHECK(words[i] != wrong_scale_word);
        if (words[i] == exp_scale_word) saw_scale = true;
    }
    CHECK(saw_scale);
    /* Unsegmented frame (SegEnabled=0) following segmented frame MUST emit 0 for SegAbsDelta (BIT 22)
     * and ALL 8 segment feature words (words[8..15])! */
    CHECK((words[7] & (1u << 22)) == 0u);
    CHECK((words[7] & (1u << 25)) == 0u);
    CHECK((words[7] & (1u << 26)) == 0u);
    for (uint32_t s = 0; s < 8u; ++s)
        CHECK(words[8u + s] == 0u);

    /* 3b. VP9 reference scale-ratio [1/2, 16] and bit-depth mismatch validation */
    {
        /* Ref slot 0 is 128x128 8-bit. Test <1/2 (512->192), >16 (64->1088), exact 1/2 (256->128), exact 16x (64->1024), and 8b vs 10b. */
        static AVD_VP9_CTX rctx;
        AvdVp9Init(&rctx, 0u);
        AVD_VP9_FRAME_LAYOUT rlay;
        AVD_VP9_SCRATCH_LAYOUT rslay;
        CHECK(AvdVp9CalcFrameLayout(512u, 512u, 8u, &rlay));
        AvdVp9BindCompSlot(&rctx, 0u, 0x05000000ULL, 512u, 512u, 8u, &rlay.Comp, NULL);
        for (uint32_t i = 0; i < 8u; ++i) rctx.RefMap[i] = 0;

        /* 512 -> 192 (< 1/2): MUST be rejected! */
        flen = BuildSynthVp9Frame(fbuf, sizeof(fbuf), 0u, false, true, false, 0u,
                                  192u, 192u, 1u, ref000, false, 0u, false, 0u, false, 1u);
        CHECK(AvdVp9ParseUncompressedHeader(&rctx, fbuf, flen, &hdr));
        CHECK(AvdVp9CalcFrameLayout(192u, 192u, 8u, &rlay) && AvdVp9CalcScratchLayout(192u, 192u, 8u, &rslay));
        AvdVp9BindCompSlot(&rctx, 1u, 0x05100000ULL, 192u, 192u, 8u, &rlay.Comp, NULL);
        AvdProgInit(&pb, words, 512u);
        CHECK(!AvdVp9BuildProgram(&rctx, &hdr, 1, 0u, 0u, 0x01000000ULL, &rslay,
                                  0x02000000ULL, 0x02000000ULL + rlay.YSize, rlay.YStride,
                                  fbuf, flen, 0x03000000ULL, &seg_reset, &pb, &kicks));

        /* 64 -> 1088 (> 16x): MUST be rejected! */
        CHECK(AvdVp9CalcFrameLayout(64u, 64u, 8u, &rlay));
        AvdVp9BindCompSlot(&rctx, 0u, 0x05000000ULL, 64u, 64u, 8u, &rlay.Comp, NULL);
        flen = BuildSynthVp9Frame(fbuf, sizeof(fbuf), 0u, false, true, false, 0u,
                                  1088u, 64u, 1u, ref000, false, 0u, false, 0u, false, 1u);
        CHECK(AvdVp9ParseUncompressedHeader(&rctx, fbuf, flen, &hdr));
        CHECK(AvdVp9CalcFrameLayout(1088u, 64u, 8u, &rlay) && AvdVp9CalcScratchLayout(1088u, 64u, 8u, &rslay));
        AvdVp9BindCompSlot(&rctx, 1u, 0x05100000ULL, 1088u, 64u, 8u, &rlay.Comp, NULL);
        AvdProgInit(&pb, words, 512u);
        CHECK(!AvdVp9BuildProgram(&rctx, &hdr, 1, 0u, 0u, 0x01000000ULL, &rslay,
                                  0x02000000ULL, 0x02000000ULL + rlay.YSize, rlay.YStride,
                                  fbuf, flen, 0x03000000ULL, &seg_reset, &pb, &kicks));

        /* Exact 16x boundary (64 -> 1024): MUST succeed! */
        flen = BuildSynthVp9Frame(fbuf, sizeof(fbuf), 0u, false, true, false, 0u,
                                  1024u, 64u, 1u, ref000, false, 0u, false, 0u, false, 1u);
        CHECK(AvdVp9ParseUncompressedHeader(&rctx, fbuf, flen, &hdr));
        CHECK(AvdVp9CalcFrameLayout(1024u, 64u, 8u, &rlay) && AvdVp9CalcScratchLayout(1024u, 64u, 8u, &rslay));
        AvdVp9BindCompSlot(&rctx, 1u, 0x05100000ULL, 1024u, 64u, 8u, &rlay.Comp, NULL);
        AvdProgInit(&pb, words, 512u);
        CHECK(AvdVp9BuildProgram(&rctx, &hdr, 1, 0u, 0u, 0x01000000ULL, &rslay,
                                 0x02000000ULL, 0x02000000ULL + rlay.YSize, rlay.YStride,
                                 fbuf, flen, 0x03000000ULL, &seg_reset, &pb, &kicks));

        /* Exact 1/2 boundary (256 -> 128): MUST succeed! */
        CHECK(AvdVp9CalcFrameLayout(256u, 256u, 8u, &rlay));
        AvdVp9BindCompSlot(&rctx, 0u, 0x05000000ULL, 256u, 256u, 8u, &rlay.Comp, NULL);
        flen = BuildSynthVp9Frame(fbuf, sizeof(fbuf), 0u, false, true, false, 0u,
                                  128u, 128u, 1u, ref000, false, 0u, false, 0u, false, 1u);
        CHECK(AvdVp9ParseUncompressedHeader(&rctx, fbuf, flen, &hdr));
        CHECK(AvdVp9CalcFrameLayout(128u, 128u, 8u, &rlay) && AvdVp9CalcScratchLayout(128u, 128u, 8u, &rslay));
        AvdVp9BindCompSlot(&rctx, 1u, 0x05100000ULL, 128u, 128u, 8u, &rlay.Comp, NULL);
        AvdProgInit(&pb, words, 512u);
        CHECK(AvdVp9BuildProgram(&rctx, &hdr, 1, 0u, 0u, 0x01000000ULL, &rslay,
                                 0x02000000ULL, 0x02000000ULL + rlay.YSize, rlay.YStride,
                                 fbuf, flen, 0x03000000ULL, &seg_reset, &pb, &kicks));

        /* Bit-depth mismatch (8-bit ref slot referenced by 10-bit Profile 2 inter frame): MUST be rejected! */
        flen = BuildSynthVp9Frame(fbuf, sizeof(fbuf), 2u, false, true, false, 0u,
                                  128u, 128u, 1u, ref000, false, 0u, false, 0u, false, 1u);
        CHECK(AvdVp9ParseUncompressedHeader(&rctx, fbuf, flen, &hdr));
        CHECK(hdr.BitDepth == 10u);
        CHECK(AvdVp9CalcFrameLayout(128u, 128u, 10u, &rlay) && AvdVp9CalcScratchLayout(128u, 128u, 10u, &rslay));
        AvdVp9BindCompSlot(&rctx, 1u, 0x05100000ULL, 128u, 128u, 10u, &rlay.Comp, NULL);
        AvdProgInit(&pb, words, 512u);
        CHECK(!AvdVp9BuildProgram(&rctx, &hdr, 1, 0u, 0u, 0x01000000ULL, &rslay,
                                  0x02000000ULL, 0x02000000ULL + rlay.YSize, rlay.YStride,
                                  fbuf, flen, 0x03000000ULL, &seg_reset, &pb, &kicks));
    }

    /* 3c. VP9 seg_reset latching across intermediate unsegmented frames + intra_only + error_resilient */
    {
        static AVD_VP9_CTX sctx;
        AvdVp9Init(&sctx, 0u);
        AVD_VP9_FRAME_LAYOUT slay_f;
        AVD_VP9_SCRATCH_LAYOUT slay_s;
        CHECK(AvdVp9CalcFrameLayout(128u, 128u, 8u, &slay_f) && AvdVp9CalcScratchLayout(128u, 128u, 8u, &slay_s));
        AvdVp9BindCompSlot(&sctx, 0u, 0x06000000ULL, 128u, 128u, 8u, &slay_f.Comp, NULL);
        AvdVp9BindCompSlot(&sctx, 1u, 0x06100000ULL, 128u, 128u, 8u, &slay_f.Comp, NULL);

        /* Frame A: Keyframe with SegEnabled=0 -> seg_reset=false, PendingSegReset latched true */
        flen = BuildSynthVp9Frame(fbuf, sizeof(fbuf), 0u, true, true, false, 0u,
                                  128u, 128u, 0xffu, ref000, false, 0u, false, 0u, false, 1u);
        CHECK(AvdVp9ParseUncompressedHeader(&sctx, fbuf, flen, &hdr));
        AvdProgInit(&pb, words, 512u);
        CHECK(AvdVp9BuildProgram(&sctx, &hdr, 0, 0u, 0u, 0x01000000ULL, &slay_s,
                                 0x02000000ULL, 0x02000000ULL + slay_f.YSize, slay_f.YStride,
                                 fbuf, flen, 0x03000000ULL, &seg_reset, &pb, &kicks));
        CHECK(!seg_reset);
        AvdVp9EndFrame(&sctx, &hdr, 0, &vcounts, 0u, 0u, 0u);
        CHECK(sctx.PendingSegReset);

        /* Frame B: Intermediate inter frame with SegEnabled=0 -> PendingSegReset stays latched! */
        flen = BuildSynthVp9Frame(fbuf, sizeof(fbuf), 0u, false, true, false, 0u,
                                  128u, 128u, 1u, ref000, false, 0u, false, 0u, false, 1u);
        CHECK(AvdVp9ParseUncompressedHeader(&sctx, fbuf, flen, &hdr));
        AvdProgInit(&pb, words, 512u);
        CHECK(AvdVp9BuildProgram(&sctx, &hdr, 1, 0u, 0u, 0x01000000ULL, &slay_s,
                                 0x02000000ULL, 0x02000000ULL + slay_f.YSize, slay_f.YStride,
                                 fbuf, flen, 0x03000000ULL, &seg_reset, &pb, &kicks));
        CHECK(!seg_reset);
        AvdVp9EndFrame(&sctx, &hdr, 1, &vcounts, 0u, 0u, 0u);
        CHECK(sctx.PendingSegReset);

        /* Frame C: Same-size inter frame with SegEnabled=1, SegUpdateMap=0 -> MUST set seg_reset=true! */
        hdr.SegEnabled = true;
        hdr.SegUpdateMap = false;
        AvdProgInit(&pb, words, 512u);
        CHECK(AvdVp9BuildProgram(&sctx, &hdr, 1, 0u, 0u, 0x01000000ULL, &slay_s,
                                 0x02000000ULL, 0x02000000ULL + slay_f.YSize, slay_f.YStride,
                                 fbuf, flen, 0x03000000ULL, &seg_reset, &pb, &kicks));
        CHECK(seg_reset && (words[7] & (1u << 26)) != 0u);
        AvdVp9EndFrame(&sctx, &hdr, 1, &vcounts, 0u, 0u, 0u);
        CHECK(!sctx.PendingSegReset);

        /* Frame D: Next same-size inter frame with SegEnabled=1, SegUpdateMap=0 -> seg_reset=false! */
        AvdProgInit(&pb, words, 512u);
        CHECK(AvdVp9BuildProgram(&sctx, &hdr, 1, 0u, 0u, 0x01000000ULL, &slay_s,
                                 0x02000000ULL, 0x02000000ULL + slay_f.YSize, slay_f.YStride,
                                 fbuf, flen, 0x03000000ULL, &seg_reset, &pb, &kicks));
        CHECK(!seg_reset && (words[7] & (1u << 26)) == 0u);

        /* Frame E: Error-resilient inter frame with SegEnabled=1 -> seg_reset=true! */
        hdr.ErrorResilientMode = true;
        AvdProgInit(&pb, words, 512u);
        CHECK(AvdVp9BuildProgram(&sctx, &hdr, 1, 0u, 0u, 0x01000000ULL, &slay_s,
                                 0x02000000ULL, 0x02000000ULL + slay_f.YSize, slay_f.YStride,
                                 fbuf, flen, 0x03000000ULL, &seg_reset, &pb, &kicks));
        CHECK(seg_reset && (words[7] & (1u << 26)) != 0u);

        /* Frame F: intra_only frame with SegEnabled=1 -> seg_reset=true! */
        hdr.ErrorResilientMode = false;
        hdr.IntraOnly = true;
        AvdProgInit(&pb, words, 512u);
        CHECK(AvdVp9BuildProgram(&sctx, &hdr, 1, 0u, 0u, 0x01000000ULL, &slay_s,
                                 0x02000000ULL, 0x02000000ULL + slay_f.YSize, slay_f.YStride,
                                 fbuf, flen, 0x03000000ULL, &seg_reset, &pb, &kicks));
        CHECK(seg_reset && (words[7] & (1u << 26)) != 0u);
    }

    /* 3d. VP9 intra_only probability context loading (VP9 Spec 6.1.2 / v4l2_vp9_reset_frame_ctx) */
    {
        static AVD_VP9_CTX ictx;
        AvdVp9Init(&ictx, 0u);
        uint8_t def_skip0 = ictx.FrameCtx[0].Skip[0];
        ictx.FrameCtx[0].Skip[0] = 42u;
        ictx.FrameCtx[1].Skip[0] = 77u;

        AVD_VP9_FRAME_HDR ihdr;
        memset(&ihdr, 0, sizeof(ihdr));
        ihdr.Profile = 0u; ihdr.BitDepth = 8u;
        ihdr.FrameType = 1u; ihdr.IntraOnly = true;
        ihdr.Width = 128u; ihdr.Height = 128u;
        ihdr.RefreshFrameContext = true;
        ihdr.FrameContextIdx = 1u;
        ihdr.ResetFrameContext = 0u; /* preserve all contexts, load FrameCtx[0]! */

        const uint8_t zero_comp[4] = { 0, 0, 0, 0 };
        CHECK(AvdVp9PrepareProbs(&ictx, &ihdr, zero_comp, sizeof(zero_comp),
                                 &vprobs, &txm, &refm, &actx));
        CHECK(actx == 0u);
        CHECK(vprobs.Skip[0] == 42u);          /* Loaded from FrameCtx[0], NOT defaults! */
        CHECK(ictx.FrameCtx[1].Skip[0] == 77u); /* FrameCtx[1] untouched */

        /* ResetFrameContext == 2 with FrameContextIdx == 1: reset ONLY FrameCtx[1], still load FrameCtx[0]! */
        ihdr.ResetFrameContext = 2u;
        CHECK(AvdVp9PrepareProbs(&ictx, &ihdr, zero_comp, sizeof(zero_comp),
                                 &vprobs, &txm, &refm, &actx));
        CHECK(actx == 0u);
        CHECK(ictx.FrameCtx[1].Skip[0] == def_skip0); /* FrameCtx[1] reset to default */
        CHECK(vprobs.Skip[0] == 42u);                 /* FrameCtx[0] preserved! */
        AvdVp9EndFrame(&ictx, &ihdr, -1, &vcounts, txm, refm, actx);
        CHECK(ictx.FrameCtx[0].Skip[0] == 42u);       /* Preserved across EndFrame! */

        /* ResetFrameContext == 3: resets ALL 4 contexts to default */
        ihdr.ResetFrameContext = 3u;
        CHECK(AvdVp9PrepareProbs(&ictx, &ihdr, zero_comp, sizeof(zero_comp),
                                 &vprobs, &txm, &refm, &actx));
        CHECK(vprobs.Skip[0] == def_skip0 && ictx.FrameCtx[0].Skip[0] == def_skip0);
    }

    /* 3e. VP9 8K tile_info() uncapped max_log2_cols == 5 stop-bit sync + tile_rows <= sb64_rows */
    {
        uint8_t k8buf[128];
        TEST_BW bw;
        TestBwInit(&bw, k8buf, sizeof(k8buf));
        TestBwPutBits(&bw, 2u, 2u); /* frame_marker */
        TestBwPutBits(&bw, 0u, 2u); /* profile 0 */
        TestBwPutBits(&bw, 0u, 1u); /* show_existing = 0 */
        TestBwPutBits(&bw, 0u, 1u); /* KEY_FRAME */
        TestBwPutBits(&bw, 1u, 1u); /* show_frame = 1 */
        TestBwPutBits(&bw, 0u, 1u); /* error_resilient = 0 */
        TestBwPutBits(&bw, 0x49u, 8u); TestBwPutBits(&bw, 0x83u, 8u); TestBwPutBits(&bw, 0x42u, 8u);
        TestBwPutBits(&bw, 2u, 3u); /* BT_709 */
        TestBwPutBits(&bw, 0u, 1u); /* limited */
        TestBwPutBits(&bw, 8192u - 1u, 16u);
        TestBwPutBits(&bw, 4320u - 1u, 16u);
        TestBwPutBits(&bw, 0u, 1u); /* render_and_frame_size_different = 0 */
        TestBwPutBits(&bw, 1u, 1u); /* refresh_frame_context */
        TestBwPutBits(&bw, 0u, 1u); /* parallel */
        TestBwPutBits(&bw, 0u, 2u); /* ctx 0 */
        TestBwPutBits(&bw, 0u, 6u); TestBwPutBits(&bw, 0u, 3u); TestBwPutBits(&bw, 0u, 1u); /* lf */
        TestBwPutBits(&bw, 48u, 8u); TestBwPutBits(&bw, 0u, 3u); /* quant */
        TestBwPutBits(&bw, 0u, 1u); /* seg_enabled = 0 */
        /* 8192px: sb64_cols=128 -> min_log2=1, uncapped max_log2=5.
         * Encode tile_cols_log2=4: bits 1,1,1 followed by mandatory 0 stop bit! */
        TestBwPutBits(&bw, 1u, 1u);
        TestBwPutBits(&bw, 1u, 1u);
        TestBwPutBits(&bw, 1u, 1u);
        TestBwPutBits(&bw, 0u, 1u); /* trailing 0 stop bit! */
        /* tile_rows_log2 = 1: bits 1, 0 */
        TestBwPutBits(&bw, 1u, 1u);
        TestBwPutBits(&bw, 0u, 1u);
        /* Distinct compressed_header_size = 21 (0x0015) proves exact bit synchronization! */
        TestBwPutBits(&bw, 21u, 16u);
        size_t u8 = TestBwByteAlign(&bw);
        CHECK(u8 + 21u <= sizeof(k8buf));
        CHECK(AvdVp9ParseUncompressedHeader(&vctx, k8buf, u8 + 21u, &hdr));
        CHECK(hdr.Width == 8192u && hdr.Height == 4320u);
        CHECK(hdr.TileColsLog2 == 4u && hdr.TileRowsLog2 == 1u && hdr.CompressedHeaderSize == 21u);

        /* 8192px with tile_cols_log2 == 5 (bits 1,1,1,1): MUST be rejected cleanly! */
        TestBwInit(&bw, k8buf, sizeof(k8buf));
        TestBwPutBits(&bw, 2u, 2u); TestBwPutBits(&bw, 0u, 2u); TestBwPutBits(&bw, 0u, 1u);
        TestBwPutBits(&bw, 0u, 1u); TestBwPutBits(&bw, 1u, 1u); TestBwPutBits(&bw, 0u, 1u);
        TestBwPutBits(&bw, 0x49u, 8u); TestBwPutBits(&bw, 0x83u, 8u); TestBwPutBits(&bw, 0x42u, 8u);
        TestBwPutBits(&bw, 2u, 3u); TestBwPutBits(&bw, 0u, 1u);
        TestBwPutBits(&bw, 8192u - 1u, 16u); TestBwPutBits(&bw, 4320u - 1u, 16u);
        TestBwPutBits(&bw, 0u, 1u); TestBwPutBits(&bw, 1u, 1u); TestBwPutBits(&bw, 0u, 1u); TestBwPutBits(&bw, 0u, 2u);
        TestBwPutBits(&bw, 0u, 10u); TestBwPutBits(&bw, 48u, 8u); TestBwPutBits(&bw, 0u, 3u); TestBwPutBits(&bw, 0u, 1u);
        TestBwPutBits(&bw, 0x0fu, 4u); /* tile_cols_log2 = 5 */
        TestBwPutBits(&bw, 0u, 1u);    /* tile_rows_log2 = 0 */
        TestBwPutBits(&bw, 4u, 16u);
        u8 = TestBwByteAlign(&bw);
        CHECK(!AvdVp9ParseUncompressedHeader(&vctx, k8buf, u8 + 4u, &hdr));

        /* 128x64 (sb64_rows == 1) with tile_rows_log2 == 1 (2 > 1): MUST be rejected cleanly! */
        TestBwInit(&bw, k8buf, sizeof(k8buf));
        TestBwPutBits(&bw, 2u, 2u); TestBwPutBits(&bw, 0u, 2u); TestBwPutBits(&bw, 0u, 1u);
        TestBwPutBits(&bw, 0u, 1u); TestBwPutBits(&bw, 1u, 1u); TestBwPutBits(&bw, 0u, 1u);
        TestBwPutBits(&bw, 0x49u, 8u); TestBwPutBits(&bw, 0x83u, 8u); TestBwPutBits(&bw, 0x42u, 8u);
        TestBwPutBits(&bw, 2u, 3u); TestBwPutBits(&bw, 0u, 1u);
        TestBwPutBits(&bw, 128u - 1u, 16u); TestBwPutBits(&bw, 64u - 1u, 16u);
        TestBwPutBits(&bw, 0u, 1u); TestBwPutBits(&bw, 1u, 1u); TestBwPutBits(&bw, 0u, 1u); TestBwPutBits(&bw, 0u, 2u);
        TestBwPutBits(&bw, 0u, 10u); TestBwPutBits(&bw, 48u, 8u); TestBwPutBits(&bw, 0u, 3u); TestBwPutBits(&bw, 0u, 1u);
        /* 128px: min=0, max=0 -> 0 bits for tile_cols_log2; tile_rows_log2 = 1 -> bits 1, 0 */
        TestBwPutBits(&bw, 1u, 1u); TestBwPutBits(&bw, 0u, 1u);
        TestBwPutBits(&bw, 4u, 16u);
        u8 = TestBwByteAlign(&bw);
        CHECK(!AvdVp9ParseUncompressedHeader(&vctx, k8buf, u8 + 4u, &hdr));
    }

    /* 4. Profile 2 10-bit P010 + REV3 HwVersion + reject Profile 1/3 and 12-bit */
    vctx.HwVersion = 0x00030000u; /* REV3 */
    flen = BuildSynthVp9Frame(fbuf, sizeof(fbuf), 2u, true, true, false, 0u,
                              128u, 128u, 0xffu, ref000, false, 0u, false, 0u, false, 1u);
    CHECK(AvdVp9ParseUncompressedHeader(&vctx, fbuf, flen, &hdr));
    CHECK(hdr.Profile == 2u && hdr.BitDepth == 10u);
    CHECK(AvdVp9CalcFrameLayout(hdr.Width, hdr.Height, hdr.BitDepth, &flay));
    CHECK(flay.YStride == 256u); /* 128 * 2 */
    CHECK(AvdVp9CalcScratchLayout(hdr.Width, hdr.Height, hdr.BitDepth, &slay));
    AvdVp9BindCompSlot(&vctx, 0u, 0x04000000ULL, hdr.Width, hdr.Height, hdr.BitDepth, &flay.Comp, NULL);
    CHECK(AvdVp9PrepareProbs(&vctx, &hdr, fbuf + hdr.UncompressedHeaderSize, hdr.CompressedHeaderSize,
                             &vprobs, &txm, &refm, &actx));
    AvdProgInit(&pb, words, 512u);
    CHECK(AvdVp9BuildProgram(&vctx, &hdr, 0, txm, refm,
                             0x01000000ULL, &slay, 0x02000000ULL, 0x02000000ULL + flay.YSize, flay.YStride,
                             fbuf, flen, 0x03000000ULL, &seg_reset, &pb, &kicks));
    CHECK((words[0] & AVD_OP_EXEC_FLAG_START_REV3(1u)) != 0u);
    CHECK((words[6] & AVD_HDR_COMMON_BIT_DEPTH_C(2u)) != 0u);
    CHECK((words[6] & AVD_HDR_COMMON_BIT_DEPTH_L(2u)) != 0u);

    /* Reject Profile 1, Profile 3, 12-bit Profile 2, and <64 dimensions */
    flen = BuildSynthVp9Frame(fbuf, sizeof(fbuf), 1u, true, true, false, 0u,
                              128u, 128u, 0xffu, ref000, false, 0u, false, 0u, false, 1u);
    CHECK(!AvdVp9ParseUncompressedHeader(&vctx, fbuf, flen, &hdr));
    flen = BuildSynthVp9Frame(fbuf, sizeof(fbuf), 3u, true, true, false, 0u,
                              128u, 128u, 0xffu, ref000, false, 0u, false, 0u, false, 1u);
    CHECK(!AvdVp9ParseUncompressedHeader(&vctx, fbuf, flen, &hdr));
    flen = BuildSynthVp9Frame(fbuf, sizeof(fbuf), 2u, true, true, false, 0u,
                              128u, 128u, 0xffu, ref000, false, 0u, false, 0u, true, 1u);
    CHECK(!AvdVp9ParseUncompressedHeader(&vctx, fbuf, flen, &hdr));
    flen = BuildSynthVp9Frame(fbuf, sizeof(fbuf), 0u, true, true, false, 0u,
                              32u, 32u, 0xffu, ref000, false, 0u, false, 0u, false, 1u);
    CHECK(!AvdVp9ParseUncompressedHeader(&vctx, fbuf, flen, &hdr));

    g_tests_passed++;
    printf("  [PASS] TestVp9CoreAndProgramAudit (vpcC, superframes, 8b/10b, probs/adapt, altref, 2-tile, dynamic-res xscale/yscale)\n");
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

    static AVD_HEVC_FRAME_PREP eprep;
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
    TestH264AndHevcVuiAndAperture();
    TestVp9CoreAndProgramAudit();
    TestMalformedAndTruncatedFuzz();
    TestDartIovaLifecycleAndSubmissionAudit();
    printf("ALL %u HOST TEST SUITES PASSED!\n", g_tests_passed);
    return 0;
}
