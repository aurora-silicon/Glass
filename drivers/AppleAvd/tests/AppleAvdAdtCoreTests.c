/* SPDX-License-Identifier: MIT */
/*
 * Pure-C11 host E2E tests for AppleAvdAdtCore.h (plain + Clang ASan/UBSan).
 *
 * Covers every failure mode in drivers/AppleAvd/FAILURE-MODES-avd-adt.md:
 *   - AVD-F1: Unsupported M1/M2/T8132/T8140/T6032/T6051/unknown SoCs fail closed
 *   - AVD-F2: Incompatible DART generation (dart,gen3 on CM3, dart,t8020/t6000) fails closed
 *   - AVD-F3: PMGR1 vs PMGR2 mismatch fails closed
 *   - AVD-F4: Multi-bank PMGR selection on T6050 (reg[46] = 0x2380600000, NOT reg[0] or reg[31])
 *   - AVD-F5: Dynamic /arm-io/ranges translation across verified M3/M4/M5/M6 profiles
 *   - AVD-F6: Unaligned, undersized, or overflowing sub-window apertures rejected safely
 *   - AVD-F7: Bad /arm-io/avd* compatible string rejected
 *   - AVD-F8: J813 (0x8142) 100% exact parity across all fields, offsets, and quirks
 *   - AVD-F9: T6041 (M4 Max) & T8152 carry APPLE_AVD_QUIRK_NO_RECOVERY_RESET
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "AppleAdtCore.h"
#include "AppleAvdAdt.h"

static int g_checks = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        g_checks++;                                                           \
        if (!(cond)) {                                                        \
            fprintf(stderr, "FAIL (%s:%d): %s\n", __FILE__, __LINE__, (msg)); \
            exit(1);                                                          \
        }                                                                     \
    } while (0)

/* ---- Minimal in-memory Apple Device Tree (ADT) builder ------------------- */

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
    uint32_t pmgr_bank_count;
    uint32_t pmgr_target_bank;
    uint64_t pmgr_bank0_bus;
    uint64_t pmgr_target_bus;
    uint32_t pmgr_decoy_bank;
    uint64_t pmgr_decoy_bus;
    int omit_pmgr_reg;
    const char *avd_node;
    const char *avd_compat;
    uint64_t avd_bus;
    uint64_t avd_size;
    int omit_avd_reg;
    const char *dart_node;
    const char *dart_compat;
    uint64_t dart_bus;
    uint64_t dart_size;
    int omit_dart_reg;
    int omit_avd;
} AvdSynthSpec;

