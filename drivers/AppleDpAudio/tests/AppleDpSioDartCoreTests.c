/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "AppleDpSioDartCore.h"

/* ==========================================================================
 * Minimal ADT builder for host tests
 * ========================================================================== */

struct adt_buf {
    uint8_t data[8192];
    size_t  len;
};

static void
adt_put32(struct adt_buf *b, uint32_t v)
{
    assert(b->len + 4u <= sizeof(b->data));
    b->data[b->len + 0u] = (uint8_t)(v & 0xffu);
    b->data[b->len + 1u] = (uint8_t)((v >> 8) & 0xffu);
    b->data[b->len + 2u] = (uint8_t)((v >> 16) & 0xffu);
    b->data[b->len + 3u] = (uint8_t)((v >> 24) & 0xffu);
    b->len += 4u;
}

static void
adt_node(struct adt_buf *b, uint32_t nprops, uint32_t nchildren)
{
    adt_put32(b, nprops);
    adt_put32(b, nchildren);
}

static void
adt_prop(struct adt_buf *b, const char *name, const void *val, uint32_t sz)
{
    char nbuf[32];
    uint32_t padded = (sz + 3u) & ~3u;

    memset(nbuf, 0, sizeof(nbuf));
    strncpy(nbuf, name, sizeof(nbuf) - 1u);
    assert(b->len + 36u + padded <= sizeof(b->data));
    memcpy(b->data + b->len, nbuf, 32u);
    b->len += 32u;
    adt_put32(b, sz);
    if (sz > 0u)
        memcpy(b->data + b->len, val, sz);
    if (padded > sz)
        memset(b->data + b->len + sz, 0, padded - sz);
    b->len += padded;
}

static void
adt_str(struct adt_buf *b, const char *name, const char *s)
{
    adt_prop(b, name, s, (uint32_t)strlen(s) + 1u);
}

static void
adt_u32(struct adt_buf *b, const char *name, uint32_t v)
{
    uint8_t raw[4];
    raw[0] = (uint8_t)(v & 0xffu);
    raw[1] = (uint8_t)((v >> 8) & 0xffu);
    raw[2] = (uint8_t)((v >> 16) & 0xffu);
    raw[3] = (uint8_t)((v >> 24) & 0xffu);
    adt_prop(b, name, raw, 4u);
}

/* ==========================================================================
 * Fake MMIO DART bank + fake page allocator
 * ========================================================================== */

struct fake_dart_bank {
    uint32_t regs[0x8000u / 4u];
    uint32_t write_count;
    uint32_t flush_count;
    uint32_t last_flush_cmd;
    uint32_t last_stream_select;
    uint32_t busy_reads;
    bool     sticky_busy;
    bool     is_t8020;
    bool     fail_tcr_write;
};

struct fake_page_pool {
    uint64_t next_pa;
    uint32_t alloc_count;
    uint32_t free_count;
    uint32_t last_pa_width;
    uint32_t last_page_size;
    uint32_t max_allocs;
};

static int
fake_read32(void *ctx, uint32_t offset, uint32_t *val)
{
    struct fake_dart_bank *b = (struct fake_dart_bank *)ctx;

    if ((offset & 3u) != 0u || offset >= sizeof(b->regs))
        return -1;
    if (b->is_t8020 && offset == APPLE_DART_T8020_REG_STREAM_COMMAND) {
        if (b->sticky_busy) {
            *val = APPLE_DART_T8020_CMD_BUSY;
            return 0;
        }
        if (b->busy_reads > 0u) {
            b->busy_reads--;
            *val = APPLE_DART_T8020_CMD_BUSY;
            return 0;
        }
    }
    if (!b->is_t8020 && offset == APPLE_DART_T8110_REG_TLB_CMD) {
        if (b->sticky_busy) {
            *val = APPLE_DART_T8110_TLB_BUSY;
            return 0;
        }
        if (b->busy_reads > 0u) {
            b->busy_reads--;
            *val = APPLE_DART_T8110_TLB_BUSY;
            return 0;
        }
    }
    *val = b->regs[offset / 4u];
    return 0;
}

