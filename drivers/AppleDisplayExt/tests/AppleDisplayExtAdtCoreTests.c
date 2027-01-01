/* SPDX-License-Identifier: MIT */
/* Host tests for AppleDisplayExtAdtCore: fail-closed ADT discovery, DART kind
 * classification (incl. dart,gen3/dart,t8152), and explicit SID resolution
 * (P0-32: FM-DE1..FM-DE10). */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../AppleDisplayExtAdtCore.h"
#include "../AppleDisplayExtSleepCore.h"

static int failures;

#define check(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            failures++;                                                    \
        }                                                                  \
    } while (0)

struct adt_buf {
    uint8_t bytes[4096];
    uint32_t len;
};

static void put_u32(struct adt_buf *b, uint32_t v)
{
    for (unsigned i = 0; i < 4u; i++) {
        b->bytes[b->len++] = (uint8_t)(v >> (i * 8u));
    }
}

static void put_u64_buf(uint8_t *dst, uint64_t v)
{
    for (unsigned i = 0; i < 8u; i++) {
        dst[i] = (uint8_t)(v >> (i * 8u));
    }
}

static void put_node(struct adt_buf *b, uint32_t props, uint32_t children)
{
    put_u32(b, props);
    put_u32(b, children);
}

static void put_prop(struct adt_buf *b, const char *name, const void *data, uint32_t size)
{
    size_t nlen = strlen(name);
    memset(b->bytes + b->len, 0, 32u);
    memcpy(b->bytes + b->len, name, nlen < 32u ? nlen : 32u);
    b->len += 32u;
    put_u32(b, size);
    if (size > 0u) {
        memcpy(b->bytes + b->len, data, size);
    }
    uint32_t aligned = (size + 3u) & ~3u;
    if (aligned > size) {
        memset(b->bytes + b->len + size, 0, aligned - size);
    }
    b->len += aligned;
}

static void put_prop_u32(struct adt_buf *b, const char *name, uint32_t v)
{
    uint8_t raw[4];
    raw[0] = (uint8_t)v;
    raw[1] = (uint8_t)(v >> 8u);
    raw[2] = (uint8_t)(v >> 16u);
    raw[3] = (uint8_t)(v >> 24u);
    put_prop(b, name, raw, 4u);
}

static void put_prop_reg2(struct adt_buf *b, uint64_t addr, uint64_t size)
{
    uint8_t raw[16];
    put_u64_buf(raw + 0u, addr);
    put_u64_buf(raw + 8u, size);
    put_prop(b, "reg", raw, 16u);
}

static void put_ranges(struct adt_buf *b, uint64_t bus, uint64_t parent, uint64_t size)
{
    uint8_t raw[24];
    put_u64_buf(raw + 0u, bus);
    put_u64_buf(raw + 8u, parent);
    put_u64_buf(raw + 16u, size);
    put_prop(b, "ranges", raw, 24u);
}

struct slot_spec {
    const char *dcpext_name;
    uint64_t coproc_bus;
    uint64_t coproc_size;
    const char *dart_dcp_name;
    uint64_t dart_dcp_bus;
    uint64_t dart_dcp_size;
    const char *dart_dcp_compat;
    const char *mapper_dcp_name;
    bool has_dcp_sid;
    uint32_t dcp_sid;
    const char *dart_disp_name;
    uint64_t dart_disp_bus;
    uint64_t dart_disp_size;
    const char *dart_disp_compat;
    const char *mapper_disp_name;
    bool has_disp_sid;
    uint32_t disp_sid;
    bool add_piodma;
    const char *piodma_name;
    uint32_t piodma_sid;
};

