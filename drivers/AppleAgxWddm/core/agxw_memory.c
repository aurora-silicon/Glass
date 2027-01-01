/* SPDX-License-Identifier: MIT */
/* See agxw_memory.h. Every operation here is total and side-effect-free. */

#include "agxw_memory.h"

static void agxw_allocation_plan_zero(struct agxw_allocation_plan *plan)
{
    struct agxw_allocation_plan zero = {0};

    if (plan != NULL) {
        *plan = zero;
    }
}

int agxw_native_page_span(
    uint64_t block_dva,
    uint64_t block_size,
    uint64_t allocation_dva,
    uint64_t allocation_size,
    uint64_t page_size,
    uint64_t *first_page,
    uint64_t *page_count)
{
    uint64_t offset;
    uint64_t pages;

    if (first_page == NULL || page_count == NULL)
        return AGXW_MEMORY_INVALID;
    *first_page = 0u;
    *page_count = 0u;
    if (page_size == 0u || (page_size & (page_size - 1u)) != 0u ||
        (block_dva & (page_size - 1u)) != 0u ||
        (block_size & (page_size - 1u)) != 0u ||
        (allocation_dva & (page_size - 1u)) != 0u ||
        allocation_size == 0u || allocation_dva < block_dva)
        return AGXW_MEMORY_INVALID;
    offset = allocation_dva - block_dva;
    if (offset > block_size || allocation_size > block_size - offset)
        return AGXW_MEMORY_INVALID;
    pages = 1u + (allocation_size - 1u) / page_size;
    if (offset / page_size > block_size / page_size - pages)
        return AGXW_MEMORY_INVALID;
    *first_page = offset / page_size;
    *page_count = pages;
    return AGXW_MEMORY_OK;
}

int agxw_native_page_cover(
    uint64_t block_dva,
    uint64_t block_size,
    uint64_t allocation_dva,
    uint64_t allocation_size,
    uint64_t page_size,
    uint64_t *first_page,
    uint64_t *page_count)
{
    uint64_t end_offset;
    uint64_t end_page;
    uint64_t offset;

    if (first_page == NULL || page_count == NULL)
        return AGXW_MEMORY_INVALID;
    *first_page = 0u;
    *page_count = 0u;
    if (page_size == 0u || (page_size & (page_size - 1u)) != 0u ||
        (block_dva & (page_size - 1u)) != 0u ||
        (block_size & (page_size - 1u)) != 0u ||
        allocation_size == 0u || allocation_dva < block_dva)
        return AGXW_MEMORY_INVALID;
    offset = allocation_dva - block_dva;
    if (offset >= block_size || allocation_size > block_size - offset)
        return AGXW_MEMORY_INVALID;
    end_offset = offset + allocation_size;
    end_page = end_offset / page_size;
    if ((end_offset & (page_size - 1u)) != 0u)
        end_page++;
    *first_page = offset / page_size;
    *page_count = end_page - *first_page;
    return *page_count != 0u ? AGXW_MEMORY_OK : AGXW_MEMORY_INVALID;
}

int agxw_shadow_backing_transition(
    uint8_t *state, enum agxw_shadow_backing_event event)
{
    uint8_t next;

    if (state == NULL) {
        return AGXW_MEMORY_INVALID;
    }
    next = *state;
    switch (event) {
    case AGXW_SHADOW_BACKING_PREPARE:
        if (*state != AGXW_SHADOW_BACKING_INACTIVE) {
            return AGXW_MEMORY_INVALID;
        }
        next = AGXW_SHADOW_BACKING_PREPARED;
        break;
    case AGXW_SHADOW_BACKING_COMMIT:
        if (*state != AGXW_SHADOW_BACKING_PREPARED) {
            return AGXW_MEMORY_INVALID;
        }
        next = AGXW_SHADOW_BACKING_LIVE;
        break;
    case AGXW_SHADOW_BACKING_ABORT:
        if (*state != AGXW_SHADOW_BACKING_PREPARED) {
            return AGXW_MEMORY_INVALID;
        }
        next = AGXW_SHADOW_BACKING_INACTIVE;
        break;
    case AGXW_SHADOW_BACKING_RELEASE:
        if (*state != AGXW_SHADOW_BACKING_LIVE) {
            return AGXW_MEMORY_INVALID;
        }
        next = AGXW_SHADOW_BACKING_INACTIVE;
        break;
    default:
        return AGXW_MEMORY_INVALID;
    }
    *state = next;
    return AGXW_MEMORY_OK;
}

