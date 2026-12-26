/* SPDX-License-Identifier: MIT */
/*
 * Finds faces in a small grey picture with the YuNet network
 * (Copyright (c) 2020 Shiqi Yu, MIT; see face-model.py). Plain C, no
 * threads, no allocation after face_find_create().
 */
#ifndef AURORA_FACE_FIND_H
#define AURORA_FACE_FIND_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Pixels of the grey picture; the box may reach over its edge. */
struct face_box {
	float x, y, w, h;
	float score;
};

struct face_find;

/* width and height of the grey picture, 32..1024 each. NULL: bad size or no memory. */
struct face_find *face_find_create(uint32_t width, uint32_t height);
void face_find_destroy(struct face_find *);

/*
 * Best boxes first. Boxes under min_score are left out, and so are boxes that
 * share more than max_overlap (intersection over union) with a better one.
 */
unsigned face_find_run(struct face_find *, const uint8_t *grey, uint32_t stride,
		       float min_score, float max_overlap,
		       struct face_box *boxes, unsigned max_boxes);

#ifdef __cplusplus
}
#endif
#endif