static void build_adt_slots(
    struct adt_buf *b,
    uint64_t range_bus,
    uint64_t range_parent,
    uint64_t range_size,
    const struct slot_spec *slots,
    uint32_t count)
{
    memset(b, 0, sizeof(*b));
    put_node(b, 1u, 1u);
    put_prop(b, "name", "device-tree", sizeof("device-tree"));
    put_node(b, 2u, count * 3u);
    put_prop(b, "name", "arm-io", sizeof("arm-io"));
    put_ranges(b, range_bus, range_parent, range_size);

    for (uint32_t i = 0; i < count; i++) {
        const struct slot_spec *s = &slots[i];

        put_node(b, 2u, 0u);
        put_prop(b, "name", s->dcpext_name, (uint32_t)strlen(s->dcpext_name) + 1u);
        put_prop_reg2(b, s->coproc_bus, s->coproc_size);

        uint32_t dcp_props = s->dart_dcp_compat ? 3u : 2u;
        uint32_t dcp_children = s->has_dcp_sid ? 1u : 0u;
        put_node(b, dcp_props, dcp_children);
        put_prop(b, "name", s->dart_dcp_name, (uint32_t)strlen(s->dart_dcp_name) + 1u);
        put_prop_reg2(b, s->dart_dcp_bus, s->dart_dcp_size);
        if (s->dart_dcp_compat) {
            put_prop(b, "compatible", s->dart_dcp_compat, (uint32_t)strlen(s->dart_dcp_compat) + 1u);
        }
        if (s->has_dcp_sid) {
            put_node(b, 2u, 0u);
            put_prop(b, "name", s->mapper_dcp_name, (uint32_t)strlen(s->mapper_dcp_name) + 1u);
            put_prop_u32(b, "reg", s->dcp_sid);
        }

        uint32_t disp_props = s->dart_disp_compat ? 3u : 2u;
        uint32_t disp_children = (s->has_disp_sid ? 1u : 0u) + (s->add_piodma ? 1u : 0u);
        put_node(b, disp_props, disp_children);
        put_prop(b, "name", s->dart_disp_name, (uint32_t)strlen(s->dart_disp_name) + 1u);
        put_prop_reg2(b, s->dart_disp_bus, s->dart_disp_size);
        if (s->dart_disp_compat) {
            put_prop(b, "compatible", s->dart_disp_compat, (uint32_t)strlen(s->dart_disp_compat) + 1u);
        }
        if (s->has_disp_sid) {
            put_node(b, 2u, 0u);
            put_prop(b, "name", s->mapper_disp_name, (uint32_t)strlen(s->mapper_disp_name) + 1u);
            put_prop_u32(b, "reg", s->disp_sid);
        }
        if (s->add_piodma) {
            put_node(b, 2u, 0u);
            put_prop(b, "name", s->piodma_name, (uint32_t)strlen(s->piodma_name) + 1u);
            put_prop_u32(b, "reg", s->piodma_sid);
        }
    }
}

/* FM-DE2/DE3/DE4: Explicit DART compatible classification. */
static void test_dart_classification(void)
{
    static const char c_gen3[] = "dart,gen3";
    static const char c_t8152[] = "dart,t8152";
    static const char c_t8110[] = "dart,t8110";
    static const char c_t6000[] = "dart,t6000";
    static const char c_t8020[] = "dart,t8020";
    static const char c_multi_gen3[] = "dart,t8110\0dart,gen3";
    static const char c_unknown[] = "dart,gen4";

    check(DispExtAdtClassifyDartCompat((const uint8_t *)c_gen3, sizeof(c_gen3)) == DispExtDartGen3);
    check(DispExtAdtClassifyDartCompat((const uint8_t *)c_t8152, sizeof(c_t8152)) == DispExtDartGen3);
    check(DispExtAdtClassifyDartCompat((const uint8_t *)c_multi_gen3, sizeof(c_multi_gen3)) == DispExtDartGen3);
    check(DispExtAdtClassifyDartCompat((const uint8_t *)c_t8110, sizeof(c_t8110)) == DispExtDartT8110);
    check(DispExtAdtClassifyDartCompat((const uint8_t *)c_t6000, sizeof(c_t6000)) == DispExtDartT6000);
    check(DispExtAdtClassifyDartCompat((const uint8_t *)c_t8020, sizeof(c_t8020)) == DispExtDartT8020);
    check(DispExtAdtClassifyDartCompat((const uint8_t *)c_unknown, sizeof(c_unknown)) == DispExtDartUnknown);
    check(DispExtAdtClassifyDartCompat(NULL, 0u) == DispExtDartUnknown);
}

