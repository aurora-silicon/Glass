/* SPDX-License-Identifier: MIT */
/* From camera-denoise (src/framing/framing.c), without the V4L2 scaler. */
#include "framing.h"
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

void framing_params_default(struct framing_params *p)
{
	if (!p)
		return;
	*p = (struct framing_params) {
		/* 320 px is YuNet's native input class: a face 1 m from a laptop
		 * ultra-wide is still ~20 px wide there. 10 Hz is every third frame at
		 * 30 fps, plenty for a follower that takes about a second to settle. */
		.detect_width = 320,
		.detect_interval = 0.1f,
		.score_threshold = 0.7f,
		.nms_threshold = 0.3f,
		.max_faces = 16,
		.confirm = 2,
		.min_face = 0.03f,
		/* A head-and-shoulders shot: shoulders are about three face widths
		 * wide; 2 face heights below the face box takes in the upper chest
		 * and puts the eyes near the upper third of the picture. */
		.hs_width = 3.0f,
		.hs_above = 0.6f,
		.hs_below = 2.0f,
		.margin = 1.1f,
		.lost_timeout = 2.0f,
		.deadzone_pan = 0.08f,
		.deadzone_zoom = 0.12f,
		/* Critically damped: 95 % of a step in ~4.7/omega s. */
		.pan_omega = 4.0f,
		.zoom_omega = 3.0f,
		.pan_speed = 0.4f,
		.zoom_speed = 0.8f,
		.max_step = 0.1f,
	};
}

static double clampd(double v, double lo, double hi)
{
	return !(v > lo) ? lo : v > hi ? hi : v;
}

static double zoom_lo(const struct framer *f)
{
	return isfinite(f->zoom_min) && f->zoom_min >= 1 ? f->zoom_min : 1;
}

static double zoom_hi(const struct framer *f)
{
	double lo = zoom_lo(f);
	return isfinite(f->zoom_max) && f->zoom_max >= lo ? f->zoom_max : lo;
}

/* Zoom shown when no face drives it: the manual zoom, else the default. */
static double rest_zoom(const struct framer *f)
{
	double z = (isfinite(f->zoom_manual) && f->zoom_manual > 0) ? f->zoom_manual
		 : (isfinite(f->zoom_default) ? f->zoom_default : 1.0);
	return clampd(z, zoom_lo(f), zoom_hi(f));
}

/* Keep a centre inside the frame for a window of 1/z of it. */
static double clamp_centre(double c, double z)
{
	double half = 0.5 / z;
	return half >= 0.5 ? 0.5 : clampd(c, half, 1 - half);
}

static void set_axis(struct axis *a, double v)
{
	a->pos = a->goal = v;
	a->vel = 0;
}

void framer_reset(struct framer *f)
{
	if (!f)
		return;
	set_axis(&f->cx, 0.5);
	set_axis(&f->cy, 0.5);
	set_axis(&f->lz, log(rest_zoom(f)));
	f->last_pts = f->last_face = 0;
	f->hits = 0;
	f->started = f->have_faces = 0;
}

void framer_init(struct framer *f, const struct framing_params *p,
		     uint32_t width, uint32_t height, float zoom_min, float zoom_max,
		     float zoom_default, float zoom_manual)
{
	if (!f)
		return;
	memset(f, 0, sizeof(*f));
	if (p) f->p = *p;
	else framing_params_default(&f->p);
	f->width = width;
	f->height = height;
	f->zoom_min = zoom_min;
	f->zoom_max = zoom_max;
	f->zoom_default = zoom_default;
	f->zoom_manual = zoom_manual;
	framer_reset(f);
}

static void rest_goal(struct framer *f)
{
	f->cx.goal = f->cy.goal = 0.5;
	f->lz.goal = log(rest_zoom(f));
}

