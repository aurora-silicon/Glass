/* SPDX-License-Identifier: MIT */
/* What a player needs to know about a ProRes stream, and the pictures it can show. No Windows code here. */
#ifndef PRORES_MEDIA_H
#define PRORES_MEDIA_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct _PRORES_MEDIA {
    uint32_t Width;
    uint32_t Height;
    uint32_t Interlaced;
    uint32_t HasColour;
    uint32_t FullRange;         /* 0 to 255 instead of 16 to 235 */
    uint16_t Primaries;         /* colour codes of ITU-T H.273 */
    uint16_t Transfer;
    uint16_t Matrix;
} PRORES_MEDIA;

/* The sample description box ("stsd") of a QuickTime or MP4 file. 0: it has no ProRes picture. */
int ProResMediaParse(const uint8_t *Box, uint32_t Bytes, PRORES_MEDIA *Media);

/* Bytes of a 4:2:0 picture of Height rows, rounded up to an even number, of Stride bytes each. */
uint64_t ProResMediaBytes(uint32_t Stride, uint32_t Height);

/*
 * The number of luma rows of a program's two-dimensional 4:2:0 buffer: its CbCr rows start behind all of them. It can have
 * more than the picture's Rows of Row bytes, and padding at its end. Length is all of it, Tight what it holds without any
 * padding. 0: too small, or its rows cannot be told.
 */
uint32_t ProResMediaRows(uint32_t Pitch, uint32_t Length, uint32_t Tight, uint32_t Row, uint32_t Rows);

/*
 * 4:2:0 out of the engine's picture: Sample is 1 (NV12) or 2 (P010) bytes, Is444 the chroma of the source.
 * Width and Height are the picture's; the target has them rounded up to even numbers, and so has a row of 4:2:2 chroma.
 */
typedef struct _PRORES_HALVE {
    const uint8_t *Luma;
    const uint8_t *Chroma;
    uint32_t LumaStride;
    uint32_t ChromaStride;
    uint8_t *TargetLuma;
    uint8_t *TargetChroma;
    uint32_t TargetStride;
    uint32_t Width;
    uint32_t Height;
    uint32_t Sample;
    uint32_t Is444;
} PRORES_HALVE;

void ProResMediaHalve(const PRORES_HALVE *Job);

#ifdef __cplusplus
}
#endif
#endif
