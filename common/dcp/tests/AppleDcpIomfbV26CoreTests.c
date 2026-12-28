/* SPDX-License-Identifier: MIT */
/* Copyright 2021 Alyssa Rosenzweig
 * Copyright The Asahi Linux Contributors
 * The ref_* functions repeat, on the Linux structures, the steps the Linux
 * driver runs (MIT option of iomfb_template.c, iomfb_h17p.c, plane.c at
 * e50ba38). They never use the codec's offsets or byte helpers.
 * Failure cases are listed in H17G-FAILURE-MODEL.md. */
#include "../AppleDcpIomfbV26Core.h"
#include "H17GLinuxReference.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr)                                                         \
    do {                                                                    \
        if (!(expr)) {                                                      \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                    #expr);                                                 \
            exit(1);                                                        \
        }                                                                   \
    } while (0)

#define IOMFB_SET_BACKGROUND 0x80000000u
#define DCP_SWAP_FLAGS1 0x34865202ULL
#define DCP_SWAP_FLAGS2 0x4ULL
#define DCP_FORMAT_BGRA 0x42475241u
/* iomfb_plane.h: fourcc_code('r', '0', '1', 'l') */
#define DCP_FORMAT_L10R 0x6c313072u
#define DCP_XFER_FUNC_SRGB 13u
#define DCP_COLORSPACE_UNSPECIFIED 0u
#define DCP_COLORSPACE_P3_D65 12u
#define DCP_ADDR_FMT_LINEAR 0u
#define SWAP_SURFACES 4u
#define J813_MAX_NITS 500u
#define J813_PRIMARY_SLOT 2u
#define DISP0_IOVA_BASE UINT64_C(0x10000000000)

_Static_assert(offsetof(struct dcp_swap_h17p, swap_id) == 0x98, "swap_id");
_Static_assert(offsetof(struct dcp_swap_h17p, swap_enabled) == 0x14c, "enabled");
_Static_assert(offsetof(struct dcp_swap_h17p, bl_unk) == 0x32f, "DAC block");
_Static_assert(offsetof(struct dcp_swap_submit_req_h17p, surf) == 0x58a, "surf");
_Static_assert(sizeof(struct dcp_surface) == 0x1fd, "dcp_surface");

/* iomfb_h17p.c iomfb_nits_binary64_h17p(), with fls() spelled out. */
static u64 ref_nits_binary64(u32 nits)
{
    u64 value = 0;
    unsigned int exponent;

    if (nits) {
        exponent = 31u - (unsigned int)__builtin_clz(nits);
        value = (u64)(exponent + 1023) << 52;
        value |= ((u64)nits << (52 - exponent)) & ((1ULL << 52) - 1);
    }
    return value;
}

static void ref_put_le16(u8 *p, u16 v) { memcpy(p, &v, sizeof(v)); }
static void ref_put_le32(u8 *p, u32 v) { memcpy(p, &v, sizeof(v)); }
static void ref_put_le64(u8 *p, u64 v) { memcpy(p, &v, sizeof(v)); }

/* iomfb_h17p.c iomfb_encode_backlight_swap_h17p(). */
static void ref_encode_backlight_swap(u8 *swap, u32 nits, u32 maximum,
                                      int update)
{
    u64 ceiling = ref_nits_binary64(maximum);
    u64 unity = ref_nits_binary64(1);

    memset(swap + 0x32f, 0, 0xd);
    memset(swap + 0x354, 0, 0x9a);
    ref_put_le64(swap + 0x36e, ceiling);
    ref_put_le64(swap + 0x376, ceiling);
    if (!update)
        return;
    ref_put_le32(swap + 0x354, 1);
    swap[0x358] = 1;
    swap[0x359] = 1;
    swap[0x35a] = 1;
    ref_put_le16(swap + 0x35c, 1);
    ref_put_le64(swap + 0x35e, ref_nits_binary64(nits));
    ref_put_le64(swap + 0x37e, unity);
    ref_put_le64(swap + 0x3e6, unity);
}