static int
fake_write32(void *ctx, uint32_t offset, uint32_t val)
{
    struct fake_dart_bank *b = (struct fake_dart_bank *)ctx;

    if ((offset & 3u) != 0u || offset >= sizeof(b->regs))
        return -1;
    b->write_count++;

    if (b->is_t8020) {
        if (b->fail_tcr_write &&
            offset >= APPLE_DART_T8020_REG_TCR_BASE &&
            offset < APPLE_DART_T8020_REG_TCR_BASE + 128u &&
            val != 0u) {
            return -1;
        }
        if (offset == APPLE_DART_T8020_REG_STREAM_SELECT) {
            b->last_stream_select = val;
        } else if (offset == APPLE_DART_T8020_REG_STREAM_COMMAND) {
            b->flush_count++;
            b->last_flush_cmd = val;
            b->regs[offset / 4u] = val & ~APPLE_DART_T8020_CMD_BUSY;
            return 0;
        }
        b->regs[offset / 4u] = val;
        return 0;
    }

    if (offset == APPLE_DART_T8110_REG_TLB_CMD) {
        b->flush_count++;
        b->last_flush_cmd = val;
        b->regs[offset / 4u] = val & ~APPLE_DART_T8110_TLB_BUSY;
        return 0;
    }
    if (offset >= APPLE_DART_T8110_REG_ENABLE_STREAMS &&
        offset < APPLE_DART_T8110_REG_ENABLE_STREAMS + 32u) {
        b->regs[offset / 4u] |= val;
        return 0;
    }
    if (offset >= APPLE_DART_T8110_REG_DISABLE_STREAMS &&
        offset < APPLE_DART_T8110_REG_DISABLE_STREAMS + 32u) {
        uint32_t word_off = offset - APPLE_DART_T8110_REG_DISABLE_STREAMS;
        b->regs[(APPLE_DART_T8110_REG_ENABLE_STREAMS + word_off) / 4u] &= ~val;
        b->regs[offset / 4u] = val;
        return 0;
    }

    b->regs[offset / 4u] = val;
    return 0;
}

static int
fake_barrier(void *ctx)
{
    (void)ctx;
    return 0;
}

static bool
fake_alloc_page(void *ctx, uint32_t page_size, uint32_t pa_width,
                struct dp_sio_dart_page *out)
{
    struct fake_page_pool *p = (struct fake_page_pool *)ctx;
    void *mem;
    uint64_t pa;

    if (p->max_allocs != 0u && p->alloc_count >= p->max_allocs)
        return false;

    mem = calloc(1u, page_size);
    if (mem == NULL)
        return false;

    pa = (p->next_pa + (uint64_t)page_size - 1u) & ~((uint64_t)page_size - 1u);
    assert((pa >> pa_width) == 0u);
    p->next_pa = pa + (uint64_t)page_size;
    p->alloc_count++;
    p->last_pa_width = pa_width;
    p->last_page_size = page_size;

    out->va = mem;
    out->pa = pa;
    out->handle = mem;
    return true;
}

static void
fake_free_page(void *ctx, struct dp_sio_dart_page *page)
{
    struct fake_page_pool *p = (struct fake_page_pool *)ctx;

    if (page != NULL && page->handle != NULL) {
        free(page->handle);
        p->free_count++;
        memset(page, 0, sizeof(*page));
    }
}

static struct dp_sio_dart_ops
make_ops(struct fake_page_pool *pool, struct fake_dart_bank *b0,
         struct fake_dart_bank *b1, uint32_t aperture)
{
    struct dp_sio_dart_ops ops;

    memset(&ops, 0, sizeof(ops));
    ops.ctx = pool;
    ops.alloc_page = fake_alloc_page;
    ops.free_page = fake_free_page;
    ops.bank_count = (b1 != NULL) ? 2u : 1u;
    ops.bank_io[0].ctx = b0;
    ops.bank_io[0].read32 = fake_read32;
    ops.bank_io[0].write32 = fake_write32;
    ops.bank_io[0].barrier = fake_barrier;
    ops.bank_aperture[0] = aperture;
    if (b1 != NULL) {
        ops.bank_io[1].ctx = b1;
        ops.bank_io[1].read32 = fake_read32;
        ops.bank_io[1].write32 = fake_write32;
        ops.bank_io[1].barrier = fake_barrier;
        ops.bank_aperture[1] = aperture;
    }
    return ops;
}

/* ==========================================================================
 * Tests
 * ========================================================================== */

