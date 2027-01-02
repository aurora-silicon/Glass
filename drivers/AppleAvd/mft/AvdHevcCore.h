/* SPDX-License-Identifier: MIT */
/*
 * AvdHevcCore.h - Portable MIT C11 HEVC (H.265) Annex-B / HVCC bitstream parser,
 * RPS/DPB reference-picture manager, and Apple AVD rev4/v5 hardware
 * instruction-stream builder (supporting both v4 M3 and v5 M4/M5/M6 headers,
 * 8-bit NV12, and 10-bit P010).
 */
#ifndef AVD_HEVC_CORE_H_
#define AVD_HEVC_CORE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AvdBitReader.h"
#include "AvdInst.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AVD_HEVC_MAX_VPS          16u
#define AVD_HEVC_MAX_SPS          16u
#define AVD_HEVC_MAX_PPS          64u
#define AVD_HEVC_MAX_ST_RPS       65u /* 64 in SPS + 1 inline in slice */
#define AVD_HEVC_MAX_LT_SPS       32u
#define AVD_HEVC_MAX_REFS         16u
#define AVD_HEVC_HW_MAX_REFS      8u  /* AVD HEVC hardware ref header table holds 8 entries */
#define AVD_HEVC_MAX_DPB_SLOTS    18u
#define AVD_HEVC_MAX_SLICES       256u
#define AVD_HEVC_MAX_TILE_COLS    20u
#define AVD_HEVC_MAX_TILE_ROWS    22u
#define AVD_HEVC_MAX_ENTRY_POINTS 256u

/* HEVC NAL unit types (ITU-T H.265 Table 7-1) */
#define AVD_HEVC_NAL_TRAIL_N      0u
#define AVD_HEVC_NAL_TRAIL_R      1u
#define AVD_HEVC_NAL_TSA_N        2u
#define AVD_HEVC_NAL_TSA_R        3u
#define AVD_HEVC_NAL_STSA_N       4u
#define AVD_HEVC_NAL_STSA_R       5u
#define AVD_HEVC_NAL_RADL_N       6u
#define AVD_HEVC_NAL_RADL_R       7u
#define AVD_HEVC_NAL_RASL_N       8u
#define AVD_HEVC_NAL_RASL_R       9u
#define AVD_HEVC_NAL_BLA_W_LP     16u
#define AVD_HEVC_NAL_BLA_W_RADL   17u
#define AVD_HEVC_NAL_BLA_N_LP     18u
#define AVD_HEVC_NAL_IDR_W_RADL   19u
#define AVD_HEVC_NAL_IDR_N_LP     20u
#define AVD_HEVC_NAL_CRA_NUT      21u
#define AVD_HEVC_NAL_VPS          32u
#define AVD_HEVC_NAL_SPS          33u
#define AVD_HEVC_NAL_PPS          34u
#define AVD_HEVC_NAL_AUD          35u

/* HEVC slice types (ITU-T H.265 Table 7-7) */
#define AVD_HEVC_SLICE_B          0u
#define AVD_HEVC_SLICE_P          1u
#define AVD_HEVC_SLICE_I          2u

typedef struct _AVD_HEVC_SCALING_LIST {
    uint8_t  Sl4x4[6][16];
    uint8_t  Sl8x8[6][64];
    uint8_t  Sl16x16[6][64];
    uint8_t  Sl32x32[2][64]; /* matrixId 0 and 3 */
    uint8_t  Dc16x16[6];
    uint8_t  Dc32x32[2];
    uint32_t ExplicitMask;   /* bit (sizeId * 6 + matrixId) set if non-default */
} AVD_HEVC_SCALING_LIST;

typedef struct _AVD_HEVC_ST_RPS {
    uint8_t NumNegativePics;
    uint8_t NumPositivePics;
    uint8_t NumDeltaPocs;
    int32_t DeltaPocS0[AVD_HEVC_MAX_REFS];
    uint8_t UsedByCurrPicS0[AVD_HEVC_MAX_REFS];
    int32_t DeltaPocS1[AVD_HEVC_MAX_REFS];
    uint8_t UsedByCurrPicS1[AVD_HEVC_MAX_REFS];
} AVD_HEVC_ST_RPS;

typedef struct _AVD_HEVC_VPS {
    bool    Valid;
    uint8_t VpsId;
    uint8_t MaxSubLayersMinus1;
    uint8_t GeneralProfileIdc;
    uint8_t GeneralLevelIdc;
} AVD_HEVC_VPS;

