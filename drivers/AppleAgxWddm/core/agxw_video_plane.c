/* SPDX-License-Identifier: MIT */
/* The decisions for a video on its own display layer; see the header. */
#include "agxw_video_plane.h"

#include <stddef.h>

int agxw_video_format(uint32_t format)
{
    return format == AGXW_VIDEO_FORMAT_NV12 || format == AGXW_VIDEO_FORMAT_P010;
}

int agxw_video_storage(uint32_t format, uint32_t width, uint32_t height,
                       struct agxw_video_storage *out)
{
    uint32_t line;

    if (out == NULL || !agxw_video_format(format) || width == 0u || height == 0u ||
        width > AGXW_VIDEO_MAX_SIZE || height > AGXW_VIDEO_MAX_SIZE)
        return -1;
    /* The alignment also rounds an odd width up to whole chroma samples. */
    line = width * (format == AGXW_VIDEO_FORMAT_P010 ? 2u : 1u);
    out->stride = (line + AGXW_VIDEO_STRIDE_ALIGN - 1u) & ~(AGXW_VIDEO_STRIDE_ALIGN - 1u);
    out->chroma_offset = out->stride * height; /* < 2^28 */
    out->bytes = (uint64_t)out->chroma_offset +
                 (uint64_t)out->stride * ((height + 1u) / 2u);
    return 0;
}

int agxw_video_color(uint32_t format, uint32_t color_space,
                     struct agxw_video_color *out)
{
    const int ten_bit = format == AGXW_VIDEO_FORMAT_P010;
    int full = 0;

    if (out == NULL || !agxw_video_format(format))
        return -1;
    switch (color_space) {
    case 7:  /* YCBCR_FULL_G22_LEFT_P601 */
        full = 1;
        /* fallthrough */
    case 6:  /* YCBCR_STUDIO_G22_LEFT_P601 */
        out->colorspace = AGXW_VIDEO_COLORSPACE_BT601;
        break;
    case 9:  /* YCBCR_FULL_G22_LEFT_P709 */
        full = 1;
        /* fallthrough */
    case 8:  /* YCBCR_STUDIO_G22_LEFT_P709 */
    case 22: /* YCBCR_STUDIO_G24_LEFT_P709 */
        out->colorspace = AGXW_VIDEO_COLORSPACE_BT709;
        break;
    default:
        return -1;
    }
    out->transfer = AGXW_VIDEO_TRANSFER_BT1886;
    out->scan_format = ten_bit ? (full ? AGXW_VIDEO_SCAN_P010_FULL : AGXW_VIDEO_SCAN_P010)
                               : (full ? AGXW_VIDEO_SCAN_NV12_FULL : AGXW_VIDEO_SCAN_NV12);
    return 0;
}

int agxw_video_plan(const struct agxw_video_plane *planes, uint32_t count,
                    struct agxw_video_plan *out)
{
    uint32_t i;

    if (planes == NULL || out == NULL || count == 0u || count > AGXW_VIDEO_LAYERS)
        return -1;
    out->desktop = out->video = AGXW_VIDEO_KEEP;
    out->desktop_index = out->video_index = -1;
    for (i = 0; i < count; i++) {
        const uint32_t op = planes[i].enabled ? AGXW_VIDEO_SHOW : AGXW_VIDEO_HIDE;

        if (planes[i].layer == AGXW_VIDEO_LAYER_DESKTOP && out->desktop_index < 0) {
            out->desktop = op;
            out->desktop_index = (int32_t)i;
        } else if (planes[i].layer == AGXW_VIDEO_LAYER_VIDEO && out->video_index < 0) {
            out->video = op;
            out->video_index = (int32_t)i;
        } else {
            return -1;
        }
    }
    if (out->desktop == AGXW_VIDEO_HIDE)
        out->video = AGXW_VIDEO_HIDE;
    return 0;
}

enum agxw_video_present
agxw_video_present_check(uint32_t flags,
                         const struct agxw_video_present_plane *planes,
                         uint32_t count)
{
    struct agxw_video_plane list[AGXW_VIDEO_LAYERS];
    struct agxw_video_plan plan;
    uint32_t i;

    if ((flags & AGXW_VIDEO_PRESENT_FLAG_PLANES) == 0u ||
        (flags & ~(AGXW_VIDEO_PRESENT_FLAG_PLANES | AGXW_VIDEO_PRESENT_FLAG_FLIP |
                   AGXW_VIDEO_PRESENT_FLAG_NO_WAIT)) != 0u)
        return AGXW_VIDEO_PRESENT_FLAGS;
    if (count == 0u)
        return AGXW_VIDEO_PRESENT_OK;
    if (planes == NULL || count > AGXW_VIDEO_LAYERS)
        return AGXW_VIDEO_PRESENT_LIST;
    for (i = 0; i < count; i++) {
        list[i].layer = planes[i].layer;
        list[i].enabled = planes[i].enabled;
    }
    if (agxw_video_plan(list, count, &plan) != 0)
        return AGXW_VIDEO_PRESENT_LIST;
    for (i = 0; i < count; i++)
        if (planes[i].enabled && !planes[i].has_allocation)
            return AGXW_VIDEO_PRESENT_ALLOCATION;
    return AGXW_VIDEO_PRESENT_OK;
}