/* iomfb_template.c dcp_prepare_clear_swap() for H17 with a panel. */
static void ref_prepare_clear_swap(struct dcp_swap_submit_req_h17p *swap)
{
    memset(swap, 0, sizeof(*swap));
    swap->swap.swap_enabled = swap->swap.swap_completed =
        IOMFB_SET_BACKGROUND | 0x7;
    swap->swap.bg_color = 0xFF000000;
    swap->swap.bl_unk = 1;
    swap->swap.bl_value = 0;
    swap->swap.bl_power = 0;
    for (unsigned int l = 0; l < SWAP_SURFACES; l++)
        swap->surf_null[l] = 1;
    swap->unknown_pointer_null = 1;
    swap->unknown_output_null = 1;
}

/* iomfb_template.c dcp_h17p_prepare_swap() on the H17G profile. */
static void ref_prepare_swap_h17g(struct dcp_swap_submit_req_h17p *req)
{
    req->swap.flags1 = DCP_SWAP_FLAGS1;
    req->swap.flags2 = DCP_SWAP_FLAGS2;
    req->swap.h17p_pre_swap_id[0x00] = 2;
    req->swap.h17p_pre_swap_id[0x28] = 3;

    for (unsigned int i = 0; i < SWAP_SURFACES; i++) {
        u8 *p = (u8 *)&req->surf[i];
        size_t n = sizeof(req->surf[i]);

        memmove(p + 1, p + 3, n - 3);
        memset(p + n - 2, 0, 2);
    }
    {
        u8 *r = (u8 *)req;
        size_t n = sizeof(*req);
        size_t off = offsetof(struct dcp_swap_submit_req_h17p, surf_iova);

        memmove(r + off - 2, r + off, n - off);
        memset(r + n - 2, 0, 2);
    }
}

/* iomfb_template.c iomfb_blank() + dcp_swap_clear_started() on H17G. */
static void ref_blank(struct dcp_swap_submit_req_h17p *req, u32 swap_id,
                      u32 maximum)
{
    ref_prepare_clear_swap(req);
    ref_encode_backlight_swap((u8 *)&req->swap, 0, maximum, 1);
    req->swap.swap_id = swap_id;
    ref_prepare_swap_h17g(req);
}

struct ref_plane {
    int visible;
    u32 format; /* 0 = DRM XRGB8888 -> BGRA; DCP_FORMAT_L10R for XRGB2101010 */
    u32 width, height, pitch;
    u64 iova;
    struct dcp_rect src, dst;
};

/* plane.c apple_plane_atomic_update() for a linear single-plane framebuffer:
 * XRGB8888 (BGRA, premultiplied) or XRGB2101010 (L10R, not premultiplied). */
static void ref_surface_linear(struct dcp_surface *surf,
                               const struct ref_plane *pl)
{
    u32 size = pl->height * pl->pitch;

    memset(surf, 0, sizeof(*surf));
    /* plane.c: premultiplied for XRGB8888 only; dropped by the H17G shift. */
    surf->is_premultiplied = pl->format == 0;
    surf->plane_cnt = 1;
    surf->plane_cnt2 = 1;
    surf->format = pl->format != 0 ? pl->format : DCP_FORMAT_BGRA;
    surf->xfer_func = DCP_XFER_FUNC_SRGB;
    surf->colorspace = DCP_COLORSPACE_UNSPECIFIED;
    surf->stride = pl->pitch;
    surf->width = pl->width;
    surf->height = pl->height;
    surf->surface_id = 77; /* the DRM plane id; H17 flush zeroes it */
    surf->buf_size = size;
    surf->pix_size = 1;
    surf->pel_w = 1;
    surf->pel_h = 1;
    surf->has_comp = 1;
    surf->has_planes = 1;
    surf->has_compr_info = 1;
    surf->planes[0].width = pl->width;
    surf->planes[0].height = pl->height;
    surf->planes[0].base = 0;
    surf->planes[0].offset = 0;
    surf->planes[0].tile_w = 1;
    surf->planes[0].tile_h = 1;
    surf->planes[0].stride = pl->pitch;
    surf->planes[0].size = size;
    surf->planes[0].tile_size = 1;
    surf->planes[0].address_fmt = DCP_ADDR_FMT_LINEAR;
}

/* iomfb_template.c dcp_flush() for an H17G eDP panel, then the swap_id from
 * the A406 reply and dcp_h17p_prepare_swap(). */