typedef struct _AVD_HEVC_SPS {
    bool     Valid;
    uint8_t  VpsId;
    uint8_t  SpsId;
    uint8_t  MaxSubLayersMinus1;
    uint8_t  GeneralProfileIdc;
    uint8_t  GeneralLevelIdc;
    uint8_t  ChromaFormatIdc;
    bool     SeparateColourPlaneFlag;
    uint32_t PicWidthInLumaSamples;
    uint32_t PicHeightInLumaSamples;
    bool     ConformanceWindowFlag;
    uint32_t ConfWinLeft;
    uint32_t ConfWinRight;
    uint32_t ConfWinTop;
    uint32_t ConfWinBottom;
    uint8_t  BitDepthLumaMinus8;
    uint8_t  BitDepthChromaMinus8;
    uint8_t  Log2MaxPicOrderCntLsbMinus4;
    uint8_t  MaxDecPicBufferingMinus1;
    uint8_t  MaxNumReorderPics;
    uint8_t  Log2MinCbSizeMinus3;
    uint8_t  Log2DiffMaxMinCbSize;
    uint8_t  Log2MinTbSizeMinus2;
    uint8_t  Log2DiffMaxMinTbSize;
    uint8_t  MaxTransformHierarchyDepthInter;
    uint8_t  MaxTransformHierarchyDepthIntra;
    bool     ScalingListEnabledFlag;
    bool     SpsScalingListDataPresentFlag;
    AVD_HEVC_SCALING_LIST ScalingList;
    bool     AmpEnabledFlag;
    bool     SaoEnabledFlag;
    bool     PcmEnabledFlag;
    uint8_t  PcmBitDepthLumaMinus1;
    uint8_t  PcmBitDepthChromaMinus1;
    uint8_t  Log2MinPcmCbSizeMinus3;
    uint8_t  Log2DiffMaxMinPcmCbSize;
    bool     PcmLoopFilterDisabledFlag;
    uint8_t  NumShortTermRefPicSets;
    AVD_HEVC_ST_RPS StRps[64];
    bool     LongTermRefPicsPresentFlag;
    uint8_t  NumLongTermRefPicsSps;
    uint32_t LtRefPicPocLsbSps[AVD_HEVC_MAX_LT_SPS];
    uint8_t  UsedByCurrPicLtSpsFlag[AVD_HEVC_MAX_LT_SPS];
    bool     TemporalMvpEnabledFlag;
    bool     StrongIntraSmoothingEnabledFlag;

    /* Derived geometry */
    uint8_t  Log2MinCbSize;
    uint8_t  Log2CtbSize;
    uint32_t CtbWidth;
    uint32_t CtbHeight;
    uint32_t PicSizeInCtbs;
    uint32_t DisplayWidth;
    uint32_t DisplayHeight;
    AVD_VUI_INFO Vui;
} AVD_HEVC_SPS;

typedef struct _AVD_HEVC_PPS {
    bool     Valid;
    uint8_t  PpsId;
    uint8_t  SpsId;
    bool     DependentSliceSegmentsEnabledFlag;
    bool     OutputFlagPresentFlag;
    uint8_t  NumExtraSliceHeaderBits;
    bool     SignDataHidingEnabledFlag;
    bool     CabacInitPresentFlag;
    uint8_t  NumRefIdxL0DefaultActiveMinus1;
    uint8_t  NumRefIdxL1DefaultActiveMinus1;
    int8_t   InitQpMinus26;
    bool     ConstrainedIntraPredFlag;
    bool     TransformSkipEnabledFlag;
    bool     CuQpDeltaEnabledFlag;
    uint8_t  DiffCuQpDeltaDepth;
    int8_t   PpsCbQpOffset;
    int8_t   PpsCrQpOffset;
    bool     SliceChromaQpOffsetsPresentFlag;
    bool     WeightedPredFlag;
    bool     WeightedBipredFlag;
    bool     TransquantBypassEnabledFlag;
    bool     TilesEnabledFlag;
    bool     EntropyCodingSyncEnabledFlag;
    uint8_t  NumTileColumnsMinus1;
    uint8_t  NumTileRowsMinus1;
    bool     UniformSpacingFlag;
    uint16_t ColumnWidth[AVD_HEVC_MAX_TILE_COLS];
    uint16_t RowHeight[AVD_HEVC_MAX_TILE_ROWS];
    bool     LoopFilterAcrossTilesEnabledFlag;
    bool     PpsLoopFilterAcrossSlicesEnabledFlag;
    bool     DeblockingFilterControlPresentFlag;
    bool     DeblockingFilterOverrideEnabledFlag;
    bool     PpsDeblockingFilterDisabledFlag;
    int8_t   PpsBetaOffsetDiv2;
    int8_t   PpsTcOffsetDiv2;
    bool     PpsScalingListDataPresentFlag;
    AVD_HEVC_SCALING_LIST ScalingList;
    bool     ListsModificationPresentFlag;
    uint8_t  Log2ParallelMergeLevelMinus2;
    bool     SliceSegmentHeaderExtensionPresentFlag;
} AVD_HEVC_PPS;