/* FM-DE1 & FM-DE9: No Tier-3 T8142 fallback when ADT is missing (ChipId == 0 or 0x8142). */
static void test_no_tier3_fallback(void)
{
    DISPEXT_ADT_INVENTORY inv;
    DISPEXT_RESOLVED_HW hw;

    memset(&inv, 0, sizeof(inv));
    inv.ChipId = 0u;
    check(DispExtAdtResolveSlot(&inv, 0u, NULL, &hw) == DispExtResolveErrConfig);
    check(DispExtAdtResolveSlot(&inv, 1u, NULL, &hw) == DispExtResolveErrConfig);
    /* Must never select slot 1 via T8142 assumption when no slots exist. */
    check(DispExtAdtSelectSlotForPort(&inv, 0u) == 0u);
    check(DispExtAdtSelectSlotForPort(&inv, 1u) == 0u);

    /* Even with ChipId == 0x8142u, missing ADT must fail closed (no hardcoded PAs). */
    inv.ChipId = 0x8142u;
    check(DispExtAdtResolveSlot(&inv, 0u, NULL, &hw) == DispExtResolveErrConfig);
    check(DispExtAdtResolveSlot(&inv, 1u, NULL, &hw) == DispExtResolveErrConfig);
}

/* FM-DE8: Valid ADT-discovered T8142/J813, T6031/J516c, T6000, and unindexed single-slot SoCs. */
static void test_valid_adt_discovery(void)
{
    struct adt_buf b;
    DISPEXT_ADT_SCAN scratch;
    DISPEXT_ADT_INVENTORY inv;
    DISPEXT_RESOLVED_HW hw;

    /* T8142 / J813: two dcpext slots with dart,t8110, SID 23 (dcp) and SID 0 (disp, ignoring piodma 16). */
    {
        const struct slot_spec j813[2] = {
            {
                "dcpext0", 0x206e00000ULL, 0x10000ULL,
                "dart-dcpext0", 0x206340000ULL, 0x20000ULL, "dart,t8110", "mapper-dcpext0", true, 23u,
                "dart-dispext0", 0x206300000ULL, 0x0c000ULL, "dart,t8110", "mapper-dispext0", true, 0u,
                true, "mapper-dispext0-piodma", 16u,
            },
            {
                "dcpext1", 0x0aae00000ULL, 0x10000ULL,
                "dart-dcpext1", 0x0aa340000ULL, 0x20000ULL, "dart,t8110", "mapper-dcpext1", true, 23u,
                "dart-dispext1", 0x0aa300000ULL, 0x0c000ULL, "dart,t8110", "mapper-dispext1", true, 0u,
                true, "mapper-dispext1-piodma", 16u,
            },
        };
        build_adt_slots(&b, 0x0ULL, 0x300000000ULL, 0x300000000ULL, j813, 2u);
        check(DispExtAdtScanBuffer(b.bytes, b.len, 0x8142u, &scratch, &inv));
        check(inv.ValidSlotCount == 2u);

        check(DispExtAdtResolveSlot(&inv, 0u, NULL, &hw) == DispExtResolveOk);
        check(hw.HwSource == DISPEXT_HW_SOURCE_ADT);
        check(hw.CoprocPa == 0x506e00000ULL && hw.CoprocSize == 0x10000ULL);
        check(hw.DcpDartPa == 0x506340000ULL && hw.DcpDartSid == 23u && hw.DcpDartKind == DispExtDartT8110);
        check(hw.DispDartPa == 0x506300000ULL && hw.DispDartSid == 0u && hw.DispDartKind == DispExtDartT8110);

        check(DispExtAdtResolveSlot(&inv, 1u, NULL, &hw) == DispExtResolveOk);
        check(hw.CoprocPa == 0x3aae00000ULL);
        check(hw.DcpDartPa == 0x3aa340000ULL && hw.DcpDartSid == 23u);
        check(hw.DispDartPa == 0x3aa300000ULL && hw.DispDartSid == 0u);
    }

    /* T6031 / J516c: dart,t8110 with SID 5 (dcp) and SID 0 (disp). */
    {
        const struct slot_spec j516c[1] = {
            {
                "dcpext0", 0x106c00000ULL, 0x6c000ULL,
                "dart-dcpext0", 0x10530c000ULL, 0x4000ULL, "dart,t8110", "mapper-dcpext0", true, 5u,
                "dart-dispext0", 0x105304000ULL, 0x4000ULL, "dart,t8110", "mapper-dispext0", true, 0u,
                true, "mapper-dispext0-piodma", 4u,
            },
        };
        build_adt_slots(&b, 0x0ULL, 0x200000000ULL, 0x300000000ULL, j516c, 1u);
        check(DispExtAdtScanBuffer(b.bytes, b.len, 0x6031u, &scratch, &inv));
        check(DispExtAdtResolveSlot(&inv, 0u, NULL, &hw) == DispExtResolveOk);
        check(hw.DcpDartKind == DispExtDartT8110 && hw.DcpDartSid == 5u);
        check(hw.DispDartKind == DispExtDartT8110 && hw.DispDartSid == 0u);
    }

    /* T6000: dart,t6000 with SID 0 / 0, unindexed single slot. */
    {
        const struct slot_spec t6000[1] = {
            {
                "dcpext", 0x89c00000ULL, 0x10000ULL,
                "dart-dcpext", 0x8930c000ULL, 0x4000ULL, "dart,t6000", "mapper-dcpext", true, 0u,
                "dart-dispext", 0x89304000ULL, 0x4000ULL, "dart,t6000", "mapper-dispext", true, 0u,
                false, NULL, 0u,
            },
        };
        build_adt_slots(&b, 0x0ULL, 0x300000000ULL, 0x200000000ULL, t6000, 1u);
        check(DispExtAdtScanBuffer(b.bytes, b.len, 0x6000u, &scratch, &inv));
        check(DispExtAdtResolveSlot(&inv, 0u, NULL, &hw) == DispExtResolveOk);
        check(hw.DcpDartKind == DispExtDartT6000 && hw.DispDartKind == DispExtDartT6000);
        check(hw.DcpDartSid == 0u && hw.DispDartSid == 0u);
    }
}

