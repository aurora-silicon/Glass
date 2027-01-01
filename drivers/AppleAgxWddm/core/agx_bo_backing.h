/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_BO_BACKING_H
#define NTASI_AGX_BO_BACKING_H

#include <stddef.h>
#include <stdint.h>

#define NTASI_AGX_BO_UAT_PAGE_SHIFT 14u
#define NTASI_AGX_BO_UAT_PAGE_SIZE  (1ull << NTASI_AGX_BO_UAT_PAGE_SHIFT)

enum ntasi_agx_bo_backing_status {
    NTASI_AGX_BO_BACKING_OK = 0,
    NTASI_AGX_BO_BACKING_ERR_ARGUMENT = -1,
    NTASI_AGX_BO_BACKING_ERR_LAYOUT = -2,
    NTASI_AGX_BO_BACKING_ERR_RANGE = -3,
    NTASI_AGX_BO_BACKING_ERR_DIRTY = -4,
};

#define NTASI_AGX_BO_SHADOW_MAX_SUBPAGES 4u

/*
 * Windows can describe one 16-KiB AGX leaf with four unrelated 4-KiB system
 * PFNs.  AppleAgxGpu avoids that mismatch by allocating native 16-KiB backing
 * directly; the WDDM front end instead retains a native shadow page and this
 * source identity.  Keeping the transition rules here makes both front ends
 * share the same physical-layout owner rather than teaching WDDM a second UAT
 * allocator contract.
 */
struct ntasi_agx_bo_shadow_page {
    uint64_t source_pa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
    uint8_t source_count;
    uint8_t bound;
    uint8_t gpu_dirty;
    /* Executable USC pages are populated by the CPU and only fetched by the
     * GPU.  They must be refreshed from VidMm's canonical 4-KiB pages before
     * every submission and must never transition to GPU-authoritative state.
     * This is deliberately a property of the shared backing object rather
     * than a WDDM-only side table so the 4K->16K ownership state has one
     * source of truth. */
    uint8_t cpu_authoritative;
};

/* Convert an MDL-style PFN vector into one physical base per 16-KiB UAT
 * page. The output is transactional: it is left untouched unless every
 * group is aligned, internally contiguous, and representable by PaBits.
 *
 * HostPageShift is the Windows PAGE_SHIFT used to form the PFNs. PaBits is
 * the address width accepted by the hardware PTE encoding (1..64).
 */
int ntasi_agx_bo_pfns_to_uat_pages(const uint64_t *Pfns, size_t PfnCount,
                                   uint32_t HostPageShift, uint32_t PaBits,
                                   uint64_t *UatPages,
                                   size_t UatPageCapacity,
                                   size_t *OutUatPageCount);

/* Bind one native shadow page to its current host-page sources. A dirty page
 * may be rebound only to the exact same source identity; callers must copy it
 * out and call complete_copy_out before changing physical ownership. */
int ntasi_agx_bo_shadow_bind(
    struct ntasi_agx_bo_shadow_page *Page,
    const uint64_t *SourcePa, size_t SourceCount,
    uint32_t HostPageShift, uint32_t PaBits);
int ntasi_agx_bo_shadow_unbind(struct ntasi_agx_bo_shadow_page *Page);
int ntasi_agx_bo_shadow_mark_gpu_dirty(
    struct ntasi_agx_bo_shadow_page *Page);
int ntasi_agx_bo_shadow_mark_cpu_authoritative(
    struct ntasi_agx_bo_shadow_page *Page);
int ntasi_agx_bo_shadow_complete_copy_out(
    struct ntasi_agx_bo_shadow_page *Page);

#endif
