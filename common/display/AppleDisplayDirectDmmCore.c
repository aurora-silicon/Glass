/* SPDX-License-Identifier: MIT */
#include "AppleDisplayDirectDmmCore.h"

#include <string.h>

int asi_disp_signal_display_only(uint32_t width, uint32_t height,
                                 struct asi_disp_signal *out)
{
    if (out == NULL)
        return ASI_DISP_DMM_ERR_ARGUMENT;
    /* D3DKMDT_2DREGION holds LONGs; NOTSPECIFIED would read as a wildcard. */
    if (width == 0 || height == 0 || width > INT32_MAX || height > INT32_MAX ||
        width == ASI_DISP_SIGNAL_NOTSPECIFIED ||
        height == ASI_DISP_SIGNAL_NOTSPECIFIED)
        return ASI_DISP_DMM_ERR_RANGE;
    memset(out, 0, sizeof(*out));
    out->total_cx = width;
    out->total_cy = height;
    out->active_cx = width;
    out->active_cy = height;
    out->vsync_numerator = ASI_DISP_SIGNAL_NOTSPECIFIED;
    out->vsync_denominator = ASI_DISP_SIGNAL_NOTSPECIFIED;
    out->hsync_numerator = ASI_DISP_SIGNAL_NOTSPECIFIED;
    out->hsync_denominator = ASI_DISP_SIGNAL_NOTSPECIFIED;
    /* The sample assigns the UINT constant to a SIZE_T: zero-extended. */
    out->pixel_rate = ASI_DISP_SIGNAL_NOTSPECIFIED;
    out->progressive = true;
    return ASI_DISP_DMM_OK;
}

bool asi_disp_signal_frequency_specified(const struct asi_disp_signal *s)
{
    if (s == NULL)
        return false;
    return s->vsync_numerator != ASI_DISP_SIGNAL_NOTSPECIFIED ||
           s->vsync_denominator != ASI_DISP_SIGNAL_NOTSPECIFIED ||
           s->hsync_numerator != ASI_DISP_SIGNAL_NOTSPECIFIED ||
           s->hsync_denominator != ASI_DISP_SIGNAL_NOTSPECIFIED ||
           s->pixel_rate != (uint64_t)ASI_DISP_SIGNAL_NOTSPECIFIED;
}

bool asi_disp_signal_equal(const struct asi_disp_signal *a,
                           const struct asi_disp_signal *b)
{
    if (a == NULL || b == NULL)
        return false;
    return a->total_cx == b->total_cx && a->total_cy == b->total_cy &&
           a->active_cx == b->active_cx && a->active_cy == b->active_cy &&
           a->vsync_numerator == b->vsync_numerator &&
           a->vsync_denominator == b->vsync_denominator &&
           a->hsync_numerator == b->hsync_numerator &&
           a->hsync_denominator == b->hsync_denominator &&
           a->pixel_rate == b->pixel_rate && a->progressive == b->progressive;
}
