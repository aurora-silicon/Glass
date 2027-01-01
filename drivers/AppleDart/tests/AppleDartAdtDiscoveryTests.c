/* SPDX-License-Identifier: MIT */
/*
 * Host tests for AppleDartAdtDiscovery.h (FM-D4 & FM-D5):
 *  - "dart,gen3" and "dart,t8152" are NEVER collapsed into IsT8110 = 1u
 *  - "dart,t8020", "dart,t6000", "dart,t8110", "dart,gen3", and conflicts
 *    are accurately classified via common/dart/AppleDartCommon.h
 *  - Dual-die Ultra ADTs (/arm-io0 + /arm-io1 with independent ranges)
 *    discover DARTs on BOTH dies with accurate physical translations
 *  - AppleDartAdtFindBase locates the exact matched entry and its generation
 */

#include "../AppleDartAdtDiscovery.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        fprintf(stderr, "apple-dart-adt-discovery: FAIL: %s\n", what);
        exit(1);
    }
}

struct adt_buf {
    uint8_t *data;
    size_t   cap;
    size_t   pos;
};

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)(v & 0xffffffffu));
    put32(p + 4, (uint32_t)(v >> 32));
}

static void adt_append(struct adt_buf *b, const void *src, size_t n)
{
    check(b->pos + n <= b->cap, "adt buffer capacity");
    memcpy(b->data + b->pos, src, n);
    b->pos += n;
}

static void adt_node(struct adt_buf *b, uint32_t nprops, uint32_t nchildren)
{
    uint8_t hdr[8];
    put32(hdr + 0, nprops);
    put32(hdr + 4, nchildren);
    adt_append(b, hdr, sizeof(hdr));
}

static void adt_prop(struct adt_buf *b, const char *name, const void *val,
                     uint32_t size)
{
    uint8_t hdr[36];
    size_t nlen = strlen(name);
    uint32_t pad = (4u - (size & 3u)) & 3u;
    static const uint8_t zeros[4] = {0, 0, 0, 0};

    memset(hdr, 0, sizeof(hdr));
    check(nlen < 32u, "adt prop name length");
    memcpy(hdr, name, nlen);
    put32(hdr + 32, size);
    adt_append(b, hdr, sizeof(hdr));
    if (size != 0u)
        adt_append(b, val, size);
    if (pad != 0u)
        adt_append(b, zeros, pad);
}

static void adt_str(struct adt_buf *b, const char *name, const char *val)
{
    adt_prop(b, name, val, (uint32_t)(strlen(val) + 1u));
}

static void adt_u32(struct adt_buf *b, const char *name, uint32_t val)
{
    uint8_t raw[4];
    put32(raw, val);
    adt_prop(b, name, raw, sizeof(raw));
}

static void adt_range(struct adt_buf *b, uint64_t bus, uint64_t parent,
                      uint64_t size)
{
    uint8_t raw[24];
    put64(raw + 0, bus);
    put64(raw + 8, parent);
    put64(raw + 16, size);
    adt_prop(b, "ranges", raw, sizeof(raw));
}

static void adt_reg(struct adt_buf *b, uint64_t bus, uint64_t size)
{
    uint8_t raw[16];
    put64(raw + 0, bus);
    put64(raw + 8, size);
    adt_prop(b, "reg", raw, sizeof(raw));
}