typedef struct _AVD_HEVC_SLICE_HDR {
    uint8_t  NalUnitType;
    uint8_t  TemporalId;
    bool     FirstSliceSegmentInPicFlag;
    bool     NoOutputOfPriorPicsFlag;
    uint8_t  PpsId;
    bool     DependentSliceSegmentFlag;
    uint32_t SliceSegmentAddress;
    uint8_t  SliceType; /* AVD_HEVC_SLICE_{B,P,I} */
    bool     PicOutputFlag;
    uint32_t SlicePicOrderCntLsb;

    /* Active short-term RPS for this slice */
    AVD_HEVC_ST_RPS ActiveStRps;

    /* Long-term references in slice header */
    uint8_t  NumLongTermPics;
    int32_t  LtPoc[AVD_HEVC_MAX_REFS];
    uint8_t  LtUsedByCurrPic[AVD_HEVC_MAX_REFS];

    bool     TemporalMvpEnabledFlag;
    bool     SaoLumaFlag;
    bool     SaoChromaFlag;
    uint8_t  NumRefIdxL0ActiveMinus1;
    uint8_t  NumRefIdxL1ActiveMinus1;
    bool     RefPicListModFlagL0;
    uint8_t  ListEntryL0[AVD_HEVC_MAX_REFS];
    bool     RefPicListModFlagL1;
    uint8_t  ListEntryL1[AVD_HEVC_MAX_REFS];
    bool     MvdL1ZeroFlag;
    bool     CabacInitFlag;
    bool     CollocatedFromL0Flag;
    uint8_t  CollocatedRefIdx;

    /* Weighted prediction */
    bool     HasWeights;
    uint8_t  LumaLog2WeightDenom;
    uint8_t  ChromaLog2WeightDenom;
    uint8_t  LumaWeightFlag[2][AVD_HEVC_MAX_REFS];
    int16_t  LumaWeight[2][AVD_HEVC_MAX_REFS];
    int16_t  LumaOffset[2][AVD_HEVC_MAX_REFS];
    uint8_t  ChromaWeightFlag[2][AVD_HEVC_MAX_REFS];
    int16_t  ChromaWeight[2][AVD_HEVC_MAX_REFS][2];
    int16_t  ChromaOffset[2][AVD_HEVC_MAX_REFS][2];

    uint8_t  MaxNumMergeCand;
    int32_t  SliceQpDelta;
    int8_t   SliceCbQpOffset;
    int8_t   SliceCrQpOffset;
    bool     SliceDeblockingFilterDisabledFlag;
    int8_t   SliceBetaOffsetDiv2;
    int8_t   SliceTcOffsetDiv2;
    bool     SliceLoopFilterAcrossSlicesEnabledFlag;

    uint32_t NumEntryPointOffsets;
    uint32_t EntryPointOffsets[AVD_HEVC_MAX_ENTRY_POINTS];

    /* Raw bitstream payload inside the NAL (including 2-byte NAL header) */
    size_t   DataByteOffset;
    size_t   DataByteLength;
} AVD_HEVC_SLICE_HDR;

/* Scratch & per-picture DMA buffer layout for HEVC (8-bit NV12 or 10-bit P010) */
typedef struct _AVD_HEVC_BUF_LAYOUT {
    uint32_t CodedWidth;
    uint32_t CodedHeight;
    uint32_t BitDepth;     /* 8 or 10 */
    uint32_t YStride;      /* bytes per line: align128(w) for 8b, align128(w*2) for 10b */
    uint32_t YSize;
    uint32_t UvSize;
    uint32_t CompOffset;
    AVD_COMP_LAYOUT Comp;
    uint32_t MvOffset;
    uint32_t MvSize;
    uint32_t FrameBufSize;

    /* Decoupled linear target + Comp/MV-only reference slot layout */
    uint32_t LinearBufSize;
    uint32_t RefCompOffset;
    uint32_t RefMvOffset;
    uint32_t RefSlotBufSize;

    /* Per-stream scratch sub-regions (10-bit tile-scaled per AVD-MFT-F14) */
    uint32_t PipeStateOff;
    uint32_t AzAboveOff;
    uint32_t IpAboveOff;
    uint32_t LfAboveOff;
    uint32_t LfLeftOff;
    uint32_t LfLeftInfoOff;
    uint32_t LfAboveInfoOff;
    uint32_t SwLeftOff;
    uint32_t RefAboveInfoOff;
    uint32_t ScratchBufSize;
} AVD_HEVC_BUF_LAYOUT;

