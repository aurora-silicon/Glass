/* SPDX-License-Identifier: MIT */
/* Copyright 2021 Alyssa Rosenzweig
 * Copyright The Asahi Linux Contributors
 * Derived from iomfb_template.{c,h}, iomfb_h17p.{c,h}, iomfb_plane.h and
 * plane.c, using their MIT license option. See tests/H17G-PROVENANCE.json. */
#include "AppleDcpIomfbV26Core.h"
#include <string.h>

/*
 * Record map (offsets into the 0xe9c-byte A408 input).
 *
 * H17G sends the template request unserialized, then Linux
 * dcp_h17p_prepare_swap() applies three fix-ups, all reproduced here:
 *   - flags1/flags2 and the two pre-swap-id counters on every swap;
 *   - inside each 0x22c surface, bytes from +3 move to +1 (the wire has no
 *     is_tearing_allowed / is_premultiplied) and the last two bytes are 0;
 *   - surf_iova and everything after it move two bytes down.
 * The offsets below are the post-fix-up wire offsets.
 */
#define REC_TIMESTAMP0 0x000u
#define REC_TIMESTAMP1 0x008u
#define REC_TIMESTAMP6 0x030u
#define REC_FLAGS1 0x040u
#define REC_FLAGS2 0x048u
#define REC_PRE_COUNTER0 0x050u
#define REC_PRE_COUNTER1 0x078u
#define REC_SWAP_ID 0x098u
#define REC_SRC_RECT 0x0acu
#define REC_DST_RECT 0x10cu
#define REC_ENABLED 0x14cu
#define REC_COMPLETED 0x150u
#define REC_BG_COLOR 0x154u
/* H17P brightness encoding inside the swap record (H17G ignores the DAC
 * words at +0x32f..+0x33b and they stay zero). */
#define REC_BL_ACTIVATE 0x354u
#define REC_BL_NITS 0x35eu
#define REC_BL_CEILING0 0x36eu
#define REC_BL_CEILING1 0x376u
#define REC_BL_UNITY0 0x37eu
#define REC_BL_UNITY1 0x3e6u
#define REC_SURFACES ASI_DCP_H17G_SWAP_RECORD_SIZE
#define REC_SURF_IOVA 0xe38u
#define REC_CLEAR 0xe8au
#define REC_SURF_NULL 0xe93u
#define REC_UNKNOWN_POINTER_NULL 0xe98u
#define REC_UNKNOWN_OUTPUT_NULL 0xe99u

#define SWAP_FLAGS1 UINT64_C(0x34865202)
#define SWAP_FLAGS2 UINT64_C(0x4)
#define DCP_FORMAT_BGRA UINT32_C(0x42475241) /* fourcc('A','R','G','B') */
#define DCP_FORMAT_L10R UINT32_C(0x6c313072) /* fourcc('r','0','1','l') */
#define DCP_XFER_FUNC_SRGB 13u
#define DCP_DMA_LIMIT (UINT64_C(1) << 42)
#define DCP_MAX_DIMENSION 16384u

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    for (unsigned int i = 0; i < 4; ++i)
        p[i] = (uint8_t)(v >> (8u * i));
}

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v);
    put32(p + 4, (uint32_t)(v >> 32));
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

const char *asi_dcp_h17g_method_tag(enum asi_dcp_h17g_method method)
{
    /* swap_start moved to A406 on H17P; swap_submit stayed at A408. */
    static const char *const tags[] = { "A406", "A408" };
    if ((unsigned int)method >= ASI_DCP_H17G_METHOD_COUNT)
        return NULL;
    return tags[(unsigned int)method];
}

int asi_dcp_h17g_method_sizes(enum asi_dcp_h17g_method method,
                              uint32_t *in_size, uint32_t *out_size)
{
    if (!in_size || !out_size)
        return ASI_DCP_H17G_ERR_ARGUMENT;
    switch (method) {
    case ASI_DCP_H17G_SWAP_START:
        *in_size = ASI_DCP_H17G_START_SIZE;
        *out_size = ASI_DCP_H17G_START_REPLY_SIZE;
        return ASI_DCP_H17G_OK;
    case ASI_DCP_H17G_SWAP_SUBMIT:
        *in_size = ASI_DCP_H17G_SUBMIT_SIZE;
        *out_size = ASI_DCP_H17G_SUBMIT_REPLY_SIZE;
        return ASI_DCP_H17G_OK;
    default:
        return ASI_DCP_H17G_ERR_ARGUMENT;
    }
}