uint64_t agxw_shadow_copy_epoch_advance(
    uint64_t current_epoch, uint8_t *reset_page_epochs)
{
    uint64_t next_epoch;

    if (reset_page_epochs == NULL)
        return 0u;
    next_epoch = current_epoch + 1u;
    *reset_page_epochs = next_epoch == 0u ? 1u : 0u;
    return next_epoch == 0u ? 1u : next_epoch;
}

int agxw_shadow_copy_epoch_is_duplicate(
    uint64_t active_epoch, uint64_t page_epoch)
{
    return active_epoch != 0u && active_epoch == page_epoch ? 1 : 0;
}

int agxw_create_allocation_plan(
    const struct agxw_resource_private *resource,
    uint32_t resource_blob_size,
    uint32_t resource_requested,
    uint32_t allocation_count,
    const struct agxw_alloc_private *allocation,
    uint32_t allocation_blob_size,
    struct agxw_allocation_plan *out_plan)
{
    struct agxw_allocation_plan plan = {0};
    uint32_t align_log2;

    if (out_plan == NULL) {
        return AGXW_MEMORY_INVALID;
    }
    agxw_allocation_plan_zero(out_plan);

    if (resource_requested > 1u ||
        allocation_count != AGXW_MAX_ALLOCATIONS_PER_RESOURCE) {
        return AGXW_MEMORY_INVALID;
    }

    if (agxw_alloc_private_validate(allocation, allocation_blob_size) != 0) {
        return AGXW_MEMORY_INVALID;
    }

    if (resource_requested != 0u) {
        if (resource_blob_size != 0u &&
            (agxw_resource_private_validate(resource, resource_blob_size) != 0 ||
             resource->allocation_count != allocation_count)) {
            return AGXW_MEMORY_INVALID;
        }
        /* Vulkan has no runtime resource/allocation split, so Honeykrisp
         * creates resource-scoped external-memory allocations with no
         * resource-private blob.  The resource flag still provides the
         * lifetime/share handle; admit the blob-less form only for the one
         * allocation policy that actually needs that owner. */
        if (resource_blob_size == 0u &&
            (allocation->flags & AGXW_ALLOC_SHAREABLE) == 0u) {
            return AGXW_MEMORY_INVALID;
        }
    } else if (resource_blob_size != 0u) {
        /* A resource blob without DXGK_CREATEALLOCATIONFLAGS.Resource would
         * have no lifetime owner and could never be destroyed correctly. */
        return AGXW_MEMORY_INVALID;
    }

    /* dxgkrnl's KMT global/NT sharing handles name resources, not bare
     * allocations. Refuse a shareable BO outside a resource rather than let
     * creation succeed and fail later at D3DKMTShareObjects. */
    if ((allocation->flags & AGXW_ALLOC_SHAREABLE) != 0u &&
        resource_requested == 0u) {
        return AGXW_MEMORY_INVALID;
    }

    align_log2 = allocation->align_log2 == 0u
                     ? AGXW_PAGE_BITS
                     : allocation->align_log2;

    /* WDDM 2.0 interprets DXGK_ALLOCATIONINFO's union as byte Alignment. The
     * aperture advertises Use64KBPages, so every resident allocation must be
     * 64 KiB aligned and sized even though AGX itself walks four native
     * 16 KiB PTEs for each such VidMm page. A private request up to that value
     * is satisfied by the stronger alignment; a larger request still fails
     * closed until it has an explicit contract. */
    if (align_log2 > AGXW_WDDM_LARGE_PAGE_BITS) {
        return AGXW_MEMORY_UNSUPPORTED;
    }

    if (allocation->size > UINT64_MAX - AGXW_WDDM_LARGE_PAGE_MASK) {
        return AGXW_MEMORY_INVALID;
    }

