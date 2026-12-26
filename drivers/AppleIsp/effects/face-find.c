/* SPDX-License-Identifier: MIT */
#include "face-find.h"

#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "face-model.h"

/*
 * Pictures inside the network are rows of pixels, each pixel all its channels.
 * The network is a chain of "blocks": mix the channels of each pixel (1x1),
 * then blur each channel on its own with a learnt 3x3 kernel.
 */
#define MAX_CH 64
#define GRID 32u /* the coarsest level sees one cell per 32 pixels */

struct plane {
	float *v;
	uint32_t w, h, ch;
};

struct candidate {
	struct face_box box;
	/* whole pixels, for the overlap test */
	int x, y, w, h;
};

#define MAX_CANDIDATES 512u

struct face_find {
	uint32_t width, height; /* of the grey picture */
	uint32_t w, h;          /* rounded up to the grid */
	float *in;              /* grey picture with a border of one pixel */
	float *mixed;           /* scratch between the two halves of a block */
	struct plane full, half, p8, p16, p32;
	struct candidate cand[MAX_CANDIDATES];
};

static uint32_t round_up(uint32_t v)
{
	return (v + GRID - 1u) / GRID * GRID;
}

/* dst[o] = bias[o] + sum(src[i] * weight[i][o]) */
static void mix_pixel(float *restrict dst, const float *restrict src,
		      const float *restrict weight, const float *restrict bias,
		      uint32_t in_ch, uint32_t out_ch)
{
	uint32_t i, o;

	if (out_ch % 16u) {
		for (o = 0; o < out_ch; o++) {
			float sum = bias[o];

			for (i = 0; i < in_ch; i++)
				sum += src[i] * weight[i * out_ch + o];
			dst[o] = sum;
		}
		return;
	}
	for (o = 0; o < out_ch; o += 16u) {
		float sum[16];
		uint32_t k;

		memcpy(sum, bias + o, sizeof(sum));
		for (i = 0; i < in_ch; i++) {
			const float *w = weight + i * out_ch + o;
			const float s = src[i];

			for (k = 0; k < 16u; k++)
				sum[k] += s * w[k];
		}
		memcpy(dst + o, sum, sizeof(sum));
	}
}

/*
 * One block, src into dst (may be the same plane when the channel count
 * stays). weights: 1x1 weights, 1x1 bias, 3x3 kernels, 3x3 bias. Returns the
 * weights that follow.
 */
static const float *run_block(struct face_find *f, const struct plane *src, struct plane *dst,
			      uint32_t out_ch, int relu, const float *weights)
{
	const uint32_t w = src->w, h = src->h, in_ch = src->ch;
	const float *mix = weights, *mix_bias = mix + (size_t)in_ch * out_ch;
	const float *kernel = mix_bias + out_ch, *bias = kernel + 9u * (size_t)out_ch;
	const size_t row = ((size_t)w + 2u) * out_ch;
	uint32_t x, y, c;
	unsigned k;

	/* The scratch keeps a border of zeros, which is what the network expects. */
	memset(f->mixed, 0, row * sizeof(float));
	memset(f->mixed + ((size_t)h + 1u) * row, 0, row * sizeof(float));
	for (y = 0; y < h; y++) {
		float *out = f->mixed + ((size_t)y + 1u) * row;

		memset(out, 0, out_ch * sizeof(float));
		memset(out + ((size_t)w + 1u) * out_ch, 0, out_ch * sizeof(float));
		for (x = 0; x < w; x++)
			mix_pixel(out + ((size_t)x + 1u) * out_ch,
				  src->v + ((size_t)y * w + x) * in_ch, mix, mix_bias, in_ch, out_ch);
	}

	dst->w = w;
	dst->h = h;
	dst->ch = out_ch;
	for (y = 0; y < h; y++) {
		for (x = 0; x < w; x++) {
			const float *at = f->mixed + (size_t)y * row + (size_t)x * out_ch;
			float *restrict out = dst->v + ((size_t)y * w + x) * out_ch;
			float sum[MAX_CH];

			memcpy(sum, bias, out_ch * sizeof(float));
			for (k = 0; k < 9u; k++) {
				const float *restrict s = at + (k / 3u) * row + (size_t)(k % 3u) * out_ch;
				const float *restrict kv = kernel + (size_t)k * out_ch;

				for (c = 0; c < out_ch; c++)
					sum[c] += s[c] * kv[c];
			}
			if (relu)
				for (c = 0; c < out_ch; c++)
					out[c] = sum[c] > 0.0f ? sum[c] : 0.0f;
			else
				memcpy(out, sum, out_ch * sizeof(float));
		}
	}
	return bias + out_ch;
}