typedef struct _AVD_HEVC_SCRATCH_IOVAS {
    uint64_t PipeState;
    uint64_t AzAbove;
    uint64_t IpAbove;
    uint64_t LfAbove;
    uint64_t LfLeft;
    uint64_t LfLeftInfo;
    uint64_t LfAboveInfo;
    uint64_t SwLeft;
    uint64_t RefAboveInfo;
} AVD_HEVC_SCRATCH_IOVAS;

typedef struct _AVD_HEVC_DPB_SLOT {
    bool     Allocated;
    bool     IsShortTerm;
    bool     IsLongTerm;
    bool     OutputNeeded;
    bool     IsIrap;
    int32_t  Poc;
    uint64_t DecodeOrder;
    int64_t  Pts;
    int64_t  Duration;

    uint64_t FrameIova;
    uint64_t YIova;
    uint64_t UvIova;
    uint64_t CompIova;
    uint64_t MvIova;
    void    *UserCookie;
} AVD_HEVC_DPB_SLOT;

typedef struct _AVD_HEVC_CTX {
    AVD_HEVC_VPS      Vps[AVD_HEVC_MAX_VPS];
    AVD_HEVC_SPS      Sps[AVD_HEVC_MAX_SPS];
    AVD_HEVC_PPS      Pps[AVD_HEVC_MAX_PPS];
    int32_t           ActiveSpsId;
    int32_t           ActivePpsId;
    uint8_t           NalLengthSize; /* 0 = Annex-B, else 1/2/4 = HVCC */
    uint32_t          Quirks;        /* APPLE_AVD_QUIRK_* */
    uint32_t          HwVersion;     /* AVD_CAPS_OUT.HwVersion (0 = rev4 default) */
    bool              LowLatency;    /* MF_LOW_LATENCY: force reorder = 0 */

    /* POC & CRA/BLA NoRaslOutputFlag tracking */
    int32_t           PrevTid0PicPoc;
    bool              LastPicWasIntra;
    bool              FirstPicAfterSeek;
    bool              NoRaslOutputFlag;
    uint64_t          DecodeCounter;

    AVD_HEVC_DPB_SLOT Dpb[AVD_HEVC_MAX_DPB_SLOTS];
    uint32_t          DpbSlotCount;
} AVD_HEVC_CTX;

typedef struct _AVD_HEVC_SLICE_INPUT {
    AVD_HEVC_SLICE_HDR Hdr;
    uint64_t           NalIova;
} AVD_HEVC_SLICE_INPUT;

typedef struct _AVD_HEVC_FRAME_PREP {
    int32_t  CurrSlot;
    int32_t  CurrPoc;
    bool     IsIdr;
    bool     IsBla;
    bool     IsIrap;
    bool     IsAllIntra;
    bool     NextNoRaslOutputFlag;
    uint32_t RefCount;
    int32_t  RefSlots[AVD_HEVC_HW_MAX_REFS];
    uint32_t List0Len[AVD_HEVC_MAX_SLICES];
    uint8_t  List0HwIdx[AVD_HEVC_MAX_SLICES][AVD_HEVC_MAX_REFS];
    int32_t  List0DpbSlot[AVD_HEVC_MAX_SLICES][AVD_HEVC_MAX_REFS];
    uint32_t List1Len[AVD_HEVC_MAX_SLICES];
    uint8_t  List1HwIdx[AVD_HEVC_MAX_SLICES][AVD_HEVC_MAX_REFS];
    int32_t  List1DpbSlot[AVD_HEVC_MAX_SLICES][AVD_HEVC_MAX_REFS];
} AVD_HEVC_FRAME_PREP;

static inline bool AvdHevcIsVclSliceNal(uint8_t nal_type)
{
    return (nal_type <= AVD_HEVC_NAL_RASL_R) ||
           (nal_type >= AVD_HEVC_NAL_BLA_W_LP && nal_type <= AVD_HEVC_NAL_CRA_NUT);
}