uint64_t asi_dcp_h17g_nits_binary64(uint32_t nits)
{
    unsigned int exponent = 0;
    uint32_t v = nits;
    if (!nits)
        return 0;
    while (v >>= 1)
        ++exponent;
    return ((uint64_t)(exponent + 1023u) << 52) |
           ((uint64_t)(nits ^ (UINT32_C(1) << exponent)) << (52u - exponent));
}

static bool surface_valid(const struct asi_dcp_h17g_surface *s)
{
    uint64_t bytes = (uint64_t)s->stride * s->height;
    /* Scanout DMA is 42 bits. This does not prove the IOVA is mapped or
     * inside the disp0 DART window; the mapping owner checks that. */
    return s->width != 0 && s->height != 0 &&
           s->width <= DCP_MAX_DIMENSION && s->height <= DCP_MAX_DIMENSION &&
           (s->stride & 63u) == 0 &&
           (uint64_t)s->width * 4u <= s->stride &&
           bytes <= UINT32_MAX && bytes <= s->mapped_size &&
           s->iova != 0 && (s->iova & 63u) == 0 && s->iova < DCP_DMA_LIMIT &&
           bytes <= DCP_DMA_LIMIT - s->iova &&
           (s->colorspace == ASI_DCP_H17G_COLORSPACE_UNSPECIFIED ||
            s->colorspace == ASI_DCP_H17G_COLORSPACE_P3_D65) &&
           (s->format == ASI_DCP_H17G_FORMAT_BGRA8 ||
            s->format == ASI_DCP_H17G_FORMAT_L10R);
}

static bool rect_valid(const struct asi_dcp_h17g_rect *r)
{
    return r->width && r->height && r->x <= UINT32_MAX - r->width &&
           r->y <= UINT32_MAX - r->height;
}

/* DCP scales at most 2x down and 4x up; outside that the swap errors out. */
static bool scale_valid(uint32_t src, uint32_t dst)
{
    return (uint64_t)src <= 2u * (uint64_t)dst &&
           (uint64_t)dst <= 4u * (uint64_t)src;
}

static bool plane_valid(const struct asi_dcp_h17g_plane *s)
{
    return surface_valid(&s->surface) && rect_valid(&s->src) &&
           rect_valid(&s->dst) &&
           (uint64_t)s->src.x + s->src.width <= s->surface.width &&
           (uint64_t)s->src.y + s->src.height <= s->surface.height &&
           scale_valid(s->src.width, s->dst.width) &&
           scale_valid(s->src.height, s->dst.height);
}

static bool nits_valid(uint32_t max_nits)
{
    return max_nits != 0 && max_nits <= ASI_DCP_H17G_MAX_NITS;
}

static void rect_write(uint8_t *p, const struct asi_dcp_h17g_rect *r)
{
    put32(p, r->x);
    put32(p + 4, r->y);
    put32(p + 8, r->width);
    put32(p + 12, r->height);
}

/* struct dcp_surface (plane.c, linear) at H17G wire offsets: each field at
 * or after template +3 sits two bytes earlier. */
static void surface_write(uint8_t *p, const struct asi_dcp_h17g_surface *s)
{
    uint32_t bytes = s->stride * s->height;
    uint8_t *plane0 = p + 0x57;          /* planes[0], template +0x59 */

    put32(p + 0x01, 1);                  /* plane_cnt */
    put32(p + 0x05, 1);                  /* plane_cnt2 */
    put32(p + 0x09, s->format == ASI_DCP_H17G_FORMAT_L10R
                        ? DCP_FORMAT_L10R
                        : DCP_FORMAT_BGRA); /* format */
    p[0x11] = DCP_XFER_FUNC_SRGB;        /* xfer_func */
    p[0x12] = (uint8_t)s->colorspace;    /* colorspace */
    put32(p + 0x13, s->stride);
    put16(p + 0x17, 1);                  /* pix_size */
    p[0x19] = 1;                         /* pel_w */
    p[0x1a] = 1;                         /* pel_h */
    put32(p + 0x1f, s->width);
    put32(p + 0x23, s->height);
    put32(p + 0x27, bytes);              /* buf_size */
    /* surface_id stays 0 on H17. */
    put64(p + 0x4f, 1);                  /* has_comp */
    put32(plane0 + 0x00, s->width);
    put32(plane0 + 0x04, s->height);
    put32(plane0 + 0x10, s->stride);
    put32(plane0 + 0x14, bytes);
    put16(plane0 + 0x18, 1);             /* tile_size = tile_w * tile_h */
    plane0[0x1a] = 1;                    /* tile_w */
    plane0[0x1b] = 1;                    /* tile_h */
    /* address_fmt (+0x29) = DCP_ADDR_FMT_LINEAR = 0 */
    put64(p + 0x147, 1);                 /* has_planes */
    put64(p + 0x1eb, 1);                 /* has_compr_info */
}

