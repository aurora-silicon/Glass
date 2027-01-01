/* SPDX-License-Identifier: MIT */
/* The camera effects on one NV12 picture: noise filter, then Center Stage. No Windows calls. */
#ifndef AURORA_CAMERA_EFFECTS_H
#define AURORA_CAMERA_EFFECTS_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The closest view is a third of the picture; closer has too little detail. */
#define CAMERA_EFFECTS_MAX_ZOOM 3.0f

enum camera_view {
	CAMERA_VIEW_FIXED,  /* the window in the settings */
	CAMERA_VIEW_FOLLOW, /* Center Stage: follow the faces */
};

/* Part of the picture, as fractions of its width and height. */
struct camera_window {
	float x, y, size;
};

struct desk_view_params;

struct camera_settings {
	bool clean;     /* noise filter */
	bool desk_view; /* ultra-wide lens dewarp + top-down desk homography */
	const struct desk_view_params *desk_params; /* NULL uses J813/IMX958 defaults */
	enum camera_view view;
	struct camera_window window;
};

struct camera_effects;

/* Even sizes, 32 to 4096. NULL: bad size or no memory. */
struct camera_effects *camera_effects_create(uint32_t width, uint32_t height);
void camera_effects_destroy(struct camera_effects *);
/* Forget earlier pictures and faces. */
void camera_effects_reset(struct camera_effects *);

/*
 * Changes the picture in place. time_ns only has to move forward. shown (may
 * be NULL) gets the part of the camera picture that is visible now. false: an
 * effect could not run; the picture is still complete.
 */
bool camera_effects_run(struct camera_effects *, uint8_t *y, uint32_t stride_y,
			uint8_t *uv, uint32_t stride_uv, uint64_t time_ns,
			const struct camera_settings *, struct camera_window *shown);

#ifdef __cplusplus
}
#endif
#endif
