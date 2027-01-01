/* SPDX-License-Identifier: MIT */
/* Host tests for J813 unified AURA8171 16-resource (legacy) and 17-resource
 * (Option A 1 GiB reserved GPU local pool) walk and admission validation. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_unified_resources.h"
#include "agxw_agx3_boot.h"
#include "agxw_g14_v27_2_abi.h"
#include "agxw_g18_boot.h"
#include "agxw_profile.h"

static int g_checks;

static void check(int condition, const char *what)
{
    g_checks++;
    if (!condition) {
        printf("agxw-j813-resources: FAIL: %s\n", what);
        exit(1);
    }
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void wr64(uint8_t *p, uint64_t v)
{
    wr32(p, (uint32_t)(v & UINT32_MAX));
    wr32(p + 4, (uint32_t)(v >> 32));
}

/* Exact Boot 158 J813 AURA8171 16 memory descriptors + Mu GPUP 17th entry. */
static const struct agxw_unified_resource k_valid_17[17] = {
    /* 0..2: GPU MMIO */
    {UINT64_C(0x580000000), UINT64_C(0x1000000), 0u},
    {UINT64_C(0x582600000), UINT64_C(0x88000), 0u},
    {UINT64_C(0x582e00000), UINT64_C(0x88000), 0u},
    /* 3..8: GPU reserved regions (Cacheable) */
    {UINT64_C(0x103fff30000), UINT64_C(0x4000), AGXW_UNIFIED_MEMORY_CACHEABLE},
    {UINT64_C(0x103fffb8000), UINT64_C(0x4000), AGXW_UNIFIED_MEMORY_CACHEABLE},
    {UINT64_C(0x103fff38000), UINT64_C(0x80000), AGXW_UNIFIED_MEMORY_CACHEABLE},
    {UINT64_C(0x103fff34000), UINT64_C(0x4000), AGXW_UNIFIED_MEMORY_CACHEABLE},
    {UINT64_C(0x1000249c000), UINT64_C(0x134000), AGXW_UNIFIED_MEMORY_CACHEABLE},
    {UINT64_C(0x100025d0000), UINT64_C(0x130000), AGXW_UNIFIED_MEMORY_CACHEABLE},
    /* 9..15: Display MMIO */
    {UINT64_C(0x284000000), UINT64_C(0xb1c000), 0u},
    {UINT64_C(0x286240000), UINT64_C(0x10000), 0u},
    {UINT64_C(0x286300000), UINT64_C(0xc000), 0u},
    {UINT64_C(0x286340000), UINT64_C(0x20000), 0u},
    {UINT64_C(0x2863ac000), UINT64_C(0x4000), 0u},
    {UINT64_C(0x286800000), UINT64_C(0x800000), 0u},
    {UINT64_C(0x382700000), UINT64_C(0x114000), 0u},
    /* 16: Option A 1 GiB reserved GPU local pool (WriteCombining, 32 MiB aligned) */
    {UINT64_C(0x10394000000), UINT64_C(0x40000000), AGXW_UNIFIED_MEMORY_COMBINEDWRITE},
};

struct overlap_ctx {
    uint64_t ram_base;
    uint64_t ram_len;
    int force_error;
    unsigned calls;
};

static int test_ram_overlap(void *ctx_ptr, uint64_t base, uint64_t len)
{
    struct overlap_ctx *ctx = (struct overlap_ctx *)ctx_ptr;

    ctx->calls++;
    if (ctx->force_error)
        return -1;
    if (ctx->ram_len == 0u)
        return 0;
    if (base < ctx->ram_base + ctx->ram_len && ctx->ram_base < base + len)
        return 1;
    return 0;
}

static size_t build_cm_list(uint8_t *buf, size_t cap,
                            const struct agxw_unified_resource *res, size_t count,
                            int interleave_private)
{
    uint32_t partials = (uint32_t)(interleave_private ? count * 2u : count);
    size_t total = AGXW_UNIFIED_CM_LIST_HEADER_BYTES +
                   (size_t)partials * AGXW_UNIFIED_CM_DESCRIPTOR_BYTES;
    uint32_t out_idx = 0u;
    size_t i;

    check(total <= cap, "cm list buffer fits");
    memset(buf, 0, total);
    wr32(buf + 0, 1u); /* full list Count = 1 */
    wr32(buf + 16, partials);
    for (i = 0u; i < count; i++) {
        uint8_t *d = buf + AGXW_UNIFIED_CM_LIST_HEADER_BYTES +
                     (size_t)out_idx * AGXW_UNIFIED_CM_DESCRIPTOR_BYTES;
        d[0] = (uint8_t)AGXW_UNIFIED_CM_TYPE_MEMORY;
        d[1] = 1u;
        d[2] = (uint8_t)(res[i].flags & 0xffu);
        d[3] = (uint8_t)((res[i].flags >> 8) & 0xffu);
        wr64(d + 4, res[i].start);
        wr32(d + 12, (uint32_t)res[i].length);
        out_idx++;
        if (interleave_private) {
            uint8_t *p = buf + AGXW_UNIFIED_CM_LIST_HEADER_BYTES +
                         (size_t)out_idx * AGXW_UNIFIED_CM_DESCRIPTOR_BYTES;
            p[0] = (uint8_t)AGXW_UNIFIED_CM_TYPE_DEVICE_PRIVATE;
            out_idx++;
        }
    }
    return total;
}

static void test_walk_16_and_17(void)
{
    uint8_t list[AGXW_UNIFIED_CM_LIST_HEADER_BYTES +
                 AGXW_UNIFIED_CM_MAX_PARTIALS * AGXW_UNIFIED_CM_DESCRIPTOR_BYTES];
    struct agxw_unified_resource mem[AGXW_UNIFIED_POOL_RESOURCES];
    struct agxw_unified_resource eighteen[18];
    struct agxw_unified_walk_report report;
    size_t count = 0u;
    size_t bytes;

    /* 16 resources (legacy 094f1e5 Mu) with ACPI device-private pairs. */
    bytes = build_cm_list(list, sizeof(list), k_valid_17, 16u, 1);
    check(agxw_unified_resource_walk(list, bytes, mem, &count, &report) == 0,
          "16-resource legacy list accepted by walk");
    check(count == 16u && report.code == AGXW_UNIFIED_WALK_OK &&
              report.memory == 16u && report.private_entries == 16u,
          "16-resource walk reports exact counts");

    /* 17 resources (GPUP 5c049a3 Mu) with ACPI device-private pairs (34 partials). */
    bytes = build_cm_list(list, sizeof(list), k_valid_17, 17u, 1);
    check(agxw_unified_resource_walk(list, bytes, mem, &count, &report) == 0,
          "17-resource GPUP list accepted by walk");
    check(count == 17u && report.code == AGXW_UNIFIED_WALK_OK &&
              report.memory == 17u && report.private_entries == 17u &&
              report.partials == 34u,
          "17-resource walk reports exact counts");
    check(mem[16].start == UINT64_C(0x10394000000) &&
              mem[16].length == UINT64_C(0x40000000) &&
              mem[16].flags == AGXW_UNIFIED_MEMORY_COMBINEDWRITE,
          "17th resource preserves exact pool base, size, and WC flags");

    /* 15 resources still rejected TOO_FEW. */
    bytes = build_cm_list(list, sizeof(list), k_valid_17, 15u, 1);
    check(agxw_unified_resource_walk(list, bytes, mem, &count, &report) < 0 &&
              report.code == AGXW_UNIFIED_WALK_TOO_FEW && count == 0u,
          "15-resource list rejected TOO_FEW");

    /* 18 resources rejected TOO_MANY. */
    memcpy(eighteen, k_valid_17, sizeof(k_valid_17));
    eighteen[17] = k_valid_17[16];
    eighteen[17].start = UINT64_C(0x10200000000);
    bytes = build_cm_list(list, sizeof(list), eighteen, 18u, 1);
    check(agxw_unified_resource_walk(list, bytes, mem, &count, &report) < 0 &&
              report.code == AGXW_UNIFIED_WALK_TOO_MANY &&
              report.memory == 18u && report.first_bad_index == 34u &&
              count == 0u,
          "18-resource list rejected TOO_MANY at 18th memory entry");
}

