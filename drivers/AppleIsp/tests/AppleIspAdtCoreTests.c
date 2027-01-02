/* SPDX-License-Identifier: MIT */
/*
 * Pure-C11 host E2E tests for AppleIspAdtCore.h (plain + Clang ASan/UBSan).
 *
 * Covers every failure mode in drivers/AppleIsp/FAILURE-MODES-isp-adt.md:
 *   - ISP-F1: Unsupported M1-M6 SoCs fail closed even with spoofed _CRS PAs
 *   - ISP-F2: Desktop / headless Mac missing /arm-io/isp* fails closed
 *   - ISP-F3: Incompatible DART generation (dart,gen3 on non-T8152, dart,t8020/t6000) fails closed
 *   - ISP-F4: Incompatible /arm-io/isp* compatible string fails closed
 *   - ISP-F5: _CRS count / base conflict against live ADT fails closed
 *   - ISP-F6: Legacy T6020 ntasi_isp_t6020_legacy_allowed gate preserved 100%
 *   - ISP-F7: Resource-less boot without live ADT fails closed
 *   - ISP-F8: Live-ADT shifted /arm-io/ranges translation for Coproc/PMGR/DART0..2/DAPF
 *   - ISP-F9: J813 (0x8142 FaceTime Camera) 100% exact parity (resource-less + _CRS)
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "AppleAdtCore.h"
#include "AppleIspCore.h"
#include "AppleIspAdtCore.h"

static int g_checks = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        g_checks++;                                                           \
        if (!(cond)) {                                                        \
            fprintf(stderr, "FAIL (%s:%d): %s\n", __FILE__, __LINE__, (msg)); \
            exit(1);                                                          \
        }                                                                     \
    } while (0)

typedef struct {
    uint8_t *buf;
    uint32_t len;
    uint32_t cap;
} AdtBuf;

static void adt_init(AdtBuf *b)
{
    b->cap = 16384u;
    b->len = 0u;
    b->buf = (uint8_t *)calloc(1u, b->cap);
    CHECK(b->buf != NULL, "calloc AdtBuf");
}

static void adt_free(AdtBuf *b)
{
    free(b->buf);
    b->buf = NULL;
    b->len = 0u;
    b->cap = 0u;
}

static void adt_reserve(AdtBuf *b, uint32_t extra)
{
    while (b->len + extra > b->cap) {
        b->cap *= 2u;
        b->buf = (uint8_t *)realloc(b->buf, b->cap);
        CHECK(b->buf != NULL, "realloc AdtBuf");
    }
}

static void adt_put_bytes(AdtBuf *b, const void *src, uint32_t n)
{
    adt_reserve(b, n);
    memcpy(b->buf + b->len, src, n);
    b->len += n;
}

static void adt_put_u32(AdtBuf *b, uint32_t v)
{
    uint8_t tmp[4];
    tmp[0] = (uint8_t)(v & 0xffu);
    tmp[1] = (uint8_t)((v >> 8) & 0xffu);
    tmp[2] = (uint8_t)((v >> 16) & 0xffu);
    tmp[3] = (uint8_t)((v >> 24) & 0xffu);
    adt_put_bytes(b, tmp, 4u);
}

static void adt_put_prop(AdtBuf *b, const char *name, const void *val, uint32_t size)
{
    char nbuf[32];
    memset(nbuf, 0, sizeof(nbuf));
    size_t nlen = strlen(name);
    CHECK(nlen < 32u, "prop name < 32");
    memcpy(nbuf, name, nlen);
    adt_put_bytes(b, nbuf, 32u);
    adt_put_u32(b, size);
    if (size > 0u)
        adt_put_bytes(b, val, size);
    uint32_t pad = ((size + 3u) & ~3u) - size;
    if (pad > 0u) {
        uint8_t z[4] = { 0, 0, 0, 0 };
        adt_put_bytes(b, z, pad);
    }
}

static void adt_put_str_prop(AdtBuf *b, const char *name, const char *s)
{
    adt_put_prop(b, name, s, (uint32_t)(strlen(s) + 1u));
}

static void adt_put_u32_prop(AdtBuf *b, const char *name, uint32_t v)
{
    uint8_t tmp[4];
    tmp[0] = (uint8_t)(v & 0xffu);
    tmp[1] = (uint8_t)((v >> 8) & 0xffu);
    tmp[2] = (uint8_t)((v >> 16) & 0xffu);
    tmp[3] = (uint8_t)((v >> 24) & 0xffu);
    adt_put_prop(b, name, tmp, 4u);
}

static void adt_begin_node(AdtBuf *b, const char *name, uint32_t extra_props, uint32_t nchildren)
{
    adt_put_u32(b, extra_props + 1u);
    adt_put_u32(b, nchildren);
    adt_put_str_prop(b, "name", name);
}

static void pack_reg_pair(uint8_t *dst, uint64_t a, uint64_t sz)
{
    for (int i = 0; i < 8; ++i) dst[i] = (uint8_t)((a >> (i * 8)) & 0xffu);
    for (int i = 0; i < 8; ++i) dst[8 + i] = (uint8_t)((sz >> (i * 8)) & 0xffu);
}

static void pack_range(uint8_t *dst, uint64_t bus, uint64_t par, uint64_t sz)
{
    for (int i = 0; i < 8; ++i) dst[i] = (uint8_t)((bus >> (i * 8)) & 0xffu);
    for (int i = 0; i < 8; ++i) dst[8 + i] = (uint8_t)((par >> (i * 8)) & 0xffu);
    for (int i = 0; i < 8; ++i) dst[16 + i] = (uint8_t)((sz >> (i * 8)) & 0xffu);
}

typedef struct {
    uint32_t chip_id;
    const char *arm_io_compat;
    uint64_t range_bus;
    uint64_t range_parent;
    uint64_t range_size;
    const char *pmgr_compat;
    uint64_t pmgr_bus;
    uint64_t pmgr_bus1;
    uint64_t pmgr_size1;
    int has_pmgr_bank1;
    int omit_isp;
    const char *isp_node;
    const char *isp_compat;
    uint64_t isp_coproc_bus;
    uint64_t isp_coproc_size;
    uint64_t isp_pmgr_bus;
    uint64_t isp_pmgr_size;
    int has_isp_pmgr;
    const char *dart_node;
    const char *dart_compat;
    uint64_t dart_bus[6];
    uint64_t dart_size[6];
    uint32_t dart_reg_count;
} IspSynthSpec;

static void build_isp_adt(AdtBuf *b, const IspSynthSpec *s)
{
    adt_init(b);
    uint32_t armio_children = 1u + (s->omit_isp ? 0u : 1u) + (s->dart_node ? 1u : 0u);
    adt_begin_node(b, "device-tree", 0u, 2u);
    adt_begin_node(b, "chosen", 1u, 0u);
    adt_put_u32_prop(b, "chip-id", s->chip_id);

    adt_begin_node(b, "arm-io", 2u, armio_children);
    adt_put_str_prop(b, "compatible", s->arm_io_compat);
    {
        uint8_t r[24];
        pack_range(r, s->range_bus, s->range_parent, s->range_size);
        adt_put_prop(b, "ranges", r, sizeof(r));
    }

    /* pmgr */
    {
        uint8_t reg[32];
        pack_reg_pair(reg + 0u, s->pmgr_bus, 0x18000ULL);
        if (s->has_pmgr_bank1) {
            pack_reg_pair(reg + 16u, s->pmgr_bus1,
                          s->pmgr_size1 ? s->pmgr_size1 : 0x18000ULL);
        }
        adt_begin_node(b, "pmgr", 2u, 0u);
        adt_put_str_prop(b, "compatible", s->pmgr_compat);
        adt_put_prop(b, "reg", reg, s->has_pmgr_bank1 ? 32u : 16u);
    }

    if (!s->omit_isp) {
        uint8_t reg[32];
        pack_reg_pair(reg + 0u, s->isp_coproc_bus, s->isp_coproc_size);
        pack_reg_pair(reg + 16u, s->isp_pmgr_bus,
                      s->isp_pmgr_size ? s->isp_pmgr_size : 0x18000ULL);
        adt_begin_node(b, s->isp_node, 2u, 0u);
        adt_put_str_prop(b, "compatible", s->isp_compat);
        adt_put_prop(b, "reg", reg, s->has_isp_pmgr ? 32u : 16u);
    }

    if (s->dart_node != NULL) {
        uint32_t cnt = s->dart_reg_count ? s->dart_reg_count : 3u;
        uint8_t reg[96];
        CHECK(cnt <= 6u, "dart_reg_count <= 6");
        for (uint32_t i = 0u; i < cnt; ++i)
            pack_reg_pair(reg + i * 16u, s->dart_bus[i], s->dart_size[i]);
        adt_begin_node(b, s->dart_node, 2u, 0u);
        adt_put_str_prop(b, "compatible", s->dart_compat);
        adt_put_prop(b, "reg", reg, cnt * 16u);
    }
}

