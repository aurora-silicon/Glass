/* SPDX-License-Identifier: MIT */
#include "agxw_unified_resources.h"
#include "agxw_agx3_boot.h"
#include "agxw_g14_v27_2_abi.h"
#include "agxw_g18_boot.h"
#include "agxw_profile.h"
#include <string.h>

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static int walk_refuse(struct agxw_unified_walk_report *r, uint32_t code, uint32_t index, uint32_t type)
{
    r->code = code;
    r->first_bad_index = index;
    r->first_bad_type = type;
    return -(int)code;
}

static int unified_resource_walk_shape(const uint8_t *list, size_t bytes,
    struct agxw_unified_resource *memory, size_t min_memory, size_t max_memory,
    size_t *count, size_t *interrupt_count, struct agxw_unified_walk_report *report)
{
    struct agxw_unified_walk_report local, *r = report != NULL ? report : &local;
    uint32_t entries;
    size_t found = 0;
    size_t irqs = 0;

    memset(r, 0, sizeof(*r));
    r->first_bad_index = UINT32_MAX;
    if (count != NULL) *count = 0;
    if (interrupt_count != NULL) *interrupt_count = 0;
    if (list == NULL || memory == NULL || count == NULL ||
        min_memory == 0u || min_memory > max_memory ||
        max_memory > AGXW_UNIFIED_MAX_RESOURCES ||
        bytes < AGXW_UNIFIED_CM_LIST_HEADER_BYTES)
        return walk_refuse(r, AGXW_UNIFIED_WALK_ARGUMENT, UINT32_MAX, 0);
    r->full_lists = rd32(list);
    if (r->full_lists != 1u)
        return walk_refuse(r, AGXW_UNIFIED_WALK_LISTS, UINT32_MAX, 0); /* one full list */
    entries = rd32(list + 16);
    r->partials = entries;
    if (entries > AGXW_UNIFIED_CM_MAX_PARTIALS)
        return walk_refuse(r, AGXW_UNIFIED_WALK_CAP, UINT32_MAX, 0);
    if (entries > (bytes - AGXW_UNIFIED_CM_LIST_HEADER_BYTES) / AGXW_UNIFIED_CM_DESCRIPTOR_BYTES)
        return walk_refuse(r, AGXW_UNIFIED_WALK_TRUNCATED, UINT32_MAX, 0);
    memset(memory, 0, max_memory * sizeof(*memory));
    for (uint32_t i = 0; i < entries; i++) {
        const uint8_t *d = list + AGXW_UNIFIED_CM_LIST_HEADER_BYTES + (size_t)i * AGXW_UNIFIED_CM_DESCRIPTOR_BYTES;
        uint64_t start = (uint64_t)rd32(d + 4) | (uint64_t)rd32(d + 8) << 32;

        if (d[0] == AGXW_UNIFIED_CM_TYPE_DEVICE_PRIVATE) {
            r->private_entries++;
            continue;
        }
        if (d[0] == AGXW_UNIFIED_CM_TYPE_INTERRUPT) {
            if (irqs >= AGXW_UNIFIED_MAX_INTERRUPTS) {
                r->other++;
                return walk_refuse(r, AGXW_UNIFIED_WALK_OTHER_TYPE, i, d[0]);
            }
            irqs++;
            continue;
        }
        if (d[0] != AGXW_UNIFIED_CM_TYPE_MEMORY) {
            r->other++;
            return walk_refuse(r, AGXW_UNIFIED_WALK_OTHER_TYPE, i, d[0]);
        }
        r->memory++;
        if (found >= max_memory)
            return walk_refuse(r, AGXW_UNIFIED_WALK_TOO_MANY, i, d[0]);
        if (start == 0 || start > (uint64_t)INT64_MAX)
            return walk_refuse(r, AGXW_UNIFIED_WALK_BAD_START, i, d[0]);
        memory[found].start = start;
        memory[found].length = rd32(d + 12);
        memory[found].flags = (uint32_t)d[2] | (uint32_t)d[3] << 8;
        found++;
    }
    if (found < min_memory)
        return walk_refuse(r, AGXW_UNIFIED_WALK_TOO_FEW, UINT32_MAX, 0);
    *count = found;
    if (interrupt_count != NULL) *interrupt_count = irqs;
    return 0;
}