static void test_gen3_not_collapsed_into_t8110(void)
{
    uint8_t raw[4096];
    struct adt_buf b = {raw, sizeof(raw), 0u};
    APPLE_DART_ADT_INVENTORY inv;
    APPLE_DART_ADT_INSTANCE found;

    adt_node(&b, 1u, 2u);
    adt_str(&b, "name", "device-tree");

    adt_node(&b, 2u, 0u);
    adt_str(&b, "name", "chosen");
    adt_u32(&b, "chip-id", 0x8152u);

    adt_node(&b, 2u, 4u);
    adt_str(&b, "name", "arm-io");
    adt_range(&b, 0u, UINT64_C(0x500000000), UINT64_C(0x100000000));

    /* Node 0: dart,gen3 (reg before compatible to test order independence!) */
    adt_node(&b, 3u, 0u);
    adt_str(&b, "name", "dart-apcie0");
    adt_reg(&b, UINT64_C(0x94000000), UINT64_C(0x20000));
    adt_str(&b, "compatible", "dart,gen3");

    /* Node 1: dart,t8152 */
    adt_node(&b, 3u, 0u);
    adt_str(&b, "name", "dart-apcie1");
    adt_str(&b, "compatible", "dart,t8152");
    adt_reg(&b, UINT64_C(0x95000000), UINT64_C(0x20000));

    /* Node 2: dart,t8110 (v2.4 >= 0x8000 aperture) */
    adt_node(&b, 3u, 0u);
    adt_str(&b, "name", "dart-apcie2");
    adt_str(&b, "compatible", "dart,t8110");
    adt_reg(&b, UINT64_C(0x96000000), UINT64_C(0x8000));

    /* Node 3: dart,t8020 */
    adt_node(&b, 3u, 0u);
    adt_str(&b, "name", "dart-sio");
    adt_str(&b, "compatible", "dart,t8020");
    adt_reg(&b, UINT64_C(0x35004000), UINT64_C(0x4000));

    check(AppleDartAdtDiscoverAll(raw, (uint32_t)b.pos, &inv) == 1,
          "FM-D5: discovers all 4 DART nodes");
    check(inv.ChipId == 0x8152u && inv.Count == 4u,
          "FM-D5: chip-id and count exact");

    check(AppleDartAdtFindBase(&inv, UINT64_C(0x594000000), UINT64_C(0x4000),
                               &found) == 1,
          "FM-D5: finds dart-apcie0");
    check(found.IsT8110 == 0u && found.IsGen3 == 1u &&
              found.Gen == (uint32_t)APPLE_DART_GEN_GEN3 &&
              found.IsApcie == 1u && found.Size == UINT64_C(0x20000),
          "FM-D5: dart,gen3 is NOT collapsed into IsT8110");

    check(AppleDartAdtFindBase(&inv, UINT64_C(0x595000000), UINT64_C(0x20000),
                               &found) == 1,
          "FM-D5: finds dart-apcie1");
    check(found.IsT8110 == 0u && found.IsGen3 == 1u &&
              found.Gen == (uint32_t)APPLE_DART_GEN_GEN3,
          "FM-D5: dart,t8152 classified as Gen3 and NOT IsT8110");

    check(AppleDartAdtFindBase(&inv, UINT64_C(0x596000000), UINT64_C(0x8000),
                               &found) == 1,
          "FM-D5: finds dart-apcie2");
    check(found.IsT8110 == 1u && found.IsGen3 == 0u &&
              found.Gen == (uint32_t)APPLE_DART_GEN_T8110,
          "FM-D5: dart,t8110 sets IsT8110=1 and IsGen3=0");

    check(AppleDartAdtFindBase(&inv, UINT64_C(0x535004000), UINT64_C(0x4000),
                               &found) == 1,
          "FM-D5: finds dart-sio");
    check(found.IsT8110 == 0u && found.IsGen3 == 0u &&
              found.Gen == (uint32_t)APPLE_DART_GEN_T8020 &&
              found.IsApcie == 0u,
          "FM-D5: dart,t8020 classified cleanly");
}

static void test_dual_die_ultra_arm_io_scan(void)
{
    uint8_t raw[4096];
    struct adt_buf b = {raw, sizeof(raw), 0u};
    APPLE_DART_ADT_INVENTORY inv;
    APPLE_DART_ADT_INSTANCE found;

    adt_node(&b, 1u, 3u);
    adt_str(&b, "name", "device-tree");

    adt_node(&b, 2u, 0u);
    adt_str(&b, "name", "chosen");
    adt_u32(&b, "chip-id", 0x6022u);

    /* Die 0: /arm-io0 -> parent base 0x500000000 */
    adt_node(&b, 2u, 1u);
    adt_str(&b, "name", "arm-io0");
    adt_range(&b, 0u, UINT64_C(0x500000000), UINT64_C(0x100000000));

    adt_node(&b, 3u, 0u);
    adt_str(&b, "name", "dart-apcie0");
    adt_str(&b, "compatible", "dart,t8110");
    adt_reg(&b, UINT64_C(0x94000000), UINT64_C(0x4000));

    /* Die 1: /arm-io1 -> parent base 0x2500000000 */
    adt_node(&b, 2u, 1u);
    adt_str(&b, "name", "arm-io1");
    adt_range(&b, 0u, UINT64_C(0x2500000000), UINT64_C(0x100000000));

    adt_node(&b, 3u, 0u);
    adt_str(&b, "name", "dart-apcie0");
    adt_str(&b, "compatible", "dart,t6000");
    adt_reg(&b, UINT64_C(0x94000000), UINT64_C(0x4000));

    check(AppleDartAdtDiscoverAll(raw, (uint32_t)b.pos, &inv) == 1,
          "FM-D4: dual-die /arm-io0 and /arm-io1 discovered");
    check(inv.Count == 2u, "FM-D4: both die-0 and die-1 DARTs recorded");

    check(AppleDartAdtFindBase(&inv, UINT64_C(0x594000000), UINT64_C(0x4000),
                               &found) == 1 &&
              found.Gen == (uint32_t)APPLE_DART_GEN_T8110,
          "FM-D4: die-0 DART translated via /arm-io0 ranges");
    check(AppleDartAdtFindBase(&inv, UINT64_C(0x2594000000), UINT64_C(0x4000),
                               &found) == 1 &&
              found.Gen == (uint32_t)APPLE_DART_GEN_T6000,
          "FM-D4: die-1 DART translated via /arm-io1 ranges");
}

