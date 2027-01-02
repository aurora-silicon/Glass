/* SPDX-License-Identifier: MIT */
/*
 * AvdAv1Core.h - Clean-room MIT C11 AV1 Main profile (4:2:0, 8-bit NV12 and
 * 10-bit P010) hardware core for Apple Silicon AVD (M3-M6 / Rev 3 & Rev 4):
 * parameter & reference validation, 9166-byte CDF DMA table layout, decoupled
 * 8-slot RefMap / 9-slot DPB management, work & surface buffer layouts, and
 * bounds-checked hardware instruction stream builder.
 *
 * Pure C11 with zero OS/WDK/DXVA dependencies so it builds cleanly on both
 * ARM64 Windows (AuroraVideoDecMft.dll) and macOS Clang ASan/UBSan host tests.
 */
#ifndef AVD_AV1_CORE_H_
#define AVD_AV1_CORE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AvdInst.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AVD_AV1_REFS             7u
#define AVD_AV1_NUM_REF_SLOTS    8u
#define AVD_AV1_MAX_DPB_SLOTS    9u  /* 8 RefMap slots + 1 current decode target */
#define AVD_AV1_NO_SURFACE       0xffu
#define AVD_AV1_PRIMARY_NONE     7u
#define AVD_AV1_MAX_TILE_DIM     64u
#define AVD_AV1_MAX_TILES        256u
#define AVD_AV1_MIN_FRAME_DIM    16u
#define AVD_AV1_MAX_FRAME_DIM    8192u
#define AVD_AV1_MAX_BUF_BYTES    (64u * 1024u * 1024u)

#define AVD_AV1_KEY_FRAME        0u
#define AVD_AV1_INTER_FRAME      1u
#define AVD_AV1_INTRA_ONLY_FRAME 2u
#define AVD_AV1_SWITCH_FRAME     3u

#define AVD_AV1_TX_ONLY_4X4      0u
#define AVD_AV1_TX_LARGEST       1u
#define AVD_AV1_TX_SELECT        2u

#define AVD_AV1_GM_IDENTITY      0u
#define AVD_AV1_GM_TRANSLATION   1u
#define AVD_AV1_GM_ROTZOOM       2u
#define AVD_AV1_GM_AFFINE        3u

#define AVD_AV1_RESTORE_NONE       0u
#define AVD_AV1_RESTORE_WIENER     1u
#define AVD_AV1_RESTORE_SGRPROJ    2u
#define AVD_AV1_RESTORE_SWITCHABLE 3u