/* Largest of each 2x2 cell. src and dst may share memory: dst never overtakes src. */
static void halve(const struct plane *src, struct plane *dst)
{
	const uint32_t w = src->w / 2u, h = src->h / 2u, ch = src->ch;
	uint32_t x, y, c;

	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++) {
			const float *a = src->v + ((size_t)2u * y * src->w + 2u * x) * ch;
			const float *b = a + (size_t)src->w * ch;
			float *out = dst->v + ((size_t)y * w + x) * ch;

			for (c = 0; c < ch; c++) {
				float top = a[c] > a[ch + c] ? a[c] : a[ch + c];
				float bottom = b[c] > b[ch + c] ? b[c] : b[ch + c];

				out[c] = top > bottom ? top : bottom;
			}
		}
	dst->w = w;
	dst->h = h;
	dst->ch = ch;
}

/* fine += coarse, every coarse pixel on its four fine ones. */
static void add_coarse(struct plane *fine, const struct plane *coarse)
{
	const uint32_t ch = fine->ch;
	uint32_t x, y, c;

	for (y = 0; y < fine->h; y++)
		for (x = 0; x < fine->w; x++) {
			const float *add = coarse->v + ((size_t)(y / 2u) * coarse->w + x / 2u) * ch;
			float *to = fine->v + ((size_t)y * fine->w + x) * ch;

			for (c = 0; c < ch; c++)
				to[c] += add[c];
		}
}

/* First layer: 3x3 with a step of 2 on the grey picture, 16 channels out. */
static const float *run_first(struct face_find *f, struct plane *dst, const float *weights)
{
	const uint32_t w = f->w / 2u, h = f->h / 2u;
	const size_t row = (size_t)f->w + 2u;
	const float *bias = weights + 9u * 16u;
	uint32_t x, y;
	unsigned k, c;

	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++) {
			const float *at = f->in + (size_t)2u * y * row + 2u * x;
			float *out = dst->v + ((size_t)y * w + x) * 16u;
			float sum[16];

			memcpy(sum, bias, sizeof(sum));
			for (k = 0; k < 9u; k++) {
				const float s = at[(k / 3u) * row + k % 3u];

				for (c = 0; c < 16u; c++)
					sum[c] += s * weights[k * 16u + c];
			}
			for (c = 0; c < 16u; c++)
				out[c] = sum[c] > 0.0f ? sum[c] : 0.0f;
		}
	dst->w = w;
	dst->h = h;
	dst->ch = 16u;
	return bias + 16u;
}

static float sigmoid(float v)
{
	return 1.0f / (1.0f + expf(-v));
}

static float overlap(const struct candidate *a, const struct candidate *b)
{
	const int left = a->x > b->x ? a->x : b->x, top = a->y > b->y ? a->y : b->y;
	const int right = a->x + a->w < b->x + b->w ? a->x + a->w : b->x + b->w;
	const int bottom = a->y + a->h < b->y + b->h ? a->y + a->h : b->y + b->h;
	float both, all;

	if (right <= left || bottom <= top)
		return 0.0f;
	both = (float)(right - left) * (float)(bottom - top);
	all = (float)a->w * (float)a->h + (float)b->w * (float)b->h - both;
	return all > 0.0f ? both / all : 0.0f;
}

/*
 * Boxes of one level, kept sorted by score. The scratch planes hold the three
 * heads: class, box, object.
 */
static unsigned collect(struct face_find *f, const struct plane *cls, const struct plane *box,
			const struct plane *obj, float step, float min_score, unsigned n)
{
	uint32_t x, y;

	for (y = 0; y < cls->h; y++)
		for (x = 0; x < cls->w; x++) {
			const size_t at = (size_t)y * cls->w + x;
			const float score = sqrtf(sigmoid(cls->v[at]) * sigmoid(obj->v[at]));
			const float *b = box->v + at * 4u;
			struct candidate c;
			unsigned i;

			if (!(score >= min_score))
				continue;
			c.box.score = score;
			/* A face is never larger than a few pictures; keeps the numbers finite. */
			c.box.w = expf(b[2] < 8.0f ? b[2] : 8.0f) * step;
			c.box.h = expf(b[3] < 8.0f ? b[3] : 8.0f) * step;
			c.box.x = ((float)x + b[0]) * step - c.box.w / 2.0f;
			c.box.y = ((float)y + b[1]) * step - c.box.h / 2.0f;
			if (!(fabsf(c.box.x) < 65536.0f) || !(fabsf(c.box.y) < 65536.0f))
				continue;
			c.x = (int)c.box.x;
			c.y = (int)c.box.y;
			c.w = (int)c.box.w;
			c.h = (int)c.box.h;
			if (n == MAX_CANDIDATES && f->cand[n - 1u].box.score >= score)
				continue;
			i = n < MAX_CANDIDATES ? n++ : n - 1u;
			for (; i > 0u && f->cand[i - 1u].box.score < score; i--)
				f->cand[i] = f->cand[i - 1u];
			f->cand[i] = c;
		}
	return n;
}

