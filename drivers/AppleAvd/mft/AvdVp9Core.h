/* SPDX-License-Identifier: MIT */
/*
 * AvdVp9Core.h - Clean-room MIT C11 VP9 bitstream parser, Annex-B superframe
 * splitter, compressed-header boolean decoder, backward probability adaptation,
 * 8-slot reference DPB manager, and Apple AVD rev3/rev4 hardware instruction
 * builder (Profile 0 8-bit NV12 + Profile 2 10-bit P010).
 */
#ifndef AVD_VP9_CORE_H_
#define AVD_VP9_CORE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AvdInst.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AVD_VP9_MAX_SUPERFRAME_FRAMES 8u
#define AVD_VP9_NUM_REF_FRAMES        8u
#define AVD_VP9_MAX_DPB_SLOTS         9u /* 8 RefMap slots + 1 current decode target */
#define AVD_VP9_MAX_TILES             256u
#define AVD_VP9_MIN_CODED_DIM         64u

#define AVD_VP9_TX_ONLY_4X4           0u
#define AVD_VP9_TX_ALLOW_8X8          1u
#define AVD_VP9_TX_ALLOW_16X16        2u
#define AVD_VP9_TX_ALLOW_32X32        3u
#define AVD_VP9_TX_MODE_SELECT        4u

#define AVD_VP9_REF_SINGLE            0u
#define AVD_VP9_REF_COMPOUND          1u
#define AVD_VP9_REF_SELECT            2u

#define AVD_VP9_INTERP_EIGHTTAP       0u
#define AVD_VP9_INTERP_SMOOTH         1u
#define AVD_VP9_INTERP_SHARP          2u
#define AVD_VP9_INTERP_BILINEAR       3u
#define AVD_VP9_INTERP_SWITCHABLE     4u

#define AVD_VP9_SEG_FEAT_ALT_Q        0u
#define AVD_VP9_SEG_FEAT_ALT_L        1u
#define AVD_VP9_SEG_FEAT_REF_FRAME    2u
#define AVD_VP9_SEG_FEAT_SKIP         3u

/* Exact 1905-byte probability input DMA layout consumed by Apple AVD VP9 VP. */
typedef struct _AVD_VP9_AVD_PROBS {
    uint8_t SegTreeProbs[7];
    uint8_t SegPredProbs[3];
    uint8_t Tx8[2][1];
    uint8_t Tx16[2][2];
    uint8_t Tx32[2][3];
    /* Flattened [4][2][2][k=6][k == 0 ? 3 : 6][3] = 1584 bytes. */
    uint8_t Coef[1584];
    uint8_t Skip[3];
    uint8_t InterMode[7][3];
    uint8_t InterpFilter[4][2];
    uint8_t IsInter[4];
    uint8_t CompMode[5];
    uint8_t SingleRef[5][2];
    uint8_t CompRef[5];
    uint8_t YMode[4][9];
    uint8_t UvMode[10][9];
    uint8_t Partition[16][3];
    uint8_t MvJoint[3];
    struct {
        uint8_t Sign;
        uint8_t Classes[10];
        uint8_t Class0Bit;
        uint8_t Bits[10];
    } MvComp[2];
    struct {
        uint8_t Class0Fr[2][3];
        uint8_t Fr[3];
    } MvFr[2];
    struct {
        uint8_t Class0Hp;
        uint8_t Hp;
    } MvHp[2];
} AVD_VP9_AVD_PROBS;