/* Exact 9166-byte CDF DMA layout read/written by Apple AVD AV1 hardware. */
typedef struct _AVD_AV1_CDFS {
    uint16_t YMode[4][12];
    uint16_t UvModeNoCfl[13][12];
    uint16_t UvModeCfl[13][13];
    uint16_t AngleDelta[8][6];
    uint16_t Intrabc[1];
    uint16_t Partition8x8[4][3];
    uint16_t Partition[12][9];
    uint16_t Partition128x128[4][7];
    uint16_t TxSize8x8[3];
    uint16_t TxSize[3][3][2];
    uint16_t TxfmPartition[21];
    uint16_t FilterIntraMode[4];
    uint16_t FilterIntra[22];
    uint16_t SegmentId[3][7];
    uint16_t SegmentIdPredicted[3];
    /* MV tables: [regular, intrabc][vertical, horizontal]. */
    uint16_t MvClass0Hp[2][2];
    uint16_t MvHp[2][2];
    uint16_t MvSign[2][2];
    uint16_t MvBits[2][2][10];
    uint16_t MvClass0[2][2];
    uint16_t NewMv[6];
    uint16_t ZeroMv[2];
    uint16_t RefMv[6];
    uint16_t DrlMode[3];
    uint16_t IsInter[4];
    uint16_t CompMode[5];
    uint16_t SkipMode[3];
    uint16_t Skip[3];
    uint16_t CompRef[3][3];
    uint16_t CompBwdRef[3][2];
    uint16_t SingleRef[3][6];
    uint16_t CompoundMode[8][7];
    uint16_t InterpFilter[16][2];
    uint16_t MotionMode[22][2];
    uint16_t MvJoint[2][3];
    uint16_t MvClass[2][2][10];
    uint16_t MvClass0Fr[2][2][2][3];
    uint16_t MvFr[2][2][3];
    uint16_t PaletteYSize[7][6];
    uint16_t PaletteUvSize[7][6];
    uint16_t Palette2YColor[5];
    uint16_t Palette3YColor[5][2];
    uint16_t Palette4YColor[5][3];
    uint16_t Palette5YColor[5][4];
    uint16_t Palette6YColor[5][5];
    uint16_t Palette7YColor[5][6];
    uint16_t Palette8YColor[5][7];
    uint16_t Palette2UvColor[5];
    uint16_t Palette3UvColor[5][2];
    uint16_t Palette4UvColor[5][3];
    uint16_t Palette5UvColor[5][4];
    uint16_t Palette6UvColor[5][5];
    uint16_t Palette7UvColor[5][6];
    uint16_t Palette8UvColor[5][7];
    uint16_t PaletteYMode[7][3];
    uint16_t PaletteUvMode[2];
    uint16_t DeltaQ[3];
    uint16_t DeltaLfMulti[4][3];
    uint16_t DeltaLf[3];
    uint16_t IntraTxSet1[2][13][6];
    uint16_t IntraTxSet2[3][13][4];
    uint16_t InterTxSet1[2][15];
    uint16_t InterTxSet2[11];
    uint16_t InterTxSet3[4];
    uint16_t CompoundIdx[6];
    uint16_t CompGroupIdx[6];
    uint16_t SegmentPred[3];
    uint16_t CompoundType[19];
    uint16_t Interintra[3];
    uint16_t InterintraMode[3][3];
    uint16_t WedgeIndex[22][15];
    uint16_t WedgeInterintra[22];
    uint16_t UseObmc[22];
    uint16_t CompRefType[5];
    uint16_t UniCompRef[3][3];
    uint16_t CflAlphaSigns[7];
    uint16_t CflAlpha[6][15];
    uint16_t UseWiener;
    uint16_t UseSgrproj;
    uint16_t RestorationType[2];
    uint16_t AllZero[5][13];
    uint16_t EobPt16[2][2][4];
    uint16_t EobPt32[2][2][5];
    uint16_t EobPt64[2][2][6];
    uint16_t EobPt128[2][2][7];
    uint16_t EobPt256[2][2][8];
    uint16_t EobPt512[2][9];
    uint16_t EobPt1024[2][10];
    uint16_t EobExtra[5][2][9];
    uint16_t DcSign[2][3];
    uint16_t CoeffBaseEob[5][2][4][2];
    uint16_t CoeffBr[5][2][21][3];
    uint16_t CoeffBase[5][2][42][3];
} AVD_AV1_CDFS;

#ifdef __cplusplus
static_assert(sizeof(AVD_AV1_CDFS) == 9166u, "Apple AVD AV1 CDF DMA layout must be 9166 bytes");
#else
_Static_assert(sizeof(AVD_AV1_CDFS) == 9166u, "Apple AVD AV1 CDF DMA layout must be 9166 bytes");
#endif

typedef struct _AVD_AV1_FILM_GRAIN {
    bool     ApplyGrain;
    bool     ChromaScalingFromLuma;
    bool     OverlapFlag;
    bool     ClipToRestrictedRange;
    bool     MatrixCoeffIsIdentity;
    uint8_t  ScalingShiftMinus8;
    uint8_t  ArCoeffLag;
    uint8_t  ArCoeffShiftMinus6;
    uint8_t  GrainScaleShift;
    uint16_t GrainSeed;
    uint8_t  ScalingPointsY[14][2];
    uint8_t  NumYPoints;
    uint8_t  ScalingPointsCb[10][2];
    uint8_t  NumCbPoints;
    uint8_t  ScalingPointsCr[10][2];
    uint8_t  NumCrPoints;
    uint8_t  ArCoeffsY[24];
    uint8_t  ArCoeffsCb[25];
    uint8_t  ArCoeffsCr[25];
    uint8_t  CbMult;
    uint8_t  CbLumaMult;
    uint8_t  CrMult;
    uint8_t  CrLumaMult;
    uint16_t CbOffset; /* raw 9-bit syntax value (0..511) */
    uint16_t CrOffset; /* raw 9-bit syntax value (0..511) */
} AVD_AV1_FILM_GRAIN;

typedef struct _AVD_AV1_REF_ENTRY {
    int32_t WmMat[6];
    uint8_t WmType;
    bool    WmInvalid;
    uint8_t Index; /* 0..7 virtual reference slot index (ref_frame_idx[i]) */
} AVD_AV1_REF_ENTRY;

