/* SPDX-License-Identifier: MIT */
#ifndef AGXW_UNIFIED_RESOURCES_H
#define AGXW_UNIFIED_RESOURCES_H
#include <stddef.h>
#include <stdint.h>
#include "AppleDisplayDirectCore.h"
#define AGXW_UNIFIED_GPU_RESOURCES 9u
#define AGXW_UNIFIED_RESOURCES (AGXW_UNIFIED_GPU_RESOURCES + ASI_DIRECT_RESOURCE_COUNT)
#define AGXW_UNIFIED_POOL_RESOURCES (AGXW_UNIFIED_RESOURCES + 1u)
#define AGXW_J804_EXTRA_RESOURCES 6u
#define AGXW_J804_UNIFIED_RESOURCES (AGXW_UNIFIED_RESOURCES + AGXW_J804_EXTRA_RESOURCES)
#define AGXW_UNIFIED_MAX_RESOURCES AGXW_J804_UNIFIED_RESOURCES
#define AGXW_UNIFIED_MEMORY_COMBINEDWRITE 0x08u
#define AGXW_UNIFIED_MEMORY_CACHEABLE 0x20u
/* Option A (j813-mu-gpu-pool): 17th AURA8171 QWordMemory resource is the
 * firmware-reserved contiguous GPU local pool (WriteCombining, ReadWrite,
 * 32 MiB aligned, 32 MiB..1 GiB, 42-bit DRAM, disjoint from OS RAM). */
#define AGXW_UNIFIED_LOCAL_POOL_ALIGN (UINT64_C(32) << 20)
#define AGXW_UNIFIED_LOCAL_POOL_MIN_SIZE (UINT64_C(32) << 20)
#define AGXW_UNIFIED_LOCAL_POOL_MAX_SIZE (UINT64_C(1) << 30)
struct agxw_unified_resource {
    uint64_t start, length;
    uint32_t flags;
};
struct agxw_unified_inventory {
    struct agxw_unified_resource gpu[AGXW_UNIFIED_GPU_RESOURCES];
    struct asi_direct_range display[ASI_DIRECT_RESOURCE_COUNT];
};
/* G18+ (T8152 / M6 family) disjoint subpage MMIOs appended to _CRS indices
 * 16..21: [0]=mbox_gfx, [1]=mbox_gfx1, [2]=psd_sgx, [3]=psd_gfx,
 * [4]=psd_gfx1, [5]=mbox_dcp. Kept out of struct agxw_unified_inventory so
 * frozen AGXW_ADAPTER offsets never move. */
struct agxw_j804_extra_resources {
    struct agxw_unified_resource windows[AGXW_J804_EXTRA_RESOURCES];
};
/* Capability descriptor for the unified profile-driven _CRS parser
 * (agxw_unified_resources_parse) and walker (agxw_unified_resource_walk_profile).
 * Keeps agxw_unified_resources.c free of link-time dependencies on agxw_profile.c. */
struct agxw_unified_resource_profile {
    uint32_t profile_id;       /* enum agxw_profile_id (0 = generic multi-SoC) */
    uint32_t oas_bits;         /* physical address width (e.g. 40, 42, 44) */
    uint8_t single_asc;        /* 1 = 2 GPU MMIO + 7 carveouts, 0 = 3 + 6 */
    uint8_t uses_post_office;  /* 1 = G18+ 22-window layout (6 subpage extras) */
};
/* Return 0 only when the complete range is known not to overlap OS RAM.
 * Unknown/error is negative and refuses admission. No MMIO is touched. */
typedef int (*agxw_unified_ram_overlap)(void *, uint64_t, uint64_t);
/* The translated CM_RESOURCE_LIST as Windows keeps it (WDK layout, 4-byte
 * packing): ULONG Count; INTERFACE_TYPE; ULONG BusNumber; USHORT Version,
 * Revision; ULONG partial Count (20 bytes), then 20-byte partial descriptors
 * (UCHAR Type, UCHAR ShareDisposition, USHORT Flags, a 16-byte union whose
 * Memory form is LARGE_INTEGER Start at +4 and ULONG Length at +12). The km
 * asserts this layout at compile time (AppleAgxWddmUnified.c). */
#define AGXW_UNIFIED_CM_LIST_HEADER_BYTES 20u
#define AGXW_UNIFIED_CM_DESCRIPTOR_BYTES 20u
#define AGXW_UNIFIED_CM_TYPE_INTERRUPT 2u
#define AGXW_UNIFIED_CM_TYPE_MEMORY 3u
#define AGXW_UNIFIED_CM_TYPE_DEVICE_PRIVATE 129u
#define AGXW_UNIFIED_MAX_INTERRUPTS 3u
/* RESOURCE-WALK-FAILURES.md: exactly one full list; device-private entries
 * skipped wherever they are (Windows' ACPI driver follows each memory entry
 * with one); 0..3 CmResourceTypeInterrupt entries (GFX 998, GFX1 999 ASCWrap
 * v6 mailbox IRQs, optional DCP 779 ASC v4 mailbox IRQ); 16 (legacy), 17
 * (GPUP local pool), or 22 (G18+ post-office) memory entries, recorded in
 * their own order (memory[i] is the i-th MEMORY entry, never descriptor i);
 * any other type or >3 interrupts refuses. Reads only the `bytes` given. */