int agxw_unified_resource_walk_profile(int uses_post_office,
    const uint8_t *list, size_t bytes,
    struct agxw_unified_resource memory[AGXW_UNIFIED_MAX_RESOURCES],
    size_t *count, size_t *interrupt_count,
    struct agxw_unified_walk_report *report)
{
    const size_t min_mem = uses_post_office ? AGXW_J804_UNIFIED_RESOURCES : AGXW_UNIFIED_RESOURCES;
    const size_t max_mem = uses_post_office ? AGXW_J804_UNIFIED_RESOURCES : AGXW_UNIFIED_POOL_RESOURCES;
    return unified_resource_walk_shape(list, bytes, memory, min_mem, max_mem,
                                       count, interrupt_count, report);
}

int agxw_unified_resource_walk_ex(const uint8_t *list, size_t bytes,
    struct agxw_unified_resource memory[AGXW_UNIFIED_POOL_RESOURCES], size_t *count,
    size_t *interrupt_count, struct agxw_unified_walk_report *report)
{
    return unified_resource_walk_shape(list, bytes, memory, AGXW_UNIFIED_RESOURCES,
                                       AGXW_UNIFIED_POOL_RESOURCES, count,
                                       interrupt_count, report);
}

int agxw_unified_resource_walk(const uint8_t *list, size_t bytes,
    struct agxw_unified_resource memory[AGXW_UNIFIED_POOL_RESOURCES], size_t *count,
    struct agxw_unified_walk_report *report)
{
    return agxw_unified_resource_walk_ex(list, bytes, memory, count, NULL, report);
}

int agxw_unified_resource_walk_j804(const uint8_t *list, size_t bytes,
    struct agxw_unified_resource memory[AGXW_J804_UNIFIED_RESOURCES], size_t *count,
    size_t *interrupt_count, struct agxw_unified_walk_report *report)
{
    return unified_resource_walk_shape(list, bytes, memory, AGXW_J804_UNIFIED_RESOURCES,
                                       AGXW_J804_UNIFIED_RESOURCES, count,
                                       interrupt_count, report);
}

struct unified_parse_policy {
    size_t mmio_count;
    size_t max_interrupts;
    uint8_t allow_local_pool;
    uint8_t has_post_office_extra;
    uint8_t g17_data_pair_mode;
    uint8_t exact_tail_regions;
    uint8_t require_nonzero_start;
    uint64_t dram_min;
    uint64_t dram_limit;
    const uint64_t *pinned_mmio_base;
    const uint64_t *pinned_mmio_size;
    uint64_t unpinned_sgx_min_len;
    uint64_t region_min[7];
    uint64_t tail_region_max;
    const struct asi_dcp_board_config *pinned_display_board;
};

static void unified_resolve_policy(
    const struct agxw_unified_resource_profile *profile,
    struct unified_parse_policy *pol)
{
    static const uint64_t k_j813_bases[3] = {
        AGXW_G17_SGX_BASE, AGXW_G17_GFX_WRAPPER_BASE, AGXW_G17_GFX1_WRAPPER_BASE};
    static const uint64_t k_j813_sizes[3] = {
        AGXW_G17_SGX_SIZE, AGXW_G17_WRAPPER_SIZE, AGXW_G17_WRAPPER_SIZE};
    static const uint64_t k_j516c_bases[2] = {AGXW_G15C_SGX_BASE, AGXW_G15C_ASC_BASE};
    static const uint64_t k_j516c_sizes[2] = {AGXW_G15C_SGX_SIZE, AGXW_G15C_ASC_SIZE};
    static const uint64_t k_j514s_bases[2] = {AGXW_G15S_SGX_BASE, AGXW_G15S_ASC_BASE};
    static const uint64_t k_j514s_sizes[2] = {AGXW_G15S_SGX_SIZE, AGXW_G15S_ASC_SIZE};
    static const uint64_t k_j313_bases[2] = {G14V27_SGX_BASE, G14V27_ASC_BASE};
    static const uint64_t k_j313_sizes[2] = {G14V27_SGX_SIZE, G14V27_ASC_SIZE};

