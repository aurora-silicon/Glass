/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_MODE_SET_CENSUS_H
#define ASI_APPLE_DISPLAY_MODE_SET_CENSUS_H

#include <stdint.h>

/*
 * One-shot, per-StartDevice evidence for the first source and target
 * constraining mode sets that AppleDisplay enumerates.  These records are
 * deliberately separate from ADRT: they capture DMM-owned input rather than
 * driver runtime state, and they can be removed after the fixed-point failure
 * is understood without changing the long-lived ADRT ABI.
 *
 * Do not persist the WDK structs themselves.  Their layout depends on the DDI
 * interface version, SIZE_T width and compiler bit-field packing.  The stable
 * records below contain only explicit 32-bit words; PixelRate is split into
 * low/high words and AdditionalSignalInfo is captured both raw and as its
 * three named WDDM 1.3+ subfields.
 */
#define APPLE_DISPLAY_SOURCE_MODE_CENSUS_SIGNATURE \
    UINT32_C(0x43534441) /* ADSC */
#define APPLE_DISPLAY_TARGET_MODE_CENSUS_SIGNATURE \
    UINT32_C(0x43544441) /* ADTC */
#define APPLE_DISPLAY_MODE_SET_CENSUS_VERSION 1u
#define APPLE_DISPLAY_SOURCE_MODE_CENSUS_VALUE \
    L"AppleDisplaySourceModeCensusV1"
#define APPLE_DISPLAY_TARGET_MODE_CENSUS_VALUE \
    L"AppleDisplayTargetModeCensusV1"

/* Source matcher predicate fields, one bit per independently testable field. */
#define APPLE_DISPLAY_SOURCE_MISMATCH_TYPE UINT32_C(0x00000001)
#define APPLE_DISPLAY_SOURCE_MISMATCH_PRIMARY_CX UINT32_C(0x00000002)
#define APPLE_DISPLAY_SOURCE_MISMATCH_PRIMARY_CY UINT32_C(0x00000004)
#define APPLE_DISPLAY_SOURCE_MISMATCH_VISIBLE_CX UINT32_C(0x00000008)
#define APPLE_DISPLAY_SOURCE_MISMATCH_VISIBLE_CY UINT32_C(0x00000010)
#define APPLE_DISPLAY_SOURCE_MISMATCH_STRIDE UINT32_C(0x00000020)
#define APPLE_DISPLAY_SOURCE_MISMATCH_PIXEL_FORMAT UINT32_C(0x00000040)
#define APPLE_DISPLAY_SOURCE_MISMATCH_COLOR_BASIS UINT32_C(0x00000080)
#define APPLE_DISPLAY_SOURCE_MISMATCH_ACCESS_MODE UINT32_C(0x00000100)

/* Target signal predicate fields.  AdditionalSignalInfo's packed 32-bit
 * union is split into its scan-line, divider and reserved subfields so one
 * nonzero reserved bit cannot masquerade as a scan-line-ordering mismatch. */
#define APPLE_DISPLAY_TARGET_MISMATCH_VIDEO_STANDARD UINT32_C(0x00000001)
#define APPLE_DISPLAY_TARGET_MISMATCH_TOTAL_CX UINT32_C(0x00000002)
#define APPLE_DISPLAY_TARGET_MISMATCH_TOTAL_CY UINT32_C(0x00000004)
#define APPLE_DISPLAY_TARGET_MISMATCH_ACTIVE_CX UINT32_C(0x00000008)
#define APPLE_DISPLAY_TARGET_MISMATCH_ACTIVE_CY UINT32_C(0x00000010)
#define APPLE_DISPLAY_TARGET_MISMATCH_VSYNC_NUMERATOR UINT32_C(0x00000020)
#define APPLE_DISPLAY_TARGET_MISMATCH_VSYNC_DENOMINATOR UINT32_C(0x00000040)
#define APPLE_DISPLAY_TARGET_MISMATCH_HSYNC_NUMERATOR UINT32_C(0x00000080)
#define APPLE_DISPLAY_TARGET_MISMATCH_HSYNC_DENOMINATOR UINT32_C(0x00000100)
#define APPLE_DISPLAY_TARGET_MISMATCH_PIXEL_RATE UINT32_C(0x00000200)
#define APPLE_DISPLAY_TARGET_MISMATCH_SCANLINE_ORDERING UINT32_C(0x00000400)
#define APPLE_DISPLAY_TARGET_MISMATCH_VSYNC_DIVIDER UINT32_C(0x00000800)
#define APPLE_DISPLAY_TARGET_MISMATCH_SIGNAL_RESERVED UINT32_C(0x00001000)

