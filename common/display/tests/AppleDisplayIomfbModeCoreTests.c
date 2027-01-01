/* SPDX-License-Identifier: MIT */
#include "../AppleDisplayIomfbModeCore.h"
#include "../AppleDisplayModeCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

static struct asi_dcp_iomfb_timing_mode mode(uint32_t rate,
                                              uint8_t timestamps,
                                              uint32_t timing_id,
                                              uint32_t color_id)
{
    struct asi_dcp_iomfb_timing_mode result;

    memset(&result, 0, sizeof(result));
    result.timing_mode_id = timing_id;
    result.color_mode_id = color_id;
    result.h_active = ASI_DISP_J414S_WIDTH;
    result.h_total = ASI_DISP_J414S_WIDTH + 80u;
    result.h_front_porch = 24u;
    result.h_sync_width = 32u;
    result.v_active = ASI_DISP_J414S_HEIGHT;
    result.v_total = ASI_DISP_J414S_HEIGHT + 24u;
    result.v_front_porch = 3u;
    result.v_sync_width = 6u;
    result.precise_sync_rate = rate;
    result.use_swap_timestamps = timestamps;
    result.valid = 1u;
    return result;
}

static void test_exact_gate(void)
{
    struct asi_dcp_iomfb_timing_catalog catalog;
    struct asi_dcp_iomfb_timing_mode selected;

    memset(&catalog, 0, sizeof(catalog));
    catalog.hz60 = mode((60u << 16) + 7u, 0u, 0x601u, 0x604u);
    catalog.hz120 = mode((120u << 16) + 31u, 1u, 0x120u, 0x124u);
    catalog.complete = 1u;
    memset(&selected, 0, sizeof(selected));
    check(asi_disp_iomfb_mode_select(
              &catalog, false, ASI_DISP_J414S_WIDTH,
              ASI_DISP_J414S_HEIGHT, &selected) ==
              ASI_DISP_IOMFB_MODE_OK &&
              selected.timing_mode_id == 0x601u &&
              selected.color_mode_id == 0x604u &&
              selected.use_swap_timestamps == 0u,
          "false selects the exact 60 Hz catalog pair");
    check(asi_disp_iomfb_mode_select(
              &catalog, true, ASI_DISP_J414S_WIDTH,
              ASI_DISP_J414S_HEIGHT, &selected) ==
              ASI_DISP_IOMFB_MODE_OK &&
              selected.timing_mode_id == 0x120u &&
              selected.color_mode_id == 0x124u &&
              selected.use_swap_timestamps == 1u,
          "true selects the exact 120 Hz catalog pair");
    catalog.hz120.h_active = 3456u;
    catalog.hz120.h_total = 3536u;
    catalog.hz120.v_active = 2234u;
    catalog.hz120.v_total = 2258u;
    check(asi_disp_iomfb_mode_select(&catalog, true, 3456, 2234, &selected) ==
              ASI_DISP_IOMFB_MODE_OK &&
          asi_disp_iomfb_mode_select(&catalog, true, 3456, 2160, &selected) ==
              ASI_DISP_IOMFB_MODE_ERR_RANGE,
          "16-inch native timing cannot be substituted for a cropped raster");
    catalog.hz120.v_active = 2160u;
    catalog.hz120.v_total = 2184u;
    check(asi_disp_iomfb_mode_select(&catalog, true, 3456, 2160, &selected) ==
              ASI_DISP_IOMFB_MODE_OK && selected.use_swap_timestamps,
          "16-inch cropped timing supports timestamped 120 Hz");
}

