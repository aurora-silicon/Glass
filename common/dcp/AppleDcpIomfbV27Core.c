/* SPDX-License-Identifier: MIT */
/* Copyright 2021 Alyssa Rosenzweig
 * Copyright The Asahi Linux Contributors
 * Derived from iomfb_v27.{c,h}, iomfb_template.{c,h}, iomfb_plane.h and
 * plane.c, using their MIT license option. See tests/V27-PROVENANCE.json. */
#include "AppleDcpIomfbV27Core.h"
#include "AppleDcpIomfbV26Core.h"
#include <string.h>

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

const char *asi_dcp_v27_method_tag(enum asi_dcp_v27_method method)
{
    static const char *const tags[] = {
        "A401", "A406", "A408", "A411", "A412", "A413", "A427",
        "A466", "A467", "A479", "A484"
    };
    if ((unsigned int)method >= ASI_DCP_V27_METHOD_COUNT)
        return NULL;
    return tags[(unsigned int)method];
}

const char *asi_dcp_v27_2_method_tag(enum asi_dcp_v27_method method)
{
    static const char *const tags[] = {
        "A451", "A456", "A458", "A461", "A462", "A463", "A477",
        "A516", "A517", "A529", "A534"
    };
    if ((unsigned int)method >= ASI_DCP_V27_METHOD_COUNT)
        return NULL;
    return tags[(unsigned int)method];
}

const char *asi_dcp_v27_3_method_tag(enum asi_dcp_v27_method method)
{
    static const char *const tags[] = {
        "A451", "A456", "A458", "A461", "A462", "A463", "A477",
        "A516", "A517", "A530", "A535"
    };
    if ((unsigned int)method >= ASI_DCP_V27_METHOD_COUNT)
        return NULL;
    return tags[(unsigned int)method];
}

static bool surface_valid(const struct asi_dcp_v27_surface *s)
{
    uint64_t bytes = (uint64_t)s->stride * s->height;
    /* Linux keeps scanout at 42 DMA bits, independently of the firmware
     * CPU's 41-bit untyped-buffer limit (dcp.c). This does not establish
     * that an IOVA is mapped; the owner must do so. */
    const uint64_t dma_limit = UINT64_C(1) << 42;
    return s->width != 0 && s->height != 0 &&
           (uint64_t)s->width * 4 <= s->stride &&
           bytes <= UINT32_MAX && bytes <= s->mapped_size &&
           s->iova != 0 && s->iova < dma_limit &&
           bytes <= dma_limit - s->iova;
}

static void surface_write(uint8_t *p, const struct asi_dcp_v27_surface *s)
{
    uint32_t bytes = s->stride * s->height;
    p[2] = (uint8_t)s->premultiplied;
    put32(p + 3, 1);       /* plane_cnt */
    put32(p + 7, 1);       /* plane_cnt2 */
    put32(p + 11, UINT32_C(0x42475241)); /* fourcc('A','R','G','B') */
    p[19] = 13;           /* DCP_XFER_FUNC_SDR */
    p[20] = 12;           /* DCP_COLORSPACE_NATIVE for RGB in plane.c */
    put32(p + 21, s->stride);
    p[25] = 1;            /* u16 pix_size */
    p[27] = 1;            /* pel_w */
    p[28] = 1;            /* pel_h */
    put32(p + 33, s->width);
    put32(p + 37, s->height);
    put32(p + 41, bytes);
    put64(p + 81, 1);      /* has_comp */
    put32(p + 89, s->width);
    put32(p + 93, s->height);
    put32(p + 105, s->stride);
    put32(p + 109, bytes);
    p[113] = 1;           /* u16 tile_size: one uncompressed pixel */
    p[115] = 1;
    p[116] = 1;
    put64(p + 329, 1);     /* has_planes; 3 * 80-byte plane records */
}

int asi_dcp_v27_surface_pack(void *out, size_t size,
                            const struct asi_dcp_v27_surface *surface)
{
    if (!out || !surface)
        return ASI_DCP_V27_ERR_ARGUMENT;
    if (size < ASI_DCP_V27_SURFACE_SIZE)
        return ASI_DCP_V27_ERR_SIZE;
    if (!surface_valid(surface))
        return ASI_DCP_V27_ERR_RANGE;
    memset(out, 0, ASI_DCP_V27_SURFACE_SIZE);
    surface_write(out, surface);
    return ASI_DCP_V27_OK;
}