#define AGXW_UNIFIED_CM_MAX_PARTIALS 64u /* RESOURCE-WALK-FAILURES.md DG2 */
/* What the walk saw, for AgxwResourceWalkV1 (DG1). Counts only. */
enum agxw_unified_walk_code {
    AGXW_UNIFIED_WALK_OK = 0,
    AGXW_UNIFIED_WALK_ARGUMENT = 1,     /* no list, or shorter than its header */
    AGXW_UNIFIED_WALK_LISTS = 2,        /* not exactly one full list */
    AGXW_UNIFIED_WALK_CAP = 3,          /* partial count above AGXW_UNIFIED_CM_MAX_PARTIALS */
    AGXW_UNIFIED_WALK_TRUNCATED = 4,    /* partial count beyond the list's bytes */
    AGXW_UNIFIED_WALK_OTHER_TYPE = 5,   /* neither memory nor device-private */
    AGXW_UNIFIED_WALK_TOO_MANY = 6,     /* memory count above profile cap */
    AGXW_UNIFIED_WALK_BAD_START = 7,    /* a memory start of 0 or above INT64_MAX */
    AGXW_UNIFIED_WALK_TOO_FEW = 8       /* fewer memory entries than profile minimum */
};
struct agxw_unified_walk_report {
    uint32_t code;
    uint32_t full_lists;      /* the list's Count */
    uint32_t partials;        /* the full list's partial Count */
    uint32_t memory;          /* memory entries seen */
    uint32_t private_entries; /* device-private entries skipped */
    uint32_t other;           /* entries of any other type seen */
    uint32_t first_bad_index; /* the refusing entry, UINT32_MAX for none */
    uint32_t first_bad_type;
};
/* Profile-driven unified _CRS walk (16..17 entries standard, 22 entries G18+
 * post-office) and single unified resource parser covering J313, J514s, J516c,
 * J813/J704, J804/T606x, and all generic M1-M6 multi-SoC profiles. */
int agxw_unified_resource_walk_profile(int uses_post_office,
    const uint8_t *list, size_t bytes,
    struct agxw_unified_resource memory[AGXW_UNIFIED_MAX_RESOURCES],
    size_t *count, size_t *interrupt_count,
    struct agxw_unified_walk_report *report);
int agxw_unified_resources_parse(
    const struct agxw_unified_resource_profile *profile,
    const struct agxw_unified_resource *memory, size_t count,
    size_t interrupt_count, agxw_unified_ram_overlap overlap, void *context,
    struct agxw_unified_inventory *out,
    struct agxw_unified_resource *local_pool_out,
    uint32_t *has_local_pool_out,
    struct agxw_j804_extra_resources *extra_out);
/* General G18+ (gpu_gen >= 18) post-office DCP mailbox capability check derived
 * from GPU generation and the 6th extra _CRS window (windows[5] = mbox_dcp). */
int agxw_unified_has_post_office_mailbox(
    uint32_t gpu_gen,
    const struct agxw_j804_extra_resources *extra);
/* Thin compatibility shims delegating to the unified walker/parser above for
 * existing host and integration test callers. */
int agxw_unified_resource_walk_ex(const uint8_t *list, size_t bytes,
    struct agxw_unified_resource memory[AGXW_UNIFIED_POOL_RESOURCES], size_t *count,
    size_t *interrupt_count, struct agxw_unified_walk_report *report);
int agxw_unified_resource_walk(const uint8_t *list, size_t bytes,
    struct agxw_unified_resource memory[AGXW_UNIFIED_POOL_RESOURCES], size_t *count,
    struct agxw_unified_walk_report *report);
int agxw_unified_resource_walk_j804(const uint8_t *list, size_t bytes,
    struct agxw_unified_resource memory[AGXW_J804_UNIFIED_RESOURCES], size_t *count,
    size_t *interrupt_count, struct agxw_unified_walk_report *report);
int agxw_unified_resources(const struct agxw_unified_resource *memory,
    size_t count, size_t interrupt_count, agxw_unified_ram_overlap overlap,
    void *context, struct agxw_unified_inventory *out);
int agxw_unified_resources_with_pool(
    const struct agxw_unified_resource *memory, size_t count,
    size_t interrupt_count, agxw_unified_ram_overlap overlap, void *context,
    struct agxw_unified_inventory *out, struct agxw_unified_resource *local_pool_out,
    uint32_t *has_local_pool_out);
int agxw_j804_unified_resources(const struct agxw_unified_resource *memory,
    size_t count, size_t interrupt_count, agxw_unified_ram_overlap overlap,
    void *context, struct agxw_unified_inventory *out,
    struct agxw_j804_extra_resources *extra_out);
int agxw_multi_unified_resources(const struct agxw_unified_resource *memory,
    size_t count, size_t interrupt_count, int single_asc, uint32_t oas_bits,
    agxw_unified_ram_overlap overlap, void *context,
    struct agxw_unified_inventory *out, struct agxw_unified_resource *local_pool_out,
    uint32_t *has_local_pool_out);
#endif