static int foldable(const struct agxw_video_flip *f)
{
    return f->overlay_call && !f->immediate && !f->waits;
}

enum agxw_video_fold agxw_video_fold(const struct agxw_video_flip *older,
                                     const struct agxw_video_flip *newer)
{
    if (older == NULL || newer == NULL || !foldable(older) || !foldable(newer))
        return AGXW_VIDEO_FOLD_NONE;
    if (older->desktop == AGXW_VIDEO_KEEP && older->video != AGXW_VIDEO_KEEP &&
        newer->desktop == AGXW_VIDEO_SHOW && newer->video == AGXW_VIDEO_KEEP)
        return AGXW_VIDEO_FOLD_VIDEO;
    if (older->desktop == AGXW_VIDEO_SHOW && older->video == AGXW_VIDEO_KEEP &&
        newer->desktop == AGXW_VIDEO_KEEP && newer->video != AGXW_VIDEO_KEEP)
        return AGXW_VIDEO_FOLD_DESKTOP;
    return AGXW_VIDEO_FOLD_NONE;
}

int agxw_video_merge_clears_immediate(uint32_t video_op,
                                      uint64_t video_present_id,
                                      int has_video_allocation)
{
    return video_op != AGXW_VIDEO_KEEP || video_present_id != 0u ||
           has_video_allocation != 0;
}

int agxw_video_slot_blocks_immediate_drop(uint32_t desktop_kept,
                                          uint32_t video_op,
                                          uint64_t video_present_id,
                                          int has_video_allocation)
{
    return desktop_kept != 0u ||
           agxw_video_merge_clears_immediate(video_op, video_present_id,
                                             has_video_allocation);
}

uint32_t agxw_video_done(uint64_t desktop_id, uint64_t video_id,
                         struct agxw_video_done out[AGXW_VIDEO_LAYERS])
{
    uint32_t n = 0u;

    if (desktop_id != 0u) {
        out[n].layer = AGXW_VIDEO_LAYER_DESKTOP;
        out[n++].present_id = desktop_id;
    }
    if (video_id != 0u) {
        out[n].layer = AGXW_VIDEO_LAYER_VIDEO;
        out[n++].present_id = video_id;
    }
    return n;
}

int agxw_video_share_fits(uint32_t share, uint32_t used, uint32_t pages)
{
    return pages != 0u && used <= share && pages <= share - used;
}

enum agxw_video_refusal agxw_video_pair_check(const struct agxw_video_pair *p)
{
    struct agxw_video_storage storage;
    struct agxw_video_color color;

    if (p == NULL)
        return AGXW_VIDEO_REFUSED_LIST;
    if (p->desktop_format != AGXW_VIDEO_DESKTOP_FORMAT)
        return AGXW_VIDEO_REFUSED_DESKTOP_FORMAT;
    if (!p->desktop_alpha_blend)
        return AGXW_VIDEO_REFUSED_DESKTOP_BLEND;
    if (!p->desktop_covers_mode)
        return AGXW_VIDEO_REFUSED_DESKTOP_SIZE;
    if (!p->desktop_display_memory)
        return AGXW_VIDEO_REFUSED_DESKTOP_MEMORY;
    if (!agxw_video_format(p->video_format))
        return AGXW_VIDEO_REFUSED_FORMAT;
    if (p->video_alpha_blend)
        return AGXW_VIDEO_REFUSED_BLEND;
    if (p->video_turned)
        return AGXW_VIDEO_REFUSED_TURNED;
    if (agxw_video_color(p->video_format, p->video_color_space, &color) != 0)
        return AGXW_VIDEO_REFUSED_COLOR;
    if (!p->video_display_memory)
        return AGXW_VIDEO_REFUSED_MEMORY;
    if (agxw_video_storage(p->video_format, p->video_width, p->video_height,
                           &storage) != 0 ||
        storage.bytes > p->video_bytes ||
        (storage.bytes + AGXW_VIDEO_PAGE_SIZE - 1u) / AGXW_VIDEO_PAGE_SIZE >
            p->video_page_limit)
        return AGXW_VIDEO_REFUSED_BYTES;
    if (!p->video_rects_ok)
        return AGXW_VIDEO_REFUSED_RECTS;
    return AGXW_VIDEO_OK;
}