struct apple_display_source_mode_fields_v1 {
    uint32_t id;
    uint32_t type;
    uint32_t primary_cx;
    uint32_t primary_cy;
    uint32_t visible_cx;
    uint32_t visible_cy;
    uint32_t stride;
    uint32_t pixel_format;
    uint32_t color_basis;
    uint32_t access_mode;
};

struct apple_display_source_mode_expectation_v1 {
    uint32_t graphics_type;
    uint32_t width;
    uint32_t height;
    uint32_t minimum_stride;
    uint32_t pixel_format_a8;
    uint32_t pixel_format_x8;
    uint32_t color_basis_scrgb;
    uint32_t color_basis_srgb;
    uint32_t color_basis_uninitialized;
    uint32_t direct_access_mode;
};

struct apple_display_target_mode_fields_v1 {
    uint32_t id;
    uint32_t video_standard;
    uint32_t total_cx;
    uint32_t total_cy;
    uint32_t active_cx;
    uint32_t active_cy;
    uint32_t vsync_numerator;
    uint32_t vsync_denominator;
    uint32_t hsync_numerator;
    uint32_t hsync_denominator;
    uint32_t pixel_rate_low;
    uint32_t pixel_rate_high;
    uint32_t additional_signal_info_value;
    uint32_t scanline_ordering;
    uint32_t vsync_divider;
    uint32_t signal_reserved;
    uint32_t preference;
};

struct apple_display_source_mode_census_v1 {
    uint32_t signature;
    uint32_t version;
    uint32_t size;
    uint32_t total_modes;
    uint32_t matched_modes;
    uint32_t rejected_modes;
    uint32_t rejected_mismatch_mask_or;
    uint32_t first_rejected_mismatch_mask;
    uint32_t first_rejected_id;
    uint32_t first_rejected_type;
    uint32_t first_rejected_primary_cx;
    uint32_t first_rejected_primary_cy;
    uint32_t first_rejected_visible_cx;
    uint32_t first_rejected_visible_cy;
    uint32_t first_rejected_stride;
    uint32_t first_rejected_pixel_format;
    uint32_t first_rejected_color_basis;
    uint32_t first_rejected_access_mode;
};

struct apple_display_target_mode_census_v1 {
    uint32_t signature;
    uint32_t version;
    uint32_t size;
    uint32_t total_modes;
    uint32_t matched_modes;
    uint32_t rejected_modes;
    uint32_t rejected_exact_mismatch_mask_or;
    uint32_t rejected_legacy_mismatch_mask_or;
    uint32_t first_rejected_exact_mismatch_mask;
    uint32_t first_rejected_legacy_mismatch_mask;
    uint32_t first_rejected_id;
    uint32_t first_rejected_video_standard;
    uint32_t first_rejected_total_cx;
    uint32_t first_rejected_total_cy;
    uint32_t first_rejected_active_cx;
    uint32_t first_rejected_active_cy;
    uint32_t first_rejected_vsync_numerator;
    uint32_t first_rejected_vsync_denominator;
    uint32_t first_rejected_hsync_numerator;
    uint32_t first_rejected_hsync_denominator;
    uint32_t first_rejected_pixel_rate_low;
    uint32_t first_rejected_pixel_rate_high;
    uint32_t first_rejected_additional_signal_info_value;
    uint32_t first_rejected_scanline_ordering;
    uint32_t first_rejected_vsync_divider;
    uint32_t first_rejected_signal_reserved;
    uint32_t first_rejected_preference;
};

#if defined(_MSC_VER)
#define APPLE_DISPLAY_CENSUS_INLINE __forceinline
#else
#define APPLE_DISPLAY_CENSUS_INLINE inline
#endif