static void backlight_write(uint8_t *p, uint32_t nits, uint32_t max_nits)
{
    uint64_t ceiling = asi_dcp_h17g_nits_binary64(max_nits);
    uint64_t unity = asi_dcp_h17g_nits_binary64(1);

    put64(p + REC_BL_CEILING0, ceiling);
    put64(p + REC_BL_CEILING1, ceiling);
    put32(p + REC_BL_ACTIVATE, 1);
    p[REC_BL_ACTIVATE + 4] = 1;
    p[REC_BL_ACTIVATE + 5] = 1;
    p[REC_BL_ACTIVATE + 6] = 1;
    put16(p + REC_BL_ACTIVATE + 8, 1);
    put64(p + REC_BL_NITS, asi_dcp_h17g_nits_binary64(nits));
    put64(p + REC_BL_UNITY0, unity);
    put64(p + REC_BL_UNITY1, unity);
}

static void common_write(uint8_t *p, uint32_t swap_id, uint32_t enabled,
                         uint32_t background)
{
    put64(p + REC_FLAGS1, SWAP_FLAGS1);
    put64(p + REC_FLAGS2, SWAP_FLAGS2);
    p[REC_PRE_COUNTER0] = 2;
    p[REC_PRE_COUNTER1] = 3;
    put32(p + REC_SWAP_ID, swap_id);
    put32(p + REC_ENABLED, enabled);
    put32(p + REC_COMPLETED, enabled);
    put32(p + REC_BG_COLOR, background);
    p[REC_UNKNOWN_POINTER_NULL] = 1;
    p[REC_UNKNOWN_OUTPUT_NULL] = 1;
}

int asi_dcp_h17g_swap_pack(void *out, size_t size,
                           const struct asi_dcp_h17g_swap *swap)
{
    uint8_t *p = out;
    if (!out || !swap)
        return ASI_DCP_H17G_ERR_ARGUMENT;
    if (size < ASI_DCP_H17G_SUBMIT_SIZE)
        return ASI_DCP_H17G_ERR_SIZE;
    if (swap->enabled & ~(ASI_DCP_H17G_BACKGROUND | UINT32_C(15)))
        return ASI_DCP_H17G_ERR_RANGE;
    if (swap->previous_submit_timestamp && !swap->timestamp)
        return ASI_DCP_H17G_ERR_RANGE;
    if (swap->brightness_update &&
        (!nits_valid(swap->brightness_max_nits) || !swap->brightness_nits ||
         swap->brightness_nits > swap->brightness_max_nits))
        return ASI_DCP_H17G_ERR_RANGE;
    for (unsigned int i = 0; i < ASI_DCP_H17G_SURFACES; ++i) {
        const struct asi_dcp_h17g_plane *s = &swap->planes[i];
        if (!s->present)
            continue;
        if (!(swap->enabled & (UINT32_C(1) << i)) || !plane_valid(s))
            return ASI_DCP_H17G_ERR_RANGE;
    }

    memset(p, 0, ASI_DCP_H17G_SUBMIT_SIZE);
    if (swap->timestamp) {
        put64(p + REC_TIMESTAMP0, swap->timestamp);
        put64(p + REC_TIMESTAMP1, swap->previous_submit_timestamp ?
              swap->previous_submit_timestamp : swap->timestamp);
        put64(p + REC_TIMESTAMP6, swap->timestamp);
    }
    common_write(p, swap->swap_id, swap->enabled, swap->background);
    for (unsigned int i = 0; i < ASI_DCP_H17G_SURFACES; ++i) {
        const struct asi_dcp_h17g_plane *s = &swap->planes[i];
        p[REC_SURF_NULL + i] = (uint8_t)!s->present;
        if (!s->present)
            continue;
        rect_write(p + REC_SRC_RECT + 16u * i, &s->src);
        rect_write(p + REC_DST_RECT + 16u * i, &s->dst);
        surface_write(p + REC_SURFACES + ASI_DCP_H17G_SURFACE_SIZE * i,
                      &s->surface);
        put64(p + REC_SURF_IOVA + 8u * i, s->surface.iova);
    }
    put32(p + REC_CLEAR, (uint32_t)swap->clear);
    if (swap->brightness_update)
        backlight_write(p, swap->brightness_nits, swap->brightness_max_nits);
    return ASI_DCP_H17G_OK;
}

