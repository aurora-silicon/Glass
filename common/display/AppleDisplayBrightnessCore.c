/* SPDX-License-Identifier: MIT */
#include "AppleDisplayBrightnessCore.h"

#include <stddef.h>

#define ASI_ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define ASI_BRIGHTNESS_INTERPOLATION_SCALE 1024u

/*
 * Apple DCP backlight DAC curve, dual-licensed MIT/GPL upstream and carried
 * here under MIT.  Provenance: Asahi Linux bits/200-dcp,
 * drivers/gpu/drm/apple/dcp_backlight.c.  The first table covers 2..99 nits,
 * the bridge covers 99..103 nits, and the second covers 103..510 nits.
 */
static const uint32_t asi_brightness_part1[] = {
    0x0000000, 0x0810038, 0x0f000bd, 0x143011c,
    0x1850165, 0x1bc01a1, 0x1eb01d4, 0x2140200,
    0x2380227, 0x2590249, 0x2770269, 0x2930285,
    0x2ac02a0, 0x2c402b8, 0x2d902cf, 0x2ee02e4,
    0x30102f8, 0x314030b, 0x325031c, 0x335032d,
    0x345033d, 0x354034d, 0x362035b, 0x3700369,
    0x37d0377, 0x38a0384, 0x3960390, 0x3a2039c,
    0x3ad03a7, 0x3b803b3, 0x3c303bd, 0x3cd03c8,
    0x3d703d2, 0x3e103dc, 0x3ea03e5, 0x3f303ef,
    0x3fc03f8, 0x4050400, 0x40d0409, 0x4150411,
    0x41d0419, 0x4250421, 0x42d0429, 0x4340431,
    0x43c0438, 0x443043f, 0x44a0446, 0x451044d,
    0x4570454, 0x45e045b, 0x4640461, 0x46b0468,
    0x471046e, 0x4770474, 0x47d047a, 0x4830480,
    0x4890486, 0x48e048b, 0x4940491, 0x4990497,
    0x49f049c, 0x4a404a1, 0x4a904a7, 0x4ae04ac,
    0x4b304b1, 0x4b804b6, 0x4bd04bb, 0x4c204c0,
    0x4c704c5, 0x4cc04c9, 0x4d004ce, 0x4d504d3,
    0x4d904d7, 0x4de04dc, 0x4e204e0, 0x4e704e4,
    0x4eb04e9, 0x4ef04ed, 0x4f304f1, 0x4f704f5,
    0x4fb04f9, 0x4ff04fd, 0x5030501, 0x5070505,
    0x50b0509, 0x50f050d, 0x5130511, 0x5160515,
    0x51a0518, 0x51e051c, 0x5210520, 0x5250523,
    0x5290527, 0x52c052a, 0x52f052e, 0x5330531,
    0x5360535, 0x53a0538, 0x53d053b, 0x540053f,
    0x5440542, 0x5470545, 0x54a0548, 0x54d054c,
    0x550054f, 0x5530552, 0x5560555, 0x5590558,
    0x55c055b, 0x55f055e, 0x5620561, 0x5650564,
    0x5680567, 0x56b056a, 0x56e056d, 0x571056f,
    0x5740572, 0x5760575, 0x5790578, 0x57c057b,
    0x57f057d, 0x5810580, 0x5840583, 0x5870585,
    0x5890588, 0x58c058b, 0x58f058d,
};

static const uint32_t asi_brightness_bridge[] = {
    0x58f058d, 0x59d058f,
};

static const uint32_t asi_brightness_part2[] = {
    0x59d058f, 0x5b805ab, 0x5d105c5, 0x5e805dd,
    0x5fe05f3, 0x6120608, 0x625061c, 0x637062e,
    0x6480640, 0x6580650, 0x6680660, 0x677066f,
    0x685067e, 0x693068c, 0x6a00699, 0x6ac06a6,
    0x6b806b2, 0x6c406be, 0x6cf06ca, 0x6da06d5,
    0x6e506df, 0x6ef06ea, 0x6f906f4, 0x70206fe,
    0x70c0707, 0x7150710, 0x71e0719, 0x7260722,
    0x72f072a, 0x7370733, 0x73f073b, 0x7470743,
    0x74e074a, 0x7560752, 0x75d0759, 0x7640760,
    0x76b0768, 0x772076e, 0x7780775, 0x77f077c,
    0x7850782, 0x78c0789, 0x792078f, 0x7980795,
    0x79e079b, 0x7a407a1, 0x7aa07a7, 0x7af07ac,
    0x7b507b2, 0x7ba07b8, 0x7c007bd, 0x7c507c2,
    0x7ca07c8, 0x7cf07cd, 0x7d407d2, 0x7d907d7,
    0x7de07dc, 0x7e307e1, 0x7e807e5, 0x7ec07ea,
    0x7f107ef, 0x7f607f3, 0x7fa07f8, 0x7fe07fc,
};

static uint32_t asi_brightness_interpolate(uint32_t value,
                                           uint32_t minimum,
                                           uint32_t maximum,
                                           const uint32_t *table,
                                           size_t table_count)
{
    uint64_t scaled;
    size_t index;
    uint32_t fraction;
    uint64_t low;
    uint64_t high;

    scaled = (uint64_t)(table_count - 1u) *
             (uint64_t)(value - minimum) *
             ASI_BRIGHTNESS_INTERPOLATION_SCALE /
             (uint64_t)(maximum - minimum);
    index = (size_t)(scaled / ASI_BRIGHTNESS_INTERPOLATION_SCALE);
    if (index + 1u >= table_count)
        return table[table_count - 1u];
    fraction = (uint32_t)scaled &
               (ASI_BRIGHTNESS_INTERPOLATION_SCALE - 1u);
    low = table[index];
    high = table[index + 1u];
    return (uint32_t)(((uint64_t)fraction * high +
                       (uint64_t)(ASI_BRIGHTNESS_INTERPOLATION_SCALE -
                                  fraction) * low) /
                      ASI_BRIGHTNESS_INTERPOLATION_SCALE);
}

