/* SPDX-License-Identifier: MIT */
#include "AppleDartClientTableCore.h"

#include "AppleDartRuntimeCore.h"
#include "AppleDartWirelessCore.h"

#include <string.h>

/*
 * Re-derive every geometric constant at compile time instead of trusting the
 * three headers that each state part of it. If the wireless window, the DART
 * granule, or the table width ever changes, this fails the build.
 */
_Static_assert(NTASI_DART_CLIENT_TABLE_ENTRIES == NTASI_DART_TABLE_ENTRIES,
               "client L2 width must match the DART runtime table width");
_Static_assert(NTASI_DART_CLIENT_TABLE_IOVA_BASE ==
                   NTASI_DART_WIRELESS_IOVA_BASE,
               "client table base must be the wireless window base");
_Static_assert(NTASI_DART_CLIENT_TABLE_IOVA_LENGTH ==
                   (uint64_t)NTASI_DART_CLIENT_TABLE_ENTRIES *
                       NTASI_DART_PAGE_SIZE,
               "one L2 table must span exactly the client IOVA window");
_Static_assert(NTASI_DART_WIRELESS_WIFI_BASE == NTASI_DART_CLIENT_TABLE_IOVA_BASE,
               "Wi-Fi partition must start at the client window base");
_Static_assert(NTASI_DART_WIRELESS_WIFI_BASE + NTASI_DART_WIRELESS_WIFI_LENGTH ==
                   NTASI_DART_WIRELESS_BLUETOOTH_BASE,
               "the two wireless partitions must be contiguous");
_Static_assert(NTASI_DART_WIRELESS_BLUETOOTH_BASE +
                       NTASI_DART_WIRELESS_BLUETOOTH_LENGTH ==
                   NTASI_DART_CLIENT_TABLE_IOVA_BASE +
                       NTASI_DART_CLIENT_TABLE_IOVA_LENGTH,
               "the two wireless partitions must exactly fill one L2 table");
/* The L1 index is a consequence of the window base, not an independent fact. */
_Static_assert((NTASI_DART_CLIENT_TABLE_IOVA_BASE >> 25) ==
                   NTASI_DART_CLIENT_TABLE_L1_INDEX,
               "client L1 index must equal iova_base >> 25");
_Static_assert(((NTASI_DART_CLIENT_TABLE_IOVA_BASE +
                 NTASI_DART_CLIENT_TABLE_IOVA_LENGTH - 1u) >> 25) ==
                   NTASI_DART_CLIENT_TABLE_L1_INDEX,
               "the whole client window must live under one L1 entry");
_Static_assert(NTASI_DART_CLIENT_TABLE_L1_INDEX != NTASI_DART_MSI_L1_INDEX,
               "client L1 index must not collide with m1n1's MSI L1 entry");
_Static_assert(NTASI_DART_PTE_OFFSET_SHIFT == 14u &&
                   NTASI_DART_PAGE_SIZE == 0x4000u,
               "DART granule must be the 16 KiB the handoff descriptor names");

int ntasi_dart_client_table_l1_entry_for_params(
    const struct ntasi_dart_params *params, uint64_t client_l2_physical,
    uint64_t *entry)
{
    uint64_t encoded;
    int status;

    if (params == NULL || entry == NULL)
        return NTASI_DART_CLIENT_TABLE_ERR_ARGUMENT;
    if ((client_l2_physical & (NTASI_DART_PAGE_SIZE - 1u)) != 0u)
        return NTASI_DART_CLIENT_TABLE_ERR_ALIGN;

    status = ntasi_dart_pte_encode(params, client_l2_physical, 0, &encoded);
    if (status != NTASI_DART_OK)
        return status == NTASI_DART_ERR_ALIGN
                   ? NTASI_DART_CLIENT_TABLE_ERR_ALIGN
                   : NTASI_DART_CLIENT_TABLE_ERR_RANGE;
    /* Preserve m1n1's wlan_encode_pte (SP_END | OFFSET | VALID) for T8110
     * J414s handoff parity; for T8020/T6000/Gen3 strip leaf-only flags
     * (specifically T8020 DISABLE_SP bit 1) so L1 table PTEs carry VALID only. */
    if (params != &ntasi_dart_params_t8110)
        encoded = (encoded & params->offset_mask) | NTASI_DART_PTE_VALID;
    *entry = encoded;
    return NTASI_DART_CLIENT_TABLE_OK;
}

int ntasi_dart_client_table_l1_entry(uint64_t client_l2_physical,
                                     uint64_t *entry)
{
    return ntasi_dart_client_table_l1_entry_for_params(
        &ntasi_dart_params_t8110, client_l2_physical, entry);
}

int ntasi_dart_client_table_entry_index(uint64_t iova, size_t *index)
{
    uint64_t offset;

    if (index == NULL)
        return NTASI_DART_CLIENT_TABLE_ERR_ARGUMENT;
    if ((iova & (NTASI_DART_PAGE_SIZE - 1u)) != 0u)
        return NTASI_DART_CLIENT_TABLE_ERR_ALIGN;
    if (iova < NTASI_DART_CLIENT_TABLE_IOVA_BASE)
        return NTASI_DART_CLIENT_TABLE_ERR_RANGE;
    offset = iova - NTASI_DART_CLIENT_TABLE_IOVA_BASE;
    if (offset >= NTASI_DART_CLIENT_TABLE_IOVA_LENGTH)
        return NTASI_DART_CLIENT_TABLE_ERR_RANGE;
    *index = (size_t)(offset >> NTASI_DART_PTE_OFFSET_SHIFT);
    return NTASI_DART_CLIENT_TABLE_OK;
}