static bool rect_valid(const struct asi_dcp_v27_rect *r)
{
    return r->width && r->height && r->x <= UINT32_MAX - r->width &&
           r->y <= UINT32_MAX - r->height;
}

static void rect_write(uint8_t *p, const struct asi_dcp_v27_rect *r)
{
    put32(p, r->x);
    put32(p + 4, r->y);
    put32(p + 8, r->width);
    put32(p + 12, r->height);
}

static uint64_t integer_nits_bits(uint32_t nits)
{
    unsigned int exponent = 0;
    uint32_t v = nits;
    if (!nits)
        return 0;
    while (v >>= 1)
        ++exponent;
    /* Exact IEEE754 double representation of any u32, without kernel FP. */
    return ((uint64_t)(exponent + 1023u) << 52) |
           ((uint64_t)(nits ^ (UINT32_C(1) << exponent)) << (52u - exponent));
}

static int v27_swap_pack_common(void *out, size_t size,
                                const struct asi_dcp_v27_swap *swap,
                                bool v27_3)
{
    uint8_t *p = out;
    const size_t wire_size = v27_3 ? ASI_DCP_V27_3_SWAP_SIZE : ASI_DCP_V27_SWAP_SIZE;
    const size_t s_hdr = v27_3 ? 0x40u : 0u;
    const size_t s_bl = v27_3 ? 0x60u : 0u;
    const size_t s_tail = v27_3 ? 0x150u : 0u;

    if (!out || !swap)
        return ASI_DCP_V27_ERR_ARGUMENT;
    if (size < wire_size)
        return ASI_DCP_V27_ERR_SIZE;
    if (swap->enabled & ~(ASI_DCP_V27_BACKGROUND | UINT32_C(15)))
        return ASI_DCP_V27_ERR_RANGE;
    for (unsigned int i = 0; i < 4; ++i) {
        const struct asi_dcp_v27_plane *s = &swap->planes[i];
        if (!s->present)
            continue;
        if (!(swap->enabled & (UINT32_C(1) << i)) ||
            !surface_valid(&s->surface) || !rect_valid(&s->src) ||
            !rect_valid(&s->dst) ||
            (uint64_t)s->src.x + s->src.width > s->surface.width ||
            (uint64_t)s->src.y + s->src.height > s->surface.height)
            return ASI_DCP_V27_ERR_RANGE;
    }
    memset(p, 0, wire_size);
    put64(p, swap->timestamp);
    put64(p + 8, swap->timestamp ?
          (swap->previous_submit_timestamp ? swap->previous_submit_timestamp :
           swap->timestamp) : 0);
    put64(p + 48, swap->timestamp);
    put32(p + 0x98u + s_hdr, swap->swap_id);
    put32(p + 0x14cu + s_hdr, swap->enabled);
    put32(p + 0x150u + s_hdr, swap->enabled);
    put32(p + 0x154u + s_hdr, swap->background);
    p[0x354u + s_bl] = (uint8_t)swap->brightness_update;
    if (swap->brightness_update)
        put64(p + 0x35eu + s_bl, integer_nits_bits(swap->brightness_nits));
    for (unsigned int i = 0; i < 4; ++i) {
        const struct asi_dcp_v27_plane *s = &swap->planes[i];
        p[0xfebu + s_tail + i] = (uint8_t)!s->present;
        if (!s->present)
            continue;
        rect_write(p + 0xacu + s_hdr + 16u * i, &s->src);
        rect_write(p + 0x10cu + s_hdr + 16u * i, &s->dst);
        surface_write(p + 0x6e0u + s_tail + ASI_DCP_V27_SURFACE_SIZE * i, &s->surface);
        put64(p + 0xf90u + s_tail + 8u * i, s->surface.iova);
    }
    put32(p + 0xfe2u + s_tail, (uint32_t)swap->clear);
    p[0xff0u + s_tail] = 1;         /* unkU32Ptr_null */
    p[0xff1u + s_tail] = 1;         /* unkU32out_null */
    return ASI_DCP_V27_OK;
}

