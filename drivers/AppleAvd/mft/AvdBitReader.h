/* SPDX-License-Identifier: MIT */
/*
 * AvdBitReader.h - Bounds-checked RBSP / emulation-prevention-byte /
 * Exp-Golomb bitstream parser and Annex-B / AVCC / HVCC NAL unit framer.
 *
 * Designed to be fuzz-safe on hostile or truncated input: zero OOB reads,
 * zero undefined shifts, sticky error flag, and exact raw-byte offset tracking
 * across emulation prevention bytes (00 00 03) for AVD hardware DMA.
 */
#ifndef AVD_BIT_READER_H_
#define AVD_BIT_READER_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct _AVD_BIT_READER {
    const uint8_t *Data;
    size_t         Size;
    size_t         BytePos;       /* next unread raw byte index in Data */
    size_t         CurByteRawPos; /* raw byte index of CurByte */
    uint8_t        CurByte;       /* current partially-consumed byte */
    uint8_t        BitsLeft;      /* unread bits remaining in CurByte (0..8) */
    uint8_t        ZeroCount;     /* consecutive 0x00 bytes seen in raw stream */
    size_t         RbspEndByte;   /* raw byte index containing RBSP trailing stop bit */
    uint8_t        RbspEndBit;    /* 0..7 MSB-first index of stop bit inside RbspEndByte */
    bool           HasRbspEnd;
    bool           Error;
} AVD_BIT_READER;

/* Initialize reader over an escaped NAL payload (after the NAL header bytes). */
void     AvdBrInit(AVD_BIT_READER *br, const uint8_t *data, size_t size);

/* Read 1 bit (0 or 1); sets Error and returns 0 on EOF. */
uint32_t AvdBrReadBit(AVD_BIT_READER *br);

/* Read n bits (0..32); sets Error and returns 0 on EOF or n > 32. */
uint32_t AvdBrReadBits(AVD_BIT_READER *br, uint32_t n);

/* Skip n bits safely without reading into a 32-bit accumulator. */
void     AvdBrSkipBits(AVD_BIT_READER *br, uint32_t n);

/* Read unsigned Exp-Golomb ue(v); rejects >= 32 leading zeros without UB. */
uint32_t AvdBrReadUe(AVD_BIT_READER *br);

/* Read signed Exp-Golomb se(v); rejects overflow without UB. */
int32_t  AvdBrReadSe(AVD_BIT_READER *br);

/* Align to next byte boundary (returns number of padding bits consumed, 0..7).
 * If require_ones is true (H.264 CABAC alignment), sets Error if any skipped bit is 0. */
uint32_t AvdBrByteAlign(AVD_BIT_READER *br, bool require_ones);

/* HEVC byte_alignment(): reads 1 alignment_bit_equal_to_one, then zeros to byte boundary. */
bool     AvdBrHevcByteAlign(AVD_BIT_READER *br);

/* ITU-T H.264 7.2 more_rbsp_data(): true iff unread bits remain before trailing stop bit. */
bool     AvdBrMoreRbspData(const AVD_BIT_READER *br);

/* Exact raw byte offset & bit offset (0..7) in Data for AVD hardware DMA handoff.
 * When BitsLeft == 0 (byte aligned), *out_raw_byte = BytePos and *out_bit_off = 0.
 * When BitsLeft > 0, *out_raw_byte = CurByteRawPos and *out_bit_off = 8 - BitsLeft. */
void     AvdBrGetRawPos(const AVD_BIT_READER *br, size_t *out_raw_byte, uint32_t *out_bit_off);

/* ---------------- NAL Unit Framing (Annex-B & AVCC/HVCC) ---------------- */

typedef struct _AVD_NAL_SLICE {
    const uint8_t *Data; /* points at first NAL header byte (start code stripped) */
    size_t         Size; /* NAL length in bytes (excluding start code / length prefix) */
} AVD_NAL_SLICE;

typedef struct _AVD_NAL_ITER {
    const uint8_t *Data;
    size_t         Size;
    size_t         Pos;
    uint8_t        LengthSize; /* 0 = Annex-B start codes; 1, 2, or 4 = AVCC/HVCC length prefix */
    bool           Error;
} AVD_NAL_ITER;

void AvdNalIterInitAnnexB(AVD_NAL_ITER *it, const uint8_t *data, size_t size);
bool AvdNalIterInitLengthPrefixed(AVD_NAL_ITER *it, const uint8_t *data, size_t size,
                                  uint8_t nal_length_size);
bool AvdNalIterNext(AVD_NAL_ITER *it, AVD_NAL_SLICE *out);

/* Detect whether a sample buffer looks like Annex-B (starts with 00 00 01 or 00 00 00 01). */
bool AvdIsAnnexB(const uint8_t *data, size_t size);

typedef enum _AVD_NAL_FRAMING_MODE {
    AVD_NAL_FRAMING_ANNEX_B = 0,
    AVD_NAL_FRAMING_LENGTH_PREFIXED = 1,
    AVD_NAL_FRAMING_RAW_SINGLE = 2,
} AVD_NAL_FRAMING_MODE;

/* Select NAL framing mode honoring input subtype (AVC1/HVC1) and MF_MT_MPEG2_FLAGS
 * BEFORE consulting AvdIsAnnexB() so 4-byte length-prefixed NALs of 256..511 bytes
 * (00 00 01 XX) or 1 byte (00 00 00 01) are never misparsed as Annex-B. */
AVD_NAL_FRAMING_MODE AvdSelectNalFraming(bool subtype_is_length_prefixed,
                                         uint8_t mpeg2_nal_len_size,
                                         uint8_t extradata_nal_len_size,
                                         const uint8_t *data, size_t size,
                                         uint8_t *out_len_size);

/* Callback used when iterating parameter-set NALs inside avcC / hvcC extradata. */
typedef bool (*AVD_EXTRADATA_NAL_CB)(void *ctx, const uint8_t *nal, size_t size);

/* Parse 2-byte big-endian length-prefixed sequence header blobs (MF MPEG2VIDEOINFO). */
bool AvdParseLen2Extradata(const uint8_t *data, size_t size,
                           AVD_EXTRADATA_NAL_CB cb, void *ctx);

/* Parse ISO/IEC 14496-15 AVCDecoderConfigurationRecord (avcC), invoking cb for each SPS/PPS
 * and writing the lengthSizeMinusOne + 1 (1, 2, or 4) to *out_nal_length_size. */
bool AvdParseAvccExtradata(const uint8_t *data, size_t size,
                           uint8_t *out_nal_length_size,
                           AVD_EXTRADATA_NAL_CB cb, void *ctx);

/* Parse ISO/IEC 14496-15 HEVCDecoderConfigurationRecord (hvcC), invoking cb for each VPS/SPS/PPS
 * and writing lengthSizeMinusOne + 1 (1, 2, or 4) to *out_nal_length_size. */
bool AvdParseHvccExtradata(const uint8_t *data, size_t size,
                           uint8_t *out_nal_length_size,
                           AVD_EXTRADATA_NAL_CB cb, void *ctx);

#ifdef __cplusplus
}
#endif

#endif /* AVD_BIT_READER_H_ */