static void test_unified_resources_16_and_17(void)
{
    struct agxw_unified_resource res[17];
    struct agxw_unified_resource local_pool;
    uint32_t has_local_pool = 99u;
    struct agxw_unified_inventory inv;
    struct overlap_ctx ctx;

    /* Legacy 16-resource validation: backwards compatible, has_local_pool == 0. */
    memset(&ctx, 0, sizeof(ctx));
    check(agxw_unified_resources_with_pool(
              k_valid_17, 16u, 0u, test_ram_overlap, &ctx,
              &inv, &local_pool, &has_local_pool) == 0,
          "16-resource unified admission succeeds");
    check(has_local_pool == 0u && local_pool.start == 0u &&
              local_pool.length == 0u && ctx.calls == 6u,
          "16-resource admission leaves local_pool absent");

    /* Valid 17-resource GPUP admission: exact 1 GiB pool. */
    memset(&ctx, 0, sizeof(ctx));
    check(agxw_unified_resources_with_pool(
              k_valid_17, 17u, 0u, test_ram_overlap, &ctx,
              &inv, &local_pool, &has_local_pool) == 0,
          "17-resource GPUP admission succeeds");
    check(has_local_pool == 1u &&
              local_pool.start == UINT64_C(0x10394000000) &&
              local_pool.length == UINT64_C(0x40000000) &&
              local_pool.flags == AGXW_UNIFIED_MEMORY_COMBINEDWRITE &&
              ctx.calls == 7u,
          "17-resource admission records pool and checks OS RAM overlap");

    /* Legacy 6-arg wrapper also accepts 17 resources cleanly. */
    memset(&ctx, 0, sizeof(ctx));
    check(agxw_unified_resources(
              k_valid_17, 17u, 0u, test_ram_overlap, &ctx, &inv) == 0 &&
              ctx.calls == 7u,
          "6-arg agxw_unified_resources accepts valid 17-resource list");

    /* 26B123 (macOS 27.2 firmware): both DATA windows at that build's exact
     * sizes are admitted; one of each layout is refused. */
    memcpy(res, k_valid_17, sizeof(res));
    res[7].length = AGXW_G17_DATA_SIZE_GFX_26B123;
    res[8].length = AGXW_G17_DATA_SIZE_GFX1_26B123;
    memset(&ctx, 0, sizeof(ctx));
    check(agxw_unified_resources_with_pool(
              res, 16u, 0u, test_ram_overlap, &ctx,
              &inv, &local_pool, &has_local_pool) == 0 &&
              inv.gpu[7].length == AGXW_G17_DATA_SIZE_GFX_26B123 &&
              inv.gpu[8].length == AGXW_G17_DATA_SIZE_GFX1_26B123,
          "26B123 DATA pair admitted");
    memcpy(res, k_valid_17, sizeof(res));
    res[7].length = AGXW_G17_DATA_SIZE_GFX_26B123;
    check(agxw_unified_resources_with_pool(
              res, 16u, 0u, test_ram_overlap, &ctx,
              &inv, &local_pool, &has_local_pool) == -3,
          "26B123 GFX DATA with a 25G76 GFX1 DATA refused");
    memcpy(res, k_valid_17, sizeof(res));
    res[8].length = AGXW_G17_DATA_SIZE_GFX1_26B123;
    check(agxw_unified_resources_with_pool(
              res, 16u, 0u, test_ram_overlap, &ctx,
              &inv, &local_pool, &has_local_pool) == -3,
          "25G76 GFX DATA with a 26B123 GFX1 DATA refused");

    /* Valid smaller aligned pool sizes (32 MiB, 256 MiB, 512 MiB). */
    memcpy(res, k_valid_17, sizeof(res));
    res[16].length = UINT64_C(0x02000000); /* 32 MiB */
    memset(&ctx, 0, sizeof(ctx));
    check(agxw_unified_resources_with_pool(
              res, 17u, 0u, test_ram_overlap, &ctx,
              &inv, &local_pool, &has_local_pool) == 0 &&
              has_local_pool == 1u && local_pool.length == UINT64_C(0x02000000),
          "32 MiB minimum aligned pool accepted");
    res[16].length = UINT64_C(0x10000000); /* 256 MiB */
    check(agxw_unified_resources_with_pool(
              res, 17u, 0u, test_ram_overlap, &ctx,
              &inv, &local_pool, &has_local_pool) == 0 &&
              local_pool.length == UINT64_C(0x10000000),
          "256 MiB aligned pool accepted");

    /* S7: RAM overlap on pool MUST fail closed. */
    memset(&ctx, 0, sizeof(ctx));
    ctx.ram_base = UINT64_C(0x103a0000000);
    ctx.ram_len = UINT64_C(0x10000);
    check(agxw_unified_resources_with_pool(
              k_valid_17, 17u, 0u, test_ram_overlap, &ctx,
              &inv, &local_pool, &has_local_pool) < 0 &&
              has_local_pool == 0u,
          "S7: pool overlapping OS RAM is rejected with zeroed output");

    /* S7: unknown RAM overlap error MUST fail closed. */
    memset(&ctx, 0, sizeof(ctx));
    ctx.force_error = 1;
    check(agxw_unified_resources(k_valid_17, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "S7: RAM overlap callback error fails closed");

    /* S7: pool overlapping an earlier GPU region is rejected. */
    memcpy(res, k_valid_17, sizeof(res));
    res[16].start = UINT64_C(0x103c0000000); /* [0x103c0000000, 0x10400000000) overlaps gpu[3..6] */
    memset(&ctx, 0, sizeof(ctx));
    check(agxw_unified_resources(res, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "S7: pool overlapping GPU reserved region is rejected");

    /* S8: pool with CACHEABLE (WB) or wrong flags MUST be rejected. */
    memcpy(res, k_valid_17, sizeof(res));
    res[16].flags = AGXW_UNIFIED_MEMORY_CACHEABLE;
    check(agxw_unified_resources(res, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "S8: WB/Cacheable pool resource is rejected");
    res[16].flags = 0u;
    check(agxw_unified_resources(res, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "S8: zero-flag pool resource is rejected");
    res[16].flags = AGXW_UNIFIED_MEMORY_COMBINEDWRITE | AGXW_UNIFIED_MEMORY_CACHEABLE;
    check(agxw_unified_resources(res, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "S8: combined WB+WC pool resource is rejected");
    res[16].flags = AGXW_UNIFIED_MEMORY_COMBINEDWRITE | 0x01u; /* ReadOnly */
    check(agxw_unified_resources(res, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "ReadOnly pool resource is rejected");

    /* Alignment: must be 32 MiB aligned (both start and length). */
    memcpy(res, k_valid_17, sizeof(res));
    res[16].start = UINT64_C(0x10394010000); /* 64 KiB aligned, not 32 MiB */
    check(agxw_unified_resources(res, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "non-32-MiB-aligned pool start is rejected");
    memcpy(res, k_valid_17, sizeof(res));
    res[16].length = UINT64_C(0x3ff00000);
    check(agxw_unified_resources(res, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "non-32-MiB-aligned pool size is rejected");

    /* Size bounds: < 32 MiB or > 1 GiB rejected. */
    memcpy(res, k_valid_17, sizeof(res));
    res[16].length = UINT64_C(0x01000000); /* 16 MiB */
    check(agxw_unified_resources(res, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "sub-32-MiB pool is rejected");
    res[16].length = UINT64_C(0x42000000); /* > 1 GiB */
    check(agxw_unified_resources(res, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "over-1-GiB pool is rejected");

    /* 42-bit DRAM address bounds. */
    memcpy(res, k_valid_17, sizeof(res));
    res[16].start = UINT64_C(0x08000000000); /* below 1 TiB DRAM */
    check(agxw_unified_resources(res, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "pool below DRAM base 0x10000000000 is rejected");
    res[16].start = (UINT64_C(1) << 42) - UINT64_C(0x20000000);
    res[16].length = UINT64_C(0x40000000); /* crosses 2^42 */
    check(agxw_unified_resources(res, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "pool crossing 42-bit physical bound is rejected");

    /* Duplicate SGX MMIO as 17th entry (like old memory-17 fixture) rejected. */
    memcpy(res, k_valid_17, sizeof(res));
    res[16] = k_valid_17[0];
    check(agxw_unified_resources(res, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "duplicate MMIO as 17th entry is rejected");

    /* 18 resources rejected by unified_resources too. */
    check(agxw_unified_resources(k_valid_17, 18u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "count 18 rejected by unified_resources");

    /* 0..3 hardware interrupts accepted (GFX 998, GFX1 999, DCP 779); 4 rejected. */
    memset(&ctx, 0, sizeof(ctx));
    check(agxw_unified_resources_with_pool(
              k_valid_17, 17u, 1u, test_ram_overlap, &ctx,
              &inv, &local_pool, &has_local_pool) == 0 &&
              has_local_pool == 1u,
          "17-resource + 1 IRQ admitted");
    check(agxw_unified_resources_with_pool(
              k_valid_17, 17u, 2u, test_ram_overlap, &ctx,
              &inv, &local_pool, &has_local_pool) == 0 &&
              has_local_pool == 1u,
          "17-resource + 2 IRQs (GFX 998 + GFX1 999) admitted");
    check(agxw_unified_resources_with_pool(
              k_valid_17, 17u, 3u, test_ram_overlap, &ctx,
              &inv, &local_pool, &has_local_pool) == 0 &&
              has_local_pool == 1u,
          "17-resource + 3 IRQs (GFX 998 + GFX1 999 + DCP 779) admitted");
    check(agxw_unified_resources_with_pool(
              k_valid_17, 17u, 4u, test_ram_overlap, &ctx,
              &inv, &local_pool, &has_local_pool) < 0 &&
              has_local_pool == 0u,
          "17-resource + 4 IRQs rejected");
}

static void test_walk_interrupts(void)
{
    uint8_t list[AGXW_UNIFIED_CM_LIST_HEADER_BYTES +
                 AGXW_UNIFIED_CM_MAX_PARTIALS * AGXW_UNIFIED_CM_DESCRIPTOR_BYTES];
    struct agxw_unified_resource mem[AGXW_UNIFIED_POOL_RESOURCES];
    struct agxw_unified_walk_report report;
    size_t count = 0u, irqs = 99u;
    size_t bytes;

    /* 17 memory + 17 private + 2 interrupts (998, 999) = 36 partials. */
    bytes = build_cm_list(list, sizeof(list), k_valid_17, 17u, 1);
    wr32(list + 16, 36u);
    memset(list + bytes, 0, 2u * AGXW_UNIFIED_CM_DESCRIPTOR_BYTES);
    list[bytes + 0] = (uint8_t)AGXW_UNIFIED_CM_TYPE_INTERRUPT;
    list[bytes + AGXW_UNIFIED_CM_DESCRIPTOR_BYTES + 0] = (uint8_t)AGXW_UNIFIED_CM_TYPE_INTERRUPT;
    bytes += 2u * AGXW_UNIFIED_CM_DESCRIPTOR_BYTES;
    check(agxw_unified_resource_walk_ex(list, bytes, mem, &count, &irqs, &report) == 0 &&
              count == 17u && irqs == 2u && report.code == AGXW_UNIFIED_WALK_OK,
          "17 memory + 2 interrupt descriptors accepted");

    /* 3rd interrupt descriptor (DCP GSIV 779) MUST be accepted. */
    wr32(list + 16, 37u);
    memset(list + bytes, 0, AGXW_UNIFIED_CM_DESCRIPTOR_BYTES);
    list[bytes + 0] = (uint8_t)AGXW_UNIFIED_CM_TYPE_INTERRUPT;
    bytes += AGXW_UNIFIED_CM_DESCRIPTOR_BYTES;
    check(agxw_unified_resource_walk_ex(list, bytes, mem, &count, &irqs, &report) == 0 &&
              count == 17u && irqs == 3u && report.code == AGXW_UNIFIED_WALK_OK,
          "17 memory + 3 interrupt descriptors accepted");

    /* 4th interrupt descriptor MUST be rejected. */
    wr32(list + 16, 38u);
    memset(list + bytes, 0, AGXW_UNIFIED_CM_DESCRIPTOR_BYTES);
    list[bytes + 0] = (uint8_t)AGXW_UNIFIED_CM_TYPE_INTERRUPT;
    bytes += AGXW_UNIFIED_CM_DESCRIPTOR_BYTES;
    check(agxw_unified_resource_walk_ex(list, bytes, mem, &count, &irqs, &report) < 0 &&
              report.code == AGXW_UNIFIED_WALK_OTHER_TYPE &&
              report.first_bad_type == AGXW_UNIFIED_CM_TYPE_INTERRUPT &&
              count == 0u && irqs == 0u,
          "4th interrupt descriptor rejected");

    /* Non-memory / non-interrupt (Port = 1) still rejected. */
    bytes = build_cm_list(list, sizeof(list), k_valid_17, 17u, 1);
    wr32(list + 16, 35u);
    memset(list + bytes, 0, AGXW_UNIFIED_CM_DESCRIPTOR_BYTES);
    list[bytes + 0] = 1u; /* CmResourceTypePort */
    bytes += AGXW_UNIFIED_CM_DESCRIPTOR_BYTES;
    check(agxw_unified_resource_walk_ex(list, bytes, mem, &count, &irqs, &report) < 0 &&
              report.code == AGXW_UNIFIED_WALK_OTHER_TYPE && report.first_bad_type == 1u,
          "CmResourceTypePort rejected");
}

static void test_post_office_capability(void)
{
    struct agxw_j804_extra_resources extra;
    struct asi_direct_range po_windows[ASI_DIRECT_RESOURCE_COUNT + 1u];
    uint64_t mbox_phys = 0u;
    uint32_t mbox_len = 0u;
    uint8_t is_po = 0u;

    memset(&extra, 0, sizeof(extra));
    extra.windows[5].start = UINT64_C(0x316020500);
    extra.windows[5].length = UINT64_C(0x80);

    /* M1: Works for any gpu_gen >= 18 (J804 T8152, M6 Pro/Max T606x, future G19+). */
    check(agxw_unified_has_post_office_mailbox(18u, &extra) == 1,
          "M1: gpu_gen == 18 with valid extra[5] enables post-office mailbox");
    check(agxw_unified_has_post_office_mailbox(19u, &extra) == 1,
          "M1: gpu_gen == 19 with valid extra[5] enables post-office mailbox");

    /* M2: Never fires for G13..G17 even if extra[5] is populated. */
    check(agxw_unified_has_post_office_mailbox(0u, &extra) == 0,
          "M2: gpu_gen == 0 refuses post-office mailbox");
    check(agxw_unified_has_post_office_mailbox(13u, &extra) == 0 &&
              agxw_unified_has_post_office_mailbox(15u, &extra) == 0 &&
              agxw_unified_has_post_office_mailbox(17u, &extra) == 0,
          "M2: G13..G17 refuse post-office mailbox");

    /* M3: Missing / malformed extra[5] refused on G18+. */
    check(agxw_unified_has_post_office_mailbox(18u, NULL) == 0,
          "M3: NULL extra refused");
    extra.windows[5].start = 0u;
    check(agxw_unified_has_post_office_mailbox(18u, &extra) == 0,
          "M3: zero start refused");
    extra.windows[5].start = UINT64_C(0x316020500);
    extra.windows[5].length = UINT64_C(0x40);
    check(agxw_unified_has_post_office_mailbox(18u, &extra) == 0,
          "M3: length < 0x80 refused");
    extra.windows[5].length = UINT64_C(0x8000);
    check(agxw_unified_has_post_office_mailbox(18u, &extra) == 0,
          "M3: length > 0x4000 refused");
    extra.windows[5].start = UINT64_C(0x316020540); /* not 128-byte aligned */
    extra.windows[5].length = UINT64_C(0x80);
    check(agxw_unified_has_post_office_mailbox(18u, &extra) == 0,
          "M3: unaligned start refused");
    extra.windows[5].start = UINT64_C(0x316020500);
    extra.windows[5].length = UINT64_C(0xc0); /* not 128-byte aligned */
    check(agxw_unified_has_post_office_mailbox(18u, &extra) == 0,
          "M3: unaligned length refused");

    /* M4: Shifted synthetic M6 Pro/Max (T606x) windows resolve via
     * agxw_unified_has_post_office_mailbox + asi_dcp_resolve_mailbox_from_windows
     * without matching J804 pinned PAs. */
    memset(po_windows, 0, sizeof(po_windows));
    po_windows[0].start = UINT64_C(0x484000000); po_windows[0].length = UINT64_C(0xb1c000);
    po_windows[1].start = UINT64_C(0x486240000); po_windows[1].length = UINT64_C(0x10000);
    po_windows[2].start = UINT64_C(0x486300000); po_windows[2].length = UINT64_C(0xc000);
    po_windows[3].start = UINT64_C(0x486340000); po_windows[3].length = UINT64_C(0x20000);
    po_windows[4].start = UINT64_C(0x4863ac000); po_windows[4].length = UINT64_C(0x4000);
    po_windows[5].start = UINT64_C(0x486800000); po_windows[5].length = UINT64_C(0x800000);
    po_windows[6].start = UINT64_C(0x403a10000); po_windows[6].length = UINT64_C(0x4000);
    extra.windows[5].start = UINT64_C(0x416020500);
    extra.windows[5].length = UINT64_C(0x80);
    po_windows[ASI_DIRECT_RESOURCE_COUNT].start = extra.windows[5].start;
    po_windows[ASI_DIRECT_RESOURCE_COUNT].length = extra.windows[5].length;
    check(agxw_unified_has_post_office_mailbox(18u, &extra) == 1 &&
              asi_dcp_resolve_mailbox_from_windows(
                  po_windows, ASI_DIRECT_RESOURCE_COUNT + 1u, 18u,
                  &mbox_phys, &mbox_len, &is_po) &&
              mbox_phys == UINT64_C(0x416020500) &&
              mbox_len == 0x80u && is_po == 1u,
          "M4: synthetic shifted G18 M6 Pro/Max post-office resolves cleanly");
}

static void fill_single_asc_fixture(
    struct agxw_unified_resource out[AGXW_UNIFIED_RESOURCES],
    uint64_t sgx_base, uint64_t sgx_len, uint64_t asc_base, uint64_t asc_len,
    uint64_t dram_base, uint64_t text_len, uint64_t data_len, uint64_t ro_len,
    const struct asi_dcp_board_config *board)
{
    memset(out, 0, AGXW_UNIFIED_RESOURCES * sizeof(*out));
    out[0] = (struct agxw_unified_resource){sgx_base, sgx_len, 0u};
    out[1] = (struct agxw_unified_resource){asc_base, asc_len, 0u};
    out[2] = (struct agxw_unified_resource){dram_base + UINT64_C(0x000000), 0x4000u, AGXW_UNIFIED_MEMORY_CACHEABLE};
    out[3] = (struct agxw_unified_resource){dram_base + UINT64_C(0x010000), 0x4000u, AGXW_UNIFIED_MEMORY_CACHEABLE};
    out[4] = (struct agxw_unified_resource){dram_base + UINT64_C(0x020000), 0x40000u, AGXW_UNIFIED_MEMORY_CACHEABLE};
    out[5] = (struct agxw_unified_resource){dram_base + UINT64_C(0x080000), 0x4000u, AGXW_UNIFIED_MEMORY_CACHEABLE};
    out[6] = (struct agxw_unified_resource){dram_base + UINT64_C(0x100000), text_len, AGXW_UNIFIED_MEMORY_CACHEABLE};
    out[7] = (struct agxw_unified_resource){dram_base + UINT64_C(0x300000), data_len, AGXW_UNIFIED_MEMORY_CACHEABLE};
    out[8] = (struct agxw_unified_resource){dram_base + UINT64_C(0x500000), ro_len, AGXW_UNIFIED_MEMORY_CACHEABLE};
    for (size_t i = 0; i < ASI_DIRECT_RESOURCE_COUNT; i++) {
        out[AGXW_UNIFIED_GPU_RESOURCES + i].start = board->windows[i].start;
        out[AGXW_UNIFIED_GPU_RESOURCES + i].length = board->windows[i].length;
        out[AGXW_UNIFIED_GPU_RESOURCES + i].flags = 0u;
    }
}

static void fill_j804_fixture(struct agxw_unified_resource out[AGXW_J804_UNIFIED_RESOURCES],
                              uint64_t mmio_shift)
{
    memset(out, 0, AGXW_J804_UNIFIED_RESOURCES * sizeof(*out));
    out[0] = (struct agxw_unified_resource){AGXW_G18_SGX_BASE + mmio_shift, AGXW_G18_SGX_SIZE, 0u};
    out[1] = (struct agxw_unified_resource){AGXW_G18_GFX_WRAPPER_BASE + mmio_shift, AGXW_G18_WRAPPER_SIZE, 0u};
    out[2] = (struct agxw_unified_resource){AGXW_G18_GFX1_WRAPPER_BASE + mmio_shift, AGXW_G18_WRAPPER_SIZE, 0u};
    out[3] = (struct agxw_unified_resource){UINT64_C(0x103fff00000), 0x4000u, AGXW_UNIFIED_MEMORY_CACHEABLE};
    out[4] = (struct agxw_unified_resource){UINT64_C(0x103fff10000), 0x4000u, AGXW_UNIFIED_MEMORY_CACHEABLE};
    out[5] = (struct agxw_unified_resource){UINT64_C(0x103fff20000), 0x80000u, AGXW_UNIFIED_MEMORY_CACHEABLE};
    out[6] = (struct agxw_unified_resource){UINT64_C(0x103fffa0000), 0x4000u, AGXW_UNIFIED_MEMORY_CACHEABLE};
    out[7] = (struct agxw_unified_resource){UINT64_C(0x10300000000), AGXW_G18_DATA_SIZE_GFX, AGXW_UNIFIED_MEMORY_CACHEABLE};
    out[8] = (struct agxw_unified_resource){UINT64_C(0x10300200000), AGXW_G18_DATA_SIZE_GFX1, AGXW_UNIFIED_MEMORY_CACHEABLE};
    for (size_t i = 0; i < ASI_DIRECT_RESOURCE_COUNT; i++) {
        out[AGXW_UNIFIED_GPU_RESOURCES + i].start = asi_dcp_board_j804.windows[i].start + mmio_shift;
        out[AGXW_UNIFIED_GPU_RESOURCES + i].length = asi_dcp_board_j804.windows[i].length;
        out[AGXW_UNIFIED_GPU_RESOURCES + i].flags = 0u;
    }
    out[16] = (struct agxw_unified_resource){AGXW_G18_MBOX_GFX_BASE + mmio_shift, AGXW_G18_MBOX_SIZE, 0u};
    out[17] = (struct agxw_unified_resource){AGXW_G18_MBOX_GFX1_BASE + mmio_shift, AGXW_G18_MBOX_SIZE, 0u};
    out[18] = (struct agxw_unified_resource){AGXW_G18_PSD_SGX_BASE + mmio_shift, AGXW_G18_PSD_SIZE, 0u};
    out[19] = (struct agxw_unified_resource){AGXW_G18_PSD_GFX_BASE + mmio_shift, AGXW_G18_PSD_SIZE, 0u};
    out[20] = (struct agxw_unified_resource){AGXW_G18_PSD_GFX1_BASE + mmio_shift, AGXW_G18_PSD_SIZE, 0u};
    out[21] = (struct agxw_unified_resource){ASI_J804_POSTOFFICE_MBOX_BASE + mmio_shift, AGXW_G18_MBOX_SIZE, 0u};
}

static void assert_single_asc_case(
    const char *label,
    const struct agxw_unified_resource_profile *prof,
    const struct agxw_unified_resource *mem, size_t count, size_t irqs,
    const struct overlap_ctx *base_ctx, int expect_rc, unsigned expect_calls)
{
    struct agxw_unified_inventory inv;
    struct agxw_unified_inventory zero_inv;
    struct agxw_unified_resource pool;
    struct agxw_j804_extra_resources extra;
    uint32_t has_pool = 99u;
    struct overlap_ctx ctx = *base_ctx;
    int rc;

    memset(&zero_inv, 0, sizeof(zero_inv));
    memset(&inv, 0x5a, sizeof(inv));
    memset(&pool, 0x33, sizeof(pool));
    memset(&extra, 0x77, sizeof(extra));

    rc = agxw_unified_resources_parse(prof, mem, count, irqs, test_ram_overlap,
                                      &ctx, &inv, &pool, &has_pool, &extra);
    check(rc == expect_rc, label);
    check(has_pool == 0u && pool.start == 0u && pool.length == 0u &&
              extra.windows[0].start == 0u && extra.windows[5].start == 0u,
          label);
    if (expect_rc == 0) {
        check(ctx.calls == expect_calls, label);
        for (size_t i = 0; i < AGXW_UNIFIED_GPU_RESOURCES; i++) {
            check(inv.gpu[i].start == mem[i].start &&
                      inv.gpu[i].length == mem[i].length &&
                      inv.gpu[i].flags == mem[i].flags,
                  label);
        }
        for (size_t i = 0; i < ASI_DIRECT_RESOURCE_COUNT; i++) {
            check(inv.display[i].start == mem[AGXW_UNIFIED_GPU_RESOURCES + i].start &&
                      inv.display[i].length == mem[AGXW_UNIFIED_GPU_RESOURCES + i].length,
                  label);
        }
    } else {
        check(memcmp(&inv, &zero_inv, sizeof(inv)) == 0, label);
    }
}

static void test_wave6a_parity_j313_j514s_j516c(void)
{
    struct agxw_unified_resource base[AGXW_UNIFIED_RESOURCES];
    struct agxw_unified_resource mut[AGXW_UNIFIED_POOL_RESOURCES];
    struct agxw_unified_inventory inv;
    struct agxw_unified_resource pool;
    struct agxw_j804_extra_resources extra;
    uint32_t has_pool = 7u;
    struct overlap_ctx clean_ctx;
    struct overlap_ctx ram_ctx;

    memset(&clean_ctx, 0, sizeof(clean_ctx));

    /* RP6: NULL profile / out / memory / overlap fail closed and zero outputs. */
    memset(&inv, 0xaa, sizeof(inv));
    memset(&pool, 0xbb, sizeof(pool));
    memset(&extra, 0xcc, sizeof(extra));
    check(agxw_unified_resources_parse(NULL, k_valid_17, 16u, 0u, test_ram_overlap,
                                       &clean_ctx, &inv, &pool, &has_pool, &extra) == -1 &&
              inv.gpu[0].start == 0u && pool.start == 0u && has_pool == 0u &&
              extra.windows[5].start == 0u,
          "RP6: NULL profile fails closed and zeroes outputs");
    {
        const struct agxw_unified_resource_profile j813_p = {AGXW_PROFILE_J813, 42u, 0u, 0u};
        check(agxw_unified_resources_parse(&j813_p, k_valid_17, 16u, 0u, test_ram_overlap,
                                           &clean_ctx, NULL, &pool, &has_pool, &extra) == -1 &&
                  agxw_unified_resources_parse(&j813_p, NULL, 16u, 0u, test_ram_overlap,
                                               &clean_ctx, &inv, &pool, &has_pool, &extra) == -1 &&
                  agxw_unified_resources_parse(&j813_p, k_valid_17, 16u, 0u, NULL,
                                               &clean_ctx, &inv, &pool, &has_pool, &extra) == -1,
              "RP6: NULL out/memory/overlap refused");
    }

    /* --- J313 (T8103, 40-bit single-ASC) --- */
    {
        const struct agxw_unified_resource_profile prof = {AGXW_PROFILE_J313, 40u, 1u, 0u};
        fill_single_asc_fixture(base, G14V27_SGX_BASE, G14V27_SGX_SIZE,
                                G14V27_ASC_BASE, G14V27_ASC_SIZE,
                                UINT64_C(0x880000000), G14V27_TEXT_SIZE,
                                G14V27_DATA_SIZE, G14V27_SHARED_RO_SIZE,
                                &asi_dcp_board_j313);
        assert_single_asc_case("J313 valid 0 IRQs", &prof, base, 16u, 0u, &clean_ctx, 0, 7u);
        assert_single_asc_case("J313 valid 2 IRQs", &prof, base, 16u, 2u, &clean_ctx, 0, 7u);
        assert_single_asc_case("J313 3 IRQs refused", &prof, base, 16u, 3u, &clean_ctx, -1, 0u);
        memcpy(mut, base, sizeof(base));
        mut[16] = (struct agxw_unified_resource){UINT64_C(0x900000000), UINT64_C(0x04000000),
                                                 AGXW_UNIFIED_MEMORY_COMBINEDWRITE};
        assert_single_asc_case("J313 17 entries refused", &prof, mut, 17u, 2u, &clean_ctx, -1, 0u);
        memcpy(mut, base, sizeof(base));
        mut[0].start += 0x4000u;
        assert_single_asc_case("J313 wrong SGX base refused", &prof, mut, 16u, 2u, &clean_ctx, -2, 0u);
        memcpy(mut, base, sizeof(base));
        mut[2].start = UINT64_C(0x10000000000); /* >= 2^40 */
        assert_single_asc_case("J313 DRAM above 40-bit refused", &prof, mut, 16u, 2u, &clean_ctx, -3, 0u);
        memcpy(mut, base, sizeof(base));
        mut[2].start = UINT64_C(0x700000000); /* < 32 GiB */
        assert_single_asc_case("J313 DRAM below 32 GiB refused", &prof, mut, 16u, 2u, &clean_ctx, -3, 0u);
        memcpy(mut, base, sizeof(base));
        mut[6].length += 0x4000u;
        assert_single_asc_case("J313 wrong text size refused", &prof, mut, 16u, 2u, &clean_ctx, -3, 0u);
        memcpy(mut, base, sizeof(base));
        {
            struct agxw_unified_resource tmp = mut[9];
            mut[9] = mut[10];
            mut[10] = tmp;
        }
        assert_single_asc_case("J313 reordered display refused", &prof, mut, 16u, 2u, &clean_ctx, -4, 0u);
        memset(&ram_ctx, 0, sizeof(ram_ctx));
        ram_ctx.ram_base = base[4].start;
        ram_ctx.ram_len = 0x4000u;
        assert_single_asc_case("J313 OS RAM overlap refused", &prof, base, 16u, 2u, &ram_ctx, -3, 0u);
    }

    /* --- J514s (T6030, 42-bit single-ASC) --- */
    {
        const struct agxw_unified_resource_profile prof = {AGXW_PROFILE_J514S, 42u, 1u, 0u};
        fill_single_asc_fixture(base, AGXW_G15S_SGX_BASE, AGXW_G15S_SGX_SIZE,
                                AGXW_G15S_ASC_BASE, AGXW_G15S_ASC_SIZE,
                                UINT64_C(0x10400000000), AGXW_G15C_TEXT_SIZE,
                                AGXW_G15C_DATA_SIZE, AGXW_G15C_SHARED_RO_SIZE,
                                &asi_dcp_board_j514s);
        assert_single_asc_case("J514s valid 2 IRQs", &prof, base, 16u, 2u, &clean_ctx, 0, 7u);
        assert_single_asc_case("J514s 3 IRQs refused", &prof, base, 16u, 3u, &clean_ctx, -1, 0u);
        memcpy(mut, base, sizeof(base));
        mut[0].start = AGXW_G15C_SGX_BASE; /* J516c base on J514s */
        assert_single_asc_case("J514s wrong board MMIO refused", &prof, mut, 16u, 2u, &clean_ctx, -2, 0u);
        memcpy(mut, base, sizeof(base));
        mut[7].length += 0x4000u;
        assert_single_asc_case("J514s wrong DATA size refused", &prof, mut, 16u, 2u, &clean_ctx, -3, 0u);
        memcpy(mut, base, sizeof(base));
        mut[9].start = asi_dcp_board_j516c.windows[0].start;
        assert_single_asc_case("J514s wrong display board refused", &prof, mut, 16u, 2u, &clean_ctx, -4, 0u);
    }

    /* --- J516c (T6031/T6034, 42-bit single-ASC) --- */
    {
        const struct agxw_unified_resource_profile prof = {AGXW_PROFILE_J516C, 42u, 1u, 0u};
        fill_single_asc_fixture(base, AGXW_G15C_SGX_BASE, AGXW_G15C_SGX_SIZE,
                                AGXW_G15C_ASC_BASE, AGXW_G15C_ASC_SIZE,
                                UINT64_C(0x10400000000), AGXW_G15C_TEXT_SIZE,
                                AGXW_G15C_DATA_SIZE, AGXW_G15C_SHARED_RO_SIZE,
                                &asi_dcp_board_j516c);
        assert_single_asc_case("J516c valid 1 IRQ", &prof, base, 16u, 1u, &clean_ctx, 0, 7u);
        assert_single_asc_case("J516c valid 2 IRQs", &prof, base, 16u, 2u, &clean_ctx, 0, 7u);
        assert_single_asc_case("J516c 3 IRQs refused", &prof, base, 16u, 3u, &clean_ctx, -1, 0u);
        memcpy(mut, base, sizeof(base));
        mut[1].start = AGXW_G15S_ASC_BASE;
        assert_single_asc_case("J516c wrong ASC base refused", &prof, mut, 16u, 1u, &clean_ctx, -2, 0u);
        memcpy(mut, base, sizeof(base));
        mut[8].length += 0x4000u;
        assert_single_asc_case("J516c wrong shared_ro size refused", &prof, mut, 16u, 1u, &clean_ctx, -3, 0u);
        memcpy(mut, base, sizeof(base));
        mut[15].start += 0x4000u;
        assert_single_asc_case("J516c shifted disp-4 refused", &prof, mut, 16u, 1u, &clean_ctx, -4, 0u);
    }
}

static void test_wave6a_parity_j813_j704_j804_t6050_t606x(void)
{
    struct agxw_unified_resource res[AGXW_UNIFIED_MAX_RESOURCES];
    struct agxw_unified_inventory inv_old, inv_new;
    struct agxw_unified_resource pool_old, pool_new;
    struct agxw_j804_extra_resources extra_old, extra_new;
    uint32_t has_old = 0u, has_new = 0u;
    struct overlap_ctx ctx_old, ctx_new;
    int rc_old, rc_new;

    /* --- J813 & J704 (T8142, 42-bit dual-ASC, 16 & 17 entries, 25G76/26B123/26C62) --- */
    {
        const struct agxw_unified_resource_profile j813_prof = {AGXW_PROFILE_J813, 42u, 0u, 0u};
        const struct agxw_unified_resource_profile j704_prof = {AGXW_PROFILE_J704, 42u, 0u, 0u};
        const struct agxw_unified_resource_profile *profs[2] = {&j813_prof, &j704_prof};
        for (size_t p = 0; p < 2u; p++) {
            for (size_t cnt = 16u; cnt <= 17u; cnt++) {
                memset(&ctx_old, 0, sizeof(ctx_old));
                memset(&ctx_new, 0, sizeof(ctx_new));
                rc_old = agxw_unified_resources_with_pool(k_valid_17, cnt, 3u, test_ram_overlap,
                                                          &ctx_old, &inv_old, &pool_old, &has_old);
                rc_new = agxw_unified_resources_parse(profs[p], k_valid_17, cnt, 3u,
                                                      test_ram_overlap, &ctx_new, &inv_new,
                                                      &pool_new, &has_new, &extra_new);
                check(rc_old == 0 && rc_new == 0 &&
                          memcmp(&inv_old, &inv_new, sizeof(inv_old)) == 0 &&
                          memcmp(&pool_old, &pool_new, sizeof(pool_old)) == 0 &&
                          has_old == has_new && ctx_old.calls == ctx_new.calls &&
                          ctx_new.calls == (cnt == 17u ? 7u : 6u),
                      "J813/J704 16/17-entry parity");
            }
            /* 26C62 DATA pair */
            memcpy(res, k_valid_17, 17u * sizeof(res[0]));
            res[7].length = AGXW_G17_DATA_SIZE_GFX_26C62;
            res[8].length = AGXW_G17_DATA_SIZE_GFX1_26C62;
            memset(&ctx_old, 0, sizeof(ctx_old));
            memset(&ctx_new, 0, sizeof(ctx_new));
            rc_old = agxw_unified_resources_with_pool(res, 17u, 2u, test_ram_overlap,
                                                      &ctx_old, &inv_old, &pool_old, &has_old);
            rc_new = agxw_unified_resources_parse(profs[p], res, 17u, 2u, test_ram_overlap,
                                                  &ctx_new, &inv_new, &pool_new, &has_new, NULL);
            check(rc_old == 0 && rc_new == 0 &&
                      memcmp(&inv_old, &inv_new, sizeof(inv_old)) == 0 &&
                      ctx_old.calls == ctx_new.calls,
                  "J813/J704 26C62 DATA pair parity");
            /* Mixed 25G76/26C62 pair refused (-3) */
            res[7].length = AGXW_G17_DATA_SIZE_GFX;
            res[8].length = AGXW_G17_DATA_SIZE_GFX1_26C62;
            memset(&ctx_old, 0, sizeof(ctx_old));
            memset(&ctx_new, 0, sizeof(ctx_new));
            rc_old = agxw_unified_resources_with_pool(res, 16u, 2u, test_ram_overlap,
                                                      &ctx_old, &inv_old, &pool_old, &has_old);
            rc_new = agxw_unified_resources_parse(profs[p], res, 16u, 2u, test_ram_overlap,
                                                  &ctx_new, &inv_new, &pool_new, &has_new, NULL);
            check(rc_old == -3 && rc_new == -3 && has_new == 0u,
                  "J813/J704 mixed 25G76/26C62 DATA pair refusal parity");
        }
    }

    /* --- J804 (T8152, G18G post-office 22 entries) & T606x (shifted M6 Pro/Max) --- */
    {
        const struct agxw_unified_resource_profile j804_prof = {AGXW_PROFILE_J804, 42u, 0u, 1u};
        const struct agxw_unified_resource_profile t606x_prof = {0u, 42u, 0u, 1u};
        const struct agxw_unified_resource_profile t606x_44_prof = {0u, 44u, 0u, 1u};
        uint8_t cm[AGXW_UNIFIED_CM_LIST_HEADER_BYTES +
                   AGXW_UNIFIED_CM_MAX_PARTIALS * AGXW_UNIFIED_CM_DESCRIPTOR_BYTES];
        struct agxw_unified_resource walked_old[AGXW_J804_UNIFIED_RESOURCES];
        struct agxw_unified_resource walked_new[AGXW_UNIFIED_MAX_RESOURCES];
        struct agxw_unified_walk_report rep_old, rep_new;
        size_t cnt_old = 0u, cnt_new = 0u, irq_old = 0u, irq_new = 0u;
        size_t cm_bytes;

        fill_j804_fixture(res, 0u);
        cm_bytes = build_cm_list(cm, sizeof(cm), res, AGXW_J804_UNIFIED_RESOURCES, 1);
        wr32(cm + 16, 47u); /* 22 mem + 22 priv + 3 IRQs */
        memset(cm + cm_bytes, 0, 3u * AGXW_UNIFIED_CM_DESCRIPTOR_BYTES);
        cm[cm_bytes + 0u] = AGXW_UNIFIED_CM_TYPE_INTERRUPT;
        cm[cm_bytes + AGXW_UNIFIED_CM_DESCRIPTOR_BYTES] = AGXW_UNIFIED_CM_TYPE_INTERRUPT;
        cm[cm_bytes + 2u * AGXW_UNIFIED_CM_DESCRIPTOR_BYTES] = AGXW_UNIFIED_CM_TYPE_INTERRUPT;
        cm_bytes += 3u * AGXW_UNIFIED_CM_DESCRIPTOR_BYTES;

        check(agxw_unified_resource_walk_j804(cm, cm_bytes, walked_old, &cnt_old, &irq_old,
                                              &rep_old) == 0 &&
                  agxw_unified_resource_walk_profile(1, cm, cm_bytes, walked_new, &cnt_new,
                                                     &irq_new, &rep_new) == 0 &&
                  cnt_old == 22u && cnt_new == 22u && irq_old == 3u && irq_new == 3u &&
                  memcmp(walked_old, walked_new, sizeof(walked_old)) == 0 &&
                  memcmp(&rep_old, &rep_new, sizeof(rep_old)) == 0,
              "J804 22-entry + 3-IRQ walk parity");

        /* 21 entries refused TOO_FEW on post-office walk */
        cm_bytes = build_cm_list(cm, sizeof(cm), res, 21u, 1);
        check(agxw_unified_resource_walk_profile(1, cm, cm_bytes, walked_new, &cnt_new,
                                                 &irq_new, &rep_new) < 0 &&
                  rep_new.code == AGXW_UNIFIED_WALK_TOO_FEW,
              "post-office walk refuses 21 memory entries");

        /* J804 exact PA parity */
        memset(&ctx_old, 0, sizeof(ctx_old));
        memset(&ctx_new, 0, sizeof(ctx_new));
        rc_old = agxw_j804_unified_resources(res, 22u, 3u, test_ram_overlap, &ctx_old,
                                             &inv_old, &extra_old);
        rc_new = agxw_unified_resources_parse(&j804_prof, res, 22u, 3u, test_ram_overlap,
                                              &ctx_new, &inv_new, &pool_new, &has_new, &extra_new);
        check(rc_old == 0 && rc_new == 0 && has_new == 0u &&
                  memcmp(&inv_old, &inv_new, sizeof(inv_old)) == 0 &&
                  memcmp(&extra_old, &extra_new, sizeof(extra_old)) == 0 &&
                  ctx_old.calls == ctx_new.calls && ctx_new.calls == 22u,
              "J804 22-entry parse parity");

        /* J804 16/17 entries refused (-1), 4 IRQs refused (-1) */
        check(agxw_unified_resources_parse(&j804_prof, res, 16u, 2u, test_ram_overlap,
                                           &ctx_new, &inv_new, NULL, NULL, &extra_new) == -1 &&
                  agxw_unified_resources_parse(&j804_prof, res, 22u, 4u, test_ram_overlap,
                                               &ctx_new, &inv_new, NULL, NULL, &extra_new) == -1,
              "J804 rejects 16 entries and 4 IRQs");

        /* Shifted synthetic M6 Pro/Max (T606x) 22-entry layout + post-office mailbox */
        fill_j804_fixture(res, UINT64_C(0x100000000));
        memset(&ctx_old, 0, sizeof(ctx_old));
        memset(&ctx_new, 0, sizeof(ctx_new));
        rc_old = agxw_j804_unified_resources(res, 22u, 3u, test_ram_overlap, &ctx_old,
                                             &inv_old, &extra_old);
        rc_new = agxw_unified_resources_parse(&t606x_prof, res, 22u, 3u, test_ram_overlap,
                                              &ctx_new, &inv_new, NULL, NULL, &extra_new);
        check(rc_old == 0 && rc_new == 0 &&
                  memcmp(&inv_old, &inv_new, sizeof(inv_old)) == 0 &&
                  memcmp(&extra_old, &extra_new, sizeof(extra_old)) == 0 &&
                  agxw_unified_has_post_office_mailbox(18u, &extra_new) == 1 &&
                  extra_new.windows[5].start == ASI_J804_POSTOFFICE_MBOX_BASE + UINT64_C(0x100000000),
              "T606x shifted 22-entry G18+ parse & post-office parity");

        /* T606x / G19+ 44-bit OAS DRAM carveout above 4 TiB admitted when oas_bits == 44,
         * refused when oas_bits == 42 */
        res[3].start = UINT64_C(0x50000000000);
        memset(&ctx_new, 0, sizeof(ctx_new));
        check(agxw_unified_resources_parse(&t606x_prof, res, 22u, 3u, test_ram_overlap,
                                           &ctx_new, &inv_new, NULL, NULL, &extra_new) == -3,
              "42-bit T606x refuses carveout above 2^42");
        check(agxw_unified_resources_parse(&t606x_44_prof, res, 22u, 3u, test_ram_overlap,
                                           &ctx_new, &inv_new, NULL, NULL, &extra_new) == 0 &&
                  inv_new.gpu[3].start == UINT64_C(0x50000000000),
              "44-bit G18+/G19+ admits carveout above 2^42");

        /* Subpage negative guards parity */
        fill_j804_fixture(res, 0u);
        res[16].start += 0x40u; /* misaligned 128B mbox */
        check(agxw_j804_unified_resources(res, 22u, 3u, test_ram_overlap, &ctx_old, &inv_old,
                                          &extra_old) == -2 &&
                  agxw_unified_resources_parse(&j804_prof, res, 22u, 3u, test_ram_overlap,
                                               &ctx_new, &inv_new, NULL, NULL, &extra_new) == -2,
              "J804 misaligned mbox parity");
        fill_j804_fixture(res, 0u);
        res[18].length = 0x80u; /* undersized 256B PSD */
        check(agxw_j804_unified_resources(res, 22u, 3u, test_ram_overlap, &ctx_old, &inv_old,
                                          &extra_old) == -2 &&
                  agxw_unified_resources_parse(&j804_prof, res, 22u, 3u, test_ram_overlap,
                                               &ctx_new, &inv_new, NULL, NULL, &extra_new) == -2,
              "J804 undersized PSD parity");
        fill_j804_fixture(res, 0u);
        res[0].length = 0x8000u; /* undersized SGX < 16 MiB */
        check(agxw_j804_unified_resources(res, 22u, 3u, test_ram_overlap, &ctx_old, &inv_old,
                                          &extra_old) == -2 &&
                  agxw_unified_resources_parse(&j804_prof, res, 22u, 3u, test_ram_overlap,
                                               &ctx_new, &inv_new, NULL, NULL, &extra_new) == -2,
              "J804 undersized SGX parity");
        fill_j804_fixture(res, 0u);
        res[7].length = 0x500000u; /* oversized DATA > 4 MiB */
        check(agxw_j804_unified_resources(res, 22u, 3u, test_ram_overlap, &ctx_old, &inv_old,
                                          &extra_old) == -3 &&
                  agxw_unified_resources_parse(&j804_prof, res, 22u, 3u, test_ram_overlap,
                                               &ctx_new, &inv_new, NULL, NULL, &extra_new) == -3,
              "J804 oversized DATA parity");
        fill_j804_fixture(res, 0u);
        memset(&ctx_old, 0, sizeof(ctx_old));
        memset(&ctx_new, 0, sizeof(ctx_new));
        ctx_old.ram_base = ctx_new.ram_base = res[21].start;
        ctx_old.ram_len = ctx_new.ram_len = 0x80u;
        check(agxw_j804_unified_resources(res, 22u, 3u, test_ram_overlap, &ctx_old, &inv_old,
                                          &extra_old) == -2 &&
                  agxw_unified_resources_parse(&j804_prof, res, 22u, 3u, test_ram_overlap,
                                               &ctx_new, &inv_new, NULL, NULL, &extra_new) == -2 &&
                  extra_new.windows[5].start == 0u,
              "J804 post-office RAM overlap parity & zeroed output");
    }

    /* --- T6050 / T6051 (M5 Pro/Max/Ultra, dual-ASC 42-bit + optional 17th WC pool) --- */
    {
        const uint32_t t6050_ids[3] = {
            AGXW_PROFILE_T6050_S, AGXW_PROFILE_T6050_C, AGXW_PROFILE_T6050_D};
        memset(res, 0, sizeof(res));
        res[0] = (struct agxw_unified_resource){UINT64_C(0x404000000), 0x2000000u, 0u};
        res[1] = (struct agxw_unified_resource){UINT64_C(0x406400000), 0x88000u, 0u};
        res[2] = (struct agxw_unified_resource){UINT64_C(0x406500000), 0x88000u, 0u};
        for (size_t i = 0; i < 6u; i++) {
            res[3u + i] = (struct agxw_unified_resource){
                UINT64_C(0x11000000000) + (uint64_t)i * 0x200000u, 0xc0000u,
                AGXW_UNIFIED_MEMORY_CACHEABLE};
        }
        for (size_t i = 0; i < ASI_DIRECT_RESOURCE_COUNT; i++) {
            res[9u + i] = (struct agxw_unified_resource){
                UINT64_C(0x430000000) + (uint64_t)i * 0x1000000u, 0x4000u, 0u};
        }
        res[16] = (struct agxw_unified_resource){
            UINT64_C(0x12000000000), UINT64_C(256) << 20, AGXW_UNIFIED_MEMORY_COMBINEDWRITE};

        for (size_t k = 0; k < 3u; k++) {
            const struct agxw_unified_resource_profile prof = {t6050_ids[k], 42u, 0u, 0u};
            for (size_t cnt = 16u; cnt <= 17u; cnt++) {
                memset(&ctx_old, 0, sizeof(ctx_old));
                memset(&ctx_new, 0, sizeof(ctx_new));
                rc_old = agxw_multi_unified_resources(res, cnt, 3u, 0, 42u, test_ram_overlap,
                                                      &ctx_old, &inv_old, &pool_old, &has_old);
                rc_new = agxw_unified_resources_parse(&prof, res, cnt, 3u, test_ram_overlap,
                                                      &ctx_new, &inv_new, &pool_new, &has_new, NULL);
                check(rc_old == 0 && rc_new == 0 &&
                          memcmp(&inv_old, &inv_new, sizeof(inv_old)) == 0 &&
                          memcmp(&pool_old, &pool_new, sizeof(pool_old)) == 0 &&
                          has_old == has_new && ctx_old.calls == ctx_new.calls &&
                          ctx_new.calls == cnt,
                      "T6050/T6051 16/17-entry parity");
            }
        }
    }

    /* --- Generic single-ASC multi-SoC (T8112 40-bit, T8132/T6040 42-bit) --- */
    {
        const struct agxw_unified_resource_profile t8112_prof = {AGXW_PROFILE_T8112, 40u, 1u, 0u};
        const struct agxw_unified_resource_profile t6040_prof = {AGXW_PROFILE_T6040, 42u, 1u, 0u};
        memset(res, 0, sizeof(res));
        res[0] = (struct agxw_unified_resource){UINT64_C(0x204000000), 0x1000000u, 0u};
        res[1] = (struct agxw_unified_resource){UINT64_C(0x206400000), 0x40000u, 0u};
        for (size_t i = 0; i < 7u; i++) {
            res[2u + i] = (struct agxw_unified_resource){
                UINT64_C(0x900000000) + (uint64_t)i * 0x100000u, 0x40000u,
                AGXW_UNIFIED_MEMORY_CACHEABLE};
        }
        for (size_t i = 0; i < ASI_DIRECT_RESOURCE_COUNT; i++) {
            res[9u + i] = (struct agxw_unified_resource){
                UINT64_C(0x230000000) + (uint64_t)i * 0x100000u, 0x4000u, 0u};
        }
        memset(&ctx_old, 0, sizeof(ctx_old));
        memset(&ctx_new, 0, sizeof(ctx_new));
        rc_old = agxw_multi_unified_resources(res, 16u, 2u, 1, 40u, test_ram_overlap,
                                              &ctx_old, &inv_old, &pool_old, &has_old);
        rc_new = agxw_unified_resources_parse(&t8112_prof, res, 16u, 2u, test_ram_overlap,
                                              &ctx_new, &inv_new, &pool_new, &has_new, NULL);
        check(rc_old == 0 && rc_new == 0 && has_new == 0u &&
                  memcmp(&inv_old, &inv_new, sizeof(inv_old)) == 0 &&
                  ctx_old.calls == ctx_new.calls && ctx_new.calls == 16u,
              "T8112 single-ASC 40-bit parity");
        check(agxw_unified_resources_parse(&t6040_prof, res, 16u, 2u, test_ram_overlap,
                                           &ctx_new, &inv_new, NULL, NULL, NULL) == -3,
              "T6040 42-bit refuses 40-bit DRAM below 1 TiB");
        for (size_t i = 0; i < 7u; i++)
            res[2u + i].start = UINT64_C(0x10500000000) + (uint64_t)i * 0x100000u;
        memset(&ctx_old, 0, sizeof(ctx_old));
        memset(&ctx_new, 0, sizeof(ctx_new));
        rc_old = agxw_multi_unified_resources(res, 16u, 2u, 1, 42u, test_ram_overlap,
                                              &ctx_old, &inv_old, &pool_old, &has_old);
        rc_new = agxw_unified_resources_parse(&t6040_prof, res, 16u, 2u, test_ram_overlap,
                                              &ctx_new, &inv_new, &pool_new, &has_new, NULL);
        check(rc_old == 0 && rc_new == 0 &&
                  memcmp(&inv_old, &inv_new, sizeof(inv_old)) == 0 &&
                  ctx_old.calls == ctx_new.calls,
              "T6040 single-ASC 42-bit parity");
    }
}

int main(void)
{
    test_walk_16_and_17();
    test_unified_resources_16_and_17();
    test_walk_interrupts();
    test_post_office_capability();
    test_wave6a_parity_j313_j514s_j516c();
    test_wave6a_parity_j813_j704_j804_t6050_t606x();
    printf("agxw-j813-resources: OK (%d checks)\n", g_checks);
    return 0;
}
