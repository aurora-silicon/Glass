/* SPDX-License-Identifier: MIT */
/*
 * AvdAv1Grain.h - Clean-room MIT C11 AV1 film grain synthesis (AV1 Spec 7.18.3)
 * for 4:2:0 8-bit NV12 and 10-bit P010 output frames.
 *
 * Apple AVD hardware outputs clean (grain-free) pictures so reference surfaces
 * remain uncorrupted; film grain is synthesized strictly into a separate output
 * copy for displayed frames (both show_frame == 1 and show_existing_frame == 1).
 */
#ifndef AVD_AV1_GRAIN_H_
#define AVD_AV1_GRAIN_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AvdAv1Core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Planar 4:2:0 image in NV12 (8-bit) or P010 (10-bit left-aligned in uint16_t). */
typedef struct _AVD_AV1_GRAIN_IMAGE {
    uint8_t *Y;
    uint8_t *Uv;
    size_t   Pitch; /* stride of both Y and UV planes, in bytes */
} AVD_AV1_GRAIN_IMAGE;

/* Working memory bytes required by AvdAv1ApplyGrain() for the given width. */
size_t AvdAv1GrainWorkSize(uint32_t width);

/* Synthesizes film grain while copying src to dst (must not overlap).
 * Uses ARM64 NEON acceleration when compiled for aarch64.
 * Returns false (leaving dst untouched) if parameters or image pointers are invalid. */
bool AvdAv1ApplyGrain(const AVD_AV1_FILM_GRAIN *fg, uint32_t bit_depth,
                      uint32_t width, uint32_t height,
                      const AVD_AV1_GRAIN_IMAGE *src,
                      const AVD_AV1_GRAIN_IMAGE *dst, void *work);

/* Scalar reference implementation (identical output to AvdAv1ApplyGrain). */
bool AvdAv1ApplyGrainScalar(const AVD_AV1_FILM_GRAIN *fg, uint32_t bit_depth,
                            uint32_t width, uint32_t height,
                            const AVD_AV1_GRAIN_IMAGE *src,
                            const AVD_AV1_GRAIN_IMAGE *dst, void *work);

#ifdef __cplusplus
}
#endif

#endif /* AVD_AV1_GRAIN_H_ */