    memset(pol, 0, sizeof(*pol));
    if (profile->uses_post_office != 0u) {
        pol->mmio_count = profile->single_asc ? 2u : 3u;
        pol->max_interrupts = AGXW_UNIFIED_MAX_INTERRUPTS;
        pol->has_post_office_extra = 1u;
        pol->require_nonzero_start = 1u;
        pol->dram_min = (profile->oas_bits >= 36u && profile->oas_bits <= 40u)
                            ? UINT64_C(0x800000000)
                            : UINT64_C(0x10000000000);
        pol->dram_limit = (profile->oas_bits >= 36u && profile->oas_bits <= 48u)
                              ? (UINT64_C(1) << profile->oas_bits)
                              : (UINT64_C(1) << 42);
        pol->unpinned_sgx_min_len = UINT64_C(0x1000000);
        pol->region_min[0] = AGXW_G17_HANDOFF_MIN;
        pol->region_min[1] = AGXW_G17_TTBS_MIN;
        pol->region_min[2] = AGXW_G17_PAGETABLES_MIN;
        pol->region_min[3] = 0x4000u;
        pol->region_min[4] = 0x4000u;
        pol->region_min[5] = 0x4000u;
        pol->region_min[6] = 0x4000u;
        pol->tail_region_max = UINT64_C(0x400000);
        return;
    }

    switch (profile->profile_id) {
    case AGXW_PROFILE_J813:
    case AGXW_PROFILE_J704:
        pol->mmio_count = 3u;
        pol->max_interrupts = AGXW_UNIFIED_MAX_INTERRUPTS;
        pol->allow_local_pool = 1u;
        pol->g17_data_pair_mode = 1u;
        pol->exact_tail_regions = 1u;
        pol->dram_min = UINT64_C(0x10000000000);
        pol->dram_limit = UINT64_C(1) << 42;
        pol->pinned_mmio_base = k_j813_bases;
        pol->pinned_mmio_size = k_j813_sizes;
        pol->region_min[0] = AGXW_G17_HANDOFF_MIN;
        pol->region_min[1] = AGXW_G17_TTBS_MIN;
        pol->region_min[2] = AGXW_G17_PAGETABLES_MIN;
        pol->region_min[3] = 0x4000u;
        pol->region_min[4] = AGXW_G17_DATA_SIZE_GFX;
        pol->region_min[5] = AGXW_G17_DATA_SIZE_GFX1;
        pol->pinned_display_board = &asi_dcp_board_j813;
        return;

    case AGXW_PROFILE_J516C:
        pol->mmio_count = 2u;
        pol->max_interrupts = 2u;
        pol->exact_tail_regions = 1u;
        pol->dram_min = UINT64_C(0x10000000000);
        pol->dram_limit = UINT64_C(1) << 42;
        pol->pinned_mmio_base = k_j516c_bases;
        pol->pinned_mmio_size = k_j516c_sizes;
        pol->region_min[0] = AGXW_G15C_HANDOFF_MIN;
        pol->region_min[1] = AGXW_G15C_TTBS_MIN;
        pol->region_min[2] = AGXW_G15C_PAGETABLES_MIN;
        pol->region_min[3] = AGXW_G15C_SHARED_L2_MIN;
        pol->region_min[4] = AGXW_G15C_TEXT_SIZE;
        pol->region_min[5] = AGXW_G15C_DATA_SIZE;
        pol->region_min[6] = AGXW_G15C_SHARED_RO_SIZE;
        pol->pinned_display_board = &asi_dcp_board_j516c;
        return;

    case AGXW_PROFILE_J514S:
        pol->mmio_count = 2u;
        pol->max_interrupts = 2u;
        pol->exact_tail_regions = 1u;
        pol->dram_min = UINT64_C(0x10000000000);
        pol->dram_limit = UINT64_C(1) << 42;
        pol->pinned_mmio_base = k_j514s_bases;
        pol->pinned_mmio_size = k_j514s_sizes;
        pol->region_min[0] = AGXW_G15C_HANDOFF_MIN;
        pol->region_min[1] = AGXW_G15C_TTBS_MIN;
        pol->region_min[2] = AGXW_G15C_PAGETABLES_MIN;
        pol->region_min[3] = AGXW_G15C_SHARED_L2_MIN;
        pol->region_min[4] = AGXW_G15C_TEXT_SIZE;
        pol->region_min[5] = AGXW_G15C_DATA_SIZE;
        pol->region_min[6] = AGXW_G15C_SHARED_RO_SIZE;
        pol->pinned_display_board = &asi_dcp_board_j514s;
        return;

    case AGXW_PROFILE_J313:
        pol->mmio_count = 2u;
        pol->max_interrupts = 2u;
        pol->exact_tail_regions = 1u;
        pol->dram_min = UINT64_C(0x800000000);
        pol->dram_limit = UINT64_C(1) << 40;
        pol->pinned_mmio_base = k_j313_bases;
        pol->pinned_mmio_size = k_j313_sizes;
        pol->region_min[0] = G14V27_HANDOFF_MIN;
        pol->region_min[1] = G14V27_TTBS_MIN;
        pol->region_min[2] = G14V27_PAGETABLES_MIN;
        pol->region_min[3] = G14V27_SHARED_L2_MIN;
        pol->region_min[4] = G14V27_TEXT_SIZE;
        pol->region_min[5] = G14V27_DATA_SIZE;
        pol->region_min[6] = G14V27_SHARED_RO_SIZE;
        pol->pinned_display_board = &asi_dcp_board_j313;
        return;

    default:
        pol->mmio_count = profile->single_asc ? 2u : 3u;
        pol->max_interrupts = profile->single_asc ? 2u : AGXW_UNIFIED_MAX_INTERRUPTS;
        pol->allow_local_pool = profile->single_asc ? 0u : 1u;
        pol->dram_min = (profile->oas_bits <= 40u)
                            ? UINT64_C(0x800000000)
                            : UINT64_C(0x10000000000);
        pol->dram_limit = (profile->oas_bits >= 36u && profile->oas_bits <= 48u)
                              ? (UINT64_C(1) << profile->oas_bits)
                              : (UINT64_C(1) << 42);
        pol->unpinned_sgx_min_len = 0x4000u;
        for (size_t r = 0; r < 7u; r++)
            pol->region_min[r] = 0x4000u;
        pol->tail_region_max = UINT64_C(32) << 20;
        return;
    }
}

