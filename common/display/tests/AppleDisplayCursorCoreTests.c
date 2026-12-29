/* SPDX-License-Identifier: MIT */
#include "../AppleDisplayCursorCore.h"

#include <stdio.h>
#include <string.h>

static int failures;

static void check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        failures++;
    }
}

static void test_copy(void)
{
    uint8_t source[2 * 12] = {
        1, 2, 3, 4, 5, 6, 7, 8, 0xee, 0xee, 0xee, 0xee,
        9, 10, 11, 12, 13, 14, 15, 16, 0xdd, 0xdd, 0xdd, 0xdd,
    };
    uint8_t target[ASI_DISP_CURSOR_BUFFER_SIZE];
    struct asi_disp_cursor_shape shape;
    size_t first_pixel =
        (size_t)ASI_DISP_CURSOR_SURFACE_PADDING *
            ASI_DISP_CURSOR_SURFACE_STRIDE +
        (size_t)ASI_DISP_CURSOR_SURFACE_PADDING *
            ASI_DISP_CURSOR_BYTES_PER_PIXEL;

    memset(target, 0xcc, sizeof(target));
    check(asi_disp_cursor_copy_argb(source, 2, 2, 12, 1, 0,
                                    target, sizeof(target), &shape) ==
              ASI_DISP_CURSOR_OK,
          "padded ARGB cursor copies");
    check(shape.width == 2 && shape.height == 2 &&
              shape.stride == ASI_DISP_CURSOR_SURFACE_STRIDE &&
              shape.surface_width == ASI_DISP_CURSOR_SURFACE_WIDTH &&
              shape.surface_height == ASI_DISP_CURSOR_SURFACE_HEIGHT &&
              shape.origin_x == ASI_DISP_CURSOR_SURFACE_PADDING &&
              shape.origin_y == ASI_DISP_CURSOR_SURFACE_PADDING &&
              shape.x_hot == 1 && shape.y_hot == 0,
          "logical shape and padded surface metadata are canonical");
    check(memcmp(target + first_pixel, source, 8) == 0 &&
              memcmp(target + first_pixel + ASI_DISP_CURSOR_SURFACE_STRIDE,
                     source + 12, 8) == 0,
          "pitch padding is removed without pixel conversion");
    check(target[0] == 0 && target[first_pixel - 1u] == 0 &&
              target[first_pixel + 8u] == 0 &&
              target[sizeof(target) - 1u] == 0,
          "transparent safety padding surrounds the copied cursor");

    check(asi_disp_cursor_copy_argb(source, 65, 1, 260, 0, 0,
                                    target, sizeof(target), &shape) ==
              ASI_DISP_CURSOR_ERR_RANGE,
          "oversized cursor is rejected");
    check(asi_disp_cursor_copy_argb(source, 2, 2, 7, 0, 0,
                                    target, sizeof(target), &shape) ==
              ASI_DISP_CURSOR_ERR_RANGE,
          "short source pitch is rejected");
    check(asi_disp_cursor_copy_argb(source, 2, 2, 8, 0, 0,
                                    target, sizeof(target) - 1u, &shape) ==
              ASI_DISP_CURSOR_ERR_RANGE,
          "short destination surface is rejected");
    check(asi_disp_cursor_copy_argb(source, 2, 2, 8, 2, 0,
                                    target, sizeof(target), &shape) ==
              ASI_DISP_CURSOR_ERR_RANGE,
          "hotspot outside shape is rejected");
}