/* Exact 12252-byte symbol count output DMA layout written by Apple AVD VP9 VP. */
typedef struct _AVD_VP9_AVD_COUNTS {
    uint32_t Padding;
    uint32_t Tx8p[2][2];
    uint32_t Tx16p[2][3];
    uint32_t Tx32p[2][4];
    /* Flattened [4][2][2][k=6][k == 0 ? 3 : 6] = 528 entries. */
    uint32_t Eob0[528];
    /* 528 * 4 entries: { coef_zero, coef_one, coef_more, eob_taken }. */
    uint32_t RefCnt[2112];
    uint32_t Skip[3][2];
    uint32_t MvMode[7][4];
    uint32_t Filter[4][3];
    uint32_t IntraInter[4][2];
    uint32_t Comp[5][2];
    uint32_t SingleRef[5][2][2];
    uint32_t CompRef[5][2];
    uint32_t YMode[4][10];
    uint32_t UvMode[10][10];
    uint32_t Partition[16][4];
    uint32_t MvJoint[4];
    struct {
        uint32_t Sign[2];
        uint32_t Classes[11];
        uint32_t Class0[2];
        uint32_t Bits[10][2];
    } MvComp[2];
    struct {
        uint32_t Class0Fr[2][4];
        uint32_t Fr[4];
    } MvFr[2];
    struct {
        uint32_t Class0Hp[2];
        uint32_t Hp[2];
    } MvHp[2];
} AVD_VP9_AVD_COUNTS;

#ifdef __cplusplus
static_assert(sizeof(AVD_VP9_AVD_PROBS) == 1905u, "AVD VP9 probs DMA layout must be 1905 bytes");
static_assert(sizeof(AVD_VP9_AVD_COUNTS) == 12252u, "AVD VP9 counts DMA layout must be 12252 bytes");
#else
_Static_assert(sizeof(AVD_VP9_AVD_PROBS) == 1905u, "AVD VP9 probs DMA layout must be 1905 bytes");
_Static_assert(sizeof(AVD_VP9_AVD_COUNTS) == 12252u, "AVD VP9 counts DMA layout must be 12252 bytes");
#endif

typedef struct _AVD_VP9_FRAME_CTX {
    uint8_t Tx8[2][1];
    uint8_t Tx16[2][2];
    uint8_t Tx32[2][3];
    uint8_t Coef[4][2][2][6][6][3];
    uint8_t Skip[3];
    uint8_t InterMode[7][3];
    uint8_t InterpFilter[4][2];
    uint8_t IsInter[4];
    uint8_t CompMode[5];
    uint8_t SingleRef[5][2];
    uint8_t CompRef[5];
    uint8_t YMode[4][9];
    uint8_t UvMode[10][9];
    uint8_t Partition[16][3];
    uint8_t MvJoint[3];
    uint8_t MvSign[2];
    uint8_t MvClasses[2][10];
    uint8_t MvClass0Bit[2];
    uint8_t MvBits[2][10];
    uint8_t MvClass0Fr[2][2][3];
    uint8_t MvFr[2][3];
    uint8_t MvClass0Hp[2];
    uint8_t MvHp[2];
} AVD_VP9_FRAME_CTX;

typedef struct _AVD_VP9_VPCC_INFO {
    uint8_t      Profile;
    uint8_t      Level;
    uint8_t      BitDepth;
    uint8_t      ChromaSubsampling;
    AVD_VUI_INFO Vui;
} AVD_VP9_VPCC_INFO;

typedef struct _AVD_VP9_SUBFRAME {
    const uint8_t *Data;
    size_t         Size;
} AVD_VP9_SUBFRAME;