static void ref_present(struct dcp_swap_submit_req_h17p *req,
                        const struct ref_plane planes[SWAP_SURFACES],
                        unsigned int crtc_slots, int first_clear,
                        u64 timestamp, u64 submit_timestamp,
                        u32 nits, u32 maximum, u32 swap_id)
{
    int has_surface = 0;

    memset(req, 0, sizeof(*req));
    for (unsigned int l = 0; l < SWAP_SURFACES; l++)
        req->surf_null[l] = 1;
    req->unknown_pointer_null = 1;
    req->unknown_output_null = 1;
    if (first_clear) {
        req->swap.swap_enabled = IOMFB_SET_BACKGROUND | 0x7;
        req->swap.bg_color = 0xFF000000;
    }
    for (unsigned int l = 0; l < SWAP_SURFACES; l++) {
        if (!(crtc_slots & (1u << l)))
            continue;
        req->swap.swap_enabled |= 1u << l;
        if (!planes[l].visible)
            continue;
        req->surf_null[l] = 0;
        has_surface = 1;
        req->swap.src_rect[l] = planes[l].src;
        req->swap.dst_rect[l] = planes[l].dst;
        req->surf_iova[l] = planes[l].iova;
        ref_surface_linear(&req->surf[l].base, &planes[l]);
        req->surf[l].base.surface_id = 0;
        if (req->surf[l].base.colorspace == DCP_COLORSPACE_UNSPECIFIED)
            req->surf[l].base.colorspace = DCP_COLORSPACE_P3_D65;
    }
    if (!has_surface) {
        req->swap.swap_enabled |= IOMFB_SET_BACKGROUND;
        req->swap.bg_color = 0xFF000000;
        req->clear = 1;
    }
    if (has_surface && timestamp) {
        if (!submit_timestamp)
            submit_timestamp = timestamp;
        req->swap.timestamp[0] = timestamp;
        req->swap.timestamp[1] = submit_timestamp;
        req->swap.timestamp[6] = timestamp;
    }
    req->swap.swap_completed = req->swap.swap_enabled;
    if (nits > 0)
        ref_encode_backlight_swap((u8 *)&req->swap, nits, maximum, 1);
    req->swap.swap_id = swap_id;
    ref_prepare_swap_h17g(req);
}

static struct ref_plane j813_full_screen(u64 iova)
{
    struct ref_plane p = {0};
    p.visible = 1;
    p.width = 2560;
    p.height = 1664;
    p.pitch = 10240;
    p.iova = iova;
    p.src = (struct dcp_rect){0, 0, 2560, 1664};
    p.dst = (struct dcp_rect){0, 0, 2560, 1664};
    return p;
}

static void codec_plane(struct asi_dcp_h17g_plane *out,
                        const struct ref_plane *in)
{
    memset(out, 0, sizeof(*out));
    out->present = in->visible != 0;
    out->surface.width = in->width;
    out->surface.height = in->height;
    out->surface.stride = in->pitch;
    out->surface.mapped_size = (uint64_t)in->pitch * in->height;
    out->surface.iova = in->iova;
    out->surface.colorspace = ASI_DCP_H17G_COLORSPACE_P3_D65;
    out->surface.format = in->format == DCP_FORMAT_L10R
                              ? ASI_DCP_H17G_FORMAT_L10R
                              : ASI_DCP_H17G_FORMAT_BGRA8;
    out->src = (struct asi_dcp_h17g_rect){in->src.x, in->src.y, in->src.w,
                                          in->src.h};
    out->dst = (struct asi_dcp_h17g_rect){in->dst.x, in->dst.y, in->dst.w,
                                          in->dst.h};
}

static void compare(const char *what, const void *codec, const void *ref)
{
    const u8 *a = codec;
    const u8 *b = ref;
    for (size_t i = 0; i < ASI_DCP_H17G_SUBMIT_SIZE; ++i) {
        if (a[i] != b[i]) {
            fprintf(stderr, "%s: byte 0x%zx codec 0x%02x linux 0x%02x\n",
                    what, i, a[i], b[i]);
            exit(1);
        }
    }
}