/*
 * Common range check for publish/retract: resolves the first entry index and
 * page count, refusing anything unaligned, empty, wrapping, or crossing out of
 * the single client L2 table.
 */
static int resolve_range(uint64_t iova, uint64_t length, size_t *first,
                         size_t *pages)
{
    uint64_t page_count;
    int status;

    if (first == NULL || pages == NULL)
        return NTASI_DART_CLIENT_TABLE_ERR_ARGUMENT;
    if (length == 0u)
        return NTASI_DART_CLIENT_TABLE_ERR_ARGUMENT;
    if ((length & (NTASI_DART_PAGE_SIZE - 1u)) != 0u)
        return NTASI_DART_CLIENT_TABLE_ERR_ALIGN;
    status = ntasi_dart_client_table_entry_index(iova, first);
    if (status != NTASI_DART_CLIENT_TABLE_OK)
        return status;
    page_count = length >> NTASI_DART_PTE_OFFSET_SHIFT;
    if (page_count > (uint64_t)NTASI_DART_CLIENT_TABLE_ENTRIES - *first)
        return NTASI_DART_CLIENT_TABLE_ERR_RANGE;
    *pages = (size_t)page_count;
    return NTASI_DART_CLIENT_TABLE_OK;
}

int ntasi_dart_client_table_publish_for_params(
    const struct ntasi_dart_params *params, uint64_t *client_l2, uint64_t iova,
    uint64_t physical, uint64_t length, uint64_t pte_extra_flags)
{
    size_t first = 0u;
    size_t pages = 0u;
    size_t index;
    int status;

    if (params == NULL || client_l2 == NULL)
        return NTASI_DART_CLIENT_TABLE_ERR_ARGUMENT;
    if ((physical & (NTASI_DART_PAGE_SIZE - 1u)) != 0u)
        return NTASI_DART_CLIENT_TABLE_ERR_ALIGN;
    status = resolve_range(iova, length, &first, &pages);
    if (status != NTASI_DART_CLIENT_TABLE_OK)
        return status;

    /* Refuse to overwrite a live mapping (Linux: "We require an unmap
     * first"). Checked for the whole range before a single write, so a
     * rejected publish changes nothing at all. */
    for (index = 0u; index < pages; index++) {
        if (ntasi_dart_pte_is_valid(client_l2[first + index]))
            return NTASI_DART_CLIENT_TABLE_ERR_OCCUPIED;
    }

    for (index = 0u; index < pages; index++) {
        uint64_t pte = 0u;

        status = ntasi_dart_pte_encode(
            params,
            physical + (uint64_t)index * NTASI_DART_PAGE_SIZE,
            pte_extra_flags, &pte);
        if (status != NTASI_DART_OK) {
            /* Roll back everything already written: a partial publish must
             * never be visible to the device. */
            while (index != 0u) {
                index--;
                client_l2[first + index] = 0u;
            }
            return status == NTASI_DART_ERR_ALIGN
                       ? NTASI_DART_CLIENT_TABLE_ERR_ALIGN
                       : NTASI_DART_CLIENT_TABLE_ERR_RANGE;
        }
        client_l2[first + index] = pte;
    }
    return NTASI_DART_CLIENT_TABLE_OK;
}

int ntasi_dart_client_table_publish(uint64_t *client_l2, uint64_t iova,
                                    uint64_t physical, uint64_t length,
                                    uint64_t pte_extra_flags)
{
    return ntasi_dart_client_table_publish_for_params(
        &ntasi_dart_params_t8110, client_l2, iova, physical, length,
        pte_extra_flags);
}

int ntasi_dart_client_table_retract(uint64_t *client_l2, uint64_t iova,
                                    uint64_t length)
{
    size_t first = 0u;
    size_t pages = 0u;
    size_t index;
    int status;

    if (client_l2 == NULL)
        return NTASI_DART_CLIENT_TABLE_ERR_ARGUMENT;
    status = resolve_range(iova, length, &first, &pages);
    if (status != NTASI_DART_CLIENT_TABLE_OK)
        return status;

    for (index = 0u; index < pages; index++) {
        if (!ntasi_dart_pte_is_valid(client_l2[first + index]))
            return NTASI_DART_CLIENT_TABLE_ERR_NOT_MAPPED;
    }
    for (index = 0u; index < pages; index++)
        client_l2[first + index] = 0u;
    return NTASI_DART_CLIENT_TABLE_OK;
}

int ntasi_dart_client_table_is_pristine(const uint64_t *client_l2)
{
    size_t index;

    if (client_l2 == NULL)
        return NTASI_DART_CLIENT_TABLE_ERR_ARGUMENT;
    for (index = 0u; index < NTASI_DART_CLIENT_TABLE_ENTRIES; index++) {
        if (client_l2[index] != 0u)
            return NTASI_DART_CLIENT_TABLE_ERR_DIRTY;
    }
    return NTASI_DART_CLIENT_TABLE_OK;
}

size_t ntasi_dart_client_table_live_entries(const uint64_t *client_l2)
{
    size_t index;
    size_t live = 0u;

    if (client_l2 == NULL)
        return 0u;
    for (index = 0u; index < NTASI_DART_CLIENT_TABLE_ENTRIES; index++) {
        if (ntasi_dart_pte_is_valid(client_l2[index]))
            live++;
    }
    return live;
}