int asi_dcp_v27_swap_pack(void *out, size_t size,
                         const struct asi_dcp_v27_swap *swap)
{
    return v27_swap_pack_common(out, size, swap, false);
}

int asi_dcp_v27_3_swap_pack(void *out, size_t size,
                           const struct asi_dcp_v27_swap *swap)
{
    return v27_swap_pack_common(out, size, swap, true);
}

int asi_dcp_v27_start_pack(void *out, size_t size, uint32_t swap_id,
                          uint64_t client, bool client_null)
{
    uint8_t *p = out;
    if (!out)
        return ASI_DCP_V27_ERR_ARGUMENT;
    if (size < ASI_DCP_V27_START_SIZE)
        return ASI_DCP_V27_ERR_SIZE;
    memset(p, 0, ASI_DCP_V27_START_SIZE);
    put32(p, swap_id);
    put64(p + 4, client);
    p[12] = (uint8_t)client_null;
    return ASI_DCP_V27_OK;
}

int asi_dcp_v27_start_reply(const void *data, size_t size,
                           uint32_t *swap_id, uint32_t *firmware_status)
{
    const uint8_t *p = data;
    if (!data || !swap_id || !firmware_status)
        return ASI_DCP_V27_ERR_ARGUMENT;
    if (size != 8)
        return ASI_DCP_V27_ERR_SIZE;
    *swap_id = get32(p);
    *firmware_status = get32(p + 4);
    return ASI_DCP_V27_OK;
}

int asi_dcp_v27_submit_reply_parse(const void *data, size_t size,
                                 struct asi_dcp_v27_submit_reply *reply)
{
    const uint8_t *p = data;
    if (!data || !reply)
        return ASI_DCP_V27_ERR_ARGUMENT;
    if (size != 0xc)
        return ASI_DCP_V27_ERR_SIZE;
    if (p[0] > 1)
        return ASI_DCP_V27_ERR_WIRE;
    reply->out_value = p[0] != 0;
    reply->out_u32 = get32(p + 1);
    reply->firmware_status = get32(p + 5);
    return ASI_DCP_V27_OK;
}

int asi_dcp_v27_completion_parse(unsigned int tag, const void *data, size_t size,
                               struct asi_dcp_v27_completion *completion)
{
    const uint8_t *p = data;
    if (!data || !completion)
        return ASI_DCP_V27_ERR_ARGUMENT;
    if (tag != ASI_DCP_V27_COMPLETE_TAG)
        return ASI_DCP_V27_ERR_WIRE;
    if (size != ASI_DCP_V27_COMPLETE_SIZE)
        return ASI_DCP_V27_ERR_SIZE;
    /* Eight fixed slots, but unused slots contain uninitialized firmware
     * memory. Never copy them, infer completions from them, or log them. */
    if (p[0x72c] > 1 || (!p[0x72c] && get32(p + 0x727) > 8))
        return ASI_DCP_V27_ERR_WIRE;
    completion->swap_id = get32(p);
    completion->data_present = p[0x72c] == 0;
    completion->info_count = completion->data_present ? get32(p + 0x727) : 0;
    return ASI_DCP_V27_OK;
}

static void v27_put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

/* sizeof(struct dcp_plane_info) */
#define V27_PLANE_INFO_SIZE 80u

static uint32_t v27_h17g_fourcc(enum asi_dcp_h17g_format format)
{
    /* Wire values match Linux drivers/gpu/drm/apple/iomfb_plane.h. */
    switch (format) {
    case ASI_DCP_H17G_FORMAT_L10R:
        return UINT32_C(0x6c313072); /* 'r01l' */
    case ASI_DCP_H17G_FORMAT_NV12:
        return UINT32_C(0x34323076); /* 'v024' */
    case ASI_DCP_H17G_FORMAT_NV12_FULL:
        return UINT32_C(0x34323066); /* 'f024' */
    case ASI_DCP_H17G_FORMAT_P010:
        return UINT32_C(0x78343230); /* '024x' */
    case ASI_DCP_H17G_FORMAT_P010_FULL:
        return UINT32_C(0x78663230); /* '02fx' */
    case ASI_DCP_H17G_FORMAT_BGRA8:
    default:
        return UINT32_C(0x42475241); /* 'ARGB' */
    }
}

