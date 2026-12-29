/* SPDX-License-Identifier: MIT */
/* See AppleDisplayPresentCore.h for scope. */

#include <string.h>

#include "AppleDisplayPresentCore.h"

int asi_disp_surface_validate(const struct asi_disp_surface *s)
{
    if (s == NULL || s->base == NULL)
        return ASI_DISP_ERR_ARGUMENT;
    return asi_disp_fb_validate(s->width, s->height, s->stride, 0);
}

/* Clip `r` to [0, width) x [0, height); returns false when empty. */
static bool clip_rect(const struct asi_disp_prect *r, uint32_t width,
                      uint32_t height, struct asi_disp_prect *out)
{
    int64_t left = r->left < 0 ? 0 : r->left;
    int64_t top = r->top < 0 ? 0 : r->top;
    int64_t right = r->right;
    int64_t bottom = r->bottom;

    if (right > (int64_t)width)
        right = (int64_t)width;
    if (bottom > (int64_t)height)
        bottom = (int64_t)height;
    if (right <= left || bottom <= top)
        return false;
    out->left = (int32_t)left;
    out->top = (int32_t)top;
    out->right = (int32_t)right;
    out->bottom = (int32_t)bottom;
    return true;
}

static uint8_t *pixel_ptr(const struct asi_disp_surface *s, int32_t x, int32_t y)
{
    return s->base + (size_t)(uint32_t)y * s->stride + (size_t)(uint32_t)x * 4u;
}

static bool rotation_valid(enum asi_disp_rotation rotation)
{
    return rotation == ASI_DISP_ROTATE_IDENTITY ||
           rotation == ASI_DISP_ROTATE_90 ||
           rotation == ASI_DISP_ROTATE_180 ||
           rotation == ASI_DISP_ROTATE_270;
}

static void logical_extent(const struct asi_disp_surface *physical,
                           enum asi_disp_rotation rotation,
                           uint32_t *width, uint32_t *height)
{
    if (rotation == ASI_DISP_ROTATE_90 ||
        rotation == ASI_DISP_ROTATE_270) {
        *width = physical->height;
        *height = physical->width;
    } else {
        *width = physical->width;
        *height = physical->height;
    }
}

static void physical_to_logical(const struct asi_disp_surface *physical,
                                enum asi_disp_rotation rotation,
                                int32_t x, int32_t y,
                                int32_t *logical_x, int32_t *logical_y)
{
    switch (rotation) {
    case ASI_DISP_ROTATE_90:
        *logical_x = (int32_t)physical->height - 1 - y;
        *logical_y = x;
        break;
    case ASI_DISP_ROTATE_180:
        *logical_x = (int32_t)physical->width - 1 - x;
        *logical_y = (int32_t)physical->height - 1 - y;
        break;
    case ASI_DISP_ROTATE_270:
        *logical_x = y;
        *logical_y = (int32_t)physical->width - 1 - x;
        break;
    default:
        *logical_x = x;
        *logical_y = y;
        break;
    }
}

static void logical_rect_to_physical(
    const struct asi_disp_surface *physical,
    enum asi_disp_rotation rotation,
    const struct asi_disp_prect *logical,
    struct asi_disp_prect *out)
{
    switch (rotation) {
    case ASI_DISP_ROTATE_90:
        out->left = logical->top;
        out->top = (int32_t)physical->height - logical->right;
        out->right = logical->bottom;
        out->bottom = (int32_t)physical->height - logical->left;
        break;
    case ASI_DISP_ROTATE_180:
        out->left = (int32_t)physical->width - logical->right;
        out->top = (int32_t)physical->height - logical->bottom;
        out->right = (int32_t)physical->width - logical->left;
        out->bottom = (int32_t)physical->height - logical->top;
        break;
    case ASI_DISP_ROTATE_270:
        out->left = (int32_t)physical->width - logical->bottom;
        out->top = logical->left;
        out->right = (int32_t)physical->width - logical->top;
        out->bottom = logical->right;
        break;
    default:
        *out = *logical;
        break;
    }
}