typedef struct _AVD_VP9_FRAME_HDR {
    uint8_t      Profile;       /* 0 (8-bit 4:2:0) or 2 (10-bit 4:2:0) */
    uint8_t      BitDepth;      /* 8 or 10 */
    bool         ShowExistingFrame;
    uint8_t      FrameToShowMapIdx;
    uint8_t      FrameType;     /* 0 = KEY_FRAME, 1 = INTER_FRAME */
    bool         ShowFrame;
    bool         ErrorResilientMode;
    bool         IntraOnly;
    uint8_t      ResetFrameContext;
    uint8_t      RefreshFrameFlags;
    uint8_t      RefFrameIdx[3];      /* 0..7 for LAST, GOLDEN, ALTREF */
    uint8_t      RefFrameSignBias[4]; /* [1]=LAST, [2]=GOLDEN, [3]=ALTREF */
    uint32_t     Width;
    uint32_t     Height;
    uint32_t     RenderWidth;
    uint32_t     RenderHeight;
    bool         AllowHighPrecisionMv;
    uint8_t      InterpFilter;        /* AVD_VP9_INTERP_* */
    bool         RefreshFrameContext;
    bool         FrameParallelDecodingMode;
    uint8_t      FrameContextIdx;

    /* Loop filter (effective values after applying persistent deltas) */
    uint8_t      LoopFilterLevel;
    uint8_t      LoopFilterSharpness;
    bool         LoopFilterDeltaEnabled;
    int8_t       RefDeltas[4];
    int8_t       ModeDeltas[2];

    /* Quantization */
    uint8_t      BaseQIdx;
    int8_t       DeltaQYDc;
    int8_t       DeltaQUvDc;
    int8_t       DeltaQUvAc;

    /* Segmentation (effective values after applying persistent segment data) */
    bool         SegEnabled;
    bool         SegUpdateMap;
    bool         SegTemporalUpdate;
    bool         SegUpdateData;
    bool         SegAbsDelta;
    uint8_t      SegTreeProbs[7];
    uint8_t      SegPredProbs[3];
    uint8_t      SegFeatureMask[8];
    int16_t      SegFeatureData[8][4];

    /* Tiling */
    uint8_t      TileColsLog2;
    uint8_t      TileRowsLog2;

    /* Byte sizes inside the subframe */
    uint32_t     UncompressedHeaderSize;
    uint32_t     CompressedHeaderSize;

    AVD_VUI_INFO Vui;
} AVD_VP9_FRAME_HDR;

typedef struct _AVD_VP9_SCRATCH_LAYOUT {
    uint32_t AlignedWidth;
    uint32_t AlignedHeight;
    uint32_t BitDepth;
    uint32_t PipeStateOff;
    uint32_t ProbsOff;
    uint32_t CountsOff;
    uint32_t ColorOff[2];
    uint32_t SegOff;
    uint32_t SegSize;
    uint32_t IpAboveOff;
    uint32_t LfAboveOff;
    uint32_t LfLeftOff;
    uint32_t LfLeftInfoOff;
    uint32_t AzLeftOff;
    uint32_t AboveInfoOff;
    uint32_t TotalSize;
} AVD_VP9_SCRATCH_LAYOUT;

typedef struct _AVD_VP9_FRAME_LAYOUT {
    uint32_t        CodedWidth;
    uint32_t        CodedHeight;
    uint32_t        AlignedWidth;
    uint32_t        AlignedHeight;
    uint32_t        BitDepth;
    uint32_t        YStride;         /* align128(AlignedWidth * bpc) */
    uint32_t        YSize;
    uint32_t        UvSize;
    uint32_t        LinearBufSize;   /* 16 KiB aligned */
    AVD_COMP_LAYOUT Comp;
    uint32_t        CompSlotBufSize; /* 16 KiB aligned (Comp-only DPB slot) */
} AVD_VP9_FRAME_LAYOUT;

typedef struct _AVD_VP9_DPB_SLOT {
    bool            Valid;
    uint32_t        CodedWidth;
    uint32_t        CodedHeight;
    uint32_t        BitDepth;
    AVD_COMP_LAYOUT Comp;
    uint64_t        CompIova;
    void           *UserCookie;
} AVD_VP9_DPB_SLOT;

typedef struct _AVD_VP9_CTX {
    uint32_t          Quirks;
    uint32_t          HwVersion;
    AVD_VP9_FRAME_CTX FrameCtx[4];
    AVD_VP9_FRAME_CTX WorkProbs;
    bool              CtxInitialized;

    /* Persistent loop filter & segmentation state across frames */
    int8_t            PersistRefDeltas[4];
    int8_t            PersistModeDeltas[2];
    uint8_t           PersistSegTreeProbs[7];
    uint8_t           PersistSegPredProbs[3];
    bool              PersistSegAbsDelta;
    uint8_t           PersistSegFeatureMask[8];
    int16_t           PersistSegFeatureData[8][4];

    /* Previous frame tracking for temporal MV and segmentation reset */
    bool              LastValid;
    bool              LastKeyFrame;
    bool              LastIntraOnly;
    bool              LastShowFrame;
    bool              LastSegEnabled;
    bool              PendingSegReset;
    uint32_t          LastW;
    uint32_t          LastH;
    uint32_t          ColorIdx;
    uint32_t          LastColorIdx;

    /* 8 virtual VP9 reference slots mapped onto 9 decoupled Comp-only DPB slots */
    int32_t           RefMap[AVD_VP9_NUM_REF_FRAMES];
    AVD_VP9_DPB_SLOT  Dpb[AVD_VP9_MAX_DPB_SLOTS];
} AVD_VP9_CTX;