static void
test_adt_discovery_multigen(void)
{
    struct adt_buf b;
    struct dp_sio_dart_adt_info info;
    uint8_t ranges[24];
    uint8_t regs[32];

    /* 1. T6000 dual-bank dart-sio under /arm-io0 with ranges translation */
    memset(&b, 0, sizeof(b));
    adt_node(&b, 1u, 1u);
    adt_str(&b, "name", "device-tree");

    adt_node(&b, 2u, 1u);
    adt_str(&b, "name", "arm-io0");
    memset(ranges, 0, sizeof(ranges));
    /* bus=0x0, parent=0x200000000, size=0x200000000 */
    ranges[12] = 0x02u; /* 0x2_0000_0000 */
    ranges[20] = 0x02u;
    adt_prop(&b, "ranges", ranges, sizeof(ranges));

    adt_node(&b, 5u, 1u);
    adt_str(&b, "name", "dart-sio");
    adt_str(&b, "compatible", "dart,t6000");
    adt_u32(&b, "power-gates", 498u);
    adt_u32(&b, "page-size", 16384u);
    memset(regs, 0, sizeof(regs));
    /* bank 0: bus 0x19b004000, size 0x4000 */
    regs[0] = 0x00u; regs[1] = 0x40u; regs[2] = 0x00u; regs[3] = 0x9bu; regs[4] = 0x01u;
    regs[8] = 0x00u; regs[9] = 0x40u;
    /* bank 1: bus 0x19b008000, size 0x4000 */
    regs[16] = 0x00u; regs[17] = 0x80u; regs[18] = 0x00u; regs[19] = 0x9bu; regs[20] = 0x01u;
    regs[24] = 0x00u; regs[25] = 0x40u;
    adt_prop(&b, "reg", regs, 32u);

    adt_node(&b, 2u, 0u);
    adt_str(&b, "name", "mapper-sio");
    adt_u32(&b, "reg", 3u);

    assert(dp_sio_dart_discover_from_adt(b.data, (uint32_t)b.len, &info));
    assert(info.gen == APPLE_DART_GEN_T6000);
    assert(info.bank_count == 2u);
    assert(info.bank_pa[0] == UINT64_C(0x39b004000));
    assert(info.bank_size[0] == 0x4000u);
    assert(info.bank_pa[1] == UINT64_C(0x39b008000));
    assert(info.bank_size[1] == 0x4000u);
    assert(info.has_mapper_sid);
    assert(info.sid == 3u);
    assert(info.power_gate_id == 498u);
    assert(info.page_size_hint == 16384u);

    /* 2. T8020 1-bank dart-sio */
    memset(&b, 0, sizeof(b));
    adt_node(&b, 1u, 1u);
    adt_str(&b, "name", "device-tree");
    adt_node(&b, 2u, 1u);
    adt_str(&b, "name", "arm-io");
    adt_prop(&b, "ranges", ranges, sizeof(ranges));
    adt_node(&b, 3u, 1u);
    adt_str(&b, "name", "dart-sio");
    adt_str(&b, "compatible", "dart,t8020");
    memset(regs, 0, sizeof(regs));
    regs[1] = 0x40u; regs[3] = 0x35u; /* 0x35004000 */
    regs[9] = 0x40u; /* 0x4000 */
    adt_prop(&b, "reg", regs, 16u);
    adt_node(&b, 2u, 0u);
    adt_str(&b, "name", "mapper-sio");
    adt_u32(&b, "reg", 0u);

    assert(dp_sio_dart_discover_from_adt(b.data, (uint32_t)b.len, &info));
    assert(info.gen == APPLE_DART_GEN_T8020);
    assert(info.bank_count == 1u);
    assert(info.bank_pa[0] == UINT64_C(0x235004000));
    assert(info.sid == 0u);

    /* 3. Gen3 dart-sio is classified as APPLE_DART_GEN_GEN3 (NOT T8110!) */
    memset(&b, 0, sizeof(b));
    adt_node(&b, 1u, 1u);
    adt_str(&b, "name", "device-tree");
    adt_node(&b, 1u, 1u);
    adt_str(&b, "name", "arm-io");
    adt_node(&b, 3u, 0u);
    adt_str(&b, "name", "dart-sio");
    adt_str(&b, "compatible", "dart,gen3");
    memset(regs, 0, sizeof(regs));
    regs[2] = 0x06u; regs[3] = 0x31u; regs[4] = 0x01u;
    regs[10] = 0x02u; /* 0x20000 */
    adt_prop(&b, "reg", regs, 16u);

    assert(dp_sio_dart_discover_from_adt(b.data, (uint32_t)b.len, &info));
    assert(info.gen == APPLE_DART_GEN_GEN3);
    assert(info.bank_count == 1u);
    assert(info.bank_size[0] == 0x20000u);

    /* 4. Real-ADT regression (j700): dart,t8110 dart-sio has 2 reg tuples where
     * reg[1] is the shared clock-protection slice -> MUST consume reg[0] ONLY! */
    memset(&b, 0, sizeof(b));
    adt_node(&b, 1u, 1u);
    adt_str(&b, "name", "device-tree");
    adt_node(&b, 2u, 1u);
    adt_str(&b, "name", "arm-io");
    adt_prop(&b, "ranges", ranges, sizeof(ranges));
    adt_node(&b, 3u, 1u);
    adt_str(&b, "name", "dart-sio");
    /* Emit reg BEFORE compatible to verify commit-time filtering! */
    memset(regs, 0, sizeof(regs));
    /* reg[0]: 0x175060000, size 0x20000 */
    regs[2] = 0x06u; regs[3] = 0x75u; regs[4] = 0x01u;
    regs[10] = 0x02u;
    /* reg[1]: clock-protection slice 0xf079c000, size 0x4000 */
    regs[17] = 0xc0u; regs[18] = 0x79u; regs[19] = 0xf0u;
    regs[25] = 0x40u;
    adt_prop(&b, "reg", regs, 32u);
    adt_str(&b, "compatible", "dart,t8110");
    adt_node(&b, 2u, 0u);
    adt_str(&b, "name", "mapper-sio");
    adt_u32(&b, "reg", 0u);

    assert(dp_sio_dart_discover_from_adt(b.data, (uint32_t)b.len, &info));
    assert(info.gen == APPLE_DART_GEN_T8110);
    assert(info.bank_count == 1u);
    assert(info.bank_pa[0] == UINT64_C(0x375060000));
    assert(info.bank_size[0] == 0x20000u);
}

