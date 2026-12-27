/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_SCANOUT_STATE_CORE_H
#define ASI_APPLE_DISPLAY_SCANOUT_STATE_CORE_H

#include <stdint.h>

enum asi_disp_scanout_state_status {
    ASI_DISP_SCANOUT_STATE_OK = 0,
    ASI_DISP_SCANOUT_STATE_ERR_ARGUMENT = -1,
    ASI_DISP_SCANOUT_STATE_ERR_ACTIVE = -2,
    ASI_DISP_SCANOUT_STATE_ERR_RETIREMENT = -3,
};

struct asi_disp_scanout_state {
    void *active_handle;
    uint64_t ownership_epoch;
};

void asi_disp_scanout_state_init(
    struct asi_disp_scanout_state *state);
int asi_disp_scanout_state_claim(
    struct asi_disp_scanout_state *state, uint64_t *surface_epoch);
int asi_disp_scanout_state_activate(
    struct asi_disp_scanout_state *state, void *handle,
    uint64_t *surface_epoch);
void asi_disp_scanout_state_restore_inherited(
    struct asi_disp_scanout_state *state);
void asi_disp_scanout_state_retire_all(
    struct asi_disp_scanout_state *state);
int asi_disp_scanout_state_can_unmap(
    const struct asi_disp_scanout_state *state, const void *handle,
    uint64_t surface_epoch);

#endif
