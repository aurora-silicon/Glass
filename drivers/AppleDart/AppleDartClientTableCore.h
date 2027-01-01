/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_DART_CLIENT_TABLE_CORE_H
#define NTASI_APPLE_DART_CLIENT_TABLE_CORE_H

/*
 * The Windows-owned client L2 page table: the write path m1n1 deliberately
 * left empty for AppleDart.sys.
 *
 * drivers/AppleDart/DART_HANDOFF.md, "Region layout", reserves
 * the carveout's third 16-KiB page (offset 0x8000) for exactly this:
 *
 *   "Reserved for the Windows-owned client L2 table. m1n1 never writes this
 *    page; it must read as all-zero until AppleDart.sys itself later
 *    publishes real client mappings here (a separate, still-unimplemented
 *    write path -- AppleDart.sys remains read-only today)."
 *
 * This module is that write path, as pure arithmetic over caller-supplied
 * table pointers: no MMIO, no WDF, no TLB. AppleDartClientServer.c owns the
 * ordering, the barriers, and the single T8110 SID-1 TLB flush.
 *
 * ---------------------------------------------------------------------------
 * Why exactly one L2 table is sufficient, derived rather than assumed
 * ---------------------------------------------------------------------------
 *
 * With a 16-KiB granule (page_shift 14, per the handoff descriptor) a T8110
 * L2 table of 2048 8-byte entries spans 2048 * 16 KiB == 32 MiB, and the L1
 * index of an IOVA is therefore iova >> (14 + 11) == iova >> 25.
 *
 * The shared wireless window from AppleDartWirelessCore.h is:
 *   Wi-Fi      0x20000000 + 0x01800000  (24 MiB)
 *   Bluetooth  0x21800000 + 0x00800000  ( 8 MiB)
 * which is contiguous and totals exactly 0x02000000 == 32 MiB, spanning
 * 0x20000000..0x21ffffff. Both ends have the same L1 index:
 *   0x20000000 >> 25 == 16
 *   0x21ffffff >> 25 == 16   (because 17 * 0x2000000 == 0x22000000)
 * so the entire client window is covered by one L2 table hanging off L1[16],
 * and NTASI_DART_CLIENT_TABLE_L1_INDEX is a consequence of the window
 * geometry rather than an independent constant. The static assertions in the
 * .c file re-derive all of this at compile time so a change to either the
 * window or the granule breaks the build instead of silently mapping the
 * wrong L1 slot.
 *
 * L1[16] cannot collide with the MSI mapping m1n1 installed: that lives at
 * L1[127] (IOVA window 0xfe000000, 0xfe000000 >> 25 == 127).
 */

#include "AppleDartCore.h"

#include <stddef.h>
#include <stdint.h>

#define NTASI_DART_CLIENT_TABLE_ENTRIES 2048u
#define NTASI_DART_CLIENT_TABLE_IOVA_BASE UINT64_C(0x20000000)
#define NTASI_DART_CLIENT_TABLE_IOVA_LENGTH UINT64_C(0x02000000)
#define NTASI_DART_CLIENT_TABLE_L1_INDEX 16u

enum ntasi_dart_client_table_status {
    NTASI_DART_CLIENT_TABLE_OK = 0,
    NTASI_DART_CLIENT_TABLE_ERR_ARGUMENT = -80,
    NTASI_DART_CLIENT_TABLE_ERR_ALIGN = -81,
    NTASI_DART_CLIENT_TABLE_ERR_RANGE = -82,
    NTASI_DART_CLIENT_TABLE_ERR_OCCUPIED = -83,
    NTASI_DART_CLIENT_TABLE_ERR_NOT_MAPPED = -84,
    NTASI_DART_CLIENT_TABLE_ERR_DIRTY = -85,
};

/*
 * Build the L1 table-descriptor entry that points at the client L2 table.
 *
 * NOTE ON A DELIBERATE ASYMMETRY, verified against both primary sources:
 * m1n1's producer writes its L1 entry with the subpage-end field set --
 * `l1[WLAN_MSI_L1_INDEX] = wlan_encode_pte(WLAN_PT_MSI_L2_PHYS)` and
 * wlan_encode_pte() ORs in FIELD_PREP(SP_END, 0xfff)
 * (the sibling m1n1 fork, src/wireless_handoff.c) -- whereas Linux's
 * dart_install_table() writes `paddr_to_iopte(table) | APPLE_DART_PTE_VALID`
 * with no subpage bits (linux/drivers/iommu/io-pgtable-dart.c). Hardware
 * evidently ignores bits[51:40] in a non-leaf entry, since both
 * implementations work on T8110 silicon.
 *
 * This function follows m1n1, because m1n1 is the producer that already owns
 * the live L1 page on this exact platform and AppleDart.sys is adopting its
 * table: writing a second L1 entry in a different style than the first would
 * make the page self-inconsistent for no benefit. (The project's own
 * ntasi_dart_runtime_install_msi_doorbell() strips SP_END and therefore does
 * NOT match m1n1; it is unreachable from the WDF path, but the mismatch is
 * real and is pinned by a host test so it cannot quietly become live.)
 */
int ntasi_dart_client_table_l1_entry(uint64_t client_l2_physical,
                                     uint64_t *entry);

/* Generation-parameterized variant (supports T8020, T6000, T8110). */
int ntasi_dart_client_table_l1_entry_for_params(
    const struct ntasi_dart_params *params, uint64_t client_l2_physical,
    uint64_t *entry);

/*
 * Write leaf PTEs for [iova, iova+length) mapping to [physical, ...).
 *
 * Requires every target entry to be currently invalid: re-mapping a live IOVA
 * is refused (ERR_OCCUPIED) rather than silently overwritten, matching Linux's
 * "We require an unmap first" behaviour in dart_init_pte(). On any per-entry
 * encode failure the function rolls back every entry it already wrote, so a
 * failed publish never leaves a partial mapping visible to the device.
 *
 * `pte_extra_flags` is OR'd into each leaf PTE (the DART2 protection bits;
 * 0 means read+write, exactly as m1n1 maps).
 */
int ntasi_dart_client_table_publish(uint64_t *client_l2, uint64_t iova,
                                    uint64_t physical, uint64_t length,
                                    uint64_t pte_extra_flags);

/* Generation-parameterized publish (supports T8020, T6000, T8110). */
int ntasi_dart_client_table_publish_for_params(
    const struct ntasi_dart_params *params, uint64_t *client_l2, uint64_t iova,
    uint64_t physical, uint64_t length, uint64_t pte_extra_flags);

/*
 * Clear the leaf PTEs for [iova, iova+length). Requires every entry to be
 * currently valid (ERR_NOT_MAPPED otherwise) so a double-unmap is a loud
 * error rather than a no-op that would desynchronize the caller's accounting.
 */
int ntasi_dart_client_table_retract(uint64_t *client_l2, uint64_t iova,
                                    uint64_t length);

/*
 * Returns NTASI_DART_CLIENT_TABLE_OK when the whole client L2 page reads as
 * zero, i.e. the pristine state the handoff ABI requires before AppleDart.sys
 * publishes anything and the state it must restore on release. Used both as
 * an entry gate and as a release-time self-check.
 */
int ntasi_dart_client_table_is_pristine(const uint64_t *client_l2);

/* Number of currently-valid leaf entries; for release-time diagnostics. */
size_t ntasi_dart_client_table_live_entries(const uint64_t *client_l2);

/* Decode helpers used by the host tests to prove a published PTE really
 * points where it should, rather than trusting the encoder. */
int ntasi_dart_client_table_entry_index(uint64_t iova, size_t *index);

#endif