/* One struct dcp_plane_info of a linear surface: one pixel per element. */
static void v27_h17g_plane_write(uint8_t *p, uint32_t width, uint32_t height,
                                 uint32_t offset, uint32_t stride,
                                 uint16_t element_bytes)
{
    put32(p, width);
    put32(p + 4, height);
    put32(p + 8, offset);     /* base */
    put32(p + 12, offset);
    put32(p + 16, stride);
    put32(p + 20, stride * height);
    v27_put16(p + 24, element_bytes); /* tile_size */
    p[26] = 1;                /* tile_w */
    p[27] = 1;                /* tile_h */
}

static void v27_h17g_surface_write(uint8_t *p, const struct asi_dcp_h17g_surface *s)
{
    const bool video = asi_dcp_h17g_format_is_video(s->format);
    const uint16_t element = (uint16_t)asi_dcp_h17g_format_bytes(s->format);
    uint32_t bytes = s->stride * s->height;
    uint8_t colorspace;
    uint8_t xfer;

    /* Wire values match Linux drivers/gpu/drm/apple/iomfb_plane.h:
     * 12 = DCP_COLORSPACE_P3_D65, 9 = DCP_COLORSPACE_BT2020, 2 = BT709,
     * 1 = BT601. */
    switch (s->colorspace) {
    case ASI_DCP_H17G_COLORSPACE_BT2020:
        colorspace = 9u;
        break;
    case ASI_DCP_H17G_COLORSPACE_BT709:
        colorspace = 2u;
        break;
    case ASI_DCP_H17G_COLORSPACE_BT601:
        colorspace = 1u;
        break;
    case ASI_DCP_H17G_COLORSPACE_P3_D65:
    case ASI_DCP_H17G_COLORSPACE_UNSPECIFIED:
    default:
        colorspace = 12u;
        break;
    }

    switch (s->xfer_func) {
    case ASI_DCP_H17G_XFER_PQ:
        xfer = 16u; /* DCP_XFER_FUNC_PQ (ST 2084) */
        break;
    case ASI_DCP_H17G_XFER_LINEAR:
        xfer = 8u;  /* DCP_XFER_FUNC_LINEAR */
        break;
    case ASI_DCP_H17G_XFER_BT601:
        xfer = 1u;  /* DCP_XFER_FUNC_BT601 */
        break;
    case ASI_DCP_H17G_XFER_BT1886:
        xfer = 2u;  /* DCP_XFER_FUNC_BT1886 */
        break;
    case ASI_DCP_H17G_XFER_SRGB:
    default:
        xfer = 13u; /* DCP_XFER_FUNC_SDR */
        break;
    }

    /* Unshifted v27 struct dcp_surface (0x22c bytes), with fw27 element
     * geometry (pix_size = tile_size = bytes per element, has_compr_info = 0
     * for linear).
     * Primary X8R8G8B8/X2R10G10B10 planes use premultiplied blending over black
     * so A=0 pixels scan out cleanly; straight-alpha cursor planes set
     * straight_alpha=1 so DCP blends anti-aliased edges by coverage without
     * additive halos. Video has no alpha and keeps the flag, as Linux does. */
    p[2] = (uint8_t)(s->straight_alpha ? 0u : 1u); /* is_premultiplied */
    put32(p + 3, video ? 2u : 1u);  /* plane_cnt */
    put32(p + 7, video ? 2u : 1u);  /* plane_cnt2 */
    put32(p + 11, v27_h17g_fourcc(s->format));
    p[19] = xfer;             /* DCP_XFER_FUNC_* */
    p[20] = colorspace;       /* DCP_COLORSPACE_* */
    put32(p + 21, s->stride);
    v27_put16(p + 25, element); /* pix_size */
    p[27] = 1;                /* pel_w */
    p[28] = 1;                /* pel_h */
    put32(p + 33, s->width);
    put32(p + 37, s->height);
    put64(p + 81, 1);         /* has_comp */
    v27_h17g_plane_write(p + 89, s->width, s->height, 0, s->stride, element);
    if (video) {
        /* The chroma element is one Cb/Cr pair. */
        v27_h17g_plane_write(p + 89 + V27_PLANE_INFO_SIZE, s->width / 2u,
                             s->height / 2u, s->chroma_offset, s->stride,
                             (uint16_t)(element * 2u));
        bytes += s->stride * (s->height / 2u);
    }
    put32(p + 41, bytes);     /* buf_size: the planes, without any gap */
    put64(p + 329, 1);        /* has_planes */
    put64(p + 493, 0);        /* has_compr_info = 0 (linear uncompressed) */
}