static void test_isp_f1_unsupported_socs_fail_closed(void)
{
    static const uint32_t kUnsupported[] = {
        0x8103u, 0x6000u, 0x6001u, 0x6002u, /* M1 */
        0x8112u, 0x6021u, 0x6022u,          /* M2 non-T6020 */
        0x8122u, 0x6032u,                   /* M3 base / Ultra */
        0x8132u, 0x6040u, 0x6041u,          /* M4 family (unverified ISP_GEN_T6040) */
        0x8140u,                            /* A18 Pro */
        0x6051u, 0x6052u,                   /* M5 Max/Ultra (unverified DSID/heap) */
        0x9999u,
    };

    /* Spoofed J813 T8142 _CRS[0] base + spoofed T6031 9-window _CRS */
    static const uint64_t kSpoofT8142Base[1] = { 0x4a0000000ULL };
    static const uint64_t kSpoofT8142Len[1]  = { 0x1801000ULL };
    static const uint64_t kSpoofT6031Bases[9] = {
        0x38c000000ULL, 0x38e4c4000ULL, 0x38e4a8000ULL, 0x38e4b4000ULL,
        0x38e4bc000ULL, 0x38e4ac000ULL, 0x292280000ULL, 0x292284008ULL,
        0x292280100ULL
    };
    static const uint64_t kSpoofT6031Lens[9] = {
        0x2000000ULL, 0x1000ULL, 0x4000ULL, 0x4000ULL,
        0x4000ULL, 0x4000ULL, 0x1000ULL, 0x4cULL, 0x100ULL
    };

    for (size_t i = 0u; i < sizeof(kUnsupported) / sizeof(kUnsupported[0]); ++i) {
        uint32_t chip = kUnsupported[i];
        AdtBuf adt;
        IspSynthSpec spec = {
            .chip_id = chip,
            .arm_io_compat = "arm-io,test",
            .range_bus = 0ULL, .range_parent = 0ULL, .range_size = 0x600000000ULL,
            .pmgr_compat = "pmgr1,test", .pmgr_bus = 0x380700000ULL,
            .isp_node = "isp", .isp_compat = "isp,isp-generic-ex",
            .isp_coproc_bus = 0x4a0000000ULL, .isp_coproc_size = 0x4000000ULL,
            .isp_pmgr_bus = 0x380700000ULL, .has_isp_pmgr = 1,
            .dart_node = "dart-isp", .dart_compat = "dart,t8110",
            .dart_bus = { 0x4a28c0000ULL, 0x4a28e0000ULL, 0x4a2900000ULL,
                          0x4a28f4000ULL, 0x4a2914000ULL, 0x4a28d0000ULL },
            .dart_size = { 0xc000ULL, 0xc000ULL, 0xc000ULL,
                           0x4000ULL, 0x4000ULL, 0x4000ULL },
            .dart_reg_count = 6u,
        };
        build_isp_adt(&adt, &spec);

        APPLE_ISP_ADT_MMIO mmio;
        CHECK(AppleIspAdtQueryMmio(adt.buf, adt.len, &mmio) == 1, "query ok");

        APPLE_ISP_ADT_DECISION dec;
        AppleIspAdtResolveBackend(1, &mmio, NULL, NULL, 0u, &dec);
        CHECK(dec.Backend == APPLE_ISP_BACKEND_NONE &&
              dec.FailReason == APPLE_ISP_ADT_FAIL_UNSUPPORTED_SOC,
              "ISP-F1: unsupported SoC resource-less fails closed");

        AppleIspAdtResolveBackend(1, &mmio, kSpoofT8142Base, kSpoofT8142Len, 1u, &dec);
        CHECK(dec.Backend == APPLE_ISP_BACKEND_NONE &&
              dec.FailReason == APPLE_ISP_ADT_FAIL_UNSUPPORTED_SOC,
              "ISP-F1: unsupported SoC with spoofed T8142 _CRS fails closed");

        AppleIspAdtResolveBackend(1, &mmio, kSpoofT6031Bases, kSpoofT6031Lens, 9u, &dec);
        CHECK(dec.Backend == APPLE_ISP_BACKEND_NONE &&
              dec.FailReason == APPLE_ISP_ADT_FAIL_UNSUPPORTED_SOC,
              "ISP-F1: unsupported SoC with spoofed T6031 _CRS fails closed");

        adt_free(&adt);
    }
}

