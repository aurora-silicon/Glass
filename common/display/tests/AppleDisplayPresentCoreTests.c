/* SPDX-License-Identifier: MIT */
#include "../AppleDisplayPresentCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-display-present: FAIL: %s\n", what);
        exit(1);
    }
}

/* Small surfaces with deliberately different strides and a guard band to
 * catch any out-of-bounds write. */
#define W 8u
#define H 6u
#define DST_STRIDE 40u /* 8 px * 4 B + 8 B padding */
#define SRC_STRIDE 32u /* packed */
#define GUARD 64u

static uint8_t dst_buf[DST_STRIDE * H + GUARD];
static uint8_t src_buf[SRC_STRIDE * H + GUARD];
#define ROT_SRC_STRIDE 32u /* 6 px * 4 B + padding */
static uint8_t rot_src_buf[ROT_SRC_STRIDE * W + GUARD];

static struct asi_disp_surface dst_surface(void)
{
    struct asi_disp_surface s = {dst_buf, W, H, DST_STRIDE};
    return s;
}

static struct asi_disp_surface src_surface(void)
{
    struct asi_disp_surface s = {src_buf, W, H, SRC_STRIDE};
    return s;
}

static void reset(void)
{
    memset(dst_buf, 0xDD, sizeof(dst_buf));
    memset(src_buf, 0, sizeof(src_buf));
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W; x++) {
            uint8_t *p = src_buf + y * SRC_STRIDE + x * 4u;
            p[0] = (uint8_t)x;
            p[1] = (uint8_t)y;
            p[2] = 0xAB;
            p[3] = 0xFF;
        }
    }
    memset(rot_src_buf, 0, sizeof(rot_src_buf));
    for (uint32_t y = 0; y < W; y++) {
        for (uint32_t x = 0; x < H; x++) {
            uint8_t *p = rot_src_buf + y * ROT_SRC_STRIDE + x * 4u;
            p[0] = (uint8_t)x;
            p[1] = (uint8_t)y;
            p[2] = 0xAB;
            p[3] = 0xFF;
        }
    }
}

static const uint8_t *dst_px(uint32_t x, uint32_t y)
{
    return dst_buf + y * DST_STRIDE + x * 4u;
}

static int dst_is_src_pixel(uint32_t x, uint32_t y, uint32_t sx, uint32_t sy)
{
    const uint8_t *p = dst_px(x, y);
    return p[0] == (uint8_t)sx && p[1] == (uint8_t)sy && p[2] == 0xAB && p[3] == 0xFF;
}

static int dst_untouched(uint32_t x, uint32_t y)
{
    const uint8_t *p = dst_px(x, y);
    return p[0] == 0xDD && p[1] == 0xDD && p[2] == 0xDD && p[3] == 0xDD;
}

static int guards_intact(void)
{
    for (uint32_t i = 0; i < GUARD; i++) {
        if (dst_buf[DST_STRIDE * H + i] != 0xDD)
            return 0;
    }
    /* Destination row padding must never be written either. */
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t i = W * 4u; i < DST_STRIDE; i++) {
            if (dst_buf[y * DST_STRIDE + i] != 0xDD)
                return 0;
        }
    }
    return 1;
}

static void expected_physical(enum asi_disp_rotation rotation,
                              uint32_t logical_x, uint32_t logical_y,
                              uint32_t *physical_x, uint32_t *physical_y)
{
    switch (rotation) {
    case ASI_DISP_ROTATE_90:
        *physical_x = logical_y;
        *physical_y = H - 1u - logical_x;
        break;
    case ASI_DISP_ROTATE_180:
        *physical_x = W - 1u - logical_x;
        *physical_y = H - 1u - logical_y;
        break;
    case ASI_DISP_ROTATE_270:
        *physical_x = W - 1u - logical_y;
        *physical_y = logical_x;
        break;
    default:
        *physical_x = logical_x;
        *physical_y = logical_y;
        break;
    }
}

static void test_surface_validate(void)
{
    struct asi_disp_surface s = dst_surface();

    check(asi_disp_surface_validate(&s) == ASI_DISP_OK, "valid surface");
    check(asi_disp_surface_validate(NULL) == ASI_DISP_ERR_ARGUMENT, "NULL surface");
    s.base = NULL;
    check(asi_disp_surface_validate(&s) == ASI_DISP_ERR_ARGUMENT, "NULL base");
    s = dst_surface();
    s.stride = W * 4u - 4u;
    check(asi_disp_surface_validate(&s) == ASI_DISP_ERR_RANGE, "short stride");
    s = dst_surface();
    s.stride = W * 4u + 2u;
    check(asi_disp_surface_validate(&s) == ASI_DISP_ERR_RANGE, "odd stride");
}