int agxw_unified_resources_parse(
    const struct agxw_unified_resource_profile *profile,
    const struct agxw_unified_resource *memory, size_t count,
    size_t interrupt_count, agxw_unified_ram_overlap overlap, void *context,
    struct agxw_unified_inventory *out,
    struct agxw_unified_resource *local_pool_out,
    uint32_t *has_local_pool_out,
    struct agxw_j804_extra_resources *extra_out)
{
    struct unified_parse_policy pol;
    struct agxw_unified_inventory result;
    struct agxw_unified_resource local_pool;
    struct agxw_j804_extra_resources extra;
    struct asi_direct_range display[ASI_DIRECT_RESOURCE_COUNT];
    uint32_t has_local_pool = 0u;

    if (local_pool_out != NULL) memset(local_pool_out, 0, sizeof(*local_pool_out));
    if (has_local_pool_out != NULL) *has_local_pool_out = 0u;
    if (extra_out != NULL) memset(extra_out, 0, sizeof(*extra_out));
    if (out == NULL) return -1;
    memset(out, 0, sizeof(*out));
    if (profile == NULL || memory == NULL || overlap == NULL)
        return -1;

    unified_resolve_policy(profile, &pol);
    if (pol.has_post_office_extra) {
        if (count != AGXW_J804_UNIFIED_RESOURCES)
            return -1;
    } else if (pol.allow_local_pool) {
        if (count != AGXW_UNIFIED_RESOURCES && count != AGXW_UNIFIED_POOL_RESOURCES)
            return -1;
    } else {
        if (count != AGXW_UNIFIED_RESOURCES)
            return -1;
    }
    if (interrupt_count > pol.max_interrupts)
        return -1;

    memset(&result, 0, sizeof(result));
    memset(&local_pool, 0, sizeof(local_pool));
    memset(&extra, 0, sizeof(extra));

    /* J813/J704 DATA pair names the firmware layout (25G76, 26B123, or 26C62)
     * when both DATA windows match a known build's exact sizes. */
    if (pol.g17_data_pair_mode) {
        if (memory[7].length == AGXW_G17_DATA_SIZE_GFX_26C62 &&
            memory[8].length == AGXW_G17_DATA_SIZE_GFX1_26C62) {
            pol.region_min[4] = AGXW_G17_DATA_SIZE_GFX_26C62;
            pol.region_min[5] = AGXW_G17_DATA_SIZE_GFX1_26C62;
        } else if (memory[7].length == AGXW_G17_DATA_SIZE_GFX_26B123 &&
                   memory[8].length == AGXW_G17_DATA_SIZE_GFX1_26B123) {
            pol.region_min[4] = AGXW_G17_DATA_SIZE_GFX_26B123;
            pol.region_min[5] = AGXW_G17_DATA_SIZE_GFX1_26B123;
        }
    }