static void
test_t8020_4k_sio_dart(void)
{
    struct fake_dart_bank bank;
    struct fake_page_pool pool;
    struct dp_sio_dart_ops ops;
    struct dp_sio_dart dart;
    uint64_t *l1, *l2;
    uint64_t child_pa = 0u, leaf_pa = 0u;
    uint64_t expected_ttbr_pa = 0u;

    memset(&bank, 0, sizeof(bank));
    memset(&pool, 0, sizeof(pool));
    bank.is_t8020 = true;
    /* M1 dart-sio: 4 KiB pages (page_shift = 12), bypass supported */
    bank.regs[APPLE_DART_REG_PARAMS1 / 4u] = (12u << 24);
    bank.regs[APPLE_DART_REG_PARAMS2 / 4u] = APPLE_DART_PARAMS2_BYPASS_SUPPORT;
    /* Pre-existing sibling stream SID 2 (MCA0) enabled! */
    bank.regs[APPLE_DART_T8020_REG_ENABLED_STREAMS / 4u] = (UINT32_C(1) << 2);
    bank.regs[APPLE_DART_T8020_REG_ERROR / 4u] = 0x80000004u;
    bank.busy_reads = 2u;

    pool.next_pa = UINT64_C(0x800000000); /* 32 GiB, fits in 36-bit PA */
    ops = make_ops(&pool, &bank, NULL, 0x4000u);

    assert(dp_sio_dart_init(&dart, &ops, APPLE_DART_GEN_T8020, 0u) == APPLE_DART_OK);
    assert(dart.hw.gen == APPLE_DART_GEN_T8020);
    assert(dart.hw.page_size == 4096u);
    assert(dart.hw.pa_width == 36u);
    assert(dart.hw.ttbr_count == 4u);
    assert(dart.hw.table_levels == 2u);

    /* Reject 4 KiB-unaligned IOVA/PA, PA > 36-bit, and IOVA >= 4 GiB */
    assert(dp_sio_dart_map_range(&dart, 0x100800u, UINT64_C(0x810000000), 4096u) == APPLE_DART_ERR_ALIGN);
    assert(dp_sio_dart_map_range(&dart, 0x100000u, UINT64_C(0x810000800), 4096u) == APPLE_DART_ERR_ALIGN);
    assert(dp_sio_dart_map_range(&dart, 0x100000u, UINT64_C(0x1000000000), 4096u) == APPLE_DART_ERR_RANGE);
    assert(dp_sio_dart_map_range(&dart, UINT64_C(0x100000000), UINT64_C(0x810000000), 4096u) == APPLE_DART_ERR_RANGE);

    /* Map 4 KiB shmem at 0x100000 (TTBR 0, L1=0, L2=0x100) + 8 KiB ring at 0x200000 (L1=1, L2=0..1) */
    assert(dp_sio_dart_map_range(&dart, 0x100000u, UINT64_C(0x810000000), 4096u) == APPLE_DART_OK);
    assert(dp_sio_dart_map_range(&dart, 0x200000u, UINT64_C(0x820000000), 8192u) == APPLE_DART_OK);
    assert(pool.last_pa_width == 36u);
    assert(pool.last_page_size == 4096u);

    /* Verify DART1 table & leaf PTE encoding (including DISABLE_SP on leaf, NOT on table) */
    assert(dart.roots[0].va != NULL);
    assert(dart.roots[1].va == NULL);
    l1 = (uint64_t *)dart.roots[0].va;
    assert((l1[0] & APPLE_DART_PTE_VALID) != 0u);
    assert((l1[0] & APPLE_DART_T8020_PTE_DISABLE_SP) == 0u);
    assert(apple_dart_decode_pte(&dart.hw, l1[0], &child_pa) == APPLE_DART_OK);
    assert(child_pa == dart.pt_pool[0].pa);
    l2 = (uint64_t *)dart.pt_pool[0].va;
    assert((l2[0x100u] & APPLE_DART_PTE_VALID) != 0u);
    assert((l2[0x100u] & APPLE_DART_T8020_PTE_DISABLE_SP) != 0u);
    assert((l2[0x100u] & APPLE_DART_PTE_SP_END_FULL) == APPLE_DART_PTE_SP_END_FULL);
    assert(apple_dart_decode_pte(&dart.hw, l2[0x100u], &leaf_pa) == APPLE_DART_OK);
    assert(leaf_pa == UINT64_C(0x810000000));

    /* Install SID 0 -> verify T8020 TTBR[0..3], TCR=0x80, RMW ENABLED_STREAMS preserving SID 2, TLBI 0x34/0x20 */
    assert(dp_sio_dart_install(&dart) == APPLE_DART_OK);
    assert(apple_dart_decode_ttbr(&dart.hw, bank.regs[APPLE_DART_T8020_REG_TTBR_BASE / 4u],
                                  &expected_ttbr_pa) == APPLE_DART_OK);
    assert(expected_ttbr_pa == dart.roots[0].pa);
    assert(bank.regs[(APPLE_DART_T8020_REG_TTBR_BASE + 4u) / 4u] == 0u);
    assert(bank.regs[APPLE_DART_T8020_REG_TCR_BASE / 4u] == APPLE_DART_T8020_TCR_TRANSLATE_ENABLE);
    assert(bank.regs[APPLE_DART_T8020_REG_ENABLED_STREAMS / 4u] == ((UINT32_C(1) << 2) | (UINT32_C(1) << 0)));
    assert(bank.flush_count == 1u);
    assert(bank.last_stream_select == UINT32_C(1));
    assert(bank.last_flush_cmd == APPLE_DART_T8020_CMD_INVALIDATE);
    assert(dp_sio_dart_read_error(&dart) == 0x80000004u);

    /* Dynamic map into TTBR[1] (IOVA 0x40000000 = 1 GiB) after install MUST program TTBR[1]! */
    assert(dp_sio_dart_map_range(&dart, UINT64_C(0x40000000), UINT64_C(0x830000000), 4096u) == APPLE_DART_OK);
    assert(dart.roots[1].va != NULL);
    assert(apple_dart_decode_ttbr(&dart.hw, bank.regs[(APPLE_DART_T8020_REG_TTBR_BASE + 4u) / 4u],
                                  &expected_ttbr_pa) == APPLE_DART_OK);
    assert(expected_ttbr_pa == dart.roots[1].pa);

    /* Uninstall SID 0 -> SID 2 MUST stay enabled, TCR/TTBRs cleared, TLBI flushed */
    assert(dp_sio_dart_uninstall(&dart) == APPLE_DART_OK);
    assert(bank.regs[APPLE_DART_T8020_REG_ENABLED_STREAMS / 4u] == (UINT32_C(1) << 2));
    assert(bank.regs[APPLE_DART_T8020_REG_TCR_BASE / 4u] == 0u);
    assert(bank.regs[APPLE_DART_T8020_REG_TTBR_BASE / 4u] == 0u);
    assert(bank.regs[(APPLE_DART_T8020_REG_TTBR_BASE + 4u) / 4u] == 0u);

    /* Destroy frees every single allocated page */
    dp_sio_dart_destroy(&dart);
    assert(pool.alloc_count > 0u);
    assert(pool.alloc_count == pool.free_count);
}