struct face_find *face_find_create(uint32_t width, uint32_t height)
{
	struct face_find *f;
	size_t pixels;

	if (width < 32u || height < 32u || width > 1024u || height > 1024u)
		return NULL;
	f = calloc(1, sizeof(*f));
	if (!f)
		return NULL;
	f->width = width;
	f->height = height;
	f->w = round_up(width);
	f->h = round_up(height);
	pixels = (size_t)f->w * f->h;
	f->in = calloc(((size_t)f->w + 2u) * ((size_t)f->h + 2u), sizeof(float));
	/* Half size with 16 channels, quarter size with 64: 4 floats a pixel each. */
	f->mixed = malloc((((size_t)f->w / 2u + 2u) * (f->h / 2u + 2u) * 16u +
			   ((size_t)f->w / 4u + 2u) * (f->h / 4u + 2u) * 64u) * sizeof(float));
	f->half.v = malloc(pixels * 4u * sizeof(float));
	f->p8.v = malloc(pixels * sizeof(float));
	f->p16.v = malloc(pixels / 4u * sizeof(float));
	f->p32.v = malloc(pixels / 16u * sizeof(float));
	f->full.v = malloc(pixels / 64u * 6u * sizeof(float));
	if (!f->in || !f->mixed || !f->half.v || !f->p8.v || !f->p16.v || !f->p32.v || !f->full.v) {
		face_find_destroy(f);
		return NULL;
	}
	return f;
}

void face_find_destroy(struct face_find *f)
{
	if (!f)
		return;
	free(f->in);
	free(f->mixed);
	free(f->half.v);
	free(f->p8.v);
	free(f->p16.v);
	free(f->p32.v);
	free(f->full.v);
	free(f);
}

unsigned face_find_run(struct face_find *f, const uint8_t *grey, uint32_t stride,
		       float min_score, float max_overlap,
		       struct face_box *boxes, unsigned max_boxes)
{
	const float *w = g_FaceModel.v;
	struct plane *levels[3];
	unsigned n = 0, kept = 0, i, k;
	uint32_t x, y;

	for (y = 0; y < f->height; y++) {
		float *to = f->in + ((size_t)y + 1u) * ((size_t)f->w + 2u) + 1u;

		for (x = 0; x < f->width; x++)
			to[x] = (float)grey[(size_t)y * stride + x];
	}

	/* 1/2 */
	w = run_first(f, &f->half, w);
	w = run_block(f, &f->half, &f->half, 16u, 1, w);
	/* 1/4 */
	halve(&f->half, &f->half);
	w = run_block(f, &f->half, &f->half, 16u, 1, w);
	w = run_block(f, &f->half, &f->half, 32u, 1, w);
	w = run_block(f, &f->half, &f->half, 32u, 1, w);
	w = run_block(f, &f->half, &f->half, 64u, 1, w);
	/* 1/8, 1/16, 1/32 */
	levels[0] = &f->p8;
	levels[1] = &f->p16;
	levels[2] = &f->p32;
	for (k = 0; k < 3u; k++) {
		halve(k ? levels[k - 1u] : &f->half, levels[k]);
		w = run_block(f, levels[k], levels[k], 64u, 1, w);
		w = run_block(f, levels[k], levels[k], 64u, 1, w);
	}
	/* Back up: coarse levels help the finer ones. */
	w = run_block(f, &f->p32, &f->p32, 64u, 1, w);
	add_coarse(&f->p16, &f->p32);
	w = run_block(f, &f->p16, &f->p16, 64u, 1, w);
	add_coarse(&f->p8, &f->p16);
	w = run_block(f, &f->p8, &f->p8, 64u, 1, w);

	for (k = 0; k < 3u; k++) {
		const size_t cells = (size_t)levels[k]->w * levels[k]->h;
		struct plane cls = { .v = f->full.v }, box = { .v = cls.v + cells };
		struct plane obj = { .v = box.v + cells * 4u };

		w = run_block(f, levels[k], &cls, 1u, 0, w);
		w = run_block(f, levels[k], &box, 4u, 0, w);
		w = run_block(f, levels[k], &obj, 1u, 0, w);
		n = collect(f, &cls, &box, &obj, (float)(8u << k), min_score, n);
	}

	for (i = 0; i < n && kept < max_boxes; i++) {
		/* Kept candidates move to the front: kept never passes i. */
		for (k = 0; k < kept; k++)
			if (overlap(&f->cand[i], &f->cand[k]) > max_overlap)
				break;
		if (k < kept)
			continue;
		f->cand[kept] = f->cand[i];
		boxes[kept++] = f->cand[i].box;
	}
	return kept;
}
