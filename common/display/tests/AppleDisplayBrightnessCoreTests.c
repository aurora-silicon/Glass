/* SPDX-License-Identifier: MIT */
#include "../AppleDisplayBrightnessCore.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static void check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

static void test_percentage_mapping(void)
{
    uint32_t nits = 0;
    uint32_t percent = 0;

    check(asi_disp_brightness_percent_to_nits(
              0, ASI_DISP_J414S_MAX_SDR_NITS, &nits) ==
              ASI_DISP_BRIGHTNESS_OK &&
              nits == 2,
          "zero percent is the minimum lit luminance");
    check(asi_disp_brightness_percent_to_nits(
              50, ASI_DISP_J414S_MAX_SDR_NITS, &nits) ==
              ASI_DISP_BRIGHTNESS_OK &&
              nits == 251,
          "50 percent rounds the 2..500-nit range exactly");
    check(asi_disp_brightness_percent_to_nits(
              100, ASI_DISP_J414S_MAX_SDR_NITS, &nits) ==
              ASI_DISP_BRIGHTNESS_OK &&
              nits == 500,
          "100 percent is Apple's 500-nit SDR maximum");
    check(asi_disp_brightness_nits_to_percent(
              ASI_DISP_BRIGHTNESS_DEFAULT_NITS,
              ASI_DISP_J414S_MAX_SDR_NITS, &percent) ==
              ASI_DISP_BRIGHTNESS_OK &&
              percent == 19,
          "inherited 99-nit default reports as 19 percent");
    check(asi_disp_brightness_percent_to_nits(
              101, ASI_DISP_J414S_MAX_SDR_NITS, &nits) ==
              ASI_DISP_BRIGHTNESS_ERR_RANGE,
          "percent above 100 rejected");
    check(asi_disp_brightness_percent_to_nits(0, 510, &nits) ==
              ASI_DISP_BRIGHTNESS_ERR_RANGE,
          "v1 cannot expose HDR/DAC endpoint as an SDR maximum");
    check(asi_disp_brightness_percent_to_nits(0, 500, NULL) ==
              ASI_DISP_BRIGHTNESS_ERR_ARGUMENT,
          "null percentage output rejected");
}

static void test_asahi_dac_curve(void)
{
    uint32_t dac = 0;
    uint32_t previous = 0;
    uint32_t nits;

    check(asi_disp_brightness_nits_to_dac(2, &dac) ==
              ASI_DISP_BRIGHTNESS_OK &&
              dac == 0,
          "2-nit lower endpoint");
    check(asi_disp_brightness_nits_to_dac(99, &dac) ==
              ASI_DISP_BRIGHTNESS_OK &&
              dac == ASI_DISP_BRIGHTNESS_DEFAULT_DAC,
          "99-nit inherited A408 value preserved byte-exactly");
    check(asi_disp_brightness_nits_to_dac(103, &dac) ==
              ASI_DISP_BRIGHTNESS_OK &&
              dac == UINT32_C(0x59D058F0),
          "103-nit second-curve endpoint");
    check(asi_disp_brightness_nits_to_dac(510, &dac) ==
              ASI_DISP_BRIGHTNESS_OK &&
              dac == UINT32_C(0x7FE07FC0),
          "510-nit endpoint retains the firmware DAC fixed-point nibble");

    for (nits = 0; nits <= ASI_DISP_BRIGHTNESS_DAC_MAX_NITS; nits++) {
        check(asi_disp_brightness_nits_to_dac(nits, &dac) ==
                  ASI_DISP_BRIGHTNESS_OK,
              "every DAC curve input converts");
        check(nits == 0 || dac >= previous,
              "DAC curve is monotonic across both tables and bridge");
        previous = dac;
    }
    check(asi_disp_brightness_nits_to_dac(99, NULL) ==
              ASI_DISP_BRIGHTNESS_ERR_ARGUMENT,
          "null DAC output rejected");
}

static void test_composed_conversion(void)
{
    uint32_t nits = 0;
    uint32_t dac = 0;

    check(asi_disp_brightness_percent_to_dac(
              100, ASI_DISP_J414S_MAX_SDR_NITS, &nits, &dac) ==
              ASI_DISP_BRIGHTNESS_OK,
          "100 percent composed conversion succeeds");
    check(nits == 500,
          "100 percent maps to the 500-nit SDR maximum");
    check(dac == UINT32_C(0x7F7D5F50),
          "100 percent maps through 500 nits to exact curve value");
    check(asi_disp_brightness_percent_to_dac(
              50, ASI_DISP_J414S_MAX_SDR_NITS, &nits, &dac) ==
              ASI_DISP_BRIGHTNESS_OK &&
              nits == 251 && dac != 0,
          "midpoint maps through both stages");
}

static void test_wddm_levels(void)
{
    uint8_t levels[ASI_DISP_BRIGHTNESS_LEVEL_COUNT];
    uint8_t count = 0;
    uint32_t index;

    check(asi_disp_brightness_fill_levels(sizeof(levels), &count, levels) ==
              ASI_DISP_BRIGHTNESS_OK,
          "WDDM v1 level table builds");
    check(count == ASI_DISP_BRIGHTNESS_LEVEL_COUNT,
          "level count includes two policy defaults plus 1..100");
    check(levels[0] == 100 && levels[1] == 40,
          "AC and DC policy defaults lead the level table");
    for (index = 1; index <= 100u; index++)
        check(levels[index + 1u] == index,
              "hardware levels enumerate every percentage monotonically");
    check(asi_disp_brightness_fill_levels(sizeof(levels) - 1u, &count,
                                           levels) ==
              ASI_DISP_BRIGHTNESS_ERR_RANGE &&
              count == ASI_DISP_BRIGHTNESS_LEVEL_COUNT,
          "short level buffer reports required count and fails closed");
    check(asi_disp_brightness_fill_levels(sizeof(levels), NULL, levels) ==
              ASI_DISP_BRIGHTNESS_ERR_ARGUMENT,
          "null level count rejected");
}

int main(void)
{
    test_percentage_mapping();
    test_asahi_dac_curve();
    test_composed_conversion();
    test_wddm_levels();
    puts("AppleDisplay brightness core tests passed");
    return 0;
}
