/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_DART_RUNTIME_CORE_H
#define NTASI_APPLE_DART_RUNTIME_CORE_H

#include "AppleDartCore.h"

#include <stddef.h>

#define NTASI_DART_TABLE_ENTRIES 2048u
#define NTASI_DART_L2_WINDOW_SIZE \
    ((uint64_t)NTASI_DART_TABLE_ENTRIES * NTASI_DART_PAGE_SIZE)
#define NTASI_DART_USED_BYTES (NTASI_DART_TABLE_ENTRIES / 8u)

/*
 * T6020 APCIE writes MSI data to IOVA 0xfffff000. DART uses 16-KiB pages, so
 * the dedicated identity mapping covers physical page 0xffffc000 and leaves
 * every neighboring entry in its separate 32-MiB L2 window invalid.
 */
#define NTASI_DART_MSI_DOORBELL_IOVA UINT64_C(0xfffff000)
#define NTASI_DART_MSI_PAGE_BASE UINT64_C(0xffffc000)
#define NTASI_DART_MSI_WINDOW_BASE UINT64_C(0xfe000000)
#define NTASI_DART_MSI_L1_INDEX 127u
#define NTASI_DART_MSI_L2_INDEX 2047u

enum ntasi_dart_runtime_status {
    NTASI_DART_RUNTIME_OK = 0,
    NTASI_DART_RUNTIME_ERR_ARGUMENT = -20,
    NTASI_DART_RUNTIME_ERR_ALIGN = -21,
    NTASI_DART_RUNTIME_ERR_RANGE = -22,
    NTASI_DART_RUNTIME_ERR_CAPACITY = -23,
    NTASI_DART_RUNTIME_ERR_STATE = -24,
    NTASI_DART_RUNTIME_ERR_LAYOUT = -25,
};

struct ntasi_dart_runtime {
    uint64_t *l1;
    uint64_t *l2;
    uint8_t *used;
    uint64_t iova_base;
    uint64_t l1_physical;
    uint64_t l2_physical;
    uint64_t *msi_l2;
    uint64_t msi_l2_physical;
    int msi_installed;
};

/*
 * Initialize one T8110 two-level mapping window. L1/L2 are caller-owned,
 * 16-KiB tables and used is a caller-owned 256-byte allocation bitmap.
 * One L2 maps a 32-MiB IOVA aperture, sufficient for the wireless control,
 * firmware, HCI, and packet-ring buffers while keeping the hardware handoff
 * deliberately bounded.
 */
int ntasi_dart_runtime_init(struct ntasi_dart_runtime *runtime,
                            uint64_t *l1, uint64_t *l2,
                            uint64_t l1_physical, uint64_t l2_physical,
                            uint64_t iova_base,
                            uint8_t *used);

int ntasi_dart_runtime_map(struct ntasi_dart_runtime *runtime,
                           uint64_t physical, uint64_t length,
                           uint64_t *iova);

int ntasi_dart_runtime_unmap(struct ntasi_dart_runtime *runtime,
                             uint64_t iova, uint64_t length);

/*
 * Add the dedicated T6020 PCIe MSI doorbell page to an initialized root table.
 * msi_l2 is a second caller-owned, 16-KiB table and must not virtually or
 * physically alias the root or wireless L2 table. The function publishes the
 * populated MSI L2 entry before its L1 pointer and never adds the page to the
 * wireless allocation bitmap.
 * The caller's domain-install barrier must make both tables visible before
 * enabling SID 1.
 */
int ntasi_dart_runtime_install_msi_doorbell(
    struct ntasi_dart_runtime *runtime,
    uint64_t *msi_l2,
    uint64_t msi_l2_physical);

/*
 * Validate the L1/MSI-L2/reserved-client-L2 first three 16-KiB pages of the
 * inherited J414s handoff carveout without changing them. The only nonzero
 * entries must be L1[127] -> the dedicated MSI L2 and MSI_L2[2047] ->
 * physical 0xffffc000. The third page (the future Windows-owned client L2)
 * must still be zero. This is the Windows adoption gate for m1n1's deny-all
 * domain; accepting merely-present ACPI resources is insufficient.
 *
 * `carveout_length` covers only these first three pages
 * (3 * NTASI_DART_PAGE_SIZE = 0xc000 bytes). The carveout's fourth page holds
 * the self-describing wireless-handoff-ABI-v2 descriptor (signature,
 * per-page CRCs, and the exact physical addresses this function's caller
 * must have already cross-checked) and is validated separately by
 * AppleDartWirelessHandoffCore's ntasi_dart_wireless_handoff_validate() --
 * that page is never all-zero on a live handoff, so it must not be checked
 * here.
 */
int ntasi_dart_runtime_validate_inherited_deny_all_for_params(
    const struct ntasi_dart_params *params,
    const uint64_t *carveout,
    size_t carveout_length,
    uint64_t carveout_physical);

int ntasi_dart_runtime_validate_inherited_deny_all(
    const uint64_t *carveout,
    size_t carveout_length,
    uint64_t carveout_physical);

#endif