static void
test_t6000_dual_bank_sio_dart(void)
{
    struct fake_dart_bank bank0, bank1;
    struct fake_page_pool pool;
    struct dp_sio_dart_ops ops;
    struct dp_sio_dart dart;
    uint64_t *l2;
    uint64_t pa0 = 0u, pa1 = 0u, leaf_pa = 0u;

    memset(&bank0, 0, sizeof(bank0));
    memset(&bank1, 0, sizeof(bank1));
    memset(&pool, 0, sizeof(pool));
    bank0.is_t8020 = true;
    bank1.is_t8020 = true;
    /* T6000 dart-sio: 16 KiB pages (page_shift = 14), 42-bit PA, dual bank */
    bank0.regs[APPLE_DART_REG_PARAMS1 / 4u] = (14u << 24);
    bank1.regs[APPLE_DART_REG_PARAMS1 / 4u] = (14u << 24);
    /* Pre-existing sibling stream SID 2 (MCA0) enabled on BOTH banks */
    bank0.regs[APPLE_DART_T8020_REG_ENABLED_STREAMS / 4u] = (UINT32_C(1) << 2);
    bank1.regs[APPLE_DART_T8020_REG_ENABLED_STREAMS / 4u] = (UINT32_C(1) << 2);
    /* Fault only on bank 1 -> dp_sio_dart_read_error must surface it */
    bank1.regs[APPLE_DART_T8020_REG_ERROR / 4u] = 0x80000002u;

    /* 40-bit PA (> 36-bit!) proves 42-bit DART2 PTE encoding */
    pool.next_pa = UINT64_C(0x10000000000);
    ops = make_ops(&pool, &bank0, &bank1, 0x4000u);

    assert(dp_sio_dart_init(&dart, &ops, APPLE_DART_GEN_T6000, 0u) == APPLE_DART_OK);
    assert(dart.hw.gen == APPLE_DART_GEN_T6000);
    assert(dart.hw.page_size == 16384u);
    assert(dart.hw.pa_width == 42u);
    assert(dart.hw.va_width == 32u);
    assert(dart.bank_count == 2u);

    /* Map 32 KiB at 0x200000 -> 42-bit PA 0x20010000000 */
    assert(dp_sio_dart_map_range(&dart, 0x200000u, UINT64_C(0x20010000000), 32768u) == APPLE_DART_OK);
    l2 = (uint64_t *)dart.pt_pool[0].va;
    /* DART2 leaf PTE: NO DISABLE_SP (bit 1 = NO_CACHE = 0) */
    assert((l2[0x200000u >> 14] & APPLE_DART_DART2_PTE_NO_CACHE) == 0u);
    assert((l2[0x200000u >> 14] & APPLE_DART_PTE_VALID) != 0u);
    assert(apple_dart_decode_pte(&dart.hw, l2[0x200000u >> 14], &leaf_pa) == APPLE_DART_OK);
    assert(leaf_pa == UINT64_C(0x20010000000));

    /* Install -> BOTH banks receive identical TTBR[0], TCR=0x80, RMW ENABLED_STREAMS, TLBI */
    assert(dp_sio_dart_install(&dart) == APPLE_DART_OK);
    assert(apple_dart_decode_ttbr(&dart.hw, bank0.regs[APPLE_DART_T8020_REG_TTBR_BASE / 4u], &pa0) == APPLE_DART_OK);
    assert(apple_dart_decode_ttbr(&dart.hw, bank1.regs[APPLE_DART_T8020_REG_TTBR_BASE / 4u], &pa1) == APPLE_DART_OK);
    assert(pa0 == dart.roots[0].pa && pa1 == dart.roots[0].pa);
    assert(bank0.regs[APPLE_DART_T8020_REG_TCR_BASE / 4u] == APPLE_DART_T8020_TCR_TRANSLATE_ENABLE);
    assert(bank1.regs[APPLE_DART_T8020_REG_TCR_BASE / 4u] == APPLE_DART_T8020_TCR_TRANSLATE_ENABLE);
    assert(bank0.regs[APPLE_DART_T8020_REG_ENABLED_STREAMS / 4u] == ((UINT32_C(1) << 2) | 1u));
    assert(bank1.regs[APPLE_DART_T8020_REG_ENABLED_STREAMS / 4u] == ((UINT32_C(1) << 2) | 1u));
    assert(bank0.flush_count == 1u && bank1.flush_count == 1u);
    assert(dp_sio_dart_read_error(&dart) == 0x80000002u);

    /* S4 reset -> mark_hw_reset + re-install re-programs BOTH banks without reallocating tables */
    uint32_t allocs_before = pool.alloc_count;
    dp_sio_dart_mark_hw_reset(&dart);
    assert(!dart.installed);
    assert(dp_sio_dart_install(&dart) == APPLE_DART_OK);
    assert(pool.alloc_count == allocs_before);
    assert(bank0.flush_count == 2u && bank1.flush_count == 2u);

    /* Uninstall -> BOTH banks preserve SID 2 and clear SID 0 */
    assert(dp_sio_dart_uninstall(&dart) == APPLE_DART_OK);
    assert(bank0.regs[APPLE_DART_T8020_REG_ENABLED_STREAMS / 4u] == (UINT32_C(1) << 2));
    assert(bank1.regs[APPLE_DART_T8020_REG_ENABLED_STREAMS / 4u] == (UINT32_C(1) << 2));
    assert(bank0.regs[APPLE_DART_T8020_REG_TCR_BASE / 4u] == 0u);
    assert(bank1.regs[APPLE_DART_T8020_REG_TCR_BASE / 4u] == 0u);

    dp_sio_dart_destroy(&dart);
    assert(pool.alloc_count == pool.free_count);

    /* Mismatched bank geometry MUST fail closed */
    bank1.regs[APPLE_DART_REG_PARAMS1 / 4u] = (12u << 24);
    assert(dp_sio_dart_init(&dart, &ops, APPLE_DART_GEN_T6000, 0u) == APPLE_DART_ERR_PARAMS);
    bank1.regs[APPLE_DART_REG_PARAMS1 / 4u] = (14u << 24);

    /* Partial install failure on bank 1 MUST roll back bank 0 (no IOMMU UAF!) */
    memset(&pool, 0, sizeof(pool));
    pool.next_pa = UINT64_C(0x10000000000);
    bank0.regs[APPLE_DART_T8020_REG_ENABLED_STREAMS / 4u] = (UINT32_C(1) << 2);
    bank1.regs[APPLE_DART_T8020_REG_ENABLED_STREAMS / 4u] = (UINT32_C(1) << 2);
    bank1.fail_tcr_write = true;
    ops = make_ops(&pool, &bank0, &bank1, 0x4000u);
    assert(dp_sio_dart_init(&dart, &ops, APPLE_DART_GEN_T6000, 0u) == APPLE_DART_OK);
    assert(dp_sio_dart_map_range(&dart, 0x200000u, UINT64_C(0x20010000000), 16384u) == APPLE_DART_OK);
    assert(dp_sio_dart_install(&dart) == APPLE_DART_ERR_IO);
    assert(!dart.installed && dart.armed_banks_mask == 0u);
    assert(bank0.regs[APPLE_DART_T8020_REG_ENABLED_STREAMS / 4u] == (UINT32_C(1) << 2));
    assert(bank0.regs[APPLE_DART_T8020_REG_TCR_BASE / 4u] == 0u);
    assert(bank0.regs[APPLE_DART_T8020_REG_TTBR_BASE / 4u] == 0u);
    assert(bank1.regs[APPLE_DART_T8020_REG_TTBR_BASE / 4u] == 0u);
    dp_sio_dart_destroy(&dart);
    assert(pool.alloc_count == pool.free_count);

    /* Flush timeout on bank 1 MUST roll back BOTH banks before returning error */
    bank1.fail_tcr_write = false;
    bank1.sticky_busy = true;
    memset(&pool, 0, sizeof(pool));
    pool.next_pa = UINT64_C(0x10000000000);
    ops = make_ops(&pool, &bank0, &bank1, 0x4000u);
    assert(dp_sio_dart_init(&dart, &ops, APPLE_DART_GEN_T6000, 0u) == APPLE_DART_OK);
    assert(dp_sio_dart_map_range(&dart, 0x200000u, UINT64_C(0x20010000000), 16384u) == APPLE_DART_OK);
    assert(dp_sio_dart_install(&dart) == APPLE_DART_ERR_TIMEOUT);
    assert(!dart.installed && dart.armed_banks_mask == 0u);
    assert(bank0.regs[APPLE_DART_T8020_REG_ENABLED_STREAMS / 4u] == (UINT32_C(1) << 2));
    assert(bank0.regs[APPLE_DART_T8020_REG_TCR_BASE / 4u] == 0u);
    assert(bank0.regs[APPLE_DART_T8020_REG_TTBR_BASE / 4u] == 0u);
    assert(bank1.regs[APPLE_DART_T8020_REG_ENABLED_STREAMS / 4u] == (UINT32_C(1) << 2));
    assert(bank1.regs[APPLE_DART_T8020_REG_TCR_BASE / 4u] == 0u);
    assert(bank1.regs[APPLE_DART_T8020_REG_TTBR_BASE / 4u] == 0u);
    dp_sio_dart_destroy(&dart);
    assert(pool.alloc_count == pool.free_count);
}