    for (size_t i = 0; i < count; i++) {
        uint32_t expected_flags =
            (!pol.has_post_office_extra && i == AGXW_UNIFIED_RESOURCES)
                ? AGXW_UNIFIED_MEMORY_COMBINEDWRITE
                : ((i >= pol.mmio_count && i < AGXW_UNIFIED_GPU_RESOURCES)
                       ? AGXW_UNIFIED_MEMORY_CACHEABLE
                       : 0u);
        if ((pol.require_nonzero_start && memory[i].start == 0u) ||
            memory[i].length == 0u ||
            memory[i].start > UINT64_MAX - memory[i].length ||
            memory[i].flags != expected_flags)
            return -2;
        if ((i < AGXW_UNIFIED_RESOURCES || !pol.has_post_office_extra) &&
            ((memory[i].start | memory[i].length) & 0x3fffu) != 0u)
            return -2;
        for (size_t j = 0; j < i; j++) {
            if (memory[i].start < memory[j].start + memory[j].length &&
                memory[j].start < memory[i].start + memory[i].length)
                return -2;
        }

        if (i < pol.mmio_count) {
            if (pol.pinned_mmio_base != NULL) {
                if (memory[i].start != pol.pinned_mmio_base[i] ||
                    memory[i].length != pol.pinned_mmio_size[i])
                    return -2;
            } else {
                uint64_t min_len = (i == 0u) ? pol.unpinned_sgx_min_len : UINT64_C(0x4000);
                if (memory[i].length < min_len ||
                    memory[i].length > (UINT64_C(64) << 20) ||
                    overlap(context, memory[i].start, memory[i].length) != 0)
                    return -2;
            }
        } else if (i < AGXW_UNIFIED_GPU_RESOURCES) {
            size_t r = i - pol.mmio_count;
            if (memory[i].start < pol.dram_min ||
                memory[i].start >= pol.dram_limit ||
                memory[i].length > pol.dram_limit - memory[i].start)
                return -3;
            if (r < 4u) {
                if (memory[i].length < pol.region_min[r] ||
                    memory[i].length > (UINT64_C(16) << 20))
                    return -3;
            } else if (pol.exact_tail_regions) {
                if (memory[i].length != pol.region_min[r])
                    return -3;
            } else {
                if (memory[i].length < pol.region_min[r] ||
                    memory[i].length > pol.tail_region_max)
                    return -3;
            }
            if (overlap(context, memory[i].start, memory[i].length) != 0)
                return -3;
        } else if (i < AGXW_UNIFIED_RESOURCES) {
            if (pol.pinned_display_board == NULL) {
                if (memory[i].length > (UINT64_C(64) << 20) ||
                    overlap(context, memory[i].start, memory[i].length) != 0)
                    return -4;
            }
        } else if (!pol.has_post_office_extra) {
            /* 17th entry: firmware-reserved contiguous GPU local pool
             * (WriteCombining, 32 MiB aligned, 32 MiB..1 GiB, inside OAS DRAM). */
            if (memory[i].start < pol.dram_min ||
                memory[i].start >= pol.dram_limit ||
                memory[i].length > pol.dram_limit - memory[i].start ||
                ((memory[i].start | memory[i].length) &
                 (AGXW_UNIFIED_LOCAL_POOL_ALIGN - 1u)) != 0u ||
                memory[i].length < AGXW_UNIFIED_LOCAL_POOL_MIN_SIZE ||
                memory[i].length > AGXW_UNIFIED_LOCAL_POOL_MAX_SIZE ||
                overlap(context, memory[i].start, memory[i].length) != 0)
                return -3;
            local_pool = memory[i];
            has_local_pool = 1u;
        } else {
            size_t e = i - AGXW_UNIFIED_RESOURCES;
            /* G18+ subpage MMIO slots:
             *   [0]=mbox_gfx, [1]=mbox_gfx1, [5]=mbox_dcp: 128 B aligned, [0x80, 0x4000]
             *   [2]=psd_sgx,  [3]=psd_gfx,   [4]=psd_gfx1: 256 B aligned, [0x100, 0x4000] */
            uint64_t min_len = (e >= 2u && e <= 4u) ? UINT64_C(0x100) : UINT64_C(0x80);
            uint64_t align_mask = min_len - 1u;
            if (((memory[i].start | memory[i].length) & align_mask) != 0u ||
                memory[i].length < min_len || memory[i].length > UINT64_C(0x4000) ||
                overlap(context, memory[i].start, memory[i].length) != 0)
                return -2;
            extra.windows[e] = memory[i];
        }

        if (i < AGXW_UNIFIED_GPU_RESOURCES) {
            result.gpu[i] = memory[i];
        } else if (i < AGXW_UNIFIED_RESOURCES) {
            size_t d = i - AGXW_UNIFIED_GPU_RESOURCES;
            if (pol.pinned_display_board != NULL) {
                display[d].start = memory[i].start;
                display[d].length = memory[i].length;
            } else {
                result.display[d].start = memory[i].start;
                result.display[d].length = memory[i].length;
            }
        }
    }

