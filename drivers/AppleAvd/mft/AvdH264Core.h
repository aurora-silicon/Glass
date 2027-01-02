/* SPDX-License-Identifier: MIT */
/*
 * AvdH264Core.h - Portable MIT C11 H.264 (AVC) Annex-B / AVCC bitstream parser,
 * DPB reference-picture manager, and Apple AVD rev4/v5 hardware instruction-stream
 * builder.
 */
#ifndef AVD_H264_CORE_H_
#define AVD_H264_CORE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AvdBitReader.h"
#include "AvdInst.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AVD_H264_MAX_SPS          32u
#define AVD_H264_MAX_PPS          64u
#define AVD_H264_MAX_REFS         16u
#define AVD_H264_MAX_DPB_SLOTS    18u /* up to 16 refs + current + output slack */
#define AVD_H264_MAX_SLICES       64u
#define AVD_H264_MAX_MOD_OPS      32u
#define AVD_H264_MAX_MMCO_OPS     32u

#define AVD_H264_NAL_SLICE        1u
#define AVD_H264_NAL_SLICE_IDR    5u
#define AVD_H264_NAL_SEI          6u
#define AVD_H264_NAL_SPS          7u
#define AVD_H264_NAL_PPS          8u
#define AVD_H264_NAL_AUD          9u

#define AVD_H264_SLICE_P          0u
#define AVD_H264_SLICE_B          1u
#define AVD_H264_SLICE_I          2u

typedef struct _AVD_H264_SPS {
    bool     Valid;
    uint8_t  ProfileIdc;
    uint8_t  ConstraintFlags;
    uint8_t  LevelIdc;
    uint8_t  SpsId;
    uint8_t  ChromaFormatIdc;
    bool     SeparateColourPlaneFlag;
    uint8_t  BitDepthLumaMinus8;
    uint8_t  BitDepthChromaMinus8;
    bool     SeqScalingMatrixPresentFlag;
    uint16_t SeqScalingExplicitMask;
    uint8_t  SeqScalingList4x4[6][16];
    uint8_t  SeqScalingList8x8[6][64];
    uint8_t  Log2MaxFrameNumMinus4;
    uint8_t  PicOrderCntType;
    uint8_t  Log2MaxPicOrderCntLsbMinus4;
    bool     DeltaPicOrderAlwaysZeroFlag;
    int32_t  OffsetForNonRefPic;
    int32_t  OffsetForTopToBottomField;
    uint8_t  NumRefFramesInPocCycle;
    int32_t  OffsetForRefFrame[256];
    uint8_t  MaxNumRefFrames;
    bool     GapsInFrameNumAllowedFlag;
    uint32_t PicWidthInMbs;
    uint32_t PicHeightInMapUnits;
    bool     FrameMbsOnlyFlag;
    bool     MbAdaptiveFrameFieldFlag;
    bool     Direct8x8InferenceFlag;
    bool     FrameCroppingFlag;
    uint32_t CropLeft;
    uint32_t CropRight;
    uint32_t CropTop;
    uint32_t CropBottom;
    bool     HasReorderLimit;
    uint8_t  MaxNumReorderFrames;
    uint8_t  MaxDecFrameBuffering;

    /* Derived progressive frame geometry */
    uint32_t CodedWidth;
    uint32_t CodedHeight;
    uint32_t DisplayWidth;
    uint32_t DisplayHeight;
    AVD_VUI_INFO Vui;
} AVD_H264_SPS;

typedef struct _AVD_H264_PPS {
    bool     Valid;
    uint8_t  PpsId;
    uint8_t  SpsId;
    bool     EntropyCodingModeFlag;
    bool     BottomFieldPicOrderInFramePresentFlag;
    uint8_t  NumRefIdxL0DefaultActiveMinus1;
    uint8_t  NumRefIdxL1DefaultActiveMinus1;
    bool     WeightedPredFlag;
    uint8_t  WeightedBipredIdc;
    int8_t   PicInitQpMinus26;
    int8_t   PicInitQsMinus26;
    int8_t   ChromaQpIndexOffset;
    bool     DeblockingFilterControlPresentFlag;
    bool     ConstrainedIntraPredFlag;
    bool     RedundantPicCntPresentFlag;
    bool     Transform8x8ModeFlag;
    bool     PicScalingMatrixPresentFlag;
    uint16_t PicScalingPresentMask;
    uint8_t  PicScalingList4x4[6][16];
    uint8_t  PicScalingList8x8[6][64];
    int8_t   SecondChromaQpIndexOffset;
} AVD_H264_PPS;