static int rotated_geometry_validate(const struct asi_disp_surface *dst,
                                     const struct asi_disp_surface *src,
                                     enum asi_disp_rotation rotation)
{
    uint32_t logical_width;
    uint32_t logical_height;
    int rc;

    rc = asi_disp_surface_validate(dst);
    if (rc != ASI_DISP_OK)
        return rc;
    rc = asi_disp_surface_validate(src);
    if (rc != ASI_DISP_OK)
        return rc;
    if (!rotation_valid(rotation))
        return ASI_DISP_ERR_ARGUMENT;
    if (dst->width > INT32_MAX || dst->height > INT32_MAX)
        return ASI_DISP_ERR_RANGE;
    logical_extent(dst, rotation, &logical_width, &logical_height);
    if (src->width != logical_width || src->height != logical_height)
        return ASI_DISP_ERR_RANGE;
    return ASI_DISP_OK;
}

int asi_disp_present_copy_rects(const struct asi_disp_surface *dst,
                                  const struct asi_disp_surface *src,
                                  const struct asi_disp_prect *rects,
                                  uint32_t count)
{
    uint32_t i;
    int rc;

    rc = asi_disp_surface_validate(dst);
    if (rc != ASI_DISP_OK)
        return rc;
    rc = asi_disp_surface_validate(src);
    if (rc != ASI_DISP_OK)
        return rc;
    if (rects == NULL && count > 0)
        return ASI_DISP_ERR_ARGUMENT;

    for (i = 0; i < count; i++) {
        struct asi_disp_prect c;
        int32_t y;

        if (!clip_rect(&rects[i], dst->width, dst->height, &c))
            continue;
        if (!clip_rect(&c, src->width, src->height, &c))
            continue;
        for (y = c.top; y < c.bottom; y++) {
            memcpy(pixel_ptr(dst, c.left, y), pixel_ptr(src, c.left, y),
                   (size_t)(uint32_t)(c.right - c.left) * 4u);
        }
    }
    return ASI_DISP_OK;
}

int asi_disp_present_copy_rects_rotated(
    const struct asi_disp_surface *dst,
    const struct asi_disp_surface *src,
    const struct asi_disp_prect *rects, uint32_t count,
    enum asi_disp_rotation rotation)
{
    uint32_t i;
    int rc = rotated_geometry_validate(dst, src, rotation);

    if (rc != ASI_DISP_OK)
        return rc;
    if (rects == NULL && count > 0)
        return ASI_DISP_ERR_ARGUMENT;
    if (rotation == ASI_DISP_ROTATE_IDENTITY)
        return asi_disp_present_copy_rects(dst, src, rects, count);

    for (i = 0; i < count; i++) {
        struct asi_disp_prect logical;
        struct asi_disp_prect physical;
        int32_t py;

        if (!clip_rect(&rects[i], src->width, src->height, &logical))
            continue;
        logical_rect_to_physical(dst, rotation, &logical, &physical);
        for (py = physical.top; py < physical.bottom; py++) {
            int32_t px;

            for (px = physical.left; px < physical.right; px++) {
                int32_t sx;
                int32_t sy;

                physical_to_logical(dst, rotation, px, py, &sx, &sy);
                memcpy(pixel_ptr(dst, px, py), pixel_ptr(src, sx, sy), 4u);
            }
        }
    }
    return ASI_DISP_OK;
}