static inline bool AvdHevcIsIdrNal(uint8_t nal_type)
{
    return nal_type == AVD_HEVC_NAL_IDR_W_RADL || nal_type == AVD_HEVC_NAL_IDR_N_LP;
}

static inline bool AvdHevcIsBlaNal(uint8_t nal_type)
{
    return nal_type >= AVD_HEVC_NAL_BLA_W_LP && nal_type <= AVD_HEVC_NAL_BLA_N_LP;
}

static inline bool AvdHevcIsRaslNal(uint8_t nal_type)
{
    return nal_type == AVD_HEVC_NAL_RASL_N || nal_type == AVD_HEVC_NAL_RASL_R;
}

static inline bool AvdHevcIsIrapNal(uint8_t nal_type)
{
    return nal_type >= AVD_HEVC_NAL_BLA_W_LP && nal_type <= AVD_HEVC_NAL_CRA_NUT;
}

/* Lifecycle & configuration */
void AvdHevcInit(AVD_HEVC_CTX *ctx, uint32_t quirks);
void AvdHevcResetDpb(AVD_HEVC_CTX *ctx);
bool AvdHevcParseExtradata(AVD_HEVC_CTX *ctx, const uint8_t *data, size_t size);

/* Individual NAL parsers (data points at 2-byte NAL header, no start code) */
bool AvdHevcParseVps(AVD_HEVC_CTX *ctx, const uint8_t *nal, size_t size, uint8_t *out_vps_id);
bool AvdHevcParseSps(AVD_HEVC_CTX *ctx, const uint8_t *nal, size_t size, uint8_t *out_sps_id);
bool AvdHevcParsePps(AVD_HEVC_CTX *ctx, const uint8_t *nal, size_t size, uint8_t *out_pps_id);
bool AvdHevcParseSliceHeader(const AVD_HEVC_CTX *ctx, const uint8_t *nal, size_t size,
                             const AVD_HEVC_SLICE_HDR *prev_indep_slice,
                             AVD_HEVC_SLICE_HDR *out);

/* Buffer sizing (handles 8-bit NV12 and 10-bit P010 + 10-bit tile scratch scaling) */
bool AvdHevcCalcBufferLayout(const AVD_HEVC_SPS *sps, const AVD_HEVC_PPS *pps,
                             uint32_t stride_override, AVD_HEVC_BUF_LAYOUT *out);
void AvdHevcFillScratchIovas(uint64_t scratch_base, const AVD_HEVC_BUF_LAYOUT *layout,
                             AVD_HEVC_SCRATCH_IOVAS *out);

void AvdHevcBindSlot(AVD_HEVC_CTX *ctx, uint32_t slot, uint64_t frame_iova,
                     const AVD_HEVC_BUF_LAYOUT *layout, void *user_cookie);

/* Bind decoupled DPB ref slot (Comp+MV only) + shared linear Y/UV output target */
void AvdHevcBindRefSlot(AVD_HEVC_CTX *ctx, uint32_t slot, uint64_t ref_iova,
                        uint64_t linear_y_iova, uint64_t linear_uv_iova,
                        const AVD_HEVC_BUF_LAYOUT *layout, void *user_cookie);

bool AvdHevcBeginFrame(AVD_HEVC_CTX *ctx, const AVD_HEVC_SLICE_INPUT *slices, uint32_t num_slices,
                       int64_t pts, int64_t duration, AVD_HEVC_FRAME_PREP *prep);

/* Build AVD HEVC instruction stream honoring APPLE_AVD_QUIRK_HEVC_V5_HEADER (v4 vs v5) */
bool AvdHevcBuildProgram(const AVD_HEVC_CTX *ctx, const AVD_HEVC_BUF_LAYOUT *layout,
                         const AVD_HEVC_SCRATCH_IOVAS *scratch,
                         const AVD_HEVC_SLICE_INPUT *slices, uint32_t num_slices,
                         const AVD_HEVC_FRAME_PREP *prep,
                         AVD_PROG_BUILDER *pb, uint32_t *out_pp_kicks);

void AvdHevcEndFrame(AVD_HEVC_CTX *ctx, const AVD_HEVC_SLICE_HDR *first_slice,
                     const AVD_HEVC_FRAME_PREP *prep);

int32_t AvdHevcPopOutput(AVD_HEVC_CTX *ctx, bool drain);
void    AvdHevcReleaseOutputSlot(AVD_HEVC_CTX *ctx, int32_t slot);

#ifdef __cplusplus
}
#endif

#endif /* AVD_HEVC_CORE_H_ */