void framer_faces(struct framer *f, const struct face *faces, unsigned n, uint64_t pts)
{
	if (!f)
		return;
	if (!faces)
		n = 0;
	const struct framing_params *p = &f->p;
	double x0 = INFINITY, y0 = INFINITY, x1 = -INFINITY, y1 = -INFINITY;
	double fy0 = INFINITY, fy1 = -INFINITY;
	unsigned used = 0;
	for (unsigned i = 0; i < n; i++) {
		const struct face *c = &faces[i];
		if (!isfinite(c->x) || !isfinite(c->y) || !isfinite(c->w) || !isfinite(c->h) ||
		    !isfinite(c->score))
			continue;
		if (!(c->score >= p->score_threshold) || !(c->w >= p->min_face) || !(c->h > 0))
			continue;
		double cx = c->x + c->w / 2;
		x0 = fmin(x0, cx - c->w * p->hs_width / 2);
		x1 = fmax(x1, cx + c->w * p->hs_width / 2);
		y0 = fmin(y0, c->y - c->h * p->hs_above);
		y1 = fmax(y1, c->y + c->h * (1 + p->hs_below));
		fy0 = fmin(fy0, c->y);
		fy1 = fmax(fy1, c->y + c->h);
		used++;
	}
	if (!used) {
		f->hits = 0;
		return;
	}
	if (f->hits < UINT32_MAX)
		f->hits++;
	if (f->hits < p->confirm)
		return;
	f->have_faces = 1;
	f->last_face = pts;

	/* Fit the people's box into a window of the output aspect.
	 * Near the camera (a laptop on a desk) the bodies do not fit any more:
	 * keep the default zoom, or as much of it as shows the whole faces with
	 * their headroom, rather than opening up to a view with no room to pan. */
	int automatic = !(isfinite(f->zoom_manual) && f->zoom_manual > 0);
	double z = rest_zoom(f);
	if (automatic) {
		double bw = (x1 - x0) * p->margin, bh = (y1 - y0) * p->margin;
		double heads = (fy1 - y0) * p->margin;
		z = fmin(1 / bw, fmax(1 / bh, fmin(z, 1 / heads)));
	}
	z = clampd(z, zoom_lo(f), zoom_hi(f));
	double lz = log(z), tx = (x0 + x1) / 2, ty = (y0 + y1) / 2;

	/* Dead zone: the goal moves only for a real change. */
	if (fabs(lz - f->lz.goal) > p->deadzone_zoom)
		f->lz.goal = lz;
	double zg = exp(f->lz.goal);
	/* When the crop is shorter than the head-and-shoulders box (e.g. tight
	 * manual zoom), preserve headroom above the face union first, then trim
	 * headroom smoothly toward the face-union centre before clipping the chin. */
	double half = 0.5 / zg;
	double ty_cap = fmax(y0 + half, fmin(fy1 - half, (fy0 + fy1) / 2));
	ty = fmin(ty, ty_cap);
	if (fabs(tx - f->cx.goal) > p->deadzone_pan / zg)
		f->cx.goal = tx;
	if (fabs(ty - f->cy.goal) > p->deadzone_pan / zg)
		f->cy.goal = ty;
	/* When the face union fits in the crop, keep the pan dead zone from
	 * clipping either the chin or the forehead. */
	if (automatic && fy1 - fy0 <= 2 * half) {
		f->cy.goal = fmax(f->cy.goal, fmin(ty, fy1 - half));
		f->cy.goal = fmin(f->cy.goal, fmax(ty, fy0 + half));
	}
	f->cx.goal = clamp_centre(f->cx.goal, zg);
	f->cy.goal = clamp_centre(f->cy.goal, zg);
}

/* Exact critically damped step towards a fixed goal, then a speed limit and
 * an overshoot stop: the position never passes the goal. Within 1e-4 (0.2 px
 * of a 1080p frame, or 0.01 % zoom) it snaps, so a still scene is still. */
static void axis_step(struct axis *a, double omega, double vmax, double dt)
{
	double e0 = a->pos - a->goal, v0 = a->vel;
	double k = exp(-omega * dt), b = v0 + omega * e0;
	double e = (e0 + b * dt) * k, v = (v0 - omega * b * dt) * k;
	double move = e - e0;
	if (fabs(move) > vmax * dt) {
		move = copysign(vmax * dt, move);
		e = e0 + move;
	}
	v = clampd(v, -vmax, vmax);
	if ((e0 > 0 && e < 0) || (e0 < 0 && e > 0) || (fabs(e) < 1e-4 && fabs(v) < 1e-3))
		e = v = 0;
	a->pos = a->goal + e;
	a->vel = v;
}

static void window_of(const struct framer *f, double cx, double cy, double lz,
		      struct window *w)
{
	double z = clampd(exp(lz), zoom_lo(f), zoom_hi(f));
	cx = clamp_centre(cx, z);
	cy = clamp_centre(cy, z);
	w->w = f->width / z;
	w->h = f->height / z;
	w->x = clampd(cx * f->width - w->w / 2, 0, f->width - w->w);
	w->y = clampd(cy * f->height - w->h / 2, 0, f->height - w->h);
}

void framer_step(struct framer *f, uint64_t pts, struct window *w)
{
	if (!f || !w)
		return;
	const struct framing_params *p = &f->p;
	double dt = 0;
	if (f->started && pts > f->last_pts)
		dt = fmin((pts - f->last_pts) * 1e-9, p->max_step);
	if (!f->started || pts > f->last_pts)
		f->last_pts = pts;
	f->started = 1;
	if (f->have_faces && pts > f->last_face && (pts - f->last_face) * 1e-9 > p->lost_timeout) {
		f->have_faces = 0;
		rest_goal(f);
	}
	if (dt > 0) {
		axis_step(&f->lz, p->zoom_omega, p->zoom_speed, dt);
		axis_step(&f->cx, p->pan_omega, p->pan_speed, dt);
		axis_step(&f->cy, p->pan_omega, p->pan_speed, dt);
		double z = clampd(exp(f->lz.pos), zoom_lo(f), zoom_hi(f));
		f->lz.pos = log(z);
		f->cx.pos = clamp_centre(f->cx.pos, z);
		f->cy.pos = clamp_centre(f->cy.pos, z);
	}
	window_of(f, f->cx.pos, f->cy.pos, f->lz.pos, w);
}

void framer_goal(const struct framer *f, struct window *w)
{
	if (!f || !w)
		return;
	window_of(f, f->cx.goal, f->cy.goal, f->lz.goal, w);
}