static void test_blank(void)
{
    struct dcp_swap_submit_req_h17p ref;
    uint8_t buf[ASI_DCP_H17G_SUBMIT_SIZE + 1];
    const uint32_t ids[] = {0, 1, 0x1234, 0xffffffffu};
    const uint32_t maxima[] = {1, 500, 1000, ASI_DCP_H17G_MAX_NITS};

    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
        for (size_t m = 0; m < sizeof(maxima) / sizeof(maxima[0]); ++m) {
            ref_blank(&ref, ids[i], maxima[m]);
            memset(buf, 0xa5, sizeof(buf));
            /* Unaligned destination on purpose. */
            CHECK(asi_dcp_h17g_blank_pack(buf + 1, ASI_DCP_H17G_SUBMIT_SIZE,
                                          ids[i], maxima[m]) == 0);
            compare("blank", buf + 1, &ref);
        }
    }
    /* The record really is black, surface-free and 0 nits. */
    ref_blank(&ref, 7, J813_MAX_NITS);
    CHECK(ref.swap.bg_color == 0xFF000000u);
    CHECK(ref.swap.swap_enabled == (IOMFB_SET_BACKGROUND | 7u));
    CHECK(ref.swap.swap_completed == ref.swap.swap_enabled);
    CHECK(asi_dcp_h17g_blank_pack(buf, sizeof(buf), 7, 0) ==
          ASI_DCP_H17G_ERR_RANGE);
    CHECK(asi_dcp_h17g_blank_pack(buf, sizeof(buf), 7,
                                  ASI_DCP_H17G_MAX_NITS + 1) ==
          ASI_DCP_H17G_ERR_RANGE);
}

struct present_case {
    const char *name;
    unsigned int slot;
    unsigned int crtc_slots;
    int visible;
    int first_clear;
    uint64_t timestamp, submit_timestamp;
    uint32_t nits;
    uint32_t swap_id;
};

static void run_present(const struct present_case *c)
{
    struct dcp_swap_submit_req_h17p ref;
    struct ref_plane planes[SWAP_SURFACES] = {{0}};
    struct asi_dcp_h17g_swap swap = {0};
    uint8_t buf[ASI_DCP_H17G_SUBMIT_SIZE + 3];
    int has_surface = c->visible;

    planes[c->slot] = j813_full_screen(DISP0_IOVA_BASE + 0x40000u);
    planes[c->slot].visible = c->visible;
    ref_present(&ref, planes, c->crtc_slots, c->first_clear, c->timestamp,
                c->submit_timestamp, c->nits, J813_MAX_NITS, c->swap_id);

    swap.swap_id = c->swap_id;
    swap.enabled = c->crtc_slots;
    if (c->first_clear) {
        swap.enabled |= ASI_DCP_H17G_BACKGROUND | 7u;
        swap.background = ASI_DCP_H17G_BLACK;
    }
    if (!has_surface) {
        swap.enabled |= ASI_DCP_H17G_BACKGROUND;
        swap.background = ASI_DCP_H17G_BLACK;
        swap.clear = true;
    }
    codec_plane(&swap.planes[c->slot], &planes[c->slot]);
    if (has_surface) {
        swap.timestamp = c->timestamp;
        swap.previous_submit_timestamp = c->submit_timestamp;
    }
    swap.brightness_update = c->nits != 0;
    swap.brightness_nits = c->nits;
    swap.brightness_max_nits = J813_MAX_NITS;

    memset(buf, 0x5a, sizeof(buf));
    CHECK(asi_dcp_h17g_swap_pack(buf + 3, ASI_DCP_H17G_SUBMIT_SIZE, &swap) ==
          0);
    compare(c->name, buf + 3, &ref);
}

/* The J813 gate-5d restore: iBoot's X2R10G10B10 scanout on slot 2 as the
 * first present after the blank, with the brightness back at 140 nits. */