/* FM-DE2/DE3/DE4/DE5: Gen3 (dart,gen3 / dart,t8152), T8020, unknown, and mixed DARTs fail closed. */
static void test_unsupported_and_unknown_darts_fail_closed(void)
{
    struct adt_buf b;
    DISPEXT_ADT_SCAN scratch;
    DISPEXT_ADT_INVENTORY inv;
    DISPEXT_RESOLVED_HW hw;

    static const struct {
        uint32_t chip;
        const char *dcp_compat;
        const char *disp_compat;
    } kBadCases[] = {
        { 0x8152u, "dart,gen3",  "dart,gen3"  }, /* M6 T8152 dart,gen3 */
        { 0x8152u, "dart,t8152", "dart,t8152" }, /* M6 T8152 dart,t8152 */
        { 0x8152u, "dart,t8110", "dart,gen3"  }, /* Mixed: disp is gen3 */
        { 0x8103u, "dart,t8020", "dart,t8020" }, /* M1 36-bit T8020 */
        { 0x8162u, "dart,gen4",  "dart,gen4"  }, /* Future unknown DART */
        { 0x8142u, NULL,         "dart,t8110" }, /* Missing dcp compatible */
        { 0x8142u, "dart,t8110", NULL         }, /* Missing disp compatible */
    };

    for (size_t i = 0; i < sizeof(kBadCases) / sizeof(kBadCases[0]); i++) {
        const struct slot_spec s[1] = {
            {
                "dcpext0", 0x106e00000ULL, 0x10000ULL,
                "dart-dcpext0", 0x106340000ULL, 0x20000ULL, kBadCases[i].dcp_compat, "mapper-dcpext0", true, 5u,
                "dart-dispext0", 0x106300000ULL, 0x0c000ULL, kBadCases[i].disp_compat, "mapper-dispext0", true, 0u,
                false, NULL, 0u,
            },
        };
        build_adt_slots(&b, 0x0ULL, 0x300000000ULL, 0x300000000ULL, s, 1u);
        check(DispExtAdtScanBuffer(b.bytes, b.len, kBadCases[i].chip, &scratch, &inv));
        check(DispExtAdtResolveSlot(&inv, 0u, NULL, &hw) == DispExtResolveErrUnsupported);
        /* FM-DE13: unsupported slots must NEVER be marked usable or receive SoC sleep roles. */
        check(!DispExtAdtSlotIsUsable(&inv, 0u));
        check(DispExtAdtUsableSlotCount(&inv) == 0u);
        check(ntasi_dext_sleep_role(0u, DispExtAdtSlotIsUsable(&inv, 0u), 0u) == -1);
    }
}

