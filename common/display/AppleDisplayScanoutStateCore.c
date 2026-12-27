/* SPDX-License-Identifier: MIT */
#include "AppleDisplayScanoutStateCore.h"

#include <stddef.h>

void asi_disp_scanout_state_init(
    struct asi_disp_scanout_state *state)
{
    if (state != NULL) {
        state->active_handle = NULL;
        state->ownership_epoch = 1;
    }
}

int asi_disp_scanout_state_claim(
    struct asi_disp_scanout_state *state, uint64_t *surface_epoch)
{
    if (state == NULL || surface_epoch == NULL ||
        state->ownership_epoch == 0) {
        return ASI_DISP_SCANOUT_STATE_ERR_ARGUMENT;
    }
    *surface_epoch = state->ownership_epoch;
    return ASI_DISP_SCANOUT_STATE_OK;
}

int asi_disp_scanout_state_activate(
    struct asi_disp_scanout_state *state, void *handle,
    uint64_t *surface_epoch)
{
    if (handle == NULL ||
        asi_disp_scanout_state_claim(state, surface_epoch) !=
            ASI_DISP_SCANOUT_STATE_OK) {
        return ASI_DISP_SCANOUT_STATE_ERR_ARGUMENT;
    }
    state->active_handle = handle;
    return ASI_DISP_SCANOUT_STATE_OK;
}

void asi_disp_scanout_state_restore_inherited(
    struct asi_disp_scanout_state *state)
{
    if (state != NULL) {
        state->active_handle = NULL;
    }
}

void asi_disp_scanout_state_retire_all(
    struct asi_disp_scanout_state *state)
{
    if (state == NULL) {
        return;
    }
    state->active_handle = NULL;
    state->ownership_epoch++;
    if (state->ownership_epoch == 0) {
        state->ownership_epoch = 1;
    }
}

int asi_disp_scanout_state_can_unmap(
    const struct asi_disp_scanout_state *state, const void *handle,
    uint64_t surface_epoch)
{
    if (state == NULL || handle == NULL) {
        return ASI_DISP_SCANOUT_STATE_ERR_ARGUMENT;
    }
    if (state->active_handle == handle) {
        return ASI_DISP_SCANOUT_STATE_ERR_ACTIVE;
    }
    if (surface_epoch != 0 && surface_epoch == state->ownership_epoch) {
        return ASI_DISP_SCANOUT_STATE_ERR_RETIREMENT;
    }
    return ASI_DISP_SCANOUT_STATE_OK;
}
