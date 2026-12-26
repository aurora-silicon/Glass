/* SPDX-License-Identifier: MIT */
#ifndef APPLE_CODEC_PLANE_H
#define APPLE_CODEC_PLANE_H

#include <stddef.h>
#include <stdint.h>

/* Row copies, for both directions. */
void CodecCopyPlane(uint8_t *Target, uint32_t TargetStride, const uint8_t *Source, uint32_t SourceStride,
                    uint32_t Bytes, uint32_t Rows);

/*
 * Fills what lies between the picture and the end of its last macroblocks with
 * the picture's edge: an engine may encode those pixels too, and they must not
 * be left over from another job. Pixel is the size of one sample or CbCr pair.
 */
void CodecPadPlane(uint8_t *Plane, uint32_t Stride, uint32_t Bytes, uint32_t Rows, uint32_t StoredRows,
                   uint32_t Pixel);

#endif
