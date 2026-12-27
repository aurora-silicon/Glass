/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DCP_IBOOT_POLICY_CORE_H
#define ASI_APPLE_DCP_IBOOT_POLICY_CORE_H

#include "AppleDcpIbootCore.h"

/*
 * The J414s (M2 Pro 14-inch MacBook Pro) exposes a 3024x1964 ProMotion
 * timing.  DCP's timing selector accepts 16.16 fps, and selecting the 120 Hz
 * entry is a separate part of the workaround from the per-swap timestamps
 * carried by dcpep A408.
 */
#define ASI_DCP_J414S_WIDTH 3024u
#define ASI_DCP_J414S_HEIGHT 1964u
#define ASI_DCP_J414S_REFRESH_HZ 120u
#define ASI_DCP_J414S_TARGET_FPS (ASI_DCP_J414S_REFRESH_HZ << 16)

enum asi_dcp_iboot_policy_status {
    ASI_DCP_IBOOT_POLICY_OK = 0,
    ASI_DCP_IBOOT_POLICY_ERR_ARGUMENT = -170,
    ASI_DCP_IBOOT_POLICY_ERR_RANGE = -171,
    ASI_DCP_IBOOT_POLICY_ERR_NOT_FOUND = -172,
};

/* Select an exact-geometry valid timing nearest target_fps (16.16). The raw
 * firmware entry, including its opaque pad bytes, is copied unchanged and the
 * selected firmware rate is returned separately so the caller can distinguish
 * an exact fixed-rate selection from a merely-nearest candidate. */
int asi_dcp_iboot_select_timing(
    const uint8_t *payload, size_t payload_size, uint32_t width,
    uint32_t height, uint32_t target_fps,
    uint8_t selected[ASI_DCP_TIMING_MODE_SIZE], uint32_t *selected_fps);

/* Return the DCP target rate for the native J414s geometry, or the legacy
 * 60 Hz target for a non-J414s surface.  The fallback keeps this policy safe
 * for external/future display paths that reuse the selector. */
uint32_t asi_dcp_target_fps_16_16(uint32_t width, uint32_t height);

/* Match m1n1's valid / <=32bpp / bpp / lower-enum preference ordering and
 * preserve the complete raw firmware entry. */
int asi_dcp_iboot_select_color(
    const uint8_t *payload, size_t payload_size,
    uint8_t selected[ASI_DCP_COLOR_MODE_SIZE]);

#endif