int asi_dcp_h17g_blank_pack(void *out, size_t size, uint32_t swap_id,
                            uint32_t max_nits)
{
    uint8_t *p = out;
    if (!out)
        return ASI_DCP_H17G_ERR_ARGUMENT;
    if (size < ASI_DCP_H17G_SUBMIT_SIZE)
        return ASI_DCP_H17G_ERR_SIZE;
    if (!nits_valid(max_nits))
        return ASI_DCP_H17G_ERR_RANGE;

    memset(p, 0, ASI_DCP_H17G_SUBMIT_SIZE);
    /* Background plus slots 0..2 updated, black, every surface null. */
    common_write(p, swap_id, ASI_DCP_H17G_BACKGROUND | UINT32_C(7),
                 ASI_DCP_H17G_BLACK);
    for (unsigned int i = 0; i < ASI_DCP_H17G_SURFACES; ++i)
        p[REC_SURF_NULL + i] = 1;
    backlight_write(p, 0, max_nits);
    return ASI_DCP_H17G_OK;
}

int asi_dcp_h17g_start_pack(void *out, size_t size)
{
    if (!out)
        return ASI_DCP_H17G_ERR_ARGUMENT;
    if (size < ASI_DCP_H17G_START_SIZE)
        return ASI_DCP_H17G_ERR_SIZE;
    /* swap_id 0, client 0, client_null 0: what Linux sends on H17. */
    memset(out, 0, ASI_DCP_H17G_START_SIZE);
    return ASI_DCP_H17G_OK;
}

int asi_dcp_h17g_start_reply(const void *data, size_t size,
                             uint32_t *swap_id, uint32_t *firmware_status)
{
    const uint8_t *p = data;
    if (!data || !swap_id || !firmware_status)
        return ASI_DCP_H17G_ERR_ARGUMENT;
    if (size != ASI_DCP_H17G_START_REPLY_SIZE)
        return ASI_DCP_H17G_ERR_SIZE;
    *swap_id = get32(p);
    *firmware_status = get32(p + 4);
    return ASI_DCP_H17G_OK;
}

int asi_dcp_h17g_submit_reply_parse(const void *data, size_t size,
                                    struct asi_dcp_h17g_submit_reply *reply)
{
    const uint8_t *p = data;
    if (!data || !reply)
        return ASI_DCP_H17G_ERR_ARGUMENT;
    if (size != ASI_DCP_H17G_SUBMIT_REPLY_SIZE)
        return ASI_DCP_H17G_ERR_SIZE;
    if (p[0] > 1)
        return ASI_DCP_H17G_ERR_WIRE;
    reply->out_value = p[0] != 0;
    reply->out_u32 = get32(p + 1);
    reply->firmware_status = get32(p + 5);
    return ASI_DCP_H17G_OK;
}

int asi_dcp_h17g_completion_parse(unsigned int tag, const void *data,
                                  size_t size,
                                  struct asi_dcp_h17g_completion *completion)
{
    const uint8_t *p = data;
    if (!data || !completion)
        return ASI_DCP_H17G_ERR_ARGUMENT;
    if (tag != ASI_DCP_H17G_COMPLETE_TAG)
        return ASI_DCP_H17G_ERR_WIRE;
    if (size != ASI_DCP_H17G_COMPLETE_SIZE)
        return ASI_DCP_H17G_ERR_SIZE;
    completion->swap_id = get32(p);
    return ASI_DCP_H17G_OK;
}