static void test_copy_basic(void)
{
    struct asi_disp_surface d = dst_surface();
    struct asi_disp_surface s = src_surface();
    struct asi_disp_prect r = {2, 1, 5, 4};

    reset();
    check(asi_disp_present_copy_rects(&d, &s, &r, 1) == ASI_DISP_OK, "copy ok");
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W; x++) {
            int inside = x >= 2 && x < 5 && y >= 1 && y < 4;
            if (inside)
                check(dst_is_src_pixel(x, y, x, y), "copied pixel");
            else
                check(dst_untouched(x, y), "pixel outside rect untouched");
        }
    }
    check(guards_intact(), "guards intact after copy");
}

static void test_copy_clips(void)
{
    struct asi_disp_surface d = dst_surface();
    struct asi_disp_surface s = src_surface();
    struct asi_disp_prect rects[3] = {
        {-4, -4, 2, 2},     /* clipped to 0..2 x 0..2 */
        {6, 4, 100, 100},   /* clipped to 6..8 x 4..6 */
        {5, 5, 5, 6},       /* empty */
    };

    reset();
    check(asi_disp_present_copy_rects(&d, &s, rects, 3) == ASI_DISP_OK,
          "clipped copy ok");
    check(dst_is_src_pixel(0, 0, 0, 0), "clipped top-left copied");
    check(dst_is_src_pixel(1, 1, 1, 1), "clipped top-left copied 2");
    check(dst_untouched(2, 2), "beyond clip untouched");
    check(dst_is_src_pixel(7, 5, 7, 5), "clipped bottom-right copied");
    check(dst_untouched(5, 5), "empty rect wrote nothing");
    check(guards_intact(), "guards intact after clips");
}

static void test_copy_rejects(void)
{
    struct asi_disp_surface d = dst_surface();
    struct asi_disp_surface s = src_surface();
    struct asi_disp_prect r = {0, 0, 1, 1};
    struct asi_disp_surface bad = d;

    reset();
    check(asi_disp_present_copy_rects(NULL, &s, &r, 1) == ASI_DISP_ERR_ARGUMENT,
          "NULL dst");
    check(asi_disp_present_copy_rects(&d, NULL, &r, 1) == ASI_DISP_ERR_ARGUMENT,
          "NULL src");
    check(asi_disp_present_copy_rects(&d, &s, NULL, 1) == ASI_DISP_ERR_ARGUMENT,
          "NULL rects with count");
    check(asi_disp_present_copy_rects(&d, &s, NULL, 0) == ASI_DISP_OK,
          "zero rects ok");
    bad.stride = 2;
    check(asi_disp_present_copy_rects(&bad, &s, &r, 1) == ASI_DISP_ERR_RANGE,
          "invalid dst rejected");
    check(guards_intact(), "nothing written on reject");
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++)
            check(dst_untouched(x, y), "dst untouched on reject");
}

static void test_copy_rotations(void)
{
    struct asi_disp_surface d = dst_surface();
    enum asi_disp_rotation rotations[] = {
        ASI_DISP_ROTATE_IDENTITY,
        ASI_DISP_ROTATE_90,
        ASI_DISP_ROTATE_180,
        ASI_DISP_ROTATE_270,
    };

    for (uint32_t i = 0; i < sizeof(rotations) / sizeof(rotations[0]); i++) {
        enum asi_disp_rotation rotation = rotations[i];
        uint32_t logical_width =
            rotation == ASI_DISP_ROTATE_90 || rotation == ASI_DISP_ROTATE_270
                ? H : W;
        uint32_t logical_height =
            rotation == ASI_DISP_ROTATE_90 || rotation == ASI_DISP_ROTATE_270
                ? W : H;
        struct asi_disp_surface s =
            rotation == ASI_DISP_ROTATE_90 || rotation == ASI_DISP_ROTATE_270
                ? (struct asi_disp_surface){rot_src_buf, H, W, ROT_SRC_STRIDE}
                : src_surface();
        struct asi_disp_prect full = {
            -3, -2, (int32_t)logical_width + 3, (int32_t)logical_height + 2};

        reset();
        check(asi_disp_present_copy_rects_rotated(&d, &s, &full, 1, rotation) ==
                  ASI_DISP_OK,
              "rotated full copy");
        for (uint32_t y = 0; y < logical_height; y++) {
            for (uint32_t x = 0; x < logical_width; x++) {
                uint32_t px;
                uint32_t py;

                expected_physical(rotation, x, y, &px, &py);
                check(dst_is_src_pixel(px, py, x, y), "rotated pixel mapping");
            }
        }
        check(guards_intact(), "guards intact after rotated copy");
    }

    {
        struct asi_disp_surface wrong = src_surface();
        struct asi_disp_prect one = {0, 0, 1, 1};

        reset();
        check(asi_disp_present_copy_rects_rotated(
                  &d, &wrong, &one, 1, ASI_DISP_ROTATE_90) ==
                  ASI_DISP_ERR_RANGE,
              "rotated geometry mismatch rejected");
        check(asi_disp_present_copy_rects_rotated(
                  &d, &wrong, &one, 1, (enum asi_disp_rotation)99) ==
                  ASI_DISP_ERR_ARGUMENT,
              "invalid rotation rejected");
        check(guards_intact(), "guards intact after rotated rejects");
    }
}

