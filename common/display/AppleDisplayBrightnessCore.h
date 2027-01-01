/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_BRIGHTNESS_CORE_H
#define ASI_APPLE_DISPLAY_BRIGHTNESS_CORE_H

#include <stdint.h>

/*
 * The J414s panel's ordinary (non-HDR/XDR) luminance range.  Apple's panel
 * metadata reports 500 nits; keep the future HDR headroom out of the v1
 * Windows percentage interface.  Asahi's DCP backlight implementation caps
 * the common DAC curve at 509 nits (the 510-nit entry is only an endpoint).
 */
#define ASI_DISP_BRIGHTNESS_PERCENT_MAX 100u
#define ASI_DISP_BRIGHTNESS_MIN_NITS 2u
#define ASI_DISP_J414S_MAX_SDR_NITS 500u
#define ASI_DISP_BRIGHTNESS_DAC_MAX_NITS 510u

/* The inherited A408 value used by m1n1 before brightness control existed. */
#define ASI_DISP_BRIGHTNESS_DEFAULT_NITS 99u
#define ASI_DISP_BRIGHTNESS_DEFAULT_DAC UINT32_C(0x58F058D0)
#define ASI_DISP_BRIGHTNESS_POWER_ON 0x40u
#define ASI_DISP_BRIGHTNESS_LEVEL_COUNT 102u

enum asi_disp_brightness_status {
    ASI_DISP_BRIGHTNESS_OK = 0,
    ASI_DISP_BRIGHTNESS_ERR_ARGUMENT = -1,
    ASI_DISP_BRIGHTNESS_ERR_RANGE = -2,
};

/* Windows v1 brightness is a percentage.  The conversion core accepts zero
 * as the panel's minimum lit luminance; the WDDM capability list deliberately
 * does not advertise zero because Windows assigns that level the separate
 * semantic "off" and target power remains the power DDI's responsibility.
 * Conversion is integer, rounded to nearest nit. */
int asi_disp_brightness_percent_to_nits(uint32_t percent,
                                        uint32_t maximum_nits,
                                        uint32_t *out_nits);

/* Inverse used only to report the 99-nit inherited default through the
 * percentage interface.  The result is clamped to 0..100. */
int asi_disp_brightness_nits_to_percent(uint32_t nits,
                                        uint32_t maximum_nits,
                                        uint32_t *out_percent);

/* Byte-exact port of Asahi Linux's Apple DCP two-part lookup/interpolation
 * curve.  Input outside the supported range clamps to the respective curve
 * endpoint, matching the firmware-facing Linux driver. */
int asi_disp_brightness_nits_to_dac(uint32_t nits, uint32_t *out_dac);

/* One-shot checked conversion used by the WDDM callback. */
int asi_disp_brightness_percent_to_dac(uint32_t percent,
                                       uint32_t maximum_nits,
                                       uint32_t *out_nits,
                                       uint32_t *out_dac);

/* WDDM v1 ordering: AC default, DC default, then supported hardware levels.
 * We expose every lit integer percentage (1..100), so Windows policy never
 * has to snap a requested slider position to a coarser device step. */
int asi_disp_brightness_fill_levels(uint32_t buffer_size,
                                    uint8_t *out_level_count,
                                    uint8_t *out_levels);

#endif