static void move_physical_rect(const struct asi_disp_surface *surf,
                               const struct asi_disp_prect *dst,
                               int32_t src_x, int32_t src_y)
{
    int32_t rows = dst->bottom - dst->top;
    int32_t row;

    if (src_y < dst->top) {
        for (row = rows - 1; row >= 0; row--) {
            memmove(pixel_ptr(surf, dst->left, dst->top + row),
                    pixel_ptr(surf, src_x, src_y + row),
                    (size_t)(uint32_t)(dst->right - dst->left) * 4u);
        }
    } else {
        for (row = 0; row < rows; row++) {
            memmove(pixel_ptr(surf, dst->left, dst->top + row),
                    pixel_ptr(surf, src_x, src_y + row),
                    (size_t)(uint32_t)(dst->right - dst->left) * 4u);
        }
    }
}

static bool clip_move(const struct asi_disp_move *move,
                      uint32_t width, uint32_t height,
                      struct asi_disp_prect *dst,
                      int32_t *src_x, int32_t *src_y)
{
    int64_t sx;
    int64_t sy;
    int64_t clip_left;
    int64_t clip_top;
    int64_t clip_right;
    int64_t clip_bottom;

    if (!clip_rect(&move->dst, width, height, dst))
        return false;
    sx = (int64_t)move->src_x + (dst->left - move->dst.left);
    sy = (int64_t)move->src_y + (dst->top - move->dst.top);
    clip_left = sx < 0 ? -sx : 0;
    clip_top = sy < 0 ? -sy : 0;
    clip_right = sx + (dst->right - dst->left) - (int64_t)width;
    clip_bottom = sy + (dst->bottom - dst->top) - (int64_t)height;
    if (clip_right < 0)
        clip_right = 0;
    if (clip_bottom < 0)
        clip_bottom = 0;
    dst->left += (int32_t)clip_left;
    dst->top += (int32_t)clip_top;
    dst->right -= (int32_t)clip_right;
    dst->bottom -= (int32_t)clip_bottom;
    sx += clip_left;
    sy += clip_top;
    if (dst->right <= dst->left || dst->bottom <= dst->top)
        return false;
    *src_x = (int32_t)sx;
    *src_y = (int32_t)sy;
    return true;
}

int asi_disp_present_move_rects(const struct asi_disp_surface *surf,
                                  const struct asi_disp_move *moves,
                                  uint32_t count)
{
    uint32_t i;
    int rc;

    rc = asi_disp_surface_validate(surf);
    if (rc != ASI_DISP_OK)
        return rc;
    if (moves == NULL && count > 0)
        return ASI_DISP_ERR_ARGUMENT;

    for (i = 0; i < count; i++) {
        const struct asi_disp_move *m = &moves[i];
        struct asi_disp_prect d;
        int32_t sx;
        int32_t sy;

        if (!clip_move(m, surf->width, surf->height, &d, &sx, &sy))
            continue;
        move_physical_rect(surf, &d, sx, sy);
    }
    return ASI_DISP_OK;
}

int asi_disp_present_move_rects_rotated(
    const struct asi_disp_surface *surf,
    const struct asi_disp_move *moves, uint32_t count,
    enum asi_disp_rotation rotation)
{
    uint32_t logical_width;
    uint32_t logical_height;
    uint32_t i;
    int rc = asi_disp_surface_validate(surf);

    if (rc != ASI_DISP_OK)
        return rc;
    if (!rotation_valid(rotation) || (moves == NULL && count > 0))
        return ASI_DISP_ERR_ARGUMENT;
    if (surf->width > INT32_MAX || surf->height > INT32_MAX)
        return ASI_DISP_ERR_RANGE;
    if (rotation == ASI_DISP_ROTATE_IDENTITY)
        return asi_disp_present_move_rects(surf, moves, count);
    logical_extent(surf, rotation, &logical_width, &logical_height);