typedef struct _AVD_AV1_PIC_PARAMS {
    uint32_t Width;         /* upscaled width (after super-resolution) */
    uint32_t Height;        /* coded height */
    uint32_t RenderWidth;
    uint32_t RenderHeight;
    uint8_t  CurrSlot;      /* DPB slot index 0..8 */
    uint8_t  SuperresDenom; /* 8 when !Superres, 9..16 when Superres */
    uint8_t  BitDepth;      /* 8 or 10 */
    uint8_t  SeqProfile;    /* 0 (Main) */

    /* Tile layout */
    uint8_t  TileCols;
    uint8_t  TileRows;
    uint16_t ContextUpdateId;
    uint16_t TileWidths[AVD_AV1_MAX_TILE_DIM];
    uint16_t TileHeights[AVD_AV1_MAX_TILE_DIM];

    /* Coding tool flags */
    bool     Use128x128Superblock;
    bool     IntraEdgeFilter;
    bool     InterintraCompound;
    bool     MaskedCompound;
    bool     WarpedMotion;
    bool     DualFilter;
    bool     JntComp;
    bool     ScreenContentTools;
    bool     IntegerMv;
    bool     Cdef;
    bool     Restoration;
    bool     FilmGrainPresent;
    bool     Intrabc;
    bool     HighPrecisionMv;
    bool     SwitchableMotionMode;
    bool     FilterIntra;
    bool     DisableFrameEndUpdateCdf;
    bool     DisableCdfUpdate;
    bool     ReferenceMode;
    bool     SkipMode;
    bool     ReducedTxSet;
    bool     Superres;
    uint8_t  TxMode; /* AVD_AV1_TX_* */
    bool     UseRefFrameMvs;
    bool     EnableRefFrameMvs;

    /* Format & frame identity */
    uint8_t  FrameType; /* AVD_AV1_*_FRAME */
    bool     ShowFrame;
    bool     ShowableFrame;
    bool     ShowExistingFrame;
    uint8_t  FrameToShowMapIdx;
    uint8_t  RefreshFrameFlags;
    uint8_t  InvalidatedRefMask;
    uint32_t CurrentFrameId;
    bool     SubsamplingX;
    bool     SubsamplingY;
    bool     MonoChrome;
    uint8_t  PrimaryRefFrame; /* 0..6 or AVD_AV1_PRIMARY_NONE (7) */
    uint8_t  OrderHint;
    uint8_t  OrderHintBits;   /* 0..8 */

    AVD_AV1_REF_ENTRY FrameRefs[AVD_AV1_REFS];
    uint8_t           RefSlotMap[AVD_AV1_NUM_REF_SLOTS]; /* slot 0..7 -> DPB 0..8 or NO_SURFACE */

    /* Loop filter & restoration */
    uint8_t  FilterLevel[2];
    uint8_t  FilterLevelU;
    uint8_t  FilterLevelV;
    uint8_t  SharpnessLevel;
    bool     ModeRefDeltaEnabled;
    bool     ModeRefDeltaUpdate;
    bool     DeltaLfMulti;
    bool     DeltaLfPresent;
    int8_t   RefDeltas[8];
    int8_t   ModeDeltas[2];
    uint8_t  DeltaLfRes;
    uint8_t  FrameRestorationType[3];
    uint16_t Log2RestorationUnitSize[3];

    /* Quantization */
    bool     DeltaQPresent;
    uint8_t  DeltaQRes;
    uint8_t  BaseQIndex;
    int8_t   YDcDeltaQ;
    int8_t   UDcDeltaQ;
    int8_t   VDcDeltaQ;
    int8_t   UAcDeltaQ;
    int8_t   VAcDeltaQ;
    uint8_t  QmY; /* 0xff when !using_qmatrix */
    uint8_t  QmU;
    uint8_t  QmV;

    /* CDEF (secondary holds raw 2-bit syntax value 0..3) */
    uint8_t  CdefDamping; /* damping_minus_3 (0..3) */
    uint8_t  CdefBits;    /* 0..3 */
    uint8_t  CdefYPri[8];
    uint8_t  CdefYSec[8];
    uint8_t  CdefUvPri[8];
    uint8_t  CdefUvSec[8];

    uint8_t  InterpFilter; /* 0..4 */

    /* Segmentation */
    bool     SegEnabled;
    bool     SegUpdateMap;
    bool     SegUpdateData;
    bool     SegTemporalUpdate;
    uint8_t  SegFeatureMask[8];
    int16_t  SegFeatureData[8][8];

    /* Film grain */
    AVD_AV1_FILM_GRAIN FilmGrain;
} AVD_AV1_PIC_PARAMS;

