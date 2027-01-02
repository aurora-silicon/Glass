/* SPDX-License-Identifier: MIT */
/*
 * AvdInst.h - Apple Silicon AVD (rev4/v5) hardware instruction stream opcodes,
 * tile-compression layout helpers, and bounds-checked program builder.
 *
 * Clean C11 header with zero WDK/OS dependencies for shared use by
 * AuroraVideoDecMft.dll (ARM64 Windows) and macOS ASan/UBSan host tests.
 */
#ifndef AVD_INST_H_
#define AVD_INST_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "../AppleAvdIoctl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- Instruction Stream Opcodes & Bitfields ---------------- */

#define AVD_OP_EXEC                     0x2b000000u
#define AVD_OP_EXEC_FIFO_MASK(v)        ((uint32_t)(v) & 0x0fu)
#define AVD_OP_EXEC_FIFO_IDX(v)         (((uint32_t)(v) & 0x0fu) << 4)
#define AVD_OP_EXEC_FLAG_START_REV3(v)  ((v) ? (1u << 8) : 0u)
#define AVD_OP_EXEC_FLAG_START_REV4(v)  ((v) ? (1u << 9) : 0u)
#define AVD_OP_EXEC_FLAG_END(v)         ((v) ? (1u << 10) : 0u)

#define AVD_OP_HDR                      0x2db00000u
#define AVD_OP_HDR_CONST                0x000002e0u
#define AVD_OP_HDR_FLAG_PACKED(v)       ((v) ? (1u << 10) : 0u)
#define AVD_OP_HDR_FLAG_DECOMP(v)       ((v) ? (1u << 12) : 0u)
#define AVD_OP_HDR_FLAG_INTRA(v)        ((v) ? (1u << 13) : 0u)
#define AVD_OP_HDR_FLAG_PIPE_STATE(v)   ((v) ? (1u << 19) : 0u)

#define AVD_OP_WEIGHTS_HDR              0x2dd00000u
#define AVD_OP_WEIGHTS_HDR_CHROMA(v)    ((uint32_t)(v) & 0x07u)
#define AVD_OP_WEIGHTS_HDR_LUMA(v)      (((uint32_t)(v) & 0x07u) << 3)
#define AVD_OP_WEIGHTS_HDR_FLAG0(v)     ((v) ? (1u << 6) : 0u)
#define AVD_OP_WEIGHTS_HDR_FLAG1(v)     ((v) ? (1u << 7) : 0u)

#define AVD_OP_WEIGHTS                  0x2de00000u
#define AVD_OP_WEIGHTS_WEIGHT(v)        ((uint32_t)(v) & 0x1ffu)
#define AVD_OP_WEIGHTS_INDEX(v)         (((uint32_t)(v) & 0x0fu) << 9)
#define AVD_OP_WEIGHTS_LIST_IDX(v)      (((uint32_t)(v) & 0x01u) << 13)
#define AVD_OP_WEIGHTS_IDENT(v)         (((uint32_t)(v) & 0x07u) << 14)

#define AVD_OP_OFFSETS                  0x2df00000u
#define AVD_OP_OFFSETS_OFFSET(v)        ((uint32_t)(v) & 0xffffu)

#define AVD_OP_CODED_DATA               0x2d800000u
#define AVD_OP_CODED_DATA_ADDR_BITS     13u
#define AVD_CODED_DATA_ADDR_BITS        (32u + AVD_OP_CODED_DATA_ADDR_BITS)
#define AVD_OP_CODED_DATA_ADDR(v)       ((uint32_t)(v) & 0x1fffu)
#define AVD_OP_CODED_DATA_FLAG0(v)      ((v) ? (1u << 13) : 0u)
#define AVD_OP_CODED_DATA_FLAG1(v)      ((v) ? (1u << 14) : 0u)
#define AVD_OP_CODED_DATA_TYPE(v)       (((uint32_t)(v) & 0x03u) << 13)
#define AVD_OP_CODED_DATA_BIT_OFF(v)    (((uint32_t)(v) & 0x0fu) << 15)

#define AVD_OP_SL_LOC                   0x2c000000u
#define AVD_OP_SL_LOC_X(v)              ((uint32_t)(v) & 0x0fffu)
#define AVD_OP_SL_LOC_Y(v)              (((uint32_t)(v) & 0x0fffu) << 12)

#define AVD_OP_SL_DIM_START             0x2a000000u
#define AVD_OP_SL_DIM_START_X(v)        ((uint32_t)(v) & 0x0fffu)
#define AVD_OP_SL_DIM_START_Y(v)        (((uint32_t)(v) & 0x0fffu) << 12)