static void adt_reg2(struct adt_buf *b, uint64_t bus0, uint64_t size0,
                     uint64_t bus1, uint64_t size1)
{
    uint8_t raw[32];
    put64(raw + 0, bus0);
    put64(raw + 8, size0);
    put64(raw + 16, bus1);
    put64(raw + 24, size1);
    adt_prop(b, "reg", raw, sizeof(raw));
}

static void test_reg1_filtering_and_dual_bank_t6000(void)
{
    uint8_t raw[4096];
    struct adt_buf b = {raw, sizeof(raw), 0u};
    APPLE_DART_ADT_INVENTORY inv;
    APPLE_DART_ADT_INSTANCE found;

    adt_node(&b, 1u, 2u);
    adt_str(&b, "name", "device-tree");

    adt_node(&b, 2u, 0u);
    adt_str(&b, "name", "chosen");
    adt_u32(&b, "chip-id", 0x6000u);

    adt_node(&b, 2u, 2u);
    adt_str(&b, "name", "arm-io");
    adt_range(&b, 0u, UINT64_C(0x200000000), UINT64_C(0x200000000));

    /* j700-style dart,t8110 with reg[1] clock-protection slice (reg BEFORE compatible) */
    adt_node(&b, 3u, 0u);
    adt_str(&b, "name", "dart-sio");
    adt_reg2(&b, UINT64_C(0x175060000), UINT64_C(0x20000),
             UINT64_C(0x0f079c000), UINT64_C(0x4000));
    adt_str(&b, "compatible", "dart,t8110");

    /* T6000 dual-bank dart-sio2: BOTH reg[0] and reg[1] MUST be recorded */
    adt_node(&b, 3u, 0u);
    adt_str(&b, "name", "dart-sio2");
    adt_reg2(&b, UINT64_C(0x19b004000), UINT64_C(0x4000),
             UINT64_C(0x19b008000), UINT64_C(0x4000));
    adt_str(&b, "compatible", "dart,t6000");

    check(AppleDartAdtDiscoverAll(raw, (uint32_t)b.pos, &inv) == 1,
          "FM-D5b: discovers filtered reg instances");
    check(inv.Count == 3u,
          "FM-D5b: t8110 reg[1] clock-protection slice dropped while t6000 keeps 2 banks");
    check(AppleDartAdtFindBase(&inv, UINT64_C(0x375060000), UINT64_C(0x20000), &found) == 1 &&
              found.Gen == (uint32_t)APPLE_DART_GEN_T8110,
          "FM-D5b: t8110 reg[0] recorded");
    check(AppleDartAdtFindBase(&inv, UINT64_C(0x2f079c000), UINT64_C(0x4000), &found) == 0,
          "FM-D5b: t8110 reg[1] non-DART clock-protection slice NOT recorded");
    check(AppleDartAdtFindBase(&inv, UINT64_C(0x39b004000), UINT64_C(0x4000), &found) == 1 &&
              found.Gen == (uint32_t)APPLE_DART_GEN_T6000,
          "FM-D5b: t6000 bank 0 recorded");
    check(AppleDartAdtFindBase(&inv, UINT64_C(0x39b008000), UINT64_C(0x4000), &found) == 1 &&
              found.Gen == (uint32_t)APPLE_DART_GEN_T6000,
          "FM-D5b: t6000 bank 1 recorded");
}

int main(void)
{
    test_gen3_not_collapsed_into_t8110();
    test_dual_die_ultra_arm_io_scan();
    test_reg1_filtering_and_dual_bank_t6000();
    printf("apple-dart-adt-discovery: dual-die + multi-gen classification passed\n");
    return 0;
}