static void test_move_overlap(void)
{
    struct asi_disp_surface d = dst_surface();
    struct asi_disp_surface s = src_surface();
    struct asi_disp_prect all = {0, 0, (int32_t)W, (int32_t)H};
    struct asi_disp_move down;
    struct asi_disp_move up;

    /* Seed dst with the src pattern, then scroll down by one row with
     * overlap: rows 1..5 must become old rows 0..4. */
    reset();
    check(asi_disp_present_copy_rects(&d, &s, &all, 1) == ASI_DISP_OK, "seed");
    down.src_x = 0;
    down.src_y = 0;
    down.dst.left = 0;
    down.dst.top = 1;
    down.dst.right = (int32_t)W;
    down.dst.bottom = (int32_t)H;
    check(asi_disp_present_move_rects(&d, &down, 1) == ASI_DISP_OK, "move down");
    for (uint32_t y = 1; y < H; y++)
        for (uint32_t x = 0; x < W; x++)
            check(dst_is_src_pixel(x, y, x, y - 1), "scrolled down row");
    for (uint32_t x = 0; x < W; x++)
        check(dst_is_src_pixel(x, 0, x, 0), "row 0 unchanged by down-scroll");

    /* Scroll back up: rows 0..4 must become rows 1..5 of the scrolled
     * image, i.e. original rows 0..4 again. */
    up.src_x = 0;
    up.src_y = 1;
    up.dst.left = 0;
    up.dst.top = 0;
    up.dst.right = (int32_t)W;
    up.dst.bottom = (int32_t)(H - 1);
    check(asi_disp_present_move_rects(&d, &up, 1) == ASI_DISP_OK, "move up");
    for (uint32_t y = 0; y + 1 < H; y++)
        for (uint32_t x = 0; x < W; x++)
            check(dst_is_src_pixel(x, y, x, y), "scrolled back row");
    check(guards_intact(), "guards intact after moves");
}

static void test_move_source_clip(void)
{
    struct asi_disp_surface d = dst_surface();
    struct asi_disp_surface s = src_surface();
    struct asi_disp_prect all = {0, 0, (int32_t)W, (int32_t)H};
    struct asi_disp_move m;

    reset();
    check(asi_disp_present_copy_rects(&d, &s, &all, 1) == ASI_DISP_OK, "seed");
    /* Source hangs off the top-left: only the in-bounds part may move. */
    m.src_x = -2;
    m.src_y = -1;
    m.dst.left = 4;
    m.dst.top = 3;
    m.dst.right = 8;
    m.dst.bottom = 6;
    check(asi_disp_present_move_rects(&d, &m, 1) == ASI_DISP_OK, "clipped move");
    /* dst (4..8)x(3..6) with src origin (-2,-1): valid source starts at
     * (0,0), so dst (6..8)x(4..6) receives src (0..2)x(0..2). */
    check(dst_is_src_pixel(6, 4, 0, 0), "clipped move pixel");
    check(dst_is_src_pixel(7, 5, 1, 1), "clipped move pixel 2");
    check(dst_is_src_pixel(4, 3, 4, 3), "out-of-source dst untouched");
    check(dst_is_src_pixel(5, 4, 5, 4), "out-of-source dst untouched 2");
    check(guards_intact(), "guards intact after clipped move");
}