static void test_present_l10r(void)
{
    struct dcp_swap_submit_req_h17p ref;
    struct ref_plane planes[SWAP_SURFACES] = {{0}};
    struct asi_dcp_h17g_swap swap = {0};
    uint8_t buf[ASI_DCP_H17G_SUBMIT_SIZE];

    planes[2] = j813_full_screen(UINT64_C(0x10001f34000));
    planes[2].visible = 1;
    planes[2].format = DCP_FORMAT_L10R;
    ref_present(&ref, planes, 1u << 2, 1, 0, 0, 140, J813_MAX_NITS, 0x2a1);

    swap.swap_id = 0x2a1;
    swap.enabled = (1u << 2) | ASI_DCP_H17G_BACKGROUND | 7u;
    swap.background = ASI_DCP_H17G_BLACK;
    codec_plane(&swap.planes[2], &planes[2]);
    swap.brightness_update = true;
    swap.brightness_nits = 140;
    swap.brightness_max_nits = J813_MAX_NITS;
    CHECK(asi_dcp_h17g_swap_pack(buf, sizeof(buf), &swap) == 0);
    compare("slot2-l10r-first-clear-140", buf, &ref);
    /* The format is the only difference from the BGRA8 record. */
    {
        uint8_t bgra[ASI_DCP_H17G_SUBMIT_SIZE];
        unsigned int diff = 0;

        swap.planes[2].surface.format = ASI_DCP_H17G_FORMAT_BGRA8;
        CHECK(asi_dcp_h17g_swap_pack(bgra, sizeof(bgra), &swap) == 0);
        for (size_t i = 0; i < sizeof(buf); i++)
            diff += buf[i] != bgra[i];
        CHECK(diff >= 1 && diff <= 4);
    }
}

static void test_present(void)
{
    const struct present_case cases[] = {
        {"slot2", 2, 1u << 2, 1, 0, 0, 0, 0, 0x101},
        {"slot2-first-clear-140", 2, 1u << 2, 1, 1, 0, 0, 140, 0x102},
        {"slot2-500", 2, 1u << 2, 1, 0, 0, 0, 500, 0x103},
        {"slot2-1", 2, 1u << 2, 1, 0, 0, 0, 1, 0x104},
        {"slot2-256-timestamps", 2, 1u << 2, 1, 0,
         UINT64_C(0x123456789abc), UINT64_C(0x123456780000), 256, 0x105},
        {"slot2-timestamp-no-prev", 2, 1u << 2, 1, 0,
         UINT64_C(0x42424242), 0, 0, 0x106},
        {"slot0-333", 0, 1u << 0, 1, 0, 0, 0, 333, 0x107},
        {"slot3", 3, 1u << 3, 1, 0, 0, 0, 0, 0x108},
        {"slot2-hidden-clear", 2, 1u << 2, 0, 0, 0, 0, 0, 0x109},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
        run_present(&cases[i]);
}

static void test_binary64(void)
{
    const uint32_t values[] = {0, 1, 2, 3, 7, 140, 255, 256, 500, 501,
                               1000, 10000, 0x7fffffffu, 0x80000000u,
                               0xffffffffu};
    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
        double d = (double)values[i]; /* host test only */
        uint64_t bits;
        memcpy(&bits, &d, sizeof(bits));
        CHECK(asi_dcp_h17g_nits_binary64(values[i]) == bits);
        CHECK(ref_nits_binary64(values[i]) == bits);
    }
}

static struct asi_dcp_h17g_swap valid_swap(void)
{
    struct asi_dcp_h17g_swap s = {0};
    struct ref_plane p = j813_full_screen(DISP0_IOVA_BASE);
    s.swap_id = 9;
    s.enabled = 1u << J813_PRIMARY_SLOT;
    codec_plane(&s.planes[J813_PRIMARY_SLOT], &p);
    return s;
}

static void expect_rejected(const struct asi_dcp_h17g_swap *s, int status)
{
    uint8_t buf[ASI_DCP_H17G_SUBMIT_SIZE];
    memset(buf, 0xcc, sizeof(buf));
    CHECK(asi_dcp_h17g_swap_pack(buf, sizeof(buf), s) == status);
    for (size_t i = 0; i < sizeof(buf); ++i)
        CHECK(buf[i] == 0xcc); /* destination unchanged on error */
}