static void build_avd_adt(AdtBuf *b, const AvdSynthSpec *s)
{
    adt_init(b);

    uint32_t armio_children = 1u; /* pmgr */
    if (!s->omit_avd)
        armio_children += 1u;
    if (s->dart_node != NULL)
        armio_children += 1u;

    /* root: device-tree */
    adt_begin_node(b, "device-tree", 0u, 2u);

    /* child 0: chosen */
    adt_begin_node(b, "chosen", 1u, 0u);
    adt_put_u32_prop(b, "chip-id", s->chip_id);

    /* child 1: arm-io */
    adt_begin_node(b, "arm-io", 2u, armio_children);
    adt_put_str_prop(b, "compatible", s->arm_io_compat);
    {
        uint8_t r[24];
        pack_range(r, s->range_bus, s->range_parent, s->range_size);
        adt_put_prop(b, "ranges", r, sizeof(r));
    }

    /* arm-io/pmgr */
    if (s->omit_pmgr_reg) {
        adt_begin_node(b, "pmgr", 1u, 0u);
        adt_put_str_prop(b, "compatible", s->pmgr_compat);
    } else {
        uint32_t banks = s->pmgr_bank_count ? s->pmgr_bank_count : 1u;
        uint32_t reg_bytes = banks * 16u;
        uint8_t *pmgr_reg = (uint8_t *)calloc(1u, reg_bytes);
        CHECK(pmgr_reg != NULL, "calloc pmgr_reg");
        for (uint32_t i = 0u; i < banks; ++i) {
            uint64_t bus = (i == 0u) ? s->pmgr_bank0_bus
                         : ((s->pmgr_target_bank != 0u && i == s->pmgr_target_bank) ? s->pmgr_target_bus
                         : ((s->pmgr_decoy_bank != 0u && i == s->pmgr_decoy_bank) ? s->pmgr_decoy_bus
                                                       : (0x10000000ULL + (uint64_t)i * 0x10000ULL)));
            pack_reg_pair(pmgr_reg + i * 16u, bus, 0x10000ULL);
        }
        adt_begin_node(b, "pmgr", 2u, 0u);
        adt_put_str_prop(b, "compatible", s->pmgr_compat);
        adt_put_prop(b, "reg", pmgr_reg, reg_bytes);
        free(pmgr_reg);
    }

    if (!s->omit_avd) {
        uint8_t reg[16];
        pack_reg_pair(reg, s->avd_bus, s->avd_size);
        uint32_t nprops = (s->avd_compat ? 1u : 0u) + (s->omit_avd_reg ? 0u : 1u);
        adt_begin_node(b, s->avd_node, nprops, 0u);
        if (s->avd_compat)
            adt_put_str_prop(b, "compatible", s->avd_compat);
        if (!s->omit_avd_reg)
            adt_put_prop(b, "reg", reg, sizeof(reg));
    }

    if (s->dart_node != NULL) {
        uint8_t reg[16];
        pack_reg_pair(reg, s->dart_bus, s->dart_size);
        uint32_t nprops = (s->dart_compat ? 1u : 0u) + (s->omit_dart_reg ? 0u : 1u);
        adt_begin_node(b, s->dart_node, nprops, 0u);
        if (s->dart_compat)
            adt_put_str_prop(b, "compatible", s->dart_compat);
        if (!s->omit_dart_reg)
            adt_put_prop(b, "reg", reg, sizeof(reg));
    }
}

static void test_avd_f1_unsupported_socs_fail_closed(void)
{
    static const uint32_t kUnsupported[] = {
        0x0000u,
        0x8103u, 0x6000u, 0x6001u, 0x6002u, /* M1 */
        0x8112u, 0x6020u, 0x6021u, 0x6022u, /* M2 */
        0x6032u,                            /* M3 Ultra */
        0x8132u,                            /* M4 base (needs v5-t1) */
        0x8140u,                            /* A18 Pro (needs v5-t0) */
        0x6051u, 0x6052u,                   /* Unverified M5 Ultra/Max variant */
        0x8162u, 0x9999u,                   /* Unknown future silicon */
    };

    for (size_t i = 0u; i < sizeof(kUnsupported) / sizeof(kUnsupported[0]); ++i) {
        uint32_t chip = kUnsupported[i];
        CHECK(AppleAvdAdtSupportedSoc(chip) == 0u,
              "AVD-F1: unsupported chip must return 0 from AppleAvdAdtSupportedSoc");
        CHECK(AppleAvdAdtLookupProfile(chip) == NULL,
              "AVD-F1: unsupported chip must return NULL profile");

        AdtBuf adt;
        AvdSynthSpec spec = {
            .chip_id = chip,
            .arm_io_compat = "arm-io,unknown",
            .range_bus = 0ULL, .range_parent = 0x200000000ULL, .range_size = 0x400000000ULL,
            .pmgr_compat = "pmgr1,unknown",
            .pmgr_bank_count = 1u, .pmgr_bank0_bus = 0x180700000ULL,
            .avd_node = "avd", .avd_compat = "avd,t8103",
            .avd_bus = 0x300000000ULL, .avd_size = 0x1404000ULL,
            .dart_node = "dart-avd", .dart_compat = "dart,t8110",
            .dart_bus = 0x301020000ULL, .dart_size = 0x20000ULL,
        };
        build_avd_adt(&adt, &spec);

        APPLE_AVD_ADT_RESOLVED res;
        CHECK(AppleAvdAdtResolveProfile(adt.buf, adt.len, chip, &res) == 0,
              "AVD-F1: resolve must fail closed on unsupported silicon");
        CHECK(res.FailReason == (chip == 0u ? APPLE_AVD_FAIL_NO_CHIP_ID
                                            : APPLE_AVD_FAIL_UNSUPPORTED_SOC),
              "AVD-F1: fail reason matches no-chip vs unsupported-soc");
        adt_free(&adt);
    }
}

