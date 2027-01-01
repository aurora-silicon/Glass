/* SPDX-License-Identifier: MIT */
/* Camera noise filter for NV12, from camera-denoise. One thread, no allocation while it runs. */
#ifndef AURORA_NOISE_FILTER_H
#define AURORA_NOISE_FILTER_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NOISE_FILTER_MAX_SIZE 8192

/* One NV12 picture: a luma plane and an interleaved half-height CbCr plane. */
struct noise_frame {
	uint8_t *y;
	uint8_t *uv;
	int width;
	int height;
	int stride_y;
	int stride_uv;
};

struct noise_filter;

/* Even sizes from 16. NULL: bad size or no memory. */
struct noise_filter *noise_filter_create(int width, int height);
void noise_filter_destroy(struct noise_filter *);
/* Forget the earlier pictures (stream start, format change, time jump). */
void noise_filter_reset(struct noise_filter *);
/*
 * in and out: same size, separate memory. strength 0..1 blends the result with
 * the input. false: the arguments do not fit, out was not written.
 */
bool noise_filter_run(struct noise_filter *, const struct noise_frame *in,
		      struct noise_frame *out, float strength);
/* Estimated luma noise of the last picture, in 8-bit steps. */
float noise_filter_sigma(const struct noise_filter *);

#ifdef __cplusplus
}
#endif
#endif