typedef struct _AVD_AV1_TILE_ENTRY {
    uint32_t DataOffset;
    uint32_t DataSize;
    uint16_t Row;
    uint16_t Column;
} AVD_AV1_TILE_ENTRY;

typedef struct _AVD_AV1_TILE {
    uint32_t Offset;
    uint32_t Size;
} AVD_AV1_TILE;

/* Checked frame: all parameters validated in range for Apple AVD hardware. */
typedef struct _AVD_AV1_FRAME {
    AVD_AV1_PIC_PARAMS Pic;
    uint32_t           CodedW;
    uint32_t           CodedH;
    uint32_t           UpscaledW;
    uint32_t           BitDepth;
    bool               Intra;
    bool               Intrabc;
    uint8_t            RefSurface[AVD_AV1_REFS];
    uint32_t           TileCols;
    uint32_t           TileRows;
    uint16_t           ColStart[AVD_AV1_MAX_TILE_DIM + 1u];
    uint16_t           RowStart[AVD_AV1_MAX_TILE_DIM + 1u];
    AVD_AV1_TILE       Tiles[AVD_AV1_MAX_TILES];
} AVD_AV1_FRAME;

/* State persisted per DPB slot for subsequent inter / primary_ref / show_existing frames. */
typedef struct _AVD_AV1_PICTURE {
    bool               Valid;
    uint32_t           CodedW;
    uint32_t           CodedH;
    uint32_t           UpscaledW;
    uint32_t           RenderW;
    uint32_t           RenderH;
    uint8_t            BitDepth;
    uint8_t            FrameType;
    uint8_t            OrderHint;
    uint32_t           FrameId;
    uint8_t            OrderHints[8]; /* indexed by ref name (1 = LAST..7 = ALTREF) */
    int8_t             SavedRefDeltas[8];
    int8_t             SavedModeDeltas[2];
    uint8_t            SavedSegFeatureMask[8];
    int16_t            SavedSegFeatureData[8][8];
    int32_t            SavedGmParams[AVD_AV1_REFS][6];
    AVD_AV1_FILM_GRAIN SavedFilmGrain;
    AVD_AV1_CDFS       Cdfs;
} AVD_AV1_PICTURE;

/* Parsed OBU_SEQUENCE_HEADER state. */
typedef struct _AVD_AV1_SEQ_HDR {
    uint8_t      SeqProfile;
    bool         StillPicture;
    bool         ReducedStillPictureHeader;
    bool         TimingInfoPresent;
    bool         EqualPictureInterval;
    bool         DecoderModelInfoPresent;
    uint8_t      BufferDelayLengthMinus1;
    uint8_t      BufferRemovalTimeLengthMinus1;
    uint8_t      FramePresentationTimeLengthMinus1;
    uint8_t      OperatingPointsCntMinus1;
    uint16_t     OperatingPointIdc[32];
    bool         DecoderModelPresentForOp[32];
    uint8_t      FrameWidthBitsMinus1;
    uint8_t      FrameHeightBitsMinus1;
    uint32_t     MaxFrameWidth;
    uint32_t     MaxFrameHeight;
    bool         FrameIdNumbersPresent;
    uint8_t      DeltaFrameIdLengthMinus2;
    uint8_t      AdditionalFrameIdLengthMinus1;
    bool         Use128x128Superblock;
    bool         EnableFilterIntra;
    bool         EnableIntraEdgeFilter;
    bool         EnableInterintraCompound;
    bool         EnableMaskedCompound;
    bool         EnableWarpedMotion;
    bool         EnableDualFilter;
    bool         EnableOrderHint;
    bool         EnableJntComp;
    bool         EnableRefFrameMvs;
    uint8_t      SeqForceScreenContentTools; /* 0, 1, or 2 (SELECT) */
    uint8_t      SeqForceIntegerMv;          /* 0, 1, or 2 (SELECT) */
    uint8_t      OrderHintBits;              /* 0..8 */
    bool         EnableSuperres;
    bool         EnableCdef;
    bool         EnableRestoration;
    uint8_t      BitDepth;                   /* 8 or 10 */
    bool         MonoChrome;
    bool         SubsamplingX;
    bool         SubsamplingY;
    bool         SeparateUvDeltaQ;
    bool         FilmGrainParamsPresent;
    uint8_t      MatrixCoeffs;
    AVD_VUI_INFO Vui;
} AVD_AV1_SEQ_HDR;