static void
test_t8110_3level_and_4level_v1_v2(void)
{
    struct fake_dart_bank bank;
    struct fake_page_pool pool;
    struct dp_sio_dart_ops ops;
    struct dp_sio_dart dart;
    uint64_t root_pa = 0u;

    /* A. T8110 v1 3-level (va_width = 36 -> TCR = 0x1, TLBI = 0x100|sid) */
    memset(&bank, 0, sizeof(bank));
    memset(&pool, 0, sizeof(pool));
    bank.regs[APPLE_DART_REG_PARAMS1 / 4u] = (14u << 24);
    bank.regs[APPLE_DART_T8110_REG_PARAMS3 / 4u] = (42u << 24) | (36u << 16) | 0x0100u;
    bank.regs[APPLE_DART_T8110_REG_PARAMS4 / 4u] = 16u;
    bank.regs[APPLE_DART_T8110_REG_ENABLE_STREAMS / 4u] = (UINT32_C(1) << 2);
    bank.regs[APPLE_DART_T8110_REG_ERROR / 4u] = 0x80000010u;

    pool.next_pa = UINT64_C(0x100000000);
    ops = make_ops(&pool, &bank, NULL, 0x4000u);

    assert(dp_sio_dart_init(&dart, &ops, APPLE_DART_GEN_T8110, 0u) == APPLE_DART_OK);
    assert(!dart.hw.four_level && dart.hw.table_levels == 2u && !dart.hw.has_v2_tlbi);
    /* 42-bit IOVA rejected on 3-level 36-bit T8110 */
    assert(dp_sio_dart_map_range(&dart, UINT64_C(0x10000000000), UINT64_C(0x100200000), 16384u) == APPLE_DART_ERR_RANGE);
    assert(dp_sio_dart_map_range(&dart, 0x100000u, UINT64_C(0x100200000), 16384u) == APPLE_DART_OK);
    assert(dp_sio_dart_install(&dart) == APPLE_DART_OK);
    assert(bank.regs[APPLE_DART_T8110_REG_TCR_BASE / 4u] == APPLE_DART_T8110_TCR_TRANSLATE_ENABLE);
    assert(bank.last_flush_cmd == (APPLE_DART_T8110_TLB_CMD_FLUSH_SID | 0u));
    assert(bank.regs[APPLE_DART_T8110_REG_ENABLE_STREAMS / 4u] == ((UINT32_C(1) << 2) | 1u));
    assert(dp_sio_dart_read_error(&dart) == 0x80000010u);
    assert(dp_sio_dart_uninstall(&dart) == APPLE_DART_OK);
    assert(bank.regs[APPLE_DART_T8110_REG_ENABLE_STREAMS / 4u] == (UINT32_C(1) << 2));
    dp_sio_dart_destroy(&dart);
    assert(pool.alloc_count == pool.free_count);

    /* B. T8110 v2.4 4-level (va_width = 42 -> TCR = 0x9, TLBI = 0x8100|sid, 0x10000000000 fw seg!) */
    memset(&bank, 0, sizeof(bank));
    memset(&pool, 0, sizeof(pool));
    bank.regs[APPLE_DART_REG_PARAMS1 / 4u] = (14u << 24);
    bank.regs[APPLE_DART_T8110_REG_PARAMS3 / 4u] = (42u << 24) | (42u << 16) | APPLE_DART_VERSION_V2_4;
    bank.regs[APPLE_DART_T8110_REG_PARAMS4 / 4u] = 16u;
    bank.regs[APPLE_DART_T8110_REG_ENABLE_STREAMS / 4u] = (UINT32_C(1) << 2);

    pool.next_pa = UINT64_C(0x100000000);
    ops = make_ops(&pool, &bank, NULL, 0x8000u);

    assert(dp_sio_dart_init(&dart, &ops, APPLE_DART_GEN_T8110, 0u) == APPLE_DART_OK);
    assert(dart.hw.four_level && dart.hw.table_levels == 3u && dart.hw.has_v2_tlbi);
    assert(dp_sio_dart_map_range(&dart, UINT64_C(0x10000000000), UINT64_C(0x200000000), 32768u) == APPLE_DART_OK);
    assert(dp_sio_dart_install(&dart) == APPLE_DART_OK);
    assert(bank.regs[APPLE_DART_T8110_REG_TCR_BASE / 4u] ==
           (APPLE_DART_T8110_TCR_TRANSLATE_ENABLE | APPLE_DART_T8110_TCR_FOUR_LEVEL));
    assert(apple_dart_decode_ttbr(&dart.hw, bank.regs[APPLE_DART_T8110_REG_TTBR_BASE / 4u], &root_pa) == APPLE_DART_OK);
    assert(root_pa == dart.roots[0].pa);
    assert(bank.last_flush_cmd == (APPLE_DART_T8110_TLB_V2 | APPLE_DART_T8110_TLB_CMD_FLUSH_SID | 0u));
    dp_sio_dart_destroy(&dart);
    assert(pool.alloc_count == pool.free_count);
}

