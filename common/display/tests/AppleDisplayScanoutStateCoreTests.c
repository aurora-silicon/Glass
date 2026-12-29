/* SPDX-License-Identifier: MIT */
#include "../AppleDisplayScanoutStateCore.h"

#include <stdio.h>
#include <stdlib.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-display-scanout-state: FAIL: %s\n", what);
        exit(1);
    }
}

int main(void)
{
    struct asi_disp_scanout_state state;
    int first = 0;
    int second = 0;
    uint64_t first_epoch = 0;
    uint64_t second_epoch = 0;

    asi_disp_scanout_state_init(&state);
    check(asi_disp_scanout_state_can_unmap(&state, &first, first_epoch) ==
              ASI_DISP_SCANOUT_STATE_OK,
          "inherited surface permits mapped-surface release");
    check(asi_disp_scanout_state_claim(&state, &first_epoch) ==
              ASI_DISP_SCANOUT_STATE_OK,
          "attempted publication claims the current ownership epoch");
    check(state.active_handle == NULL &&
              asi_disp_scanout_state_can_unmap(
                  &state, &first, first_epoch) ==
                  ASI_DISP_SCANOUT_STATE_ERR_RETIREMENT,
          "ambiguous publication is pinned without becoming active");
    check(asi_disp_scanout_state_activate(
              &state, &first, &first_epoch) ==
              ASI_DISP_SCANOUT_STATE_OK,
          "activate external surface");
    check(asi_disp_scanout_state_can_unmap(
              &state, &first, first_epoch) ==
              ASI_DISP_SCANOUT_STATE_ERR_ACTIVE,
          "active external surface cannot be unmapped");
    check(asi_disp_scanout_state_activate(
              &state, &second, &second_epoch) ==
              ASI_DISP_SCANOUT_STATE_OK,
          "switch to second external surface");
    check(asi_disp_scanout_state_can_unmap(
              &state, &first, first_epoch) ==
              ASI_DISP_SCANOUT_STATE_ERR_RETIREMENT,
          "switched-away surface awaits a retirement barrier");
    check(asi_disp_scanout_state_can_unmap(
              &state, &second, second_epoch) ==
              ASI_DISP_SCANOUT_STATE_ERR_ACTIVE,
          "second surface is active");
    check(asi_disp_scanout_state_can_unmap(&state, &first, 0) ==
              ASI_DISP_SCANOUT_STATE_OK,
          "never-presented surface remains releasable");
    asi_disp_scanout_state_restore_inherited(&state);
    check(asi_disp_scanout_state_can_unmap(
              &state, &second, second_epoch) ==
              ASI_DISP_SCANOUT_STATE_ERR_RETIREMENT,
          "restore alone is not scanout completion");
    asi_disp_scanout_state_retire_all(&state);
    check(asi_disp_scanout_state_can_unmap(
              &state, &first, first_epoch) ==
              ASI_DISP_SCANOUT_STATE_OK &&
              asi_disp_scanout_state_can_unmap(
                  &state, &second, second_epoch) ==
              ASI_DISP_SCANOUT_STATE_OK,
          "power-off/quiesce epoch retires all old surfaces");
    check(asi_disp_scanout_state_activate(
              &state, NULL, &first_epoch) ==
              ASI_DISP_SCANOUT_STATE_ERR_ARGUMENT,
          "NULL cannot represent an external surface");
    puts("apple-display-scanout-state: lifecycle policy passed");
    return 0;
}
