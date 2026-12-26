/* SPDX-License-Identifier: MIT */
#ifndef AURORA_FRAMING_H
#define AURORA_FRAMING_H
/* Center Stage: a crop window that follows the faces in the wide camera
 * picture, scaled back up to the full size. From camera-denoise (src/framing);
 * keep the numbers the same as there. */
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Every tuning constant of the framing, in one place. Positions are fractions
 * of the frame (0..1), zoom is output size / window size, times are seconds.
 * Pan and zoom follow their goal with a critically damped spring (no
 * overshoot, smooth start and stop), speed limited. The goal only moves when
 * the faces' target leaves a dead zone around it, so detector noise and small
 * head movements do not shake the picture. */
struct framing_params {
	/* Detection */
	uint32_t detect_width;     /* luma is downscaled to this width (px) */
	float detect_interval;     /* seconds between detections (<= 10 Hz) */
	float score_threshold;     /* YuNet confidence for a face */
	float nms_threshold;       /* YuNet non-maximum suppression IoU */
	uint32_t max_faces;        /* YuNet top-k */
	uint32_t confirm;          /* consecutive detections before faces count */
	float min_face;            /* faces narrower than this (frame width) are ignored */
	/* Head-and-shoulders box from a face box, in face widths/heights */
	float hs_width;            /* total width, centred on the face */
	float hs_above;            /* headroom above the face top */
	float hs_below;            /* body below the face bottom (shoulders) */
	float margin;              /* extra scale on the union of all people */
	/* Behaviour */
	float lost_timeout;        /* no faces this long: ease back to default */
	float deadzone_pan;        /* goal moves when target is off by more than
	                              this fraction of the window size */
	float deadzone_zoom;       /* ... or the zoom differs by more than this
	                              (natural log, 0.1 = ~10 %) */
	/* Follower */
	float pan_omega;           /* spring rate, rad/s (settles in ~5/omega) */
	float zoom_omega;
	float pan_speed;           /* max pan speed, frame widths/heights per s */
	float zoom_speed;          /* max zoom speed, natural log per s */
	float max_step;            /* longest time step integrated at once (s) */
};

void framing_params_default(struct framing_params *);

/* A detected face, fractions of the full frame. */
struct face { float x, y, w, h, score; };

/* Source rectangle in pixels of the full frame (fractional allowed). */
struct window { double x, y, w, h; };

struct axis { double pos, vel, goal; };

struct framer {
	struct framing_params p;
	uint32_t width, height;
	float zoom_min, zoom_max, zoom_default, zoom_manual;
	struct axis cx, cy, lz;   /* centre x/y (fraction), ln(zoom) */
	uint64_t last_pts, last_face;
	uint32_t hits;
	int started, have_faces;
};

/* zoom_manual 0 = automatic. Zoom limits are clamped to >= 1. */
void framer_init(struct framer *, const struct framing_params *,
		     uint32_t width, uint32_t height, float zoom_min, float zoom_max,
		     float zoom_default, float zoom_manual);
/* Back to the default view at once (stream restart, timestamp jump). */
void framer_reset(struct framer *);
/* Feed one detection result (n may be 0) taken at pts. */
void framer_faces(struct framer *, const struct face *, unsigned n, uint64_t pts_ns);
/* Advance the follower to pts and return the window to show. */
void framer_step(struct framer *, uint64_t pts_ns, struct window *);
/* Current goal as a window (for tests and logs). */
void framer_goal(const struct framer *, struct window *);

/* Crop + scale of a tightly packed NV12 frame: the window of `in` becomes the
 * whole of `out` (same width x height). */
struct scaler {
	uint32_t width, height;
	int32_t *xi;    /* per output column: left source index */
	uint16_t *xf;   /* per output column: weight of the right sample, /256 */
	uint16_t *row;  /* vertically blended source row */
};
int scaler_init(struct scaler *, uint32_t width, uint32_t height);
void scaler_free(struct scaler *);
void nv12_crop_scale(struct scaler *, const uint8_t *in, uint8_t *out,
			 const struct window *);
#ifdef __cplusplus
}
#endif
#endif