static void
test_fail_closed_gen3_and_locked(void)
{
    struct fake_dart_bank bank;
    struct fake_page_pool pool;
    struct dp_sio_dart_ops ops;
    struct dp_sio_dart dart;

    /* 1. Gen3 fails closed with ZERO MMIO writes */
    memset(&bank, 0, sizeof(bank));
    memset(&pool, 0, sizeof(pool));
    bank.regs[APPLE_DART_REG_PARAMS1 / 4u] = (14u << 24);
    bank.regs[APPLE_DART_T8110_REG_PARAMS3 / 4u] = (42u << 24) | (42u << 16) | APPLE_DART_VERSION_GEN3;
    bank.regs[APPLE_DART_T8110_REG_PARAMS4 / 4u] = 64u;
    ops = make_ops(&pool, &bank, NULL, 0x20000u);
    assert(dp_sio_dart_init(&dart, &ops, APPLE_DART_GEN_GEN3, 0u) == APPLE_DART_ERR_UNSUPPORTED);
    assert(bank.write_count == 0u);

    /* 2. Locked T8020 (CONFIG_LOCK) fails closed with zero writes */
    memset(&bank, 0, sizeof(bank));
    bank.is_t8020 = true;
    bank.regs[APPLE_DART_REG_PARAMS1 / 4u] = (12u << 24);
    bank.regs[APPLE_DART_T8020_REG_CONFIG / 4u] = APPLE_DART_T8020_CONFIG_LOCK;
    ops = make_ops(&pool, &bank, NULL, 0x4000u);
    assert(dp_sio_dart_init(&dart, &ops, APPLE_DART_GEN_T8020, 0u) == APPLE_DART_ERR_PROTECTED);
    assert(bank.write_count == 0u);

    /* 3. Locked T8110 (PROTECT.TTBR_TCR) fails closed with zero writes */
    memset(&bank, 0, sizeof(bank));
    bank.regs[APPLE_DART_REG_PARAMS1 / 4u] = (14u << 24);
    bank.regs[APPLE_DART_T8110_REG_PARAMS3 / 4u] = (42u << 24) | (42u << 16) | 0x0100u;
    bank.regs[APPLE_DART_T8110_REG_PARAMS4 / 4u] = 16u;
    bank.regs[APPLE_DART_T8110_REG_PROTECT / 4u] = APPLE_DART_T8110_PROTECT_TTBR_TCR;
    ops = make_ops(&pool, &bank, NULL, 0x4000u);
    assert(dp_sio_dart_init(&dart, &ops, APPLE_DART_GEN_T8110, 0u) == APPLE_DART_ERR_PROTECTED);
    assert(bank.write_count == 0u);

    /* 4. OOB SID rejected */
    bank.regs[APPLE_DART_T8110_REG_PROTECT / 4u] = 0u;
    assert(dp_sio_dart_init(&dart, &ops, APPLE_DART_GEN_T8110, 16u) == APPLE_DART_ERR_RANGE);
}

int
main(void)
{
    test_adt_discovery_multigen();
    test_t8020_4k_sio_dart();
    test_t6000_dual_bank_sio_dart();
    test_t8110_3level_and_4level_v1_v2();
    test_fail_closed_gen3_and_locked();
    printf("AppleDpSioDartCore: PASS\n");
    return 0;
}
