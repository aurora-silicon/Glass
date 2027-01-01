/* SPDX-License-Identifier: MIT */
#include "camera-effects.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "desk-view.h"
#include "face-find.h"
#include "framing.h"
#include "noise-filter.h"

/* As on Linux: the whole view at 1, a closer look when nobody is in it. */
#define ZOOM_NOBODY 1.5f
#define FRAME_NS 33333333u
#define MAX_FACES 16u

struct camera_effects {
	uint32_t width, height;
	size_t bytes; /* of a tightly packed picture */
	uint8_t *copy, *clean;
	struct noise_filter *noise;
	struct desk_view *desk;
	struct desk_view_params desk_params;
	bool has_desk_params;
	bool cleaning;

	struct framer framer;
	struct scaler scaler;
	struct face_find *faces;
	uint8_t *small; /* grey picture for the face search */
	uint32_t small_w, small_h;
	bool following, searched;
	uint64_t last_search;

	uint64_t last_in, now;
	bool started;
};

struct camera_effects *camera_effects_create(uint32_t width, uint32_t height)
{
	struct camera_effects *e;

	if (width < 32u || height < 32u || width > 4096u || height > 4096u ||
	    ((width | height) & 1u))
		return NULL;
	e = calloc(1, sizeof(*e));
	if (!e)
		return NULL;
	e->width = width;
	e->height = height;
	e->bytes = (size_t)width * height * 3u / 2u;
	e->copy = malloc(e->bytes);
	if (!e->copy) {
		camera_effects_destroy(e);
		return NULL;
	}
	return e;
}

void camera_effects_destroy(struct camera_effects *e)
{
	if (!e)
		return;
	noise_filter_destroy(e->noise);
	desk_view_destroy(e->desk);
	face_find_destroy(e->faces);
	scaler_free(&e->scaler);
	free(e->copy);
	free(e->clean);
	free(e->small);
	free(e);
}

static void forget_faces(struct camera_effects *e)
{
	framer_reset(&e->framer);
	e->searched = false;
}

void camera_effects_reset(struct camera_effects *e)
{
	if (!e)
		return;
	noise_filter_reset(e->noise);
	forget_faces(e);
	e->started = false;
}

/* The parts Center Stage needs, made when it is first used. */
static bool prepare_framing(struct camera_effects *e)
{
	struct framing_params p;

	if (e->scaler.xi && e->faces && e->small)
		return true;
	framing_params_default(&p);
	framer_init(&e->framer, &p, e->width, e->height, 1.0f, CAMERA_EFFECTS_MAX_ZOOM,
		    ZOOM_NOBODY, 0.0f);
	e->small_w = p.detect_width < e->width ? p.detect_width : e->width;
	e->small_h = (uint32_t)lround((double)e->height * e->small_w / e->width);
	if (!e->scaler.xi && scaler_init(&e->scaler, e->width, e->height))
		return false;
	if (!e->faces)
		e->faces = face_find_create(e->small_w, e->small_h);
	if (!e->small)
		e->small = malloc((size_t)e->small_w * e->small_h);
	return e->faces && e->small;
}

/* Mean of the pixels under each small one, limited range stretched to full. */
static void shrink(struct camera_effects *e, const uint8_t *y, uint32_t stride)
{
	uint32_t sx, sy, i, j;

	for (sy = 0; sy < e->small_h; sy++) {
		const uint32_t y0 = sy * e->height / e->small_h;
		uint32_t y1 = (sy + 1u) * e->height / e->small_h;

		if (y1 == y0)
			y1++;
		for (sx = 0; sx < e->small_w; sx++) {
			const uint32_t x0 = sx * e->width / e->small_w;
			uint32_t x1 = (sx + 1u) * e->width / e->small_w;
			uint32_t sum = 0, n;
			int v;

			if (x1 == x0)
				x1++;
			for (j = y0; j < y1; j++)
				for (i = x0; i < x1; i++)
					sum += y[(size_t)j * stride + i];
			n = (y1 - y0) * (x1 - x0);
			v = (int)((sum * 2u + n) / (n * 2u));
			v = ((v - 16) * 255 + 109) / 219;
			e->small[(size_t)sy * e->small_w + sx] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
		}
	}
}