uint64_t asi_dcp_v27_h17g_surface_extent(const struct asi_dcp_h17g_surface *s)
{
    uint64_t bytes;

    if (!s || (unsigned int)s->format >= (unsigned int)ASI_DCP_H17G_FORMAT_COUNT ||
        s->width == 0 || s->height == 0 ||
        s->width > 16384u || s->height > 16384u || (s->stride & 63u) != 0 ||
        (uint64_t)s->width * asi_dcp_h17g_format_bytes(s->format) > s->stride)
        return 0;
    bytes = (uint64_t)s->stride * s->height;
    if (asi_dcp_h17g_format_is_video(s->format)) {
        /* Chroma has half the size in both directions and must not overlap
         * the luma rows. */
        if (((s->width | s->height) & 1u) != 0 ||
            (s->chroma_offset & 63u) != 0 || s->chroma_offset < bytes)
            return 0;
        bytes = (uint64_t)s->chroma_offset + (uint64_t)s->stride * (s->height / 2u);
    }
    return bytes <= UINT32_MAX ? bytes : 0;
}

bool asi_dcp_v27_h17g_plane_valid(const struct asi_dcp_h17g_plane *plane)
{
    const uint64_t dma_limit = UINT64_C(1) << 42;
    const struct asi_dcp_h17g_surface *f;
    const struct asi_dcp_h17g_rect *src, *dst;
    uint64_t bytes;

    if (!plane || !plane->present)
        return false;
    f = &plane->surface;
    src = &plane->src;
    dst = &plane->dst;
    bytes = asi_dcp_v27_h17g_surface_extent(f);
    if (bytes == 0 || bytes > f->mapped_size ||
        f->iova == 0 || (f->iova & 63u) != 0 ||
        f->iova >= dma_limit || bytes > dma_limit - f->iova ||
        src->width == 0 || src->height == 0 ||
        dst->width == 0 || dst->height == 0 ||
        (uint64_t)src->x + src->width > f->width ||
        (uint64_t)src->y + src->height > f->height ||
        (uint64_t)src->width >
            (uint64_t)dst->width * ASI_DCP_H17G_MAX_DOWNSCALE ||
        (uint64_t)dst->width >
            (uint64_t)src->width * ASI_DCP_H17G_MAX_UPSCALE ||
        (uint64_t)src->height >
            (uint64_t)dst->height * ASI_DCP_H17G_MAX_DOWNSCALE ||
        (uint64_t)dst->height >
            (uint64_t)src->height * ASI_DCP_H17G_MAX_UPSCALE)
        return false;
    /* A video picture starts and ends on a whole chroma sample and shows at
     * least the number of pixels DCP needs for a layer. */
    return !asi_dcp_h17g_format_is_video(f->format) ||
           (((src->x | src->y | src->width | src->height) & 1u) == 0 &&
            dst->width >= ASI_DCP_H17G_LAYER_MIN_PIXELS &&
            dst->height >= ASI_DCP_H17G_LAYER_MIN_PIXELS);
}

/* Exact IEEE 754 binary64 nearest num / den, for small positive integers
 * (derived from Linux MIT-licensed drivers/gpu/drm/apple/dcp-edr.h). */
static uint64_t v27_binary64_ratio(uint64_t num, uint64_t den)
{
    uint64_t mantissa = 0;
    int exponent = 0;

    if (num == 0 || den == 0)
        return 0;
    while (num >= 2u * den) {
        den <<= 1;
        exponent++;
    }
    while (num < den) {
        num <<= 1;
        exponent--;
    }
    for (unsigned int i = 0; i < 53u; i++) {
        mantissa <<= 1;
        if (num >= den) {
            mantissa |= 1u;
            num -= den;
        }
        num <<= 1;
    }
    if (num >= den && ++mantissa == (UINT64_C(1) << 53)) {
        mantissa >>= 1;
        exponent++;
    }
    return ((uint64_t)(exponent + 1023) << 52) |
           (mantissa & ((UINT64_C(1) << 52) - 1u));
}