#define AVD_SL_DIM_END_X(v)             ((uint32_t)(v) & 0x0fffu)
#define AVD_SL_DIM_END_Y(v)             (((uint32_t)(v) & 0x0fffu) << 12)
#define AVD_SL_DIM_END_COL(v)           (((uint32_t)(v) & 0x0fu) << 24)
#define AVD_SL_DIM_END_ROW(v)           (((uint32_t)(v) & 0x0fu) << 28)

#define AVD_OP_SL_REF                   0x2d000000u
#define AVD_OP_SL_REF_MAX_MERGE(v)      (((uint32_t)(v) & 0x07u) << 1)
#define AVD_OP_SL_REF_FLAG0(v)          ((v) ? (1u << 4) : 0u)
#define AVD_OP_SL_REF_FLAG_CABAC(v)     ((v) ? (1u << 5) : 0u)
#define AVD_OP_SL_REF_CABAC_IDC(v)      (((uint32_t)(v) & 0x03u) << 5)
#define AVD_OP_SL_REF_FLAG1(v)          ((v) ? (1u << 6) : 0u)
#define AVD_OP_SL_REF_NUM_L1(v)         (((uint32_t)(v) & 0x0fu) << 7)
#define AVD_OP_SL_REF_NUM_L0(v)         (((uint32_t)(v) & 0x0fu) << 11)
#define AVD_OP_SL_REF_FLAG2(v)          ((v) ? (1u << 15) : 0u)
#define AVD_OP_SL_REF_SLICE_P(v)        ((v) ? (1u << 16) : 0u)
#define AVD_OP_SL_REF_SLICE_I(v)        ((v) ? (1u << 17) : 0u)
#define AVD_OP_SL_REF_SLICE_B(v)        ((v) ? (1u << 18) : 0u)

#define AVD_OP_QP                       0x2d900000u
#define AVD_OP_QP_CR_OFF(v)             ((uint32_t)(v) & 0x1fu)
#define AVD_OP_QP_CB_OFF(v)             (((uint32_t)(v) & 0x1fu) << 5)
#define AVD_OP_QP_VAL(v)                (((uint32_t)(v) & 0xffu) << 10)

#define AVD_OP_DBLK                     0x2da00000u
#define AVD_OP_DBLK_FLAG_SAO_CHROMA(v)  ((v) ? (1u << 6) : 0u)
#define AVD_OP_DBLK_FLAG_SAO_LUMA(v)    ((v) ? (1u << 7) : 0u)
#define AVD_OP_DBLK_OFF0(v)             (((uint32_t)(v) & 0x0fu) << 8)
#define AVD_OP_DBLK_OFF1(v)             (((uint32_t)(v) & 0x0fu) << 12)
#define AVD_OP_DBLK_FLAG_EN(v)          ((v) ? (1u << 16) : 0u)
#define AVD_OP_DBLK_FLAG_FULL_EN(v)     ((v) ? (1u << 17) : 0u)
#define AVD_OP_DBLK_FLAG_TILES_EN(v)    ((v) ? (1u << 18) : 0u)
#define AVD_OP_DBLK_FLAG_PCM_EN(v)      ((v) ? (1u << 19) : 0u)

#define AVD_OP_REF                      0x2dc00000u
#define AVD_OP_REF_DBP_IDX(v)           ((uint32_t)(v) & 0x0fu)
#define AVD_OP_REF_LOOP_IDX(v)          (((uint32_t)(v) & 0x0fu) << 4)
#define AVD_OP_REF_LIST_IDX(v)          (((uint32_t)(v) & 0x0fu) << 8)

/* Header common words */
#define AVD_HDR_CODEC_MODE(v)           (((uint32_t)(v) & 0x1fu) << 24)
#define AVD_HDR_WIDTH(v)                ((uint32_t)(v) & 0xffffu)
#define AVD_HDR_HEIGHT(v)               (((uint32_t)(v) & 0xffffu) << 16)

#define AVD_HDR_FEAT_H264               10u
#define AVD_HDR_FEAT_PIPE_STATE_EN(v)   ((v) ? (3u << 4) : 0u)
#define AVD_HDR_FEAT_VP9                (1u << 17)
#define AVD_HDR_FEAT_H26X               (1u << 20)
#define AVD_HDR_FEAT_COMMON             (1u << 21)

#define AVD_HEVC_DMA_CONFIG             (1u << 26)