static void search_faces(struct camera_effects *e, const uint8_t *y, uint32_t stride)
{
	const struct framing_params *p = &e->framer.p;
	struct face_box boxes[MAX_FACES];
	struct face faces[MAX_FACES];
	unsigned n, i;

	shrink(e, y, stride);
	n = face_find_run(e->faces, e->small, e->small_w, p->score_threshold,
			  p->nms_threshold, boxes, MAX_FACES);
	for (i = 0; i < n; i++)
		faces[i] = (struct face) {
			boxes[i].x / (float)e->small_w, boxes[i].y / (float)e->small_h,
			boxes[i].w / (float)e->small_w, boxes[i].h / (float)e->small_h,
			boxes[i].score,
		};
	framer_faces(&e->framer, faces, n, e->now);
}

/* Our own clock: follows the pictures' times and never stands still or goes back. */
static void advance(struct camera_effects *e, uint64_t time_ns)
{
	if (!e->started)
		e->now = time_ns ? time_ns : FRAME_NS;
	else if (time_ns > e->last_in)
		e->now += time_ns - e->last_in;
	else
		e->now += FRAME_NS;
	e->last_in = time_ns;
	e->started = true;
}

static void copy_planes(uint8_t *y_to, uint32_t y_to_stride, uint8_t *uv_to, uint32_t uv_to_stride,
			const uint8_t *y, uint32_t y_stride, const uint8_t *uv, uint32_t uv_stride,
			uint32_t width, uint32_t height)
{
	uint32_t row;

	for (row = 0; row < height; row++)
		memcpy(y_to + (size_t)row * y_to_stride, y + (size_t)row * y_stride, width);
	for (row = 0; row < height / 2u; row++)
		memcpy(uv_to + (size_t)row * uv_to_stride, uv + (size_t)row * uv_stride, width);
}

static float limit(float v, float lo, float hi)
{
	return !(v > lo) ? lo : v > hi ? hi : v;
}

static bool desk_params_equal(const struct desk_view_params *a,
			      const struct desk_view_params *b)
{
	return a->sensor_w == b->sensor_w &&
	       a->sensor_h == b->sensor_h &&
	       a->focal_px == b->focal_px &&
	       a->radial_k1 == b->radial_k1 &&
	       a->radius_limit == b->radius_limit &&
	       a->tilt_up_deg == b->tilt_up_deg &&
	       a->z_near == b->z_near &&
	       a->z_far == b->z_far;
}