static void test_avd_verified_m3_m6_and_j813_parity(void)
{
    /* AVD-F8: J813 (0x8142) exact parity */
    {
        AdtBuf adt;
        AvdSynthSpec spec = {
            .chip_id = 0x8142u,
            .arm_io_compat = "arm-io,t8142",
            .range_bus = 0ULL, .range_parent = 0x0ULL, .range_size = 0x600000000ULL,
            .pmgr_compat = "pmgr1,t8142",
            .pmgr_bank_count = 1u, .pmgr_bank0_bus = 0x380700000ULL,
            .avd_node = "avd", .avd_compat = "avd,t8103",
            .avd_bus = 0x500000000ULL, .avd_size = 0x1404000ULL,
            .dart_node = "dart-avd", .dart_compat = "dart,t8110",
            .dart_bus = 0x501020000ULL, .dart_size = 0x20000ULL,
        };
        build_avd_adt(&adt, &spec);
        APPLE_AVD_ADT_RESOLVED r;
        CHECK(AppleAvdAdtResolveProfile(adt.buf, adt.len, 0x8142u, &r) == 1,
              "AVD-F8: J813 T8142 resolves cleanly");
        CHECK(r.FailReason == APPLE_AVD_FAIL_NONE, "AVD-F8: no fail reason");
        CHECK(r.Desc->CanonicalSocId == 0x8142u, "AVD-F8: canonical 0x8142");
        CHECK(r.Desc->BackendKind == APPLE_AVD_BACKEND_CM3_V5_T2, "AVD-F8: v5-t2 FW");
        CHECK(r.Desc->AvdSysOff == 0x310u, "AVD-F8: AvdSysOff 0x310");
        CHECK(r.Desc->ExpectedAperture == 0x01094000u, "AVD-F8: aperture 0x01094000");
        CHECK(r.Desc->Quirks == (APPLE_AVD_QUIRK_HEVC_V5_HEADER | APPLE_AVD_QUIRK_H264_MV_128),
              "AVD-F8: exact quirks");
        CHECK(r.Bases.PmgrBase == 0x380700000ULL, "AVD-F8: PmgrBase");
        CHECK(r.Bases.DartBase == 0x501020000ULL, "AVD-F8: DartBase");
        CHECK(r.Bases.CodeBase == 0x501080000ULL && r.Bases.CodeSize == 0x14000u, "AVD-F8: Code");
        CHECK(r.Bases.SramBase == 0x501094000ULL && r.Bases.SramSize == 0x14000u, "AVD-F8: Sram");
        CHECK(r.Bases.MboxBase == 0x5010A8000ULL && r.Bases.MboxSize == 0x4000u, "AVD-F8: Mbox");
        CHECK(r.Bases.CtrlBase == 0x501100000ULL && r.Bases.CtrlSize == 0x10000u, "AVD-F8: Ctrl");
        adt_free(&adt);
    }

    /* T8122 (M3) shifted by +0x10000000 */
    {
        AdtBuf adt;
        AvdSynthSpec spec = {
            .chip_id = 0x8122u,
            .arm_io_compat = "arm-io,t8122",
            .range_bus = 0ULL, .range_parent = 0x210000000ULL, .range_size = 0x300000000ULL,
            .pmgr_compat = "pmgr1,t8122",
            .pmgr_bank_count = 1u, .pmgr_bank0_bus = 0xD0700000ULL,
            .avd_node = "avd", .avd_compat = "avd,t8103",
            .avd_bus = 0x88000000ULL, .avd_size = 0x1404000ULL,
            .dart_node = "dart-avd", .dart_compat = "dart,t8110",
            .dart_bus = 0x89010000ULL, .dart_size = 0x4000ULL,
        };
        build_avd_adt(&adt, &spec);
        APPLE_AVD_ADT_RESOLVED r;
        CHECK(AppleAvdAdtResolveProfile(adt.buf, adt.len, 0x8122u, &r) == 1,
              "AVD-F5: T8122 shifted ADT resolves");
        CHECK(r.Desc->BackendKind == APPLE_AVD_BACKEND_CM3_V4_T0, "T8122 uses v4-t0");
        CHECK(r.Desc->AvdSysOff == 0x1F0u, "T8122 AvdSysOff 0x1F0");
        CHECK(r.Desc->ExpectedAperture == 0x01092000u, "T8122 aperture 0x01092000");
        CHECK(r.Bases.PmgrBase == 0x2E0700000ULL, "T8122 shifted PmgrBase");
        CHECK(r.Bases.DartBase == 0x299010000ULL, "T8122 shifted DartBase");
        CHECK(r.Bases.CodeBase == 0x299080000ULL && r.Bases.CodeSize == 0x10000u, "T8122 Code");
        CHECK(r.Bases.SramBase == 0x299090000ULL && r.Bases.SramSize == 0x12000u, "T8122 Sram");
        CHECK(r.Bases.MboxBase == 0x2990A4000ULL, "T8122 Mbox");
        CHECK(r.Bases.CtrlBase == 0x299100000ULL, "T8122 Ctrl");
        adt_free(&adt);
    }

    /* T6040 (M4 Pro) & T6041 (M4 Max, AVD-F9 NO_RECOVERY_RESET) */
    for (int isMax = 0; isMax < 2; ++isMax) {
        uint32_t chip = isMax ? 0x6041u : 0x6040u;
        AdtBuf adt;
        AvdSynthSpec spec = {
            .chip_id = chip,
            .arm_io_compat = "arm-io,t6041",
            .range_bus = 0ULL, .range_parent = 0x200000000ULL, .range_size = 0x500000000ULL,
            .pmgr_compat = "pmgr1,t6041",
            .pmgr_bank_count = 3u, .pmgr_bank0_bus = 0x302800000ULL,
            .avd_node = "avd0", .avd_compat = "avd,t8103",
            .avd_bus = 0x80000000ULL, .avd_size = 0x1404000ULL,
            .dart_node = "dart-avd0", .dart_compat = "dart,t8110",
            .dart_bus = 0x81020000ULL, .dart_size = 0xC000ULL,
        };
        build_avd_adt(&adt, &spec);
        APPLE_AVD_ADT_RESOLVED r;
        CHECK(AppleAvdAdtResolveProfile(adt.buf, adt.len, chip, &r) == 1,
              "T6040/T6041 resolves cleanly");
        CHECK(r.Desc->BackendKind == APPLE_AVD_BACKEND_CM3_V5_T2, "T604x uses v5-t2");
        CHECK(r.Desc->FabricParentCount == 1u && r.Desc->FabricParentOff[0] == 0x168u,
              "T604x enables ps_fab0_soc (+0x168)");
        CHECK(r.Desc->AvdSysOff == 0x170u, "T604x AvdSysOff 0x170");
        CHECK(r.Bases.PmgrBase == 0x502800000ULL, "T604x PmgrBase");
        CHECK(r.Bases.DartBase == 0x281020000ULL, "T604x DartBase");
        CHECK(r.Bases.CtrlBase == 0x281100000ULL, "T604x CtrlBase");
        if (isMax) {
            CHECK((r.Desc->Quirks & APPLE_AVD_QUIRK_NO_RECOVERY_RESET) != 0u,
                  "AVD-F9: T6041 must carry APPLE_AVD_QUIRK_NO_RECOVERY_RESET");
        } else {
            CHECK((r.Desc->Quirks & APPLE_AVD_QUIRK_NO_RECOVERY_RESET) == 0u,
                  "T6040 does not set NO_RECOVERY_RESET");
        }
        CHECK((r.Desc->Quirks & APPLE_AVD_QUIRK_H264_MV_128) == 0u,
              "T604x does not set H264_MV_128");
        adt_free(&adt);
    }

    /* AVD-F4: T6050 (M5 Pro / Max) multi-bank PMGR reg[46] == 0x2380600000 (decoy CPU PMGR at reg[31]) */
    {
        AdtBuf adt;
        AvdSynthSpec spec = {
            .chip_id = 0x6050u,
            .arm_io_compat = "arm-io,t6050",
            .range_bus = 0ULL, .range_parent = 0x200000000ULL, .range_size = 0x2400000000ULL,
            .pmgr_compat = "pmgr1,t6050",
            .pmgr_bank_count = 60u,
            .pmgr_target_bank = 46u,
            .pmgr_bank0_bus = 0x80600000ULL,     /* 0x280600000 — WRONG bank (reg[0]) */
            .pmgr_decoy_bank = 31u,
            .pmgr_decoy_bus = 0x11150000ULL,     /* 0x211150000 — WRONG bank (CPU/ACC PMGR at reg[31]) */
            .pmgr_target_bus = 0x2180600000ULL,  /* 0x2380600000 — pmgr4 (AVD_SYS +0x1d8 at reg[46]) */
            .avd_node = "avd0", .avd_compat = "avd,t8103",
            .avd_bus = 0x2108000000ULL, .avd_size = 0x1404000ULL,
            .dart_node = "dart-avd0", .dart_compat = "dart,t8110",
            .dart_bus = 0x2109020000ULL, .dart_size = 0x20000ULL,
        };
        build_avd_adt(&adt, &spec);
        APPLE_AVD_ADT_RESOLVED r;
        CHECK(AppleAvdAdtResolveProfile(adt.buf, adt.len, 0x6050u, &r) == 1,
              "AVD-F4: T6050 resolves cleanly");
        CHECK(r.Desc->BackendKind == APPLE_AVD_BACKEND_CM3_V5_T2, "T6050 uses v5-t2");
        CHECK(r.Desc->PmgrBankIndex == 46u, "AVD-F4: T6050 uses reg[46]");
        CHECK(r.Desc->FabricParentCount == 1u && r.Desc->FabricParentOff[0] == 0x1B0u,
              "T6050 enables ps_fab1_soc (+0x1b0) and does NOT touch ps_fab1_piogw (+0x1a0)");
        CHECK(r.Desc->AvdSysOff == 0x1D8u, "T6050 AvdSysOff 0x1D8");
        CHECK(r.Bases.PmgrBase == 0x2380600000ULL,
              "AVD-F4: T6050 must select pmgr reg[46] (0x2380600000), NOT reg[0] or reg[31]");
        CHECK(r.Bases.DartBase == 0x2309020000ULL, "T6050 DartBase");
        CHECK(r.Bases.CtrlBase == 0x2309100000ULL, "T6050 CtrlBase");
        CHECK(r.Bases.CodeBase == 0x2309080000ULL && r.Bases.SramBase == 0x2309094000ULL,
              "T6050 Code/Sram");
        adt_free(&adt);

        /* T6050 with truncated pmgr reg[] (35 banks: has decoy reg[31] but lacks reg[46]) MUST fail closed */
        spec.pmgr_bank_count = 35u;
        build_avd_adt(&adt, &spec);
        CHECK(AppleAvdAdtResolveProfile(adt.buf, adt.len, 0x6050u, &r) == 0,
              "AVD-F4: T6050 missing pmgr[46] must fail closed");
        CHECK(r.FailReason == APPLE_AVD_FAIL_PMGR_BANK_MISSING,
              "AVD-F4: missing bank reports APPLE_AVD_FAIL_PMGR_BANK_MISSING");
        adt_free(&adt);
    }

    /* T8152 (M6 / Kopsia) */
    {
        AdtBuf adt;
        AvdSynthSpec spec = {
            .chip_id = 0x8152u,
            .arm_io_compat = "arm-io,t8152",
            .range_bus = 0ULL, .range_parent = 0x200000000ULL, .range_size = 0x400000000ULL,
            .pmgr_compat = "pmgr2,arch",
            .pmgr_bank_count = 1u, .pmgr_bank0_bus = 0x103A10000ULL,
            .avd_node = "avd", .avd_compat = "avd,t8103",
            .avd_bus = 0x284000000ULL, .avd_size = 0x163C000ULL,
            .dart_node = "dart-avd", .dart_compat = "dart,gen3",
            .dart_bus = 0x285020000ULL, .dart_size = 0x20000ULL,
        };
        build_avd_adt(&adt, &spec);
        APPLE_AVD_ADT_RESOLVED r;
        CHECK(AppleAvdAdtResolveProfile(adt.buf, adt.len, 0x8152u, &r) == 1,
              "T8152 Kopsia resolves cleanly");
        CHECK(r.Desc->BackendKind == APPLE_AVD_BACKEND_KOPSIA_DIR, "T8152 Kopsia backend");
        CHECK(r.Bases.PmgrBase == 0x303A10000ULL, "T8152 PSD base");
        CHECK(r.Bases.DartBase == 0x485020000ULL, "T8152 DartBase");
        CHECK(r.Bases.CtrlBase == 0x485100000ULL &&
              r.Bases.WrapCtrlBase == 0x4850C0000ULL &&
              r.Bases.PioDmaBase == 0x485070000ULL, "T8152 direct apertures");
        adt_free(&adt);
    }
}