typedef struct _AVD_H264_MOD_OP {
    uint8_t  Idc; /* 0, 1, 2 */
    uint32_t Val; /* abs_diff_pic_num_minus1 or long_term_pic_num */
} AVD_H264_MOD_OP;

typedef struct _AVD_H264_MMCO_OP {
    uint8_t  Op;  /* 1..6 */
    uint32_t Arg0;
    uint32_t Arg1;
} AVD_H264_MMCO_OP;

typedef struct _AVD_H264_SLICE_HDR {
    uint8_t  NalRefIdc;
    uint8_t  NalUnitType;
    bool     IsIdr;
    uint32_t FirstMbInSlice;
    uint8_t  SliceType; /* AVD_H264_SLICE_{P,B,I} */
    uint8_t  PpsId;
    uint32_t FrameNum;
    uint32_t IdrPicId;
    uint32_t PicOrderCntLsb;
    int32_t  DeltaPicOrderCntBottom;
    int32_t  DeltaPicOrderCnt[2];
    bool     DirectSpatialMbPredFlag;
    uint8_t  NumRefIdxL0ActiveMinus1;
    uint8_t  NumRefIdxL1ActiveMinus1;

    uint8_t         ModCountL0;
    AVD_H264_MOD_OP ModL0[AVD_H264_MAX_MOD_OPS];
    uint8_t         ModCountL1;
    AVD_H264_MOD_OP ModL1[AVD_H264_MAX_MOD_OPS];

    /* Explicit weighted prediction */
    bool     HasExplicitWeights;
    uint8_t  LumaLog2WeightDenom;
    uint8_t  ChromaLog2WeightDenom;
    uint8_t  LumaWeightFlag[2][AVD_H264_MAX_REFS];
    int16_t  LumaWeight[2][AVD_H264_MAX_REFS];
    int16_t  LumaOffset[2][AVD_H264_MAX_REFS];
    uint8_t  ChromaWeightFlag[2][AVD_H264_MAX_REFS];
    int16_t  ChromaWeight[2][AVD_H264_MAX_REFS][2];
    int16_t  ChromaOffset[2][AVD_H264_MAX_REFS][2];

    /* Decoded reference picture marking */
    bool             NoOutputOfPriorPicsFlag;
    bool             LongTermReferenceFlag;
    bool             AdaptiveRefPicMarkingModeFlag;
    uint8_t          MmcoCount;
    AVD_H264_MMCO_OP Mmco[AVD_H264_MAX_MMCO_OPS];

    uint8_t  CabacInitIdc;
    int32_t  SliceQpDelta;
    uint8_t  DisableDeblockingFilterIdc;
    int8_t   SliceAlphaC0OffsetDiv2;
    int8_t   SliceBetaOffsetDiv2;

    /* Raw bitstream positioning inside the NAL (including 1-byte NAL header) */
    size_t   DataByteOffset;
    uint32_t DataBitOffset;  /* 0 for CABAC, 0..7 for CAVLC */
    size_t   DataByteLength; /* bytes from DataByteOffset to end of NAL */
} AVD_H264_SLICE_HDR;

