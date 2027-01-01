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

/* Derive the target DCP refresh rate (16.16 fps) dynamically from the
 * firmware-advertised TimingModes payload for the active width x height.
 * When prefer_high_refresh is true and the panel advertises a ~120 Hz mode
 * (or higher native rate) for width x height, returns that target rate;
 * otherwise returns 60 Hz when advertised, or the highest valid native rate
 * for width x height (falling back to 60 << 16 on absent/unmatched payloads). */
uint32_t asi_dcp_target_fps_from_modes(
    const uint8_t *payload, size_t payload_size, uint32_t width,
    uint32_t height, bool prefer_high_refresh);

/* Legacy geometry-only fallback when no TimingModes payload is available.
 * Prefer asi_dcp_target_fps_from_modes() whenever firmware timing modes have
 * been queried. */
uint32_t asi_dcp_target_fps_16_16(uint32_t width, uint32_t height);

/* Match m1n1's valid / <=32bpp / bpp / lower-enum preference ordering and
 * preserve the complete raw firmware entry. */
int asi_dcp_iboot_select_color(
    const uint8_t *payload, size_t payload_size,
    uint8_t selected[ASI_DCP_COLOR_MODE_SIZE]);

#endif