static void test_invalid(void)
{
    struct asi_dcp_h17g_swap s;
    struct asi_dcp_h17g_surface *f;
    uint8_t buf[ASI_DCP_H17G_SUBMIT_SIZE];

    s = valid_swap();
    CHECK(asi_dcp_h17g_swap_pack(buf, sizeof(buf), &s) == 0);
    memset(buf, 0xcc, sizeof(buf));
    CHECK(asi_dcp_h17g_swap_pack(buf, sizeof(buf) - 1, &s) ==
          ASI_DCP_H17G_ERR_SIZE);
    CHECK(buf[0] == 0xcc);
    CHECK(asi_dcp_h17g_swap_pack(NULL, sizeof(buf), &s) ==
          ASI_DCP_H17G_ERR_ARGUMENT);
    CHECK(asi_dcp_h17g_swap_pack(buf, sizeof(buf), NULL) ==
          ASI_DCP_H17G_ERR_ARGUMENT);
    CHECK(asi_dcp_h17g_blank_pack(buf, sizeof(buf) - 1, 1, 500) ==
          ASI_DCP_H17G_ERR_SIZE);

    f = &s.planes[J813_PRIMARY_SLOT].surface;
#define REJECT(mutation)                                                    \
    do {                                                                    \
        s = valid_swap();                                                   \
        mutation;                                                           \
        expect_rejected(&s, ASI_DCP_H17G_ERR_RANGE);                        \
    } while (0)
    REJECT(s.enabled = 1u << 4);                       /* not a slot */
    REJECT(s.enabled = 1u << 0);                       /* plane not enabled */
    REJECT(f->width = 0);
    REJECT(f->height = 0);
    REJECT(f->width = 16385);
    REJECT((f->stride = 10240 + 32,                    /* not 64-aligned */
            f->mapped_size = (uint64_t)(10240 + 32) * 1664));
    REJECT(f->stride = 2560 * 4 - 64);                 /* below width*4 */
    REJECT(f->mapped_size = (uint64_t)10240 * 1664 - 1);
    REJECT(f->iova = 0);
    REJECT(f->iova = DISP0_IOVA_BASE + 4);             /* unaligned */
    REJECT(f->iova = UINT64_C(1) << 42);
    REJECT(f->iova = (UINT64_C(1) << 42) - 0x1000);    /* wraps the window */
    REJECT(f->colorspace = (enum asi_dcp_h17g_colorspace)11);
    /* These releases have no description for the video formats. */
    REJECT(f->format = ASI_DCP_H17G_FORMAT_NV12);
    REJECT(f->format = ASI_DCP_H17G_FORMAT_NV12_FULL);
    REJECT(f->format = ASI_DCP_H17G_FORMAT_P010);
    REJECT(f->format = ASI_DCP_H17G_FORMAT_P010_FULL);
    REJECT(f->format = ASI_DCP_H17G_FORMAT_COUNT);
    REJECT(s.planes[J813_PRIMARY_SLOT].src.width = 2561);
    REJECT(s.planes[J813_PRIMARY_SLOT].src.x = 1);     /* src past right */
    REJECT(s.planes[J813_PRIMARY_SLOT].dst.width = 0);
    REJECT(s.planes[J813_PRIMARY_SLOT].dst.width = 1279); /* > 2x down */
    REJECT(s.planes[J813_PRIMARY_SLOT].src.width = 639);  /* > 4x up */
    REJECT(s.planes[J813_PRIMARY_SLOT].dst.x = UINT32_MAX);
    REJECT((s.brightness_update = true, s.brightness_nits = 0,
            s.brightness_max_nits = 500));
    REJECT((s.brightness_update = true, s.brightness_nits = 501,
            s.brightness_max_nits = 500));
    REJECT((s.brightness_update = true, s.brightness_nits = 1,
            s.brightness_max_nits = 0));
    REJECT((s.brightness_update = true, s.brightness_nits = 1,
            s.brightness_max_nits = ASI_DCP_H17G_MAX_NITS + 1));
    REJECT(s.previous_submit_timestamp = 5);
#undef REJECT
    /* Exactly 2x down and 4x up are accepted. */
    s = valid_swap();
    s.planes[J813_PRIMARY_SLOT].dst.width = 1280;
    CHECK(asi_dcp_h17g_swap_pack(buf, sizeof(buf), &s) == 0);
    s = valid_swap();
    s.planes[J813_PRIMARY_SLOT].src.width = 640;
    s.planes[J813_PRIMARY_SLOT].dst.width = 2560;
    CHECK(asi_dcp_h17g_swap_pack(buf, sizeof(buf), &s) == 0);
}

