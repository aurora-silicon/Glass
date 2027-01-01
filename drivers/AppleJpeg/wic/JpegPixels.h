/* SPDX-License-Identifier: MIT */
/*
 * JpegPixels.h - the parts of the JPEG plug-in that need no Windows: is a file
 * whole, and the engine's planes as the BGR rows a program asks for.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "../AppleJpegCore.h"

/*
 * JpegParse for the plug-in: also JpegNotSupported without Huffman tables, as
 * the driver wants them in the file, and for red, green and blue.
 */
JPEG_RESULT JpegFileHeader(const uint8_t *Data, size_t Bytes, JPEG_PICTURE *Picture);

/*
 * 1 if the engine may have this file: baseline, Y'CbCr or grey, and whole, which
 * means every restart marker in its place and an end marker behind the picture.
 * *Used is the length up to that marker; a phone puts more pictures behind it.
 */
int JpegFileIsWhole(const uint8_t *Data, size_t Bytes, JPEG_PICTURE *Picture, size_t *Used);

/* A decoded picture: Y, and CbCr pairs in the sampling of the JPEG. */
typedef struct _JPEG_PIXELS {
    JPEG_PICTURE Picture;
    const uint8_t *Luma;
    const uint8_t *Chroma;
    uint32_t LumaStride;
    uint32_t ChromaStride;
} JPEG_PIXELS;

/*
 * Columns First to First + Count of a row as blue, green, red. Colour between
 * two samples is weighted by distance, and the numbers are those of libjpeg.
 */
void JpegRowToBgr(const JPEG_PIXELS *Pixels, uint32_t Row, uint32_t First, uint32_t Count, uint8_t *Bgr);
