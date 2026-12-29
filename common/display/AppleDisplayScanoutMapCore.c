/* SPDX-License-Identifier: MIT */
#include "AppleDisplayScanoutMapCore.h"

#include <string.h>

int asi_disp_scanout_unmap(
    struct ntasi_dart_handoff_runtime *dcp,
    struct ntasi_dart_handoff_runtime *disp,
    struct asi_disp_scanout_mapping *mapping)
{
    int failed = 0;

    if (dcp == NULL || disp == NULL || mapping == NULL ||
        mapping->length == 0 ||
        (mapping->dcp_owned == 0 && mapping->disp_owned == 0)) {
        return ASI_DISP_SCANOUT_MAP_ERR_ARGUMENT;
    }
    if (mapping->disp_owned != 0) {
        if (ntasi_dart_handoff_unmap(
                disp, mapping->iova, mapping->length) ==
            NTASI_DART_HANDOFF_OK) {
            mapping->disp_owned = 0;
        } else {
            failed = 1;
        }
    }
    if (mapping->dcp_owned != 0) {
        if (ntasi_dart_handoff_unmap(
                dcp, mapping->iova, mapping->length) ==
            NTASI_DART_HANDOFF_OK) {
            mapping->dcp_owned = 0;
        } else {
            failed = 1;
        }
    }
    mapping->ready = 0;
    mapping->release_pending = failed != 0 ? 1u : 0u;
    if (failed != 0) {
        return ASI_DISP_SCANOUT_MAP_ERR_RELEASE;
    }
    memset(mapping, 0, sizeof(*mapping));
    return ASI_DISP_SCANOUT_MAP_OK;
}

int asi_disp_scanout_map(
    struct ntasi_dart_handoff_runtime *dcp,
    struct ntasi_dart_handoff_runtime *disp,
    const uint64_t *physical_pages, size_t page_count,
    struct asi_disp_scanout_mapping *mapping)
{
    uint64_t iova;
    int status;

    if (dcp == NULL || disp == NULL || physical_pages == NULL ||
        page_count == 0 || mapping == NULL) {
        return ASI_DISP_SCANOUT_MAP_ERR_ARGUMENT;
    }
    if (mapping->dcp_owned != 0 || mapping->disp_owned != 0 ||
        mapping->ready != 0 || mapping->release_pending != 0) {
        return ASI_DISP_SCANOUT_MAP_ERR_STATE;
    }
    if (page_count > UINT64_MAX / NTASI_DART_PAGE_SIZE) {
        return ASI_DISP_SCANOUT_MAP_ERR_CAPACITY;
    }
    status = ntasi_dart_handoff_find_common_range(
        dcp, disp, page_count, &iova);
    if (status != NTASI_DART_HANDOFF_OK) {
        return status == NTASI_DART_HANDOFF_ERR_CAPACITY
                   ? ASI_DISP_SCANOUT_MAP_ERR_CAPACITY
                   : ASI_DISP_SCANOUT_MAP_ERR_STATE;
    }
    mapping->iova = iova;
    mapping->length = (uint64_t)page_count * NTASI_DART_PAGE_SIZE;
    status = ntasi_dart_handoff_map_pages_at(
        dcp, iova, physical_pages, page_count);
    if (status != NTASI_DART_HANDOFF_OK) {
        if (status == NTASI_DART_HANDOFF_ERR_INVALIDATE) {
            mapping->dcp_owned = 1;
            if (asi_disp_scanout_unmap(dcp, disp, mapping) !=
                ASI_DISP_SCANOUT_MAP_OK) {
                return ASI_DISP_SCANOUT_MAP_ERR_RELEASE;
            }
        } else {
            memset(mapping, 0, sizeof(*mapping));
        }
        return ASI_DISP_SCANOUT_MAP_ERR_DCP;
    }
    mapping->dcp_owned = 1;
    status = ntasi_dart_handoff_map_pages_at(
        disp, iova, physical_pages, page_count);
    if (status == NTASI_DART_HANDOFF_OK) {
        mapping->disp_owned = 1;
        mapping->ready = 1;
        return ASI_DISP_SCANOUT_MAP_OK;
    }
    if (status == NTASI_DART_HANDOFF_ERR_INVALIDATE) {
        mapping->disp_owned = 1;
    }
    if (asi_disp_scanout_unmap(dcp, disp, mapping) !=
        ASI_DISP_SCANOUT_MAP_OK) {
        return ASI_DISP_SCANOUT_MAP_ERR_RELEASE;
    }
    return ASI_DISP_SCANOUT_MAP_ERR_DISP;
}