#define AVD_HDR_COMMON_FLAG0(v)         ((v) ? 1u : 0u)
#define AVD_HDR_COMMON_TR_INTRA(v)      (((uint32_t)(v) & 0x07u) << 1)
#define AVD_HDR_COMMON_TR_INTER(v)      (((uint32_t)(v) & 0x07u) << 4)
#define AVD_HDR_COMMON_LUMA_TBS(v)      (((uint32_t)(v) & 0x03u) << 7)
#define AVD_HDR_COMMON_MIN_LUMA_TBS(v)  (((uint32_t)(v) & 0x03u) << 9)
#define AVD_HDR_COMMON_LUMA_CBS(v)      (((uint32_t)(v) & 0x03u) << 11)
#define AVD_HDR_COMMON_MIN_LUMA_CBS(v)  (((uint32_t)(v) & 0x03u) << 13)
#define AVD_HDR_COMMON_BIT_DEPTH_L(v)   (((uint32_t)(v) & 0x0fu) << 15)
#define AVD_HDR_COMMON_BIT_DEPTH_C(v)   (((uint32_t)(v) & 0x1fu) << 19)
#define AVD_HDR_COMMON_CHROMA_FORMAT(v) (((uint32_t)(v) & 0x07u) << 24)

#define AVD_HDR_H26X_QP_OFFSET_CR(v)    ((uint32_t)(v) & 0x1fu)
#define AVD_HDR_H26X_QP_OFFSET_CB(v)    (((uint32_t)(v) & 0x1fu) << 5)

#define AVD_REF_NUM(v)                  (((uint32_t)(v) & 0x0fu) << 28)
#define AVD_REF_FLAG_CONST              (1u << 24)
#define AVD_REF_FLAG_LONG(v)            ((v) ? (1u << 17) : 0u)
#define AVD_REF_DELTA_POC(v)            ((uint32_t)(v) & 0x1ffffu)

/* Hardware dimension bounds (progressive 4:2:0, up to 8K 8192x4320) */
#define AVD_MIN_CODED_DIM               16u
#define AVD_MAX_CODED_WIDTH             8192u
#define AVD_MAX_CODED_HEIGHT            4320u
#define AVD_MAX_CODED_DIM               8192u

/* Hardware revision & readiness helpers (matching AppleAvd.sys / AuroraD3D11) */
static inline uint32_t AvdExecStartFlag(uint32_t hw_version)
{
    if (hw_version != 0u && (hw_version >> 16) < 4u)
        return AVD_OP_EXEC_FLAG_START_REV3(1u);
    return AVD_OP_EXEC_FLAG_START_REV4(1u);
}

static inline bool AvdCapsReady(const AVD_CAPS_OUT *caps)
{
    return caps != NULL && caps->Ready != 0u &&
           (caps->QfwActive != 0u || (caps->Quirks & APPLE_AVD_QUIRK_DIRECT_HOST) != 0u);
}

/* Parsed VUI / bitstream colorimetry, SAR, and timing metadata (ISO/IEC 23091-4 / H.273) */
typedef struct _AVD_VUI_INFO {
    bool     HasSar;
    uint32_t SarNum;
    uint32_t SarDen;
    bool     HasColor;
    bool     VideoFullRange;
    uint8_t  ColourPrimaries;
    uint8_t  TransferCharacteristics;
    uint8_t  MatrixCoeffs;
    bool     HasTiming;
    uint32_t FpsNum;
    uint32_t FpsDen;
} AVD_VUI_INFO;

/* ITU-T H.264 / H.265 Table E-1 sample aspect ratio lookup (aspect_ratio_idc 1..16). */
static inline bool AvdLookupSarIdc(uint32_t idc, uint32_t *out_num, uint32_t *out_den)
{
    static const uint16_t kSar[16][2] = {
        {   1u,  1u }, {  12u, 11u }, {  10u, 11u }, {  16u, 11u },
        {  40u, 33u }, {  24u, 11u }, {  20u, 11u }, {  32u, 11u },
        {  80u, 33u }, {  18u, 11u }, {  15u, 11u }, {  64u, 33u },
        { 160u, 99u }, {   4u,  3u }, {   3u,  2u }, {   2u,  1u },
    };
    if (idc < 1u || idc > 16u)
        return false;
    *out_num = kSar[idc - 1u][0];
    *out_den = kSar[idc - 1u][1];
    return true;
}

/* ---------------- Alignment & Compression Layout Helpers ---------------- */

static inline uint32_t AvdRoundUpPow2U32(uint32_t v)
{
    if (v <= 1u) return 1u;
    if (v > 0x80000000u) return 0x80000000u;
    v--;
    v |= v >> 1;
    v |= v >> 2;
    v |= v >> 4;
    v |= v >> 8;
    v |= v >> 16;
    return v + 1u;
}

static inline uint32_t AvdAlignUpU32(uint32_t v, uint32_t align)
{
    return (v + align - 1u) & ~(align - 1u);
}