static void v27_backlight_write_at(uint8_t *p, size_t bl_shift, uint32_t nits,
                                   uint32_t max_nits,
                                   uint32_t edr_headroom_x1000,
                                   uint32_t edr_peak_nits)
{
    uint32_t hm = edr_headroom_x1000 > 1000u ? edr_headroom_x1000 : 1000u;
    uint32_t peak = edr_peak_nits > max_nits ? edr_peak_nits : max_nits;
    uint64_t bri = (uint64_t)nits * (uint64_t)hm / 1000u;
    uint64_t ceiling = integer_nits_bits(hm > 1000u ? peak : max_nits);
    uint64_t limit = ceiling;

    if (nits > 0 && bri == 0)
        bri = 1u;
    if (hm > 1000u && bri > peak)
        bri = peak;
    if (hm > 1000u && bri * 13u > 4000u)
        limit = v27_binary64_ratio(bri * 13u, 10u);

    put64(p + 0x36eu + bl_shift, ceiling);
    put64(p + 0x376u + bl_shift, limit);
    put32(p + 0x354u + bl_shift, 1);
    p[0x358u + bl_shift] = 1;
    p[0x359u + bl_shift] = 1;
    p[0x35au + bl_shift] = 1;
    v27_put16(p + 0x35cu + bl_shift, 1);
    put64(p + 0x35eu + bl_shift, v27_binary64_ratio(bri, 1u));
    put64(p + 0x37eu + bl_shift, v27_binary64_ratio(1000u, hm));
    put64(p + 0x3e6u + bl_shift, v27_binary64_ratio(hm, 1000u));
}

static int v27_swap_pack_h17g_common(void *out, size_t size,
                                     const struct asi_dcp_h17g_swap *swap,
                                     bool v27_3)
{
    uint8_t *p = out;
    const size_t wire_size = v27_3 ? ASI_DCP_V27_3_SWAP_SIZE : ASI_DCP_V27_SWAP_SIZE;
    const size_t s_hdr = v27_3 ? 0x40u : 0u;
    const size_t s_bl = v27_3 ? 0x60u : 0u;
    const size_t s_tail = v27_3 ? 0x150u : 0u;

    if (!out || !swap)
        return ASI_DCP_V27_ERR_ARGUMENT;
    if (size < wire_size)
        return ASI_DCP_V27_ERR_SIZE;
    if (swap->enabled & ~(ASI_DCP_V27_BACKGROUND | UINT32_C(15)))
        return ASI_DCP_V27_ERR_RANGE;
    if (swap->previous_submit_timestamp && !swap->timestamp)
        return ASI_DCP_V27_ERR_RANGE;
    if (swap->brightness_update &&
        (swap->brightness_max_nits == 0 ||
         swap->brightness_max_nits > ASI_DCP_H17G_MAX_NITS ||
         swap->brightness_nits == 0 ||
         swap->brightness_nits > swap->brightness_max_nits))
        return ASI_DCP_V27_ERR_RANGE;
    for (unsigned int i = 0; i < 4; ++i) {
        if (swap->planes[i].present &&
            (!(swap->enabled & (UINT32_C(1) << i)) ||
             !asi_dcp_v27_h17g_plane_valid(&swap->planes[i])))
            return ASI_DCP_V27_ERR_RANGE;
    }

    memset(p, 0, wire_size);
    if (swap->timestamp) {
        put64(p, swap->timestamp);
        put64(p + 8, swap->previous_submit_timestamp ?
              swap->previous_submit_timestamp : swap->timestamp);
        put64(p + 48, swap->timestamp);
    }
    put32(p + 0x98u + s_hdr, swap->swap_id);
    put32(p + 0x14cu + s_hdr, swap->enabled);
    put32(p + 0x150u + s_hdr, swap->enabled);
    put32(p + 0x154u + s_hdr, swap->background);
    if (swap->brightness_update)
        v27_backlight_write_at(p, s_bl, swap->brightness_nits,
                               swap->brightness_max_nits,
                               swap->edr_headroom_x1000, swap->edr_peak_nits);
    for (unsigned int i = 0; i < 4; ++i) {
        const struct asi_dcp_h17g_plane *s = &swap->planes[i];
        p[0xfebu + s_tail + i] = (uint8_t)!s->present;
        if (!s->present)
            continue;
        put32(p + 0xacu + s_hdr + 16u * i, s->src.x);
        put32(p + 0xacu + s_hdr + 16u * i + 4u, s->src.y);
        put32(p + 0xacu + s_hdr + 16u * i + 8u, s->src.width);
        put32(p + 0xacu + s_hdr + 16u * i + 12u, s->src.height);
        put32(p + 0x10cu + s_hdr + 16u * i, s->dst.x);
        put32(p + 0x10cu + s_hdr + 16u * i + 4u, s->dst.y);
        put32(p + 0x10cu + s_hdr + 16u * i + 8u, s->dst.width);
        put32(p + 0x10cu + s_hdr + 16u * i + 12u, s->dst.height);
        v27_h17g_surface_write(p + 0x6e0u + s_tail + ASI_DCP_V27_SURFACE_SIZE * i,
                               &s->surface);
        put64(p + 0xf90u + s_tail + 8u * i, s->surface.iova);
    }
    put32(p + 0xfe2u + s_tail, (uint32_t)swap->clear);
    p[0xff0u + s_tail] = 1; /* unkU32Ptr_null */
    p[0xff1u + s_tail] = 1; /* unkU32out_null */
    return ASI_DCP_V27_OK;
}