    plan.requested_size = allocation->size;
    plan.allocation_size =
        (allocation->size + AGXW_WDDM_LARGE_PAGE_MASK) &
        ~AGXW_WDDM_LARGE_PAGE_MASK;
    plan.flags = allocation->flags;
    plan.align_log2 = AGXW_WDDM_LARGE_PAGE_BITS;
    plan.preferred_segment = AGXW_SEGMENT_APERTURE;
    plan.supported_segment_set = AGXW_APERTURE_SEGMENT_SET;
    plan.cpu_visible =
        (allocation->flags & AGXW_ALLOC_NO_CPU_MAP) == 0u ? 1u : 0u;
    /* Match Asahi's GEM contract: ordinary userspace BOs are WC and only an
     * explicit WRITEBACK request gets a WB CPU alias. UpdatePageTable records
     * that class against the exact process generation, GPU VA and four PFNs.
     * Submit validates the record before choosing WB cleaning or the WC
     * write-buffer publication barrier, and never maps a WC PFN as MmCached. */
    plan.cached =
        (allocation->flags & AGXW_ALLOC_WRITEBACK) != 0u ? 1u : 0u;

    /* Representational fallback is a different physical storage domain. Keep
     * ordinary fallback in the cached, elastic zone so restoring WC sources
     * cannot recreate the old noncached-pool exhaustion. Only backing that DCP
     * scans directly must inherit the noncached class. */
    plan.shadow_cached =
        (allocation->flags & (AGXW_ALLOC_SCANOUT_DONOR |
                              AGXW_ALLOC_DIRECT_SCANOUT)) == 0u
            ? 1u
            : 0u;
    /* The segment advertises Use64KBPages and the WDK-facing allocation
     * descriptor requires/recommends 64 KiB pages. DisableLargePageMapping
     * must therefore remain clear. Setting it inverted the contract and made
     * VidMm publish unrelated 4 KiB PFNs that a native 16 KiB UAT leaf cannot
     * represent. */
    plan.disable_large_page_mapping = 0u;
    plan.vm_private =
        (allocation->flags & AGXW_ALLOC_VM_PRIVATE) != 0u ? 1u : 0u;
    plan.shareable =
        (allocation->flags & AGXW_ALLOC_SHAREABLE) != 0u ? 1u : 0u;
    plan.primary =
        (allocation->flags & AGXW_ALLOC_PRIMARY) != 0u ? 1u : 0u;
    plan.explicit_cpu_sync =
        (allocation->flags & AGXW_ALLOC_EXPLICIT_CPU_SYNC) != 0u ? 1u : 0u;
    plan.direct_scanout =
        (allocation->flags & AGXW_ALLOC_DIRECT_SCANOUT) != 0u ? 1u : 0u;
#if AGXW_ENABLE_SCANOUT_ADOPTION
    plan.scanout_donor =
        (allocation->flags & AGXW_ALLOC_SCANOUT_DONOR) != 0u ? 1u : 0u;
    plan.adopt_content =
        (allocation->flags & AGXW_ALLOC_ADOPT_EXISTING) != 0u ? 1u : 0u;
#endif
    plan.sparse_shadow =
        plan.vm_private != 0u && plan.shareable == 0u &&
        plan.primary == 0u && plan.direct_scanout == 0u &&
        plan.scanout_donor == 0u && plan.adopt_content == 0u &&
        allocation->reserved == 0u
            ? 1u
            : 0u;
    /* Admit the Asahi/Honeykrisp default WC class first. A direct local WC
     * leaf needs only the architecture write-buffer publication barrier at
     * submit. Keep explicit WRITEBACK allocations in the aperture until the
     * reserved-memory WB maintenance path has passed its own hardware gate;
     * mapping the same PFNs through unproven cache attributes is not a safe
     * prerequisite for eliminating the ordinary render-BO shadow traffic. */
    plan.native_local =
        plan.sparse_shadow != 0u && plan.cached == 0u ? 1u : 0u;
    if (plan.native_local != 0u) {
        plan.preferred_segment = AGXW_SEGMENT_LOCAL;
        plan.supported_segment_set =
            AGXW_LOCAL_SEGMENT_SET | AGXW_APERTURE_SEGMENT_SET;
    }

    *out_plan = plan;
    return AGXW_MEMORY_OK;
}