static void test_replies(void)
{
    struct dcp_swap_start_req_h17p start;
    struct dcp_swap_start_resp_h17p start_resp = {0};
    struct dcp_swap_submit_resp_h17p submit = {0};
    struct asi_dcp_h17g_submit_reply reply;
    struct asi_dcp_h17g_completion completion;
    uint8_t out[ASI_DCP_H17G_START_SIZE + 1];
    uint8_t complete[ASI_DCP_H17G_COMPLETE_SIZE];
    uint32_t id = 0, status = 0;
    uint32_t in_size = 0, out_size = 0;

    memset(&start, 0, sizeof(start)); /* Linux: start_req = { 0 } */
    memset(out, 0xee, sizeof(out));
    CHECK(asi_dcp_h17g_start_pack(out + 1, ASI_DCP_H17G_START_SIZE) == 0);
    CHECK(memcmp(out + 1, &start, sizeof(start)) == 0);
    CHECK(asi_dcp_h17g_start_pack(out, ASI_DCP_H17G_START_SIZE - 1) ==
          ASI_DCP_H17G_ERR_SIZE);

    start_resp.swap_id = 0xabcd;
    start_resp.ret = 3;
    CHECK(asi_dcp_h17g_start_reply(&start_resp, sizeof(start_resp), &id,
                                   &status) == 0);
    CHECK(id == 0xabcd && status == 3);
    CHECK(asi_dcp_h17g_start_reply(&start_resp, sizeof(start_resp) + 1, &id,
                                   &status) == ASI_DCP_H17G_ERR_SIZE);

    submit.unkoutbool = 1;
    submit.unkU32out = 0x11223344;
    submit.ret = 0x80000001u;
    CHECK(asi_dcp_h17g_submit_reply_parse(&submit, sizeof(submit), &reply) ==
          0);
    CHECK(reply.out_value && reply.out_u32 == 0x11223344 &&
          reply.firmware_status == 0x80000001u);
    submit.unkoutbool = 2;
    CHECK(asi_dcp_h17g_submit_reply_parse(&submit, sizeof(submit), &reply) ==
          ASI_DCP_H17G_ERR_WIRE);
    CHECK(asi_dcp_h17g_submit_reply_parse(&submit, sizeof(submit) - 1,
                                          &reply) == ASI_DCP_H17G_ERR_SIZE);

    memset(complete, 0x77, sizeof(complete));
    complete[0] = 0x05;
    complete[1] = 0x01;
    complete[2] = 0;
    complete[3] = 0;
    CHECK(asi_dcp_h17g_completion_parse(590, complete, sizeof(complete),
                                        &completion) == 0);
    CHECK(completion.swap_id == 0x105);
    CHECK(asi_dcp_h17g_completion_parse(594, complete, sizeof(complete),
                                        &completion) == ASI_DCP_H17G_ERR_WIRE);
    CHECK(asi_dcp_h17g_completion_parse(590, complete, sizeof(complete) - 1,
                                        &completion) == ASI_DCP_H17G_ERR_SIZE);

    CHECK(strcmp(asi_dcp_h17g_method_tag(ASI_DCP_H17G_SWAP_START), "A406") ==
          0);
    CHECK(strcmp(asi_dcp_h17g_method_tag(ASI_DCP_H17G_SWAP_SUBMIT), "A408") ==
          0);
    CHECK(asi_dcp_h17g_method_tag(ASI_DCP_H17G_METHOD_COUNT) == NULL);
    CHECK(asi_dcp_h17g_method_sizes(ASI_DCP_H17G_SWAP_START, &in_size,
                                    &out_size) == 0);
    CHECK(in_size == sizeof(struct dcp_swap_start_req_h17p) &&
          out_size == sizeof(struct dcp_swap_start_resp_h17p));
    CHECK(asi_dcp_h17g_method_sizes(ASI_DCP_H17G_SWAP_SUBMIT, &in_size,
                                    &out_size) == 0);
    CHECK(in_size == sizeof(struct dcp_swap_submit_req_h17p) &&
          out_size == sizeof(struct dcp_swap_submit_resp_h17p));
    CHECK(asi_dcp_h17g_method_sizes(ASI_DCP_H17G_METHOD_COUNT, &in_size,
                                    &out_size) == ASI_DCP_H17G_ERR_ARGUMENT);
}

int main(void)
{
    uint16_t endian = 1;
    CHECK(*(uint8_t *)&endian == 1); /* the Linux packed reference is LE */
    test_binary64();
    test_blank();
    test_present();
    test_present_l10r();
    test_invalid();
    test_replies();
    puts("IOMFB H17G: Linux-step byte comparison, bounds and reply tests "
         "passed");
    return 0;
}