static void test_isp_f2_f3_f4_f5_f7_guards(void)
{
    /* ISP-F2: Desktop / headless Mac (supported 0x8142 chip but no /arm-io/isp* node) */
    {
        AdtBuf adt;
        IspSynthSpec spec = {
            .chip_id = 0x8142u,
            .arm_io_compat = "arm-io,t8142",
            .range_bus = 0ULL, .range_parent = 0ULL, .range_size = 0x600000000ULL,
            .pmgr_compat = "pmgr1,t8142", .pmgr_bus = 0x380700000ULL,
            .omit_isp = 1,
            .dart_node = NULL,
        };
        build_isp_adt(&adt, &spec);
        APPLE_ISP_ADT_MMIO mmio;
        CHECK(AppleIspAdtQueryMmio(adt.buf, adt.len, &mmio) == 1, "query desktop ADT");
        APPLE_ISP_ADT_DECISION dec;
        AppleIspAdtResolveBackend(1, &mmio, NULL, NULL, 0u, &dec);
        CHECK(dec.Backend == APPLE_ISP_BACKEND_NONE &&
              dec.FailReason == APPLE_ISP_ADT_FAIL_NO_ISP_NODE,
              "ISP-F2: desktop missing /arm-io/isp fails closed");
        adt_free(&adt);
    }

    /* ISP-F3: dart,gen3 on T8142 MUST fail closed */
    {
        AdtBuf adt;
        IspSynthSpec spec = {
            .chip_id = 0x8142u,
            .arm_io_compat = "arm-io,t8142",
            .range_bus = 0ULL, .range_parent = 0ULL, .range_size = 0x600000000ULL,
            .pmgr_compat = "pmgr1,t8142", .pmgr_bus = 0x380700000ULL,
            .isp_node = "isp", .isp_compat = "isp,isp-generic-ex",
            .isp_coproc_bus = 0x4a0000000ULL, .isp_coproc_size = 0x4000000ULL,
            .dart_node = "dart-isp", .dart_compat = "dart,gen3",
            .dart_bus = { 0x4a28c0000ULL, 0x4a28e0000ULL, 0x4a2900000ULL },
            .dart_size = { 0xc000ULL, 0xc000ULL, 0xc000ULL },
            .dart_reg_count = 3u,
        };
        build_isp_adt(&adt, &spec);
        APPLE_ISP_ADT_MMIO mmio;
        CHECK(AppleIspAdtQueryMmio(adt.buf, adt.len, &mmio) == 1, "query ok");
        APPLE_ISP_ADT_DECISION dec;
        AppleIspAdtResolveBackend(1, &mmio, NULL, NULL, 0u, &dec);
        CHECK(dec.Backend == APPLE_ISP_BACKEND_NONE &&
              dec.FailReason == APPLE_ISP_ADT_FAIL_DART_GEN_MISMATCH,
              "ISP-F3: dart,gen3 on T8142 fails closed");
        adt_free(&adt);
    }

    /* ISP-F4: incompatible /arm-io/isp compatible (ascwrap-v8 on T8142) MUST fail closed */
    {
        AdtBuf adt;
        IspSynthSpec spec = {
            .chip_id = 0x8142u,
            .arm_io_compat = "arm-io,t8142",
            .range_bus = 0ULL, .range_parent = 0ULL, .range_size = 0x600000000ULL,
            .pmgr_compat = "pmgr1,t8142", .pmgr_bus = 0x380700000ULL,
            .isp_node = "isp", .isp_compat = "iop-isp,ascwrap-v8",
            .isp_coproc_bus = 0x4a0000000ULL, .isp_coproc_size = 0x4000000ULL,
            .dart_node = "dart-isp", .dart_compat = "dart,t8110",
            .dart_bus = { 0x4a28c0000ULL, 0x4a28e0000ULL, 0x4a2900000ULL },
            .dart_size = { 0xc000ULL, 0xc000ULL, 0xc000ULL },
            .dart_reg_count = 3u,
        };
        build_isp_adt(&adt, &spec);
        APPLE_ISP_ADT_MMIO mmio;
        CHECK(AppleIspAdtQueryMmio(adt.buf, adt.len, &mmio) == 1, "query ok");
        APPLE_ISP_ADT_DECISION dec;
        AppleIspAdtResolveBackend(1, &mmio, NULL, NULL, 0u, &dec);
        CHECK(dec.Backend == APPLE_ISP_BACKEND_NONE &&
              dec.FailReason == APPLE_ISP_ADT_FAIL_COMPAT_MISMATCH,
              "ISP-F4: ascwrap-v8 on T8142 fails closed");
        adt_free(&adt);
    }

    /* ISP-F7: Resource-less boot without live ADT MUST fail closed */
    {
        APPLE_ISP_ADT_DECISION dec;
        AppleIspAdtResolveBackend(0, NULL, NULL, NULL, 0u, &dec);
        CHECK(dec.Backend == APPLE_ISP_BACKEND_NONE,
              "ISP-F7: resource-less boot with no ADT fails closed");
    }
}