/* Scratch & per-picture DMA buffer layout for H.264 */
typedef struct _AVD_H264_BUF_LAYOUT {
    uint32_t CodedWidth;
    uint32_t CodedHeight;
    uint32_t BitDepth;
    uint32_t YStride;
    uint32_t YSize;
    uint32_t UvSize;
    uint32_t CompOffset;
    AVD_COMP_LAYOUT Comp;
    uint32_t MvOffset;
    uint32_t MvSize;       /* 64 B/MB (M3/M4) or 128 B/MB (APPLE_AVD_QUIRK_H264_MV_128) */
    uint32_t FrameBufSize; /* combined per-DPB-slot DMA buffer size (legacy/parity tests) */

    /* Decoupled linear target + Comp/MV-only reference slot layout */
    uint32_t LinearBufSize;  /* ONE shared linear Y/UV DMA buffer (16 KiB aligned) */
    uint32_t RefCompOffset;  /* 0 */
    uint32_t RefMvOffset;    /* align256(Comp.TotalSize) */
    uint32_t RefSlotBufSize; /* per-DPB-slot Comp+MV DMA buffer (16 KiB aligned) */

    /* Shared per-stream scratch buffer offsets */
    uint32_t AboveInfoOff;
    uint32_t PipeStateOff;
    uint32_t IpAboveOff;
    uint32_t LfAboveOff;
    uint32_t LfAboveInfoOff;
    uint32_t RefAboveInfoOff;
    uint32_t ScratchBufSize;
} AVD_H264_BUF_LAYOUT;

/* Single DPB picture slot */
typedef struct _AVD_H264_DPB_SLOT {
    bool     Allocated;
    bool     IsShortTerm;
    bool     IsLongTerm;
    bool     OutputNeeded;
    bool     IsAllIntra;
    uint32_t FrameNum;
    int32_t  FrameNumWrap;
    int32_t  PicNum;
    uint32_t LongTermFrameIdx;
    int32_t  Poc;
    uint64_t DecodeOrder;
    int64_t  Pts;
    int64_t  Duration;

    /* Caller-supplied DMA addresses for this slot's frame buffer */
    uint64_t FrameIova;
    uint64_t YIova;
    uint64_t UvIova;
    uint64_t CompIova;
    uint64_t MvIova;
    void    *UserCookie;
} AVD_H264_DPB_SLOT;

/* Decoder core state (parameter sets + DPB + POC state) */
typedef struct _AVD_H264_CTX {
    AVD_H264_SPS      Sps[AVD_H264_MAX_SPS];
    AVD_H264_PPS      Pps[AVD_H264_MAX_PPS];
    int32_t           ActiveSpsId;
    int32_t           ActivePpsId;
    uint8_t           NalLengthSize; /* 0 = Annex-B, else 1/2/4 = AVCC */
    uint32_t          Quirks;        /* APPLE_AVD_QUIRK_* */
    uint32_t          HwVersion;     /* AVD_CAPS_OUT.HwVersion (0 = rev4 default) */
    bool              LowLatency;    /* MF_LOW_LATENCY: force reorder = 0 */

    /* POC tracking */
    int32_t           PrevPicOrderCntMsb;
    uint32_t          PrevPicOrderCntLsb;
    uint32_t          PrevFrameNum;
    int32_t           PrevFrameNumOffset;
    uint64_t          DecodeCounter;
    int32_t           MaxLongTermFrameIdx;

    /* DPB */
    AVD_H264_DPB_SLOT Dpb[AVD_H264_MAX_DPB_SLOTS];
    uint32_t          DpbSlotCount;
} AVD_H264_CTX;

/* Per-slice submission descriptor */
typedef struct _AVD_H264_SLICE_INPUT {
    AVD_H264_SLICE_HDR Hdr;
    uint64_t           NalIova; /* DART IOVA of byte 0 of this NAL unit */
} AVD_H264_SLICE_INPUT;

/* Explicit scratch IOVA bundle (allows exact override for parity tests) */
typedef struct _AVD_H264_SCRATCH_IOVAS {
    uint64_t AboveInfo;
    uint64_t PipeState;
    uint64_t IpAbove;
    uint64_t LfAbove;
    uint64_t LfAboveInfo;
    uint64_t RefAboveInfo;
} AVD_H264_SCRATCH_IOVAS;