static void test_clip(void)
{
    const struct asi_disp_cursor_shape shape = {
        16,
        12,
        ASI_DISP_CURSOR_SURFACE_STRIDE,
        ASI_DISP_CURSOR_SURFACE_WIDTH,
        ASI_DISP_CURSOR_SURFACE_HEIGHT,
        ASI_DISP_CURSOR_SURFACE_PADDING,
        ASI_DISP_CURSOR_SURFACE_PADDING,
        3,
        4,
    };
    const struct asi_disp_cursor_shape max_shape = {
        64,
        64,
        ASI_DISP_CURSOR_SURFACE_STRIDE,
        ASI_DISP_CURSOR_SURFACE_WIDTH,
        ASI_DISP_CURSOR_SURFACE_HEIGHT,
        ASI_DISP_CURSOR_SURFACE_PADDING,
        ASI_DISP_CURSOR_SURFACE_PADDING,
        63,
        63,
    };
    struct asi_disp_cursor_rects rects;

    check(asi_disp_cursor_clip(&shape, 10, 20, 100, 80, &rects) ==
              ASI_DISP_CURSOR_OK && rects.visible &&
              rects.src_x == ASI_DISP_CURSOR_SURFACE_PADDING &&
              rects.src_y == ASI_DISP_CURSOR_SURFACE_PADDING &&
              rects.dst_x == 10 && rects.dst_y == 20 &&
              rects.width == ASI_DISP_CURSOR_MIN_PLANE_WIDTH &&
              rects.height == ASI_DISP_CURSOR_MIN_PLANE_HEIGHT,
          "small onscreen cursor is padded to DCP minimums");
    check(asi_disp_cursor_clip(&shape, -5, -7, 100, 80, &rects) ==
              ASI_DISP_CURSOR_OK && rects.visible &&
              rects.src_x == 37 && rects.src_y == 39 &&
              rects.dst_x == 0 && rects.dst_y == 0 &&
              rects.width == 32 && rects.height == 32,
          "negative cursor position stays inside a safe padded plane");
    check(asi_disp_cursor_clip(&shape, 95, 75, 100, 80, &rects) ==
              ASI_DISP_CURSOR_OK && rects.visible &&
              rects.src_x == 5 && rects.src_y == 5 &&
              rects.dst_x == 68 && rects.dst_y == 48 &&
              rects.width == 32 && rects.height == 32,
          "bottom-right cursor moves transparent padding onto the panel");
    check(asi_disp_cursor_clip(&shape, -16, 0, 100, 80, &rects) ==
              ASI_DISP_CURSOR_OK && !rects.visible,
          "fully offscreen cursor is hidden");
    check(asi_disp_cursor_clip(&max_shape, -63, 10, 100, 80, &rects) ==
              ASI_DISP_CURSOR_OK && rects.visible &&
              rects.src_x == 95 && rects.dst_x == 0 && rects.width == 32,
          "one visible pixel at the left edge stays in a safe plane");
    check(asi_disp_cursor_clip(&max_shape, 99, 10, 100, 80, &rects) ==
              ASI_DISP_CURSOR_OK && rects.visible &&
              rects.src_x == 1 && rects.dst_x == 68 && rects.width == 32,
          "one visible pixel at the right edge stays in a safe plane");
    check(asi_disp_cursor_clip(&max_shape, 10, -63, 100, 80, &rects) ==
              ASI_DISP_CURSOR_OK && rects.visible &&
              rects.src_y == 95 && rects.dst_y == 0 && rects.height == 32,
          "one visible pixel at the top edge stays in a safe plane");
    check(asi_disp_cursor_clip(&max_shape, 10, 79, 100, 80, &rects) ==
              ASI_DISP_CURSOR_OK && rects.visible &&
              rects.src_y == 1 && rects.dst_y == 48 && rects.height == 32,
          "one visible pixel at the bottom edge stays in a safe plane");
    check(asi_disp_cursor_clip(&shape, 100, 80, 100, 80, &rects) ==
              ASI_DISP_CURSOR_OK && !rects.visible,
          "cursor beyond the bottom-right edge is hidden");
    check(asi_disp_cursor_clip(&shape, 0, 0, 31, 80, &rects) ==
              ASI_DISP_CURSOR_ERR_RANGE,
          "display too narrow for a safe blend plane is rejected");
    check(asi_disp_cursor_clip(&shape, INT32_MIN, INT32_MAX,
                               100, 80, &rects) == ASI_DISP_CURSOR_OK &&
              !rects.visible,
          "extreme signed positions do not overflow clipping arithmetic");
}

