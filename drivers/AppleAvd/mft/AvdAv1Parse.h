/* SPDX-License-Identifier: MIT */
/*
 * AvdAv1Parse.h - Clean-room MIT C11 AV1 OBU / av1C bitstream parser
 * (AV1 Spec Sections 4.10, 5.3, 5.5, 5.8, 5.9, 5.10, 5.11, and 7.8).
 *
 * Bounds-checked, fuzz-safe, zero-UB parser that decodes Temporal Unit OBU
 * streams (including multi-frame TUs with invisible altrefs and
 * show_existing_frame) into AVD_AV1_PIC_PARAMS + AVD_AV1_TILE_ENTRY ready
 * for AvdAv1Core and Apple Silicon AVD hardware submission.
 */
#ifndef AVD_AV1_PARSE_H_
#define AVD_AV1_PARSE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AvdAv1Core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* OBU types (AV1 Spec 6.2.2) */
#define AVD_AV1_OBU_SEQUENCE_HEADER        1u
#define AVD_AV1_OBU_TEMPORAL_DELIMITER     2u
#define AVD_AV1_OBU_FRAME_HEADER           3u
#define AVD_AV1_OBU_TILE_GROUP             4u
#define AVD_AV1_OBU_METADATA               5u
#define AVD_AV1_OBU_FRAME                  6u
#define AVD_AV1_OBU_REDUNDANT_FRAME_HEADER 7u
#define AVD_AV1_OBU_TILE_LIST              8u
#define AVD_AV1_OBU_PADDING                15u

/* Metadata types (AV1 Spec 6.7.1) */
#define AVD_AV1_META_HDR_CLL               1u
#define AVD_AV1_META_HDR_MDCV              2u

typedef enum _AVD_AV1_PARSE_RESULT {
    AVD_AV1_PARSE_EOF         = 0,  /* No more frames in Temporal Unit */
    AVD_AV1_PARSE_FRAME       = 1,  /* One complete frame (or show_existing_frame) parsed */
    AVD_AV1_PARSE_ERROR       = -1, /* Malformed / truncated / out-of-bounds bitstream */
    AVD_AV1_PARSE_UNSUPPORTED = -2, /* Valid AV1 feature unsupported by AVD HW (e.g. High/4:4:4/12b/TILE_LIST) */
} AVD_AV1_PARSE_RESULT;

typedef struct _AVD_AV1_AV1C_INFO {
    uint8_t         Profile;
    uint8_t         Level;
    uint8_t         Tier;
    uint8_t         BitDepth;
    bool            MonoChrome;
    bool            SubsamplingX;
    bool            SubsamplingY;
    bool            HasSeqHdr;
    AVD_AV1_SEQ_HDR SeqHdr;
} AVD_AV1_AV1C_INFO;

typedef struct _AVD_AV1_PARSED_FRAME {
    AVD_AV1_PIC_PARAMS Pic;
    AVD_AV1_TILE_ENTRY Tiles[AVD_AV1_MAX_TILES];
    uint32_t           TileCount;
    bool               HasVui;
    AVD_VUI_INFO       Vui;
} AVD_AV1_PARSED_FRAME;

typedef struct _AVD_AV1_TU_ITER {
    const uint8_t *Data;
    size_t         Size;
    size_t         Pos;
    bool           Error;
} AVD_AV1_TU_ITER;

/* Decode AV1 Spec 4.10.5 unsigned LEB128 (<= 8 bytes, value <= 0xFFFFFFFF). */
bool AvdAv1ReadLeb128(const uint8_t *data, size_t size, size_t *pos, uint32_t *out_val);

/* Parse optional av1C box (ISO/IEC 14496-12 / AV1-ISOBMFF) or raw sequence header OBUs.
 * Returns AVD_AV1_PARSE_FRAME on success, AVD_AV1_PARSE_UNSUPPORTED on non-Main/12-bit/non-4:2:0,
 * or AVD_AV1_PARSE_ERROR on malformed extradata. */
AVD_AV1_PARSE_RESULT AvdAv1ParseExtradata(AVD_AV1_CTX *ctx, const uint8_t *data, size_t size,
                                          AVD_AV1_AV1C_INFO *out);

/* Parse an OBU_SEQUENCE_HEADER payload. */
AVD_AV1_PARSE_RESULT AvdAv1ParseSequenceHeader(const uint8_t *payload, size_t size,
                                               AVD_AV1_SEQ_HDR *out);

/* AV1 Spec 7.8 set_frame_refs() short reference frame signaling helper. */
void AvdAv1SetFrameRefs(uint8_t order_hint_bits, uint8_t order_hint,
                        uint8_t last_frame_idx, uint8_t gold_frame_idx,
                        const uint8_t ref_order_hint[AVD_AV1_NUM_REF_SLOTS],
                        uint8_t out_ref_frame_idx[AVD_AV1_REFS]);

/* Initialize a streaming Temporal Unit iterator over one Media Foundation sample buffer. */
void AvdAv1TuIterInit(AVD_AV1_TU_ITER *it, const uint8_t *data, size_t size);

/* Parse the next complete frame (or show_existing_frame) from the Temporal Unit.
 * Updates ctx->SeqHdr and ctx->HdrMeta when encountered, without mutating DPB/RefMap
 * (caller commits RefMap updates via AvdAv1EndFrame / AvdAv1CommitShowExistingFrame). */
AVD_AV1_PARSE_RESULT AvdAv1ParseNextFrame(AVD_AV1_CTX *ctx, AVD_AV1_TU_ITER *it,
                                          AVD_AV1_PARSED_FRAME *out);

#ifdef __cplusplus
}
#endif

#endif /* AVD_AV1_PARSE_H_ */