int asi_disp_brightness_percent_to_nits(uint32_t percent,
                                        uint32_t maximum_nits,
                                        uint32_t *out_nits)
{
    uint64_t span;

    if (out_nits == NULL)
        return ASI_DISP_BRIGHTNESS_ERR_ARGUMENT;
    if (percent > ASI_DISP_BRIGHTNESS_PERCENT_MAX ||
        maximum_nits < ASI_DISP_BRIGHTNESS_MIN_NITS ||
        maximum_nits >= ASI_DISP_BRIGHTNESS_DAC_MAX_NITS)
        return ASI_DISP_BRIGHTNESS_ERR_RANGE;
    span = maximum_nits - ASI_DISP_BRIGHTNESS_MIN_NITS;
    *out_nits = ASI_DISP_BRIGHTNESS_MIN_NITS +
                (uint32_t)((span * percent + 50u) / 100u);
    return ASI_DISP_BRIGHTNESS_OK;
}

int asi_disp_brightness_nits_to_percent(uint32_t nits,
                                        uint32_t maximum_nits,
                                        uint32_t *out_percent)
{
    uint64_t numerator;
    uint32_t span;

    if (out_percent == NULL)
        return ASI_DISP_BRIGHTNESS_ERR_ARGUMENT;
    if (maximum_nits < ASI_DISP_BRIGHTNESS_MIN_NITS ||
        maximum_nits >= ASI_DISP_BRIGHTNESS_DAC_MAX_NITS)
        return ASI_DISP_BRIGHTNESS_ERR_RANGE;
    if (nits <= ASI_DISP_BRIGHTNESS_MIN_NITS) {
        *out_percent = 0;
        return ASI_DISP_BRIGHTNESS_OK;
    }
    if (nits >= maximum_nits) {
        *out_percent = ASI_DISP_BRIGHTNESS_PERCENT_MAX;
        return ASI_DISP_BRIGHTNESS_OK;
    }
    span = maximum_nits - ASI_DISP_BRIGHTNESS_MIN_NITS;
    numerator = (uint64_t)(nits - ASI_DISP_BRIGHTNESS_MIN_NITS) * 100u;
    *out_percent = (uint32_t)((numerator + span / 2u) / span);
    return ASI_DISP_BRIGHTNESS_OK;
}

int asi_disp_brightness_nits_to_dac(uint32_t nits, uint32_t *out_dac)
{
    uint32_t value;

    if (out_dac == NULL)
        return ASI_DISP_BRIGHTNESS_ERR_ARGUMENT;
    if (nits <= 2u) {
        value = asi_brightness_part1[0];
    } else if (nits == 99u) {
        value = asi_brightness_part1[ASI_ARRAY_SIZE(asi_brightness_part1) - 1u];
    } else if (nits == 103u) {
        value = asi_brightness_part2[0];
    } else if (nits >= 510u) {
        value = asi_brightness_part2[
            ASI_ARRAY_SIZE(asi_brightness_part2) - 1u];
    } else if (nits < 99u) {
        value = asi_brightness_interpolate(
            nits, 2u, 99u, asi_brightness_part1,
            ASI_ARRAY_SIZE(asi_brightness_part1));
    } else if (nits > 103u) {
        value = asi_brightness_interpolate(
            nits, 103u, 510u, asi_brightness_part2,
            ASI_ARRAY_SIZE(asi_brightness_part2));
    } else {
        value = asi_brightness_interpolate(
            nits, 99u, 103u, asi_brightness_bridge,
            ASI_ARRAY_SIZE(asi_brightness_bridge));
    }
    *out_dac = value * 16u;
    return ASI_DISP_BRIGHTNESS_OK;
}

int asi_disp_brightness_percent_to_dac(uint32_t percent,
                                       uint32_t maximum_nits,
                                       uint32_t *out_nits,
                                       uint32_t *out_dac)
{
    int status;

    if (out_nits == NULL || out_dac == NULL)
        return ASI_DISP_BRIGHTNESS_ERR_ARGUMENT;
    status = asi_disp_brightness_percent_to_nits(
        percent, maximum_nits, out_nits);
    if (status != ASI_DISP_BRIGHTNESS_OK)
        return status;
    return asi_disp_brightness_nits_to_dac(*out_nits, out_dac);
}

int asi_disp_brightness_fill_levels(uint32_t buffer_size,
                                    uint8_t *out_level_count,
                                    uint8_t *out_levels)
{
    uint32_t index;

    if (out_level_count == NULL)
        return ASI_DISP_BRIGHTNESS_ERR_ARGUMENT;
    *out_level_count = (uint8_t)ASI_DISP_BRIGHTNESS_LEVEL_COUNT;
    if (out_levels == NULL)
        return ASI_DISP_BRIGHTNESS_ERR_ARGUMENT;
    if (buffer_size < ASI_DISP_BRIGHTNESS_LEVEL_COUNT)
        return ASI_DISP_BRIGHTNESS_ERR_RANGE;
    out_levels[0] = 100u; /* AC policy default */
    out_levels[1] = 40u;  /* DC policy default */
    for (index = 1; index <= 100u; index++)
        out_levels[index + 1u] = (uint8_t)index;
    return ASI_DISP_BRIGHTNESS_OK;
}