int agxw_allocation_plan_restrict_aperture(struct agxw_allocation_plan *plan)
{
    if (plan == NULL) {
        return AGXW_MEMORY_INVALID;
    }
    if (plan->primary != 0u ||
        (plan->shareable != 0u && plan->vm_private != 0u) ||
        plan->direct_scanout != 0u || plan->scanout_donor != 0u ||
        plan->adopt_content != 0u) {
        return AGXW_MEMORY_UNSUPPORTED;
    }
    plan->preferred_segment = AGXW_SEGMENT_APERTURE;
    plan->supported_segment_set = AGXW_APERTURE_SEGMENT_SET;
    plan->native_local = 0u;
    plan->sparse_shadow = 1u;
    /* Shared data must alias the same VidMm PFNs in every opener. Sparse
     * metadata avoids the unavailable G14 backing pool, but is not permission
     * to create unsynchronized G17 shadow storage. */
    plan->require_direct_aperture = plan->shareable != 0u ? 1u : 0u;
    return AGXW_MEMORY_OK;
}

int agxw_allocation_plan_g17_local(struct agxw_allocation_plan *plan)
{
    if (plan == NULL) {
        return AGXW_MEMORY_INVALID;
    }
    if (plan->primary != 0u ||
        (plan->shareable != 0u && plan->vm_private != 0u) ||
        plan->direct_scanout != 0u || plan->scanout_donor != 0u ||
        plan->adopt_content != 0u) {
        return AGXW_MEMORY_UNSUPPORTED;
    }
    /* Option A (S1, S2, S8, S11; Boots 189/192): place non-primary UMD GPU-
     * visible allocations (Triton shared surfaces, swapchains, and private BOs
     * including explicit WRITEBACK staging/upload BOs) in physically contiguous
     * Local Segment 2 with WC-only CPU mappings (plan->cached = 0), while
     * matching G14's proven dual-segment contract (PreferredSegment = LOCAL,
     * SupportedWriteSegmentSet = LOCAL | APERTURE, EvictionSegmentSet =
     * APERTURE). Kernel standard CDD allocations (SHADOWSURFACE/STAGINGSURFACE/
     * GDISURFACE) stay on Aperture Segment 1 so CDD kernel locks never hit
     * dxgmms2+0x6e7b8. */
    plan->sparse_shadow = 1u;
    plan->preferred_segment = AGXW_SEGMENT_LOCAL;
    plan->supported_segment_set =
        AGXW_LOCAL_SEGMENT_SET | AGXW_APERTURE_SEGMENT_SET;
    plan->native_local = 1u;
    plan->cached = 0u;
    /* Windows VidMm (dxgmms2) rejects any shareable (CreateShared) + CpuVisible
     * allocation whose SupportedWriteSegmentSet includes a non-aperture local
     * segment with STATUS_INVALID_PARAMETER (pfnAllocateCb -> E_INVALIDARG
     * 0x80070057; J813 Boots 194/196 on dwm.exe's first MISC_SHARED 1024x1024
     * DEFAULT/cpu=0 texture). Non-primary UMD shared textures are GPU-only
     * (D3D11_USAGE_DEFAULT, CPUAccessFlags=0), so clearing cpu_visible keeps
     * them in physically contiguous Option A Local Segment 2 with zero shadow
     * leases while kernel standard CDD surfaces and primaries remain
     * Aperture-only + CpuVisible=1. */
    if (plan->shareable != 0u) {
        plan->cpu_visible = 0u;
    }
    plan->require_direct_aperture = plan->shareable != 0u ? 1u : 0u;
    return AGXW_MEMORY_OK;
}

int agxw_allocation_plan_legacy_v6(struct agxw_allocation_plan *plan,
                                   uint32_t gpu_generation)
{
    if (plan == NULL)
        return AGXW_MEMORY_INVALID;

    /* Lock2 mappings of private command, upload and readback buffers can
     * outlive local residency. On G14, migrating them under pressure loses
     * CPU/GPU updates. Keep the mapping in the aperture for its lifetime,
     * preserving the requested WC/WB class rather than forcing cached DMA. */
    if (plan->vm_private && (plan->cached ||
                             (gpu_generation == 14u && plan->cpu_visible)))
        return agxw_allocation_plan_restrict_aperture(plan);

    /* Unlike G17, legacy v6 can back a fragmented shared spill with AGBP. */
    int result = agxw_allocation_plan_g17_local(plan);
    if (result == AGXW_MEMORY_OK)
        plan->require_direct_aperture = 0u;
    return result;
}