    for (i = 0; i < count; i++) {
        struct asi_disp_prect logical_dst;
        struct asi_disp_prect logical_src;
        struct asi_disp_prect physical_dst;
        struct asi_disp_prect physical_src;
        int32_t sx;
        int32_t sy;

        if (!clip_move(&moves[i], logical_width, logical_height,
                       &logical_dst, &sx, &sy))
            continue;
        logical_src.left = sx;
        logical_src.top = sy;
        logical_src.right = sx + (logical_dst.right - logical_dst.left);
        logical_src.bottom = sy + (logical_dst.bottom - logical_dst.top);
        logical_rect_to_physical(surf, rotation, &logical_dst, &physical_dst);
        logical_rect_to_physical(surf, rotation, &logical_src, &physical_src);
        move_physical_rect(surf, &physical_dst,
                           physical_src.left, physical_src.top);
    }
    return ASI_DISP_OK;
}

int asi_disp_present_copy_block_rotated(
    const struct asi_disp_surface *dst,
    const struct asi_disp_surface *src_block,
    uint32_t logical_x, uint32_t logical_y,
    enum asi_disp_rotation rotation)
{
    uint32_t logical_width;
    uint32_t logical_height;
    struct asi_disp_prect logical;
    struct asi_disp_prect physical;
    int32_t py;
    int rc;

    rc = asi_disp_surface_validate(dst);
    if (rc != ASI_DISP_OK)
        return rc;
    rc = asi_disp_surface_validate(src_block);
    if (rc != ASI_DISP_OK)
        return rc;
    if (!rotation_valid(rotation))
        return ASI_DISP_ERR_ARGUMENT;
    if (dst->width > INT32_MAX || dst->height > INT32_MAX ||
        src_block->width > INT32_MAX || src_block->height > INT32_MAX)
        return ASI_DISP_ERR_RANGE;
    logical_extent(dst, rotation, &logical_width, &logical_height);
    if (logical_x >= logical_width || logical_y >= logical_height)
        return ASI_DISP_OK;
    logical.left = (int32_t)logical_x;
    logical.top = (int32_t)logical_y;
    logical.right = (int32_t)(logical_x +
        (src_block->width < logical_width - logical_x ?
             src_block->width : logical_width - logical_x));
    logical.bottom = (int32_t)(logical_y +
        (src_block->height < logical_height - logical_y ?
             src_block->height : logical_height - logical_y));
    logical_rect_to_physical(dst, rotation, &logical, &physical);

    for (py = physical.top; py < physical.bottom; py++) {
        int32_t px;

        for (px = physical.left; px < physical.right; px++) {
            int32_t lx;
            int32_t ly;
            int32_t sx;
            int32_t sy;

            physical_to_logical(dst, rotation, px, py, &lx, &ly);
            sx = lx - (int32_t)logical_x;
            sy = ly - (int32_t)logical_y;
            memcpy(pixel_ptr(dst, px, py), pixel_ptr(src_block, sx, sy), 4u);
        }
    }
    return ASI_DISP_OK;
}

int asi_disp_present_fill(const struct asi_disp_surface *surf,
                            const struct asi_disp_prect *rect, uint32_t pixel)
{
    struct asi_disp_prect c;
    int32_t y;
    int32_t x;
    int rc;

    rc = asi_disp_surface_validate(surf);
    if (rc != ASI_DISP_OK)
        return rc;
    if (rect == NULL)
        return ASI_DISP_ERR_ARGUMENT;
    if (!clip_rect(rect, surf->width, surf->height, &c))
        return ASI_DISP_OK;

    for (y = c.top; y < c.bottom; y++) {
        uint8_t *row = pixel_ptr(surf, c.left, y);

        for (x = 0; x < c.right - c.left; x++) {
            row[(size_t)(uint32_t)x * 4u + 0] = (uint8_t)(pixel & 0xFFu);
            row[(size_t)(uint32_t)x * 4u + 1] = (uint8_t)((pixel >> 8) & 0xFFu);
            row[(size_t)(uint32_t)x * 4u + 2] = (uint8_t)((pixel >> 16) & 0xFFu);
            row[(size_t)(uint32_t)x * 4u + 3] = (uint8_t)((pixel >> 24) & 0xFFu);
        }
    }
    return ASI_DISP_OK;
}