static void test_move_rotations(void)
{
    struct asi_disp_surface d = dst_surface();
    enum asi_disp_rotation rotations[] = {
        ASI_DISP_ROTATE_IDENTITY,
        ASI_DISP_ROTATE_90,
        ASI_DISP_ROTATE_180,
        ASI_DISP_ROTATE_270,
    };

    for (uint32_t i = 0; i < sizeof(rotations) / sizeof(rotations[0]); i++) {
        enum asi_disp_rotation rotation = rotations[i];
        uint32_t logical_width =
            rotation == ASI_DISP_ROTATE_90 || rotation == ASI_DISP_ROTATE_270
                ? H : W;
        uint32_t logical_height =
            rotation == ASI_DISP_ROTATE_90 || rotation == ASI_DISP_ROTATE_270
                ? W : H;
        struct asi_disp_surface s =
            rotation == ASI_DISP_ROTATE_90 || rotation == ASI_DISP_ROTATE_270
                ? (struct asi_disp_surface){rot_src_buf, H, W, ROT_SRC_STRIDE}
                : src_surface();
        struct asi_disp_prect full = {
            0, 0, (int32_t)logical_width, (int32_t)logical_height};
        struct asi_disp_move move = {
            0, 0, {1, 1, (int32_t)logical_width, (int32_t)logical_height}};

        reset();
        check(asi_disp_present_copy_rects_rotated(&d, &s, &full, 1, rotation) ==
                  ASI_DISP_OK,
              "seed rotated move");
        check(asi_disp_present_move_rects_rotated(&d, &move, 1, rotation) ==
                  ASI_DISP_OK,
              "rotated overlap move");
        for (uint32_t y = 1; y < logical_height; y++) {
            for (uint32_t x = 1; x < logical_width; x++) {
                uint32_t px;
                uint32_t py;

                expected_physical(rotation, x, y, &px, &py);
                check(dst_is_src_pixel(px, py, x - 1, y - 1),
                      "rotated move pixel mapping");
            }
        }
        check(guards_intact(), "guards intact after rotated move");
    }
}

static void test_block_rotations(void)
{
    struct asi_disp_surface d = dst_surface();
    uint8_t block_buf[3u * 4u * 2u];
    struct asi_disp_surface block = {block_buf, 3, 2, 12};
    enum asi_disp_rotation rotations[] = {
        ASI_DISP_ROTATE_IDENTITY,
        ASI_DISP_ROTATE_90,
        ASI_DISP_ROTATE_180,
        ASI_DISP_ROTATE_270,
    };

    for (uint32_t y = 0; y < block.height; y++) {
        for (uint32_t x = 0; x < block.width; x++) {
            uint8_t *p = block.base + y * block.stride + x * 4u;
            p[0] = (uint8_t)x;
            p[1] = (uint8_t)y;
            p[2] = 0xAB;
            p[3] = 0xFF;
        }
    }
    for (uint32_t i = 0; i < sizeof(rotations) / sizeof(rotations[0]); i++) {
        enum asi_disp_rotation rotation = rotations[i];

        reset();
        check(asi_disp_present_copy_block_rotated(&d, &block, 1, 2, rotation) ==
                  ASI_DISP_OK,
              "rotated block copy");
        for (uint32_t y = 0; y < block.height; y++) {
            for (uint32_t x = 0; x < block.width; x++) {
                uint32_t px;
                uint32_t py;

                expected_physical(rotation, 1 + x, 2 + y, &px, &py);
                check(dst_is_src_pixel(px, py, x, y),
                      "rotated block pixel mapping");
            }
        }
        check(guards_intact(), "guards intact after rotated block");
    }
}

static void test_fill(void)
{
    struct asi_disp_surface d = dst_surface();
    struct asi_disp_prect r = {1, 1, 3, 3};
    struct asi_disp_prect empty = {5, 5, 5, 9};
    const uint8_t *p;

    reset();
    check(asi_disp_present_fill(&d, &r, 0xFF102030u) == ASI_DISP_OK, "fill ok");
    p = dst_px(1, 1);
    check(p[0] == 0x30 && p[1] == 0x20 && p[2] == 0x10 && p[3] == 0xFF,
          "little-endian fill bytes");
    p = dst_px(2, 2);
    check(p[0] == 0x30, "fill covers rect");
    check(dst_untouched(3, 3), "fill clip");
    check(dst_untouched(0, 0), "fill clip 2");
    check(asi_disp_present_fill(&d, &empty, 0) == ASI_DISP_OK, "empty fill ok");
    check(dst_untouched(5, 5), "empty fill wrote nothing");
    check(asi_disp_present_fill(&d, NULL, 0) == ASI_DISP_ERR_ARGUMENT,
          "NULL rect");
    check(guards_intact(), "guards intact after fill");
}

int main(void)
{
    test_surface_validate();
    test_copy_basic();
    test_copy_clips();
    test_copy_rejects();
    test_copy_rotations();
    test_move_overlap();
    test_move_source_clip();
    test_move_rotations();
    test_block_rotations();
    test_fill();
    printf("apple-display-present: OK\n");
    return 0;
}
