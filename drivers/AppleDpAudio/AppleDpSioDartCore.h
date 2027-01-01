/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DP_SIO_DART_CORE_H
#define ASI_APPLE_DP_SIO_DART_CORE_H

/*
 * Portable multi-generation DART core for AppleDpAudio's SIO-DMA backend.
 *
 * Pure C11, zero WDK dependencies. Dispatches register layout, page granule,
 * page-table levels, PTE/TTBR encoding, stream enable/disable, TLB flush, and
 * error register offsets from ADT `compatible` + live hardware `PARAMS1-4`
 * via common/dart/AppleDartCommon.h:
 *   - dart,t8020 (M1 / T8103): 4 KiB or 16 KiB, 36-bit PA, 4 TTBRs, DART1 PTE,
 *     RMW ENABLED_STREAMS (0xfc) preserving sibling streams (e.g. SID 2 / MCA0).
 *   - dart,t6000 (M1 Pro/Max/Ultra): 16 KiB, 42-bit PA, 4 TTBRs, DART2 PTE,
 *     dual-bank reg[0..1] programmed/flushed/uninstalled in lockstep with RMW.
 *   - dart,t8110 (M2/M3/M4): 16 KiB, 3-level (va<=36, TCR=0x1) or 4-level
 *     (va>36, TCR=0x9), v1 (0x100|sid) or v2.2+/v2.4 (0x8100|sid), W1S/W1C.
 *   - dart,gen3 / unknown / conflict / locked: fail closed with zero MMIO writes.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleDartCommon.h"

#define DP_SIO_DART_MAX_BANKS     2u
#define DP_SIO_DART_MAX_ROOTS     APPLE_DART_T8020_TTBR_COUNT /* 4u */
#define DP_SIO_DART_MAX_PT_PAGES  64u
#define DP_SIO_DART_POLL_LIMIT    4096u

struct dp_sio_dart_adt_info {
    enum apple_dart_gen gen;
    uint32_t            bank_count;
    uint64_t            bank_pa[DP_SIO_DART_MAX_BANKS];
    uint64_t            bank_size[DP_SIO_DART_MAX_BANKS];
    uint32_t            sid;
    bool                has_mapper_sid;
    uint32_t            power_gate_id;
    uint32_t            page_size_hint;
};

struct dp_sio_dart_page {
    void    *va;
    uint64_t pa;
    void    *handle;
};

typedef bool (*dp_sio_dart_alloc_page_fn)(void *ctx,
                                          uint32_t page_size,
                                          uint32_t pa_width,
                                          struct dp_sio_dart_page *out);
typedef void (*dp_sio_dart_free_page_fn)(void *ctx,
                                         struct dp_sio_dart_page *page);

struct dp_sio_dart_ops {
    void                      *ctx;
    uint32_t                   bank_count;
    struct apple_dart_io       bank_io[DP_SIO_DART_MAX_BANKS];
    uint32_t                   bank_aperture[DP_SIO_DART_MAX_BANKS];
    dp_sio_dart_alloc_page_fn  alloc_page;
    dp_sio_dart_free_page_fn   free_page;
};

struct dp_sio_dart {
    bool                       initialized;
    bool                       installed;
    uint32_t                   armed_banks_mask;
    uint32_t                   sid;
    uint32_t                   bank_count;
    struct apple_dart_hw_info  hw;
    struct dp_sio_dart_ops     ops;
    struct dp_sio_dart_page    roots[DP_SIO_DART_MAX_ROOTS];
    struct dp_sio_dart_page    pt_pool[DP_SIO_DART_MAX_PT_PAGES];
    uint32_t                   pt_pool_used;
};

/* Discover /arm-io* / dart-sio compatible gen, reg banks (up to 2),
 * power-gate ID, and mapper-sio SID from a live ADT buffer. */
bool dp_sio_dart_discover_from_adt(const uint8_t *adt_buf,
                                   uint32_t adt_size,
                                   struct dp_sio_dart_adt_info *out);

/* Probe all DART banks via common/dart, verify matching geometry and unlocked
 * state, and fail closed on Gen3 / unknown / conflict / locked / OOB SID. */
int dp_sio_dart_init(struct dp_sio_dart *dart,
                     const struct dp_sio_dart_ops *ops,
                     enum apple_dart_gen compat_gen,
                     uint32_t sid);

/* Map a page-aligned IOVA range [iova, iova + align_up(size)) -> pa.
 * Supports T8020 4 KiB & 16 KiB (4 TTBRs x L1->L2), T6000 16 KiB (4 TTBRs x
 * L1->L2), T8110 3-level (L1->L2), and T8110 4-level (L0->L1->L2). If already
 * installed and a new TTBR root slot is allocated, programs that TTBR slot on
 * all banks before returning. */
int dp_sio_dart_map_range(struct dp_sio_dart *dart,
                          uint64_t iova,
                          uint64_t pa,
                          uint64_t size);

/* Install TTBRs, TCR, enable ONLY dart->sid (preserving sibling streams), and
 * flush the SID TLB across all banks. Fails closed if any bank is locked. */
int dp_sio_dart_install(struct dp_sio_dart *dart);

/* Flush the bound SID TLB across all banks. */
int dp_sio_dart_flush(struct dp_sio_dart *dart);

/* Disable ONLY dart->sid (preserving sibling streams), clear TCR & TTBRs, and
 * flush the SID TLB across all banks. */
int dp_sio_dart_uninstall(struct dp_sio_dart *dart);

/* Read generation-appropriate error status across all banks (bank 0 preferred,
 * else first non-zero bank). */
uint32_t dp_sio_dart_read_error(const struct dp_sio_dart *dart);

/* Mark hardware state reset (e.g. after S4 cold hibernate) while keeping the
 * allocated page-table tree intact for re-install on resume. */
void dp_sio_dart_mark_hw_reset(struct dp_sio_dart *dart);

/* Uninstall if currently installed and free all allocated root/child tables. */
void dp_sio_dart_destroy(struct dp_sio_dart *dart);

#endif /* ASI_APPLE_DP_SIO_DART_CORE_H */