static void test_isp_f6_f8_f9_verified_backends_and_j813_parity(void)
{
    /* ISP-F8 & ISP-F9: J813 (0x8142) exact parity + shifted /arm-io/ranges */
    {
        AdtBuf adt;
        IspSynthSpec spec = {
            .chip_id = 0x8142u,
            .arm_io_compat = "arm-io,t8142",
            .range_bus = 0ULL, .range_parent = 0x0ULL, .range_size = 0x600000000ULL,
            .pmgr_compat = "pmgr1,t8142", .pmgr_bus = 0x380700000ULL,
            .isp_node = "isp", .isp_compat = "isp,isp-generic-ex",
            .isp_coproc_bus = 0x4a0000000ULL, .isp_coproc_size = 0x4000000ULL,
            .isp_pmgr_bus = 0x380700000ULL, .has_isp_pmgr = 1,
            .dart_node = "dart-isp", .dart_compat = "dart,t8110",
            .dart_bus = { 0x4a28c0000ULL, 0x4a28e0000ULL, 0x4a2900000ULL,
                          0x4a28f4000ULL, 0x4a2914000ULL, 0x4a28d0000ULL },
            .dart_size = { 0xc000ULL, 0xc000ULL, 0xc000ULL,
                           0x4000ULL, 0x4000ULL, 0x4000ULL },
            .dart_reg_count = 6u,
        };
        build_isp_adt(&adt, &spec);
        APPLE_ISP_ADT_MMIO mmio;
        CHECK(AppleIspAdtQueryMmio(adt.buf, adt.len, &mmio) == 1, "J813 ADT query ok");
        CHECK(mmio.IspCoprocPa == 0x4a0000000ULL, "ISP-F9: J813 CoprocPa");
        CHECK(mmio.PmgrPa == 0x380700000ULL, "ISP-F9: J813 PmgrPa");
        CHECK(mmio.DartPa[0] == 0x4a28c0000ULL &&
              mmio.DartPa[1] == 0x4a28e0000ULL &&
              mmio.DartPa[2] == 0x4a2900000ULL, "ISP-F9: J813 Dart[0..2]");
        CHECK(mmio.DapfPa == 0x4a28d0000ULL, "ISP-F9: J813 DapfPa");

        /* Resource-less ACPI\AURAISP0 on J813 */
        APPLE_ISP_ADT_DECISION dec;
        AppleIspAdtResolveBackend(1, &mmio, NULL, NULL, 0u, &dec);
        CHECK(dec.Backend == APPLE_ISP_BACKEND_DIRECT_T8142 &&
              dec.FailReason == APPLE_ISP_ADT_FAIL_NONE,
              "ISP-F9: J813 resource-less routes to DIRECT_T8142");

        /* Matching _CRS[0] on J813 */
        uint64_t b0[1] = { 0x4a0000000ULL }, l0[1] = { 0x1801000ULL };
        AppleIspAdtResolveBackend(1, &mmio, b0, l0, 1u, &dec);
        CHECK(dec.Backend == APPLE_ISP_BACKEND_DIRECT_T8142,
              "ISP-F9: J813 matching _CRS routes to DIRECT_T8142");

        /* ISP-F5: Conflicting _CRS[0] on J813 fails closed */
        uint64_t bad_b[1] = { 0x38c000000ULL };
        AppleIspAdtResolveBackend(1, &mmio, bad_b, l0, 1u, &dec);
        CHECK(dec.Backend == APPLE_ISP_BACKEND_NONE &&
              dec.FailReason == APPLE_ISP_ADT_FAIL_CRS_MISMATCH,
              "ISP-F5: conflicting _CRS[0] on T8142 fails closed");
        adt_free(&adt);

        /* ISP-F8: Shifted +0x10000000 /arm-io/ranges */
        spec.range_parent = 0x10000000ULL;
        build_isp_adt(&adt, &spec);
        CHECK(AppleIspAdtQueryMmio(adt.buf, adt.len, &mmio) == 1, "shifted query ok");
        CHECK(mmio.IspCoprocPa == 0x4b0000000ULL &&
              mmio.PmgrPa == 0x390700000ULL &&
              mmio.DartPa[0] == 0x4b28c0000ULL &&
              mmio.DapfPa == 0x4b28d0000ULL,
              "ISP-F8: shifted /arm-io/ranges translates all ISP MMIOs");
        adt_free(&adt);
    }

    /* T6050 (M5 Pro / J714s): multi-bank PMGR (decoy pmgr[0]=0x280600000,
     * ISP pmgr[1]=0x280900000 matched via sub-page isp0 reg[1] size 0x3f4)
     * plus dart-isp0 reg[0..2] + reg[5] DAPF. */
    {
        AdtBuf adt;
        IspSynthSpec spec = {
            .chip_id = 0x6050u,
            .arm_io_compat = "arm-io,t6050",
            .range_bus = 0ULL, .range_parent = 0x200000000ULL, .range_size = 0x400000000ULL,
            .pmgr_compat = "pmgr1,t6050",
            .pmgr_bus = 0x080600000ULL,
            .pmgr_bus1 = 0x080900000ULL,
            .pmgr_size1 = 0x18000ULL,
            .has_pmgr_bank1 = 1,
            .isp_node = "isp0", .isp_compat = "isp,isp-generic-ex",
            .isp_coproc_bus = 0x380000000ULL, .isp_coproc_size = 0x4000000ULL,
            .isp_pmgr_bus = 0x080900000ULL, .isp_pmgr_size = 0x3f4ULL,
            .has_isp_pmgr = 1,
            .dart_node = "dart-isp0", .dart_compat = "dart,t8110",
            .dart_bus = { 0x3828c0000ULL, 0x3828e0000ULL, 0x382900000ULL,
                          0x3828f4000ULL, 0x382914000ULL, 0x3828d0000ULL },
            .dart_size = { 0xc000ULL, 0xc000ULL, 0xc000ULL,
                           0x4000ULL, 0x4000ULL, 0x4000ULL },
            .dart_reg_count = 6u,
        };
        build_isp_adt(&adt, &spec);
        APPLE_ISP_ADT_MMIO mmio;
        CHECK(AppleIspAdtQueryMmio(adt.buf, adt.len, &mmio) == 1, "T6050 ADT query ok");
        CHECK(mmio.IspCoprocPa == 0x580000000ULL, "T6050 CoprocPa");
        CHECK(mmio.PmgrPa == 0x280900000ULL && mmio.PmgrSize == 0x18000ULL,
              "T6050 sub-page isp0 reg[1] (0x3f4) selects pmgr[1] instead of decoy pmgr[0]");
        CHECK(mmio.DartPa[0] == 0x5828c0000ULL &&
              mmio.DartPa[1] == 0x5828e0000ULL &&
              mmio.DartPa[2] == 0x582900000ULL, "T6050 Dart[0..2]");
        CHECK(mmio.DapfPa == 0x5828d0000ULL &&
              (mmio.ValidMask & APPLE_ISP_ADT_RES_DAPF) != 0u, "T6050 DapfPa");

        APPLE_ISP_ADT_DECISION dec;
        AppleIspAdtResolveBackend(1, &mmio, NULL, NULL, 0u, &dec);
        CHECK(dec.Backend == APPLE_ISP_BACKEND_DIRECT_T6050 &&
              dec.FailReason == APPLE_ISP_ADT_FAIL_NONE,
              "T6050 resource-less routes to DIRECT_T6050");

        uint64_t b0[1] = { 0x580000000ULL }, l0[1] = { 0x4000000ULL };
        AppleIspAdtResolveBackend(1, &mmio, b0, l0, 1u, &dec);
        CHECK(dec.Backend == APPLE_ISP_BACKEND_DIRECT_T6050 &&
              dec.FailReason == APPLE_ISP_ADT_FAIL_NONE,
              "T6050 matching _CRS[0] routes to DIRECT_T6050");

        uint64_t bad_b[1] = { 0x4a0000000ULL };
        AppleIspAdtResolveBackend(1, &mmio, bad_b, l0, 1u, &dec);
        CHECK(dec.Backend == APPLE_ISP_BACKEND_NONE &&
              dec.FailReason == APPLE_ISP_ADT_FAIL_CRS_MISMATCH,
              "T6050 conflicting _CRS[0] fails closed");
        adt_free(&adt);
    }

    /* T6030, T6031, T6034 verified direct routing */
    {
        static const struct {
            uint32_t chip;
            const char *isp_node;
            const char *dart_node;
            const char *compat;
            uint64_t coproc;
            APPLE_ISP_BACKEND_KIND want;
        } kM3[] = {
            { 0x6030u, "isp",  "dart-isp",  "isp,t8101",       0x2c8000000ULL, APPLE_ISP_BACKEND_DIRECT_T6030 },
            { 0x6031u, "isp0", "dart-isp0", "isp,h13-generic", 0x38c000000ULL, APPLE_ISP_BACKEND_DIRECT_T6031 },
            { 0x6034u, "isp0", "dart-isp0", "isp,h13-generic", 0x38c000000ULL, APPLE_ISP_BACKEND_DIRECT_T6034 },
        };
        for (size_t i = 0u; i < 3u; ++i) {
            AdtBuf adt;
            IspSynthSpec spec = {
                .chip_id = kM3[i].chip,
                .arm_io_compat = "arm-io,m3",
                .range_bus = 0ULL, .range_parent = 0ULL, .range_size = 0x600000000ULL,
                .pmgr_compat = "pmgr1,m3", .pmgr_bus = 0x292280000ULL,
                .isp_node = kM3[i].isp_node, .isp_compat = kM3[i].compat,
                .isp_coproc_bus = kM3[i].coproc, .isp_coproc_size = 0x4000000ULL,
                .dart_node = kM3[i].dart_node, .dart_compat = "dart,t8110",
                .dart_bus = { kM3[i].coproc + 0x24a8000ULL, kM3[i].coproc + 0x24b4000ULL,
                              kM3[i].coproc + 0x24bc000ULL },
                .dart_size = { 0x4000ULL, 0x4000ULL, 0x4000ULL },
                .dart_reg_count = 3u,
            };
            build_isp_adt(&adt, &spec);
            APPLE_ISP_ADT_MMIO mmio;
            CHECK(AppleIspAdtQueryMmio(adt.buf, adt.len, &mmio) == 1, "M3 ADT query ok");

            uint64_t bases[9] = { kM3[i].coproc, 1, 2, 3, 4, 5, 6, 7, 8 };
            uint64_t lens[9]  = { 0x2000000ULL, 0x1000, 0x4000, 0x4000, 0x4000, 0x4000, 0x1000, 0x4c, 0x100 };
            APPLE_ISP_ADT_DECISION dec;
            AppleIspAdtResolveBackend(1, &mmio, bases, lens, 9u, &dec);
            CHECK(dec.Backend == kM3[i].want && dec.FailReason == APPLE_ISP_ADT_FAIL_NONE,
                  "M3 T6030/T6031/T6034 resolves cleanly");

            /* Short _CRS (< 9) fails closed */
            AppleIspAdtResolveBackend(1, &mmio, bases, lens, 8u, &dec);
            CHECK(dec.Backend == APPLE_ISP_BACKEND_NONE &&
                  dec.FailReason == APPLE_ISP_ADT_FAIL_CRS_MISMATCH,
                  "ISP-F5: short _CRS on M3 fails closed");
            adt_free(&adt);
        }
    }

    /* T8152 (M6 J804) verified ASCWrap-v8 + Gen3 DART + 16-window _CRS */
    {
        AdtBuf adt;
        IspSynthSpec spec = {
            .chip_id = 0x8152u,
            .arm_io_compat = "arm-io,t8152",
            .range_bus = 0ULL, .range_parent = 0ULL, .range_size = 0x600000000ULL,
            .pmgr_compat = "pmgr2,arch", .pmgr_bus = 0x303A10000ULL,
            .isp_node = "isp", .isp_compat = "iop-isp,ascwrap-v8",
            .isp_coproc_bus = 0x32c000000ULL, .isp_coproc_size = 0x4000000ULL,
            .dart_node = "dart-isp", .dart_compat = "dart,gen3",
            .dart_bus = { 0x32e940000ULL, 0x32e960000ULL, 0x32e980000ULL },
            .dart_size = { 0xc000ULL, 0xc000ULL, 0xc000ULL },
            .dart_reg_count = 3u,
        };
        build_isp_adt(&adt, &spec);
        APPLE_ISP_ADT_MMIO mmio;
        CHECK(AppleIspAdtQueryMmio(adt.buf, adt.len, &mmio) == 1, "T8152 ADT query ok");

        uint64_t bases[17] = {
            0x32c000000ULL, 0x32d600000ULL, 0x32d050000ULL, 0x32e9a1000ULL,
            0xf70010000ULL, 0x303a12200ULL, 0x32e940000ULL, 0x32e960000ULL,
            0x32e980000ULL, 0x32e950000ULL, 0x36fb10000ULL, 0x35a000340ULL,
            0x36e92c000ULL, 0x36e92a000ULL, 0x36d804000ULL, 0xf7000c000ULL,
            0ULL,
        };
        uint64_t lens[17] = {
            0x8000ULL, 0x74000ULL, 0x4000ULL, 0x20ULL,
            0x80ULL,   0x400ULL,   0xc000ULL, 0xc000ULL,
            0xc000ULL, 0x4000ULL,  0x8000ULL, 0x4ULL,
            0x4000ULL, 0x2000ULL,  0x4000ULL, 0x4000ULL,
            0ULL,
        };
        APPLE_ISP_ADT_DECISION dec;
        AppleIspAdtResolveBackend(1, &mmio, bases, lens, 16u, &dec);
        CHECK(dec.Backend == APPLE_ISP_BACKEND_T8152 && dec.FailReason == APPLE_ISP_ADT_FAIL_NONE,
              "T8152 16-window routes to APPLE_ISP_BACKEND_T8152");

        AppleIspAdtResolveBackend(1, &mmio, bases, lens, 12u, &dec);
        CHECK(dec.Backend == APPLE_ISP_BACKEND_NONE &&
              dec.FailReason == APPLE_ISP_ADT_FAIL_CRS_MISMATCH,
              "ISP-F5: T8152 legacy 12-window _CRS fails closed");

        AppleIspAdtResolveBackend(1, &mmio, bases, lens, 15u, &dec);
        CHECK(dec.Backend == APPLE_ISP_BACKEND_NONE &&
              dec.FailReason == APPLE_ISP_ADT_FAIL_CRS_MISMATCH,
              "ISP-F5: T8152 15-window _CRS fails closed");

        AppleIspAdtResolveBackend(1, &mmio, bases, lens, 17u, &dec);
        CHECK(dec.Backend == APPLE_ISP_BACKEND_NONE &&
              dec.FailReason == APPLE_ISP_ADT_FAIL_CRS_MISMATCH,
              "ISP-F5: T8152 17-window _CRS fails closed");
        adt_free(&adt);
    }

    /* ISP-F6: Legacy T6020 J414s exact 8-window preservation */
    {
        static const uint64_t kT6020Bases[8] = {
            NTASI_ISP_COPROC_BASE, NTASI_ISP_MBOX_BASE, NTASI_ISP_GPIO_BASE,
            NTASI_ISP_MBOX2_BASE, NTASI_ISP_PMGR_EAST_BASE, NTASI_ISP_DART_LLT_BASE,
            NTASI_ISP_DART_BULK_BASE, NTASI_ISP_DART_RT_BASE,
        };
        static const uint64_t kT6020Lens[8] = {
            NTASI_ISP_COPROC_SIZE, NTASI_ISP_MBOX_SIZE, NTASI_ISP_GPIO_SIZE,
            NTASI_ISP_MBOX2_SIZE, NTASI_ISP_PMGR_WINDOW_SIZE, NTASI_ISP_DART_REG_SIZE,
            NTASI_ISP_DART_REG_SIZE, NTASI_ISP_DART_REG_SIZE,
        };
        AdtBuf adt;
        IspSynthSpec spec = {
            .chip_id = 0x6020u,
            .arm_io_compat = "arm-io,t6020",
            .range_bus = 0ULL, .range_parent = 0ULL, .range_size = 0x600000000ULL,
            .pmgr_compat = "pmgr1,t6020", .pmgr_bus = 0x290280000ULL,
            .isp_node = "isp0", .isp_compat = "isp,h13-generic",
            .isp_coproc_bus = 0x384000000ULL, .isp_coproc_size = 0x4000000ULL,
            .dart_node = "dart-isp0", .dart_compat = "dart,t8110",
            .dart_bus = { 0x3860e8000ULL, 0x3860f4000ULL, 0x3860fc000ULL },
            .dart_size = { 0x4000ULL, 0x4000ULL, 0x4000ULL },
            .dart_reg_count = 3u,
        };
        build_isp_adt(&adt, &spec);
        APPLE_ISP_ADT_MMIO mmio;
        CHECK(AppleIspAdtQueryMmio(adt.buf, adt.len, &mmio) == 1, "T6020 ADT query ok");
        APPLE_ISP_ADT_DECISION dec;
        AppleIspAdtResolveBackend(1, &mmio, kT6020Bases, kT6020Lens, 8u, &dec);
        CHECK(dec.Backend == APPLE_ISP_BACKEND_LEGACY_T6020 &&
              dec.FailReason == APPLE_ISP_ADT_FAIL_NONE,
              "ISP-F6: T6020 exact 8-window routes to LEGACY_T6020");

        /* No-ADT legacy fallback on J414s still works ONLY for exact 8-window signature */
        AppleIspAdtResolveBackend(0, NULL, kT6020Bases, kT6020Lens, 8u, &dec);
        CHECK(dec.Backend == APPLE_ISP_BACKEND_LEGACY_T6020,
              "ISP-F6: T6020 no-ADT fallback preserved");
        adt_free(&adt);
    }
}

int main(void)
{
    test_isp_f1_unsupported_socs_fail_closed();
    test_isp_f2_f3_f4_f5_f7_guards();
    test_isp_f6_f8_f9_verified_backends_and_j813_parity();
    printf("AppleIsp ADT core tests: OK (%d checks)\n", g_checks);
    return 0;
}