/* FM-DE6 & FM-DE7 & FM-DE10: Missing SIDs, PnP _CRS without ADT, and zero PA fail closed. */
static void test_missing_sid_and_pnp_crs_fail_closed(void)
{
    struct adt_buf b;
    DISPEXT_ADT_SCAN scratch;
    DISPEXT_ADT_INVENTORY inv;
    DISPEXT_RESOLVED_HW hw;
    DISPEXT_PNP_MEM pnp;

    /* Missing mapper-dcpext SID -> must NOT silently default to 23u! */
    {
        const struct slot_spec s[1] = {
            {
                "dcpext0", 0x106e00000ULL, 0x10000ULL,
                "dart-dcpext0", 0x106340000ULL, 0x20000ULL, "dart,t8110", NULL, false, 0u,
                "dart-dispext0", 0x106300000ULL, 0x0c000ULL, "dart,t8110", "mapper-dispext0", true, 0u,
                false, NULL, 0u,
            },
        };
        build_adt_slots(&b, 0x0ULL, 0x300000000ULL, 0x300000000ULL, s, 1u);
        check(DispExtAdtScanBuffer(b.bytes, b.len, 0x8112u, &scratch, &inv));
        check(DispExtAdtResolveSlot(&inv, 0u, NULL, &hw) == DispExtResolveErrConfig);
        check(!DispExtAdtSlotIsUsable(&inv, 0u));
        check(DispExtAdtUsableSlotCount(&inv) == 0u);
    }

    /* Missing mapper-dispext SID (only piodma present) -> must fail closed! */
    {
        const struct slot_spec s[1] = {
            {
                "dcpext0", 0x106e00000ULL, 0x10000ULL,
                "dart-dcpext0", 0x106340000ULL, 0x20000ULL, "dart,t8110", "mapper-dcpext0", true, 5u,
                "dart-dispext0", 0x106300000ULL, 0x0c000ULL, "dart,t8110", NULL, false, 0u,
                true, "mapper-dispext0-piodma", 4u,
            },
        };
        build_adt_slots(&b, 0x0ULL, 0x300000000ULL, 0x300000000ULL, s, 1u);
        check(DispExtAdtScanBuffer(b.bytes, b.len, 0x6031u, &scratch, &inv));
        check(DispExtAdtResolveSlot(&inv, 0u, NULL, &hw) == DispExtResolveErrConfig);
        check(!DispExtAdtSlotIsUsable(&inv, 0u));
        check(DispExtAdtUsableSlotCount(&inv) == 0u);
    }

    /* Tier-1 PnP _CRS without live ADT must fail closed (must not guess T8110 or SID 23u). */
    memset(&inv, 0, sizeof(inv));
    memset(&pnp, 0, sizeof(pnp));
    pnp.Count = 3u;
    pnp.Pa[0] = 0x506e00000ULL; pnp.Len[0] = 0x10000ULL;
    pnp.Pa[1] = 0x506340000ULL; pnp.Len[1] = 0x20000ULL;
    pnp.Pa[2] = 0x506300000ULL; pnp.Len[2] = 0x0c000ULL;
    check(DispExtAdtResolveSlot(&inv, 0u, &pnp, &hw) == DispExtResolveErrConfig);

    /* Tier-1 PnP _CRS WITH valid live ADT succeeds with explicit SID/kind and HwSource=PNP. */
    {
        const struct slot_spec s[1] = {
            {
                "dcpext0", 0x206e00000ULL, 0x10000ULL,
                "dart-dcpext0", 0x206340000ULL, 0x20000ULL, "dart,t8110", "mapper-dcpext0", true, 23u,
                "dart-dispext0", 0x206300000ULL, 0x0c000ULL, "dart,t8110", "mapper-dispext0", true, 0u,
                false, NULL, 0u,
            },
        };
        build_adt_slots(&b, 0x0ULL, 0x300000000ULL, 0x300000000ULL, s, 1u);
        check(DispExtAdtScanBuffer(b.bytes, b.len, 0x8142u, &scratch, &inv));
        check(DispExtAdtResolveSlot(&inv, 0u, &pnp, &hw) == DispExtResolveOk);
        check(hw.HwSource == DISPEXT_HW_SOURCE_PNP);
        check(hw.DcpDartKind == DispExtDartT8110 && hw.DcpDartSid == 23u && hw.DispDartSid == 0u);
    }

    /* Zero PA rejected (FM-DE10). */
    pnp.Pa[0] = 0ULL;
    check(DispExtAdtResolveSlot(&inv, 0u, &pnp, &hw) == DispExtResolveErrConfig);
}