/* Lifecycle */
void AvdVp9Init(AVD_VP9_CTX *ctx, uint32_t quirks);
void AvdVp9ResetState(AVD_VP9_CTX *ctx);

/* Extradata & Annex-B superframe splitter */
bool AvdVp9ParseVpcc(const uint8_t *data, size_t size, AVD_VP9_VPCC_INFO *out);
bool AvdVp9SplitSuperframe(const uint8_t *data, size_t size,
                           AVD_VP9_SUBFRAME out_frames[AVD_VP9_MAX_SUPERFRAME_FRAMES],
                           uint32_t *out_count);

/* Uncompressed header parser (VP9 Spec Section 6.2) */
bool AvdVp9ParseUncompressedHeader(const AVD_VP9_CTX *ctx,
                                   const uint8_t *frame, size_t size,
                                   AVD_VP9_FRAME_HDR *out);

/* Buffer sizing helpers */
bool AvdVp9CalcFrameLayout(uint32_t width, uint32_t height, uint32_t bit_depth,
                           AVD_VP9_FRAME_LAYOUT *out);
bool AvdVp9CalcScratchLayout(uint32_t width, uint32_t height, uint32_t bit_depth,
                             AVD_VP9_SCRATCH_LAYOUT *out);

/* DPB slot allocation & binding (decoupled Comp-only slots) */
int32_t AvdVp9PickFreeSlot(const AVD_VP9_CTX *ctx);
bool    AvdVp9SlotIsReferenced(const AVD_VP9_CTX *ctx, int32_t slot);
void    AvdVp9BindCompSlot(AVD_VP9_CTX *ctx, uint32_t slot, uint64_t comp_iova,
                           uint32_t width, uint32_t height, uint32_t bit_depth,
                           const AVD_COMP_LAYOUT *comp, void *user_cookie);

/* Compressed header parser + 1905-byte hardware probability table packer */
bool AvdVp9PrepareProbs(AVD_VP9_CTX *ctx, const AVD_VP9_FRAME_HDR *hdr,
                        const uint8_t *comp_hdr, size_t comp_hdr_size,
                        AVD_VP9_AVD_PROBS *out_probs,
                        uint8_t *out_tx_mode, uint8_t *out_ref_mode,
                        uint8_t *out_active_ctx);

/* Hardware instruction stream builder (APPLE_AVD_CODEC_VP9) */
bool AvdVp9BuildProgram(const AVD_VP9_CTX *ctx, const AVD_VP9_FRAME_HDR *hdr,
                        int32_t curr_slot, uint8_t tx_mode, uint8_t ref_mode,
                        uint64_t scratch_iova, const AVD_VP9_SCRATCH_LAYOUT *slay,
                        uint64_t linear_y_iova, uint64_t linear_uv_iova, uint32_t linear_stride,
                        const uint8_t *frame_cpu, size_t frame_size, uint64_t frame_iova,
                        bool *out_seg_reset, AVD_PROG_BUILDER *pb, uint32_t *out_pp_kicks);

/* Commit backward probability adaptation, RefMap updates, and persistent header state */
void AvdVp9EndFrame(AVD_VP9_CTX *ctx, const AVD_VP9_FRAME_HDR *hdr, int32_t curr_slot,
                    const AVD_VP9_AVD_COUNTS *counts,
                    uint8_t tx_mode, uint8_t ref_mode, uint8_t active_ctx);

#ifdef __cplusplus
}
#endif

#endif /* AVD_VP9_CORE_H_ */
