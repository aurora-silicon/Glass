/* SPDX-License-Identifier: MIT */

#include "AppleCodecPlane.h"

#include <string.h>

void CodecCopyPlane(uint8_t *Target, uint32_t TargetStride, const uint8_t *Source, uint32_t SourceStride,
                    uint32_t Bytes, uint32_t Rows)
{
    uint32_t y;

    for (y = 0; y < Rows; y++) {
        memcpy(Target + (size_t)y * TargetStride, Source + (size_t)y * SourceStride, Bytes);
    }
}

void CodecPadPlane(uint8_t *Plane, uint32_t Stride, uint32_t Bytes, uint32_t Rows, uint32_t StoredRows,
                   uint32_t Pixel)
{
    uint32_t x, y;

    if (Bytes < Pixel || Bytes > Stride || Rows == 0u) {
        return;
    }
    for (y = 0; y < Rows; y++) {
        uint8_t *Row = Plane + (size_t)y * Stride;

        for (x = Bytes; x < Stride; x++) {
            Row[x] = Row[x - Pixel];
        }
    }
    for (; y < StoredRows; y++) {
        memcpy(Plane + (size_t)y * Stride, Plane + (size_t)(Rows - 1u) * Stride, Stride);
    }
}