    if (pol.pinned_display_board != NULL) {
        if (asi_direct_resources_validate_ex(pol.pinned_display_board, display,
                                             ASI_DIRECT_RESOURCE_COUNT, 0,
                                             result.display) != ASI_DIRECT_OK)
            return -4;
        /* Firmware/driver order is an explicit versioned contract. */
        if (memcmp(display, result.display, sizeof(display)) != 0)
            return -4;
    }

    *out = result;
    if (local_pool_out != NULL) *local_pool_out = local_pool;
    if (has_local_pool_out != NULL) *has_local_pool_out = has_local_pool;
    if (extra_out != NULL) *extra_out = extra;
    return 0;
}

int agxw_unified_has_post_office_mailbox(
    uint32_t gpu_gen,
    const struct agxw_j804_extra_resources *extra)
{
    const struct agxw_unified_resource *po;

    if (gpu_gen < 18u || extra == NULL)
        return 0;
    po = &extra->windows[5];
    if (po->start == 0u || po->length < UINT64_C(0x80) ||
        po->length > UINT64_C(0x4000) ||
        ((po->start | po->length) & UINT64_C(0x7f)) != 0u)
        return 0;
    return 1;
}

int agxw_unified_resources_with_pool(
    const struct agxw_unified_resource *memory, size_t count,
    size_t interrupt_count, agxw_unified_ram_overlap overlap, void *context,
    struct agxw_unified_inventory *out, struct agxw_unified_resource *local_pool_out,
    uint32_t *has_local_pool_out)
{
    const struct agxw_unified_resource_profile prof = {
        AGXW_PROFILE_J813, 42u, 0u, 0u};
    return agxw_unified_resources_parse(&prof, memory, count, interrupt_count,
                                          overlap, context, out, local_pool_out,
                                          has_local_pool_out, NULL);
}

int agxw_unified_resources(const struct agxw_unified_resource *memory,
    size_t count, size_t interrupt_count, agxw_unified_ram_overlap overlap,
    void *context, struct agxw_unified_inventory *out)
{
    return agxw_unified_resources_with_pool(
        memory, count, interrupt_count, overlap, context, out, NULL, NULL);
}

int agxw_j804_unified_resources(const struct agxw_unified_resource *memory,
    size_t count, size_t interrupt_count, agxw_unified_ram_overlap overlap,
    void *context, struct agxw_unified_inventory *out,
    struct agxw_j804_extra_resources *extra_out)
{
    const struct agxw_unified_resource_profile prof = {
        AGXW_PROFILE_J804, 42u, 0u, 1u};
    return agxw_unified_resources_parse(&prof, memory, count, interrupt_count,
                                          overlap, context, out, NULL, NULL,
                                          extra_out);
}

int agxw_multi_unified_resources(const struct agxw_unified_resource *memory,
    size_t count, size_t interrupt_count, int single_asc, uint32_t oas_bits,
    agxw_unified_ram_overlap overlap, void *context,
    struct agxw_unified_inventory *out, struct agxw_unified_resource *local_pool_out,
    uint32_t *has_local_pool_out)
{
    const struct agxw_unified_resource_profile prof = {
        0u, oas_bits, single_asc ? 1u : 0u, 0u};
    return agxw_unified_resources_parse(&prof, memory, count, interrupt_count,
                                          overlap, context, out, local_pool_out,
                                          has_local_pool_out, NULL);
}
