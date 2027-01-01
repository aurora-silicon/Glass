/* SPDX-License-Identifier: MIT */
#include "../AppleDcpIbootPolicyCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-dcp-iboot-policy: FAIL: %s\n", what);
        exit(1);
    }
}

int main(void)
{
    uint8_t payload[ASI_DCP_MODES_RESP_HDR_SIZE +
                    2u * ASI_DCP_TIMING_MODE_SIZE];
    uint8_t selected[ASI_DCP_TIMING_MODE_SIZE];
    uint32_t selected_fps = 0;

    memset(payload, 0, sizeof(payload));
    payload[0] = 2;
    (void)asi_dcp_timing_mode_pack(
        1, ASI_DCP_J414S_WIDTH, ASI_DCP_J414S_HEIGHT, 60u << 16,
        payload + ASI_DCP_MODES_RESP_HDR_SIZE);
    (void)asi_dcp_timing_mode_pack(
        1, ASI_DCP_J414S_WIDTH, ASI_DCP_J414S_HEIGHT,
        ASI_DCP_J414S_TARGET_FPS,
        payload + ASI_DCP_MODES_RESP_HDR_SIZE + ASI_DCP_TIMING_MODE_SIZE);

    check(asi_dcp_target_fps_16_16(ASI_DCP_J414S_WIDTH,
                                   ASI_DCP_J414S_HEIGHT) ==
              ASI_DCP_J414S_TARGET_FPS,
          "J414s target is 120 Hz");
    check(asi_dcp_target_fps_16_16(3456, 2234) == 120u << 16 &&
          asi_dcp_target_fps_16_16(3456, 2160) == 120u << 16,
          "16-inch native and notchless targets are 120 Hz");
    check(asi_dcp_target_fps_16_16(1920, 1080) == 60u << 16 &&
          asi_dcp_target_fps_16_16(3456, 1964) == 60u << 16,
          "unsupported geometries remain at 60 Hz");
    check(asi_dcp_iboot_select_timing(
              payload, sizeof(payload), ASI_DCP_J414S_WIDTH,
              ASI_DCP_J414S_HEIGHT, ASI_DCP_J414S_TARGET_FPS, selected,
              &selected_fps) ==
              ASI_DCP_IBOOT_POLICY_OK,
          "120 Hz timing selected");
    check(selected_fps == ASI_DCP_J414S_TARGET_FPS,
          "selected timing reports exact 120 Hz firmware rate");
    check(memcmp(selected,
                 payload + ASI_DCP_MODES_RESP_HDR_SIZE +
                     ASI_DCP_TIMING_MODE_SIZE,
                 ASI_DCP_TIMING_MODE_SIZE) == 0,
          "selected entry is the 120 Hz entry");
    check(asi_dcp_iboot_select_timing(
              payload, sizeof(payload), ASI_DCP_J414S_WIDTH,
              ASI_DCP_J414S_HEIGHT, ASI_DCP_J414S_TARGET_FPS, selected,
              NULL) == ASI_DCP_IBOOT_POLICY_ERR_ARGUMENT,
          "selected firmware rate is required");

    /* Dynamic target FPS derivation from advertised TimingModes across MBP,
     * iMac 4.5K (4480x2520), Studio/4K, and fixed-60 Hz Air panels. */
    {
        uint8_t multi[ASI_DCP_MODES_RESP_HDR_SIZE +
                      6u * ASI_DCP_TIMING_MODE_SIZE];
        memset(multi, 0, sizeof(multi));
        multi[0] = 6u;
        (void)asi_dcp_timing_mode_pack(
            1, 3024u, 1964u, 60u << 16,
            multi + ASI_DCP_MODES_RESP_HDR_SIZE + 0u * ASI_DCP_TIMING_MODE_SIZE);
        (void)asi_dcp_timing_mode_pack(
            1, 3024u, 1964u, (120u << 16) + 0x1fu,
            multi + ASI_DCP_MODES_RESP_HDR_SIZE + 1u * ASI_DCP_TIMING_MODE_SIZE);
        (void)asi_dcp_timing_mode_pack(
            1, 4480u, 2520u, 60u << 16,
            multi + ASI_DCP_MODES_RESP_HDR_SIZE + 2u * ASI_DCP_TIMING_MODE_SIZE);
        (void)asi_dcp_timing_mode_pack(
            1, 3840u, 2160u, 60u << 16,
            multi + ASI_DCP_MODES_RESP_HDR_SIZE + 3u * ASI_DCP_TIMING_MODE_SIZE);
        (void)asi_dcp_timing_mode_pack(
            1, 3840u, 2160u, 120u << 16,
            multi + ASI_DCP_MODES_RESP_HDR_SIZE + 4u * ASI_DCP_TIMING_MODE_SIZE);
        (void)asi_dcp_timing_mode_pack(
            1, 2560u, 1664u, 60u << 16,
            multi + ASI_DCP_MODES_RESP_HDR_SIZE + 5u * ASI_DCP_TIMING_MODE_SIZE);

        check(asi_dcp_target_fps_from_modes(multi, sizeof(multi), 3024u, 1964u,
                                            true) == (120u << 16),
              "14-inch MBP selects advertised 120 Hz ProMotion");
        check(asi_dcp_target_fps_from_modes(multi, sizeof(multi), 3024u, 1964u,
                                            false) == (60u << 16),
              "14-inch MBP honors 60 Hz when high refresh disabled");
        check(asi_dcp_target_fps_from_modes(multi, sizeof(multi), 4480u, 2520u,
                                            true) == (60u << 16),
              "iMac 4.5K 60 Hz-only derives 60 Hz dynamically");
        check(asi_dcp_target_fps_from_modes(multi, sizeof(multi), 3840u, 2160u,
                                            true) == (120u << 16),
              "4K 120 Hz panel derives 120 Hz dynamically without literal match");
        check(asi_dcp_target_fps_from_modes(multi, sizeof(multi), 3840u, 2160u,
                                            false) == (60u << 16),
              "4K panel stays at 60 Hz when high refresh disabled");
        check(asi_dcp_target_fps_from_modes(multi, sizeof(multi), 2560u, 1664u,
                                            true) == (60u << 16),
              "60 Hz Air panel derives 60 Hz dynamically");
        check(asi_dcp_target_fps_from_modes(NULL, 0u, 3024u, 1964u, true) ==
                  (60u << 16),
              "NULL payload fails safe to 60 Hz");
        check(asi_dcp_target_fps_from_modes(multi, sizeof(multi), 0u, 1964u,
                                            true) == (60u << 16),
              "zero width fails safe to 60 Hz");
    }

    printf("apple-dcp-iboot-policy: J414s 120 Hz and dynamic selection passed\n");
    return 0;
}