int agxw_standard_cpu_busy(const struct agxw_standard_ready_facts *facts, int snapshot)
{
    /* Producer S1 (D3): the GPU's global state is no term of either form.
     * The snapshot only reads the CPU backing: refused by a live write set
     * (written pages not all quarantined) or a quarantine. The CDD writers
     * keep the set, read-mapping and GPU-active terms. */
    if (facts == NULL)
        return 1;
    if (!facts->standard || facts->cpu_write_active || facts->cpu_write_failed ||
        facts->destroy_pending)
        return 1;
    if (snapshot)
        return facts->write_refs - facts->quarantined_refs > 0 || facts->quarantined_refs > 0;
    return facts->gpu_active || facts->submission_refs != 0 || facts->read_mapping_refs != 0;
}

uint32_t agxw_compute_g17_primary_pool_pages(
    uint32_t width,
    uint32_t height,
    uint32_t gpu_gen,
    uint32_t chip_id,
    uint64_t ram_bytes)
{
    const uint64_t kLowRamMax = UINT64_C(10) << 30;
    const uint64_t kMidHighRam = UINT64_C(22) << 30;
    const uint64_t kHighRam = UINT64_C(30) << 30;
    const uint64_t kLowRamCapPages = UINT64_C(12288);
    const uint32_t kMaxDim = 16384u;
    int is_pro = ((chip_id & 0xF000u) == 0x6000u);
    uint64_t frame_bytes;
    uint64_t frame_pages;
    uint64_t target_frames;
    uint64_t needed_pages;
    uint64_t rounded_pages;

    if (width == 0u || height == 0u) {
        if (is_pro) {
            width = 3456u;
            height = 2234u;
        } else if (gpu_gen >= 18u) {
            width = 3024u;
            height = 1964u;
        } else {
            width = 2560u;
            height = 1664u;
        }
    }
    if (width > kMaxDim)
        width = kMaxDim;
    if (height > kMaxDim)
        height = kMaxDim;

    frame_bytes = (uint64_t)width * (uint64_t)height * UINT64_C(4);
    frame_pages =
        (frame_bytes + (uint64_t)AGXW_G17_PRIMARY_POOL_PAGE_BYTES - 1u) /
        (uint64_t)AGXW_G17_PRIMARY_POOL_PAGE_BYTES;
    if (frame_pages == 0u)
        frame_pages = 1u;

    if (ram_bytes != 0u && ram_bytes <= kLowRamMax) {
        target_frames = 4u;
    } else if (is_pro) {
        target_frames = 15u;
    } else if (gpu_gen >= 18u) {
        target_frames = 10u;
    } else {
        target_frames = 7u;
    }

    needed_pages = frame_pages * target_frames;
    rounded_pages =
        ((needed_pages + (uint64_t)AGXW_G17_PRIMARY_POOL_STEP_PAGES - 1u) /
         (uint64_t)AGXW_G17_PRIMARY_POOL_STEP_PAGES) *
        (uint64_t)AGXW_G17_PRIMARY_POOL_STEP_PAGES;

    if (ram_bytes >= kMidHighRam) {
        rounded_pages += (uint64_t)AGXW_G17_PRIMARY_POOL_STEP_PAGES;
    }
    if (ram_bytes >= kHighRam) {
        uint64_t high_floor = is_pro
            ? (uint64_t)AGXW_G17_PRIMARY_POOL_MAX_PAGES
            : UINT64_C(16384);
        if (rounded_pages < high_floor)
            rounded_pages = high_floor;
    }

    if (ram_bytes != 0u && ram_bytes <= kLowRamMax &&
        rounded_pages > kLowRamCapPages) {
        rounded_pages = kLowRamCapPages;
    }
    if (rounded_pages < (uint64_t)AGXW_G17_PRIMARY_POOL_MIN_PAGES)
        rounded_pages = (uint64_t)AGXW_G17_PRIMARY_POOL_MIN_PAGES;
    if (rounded_pages > (uint64_t)AGXW_G17_PRIMARY_POOL_MAX_PAGES)
        rounded_pages = (uint64_t)AGXW_G17_PRIMARY_POOL_MAX_PAGES;
    return (uint32_t)rounded_pages;
}