/* FM-DE14 & FM-DE15 & FM-DE16 & FM-DE13:
 * - 22-entry /arm-io/ranges (like real j873 T8152 ADT) translates entry [21] cleanly;
 * - >32-entry /arm-io/ranges overflows and fails closed;
 * - untranslated BusAddr miss, window spilling past range end, and empty ranges fail closed;
 * - stray sibling mapper (mapper-dcpext0 under dart-dcpext1) rejected;
 * - mixed usable/unusable slots only route to usable slots. */
static void test_ranges_bounds_overflow_and_mapper_slot_match(void)
{
    struct adt_buf b;
    DISPEXT_ADT_SCAN scratch;
    DISPEXT_ADT_INVENTORY inv;
    DISPEXT_RESOLVED_HW hw;

    /* Helper: build a 1-slot ADT with custom multi-entry ranges property. */
    /* Case A: 22 entries in /arm-io/ranges, slot 0 lives in entry [21]! */
    {
        uint8_t ranges[22u * 24u];
        memset(ranges, 0, sizeof(ranges));
        for (uint32_t i = 0u; i < 21u; i++) {
            uint64_t base = 0x100000000ULL + (uint64_t)i * 0x10000000ULL;
            put_u64_buf(ranges + i * 24u + 0u, base);
            put_u64_buf(ranges + i * 24u + 8u, base + 0x100000000ULL);
            put_u64_buf(ranges + i * 24u + 16u, 0x01000000ULL);
        }
        /* Entry 21 (the 22nd entry): maps 0x800000000..+0x20000000 -> 0x500000000 */
        put_u64_buf(ranges + 21u * 24u + 0u, 0x800000000ULL);
        put_u64_buf(ranges + 21u * 24u + 8u, 0x500000000ULL);
        put_u64_buf(ranges + 21u * 24u + 16u, 0x20000000ULL);

        memset(&b, 0, sizeof(b));
        put_node(&b, 1u, 1u);
        put_prop(&b, "name", "device-tree", sizeof("device-tree"));
        put_node(&b, 2u, 3u);
        put_prop(&b, "name", "arm-io", sizeof("arm-io"));
        put_prop(&b, "ranges", ranges, (uint32_t)sizeof(ranges));

        put_node(&b, 2u, 0u);
        put_prop(&b, "name", "dcpext0", sizeof("dcpext0"));
        put_prop_reg2(&b, 0x806e00000ULL, 0x10000ULL);

        put_node(&b, 3u, 1u);
        put_prop(&b, "name", "dart-dcpext0", sizeof("dart-dcpext0"));
        put_prop_reg2(&b, 0x806340000ULL, 0x20000ULL);
        put_prop(&b, "compatible", "dart,t8110", sizeof("dart,t8110"));
        put_node(&b, 2u, 0u);
        put_prop(&b, "name", "mapper-dcpext0", sizeof("mapper-dcpext0"));
        put_prop_u32(&b, "reg", 23u);

        put_node(&b, 3u, 1u);
        put_prop(&b, "name", "dart-dispext0", sizeof("dart-dispext0"));
        put_prop_reg2(&b, 0x806300000ULL, 0x0c000ULL);
        put_prop(&b, "compatible", "dart,t8110", sizeof("dart,t8110"));
        put_node(&b, 2u, 0u);
        put_prop(&b, "name", "mapper-dispext0", sizeof("mapper-dispext0"));
        put_prop_u32(&b, "reg", 0u);

        check(DispExtAdtScanBuffer(b.bytes, b.len, 0x8142u, &scratch, &inv));
        check(inv.ValidSlotCount == 1u);
        check(DispExtAdtUsableSlotCount(&inv) == 1u);
        check(DispExtAdtResolveSlot(&inv, 0u, NULL, &hw) == DispExtResolveOk);
        check(hw.CoprocPa == 0x506e00000ULL);
        check(hw.DcpDartPa == 0x506340000ULL);
        check(hw.DispDartPa == 0x506300000ULL);
    }

    /* Case B: 33 entries in /arm-io/ranges (> DISPEXT_ADT_MAX_RANGES = 32) -> fail closed! */
    {
        uint8_t ranges[33u * 24u];
        memset(ranges, 0, sizeof(ranges));
        put_u64_buf(ranges + 0u, 0x0ULL);
        put_u64_buf(ranges + 8u, 0x300000000ULL);
        put_u64_buf(ranges + 16u, 0x300000000ULL);

        memset(&b, 0, sizeof(b));
        put_node(&b, 1u, 1u);
        put_prop(&b, "name", "device-tree", sizeof("device-tree"));
        put_node(&b, 2u, 3u);
        put_prop(&b, "name", "arm-io", sizeof("arm-io"));
        put_prop(&b, "ranges", ranges, (uint32_t)sizeof(ranges));

        put_node(&b, 2u, 0u);
        put_prop(&b, "name", "dcpext0", sizeof("dcpext0"));
        put_prop_reg2(&b, 0x106e00000ULL, 0x10000ULL);

        put_node(&b, 3u, 1u);
        put_prop(&b, "name", "dart-dcpext0", sizeof("dart-dcpext0"));
        put_prop_reg2(&b, 0x106340000ULL, 0x20000ULL);
        put_prop(&b, "compatible", "dart,t8110", sizeof("dart,t8110"));
        put_node(&b, 2u, 0u);
        put_prop(&b, "name", "mapper-dcpext0", sizeof("mapper-dcpext0"));
        put_prop_u32(&b, "reg", 23u);

        put_node(&b, 3u, 1u);
        put_prop(&b, "name", "dart-dispext0", sizeof("dart-dispext0"));
        put_prop_reg2(&b, 0x106300000ULL, 0x0c000ULL);
        put_prop(&b, "compatible", "dart,t8110", sizeof("dart,t8110"));
        put_node(&b, 2u, 0u);
        put_prop(&b, "name", "mapper-dispext0", sizeof("mapper-dispext0"));
        put_prop_u32(&b, "reg", 0u);

        check(!DispExtAdtScanBuffer(b.bytes, b.len, 0x8152u, &scratch, &inv));
        check(inv.ValidSlotCount == 0u);
        check(DispExtAdtUsableSlotCount(&inv) == 0u);
        check(DispExtAdtResolveSlot(&inv, 0u, NULL, &hw) == DispExtResolveErrConfig);
    }

    /* Case C (FM-DE15): BusAddr outside /arm-io/ranges MUST fail closed (never return raw BusAddr). */
    {
        const struct slot_spec s[1] = {
            {
                "dcpext0", 0x900000000ULL, 0x10000ULL, /* outside [0x0, 0x300000000) */
                "dart-dcpext0", 0x106340000ULL, 0x20000ULL, "dart,t8110", "mapper-dcpext0", true, 23u,
                "dart-dispext0", 0x106300000ULL, 0x0c000ULL, "dart,t8110", "mapper-dispext0", true, 0u,
                false, NULL, 0u,
            },
        };
        build_adt_slots(&b, 0x0ULL, 0x300000000ULL, 0x300000000ULL, s, 1u);
        check(!DispExtAdtScanBuffer(b.bytes, b.len, 0x8142u, &scratch, &inv));
        check(inv.ValidSlotCount == 0u);
        check(DispExtAdtResolveSlot(&inv, 0u, NULL, &hw) == DispExtResolveErrConfig);
    }

    /* Case D (FM-DE15): BusAddr inside range, but BusAddr + WindowSize spills past range end -> fail closed! */
    {
        const struct slot_spec s[1] = {
            {
                "dcpext0", 0x2ffffc000ULL, 0x10000ULL, /* end 0x30000c000 > range end 0x300000000 */
                "dart-dcpext0", 0x106340000ULL, 0x20000ULL, "dart,t8110", "mapper-dcpext0", true, 23u,
                "dart-dispext0", 0x106300000ULL, 0x0c000ULL, "dart,t8110", "mapper-dispext0", true, 0u,
                false, NULL, 0u,
            },
        };
        build_adt_slots(&b, 0x0ULL, 0x300000000ULL, 0x300000000ULL, s, 1u);
        check(!DispExtAdtScanBuffer(b.bytes, b.len, 0x8142u, &scratch, &inv));
        check(inv.ValidSlotCount == 0u);
    }

    /* Case E (FM-DE16): Stray sibling mapper-dcpext0 under dart-dcpext1 must NOT satisfy slot 1 SID. */
    {
        const struct slot_spec s[1] = {
            {
                "dcpext1", 0x0aae00000ULL, 0x10000ULL,
                "dart-dcpext1", 0x0aa340000ULL, 0x20000ULL, "dart,t8110", "mapper-dcpext0", true, 23u,
                "dart-dispext1", 0x0aa300000ULL, 0x0c000ULL, "dart,t8110", "mapper-dispext1", true, 0u,
                false, NULL, 0u,
            },
        };
        build_adt_slots(&b, 0x0ULL, 0x300000000ULL, 0x300000000ULL, s, 1u);
        check(DispExtAdtScanBuffer(b.bytes, b.len, 0x8142u, &scratch, &inv));
        check(DispExtAdtResolveSlot(&inv, 1u, NULL, &hw) == DispExtResolveErrConfig);
        check(!DispExtAdtSlotIsUsable(&inv, 1u));
        check(DispExtAdtUsableSlotCount(&inv) == 0u);
    }

    /* Case F (FM-DE13): Mixed ADT (slot 0 dart,gen3 unusable, slot 1 dart,t8110 usable)
     * must route ports only to usable slot 1 and never register sleep role on slot 0. */
    {
        const struct slot_spec mixed[2] = {
            {
                "dcpext0", 0x206e00000ULL, 0x10000ULL,
                "dart-dcpext0", 0x206340000ULL, 0x20000ULL, "dart,gen3", "mapper-dcpext0", true, 23u,
                "dart-dispext0", 0x206300000ULL, 0x0c000ULL, "dart,gen3", "mapper-dispext0", true, 0u,
                false, NULL, 0u,
            },
            {
                "dcpext1", 0x0aae00000ULL, 0x10000ULL,
                "dart-dcpext1", 0x0aa340000ULL, 0x20000ULL, "dart,t8110", "mapper-dcpext1", true, 5u,
                "dart-dispext1", 0x0aa300000ULL, 0x0c000ULL, "dart,t8110", "mapper-dispext1", true, 0u,
                false, NULL, 0u,
            },
        };
        build_adt_slots(&b, 0x0ULL, 0x300000000ULL, 0x300000000ULL, mixed, 2u);
        check(DispExtAdtScanBuffer(b.bytes, b.len, 0x8152u, &scratch, &inv));
        check(inv.ValidSlotCount == 2u);
        check(DispExtAdtUsableSlotCount(&inv) == 1u);
        check(!DispExtAdtSlotIsUsable(&inv, 0u));
        check(DispExtAdtSlotIsUsable(&inv, 1u));
        check(DispExtAdtSelectSlotForPort(&inv, 0u) == 1u);
        check(DispExtAdtSelectSlotForPort(&inv, 1u) == 1u);
        check(ntasi_dext_sleep_role(0u, DispExtAdtSlotIsUsable(&inv, 0u), 0u) == -1);
        check(ntasi_dext_sleep_role(1u, DispExtAdtSlotIsUsable(&inv, 1u), 1u) == 1);
    }
}

int main(void)
{
    test_dart_classification();
    test_no_tier3_fallback();
    test_valid_adt_discovery();
    test_unsupported_and_unknown_darts_fail_closed();
    test_missing_sid_and_pnp_crs_fail_closed();
    test_ranges_bounds_overflow_and_mapper_slot_match();
    if (failures != 0) {
        printf("apple-display-ext-adt: %d failure(s)\n", failures);
        return 1;
    }
    printf("apple-display-ext-adt: all tests passed\n");
    return 0;
}