typedef struct _AVD_H264_FRAME_PREP {
    int32_t  CurrSlot;
    int32_t  CurrPoc;
    bool     IsIdr;
    bool     IsAllIntra;
    uint32_t RefCount;
    int32_t  RefSlots[AVD_H264_MAX_REFS]; /* DPB slot index for hw ref index 0..RefCount-1 */
    uint32_t List0Len[AVD_H264_MAX_SLICES];
    uint8_t  List0HwIdx[AVD_H264_MAX_SLICES][AVD_H264_MAX_REFS];
    uint32_t List1Len[AVD_H264_MAX_SLICES];
    uint8_t  List1HwIdx[AVD_H264_MAX_SLICES][AVD_H264_MAX_REFS];
    int32_t  List1FirstSlot[AVD_H264_MAX_SLICES];
} AVD_H264_FRAME_PREP;

/* Lifecycle & configuration */
void AvdH264Init(AVD_H264_CTX *ctx, uint32_t quirks);
void AvdH264ResetDpb(AVD_H264_CTX *ctx);
bool AvdH264ParseExtradata(AVD_H264_CTX *ctx, const uint8_t *data, size_t size);

/* Individual NAL parsers (data points at NAL header byte, no start code) */
bool AvdH264ParseSps(AVD_H264_CTX *ctx, const uint8_t *nal, size_t size, uint8_t *out_sps_id);
bool AvdH264ParsePps(AVD_H264_CTX *ctx, const uint8_t *nal, size_t size, uint8_t *out_pps_id);
bool AvdH264ParseSliceHeader(const AVD_H264_CTX *ctx, const uint8_t *nal, size_t size,
                             AVD_H264_SLICE_HDR *out);

/* Buffer sizing (honors APPLE_AVD_QUIRK_H264_MV_128) */
bool AvdH264CalcBufferLayout(const AVD_H264_SPS *sps, uint32_t quirks, uint32_t stride_override,
                             AVD_H264_BUF_LAYOUT *out);
void AvdH264FillScratchIovas(uint64_t scratch_base, const AVD_H264_BUF_LAYOUT *layout,
                             AVD_H264_SCRATCH_IOVAS *out);

/* Bind DPB slot DMA addresses (slot 0..count-1) — combined frame buffer */
void AvdH264BindSlot(AVD_H264_CTX *ctx, uint32_t slot, uint64_t frame_iova,
                     const AVD_H264_BUF_LAYOUT *layout, void *user_cookie);

/* Bind decoupled DPB ref slot (Comp+MV only) + shared linear Y/UV output target */
void AvdH264BindRefSlot(AVD_H264_CTX *ctx, uint32_t slot, uint64_t ref_iova,
                        uint64_t linear_y_iova, uint64_t linear_uv_iova,
                        const AVD_H264_BUF_LAYOUT *layout, void *user_cookie);

/* Prepare a picture (allocate free DPB slot, compute POC, build L0/L1 ref lists). */
bool AvdH264BeginFrame(AVD_H264_CTX *ctx, const AVD_H264_SLICE_INPUT *slices, uint32_t num_slices,
                       int64_t pts, int64_t duration, AVD_H264_FRAME_PREP *prep);

/* Build the AVD rev4/v5 hardware instruction stream for the prepared picture. */
bool AvdH264BuildProgram(const AVD_H264_CTX *ctx, const AVD_H264_BUF_LAYOUT *layout,
                         const AVD_H264_SCRATCH_IOVAS *scratch,
                         const AVD_H264_SLICE_INPUT *slices, uint32_t num_slices,
                         const AVD_H264_FRAME_PREP *prep,
                         AVD_PROG_BUILDER *pb, uint32_t *out_pp_kicks);

/* Commit DPB reference marking after frame decode completes. */
void AvdH264EndFrame(AVD_H264_CTX *ctx, const AVD_H264_SLICE_HDR *first_slice,
                     const AVD_H264_FRAME_PREP *prep);

/* Pop next display-ready DPB slot in POC order. Pass drain=true to flush remaining frames.
 * Returns slot index (>= 0) or -1 if none ready. */
int32_t AvdH264PopOutput(AVD_H264_CTX *ctx, bool drain);

/* Release a previously popped output slot once the caller has finished copying/presenting it. */
void AvdH264ReleaseOutputSlot(AVD_H264_CTX *ctx, int32_t slot);

#ifdef __cplusplus
}
#endif

#endif /* AVD_H264_CORE_H_ */