int asi_dcp_v27_swap_pack_h17g(void *out, size_t size,
                               const struct asi_dcp_h17g_swap *swap)
{
    return v27_swap_pack_h17g_common(out, size, swap, false);
}

int asi_dcp_v27_3_swap_pack_h17g(void *out, size_t size,
                                 const struct asi_dcp_h17g_swap *swap)
{
    return v27_swap_pack_h17g_common(out, size, swap, true);
}

static int v27_blank_pack_common(void *out, size_t size, uint32_t swap_id,
                                 uint32_t max_nits, bool v27_3)
{
    uint8_t *p = out;
    const size_t wire_size = v27_3 ? ASI_DCP_V27_3_SWAP_SIZE : ASI_DCP_V27_SWAP_SIZE;
    const size_t s_hdr = v27_3 ? 0x40u : 0u;
    const size_t s_bl = v27_3 ? 0x60u : 0u;
    const size_t s_tail = v27_3 ? 0x150u : 0u;

    if (!out)
        return ASI_DCP_V27_ERR_ARGUMENT;
    if (size < wire_size)
        return ASI_DCP_V27_ERR_SIZE;
    if (max_nits == 0 || max_nits > ASI_DCP_H17G_MAX_NITS)
        return ASI_DCP_V27_ERR_RANGE;
    memset(p, 0, wire_size);
    put32(p + 0x98u + s_hdr, swap_id);
    put32(p + 0x14cu + s_hdr, ASI_DCP_V27_BACKGROUND | 0x7u);
    put32(p + 0x150u + s_hdr, ASI_DCP_V27_BACKGROUND | 0x7u);
    put32(p + 0x154u + s_hdr, 0);
    v27_backlight_write_at(p, s_bl, 0, max_nits, 0, 0);
    memset(p + 0xfebu + s_tail, 1, 4); /* all surf_null = 1 */
    p[0xff0u + s_tail] = 1;
    p[0xff1u + s_tail] = 1;
    return ASI_DCP_V27_OK;
}

int asi_dcp_v27_blank_pack(void *out, size_t size, uint32_t swap_id,
                           uint32_t max_nits)
{
    return v27_blank_pack_common(out, size, swap_id, max_nits, false);
}

int asi_dcp_v27_3_blank_pack(void *out, size_t size, uint32_t swap_id,
                             uint32_t max_nits)
{
    return v27_blank_pack_common(out, size, swap_id, max_nits, true);
}