static void test_fail_closed(void)
{
    struct asi_dcp_iomfb_timing_catalog catalog;
    struct asi_dcp_iomfb_timing_mode selected;
    struct asi_dcp_iomfb_timing_mode sentinel;

    memset(&catalog, 0, sizeof(catalog));
    catalog.hz60 = mode(60u << 16, 0u, 0x601u, 0x604u);
    catalog.hz120 = mode(120u << 16, 1u, 0x120u, 0x124u);
    memset(&sentinel, 0xa5, sizeof(sentinel));
    selected = sentinel;
    catalog.hz120.valid = 0u;
    check(asi_disp_iomfb_mode_select(
              &catalog, true, ASI_DISP_J414S_WIDTH,
              ASI_DISP_J414S_HEIGHT, &selected) ==
              ASI_DISP_IOMFB_MODE_ERR_NOT_FOUND &&
              memcmp(&selected, &sentinel, sizeof(selected)) == 0,
          "missing requested rate leaves output untouched");
    catalog.hz120.valid = 1u;
    catalog.hz120.use_swap_timestamps = 0u;
    check(asi_disp_iomfb_mode_select(
              &catalog, true, ASI_DISP_J414S_WIDTH,
              ASI_DISP_J414S_HEIGHT, &selected) ==
              ASI_DISP_IOMFB_MODE_ERR_RANGE,
          "120 Hz without timestamp swaps is rejected");
    catalog.hz120.use_swap_timestamps = 1u;
    catalog.hz120.precise_sync_rate = 90u << 16;
    check(asi_disp_iomfb_mode_select(
              &catalog, true, ASI_DISP_J414S_WIDTH,
              ASI_DISP_J414S_HEIGHT, &selected) ==
              ASI_DISP_IOMFB_MODE_ERR_RANGE,
          "wrong fixed rate is rejected");
    catalog.hz120.precise_sync_rate = 120u << 16;
    catalog.hz120.h_active--;
    check(asi_disp_iomfb_mode_select(
              &catalog, true, ASI_DISP_J414S_WIDTH,
              ASI_DISP_J414S_HEIGHT, &selected) ==
              ASI_DISP_IOMFB_MODE_ERR_RANGE,
          "wrong panel geometry is rejected");
    check(asi_disp_iomfb_mode_select(
              &catalog, false, ASI_DISP_J414S_WIDTH + 1u,
              ASI_DISP_J414S_HEIGHT, &selected) ==
              ASI_DISP_IOMFB_MODE_ERR_RANGE,
          "non-J414s configured surface is rejected");
    check(asi_disp_iomfb_mode_select(NULL, false, ASI_DISP_J414S_WIDTH,
                                      ASI_DISP_J414S_HEIGHT, &selected) ==
              ASI_DISP_IOMFB_MODE_ERR_ARGUMENT,
          "null catalog is rejected");
}

static void test_dynamic_panel_geometries(void)
{
    struct asi_dcp_iomfb_timing_catalog catalog;
    struct asi_dcp_iomfb_timing_mode selected;

    /* iMac 4.5K (4480x2520 @ 60 Hz) */
    memset(&catalog, 0, sizeof(catalog));
    catalog.hz60 = mode(60u << 16, 0u, 0x450u, 0x454u);
    catalog.hz60.h_active = 4480u;
    catalog.hz60.h_total = 4560u;
    catalog.hz60.v_active = 2520u;
    catalog.hz60.v_total = 2560u;
    memset(&selected, 0, sizeof(selected));
    check(asi_disp_iomfb_mode_select(&catalog, false, 4480u, 2520u,
                                     &selected) == ASI_DISP_IOMFB_MODE_OK &&
              selected.timing_mode_id == 0x450u &&
              selected.h_active == 4480u && selected.v_active == 2520u &&
              selected.use_swap_timestamps == 0u,
          "iMac 4.5K 4480x2520 @ 60 Hz selects cleanly");

    /* Studio / 4K external 3840x2160 @ 120 Hz ProMotion-class timing */
    memset(&catalog, 0, sizeof(catalog));
    catalog.hz120 = mode(120u << 16, 1u, 0x4c0u, 0x4c4u);
    catalog.hz120.h_active = 3840u;
    catalog.hz120.h_total = 3920u;
    catalog.hz120.v_active = 2160u;
    catalog.hz120.v_total = 2200u;
    memset(&selected, 0, sizeof(selected));
    check(asi_disp_iomfb_mode_select(&catalog, true, 3840u, 2160u,
                                     &selected) == ASI_DISP_IOMFB_MODE_OK &&
              selected.timing_mode_id == 0x4c0u &&
              selected.use_swap_timestamps == 1u,
          "3840x2160 @ 120 Hz selects cleanly");

    /* Zero configured dimensions still fail closed. */
    check(asi_disp_iomfb_mode_select(&catalog, true, 0u, 2160u, &selected) ==
              ASI_DISP_IOMFB_MODE_ERR_RANGE,
          "zero width fails closed");
    check(asi_disp_iomfb_mode_select(&catalog, true, 3840u, 0u, &selected) ==
              ASI_DISP_IOMFB_MODE_ERR_RANGE,
          "zero height fails closed");
}

int main(void)
{
    test_exact_gate();
    test_fail_closed();
    test_dynamic_panel_geometries();
    puts("AppleDisplayIomfbModeCoreTests: PASS");
    return 0;
}