int scaler_init(struct scaler *s, uint32_t width, uint32_t height)
{
	if (!s)
		return -1;
	memset(s, 0, sizeof(*s));
	if (width < 2 || height < 2 || ((width | height) & 1) ||
	    width > (uint32_t)INT_MAX - 2 || height > (uint32_t)INT_MAX)
		return -1;
	s->width = width;
	s->height = height;
	s->xi = malloc(sizeof(*s->xi) * (size_t)width);
	s->xf = malloc(sizeof(*s->xf) * (size_t)width);
	s->row = malloc(sizeof(*s->row) * ((size_t)width + 2));
	if (!s->xi || !s->xf || !s->row) {
		scaler_free(s);
		return -1;
	}
	return 0;
}

void scaler_free(struct scaler *s)
{
	if (!s)
		return;
	free(s->xi);
	free(s->xf);
	free(s->row);
	memset(s, 0, sizeof(*s));
}

/* Map output sample o of n onto a source of size sn: centre-aligned. */
static void tap(double origin, double scale, int o, int sn, int32_t *i, uint16_t *f)
{
	double s = clampd(origin + (o + 0.5) * scale - 0.5, 0, sn - 1);
	int k = (int)s;
	int w = (int)lrint((s - k) * 256);
	if (w == 256) { k++; w = 0; }
	if (k >= sn - 1) { k = sn - 1; w = 0; }
	*i = k;
	*f = (uint16_t)w;
}

/* One plane of `ch` interleaved channels (1 = Y, 2 = UV), w x h samples. */
static void scale_plane(struct scaler *s, const uint8_t *src, uint8_t *dst,
			int w, int h, int ch, double x0, double y0, double ww, double wh)
{
	const size_t stride = (size_t)w * ch;
	const double sx = ww / w, sy = wh / h;
	int32_t *restrict xi = s->xi;
	uint16_t *restrict xf = s->xf, *restrict row = s->row;
	for (int o = 0; o < w; o++)
		tap(x0, sx, o, w, &xi[o], &xf[o]);
	/* Source columns that any output sample touches, plus the right tap. */
	const size_t lo = (size_t)xi[0] * ch;
	const size_t hi = (size_t)(xi[w - 1] + 1 < w ? xi[w - 1] + 2 : w) * ch;
	for (int oy = 0; oy < h; oy++) {
		int32_t yi;
		uint16_t yf;
		tap(y0, sy, oy, h, &yi, &yf);
		const uint8_t *restrict r0 = src + (size_t)yi * stride;
		const uint8_t *restrict r1 = src + (size_t)(yi + 1 < h ? yi + 1 : yi) * stride;
		const unsigned a = 256 - yf, b = yf;
		uint8_t *restrict d = dst + (size_t)oy * stride;
		for (size_t k = lo; k < hi; k++)
			row[k] = (uint16_t)(r0[k] * a + r1[k] * b);
		if (hi == stride)
			for (int c = 0; c < ch; c++)
				row[stride + c] = row[stride - ch + c];
		if (ch == 1) {
			for (int o = 0; o < w; o++) {
				uint32_t l = row[xi[o]], r = row[xi[o] + 1], f = xf[o];
				d[o] = (uint8_t)((l * (256 - f) + r * f + 32768) >> 16);
			}
		} else {
			for (int o = 0; o < w; o++) {
				const uint16_t *p = row + (size_t)xi[o] * 2;
				uint32_t f = xf[o];
				d[2 * o] = (uint8_t)((p[0] * (256 - f) + p[2] * f + 32768) >> 16);
				d[2 * o + 1] = (uint8_t)((p[1] * (256 - f) + p[3] * f + 32768) >> 16);
			}
		}
	}
}

static struct window clamp_win(uint32_t width, uint32_t height,
				   const struct window *win)
{
	double w = (double)width, h = (double)height;
	double ww = isfinite(win->w) ? clampd(win->w, 1, w) : w;
	double wh = isfinite(win->h) ? clampd(win->h, 1, h) : h;
	double x0 = isfinite(win->x) ? clampd(win->x, 0, w - ww) : 0;
	double y0 = isfinite(win->y) ? clampd(win->y, 0, h - wh) : 0;

	return (struct window){ x0, y0, ww, wh };
}

void nv12_crop_scale(struct scaler *s, const uint8_t *in, uint8_t *out,
			 const struct window *win)
{
	if (!s || !s->xi || !s->xf || !s->row || s->width < 2 || s->height < 2 ||
	    !in || !out || !win)
		return;
	const int w = (int)s->width, h = (int)s->height;
	const size_t luma = (size_t)w * h;
	const struct window eff = clamp_win(s->width, s->height, win);

	if (eff.x == 0 && eff.y == 0 && eff.w == w && eff.h == h) {
		memcpy(out, in, luma * 3 / 2);
		return;
	}
	scale_plane(s, in, out, w, h, 1, eff.x, eff.y, eff.w, eff.h);
	scale_plane(s, in + luma, out + luma, w / 2, h / 2, 2,
		    eff.x / 2, eff.y / 2, eff.w / 2, eff.h / 2);
}