bool camera_effects_run(struct camera_effects *e, uint8_t *y, uint32_t stride_y,
			uint8_t *uv, uint32_t stride_uv, uint64_t time_ns,
			const struct camera_settings *set, struct camera_window *shown)
{
	const uint32_t w = e->width, h = e->height;
	const size_t luma = (size_t)w * h;
	const bool tight = stride_y == w && stride_uv == w && uv == y + luma;
	struct window win = { 0, 0, w, h };
	const uint8_t *now; /* the picture so far, tightly packed */
	bool ok = true, crop, clean = set->clean, desk = set->desk_view;

	advance(e, time_ns);

	if (!desk && set->view == CAMERA_VIEW_FOLLOW) {
		if (!prepare_framing(e)) {
			ok = false;
		} else if (!e->following) {
			e->following = true;
			forget_faces(e);
		}
	} else {
		const float size = limit(set->window.size, 1.0f / CAMERA_EFFECTS_MAX_ZOOM, 1.0f);

		e->following = false;
		win.w = (double)size * w;
		win.h = (double)size * h;
		win.x = (double)limit(set->window.x, 0.0f, 1.0f - size) * w;
		win.y = (double)limit(set->window.y, 0.0f, 1.0f - size) * h;
	}
	crop = e->following || win.w < w || win.h < h;
	if (crop && !e->following && !e->scaler.xi && scaler_init(&e->scaler, w, h)) {
		crop = ok = false;
		win = (struct window) { 0, 0, w, h };
	}

	if (desk) {
		struct desk_view_params want_params;

		if (set->desk_params)
			want_params = *set->desk_params;
		else
			desk_view_params_default(&want_params);

		if (e->desk && (!e->has_desk_params || !desk_params_equal(&e->desk_params, &want_params))) {
			desk_view_destroy(e->desk);
			e->desk = NULL;
			e->has_desk_params = false;
		}
		if (!e->desk) {
			e->desk = desk_view_create(w, h, &want_params);
			if (!e->desk) {
				desk = ok = false;
			} else {
				e->desk_params = want_params;
				e->has_desk_params = true;
			}
		}
	}

	if (clean && !e->noise)
		e->noise = noise_filter_create((int)w, (int)h);
	if (clean && (crop || desk) && !e->clean)
		e->clean = malloc(e->bytes);
	if (clean && (!e->noise || ((crop || desk) && !e->clean)))
		clean = ok = false;
	/* A picture the filter did not see breaks its memory. */
	if (clean && !e->cleaning)
		noise_filter_reset(e->noise);
	e->cleaning = clean;

	if (clean || crop || desk)
		copy_planes(e->copy, w, e->copy + luma, w, y, stride_y, uv, stride_uv, w, h);
	now = e->copy;
	if (clean) {
		const struct noise_frame in = {
			e->copy, e->copy + luma, (int)w, (int)h, (int)w, (int)w,
		};
		struct noise_frame out = {
			y, uv, (int)w, (int)h, (int)stride_y, (int)stride_uv,
		};

		if (crop || desk) {
			out.y = e->clean;
			out.uv = e->clean + luma;
			out.stride_y = out.stride_uv = (int)w;
			now = e->clean;
		}
		if (!noise_filter_run(e->noise, &in, &out, 1.0f)) {
			now = e->copy;
			ok = false;
		}
	}

	if (desk) {
		if (!crop) {
			desk_view_run(e->desk, now, w, now + luma, w, y, stride_y, uv, stride_uv);
		} else {
			uint8_t *to = now == e->copy ? e->clean : e->copy;

			if (!to)
				to = e->clean = malloc(e->bytes);
			if (to) {
				desk_view_run(e->desk, now, w, now + luma, w, to, w, to + luma, w);
				now = to;
			} else {
				desk_view_run(e->desk, now, w, now + luma, w, y, stride_y, uv, stride_uv);
				crop = ok = false;
				win = (struct window) { 0, 0, w, h };
			}
		}
	}

	if (e->following) {
		const double due = (double)e->framer.p.detect_interval * 0.9e9;

		/* A little early, so that 10 a second is every third picture of 30. */
		if (!e->searched || (double)(e->now - e->last_search) >= due) {
			search_faces(e, now, w);
			e->last_search = e->now;
			e->searched = true;
		}
		framer_step(&e->framer, e->now, &win);
	}
	if (crop) {
		if (tight) {
			nv12_crop_scale(&e->scaler, now, y, &win);
		} else {
			uint8_t *to = now == e->copy ? e->clean : e->copy;

			if (!to)
				to = e->clean = malloc(e->bytes);
			if (to) {
				nv12_crop_scale(&e->scaler, now, to, &win);
				now = to;
			} else {
				win = (struct window) { 0, 0, w, h };
				ok = false;
			}
			copy_planes(y, stride_y, uv, stride_uv, now, w, now + luma, w, w, h);
		}
	}
	if (shown)
		*shown = (struct camera_window) {
			(float)(win.x / w), (float)(win.y / h), (float)(win.w / w),
		};
	return ok;
}
