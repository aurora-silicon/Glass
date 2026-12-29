/* SPDX-License-Identifier: MIT */

#include "../AppleDisplayModeSetCensus.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(bool condition, const char *what)
{
    if (!condition) {
        printf("apple-display-mode-set-census: FAIL: %s\n", what);
        exit(1);
    }
}

static struct apple_display_source_mode_fields_v1 valid_source(void)
{
    struct apple_display_source_mode_fields_v1 mode;

    memset(&mode, 0, sizeof(mode));
    mode.id = 91u;
    mode.type = 1u;
    mode.primary_cx = 3024u;
    mode.primary_cy = 1964u;
    mode.visible_cx = 3024u;
    mode.visible_cy = 1964u;
    mode.stride = 12096u;
    mode.pixel_format = 21u;
    mode.color_basis = 2u;
    mode.access_mode = 1u;
    return mode;
}

static struct apple_display_source_mode_expectation_v1 source_expected(void)
{
    struct apple_display_source_mode_expectation_v1 expected;

    memset(&expected, 0, sizeof(expected));
    expected.graphics_type = 1u;
    expected.width = 3024u;
    expected.height = 1964u;
    expected.minimum_stride = 12096u;
    expected.pixel_format_a8 = 21u;
    expected.pixel_format_x8 = 22u;
    expected.color_basis_scrgb = 1u;
    expected.color_basis_srgb = 2u;
    expected.color_basis_uninitialized = 0u;
    expected.direct_access_mode = 1u;
    return expected;
}

static void test_source_mask_names_every_predicate(void)
{
    struct apple_display_source_mode_fields_v1 mode = valid_source();
    const struct apple_display_source_mode_expectation_v1 expected =
        source_expected();

    check(apple_display_source_mode_mismatch_v1(&mode, &expected) == 0,
          "valid source has no mismatches");
    mode.primary_cx++;
    mode.primary_cy++;
    mode.visible_cx++;
    mode.visible_cy++;
    mode.stride--;
    mode.pixel_format = 99u;
    mode.color_basis = 99u;
    mode.access_mode++;
    check(apple_display_source_mode_mismatch_v1(&mode, &expected) ==
              (APPLE_DISPLAY_SOURCE_MISMATCH_PRIMARY_CX |
               APPLE_DISPLAY_SOURCE_MISMATCH_PRIMARY_CY |
               APPLE_DISPLAY_SOURCE_MISMATCH_VISIBLE_CX |
               APPLE_DISPLAY_SOURCE_MISMATCH_VISIBLE_CY |
               APPLE_DISPLAY_SOURCE_MISMATCH_STRIDE |
               APPLE_DISPLAY_SOURCE_MISMATCH_PIXEL_FORMAT |
               APPLE_DISPLAY_SOURCE_MISMATCH_COLOR_BASIS |
               APPLE_DISPLAY_SOURCE_MISMATCH_ACCESS_MODE),
          "source all-field mismatch mask");

    mode = valid_source();
    mode.type++;
    mode.primary_cx++;
    mode.pixel_format = 99u;
    check(apple_display_source_mode_mismatch_v1(&mode, &expected) ==
              APPLE_DISPLAY_SOURCE_MISMATCH_TYPE,
          "non-graphics source stops before interpreting the inactive union");

    mode = valid_source();
    mode.stride = 0;
    check(apple_display_source_mode_mismatch_v1(&mode, &expected) == 0,
          "zero DMM stride remains accepted");
    mode.stride = expected.minimum_stride + 64u;
    mode.pixel_format = expected.pixel_format_x8;
    mode.color_basis = expected.color_basis_uninitialized;
    check(apple_display_source_mode_mismatch_v1(&mode, &expected) == 0,
          "larger stride and alternate accepted values remain accepted");
}

static struct apple_display_target_mode_fields_v1 target_expected(void)
{
    struct apple_display_target_mode_fields_v1 mode;

    memset(&mode, 0, sizeof(mode));
    mode.id = 7u;
    mode.video_standard = 255u;
    mode.total_cx = 3104u;
    mode.total_cy = 1989u;
    mode.active_cx = 3024u;
    mode.active_cy = 1964u;
    mode.vsync_numerator = 120000u;
    mode.vsync_denominator = 1000u;
    mode.hsync_numerator = 238680000u;
    mode.hsync_denominator = 3104u;
    mode.pixel_rate_low = 238680000u;
    mode.pixel_rate_high = 0u;
    mode.additional_signal_info_value = 1u;
    mode.scanline_ordering = 1u;
    mode.vsync_divider = 0u;
    mode.signal_reserved = 0u;
    mode.preference = 1u;
    return mode;
}

static void test_target_mask_names_every_signal_predicate(void)
{
    const struct apple_display_target_mode_fields_v1 expected =
        target_expected();
    struct apple_display_target_mode_fields_v1 mode = expected;

    check(apple_display_target_mode_mismatch_v1(&mode, &expected) == 0,
          "valid target has no mismatches");
    mode.id++;
    mode.preference++;
    mode.additional_signal_info_value = 0xffffffffu;
    check(apple_display_target_mode_mismatch_v1(&mode, &expected) == 0,
          "target identity, preference, and redundant packed word are context only");

    mode = expected;
    mode.video_standard++;
    mode.total_cx++;
    mode.total_cy++;
    mode.active_cx++;
    mode.active_cy++;
    mode.vsync_numerator++;
    mode.vsync_denominator++;
    mode.hsync_numerator++;
    mode.hsync_denominator++;
    mode.pixel_rate_high++;
    mode.scanline_ordering++;
    mode.vsync_divider++;
    mode.signal_reserved++;
    check(apple_display_target_mode_mismatch_v1(&mode, &expected) ==
              (APPLE_DISPLAY_TARGET_MISMATCH_VIDEO_STANDARD |
               APPLE_DISPLAY_TARGET_MISMATCH_TOTAL_CX |
               APPLE_DISPLAY_TARGET_MISMATCH_TOTAL_CY |
               APPLE_DISPLAY_TARGET_MISMATCH_ACTIVE_CX |
               APPLE_DISPLAY_TARGET_MISMATCH_ACTIVE_CY |
               APPLE_DISPLAY_TARGET_MISMATCH_VSYNC_NUMERATOR |
               APPLE_DISPLAY_TARGET_MISMATCH_VSYNC_DENOMINATOR |
               APPLE_DISPLAY_TARGET_MISMATCH_HSYNC_NUMERATOR |
               APPLE_DISPLAY_TARGET_MISMATCH_HSYNC_DENOMINATOR |
               APPLE_DISPLAY_TARGET_MISMATCH_PIXEL_RATE |
               APPLE_DISPLAY_TARGET_MISMATCH_SCANLINE_ORDERING |
               APPLE_DISPLAY_TARGET_MISMATCH_VSYNC_DIVIDER |
               APPLE_DISPLAY_TARGET_MISMATCH_SIGNAL_RESERVED),
          "target all-field mismatch mask");

    mode = expected;
    mode.pixel_rate_low++;
    check(apple_display_target_mode_mismatch_v1(&mode, &expected) ==
              APPLE_DISPLAY_TARGET_MISMATCH_PIXEL_RATE,
          "either pixel-rate half names the one 64-bit predicate");
}

int main(void)
{
    test_source_mask_names_every_predicate();
    test_target_mask_names_every_signal_predicate();
    puts("apple-display-mode-set-census: mismatch masks passed");
    return 0;
}