/* Parsed OBU_METADATA HDR10 static metadata (CLL + MDCV). */
typedef struct _AVD_AV1_HDR_META {
    bool     HasCll;
    uint16_t MaxCll;
    uint16_t MaxFall;
    bool     HasMdcv;
    uint16_t PrimaryX[3];   /* 0.16 fixed point */
    uint16_t PrimaryY[3];   /* 0.16 fixed point */
    uint16_t WhiteX;        /* 0.16 fixed point */
    uint16_t WhiteY;        /* 0.16 fixed point */
    uint32_t LuminanceMax;  /* 24.8 fixed point cd/m^2 */
    uint32_t LuminanceMin;  /* 18.14 fixed point cd/m^2 */
} AVD_AV1_HDR_META;

/* Decoupled AV1 surface + ref-slot DMA layout. */
typedef struct _AVD_AV1_FRAME_LAYOUT {
    uint32_t        UpscaledWidth;
    uint32_t        CodedHeight;
    uint32_t        AlignedWidth;
    uint32_t        AlignedHeight;
    uint32_t        BitDepth;
    uint32_t        YStride;          /* align128(AlignedWidth * bpc) */
    uint32_t        YSize;
    uint32_t        UvSize;
    uint32_t        LinearBufSize;    /* 16 KiB aligned, <= 64 MiB */
    AVD_COMP_LAYOUT Comp;
    uint32_t        MotionFieldOff;
    uint32_t        MotionFieldSize;
    uint32_t        SegMapOff;
    uint32_t        SegMapSize;
    uint32_t        RefSlotBufSize;   /* 16 KiB aligned (Comp + MotionField + SegMap), <= 64 MiB */
} AVD_AV1_FRAME_LAYOUT;

/* Per-frame scratch work buffer offsets in one DMA allocation. */
typedef struct _AVD_AV1_WORK_LAYOUT {
    uint32_t PipeState;
    uint32_t CdfIn;
    uint32_t CdfOut;
    uint32_t NoPrevSeg;
    uint32_t MvAboveInfo;
    uint32_t AboveInfo;
    uint32_t IpAbove;
    uint32_t LfAbove;
    uint32_t LfAboveInfo;
    uint32_t RfAboveInfo;
    bool     HasLeft;
    uint32_t LfLeft;
    uint32_t LfLeftInfo;
    uint32_t SrLeft;
    uint32_t RfLeft;
    uint32_t RfLeftInfo;
    bool     HasSuperresLeft;
    uint32_t SuperresLeft;
    uint32_t Total;
} AVD_AV1_WORK_LAYOUT;

typedef struct _AVD_AV1_SURFACE_ADDR {
    uint64_t Comp[4];
    uint64_t MotionField;
} AVD_AV1_SURFACE_ADDR;

typedef struct _AVD_AV1_PROGRAM_INFO {
    uint32_t                   HwVersion; /* 0 or >= 0x40000 -> REV4, < 0x40000 -> REV3 */
    const AVD_AV1_FRAME       *Frame;
    const AVD_AV1_PICTURE     *Cur;
    AVD_AV1_SURFACE_ADDR       CurAddr;
    const AVD_AV1_PICTURE     *Ref[AVD_AV1_REFS];
    AVD_AV1_SURFACE_ADDR       RefAddr[AVD_AV1_REFS];
    uint64_t                   Bitstream;
    uint64_t                   Y;
    uint64_t                   Uv;
    uint32_t                   BytesPerLine;
    uint64_t                   Seg;
    uint64_t                   PrevSeg;
    uint64_t                   Work;
    const AVD_AV1_WORK_LAYOUT *WorkLayout;
} AVD_AV1_PROGRAM_INFO;

typedef struct _AVD_AV1_DPB_SLOT {
    AVD_AV1_PICTURE Pic;
    AVD_COMP_LAYOUT Comp;
    uint64_t        CompIova;
    uint64_t        MotionFieldIova;
    uint64_t        SegMapIova;
    uint32_t        SegMapOff;
    uint32_t        SegMapSize;
    void           *UserCookie;
} AVD_AV1_DPB_SLOT;