static void test_buffer_ownership(void)
{
    uint32_t selected = UINT32_MAX;
    uint64_t all_eleven = (UINT64_C(1) << 11u) - 1u;

    check(asi_disp_cursor_select_buffer(
              11u, 11u, all_eleven & ~(UINT64_C(1) << 7u), &selected) ==
              ASI_DISP_CURSOR_OK && selected == 7u,
          "first shape selects the only unclaimed buffer");
    check(asi_disp_cursor_select_buffer(
              11u, 2u,
              all_eleven & ~(UINT64_C(1) << 7u) &
                  ~(UINT64_C(1) << 9u),
              &selected) == ASI_DISP_CURSOR_OK && selected == 7u,
          "replacement rotates forward from the active buffer");
    check(asi_disp_cursor_select_buffer(11u, 2u, all_eleven, &selected) ==
              ASI_DISP_CURSOR_ERR_BUSY,
          "replacement fails closed when every image is owned");
    check(asi_disp_cursor_select_buffer(65u, 0u, 0u, &selected) ==
              ASI_DISP_CURSOR_ERR_ARGUMENT,
          "claimed bitmap capacity is enforced");

    check(!asi_disp_cursor_address_claimed(
              0u, true, 1u, 2u, 3u, true),
          "zero is never a cursor image address");
    check(asi_disp_cursor_address_claimed(
              10u, true, 0u, 0u, 0u, false),
          "closed admission pins every cursor image");
    check(asi_disp_cursor_address_claimed(
              10u, false, 10u, 0u, 0u, false),
          "accepted image stays immutable");
    check(asi_disp_cursor_address_claimed(
              10u, false, 0u, 10u, 0u, false),
          "command image stays immutable");
    check(asi_disp_cursor_address_claimed(
              10u, false, 0u, 0u, 10u, false),
          "coalesced desired image stays immutable");
    check(asi_disp_cursor_address_claimed(
              10u, false, 0u, 0u, 0u, true),
          "transaction-owned image stays immutable through completion");
    check(!asi_disp_cursor_address_claimed(
              10u, false, 1u, 2u, 3u, false),
          "unreferenced image can be reused");
}

static void test_visibility_epoch(void)
{
    struct asi_disp_cursor_visibility state = {0};

    asi_disp_cursor_visibility_request(&state, true);
    check(!asi_disp_cursor_visibility_target(
              &state, false, true, true),
          "visible request waits for a shape");
    check(!asi_disp_cursor_visibility_target(
              &state, true, false, true),
          "hidden VidPN source suppresses the cursor plane");
    check(!asi_disp_cursor_visibility_target(
              &state, true, true, false),
          "powered-off target suppresses the cursor plane");
    check(asi_disp_cursor_visibility_target(
              &state, true, true, true),
          "complete live state requests a cursor plane");

    asi_disp_cursor_visibility_commit(&state, true);
    check(state.hardware_visible,
          "admitted publication is conservatively visible");
    asi_disp_cursor_visibility_lose_firmware_state(&state);
    check(state.requested_visible && !state.hardware_visible,
          "firmware loss preserves WDDM intent and clears hardware state");
    check(asi_disp_cursor_visibility_target(
              &state, true, true, true),
          "live source can replay intent into a new firmware epoch");

    asi_disp_cursor_visibility_request(&state, false);
    check(!asi_disp_cursor_visibility_target(
              &state, true, true, true),
          "explicit hide cancels replay intent");
}

static void test_position_policy(void)
{
    struct asi_disp_cursor_position_policy policy = {0xffu, 0xffu};

    check(asi_disp_cursor_position_policy(
              true, true, true, 0u, &policy) == ASI_DISP_CURSOR_OK &&
              policy.apply && policy.update_position,
          "procedural visible position is accepted");
    check(asi_disp_cursor_position_policy(
              true, false, false, 0u, &policy) == ASI_DISP_CURSOR_OK &&
              policy.apply && !policy.update_position,
          "hidden position preserves unspecified coordinates");
    check(asi_disp_cursor_position_policy(
              false, true, false, 0u, &policy) == ASI_DISP_CURSOR_OK &&
              !policy.apply && !policy.update_position,
          "uncommitted VidPN absorbs pointer position without mutation");
    policy.apply = 0xa5u;
    check(asi_disp_cursor_position_policy(
              true, true, false, 1u, &policy) ==
                  ASI_DISP_CURSOR_ERR_FORMAT &&
              policy.apply == 0xa5u,
          "reserved flags reject without partial policy output");
}

int main(void)
{
    test_copy();
    test_clip();
    test_buffer_ownership();
    test_visibility_epoch();
    test_position_policy();
    if (failures != 0)
        return 1;
    puts("AppleDisplayCursorCoreTests: all tests passed");
    return 0;
}