int agxw_plan_g17_primary_pool_handover(
    uint32_t desired_desktop_pages,
    int video_enabled,
    uint32_t handover_chunks,
    uint32_t handover_slot_chunks,
    uint32_t max_total_chunks,
    uint32_t video_pages,
    uint32_t expected_slot_chunks,
    struct agxw_g17_primary_pool_plan *out_plan)
{
    const uint32_t min_desktop_chunks =
        AGXW_G17_PRIMARY_POOL_MIN_PAGES / AGXW_G17_PRIMARY_POOL_CHUNK_PAGES;
    const uint32_t max_desktop_chunks =
        AGXW_G17_PRIMARY_POOL_MAX_PAGES / AGXW_G17_PRIMARY_POOL_CHUNK_PAGES;
    uint32_t desktop_chunks;
    uint32_t video_chunks;
    uint32_t total_chunks;

    if (out_plan == NULL)
        return -1;
    out_plan->desktop_chunks = 0u;
    out_plan->video_chunks = 0u;
    out_plan->total_chunks = 0u;
    out_plan->given_count = 0u;
    out_plan->adopt_handover = 0u;
    out_plan->adopt_slots = 0u;

    if (max_total_chunks < min_desktop_chunks ||
        (desired_desktop_pages % AGXW_G17_PRIMARY_POOL_CHUNK_PAGES) != 0u ||
        (video_pages % AGXW_G17_PRIMARY_POOL_CHUNK_PAGES) != 0u)
        return -1;

    desktop_chunks = desired_desktop_pages / AGXW_G17_PRIMARY_POOL_CHUNK_PAGES;
    if (desktop_chunks < min_desktop_chunks)
        desktop_chunks = min_desktop_chunks;
    if (desktop_chunks > max_desktop_chunks)
        desktop_chunks = max_desktop_chunks;

    video_chunks = video_enabled ? (video_pages / AGXW_G17_PRIMARY_POOL_CHUNK_PAGES) : 0u;
    if (desktop_chunks > max_total_chunks ||
        video_chunks > max_total_chunks - desktop_chunks)
        return -1;
    total_chunks = desktop_chunks + video_chunks;

    out_plan->desktop_chunks = desktop_chunks;
    out_plan->video_chunks = video_chunks;
    out_plan->total_chunks = total_chunks;

    if (handover_chunks > 0u && handover_chunks <= max_total_chunks) {
        out_plan->adopt_handover = 1u;
        out_plan->given_count = handover_chunks;
        out_plan->adopt_slots =
            (expected_slot_chunks != 0u && handover_slot_chunks == expected_slot_chunks)
                ? 1u
                : 0u;
        if (handover_chunks > total_chunks) {
            /* Never orphan handed-over chunks on shrink or downgrade. */
            out_plan->total_chunks = handover_chunks;
            if (video_chunks != 0u &&
                handover_chunks >= min_desktop_chunks + video_chunks) {
                out_plan->desktop_chunks = handover_chunks - video_chunks;
                out_plan->video_chunks = video_chunks;
            } else {
                out_plan->desktop_chunks = handover_chunks;
                out_plan->video_chunks = 0u;
            }
        }
    }
    return 0;
}

int agxw_g17_primary_pool_handle_alloc_oom(
    uint32_t failed_chunk,
    uint32_t desktop_chunks,
    uint32_t given_count,
    uint32_t *total_chunks,
    uint32_t *video_chunks,
    uint32_t *free_from_chunk)
{
    const uint32_t min_desktop_chunks =
        AGXW_G17_PRIMARY_POOL_MIN_PAGES / AGXW_G17_PRIMARY_POOL_CHUNK_PAGES;

    if (total_chunks == NULL || video_chunks == NULL || free_from_chunk == NULL)
        return 0;
    /* A NULL pointer inside the handed-over prefix is never recoverable. */
    if (failed_chunk < given_count)
        return 0;

    if (failed_chunk >= desktop_chunks) {
        /* Desktop already satisfied; drop only the video-share growth while
         * preserving every handed-over chunk. */
        uint32_t keep_chunks =
            (given_count > desktop_chunks) ? given_count : desktop_chunks;
        *free_from_chunk = keep_chunks;
        *total_chunks = keep_chunks;
        *video_chunks = 0u;
        return 1;
    }

    if (given_count >= min_desktop_chunks) {
        /* Growing past a valid handed-over pool OOM'd under fragmented RAM:
         * keep all handed-over chunks as the desktop pool instead of failing
         * StartDevice. */
        *free_from_chunk = given_count;
        *total_chunks = given_count;
        *video_chunks = 0u;
        return 1;
    }

    return 0;
}
