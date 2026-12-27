/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_SCANOUT_MAP_CORE_H
#define ASI_APPLE_DISPLAY_SCANOUT_MAP_CORE_H

#include "../../drivers/AppleDart/AppleDartHandoffCore.h"

enum asi_disp_scanout_map_status {
    ASI_DISP_SCANOUT_MAP_OK = 0,
    ASI_DISP_SCANOUT_MAP_ERR_ARGUMENT = -1,
    ASI_DISP_SCANOUT_MAP_ERR_STATE = -2,
    ASI_DISP_SCANOUT_MAP_ERR_CAPACITY = -3,
    ASI_DISP_SCANOUT_MAP_ERR_DCP = -4,
    ASI_DISP_SCANOUT_MAP_ERR_DISP = -5,
    ASI_DISP_SCANOUT_MAP_ERR_RELEASE = -6,
};

struct asi_disp_scanout_mapping {
    uint64_t iova;
    uint64_t length;
    uint8_t dcp_owned;
    uint8_t disp_owned;
    uint8_t ready;
    uint8_t release_pending;
};

/* Callers serialize both DART runtimes and retain physical_pages until this
 * mapping has no owned side, including after a failed map or unmap. */
int asi_disp_scanout_map(
    struct ntasi_dart_handoff_runtime *dcp,
    struct ntasi_dart_handoff_runtime *disp,
    const uint64_t *physical_pages, size_t page_count,
    struct asi_disp_scanout_mapping *mapping);

int asi_disp_scanout_unmap(
    struct ntasi_dart_handoff_runtime *dcp,
    struct ntasi_dart_handoff_runtime *disp,
    struct asi_disp_scanout_mapping *mapping);

#endif