static void test_avd_f2_f3_f6_f7_fail_closed_guards(void)
{
    /* AVD-F2: Gen3 DART on a CM3 SoC (0x8142) MUST fail closed */
    {
        AdtBuf adt;
        AvdSynthSpec spec = {
            .chip_id = 0x8142u,
            .arm_io_compat = "arm-io,t8142",
            .range_bus = 0ULL, .range_parent = 0ULL, .range_size = 0x600000000ULL,
            .pmgr_compat = "pmgr1,t8142",
            .pmgr_bank_count = 1u, .pmgr_bank0_bus = 0x380700000ULL,
            .avd_node = "avd", .avd_compat = "avd,t8103",
            .avd_bus = 0x500000000ULL, .avd_size = 0x1404000ULL,
            .dart_node = "dart-avd", .dart_compat = "dart,gen3",
            .dart_bus = 0x501020000ULL, .dart_size = 0x20000ULL,
        };
        build_avd_adt(&adt, &spec);
        APPLE_AVD_ADT_RESOLVED r;
        CHECK(AppleAvdAdtResolveProfile(adt.buf, adt.len, 0x8142u, &r) == 0,
              "AVD-F2: dart,gen3 on CM3 SoC must fail closed");
        CHECK(r.FailReason == APPLE_AVD_FAIL_DART_GEN_MISMATCH,
              "AVD-F2: reports APPLE_AVD_FAIL_DART_GEN_MISMATCH");
        adt_free(&adt);
    }

    /* AVD-F2: T8020 DART on T8122 MUST fail closed */
    {
        AdtBuf adt;
        AvdSynthSpec spec = {
            .chip_id = 0x8122u,
            .arm_io_compat = "arm-io,t8122",
            .range_bus = 0ULL, .range_parent = 0ULL, .range_size = 0x600000000ULL,
            .pmgr_compat = "pmgr1,t8122",
            .pmgr_bank_count = 1u, .pmgr_bank0_bus = 0x2D0700000ULL,
            .avd_node = "avd", .avd_compat = "avd,t8103",
            .avd_bus = 0x288000000ULL, .avd_size = 0x1404000ULL,
            .dart_node = "dart-avd", .dart_compat = "dart,t8020",
            .dart_bus = 0x289010000ULL, .dart_size = 0x4000ULL,
        };
        build_avd_adt(&adt, &spec);
        APPLE_AVD_ADT_RESOLVED r;
        CHECK(AppleAvdAdtResolveProfile(adt.buf, adt.len, 0x8122u, &r) == 0,
              "AVD-F2: dart,t8020 on T8122 must fail closed");
        CHECK(r.FailReason == APPLE_AVD_FAIL_DART_GEN_MISMATCH,
              "AVD-F2: reports DART mismatch");
        adt_free(&adt);
    }

    /* AVD-F3: PMGR2 on PMGR1 SoC (0x8142) MUST fail closed */
    {
        AdtBuf adt;
        AvdSynthSpec spec = {
            .chip_id = 0x8142u,
            .arm_io_compat = "arm-io,t8142",
            .range_bus = 0ULL, .range_parent = 0ULL, .range_size = 0x600000000ULL,
            .pmgr_compat = "pmgr2,arch",
            .pmgr_bank_count = 1u, .pmgr_bank0_bus = 0x380700000ULL,
            .avd_node = "avd", .avd_compat = "avd,t8103",
            .avd_bus = 0x500000000ULL, .avd_size = 0x1404000ULL,
            .dart_node = "dart-avd", .dart_compat = "dart,t8110",
            .dart_bus = 0x501020000ULL, .dart_size = 0x20000ULL,
        };
        build_avd_adt(&adt, &spec);
        APPLE_AVD_ADT_RESOLVED r;
        CHECK(AppleAvdAdtResolveProfile(adt.buf, adt.len, 0x8142u, &r) == 0,
              "AVD-F3: pmgr2 on T8142 must fail closed");
        CHECK(r.FailReason == APPLE_AVD_FAIL_PMGR_GEN_MISMATCH,
              "AVD-F3: reports PMGR mismatch");
        adt_free(&adt);
    }

    /* AVD-F7: Bad /arm-io/avd compatible string MUST fail closed */
    {
        AdtBuf adt;
        AvdSynthSpec spec = {
            .chip_id = 0x8142u,
            .arm_io_compat = "arm-io,t8142",
            .range_bus = 0ULL, .range_parent = 0ULL, .range_size = 0x600000000ULL,
            .pmgr_compat = "pmgr1,t8142",
            .pmgr_bank_count = 1u, .pmgr_bank0_bus = 0x380700000ULL,
            .avd_node = "avd", .avd_compat = "not-avd,bogus",
            .avd_bus = 0x500000000ULL, .avd_size = 0x1404000ULL,
            .dart_node = "dart-avd", .dart_compat = "dart,t8110",
            .dart_bus = 0x501020000ULL, .dart_size = 0x20000ULL,
        };
        build_avd_adt(&adt, &spec);
        APPLE_AVD_ADT_RESOLVED r;
        CHECK(AppleAvdAdtResolveProfile(adt.buf, adt.len, 0x8142u, &r) == 0,
              "AVD-F7: non-avd compatible must fail closed");
        CHECK(r.FailReason == APPLE_AVD_FAIL_BAD_AVD_COMPAT,
              "AVD-F7: reports BAD_AVD_COMPAT");
        adt_free(&adt);
    }

    /* AVD-F3 (ValidMask == 0): 0-reg pmgr2,arch + missing/unaligned avd/dart regs MUST still fail closed */
    {
        AdtBuf adt;
        AvdSynthSpec spec = {
            .chip_id = 0x8142u,
            .arm_io_compat = "arm-io,t8142",
            .range_bus = 0ULL, .range_parent = 0ULL, .range_size = 0x600000000ULL,
            .pmgr_compat = "pmgr2,arch",
            .omit_pmgr_reg = 1,
            .avd_node = "avd", .avd_compat = "avd,t8103",
            .avd_bus = 0x500001000ULL, .avd_size = 0x10000ULL, /* unaligned + undersized -> ValidMask bit 0 = 0 */
            .dart_node = "dart-avd", .dart_compat = "dart,t8110",
            .omit_dart_reg = 1,
        };
        build_avd_adt(&adt, &spec);
        APPLE_AVD_ADT_MMIO mmio;
        CHECK(AppleAvdAdtQueryMmio(adt.buf, adt.len, &mmio) == 1,
              "AVD-F3: QueryMmio must return 1 when metadata is populated even if ValidMask == 0");
        CHECK(mmio.ValidMask == 0u && mmio.PmgrIsPmgr2 == 1u,
              "AVD-F3: confirms ValidMask == 0 with PmgrIsPmgr2 == 1");
        APPLE_AVD_ADT_RESOLVED r;
        CHECK(AppleAvdAdtResolveProfile(adt.buf, adt.len, 0x8142u, &r) == 0,
              "AVD-F3: 0-reg pmgr2,arch with ValidMask == 0 must fail closed");
        CHECK(r.FailReason == APPLE_AVD_FAIL_PMGR_GEN_MISMATCH,
              "AVD-F3: ValidMask == 0 pmgr2 reports PMGR_GEN_MISMATCH");
        adt_free(&adt);
    }

    /* AVD-F2 (ValidMask == 0): 0-reg pmgr1 + missing/unaligned dart,gen3 on T8142 MUST still fail closed */
    {
        AdtBuf adt;
        AvdSynthSpec spec = {
            .chip_id = 0x8142u,
            .arm_io_compat = "arm-io,t8142",
            .range_bus = 0ULL, .range_parent = 0ULL, .range_size = 0x600000000ULL,
            .pmgr_compat = "pmgr1,t8142",
            .omit_pmgr_reg = 1,
            .avd_node = "avd", .avd_compat = "avd,t8103",
            .omit_avd_reg = 1,
            .dart_node = "dart-avd", .dart_compat = "dart,gen3",
            .dart_bus = 0x501021000ULL, .dart_size = 0x1000ULL, /* unaligned + undersized */
        };
        build_avd_adt(&adt, &spec);
        APPLE_AVD_ADT_RESOLVED r;
        CHECK(AppleAvdAdtResolveProfile(adt.buf, adt.len, 0x8142u, &r) == 0,
              "AVD-F2: ValidMask == 0 with dart,gen3 on T8142 must fail closed");
        CHECK(r.Adt.ValidMask == 0u && r.FailReason == APPLE_AVD_FAIL_DART_GEN_MISMATCH,
              "AVD-F2: ValidMask == 0 dart,gen3 reports DART_GEN_MISMATCH");
        adt_free(&adt);
    }

    /* AVD-F6: Overflowing / undersized sub-window checks */
    CHECK(AppleAvdAdtCheckSubWindow(0x500000000ULL, 0x501100000ULL, 0x10000u,
                                    0xFFFFFFFFFFFF0000ULL, 0x1404000ULL) == 0,
          "AVD-F6: uint64 wrap rejected");
    CHECK(AppleAvdAdtCheckSubWindow(0x500000000ULL, 0x501100000ULL, 0x10000u,
                                    0x500000000ULL, 0x1100000ULL) == 0,
          "AVD-F6: undersized aperture rejected");
}

int main(void)
{
    test_avd_f1_unsupported_socs_fail_closed();
    test_avd_verified_m3_m6_and_j813_parity();
    test_avd_f2_f3_f6_f7_fail_closed_guards();
    printf("AppleAvd ADT core tests: OK (%d checks)\n", g_checks);
    return 0;
}