static inline uint64_t AvdAlignUpU64(uint64_t v, uint64_t align)
{
    return (v + align - 1ULL) & ~(align - 1ULL);
}

typedef struct _AVD_COMP_LAYOUT {
    uint32_t Offsets[4]; /* [0]=Y_meta, [1]=Y_data(0), [2]=UV_meta, [3]=UV_data */
    uint32_t TotalSize;
} AVD_COMP_LAYOUT;

static inline void AvdCalcTileMeta(uint32_t w, uint32_t h, uint32_t bpb,
                                   uint32_t tile_dim, uint32_t meta_hdr_bytes,
                                   uint32_t *tile_out, uint32_t *meta_out)
{
    uint32_t tw = (w + tile_dim - 1u) / tile_dim;
    uint32_t th = (h + tile_dim - 1u) / tile_dim;
    uint32_t tb = tile_dim * tile_dim * ((bpb + 7u) / 8u);
    *tile_out = AvdAlignUpU32(tw * th * tb, 16u);
    uint32_t mw = AvdRoundUpPow2U32(tw);
    uint32_t mh = AvdRoundUpPow2U32(th);
    *meta_out = AvdAlignUpU32(mw * mh * meta_hdr_bytes, 16u);
}

/*
 * Computes Apple AVD 4:2:0 reference tile compression layout for 8-bit NV12
 * (bpb 8/16 -> 1024/512 B tiles) or 10-bit P010 (bpb 10/20 -> 2048/768 B tiles).
 * Matches avd-test.c fill_comp_420_8bit() identically for 8-bit.
 */
static inline void AvdCalcComp420(uint32_t w, uint32_t h, uint32_t bit_depth,
                                  AVD_COMP_LAYOUT *out)
{
    uint32_t y_bpb = (bit_depth > 8u) ? 10u : 8u;
    uint32_t uv_bpb = (bit_depth > 8u) ? 20u : 16u;
    uint32_t y = 0u, y_meta = 0u, uv = 0u, uv_meta = 0u;
    AvdCalcTileMeta(w, h, y_bpb, 32u, 32u, &y, &y_meta);
    AvdCalcTileMeta((w + 1u) / 2u, (h + 1u) / 2u, uv_bpb, 16u, 8u, &uv, &uv_meta);
    out->Offsets[0] = y;
    out->Offsets[1] = 0u;
    out->Offsets[2] = y + y_meta + uv;
    out->Offsets[3] = y + y_meta;
    out->TotalSize = y + y_meta + uv + uv_meta;
}

/* ---------------- Overflow-Checked Instruction Program Builder ---------------- */

typedef struct _AVD_PROG_BUILDER {
    uint32_t *Words;
    uint32_t  Capacity;
    uint32_t  Count;
    bool      Overflow;
} AVD_PROG_BUILDER;

static inline void AvdProgInit(AVD_PROG_BUILDER *pb, uint32_t *buf, uint32_t cap)
{
    pb->Words = buf;
    pb->Capacity = cap;
    pb->Count = 0u;
    pb->Overflow = false;
}

static inline void AvdProgPush(AVD_PROG_BUILDER *pb, uint32_t word)
{
    if (pb->Overflow || pb->Count >= pb->Capacity) {
        pb->Overflow = true;
        return;
    }
    pb->Words[pb->Count++] = word;
}

static inline void AvdProgPushAddr(AVD_PROG_BUILDER *pb, uint64_t addr)
{
    AvdProgPush(pb, (uint32_t)(addr & 0xffffffffu));
    AvdProgPush(pb, (uint32_t)(addr >> 32));
}

static inline void AvdProgPushComp(AVD_PROG_BUILDER *pb, uint64_t comp_iova,
                                   const uint32_t offsets[4])
{
    for (uint32_t i = 0; i < 4u; ++i) {
        uint64_t plane = comp_iova + (uint64_t)offsets[i];
        if (plane < comp_iova) {
            pb->Overflow = true;
            return;
        }
        AvdProgPushAddr(pb, plane);
    }
}

static inline void AvdProgPushCodedData(AVD_PROG_BUILDER *pb, uint64_t addr,
                                        uint32_t flags, uint32_t len)
{
    if ((addr >> AVD_CODED_DATA_ADDR_BITS) != 0ULL) {
        pb->Overflow = true;
        return;
    }
    AvdProgPush(pb, AVD_OP_CODED_DATA | flags | AVD_OP_CODED_DATA_ADDR((uint32_t)(addr >> 32)));
    AvdProgPush(pb, (uint32_t)(addr & 0xffffffffu));
    AvdProgPush(pb, len);
}

#ifdef __cplusplus
}
#endif

#endif /* AVD_INST_H_ */