typedef struct _AVD_AV1_CTX {
    uint32_t         Quirks;
    uint32_t         HwVersion;
    bool             HasSeqHdr;
    AVD_AV1_SEQ_HDR  SeqHdr;
    AVD_AV1_HDR_META HdrMeta;
    int32_t          RefMap[AVD_AV1_NUM_REF_SLOTS];
    bool             RefValid[AVD_AV1_NUM_REF_SLOTS];
    uint32_t         PrevFrameId;
    uint32_t         CurrentFrameId;
    AVD_AV1_DPB_SLOT Dpb[AVD_AV1_MAX_DPB_SLOTS];
} AVD_AV1_CTX;

/* Lifecycle & DPB management */
void    AvdAv1Init(AVD_AV1_CTX *ctx, uint32_t quirks);
void    AvdAv1ResetState(AVD_AV1_CTX *ctx);
int32_t AvdAv1PickFreeSlot(const AVD_AV1_CTX *ctx);
bool    AvdAv1SlotIsReferenced(const AVD_AV1_CTX *ctx, int32_t slot);
void    AvdAv1BindRefSlot(AVD_AV1_CTX *ctx, uint32_t slot, uint64_t slot_iova,
                          const AVD_AV1_FRAME_LAYOUT *flay, void *user_cookie);
void    AvdAv1EndFrame(AVD_AV1_CTX *ctx, const AVD_AV1_PIC_PARAMS *pic, int32_t curr_slot,
                       const AVD_AV1_CDFS *cdf_out);
bool    AvdAv1CommitShowExistingFrame(AVD_AV1_CTX *ctx, const AVD_AV1_PIC_PARAMS *pic,
                                      int32_t *out_slot);

/* Modular signed order-hint distance (AV1 Spec 5.9.3) */
int32_t AvdAv1RelativeDist(uint32_t order_hint_bits, int32_t a, int32_t b);

/* Parameter & reference validation (returns NULL on success, static error reason on failure) */
const char *AvdAv1CheckFrame(const AVD_AV1_PIC_PARAMS *pic,
                             const AVD_AV1_TILE_ENTRY *tiles, uint32_t tile_count,
                             size_t bitstream_size, AVD_AV1_FRAME *frame);
const char *AvdAv1CheckRef(const AVD_AV1_FRAME *frame, const AVD_AV1_PICTURE *ref);

/* Picture state & CDF management */
void AvdAv1InitPicture(const AVD_AV1_FRAME *frame,
                       const AVD_AV1_PICTURE *const ref[AVD_AV1_REFS],
                       AVD_AV1_PICTURE *cur);
void AvdAv1DefaultCdfs(AVD_AV1_CDFS *cdfs, uint32_t base_qindex);
void AvdAv1LoadCdfs(const AVD_AV1_FRAME *frame,
                    const AVD_AV1_PICTURE *const ref[AVD_AV1_REFS],
                    AVD_AV1_CDFS *cdfs);
int  AvdAv1PrevSegmentRef(const AVD_AV1_FRAME *frame,
                          const AVD_AV1_PICTURE *const ref[AVD_AV1_REFS]);

/* Buffer & work layouts */
uint32_t AvdAv1SegmentMapSize(uint32_t coded_w, uint32_t coded_h);
uint32_t AvdAv1MotionFieldSize(uint32_t coded_w, uint32_t coded_h);
bool     AvdAv1CalcFrameLayout(uint32_t upscaled_w, uint32_t coded_h, uint32_t bit_depth,
                               AVD_AV1_FRAME_LAYOUT *out);
void     AvdAv1WorkLayout(const AVD_AV1_FRAME *frame, AVD_AV1_WORK_LAYOUT *layout);

/* Hardware instruction stream builder (APPLE_AVD_CODEC_AV1, PpKicks = tile_cols * tile_rows).
 * Returns word count on success, or 0 if program does not fit max_words. */
uint32_t AvdAv1BuildProgram(const AVD_AV1_PROGRAM_INFO *info,
                            uint32_t *words, uint32_t max_words,
                            uint32_t *out_pp_kicks);

#ifdef __cplusplus
}
#endif

#endif /* AVD_AV1_CORE_H_ */