static APPLE_DISPLAY_CENSUS_INLINE uint32_t
apple_display_source_mode_mismatch_v1(
    const struct apple_display_source_mode_fields_v1 *mode,
    const struct apple_display_source_mode_expectation_v1 *expected)
{
    uint32_t mismatch = 0;

    if (mode->type != expected->graphics_type)
        return APPLE_DISPLAY_SOURCE_MISMATCH_TYPE;
    if (mode->primary_cx != expected->width)
        mismatch |= APPLE_DISPLAY_SOURCE_MISMATCH_PRIMARY_CX;
    if (mode->primary_cy != expected->height)
        mismatch |= APPLE_DISPLAY_SOURCE_MISMATCH_PRIMARY_CY;
    if (mode->visible_cx != expected->width)
        mismatch |= APPLE_DISPLAY_SOURCE_MISMATCH_VISIBLE_CX;
    if (mode->visible_cy != expected->height)
        mismatch |= APPLE_DISPLAY_SOURCE_MISMATCH_VISIBLE_CY;
    if (mode->stride != 0 && mode->stride < expected->minimum_stride)
        mismatch |= APPLE_DISPLAY_SOURCE_MISMATCH_STRIDE;
    if (mode->pixel_format != expected->pixel_format_a8 &&
        mode->pixel_format != expected->pixel_format_x8)
        mismatch |= APPLE_DISPLAY_SOURCE_MISMATCH_PIXEL_FORMAT;
    if (mode->color_basis != expected->color_basis_scrgb &&
        mode->color_basis != expected->color_basis_srgb &&
        mode->color_basis != expected->color_basis_uninitialized)
        mismatch |= APPLE_DISPLAY_SOURCE_MISMATCH_COLOR_BASIS;
    if (mode->access_mode != expected->direct_access_mode)
        mismatch |= APPLE_DISPLAY_SOURCE_MISMATCH_ACCESS_MODE;
    return mismatch;
}

static APPLE_DISPLAY_CENSUS_INLINE uint32_t
apple_display_target_mode_mismatch_v1(
    const struct apple_display_target_mode_fields_v1 *mode,
    const struct apple_display_target_mode_fields_v1 *expected)
{
    uint32_t mismatch = 0;

    if (mode->video_standard != expected->video_standard)
        mismatch |= APPLE_DISPLAY_TARGET_MISMATCH_VIDEO_STANDARD;
    if (mode->total_cx != expected->total_cx)
        mismatch |= APPLE_DISPLAY_TARGET_MISMATCH_TOTAL_CX;
    if (mode->total_cy != expected->total_cy)
        mismatch |= APPLE_DISPLAY_TARGET_MISMATCH_TOTAL_CY;
    if (mode->active_cx != expected->active_cx)
        mismatch |= APPLE_DISPLAY_TARGET_MISMATCH_ACTIVE_CX;
    if (mode->active_cy != expected->active_cy)
        mismatch |= APPLE_DISPLAY_TARGET_MISMATCH_ACTIVE_CY;
    if (mode->vsync_numerator != expected->vsync_numerator)
        mismatch |= APPLE_DISPLAY_TARGET_MISMATCH_VSYNC_NUMERATOR;
    if (mode->vsync_denominator != expected->vsync_denominator)
        mismatch |= APPLE_DISPLAY_TARGET_MISMATCH_VSYNC_DENOMINATOR;
    if (mode->hsync_numerator != expected->hsync_numerator)
        mismatch |= APPLE_DISPLAY_TARGET_MISMATCH_HSYNC_NUMERATOR;
    if (mode->hsync_denominator != expected->hsync_denominator)
        mismatch |= APPLE_DISPLAY_TARGET_MISMATCH_HSYNC_DENOMINATOR;
    if (mode->pixel_rate_low != expected->pixel_rate_low ||
        mode->pixel_rate_high != expected->pixel_rate_high)
        mismatch |= APPLE_DISPLAY_TARGET_MISMATCH_PIXEL_RATE;
    if (mode->scanline_ordering != expected->scanline_ordering)
        mismatch |= APPLE_DISPLAY_TARGET_MISMATCH_SCANLINE_ORDERING;
    if (mode->vsync_divider != expected->vsync_divider)
        mismatch |= APPLE_DISPLAY_TARGET_MISMATCH_VSYNC_DIVIDER;
    if (mode->signal_reserved != expected->signal_reserved)
        mismatch |= APPLE_DISPLAY_TARGET_MISMATCH_SIGNAL_RESERVED;
    return mismatch;
}

#undef APPLE_DISPLAY_CENSUS_INLINE

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct apple_display_source_mode_fields_v1) == 40u,
               "source census field ABI changed");
_Static_assert(sizeof(struct apple_display_target_mode_fields_v1) == 68u,
               "target census field ABI changed");
_Static_assert(sizeof(struct apple_display_source_mode_census_v1) == 72u,
               "ADSC ABI size changed without a version bump");
_Static_assert(sizeof(struct apple_display_target_mode_census_v1) == 108u,
               "ADTC ABI size changed without a version bump");
#endif

#endif
