/* SPDX-License-Identifier: MIT */
#ifndef APPLE_DISPLAY_DIRECT_DMM_CORE_H
#define APPLE_DISPLAY_DIRECT_DMM_CORE_H

/*
 * The J813 display-only (KMDOD) VidPN signal: Microsoft's KMDOD sample shape
 * (Windows-driver-samples video/KMDOD bdd_dmm.cxx, AddSingleTargetMode and
 * AddSingleMonitorMode), the shape BasicDisplay commits with on the J813.
 *
 * Boot 73 (0.7.0.0): dxgkrnl rejected AppleDisplay's explicit DTD raster at
 * the target pfnAddMode with STATUS_GRAPHICS_INVALID_FREQUENCY, so DMM never
 * committed a VidPN and Windows never drew. The full-WDDM2 AppleAgxWddm path
 * on this Windows build behaves the other way round (explicit accepted,
 * NOTSPECIFIED rejected), which is why the shape is chosen per driver kind.
 * See tests/DIRECT-GATE-FAILURE-MODEL.md items 48-54.
 *
 * Portable: no WDK types. AppleDisplay.c copies the fields into
 * D3DKMDT_VIDEO_SIGNAL_INFO and checks the NOTSPECIFIED value against the WDK.
 */
#include <stdbool.h>
#include <stdint.h>

/* d3dkmdt.h: D3DKMDT_DIMENSION_NOTSPECIFIED and
 * D3DKMDT_FREQUENCY_NOTSPECIFIED are both (UINT)(~1). */
#define ASI_DISP_SIGNAL_NOTSPECIFIED UINT32_C(0xFFFFFFFE)

/* The J813 DMM policy keeps the EDID. On boot 74 BasicDisplay's monitor on
 * the J813 (MONITOR\APP1414, "Apple Panel") carried exactly the EDID
 * AppleDisplay builds, byte for byte, and BasicDisplay commits with it. The
 * EDID's DTD is explicit, so it can never equal a display-only target; the
 * driver therefore also recommends the sample's monitor mode, which does
 * (item 49). */
#define ASI_DISP_DIRECT_DMM_PUBLISHES_EDID 1

#define ASI_DISP_DMM_OK 0
#define ASI_DISP_DMM_ERR_ARGUMENT (-1)
#define ASI_DISP_DMM_ERR_RANGE (-2)

struct asi_disp_signal {
    uint32_t total_cx;
    uint32_t total_cy;
    uint32_t active_cx;
    uint32_t active_cy;
    uint32_t vsync_numerator;
    uint32_t vsync_denominator;
    uint32_t hsync_numerator;
    uint32_t hsync_denominator;
    uint64_t pixel_rate;
    bool progressive;
};

/* TotalSize = ActiveSize = width x height; VSync, HSync and PixelRate
 * NOTSPECIFIED; progressive. */
int asi_disp_signal_display_only(uint32_t width, uint32_t height,
                                 struct asi_disp_signal *out);

/* True if any of VSync, HSync or PixelRate carries a value. */
bool asi_disp_signal_frequency_specified(const struct asi_disp_signal *s);

/* Field-for-field equality (DMM compares the representation). */
bool asi_disp_signal_equal(const struct asi_disp_signal *a,
                           const struct asi_disp_signal *b);

#endif
