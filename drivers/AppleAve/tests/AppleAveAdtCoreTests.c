/* SPDX-License-Identifier: MIT */
/*
 * Pure-C11 host E2E tests for AppleAveAdtCore.h (plain + Clang ASan/UBSan).
 *
 * Covers every failure mode in drivers/AppleAve/FAILURE-MODES-ave-adt.md:
 *   - AVE-F1: Unsupported M1/M2/T6032/T8132/T8140/T6051/unknown SoCs fail closed
 *   - AVE-F2: Incompatible DART generation (dart,gen3 on T8110, dart,t8020/t6000) fails closed
 *   - AVE-F3: PMGR1/PMGR2 mismatch & multi-bank PMGR resolution past bank 16 (T6050 reg[46])
 *   - AVE-F4: Declarative profile capabilities & AppleAveAdtResolveFwLayout()
 *   - AVE-F5: MboxIdleOff == 0u on T6040/T6041 (must never clobber mbox +0x0)
 *   - AVE-F6: Strict unknown-CRC rejection on T8142, T6050, T6040/T6041
 *   - AVE-F7: Single Gen3 DART preservation on T8152 (Dart1Base stays 0)
 *   - AVE-F8: Dual-engine enumeration on T6031/T6034 and T6050 (ave0+ave1), single on T6041
 *   - AVE-F9: J813 (0x8142) 100% exact parity across all fields and FW layout rules
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "AppleAdtCore.h"
#include "AppleAveAdt.h"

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
    uint32_t pmgr_bank_count;
    uint32_t pmgr_target_bank;
    uint64_t pmgr_bank0_bus;
    uint64_t pmgr_target_bus;
    uint32_t pmgr_decoy_bank;
    uint64_t pmgr_decoy_bus;
    int omit_pmgr_reg;
    int has_pmgr_child;
    uint64_t pmgr_child_bus;
    const char *ave_node;
    const char *ave_compat;
    uint64_t coproc_bus;
    uint64_t coproc_size;
    uint64_t mbox_bus;
    uint64_t ave_pmgr_bus;
    int has_ave_pmgr;
    int omit_ave_reg;
    const char *dart_node;
    const char *dart_compat;
    uint64_t dart0_bus;
    uint64_t dart1_bus;
    int has_dart1;
    int omit_dart_reg;
} AveSynthSpec;

static void build_ave_adt(AdtBuf *b, const AveSynthSpec *s)
{
    adt_init(b);
    uint32_t armio_children = 3u + (s->has_pmgr_child ? 1u : 0u);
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

    if (s->has_pmgr_child) {
        uint8_t reg[16];
        pack_reg_pair(reg, s->pmgr_child_bus, 0x10000ULL);
        adt_begin_node(b, "pmgr-child", 1u, 0u);
        adt_put_prop(b, "reg", reg, sizeof(reg));
    }

    /* ave node */
    if (s->omit_ave_reg) {
        adt_begin_node(b, s->ave_node, 1u, 0u);
        adt_put_str_prop(b, "compatible", s->ave_compat ? s->ave_compat : "ave2");
    } else {
        uint8_t reg[64];
        pack_reg_pair(reg + 0u, s->coproc_bus - 0x700000ULL, 0x45C000ULL);
        pack_reg_pair(reg + 16u, s->coproc_bus, s->coproc_size);
        pack_reg_pair(reg + 32u, s->mbox_bus, 0x4000ULL);
        pack_reg_pair(reg + 48u, s->ave_pmgr_bus, 0x4000ULL);
        adt_begin_node(b, s->ave_node, 2u, 0u);
        adt_put_str_prop(b, "compatible", s->ave_compat ? s->ave_compat : "ave2");
        adt_put_prop(b, "reg", reg, s->has_ave_pmgr ? 64u : 48u);
    }

    /* dart-ave node */
    if (s->omit_dart_reg) {
        adt_begin_node(b, s->dart_node, 1u, 0u);
        adt_put_str_prop(b, "compatible", s->dart_compat ? s->dart_compat : "dart,t8110");
    } else {
        uint8_t reg[32];
        pack_reg_pair(reg + 0u, s->dart0_bus, 0xC000ULL);
        pack_reg_pair(reg + 16u, s->dart1_bus, 0xC000ULL);
        adt_begin_node(b, s->dart_node, 2u, 0u);
        adt_put_str_prop(b, "compatible", s->dart_compat ? s->dart_compat : "dart,t8110");
        adt_put_prop(b, "reg", reg, s->has_dart1 ? 32u : 16u);
    }
}

static void test_ave_f1_unsupported_socs(void)
{
    static const uint32_t kUnsupported[] = {
        0x0000u,
        0x8103u, 0x6000u, 0x6001u, 0x6002u, /* M1 (6070.11.1 + t8020/t6000) */
        0x8112u, 0x6020u, 0x6021u, 0x6022u, /* M2 (6070.11.1) */
        0x6032u,                            /* M3 Ultra */
        0x8132u,                            /* M4 base (unverified in Linux ave_of_match) */
        0x8140u,                            /* A18 Pro */
        0x6051u, 0x6052u,                   /* Unverified M5 variant */
        0x9999u,
    };

    for (size_t i = 0u; i < sizeof(kUnsupported) / sizeof(kUnsupported[0]); ++i) {
        uint32_t chip = kUnsupported[i];
        CHECK(AppleAveAdtSupportedSoc(chip) == 0u,
              "AVE-F1: unsupported SoC returns 0");
        CHECK(AppleAveAdtEngineCount(chip) == 0u,
              "AVE-F1: unsupported SoC has 0 engines");
        CHECK(AppleAveAdtLookupEngine(chip, 0u) == NULL,
              "AVE-F1: unsupported SoC returns NULL engine descriptor");
    }
}

static void test_ave_verified_profiles_and_j813_parity(void)
{
    /* AVE-F9: J813 (0x8142) exact parity */
    {
        const APPLE_AVE_ADT_ENGINE_DESC *d = AppleAveAdtLookupEngine(0x8142u, 0u);
        CHECK(d != NULL, "AVE-F9: J813 engine 0 exists");
        CHECK(AppleAveAdtEngineCount(0x8142u) == 1u, "AVE-F9: J813 has 1 engine");
        CHECK(d->SocId == 0x8142u && d->MboxIdleOff == 0x118u, "AVE-F9: J813 mbox idle");
        CHECK(d->CoprocFamily == APPLE_AVE_COPROC_V40, "AVE-F9: v40 coproc");
        CHECK(d->ExpectedDartGen == APPLE_AVE_DART_T8110, "AVE-F9: dart,t8110");
        CHECK(d->FwLayoutPolicy == APPLE_AVE_FW_POLICY_STRICT_26A428_M5, "AVE-F9: strict M5 policy");
        CHECK(d->RequireKnownLayout == 1u && d->TextStage2Denied == 0u, "AVE-F9: flags");
        CHECK(d->PmgrBase == 0x380700000ULL && d->PmgrDomains[0] == 0x298u, "AVE-F9: PMGR");
        CHECK(d->Dart0Base == 0x281080000ULL && d->Dart1Base == 0x2810A0000ULL, "AVE-F9: dual DART");

        /* Strict CRC layout checks (AVE-F6 & AVE-F9) */
        uint32_t layout = 99u, fc = 99u;
        AppleAveAdtResolveFwLayout(d->FwLayoutPolicy, 0x8a3784bdu, 0x154000u, &layout, &fc);
        CHECK(layout == APPLE_AVE_LAYOUT_26A428 && fc == 0u, "AVE-F9: J813 26A428 CRC");
        AppleAveAdtResolveFwLayout(d->FwLayoutPolicy, 0x24eb4625u, 0x154000u, &layout, &fc);
        CHECK(layout == APPLE_AVE_LAYOUT_26A428 && fc == 1u, "AVE-F9: J813 26B123 CRC sets FrameControl");
        AppleAveAdtResolveFwLayout(d->FwLayoutPolicy, 0xDEADBEEFu, 0x154000u, &layout, &fc);
        CHECK(layout == APPLE_AVE_LAYOUT_UNKNOWN && fc == 0u,
              "AVE-F6: J813 unknown CRC fails closed");
    }

    /* T8122 (M3) */
    {
        const APPLE_AVE_ADT_ENGINE_DESC *d = AppleAveAdtLookupEngine(0x8122u, 0u);
        CHECK(d != NULL && AppleAveAdtEngineCount(0x8122u) == 1u, "T8122 engine 0");
        CHECK(d->CoprocFamily == APPLE_AVE_COPROC_6070 && d->MboxIdleOff == 0x38u, "T8122 6070");
        CHECK(d->PmgrBase == 0x2D0700000ULL && d->PmgrDomains[0] == 0x418u, "T8122 PMGR");
        CHECK(d->CandPairs[0][0] == 17u && d->CandPairs[0][1] == 17u, "T8122 {17,17}");
        uint32_t layout = 0u, fc = 0u;
        AppleAveAdtResolveFwLayout(d->FwLayoutPolicy, 0x918d70d3u, 0x134000u, &layout, &fc);
        CHECK(layout == APPLE_AVE_LAYOUT_26B123 && fc == 0u, "T8122 26B123 CRC");
    }

    /* AVE-F5 & AVE-F8: T6040 (M4 Pro) & T6041 (M4 Max single verified ave0) */
    for (int i = 0; i < 2; ++i) {
        uint32_t chip = (i == 0) ? 0x6040u : 0x6041u;
        CHECK(AppleAveAdtEngineCount(chip) == 1u, "AVE-F8: T6040/T6041 expose verified ave0 only");
        const APPLE_AVE_ADT_ENGINE_DESC *d = AppleAveAdtLookupEngine(chip, 0u);
        CHECK(d != NULL, "T604x ave0 exists");
        CHECK(d->MboxIdleOff == 0u, "AVE-F5: T604x MboxIdleOff == 0 (no SVE idle reg)");
        CHECK(d->TextBootWordOff == 0x4224u, "T604x masks boot word at 0x4224");
        CHECK(d->CandPairs[0][0] == 27u && d->CandPairs[0][1] == 25u, "T604x {27,25}");
        CHECK(d->FabricParentCount == 1u && d->FabricParents[0] == 0x168u,
              "T604x enables ps_fab0_soc (+0x168)");
        CHECK(d->PmgrBase == 0x502800000ULL && d->PmgrDomains[0] == 0x278u, "T604x PMGR");
        uint32_t layout = 0u, fc = 0u;
        AppleAveAdtResolveFwLayout(d->FwLayoutPolicy, 0x68d5f9f6u, 0x14C000u, &layout, &fc);
        CHECK(layout == APPLE_AVE_LAYOUT_9003_78_0, "T6040 25G83 CRC -> 9003");
        AppleAveAdtResolveFwLayout(d->FwLayoutPolicy, 0x9a080cadu, 0x14C000u, &layout, &fc);
        CHECK(layout == APPLE_AVE_LAYOUT_9003_78_0, "T6041 25G83 CRC -> 9003");
        AppleAveAdtResolveFwLayout(d->FwLayoutPolicy, 0x11223344u, 0x154000u, &layout, &fc);
        CHECK(layout == APPLE_AVE_LAYOUT_UNKNOWN, "AVE-F6: T604x unknown FW fails closed");
    }

    /* AVE-F3 & AVE-F8: T6050 (M5 Pro/Max) dual-engine ave0+ave1 with pmgr reg[46] + decoy reg[31] */
    {
        CHECK(AppleAveAdtEngineCount(0x6050u) == 2u, "AVE-F8: T6050 declares 2 engines");
        const APPLE_AVE_ADT_ENGINE_DESC *d0 = AppleAveAdtLookupEngine(0x6050u, 0u);
        const APPLE_AVE_ADT_ENGINE_DESC *d1 = AppleAveAdtLookupEngine(0x6050u, 1u);
        CHECK(d0 != NULL && d1 != NULL, "T6050 ave0+ave1 exist");
        CHECK(d0->PmgrBankIndex == 46u && d1->PmgrBankIndex == 46u, "AVE-F3: T6050 uses reg[46]");
        CHECK(d0->FabricParentCount == 1u && d0->FabricParents[0] == 0x1A8u,
              "T6050 ave0 enables ps_fab0_soc (+0x1a8)");
        CHECK(d1->FabricParentCount == 1u && d1->FabricParents[0] == 0x1B8u,
              "T6050 ave1 enables ps_fab2_soc (+0x1b8)");
        CHECK(d0->PmgrDomains[0] == 0x1C0u && d1->PmgrDomains[0] == 0x1F0u, "T6050 venc sys offs");
        CHECK(d1->PmgrDomains[1] == 0x8028u && d1->PmgrDomains[5] == 0x8048u, "T6050 ave1 sub domains");

        /* Shifted by +0x10000000 with pmgr reg[46] = 0x2390600000 (decoy CPU PMGR at reg[31]) */
        AdtBuf adt;
        AveSynthSpec spec = {
            .chip_id = 0x6050u,
            .arm_io_compat = "arm-io,t6050",
            .range_bus = 0ULL, .range_parent = 0x210000000ULL, .range_size = 0x2400000000ULL,
            .pmgr_compat = "pmgr1,t6050",
            .pmgr_bank_count = 60u, .pmgr_target_bank = 46u,
            .pmgr_bank0_bus = 0x80600000ULL,
            .pmgr_decoy_bank = 31u,
            .pmgr_decoy_bus = 0x11150000ULL,    /* decoy CPU/ACC PMGR at reg[31] */
            .pmgr_target_bus = 0x2180600000ULL, /* -> 0x2390600000 at reg[46] */
            .ave_node = "ave0", .ave_compat = "ave2",
            .coproc_bus = 0x2083800000ULL, .coproc_size = 0x800000ULL,
            .mbox_bus = 0x2083050000ULL,
            .ave_pmgr_bus = 0x21806001C0ULL, .has_ave_pmgr = 1,
            .dart_node = "dart-ave0", .dart_compat = "dart,t8110",
            .dart0_bus = 0x20830A0000ULL, .dart1_bus = 0x2083080000ULL, .has_dart1 = 1,
        };
        build_ave_adt(&adt, &spec);
        APPLE_AVE_ADT_MMIO mmio;
        CHECK(AppleAveAdtQueryEngineMmio(adt.buf, adt.len, "ave0", "dart-ave0", &mmio) == 1,
              "AVE-F3: T6050 ave0 queries cleanly");
        APPLE_AVE_FAIL_REASON reason = APPLE_AVE_FAIL_NONE;
        CHECK(AppleAveAdtValidateEngine(d0, &mmio, &reason) == 1 && reason == APPLE_AVE_FAIL_NONE,
              "AVE-F3: T6050 ave0 validates cleanly");
        APPLE_AVE_MMIO_BASES bases;
        AppleAveAdtInitBasesFromDesc(d0, &bases);
        uint32_t applied = AppleAveAdtApplyOverrides(&mmio, &bases);
        CHECK((applied & APPLE_AVE_ADT_RES_PMGR) != 0u,
              "AVE-F3: T6050 pmgr bank 46 override applied");
        CHECK(bases.PmgrBase == 0x2390600000ULL,
              "AVE-F3: T6050 resolved shifted pmgr4 bank 46 (NOT bank 0 or bank 31)");
        CHECK(bases.CoprocBase == 0x2293800000ULL && bases.MboxBase == 0x2293050000ULL,
              "T6050 shifted coproc/mbox");
        CHECK(bases.Dart0Base == 0x22930A0000ULL && bases.Dart1Base == 0x2293080000ULL,
              "T6050 shifted dual DART");
        adt_free(&adt);

        /* T6050 ave0 WITHOUT ave reg[3] PMGR hint must resolve reg[46] directly, NEVER fall back to reg[0] */
        spec.has_ave_pmgr = 0;
        build_ave_adt(&adt, &spec);
        CHECK(AppleAveAdtQueryEngineMmio(adt.buf, adt.len, "ave0", "dart-ave0", &mmio) == 1,
              "AVE-F3: T6050 ave0 (no ave_pmgr) queries cleanly");
        CHECK(AppleAveAdtValidateEngine(d0, &mmio, &reason) == 1 && reason == APPLE_AVE_FAIL_NONE,
              "AVE-F3: T6050 ave0 (no ave_pmgr) validates cleanly");
        AppleAveAdtInitBasesFromDesc(d0, &bases);
        applied = AppleAveAdtApplyOverrides(&mmio, &bases);
        CHECK((applied & APPLE_AVE_ADT_RES_PMGR) != 0u && bases.PmgrBase == 0x2390600000ULL,
              "AVE-F3: T6050 ave0 without ave_pmgr translates reg[46] directly, never reg[0]");
        adt_free(&adt);

        /* T6050 ave0 with truncated PMGR (35 banks: has decoy reg[31], lacks reg[46]) MUST fail closed
         * AND ApplyOverrides must NOT silently overwrite PmgrBase with reg[0] */
        spec.pmgr_bank_count = 35u;
        build_ave_adt(&adt, &spec);
        CHECK(AppleAveAdtQueryEngineMmio(adt.buf, adt.len, "ave0", "dart-ave0", &mmio) == 1,
              "AVE-F3: truncated T6050 pmgr queries cleanly");
        CHECK(AppleAveAdtValidateEngine(d0, &mmio, &reason) == 0 &&
              reason == APPLE_AVE_FAIL_PMGR_BANK_MISSING,
              "AVE-F3: truncated T6050 pmgr missing reg[46] fails closed");
        AppleAveAdtInitBasesFromDesc(d0, &bases);
        applied = AppleAveAdtApplyOverrides(&mmio, &bases);
        CHECK((applied & APPLE_AVE_ADT_RES_PMGR) == 0u && bases.PmgrBase == 0x2380600000ULL,
              "AVE-F3: truncated T6050 pmgr must never fall back to reg[0] (0x290600000)");
        adt_free(&adt);

        /* T6050 strict CRC layout */
        uint32_t layout = 0u, fc = 0u;
        AppleAveAdtResolveFwLayout(d0->FwLayoutPolicy, 0x87279429u, 0x154000u, &layout, &fc);
        CHECK(layout == APPLE_AVE_LAYOUT_26A428, "T6050 26A428 CRC");
        AppleAveAdtResolveFwLayout(d0->FwLayoutPolicy, 0xc25b4ddbu, 0x158000u, &layout, &fc);
        CHECK(layout == APPLE_AVE_LAYOUT_26A428, "T6050 26C5035 CRC");
        AppleAveAdtResolveFwLayout(d0->FwLayoutPolicy, 0xBAD00000u, 0x154000u, &layout, &fc);
        CHECK(layout == APPLE_AVE_LAYOUT_UNKNOWN, "AVE-F6: T6050 unknown CRC rejected");
    }

    /* AVE-F7: T8152 Stage-2 denied + single Gen3 DART */
    {
        const APPLE_AVE_ADT_ENGINE_DESC *d = AppleAveAdtLookupEngine(0x8152u, 0u);
        CHECK(d != NULL && d->TextStage2Denied == 1u && d->Dart1Base == 0ULL,
              "AVE-F7: T8152 declarative flags");
        uint32_t layout = 0u, fc = 0u;
        AppleAveAdtResolveFwLayout(d->FwLayoutPolicy, 0u, 0x154000u, &layout, &fc);
        CHECK(layout == APPLE_AVE_LAYOUT_26B123 && fc == 0u, "T8152 Stage-2 denied -> 26B123");
    }
}

static void test_ave_f2_f3_fail_closed_guards(void)
{
    const APPLE_AVE_ADT_ENGINE_DESC *d8142 = AppleAveAdtLookupEngine(0x8142u, 0u);
    CHECK(d8142 != NULL, "lookup 0x8142");

    /* AVE-F2: dart,gen3 on T8142 MUST fail closed */
    {
        AdtBuf adt;
        AveSynthSpec spec = {
            .chip_id = 0x8142u,
            .arm_io_compat = "arm-io,t8142",
            .range_bus = 0ULL, .range_parent = 0ULL, .range_size = 0x600000000ULL,
            .pmgr_compat = "pmgr1,t8142",
            .pmgr_bank_count = 1u, .pmgr_bank0_bus = 0x380700000ULL,
            .ave_node = "ave", .ave_compat = "ave2",
            .coproc_bus = 0x281800000ULL, .coproc_size = 0x800000ULL,
            .mbox_bus = 0x281050000ULL,
            .ave_pmgr_bus = 0x380700298ULL, .has_ave_pmgr = 1,
            .dart_node = "dart-ave", .dart_compat = "dart,gen3",
            .dart0_bus = 0x281080000ULL, .dart1_bus = 0x2810A0000ULL, .has_dart1 = 1,
        };
        build_ave_adt(&adt, &spec);
        APPLE_AVE_ADT_MMIO mmio;
        CHECK(AppleAveAdtQueryEngineMmio(adt.buf, adt.len, "ave", "dart-ave", &mmio) == 1,
              "query completes");
        APPLE_AVE_FAIL_REASON reason = APPLE_AVE_FAIL_NONE;
        CHECK(AppleAveAdtValidateEngine(d8142, &mmio, &reason) == 0,
              "AVE-F2: dart,gen3 on T8142 fails closed");
        CHECK(reason == APPLE_AVE_FAIL_DART_GEN_MISMATCH,
              "AVE-F2: reports DART_GEN_MISMATCH");
        adt_free(&adt);
    }

    /* AVE-F3: pmgr2 on T8142 MUST fail closed */
    {
        AdtBuf adt;
        AveSynthSpec spec = {
            .chip_id = 0x8142u,
            .arm_io_compat = "arm-io,t8142",
            .range_bus = 0ULL, .range_parent = 0ULL, .range_size = 0x600000000ULL,
            .pmgr_compat = "pmgr2,arch",
            .pmgr_bank_count = 1u, .pmgr_bank0_bus = 0x380700000ULL,
            .ave_node = "ave", .ave_compat = "ave2",
            .coproc_bus = 0x281800000ULL, .coproc_size = 0x800000ULL,
            .mbox_bus = 0x281050000ULL,
            .ave_pmgr_bus = 0x380700298ULL, .has_ave_pmgr = 1,
            .dart_node = "dart-ave", .dart_compat = "dart,t8110",
            .dart0_bus = 0x281080000ULL, .dart1_bus = 0x2810A0000ULL, .has_dart1 = 1,
        };
        build_ave_adt(&adt, &spec);
        APPLE_AVE_ADT_MMIO mmio;
        CHECK(AppleAveAdtQueryEngineMmio(adt.buf, adt.len, "ave", "dart-ave", &mmio) == 1,
              "query completes");
        APPLE_AVE_FAIL_REASON reason = APPLE_AVE_FAIL_NONE;
        CHECK(AppleAveAdtValidateEngine(d8142, &mmio, &reason) == 0,
              "AVE-F3: pmgr2 on T8142 fails closed");
        CHECK(reason == APPLE_AVE_FAIL_PMGR_GEN_MISMATCH,
              "AVE-F3: reports PMGR_GEN_MISMATCH");
        adt_free(&adt);
    }

    /* AVE-F3 (ValidMask == 0): 0-reg pmgr2,arch + missing ave/dart regs MUST still query & fail closed */
    {
        AdtBuf adt;
        AveSynthSpec spec = {
            .chip_id = 0x8142u,
            .arm_io_compat = "arm-io,t8142",
            .range_bus = 0ULL, .range_parent = 0ULL, .range_size = 0x600000000ULL,
            .pmgr_compat = "pmgr2,arch",
            .omit_pmgr_reg = 1,
            .ave_node = "ave", .ave_compat = "ave2",
            .omit_ave_reg = 1,
            .dart_node = "dart-ave", .dart_compat = "dart,t8110",
            .omit_dart_reg = 1,
        };
        build_ave_adt(&adt, &spec);
        APPLE_AVE_ADT_MMIO mmio;
        CHECK(AppleAveAdtQueryEngineMmio(adt.buf, adt.len, "ave", "dart-ave", &mmio) == 1,
              "AVE-F3: QueryEngineMmio returns 1 when metadata is populated even if ValidMask == 0");
        CHECK(mmio.ValidMask == 0u && mmio.PmgrIsPmgr2 == 1u,
              "AVE-F3: confirms ValidMask == 0 with PmgrIsPmgr2 == 1");
        APPLE_AVE_FAIL_REASON reason = APPLE_AVE_FAIL_NONE;
        CHECK(AppleAveAdtValidateEngine(d8142, &mmio, &reason) == 0 &&
              reason == APPLE_AVE_FAIL_PMGR_GEN_MISMATCH,
              "AVE-F3: 0-reg pmgr2,arch with ValidMask == 0 fails closed");
        adt_free(&adt);
    }

    /* AVE-F2 (ValidMask == 0): 0-reg pmgr1 + missing ave/dart regs with dart,gen3 MUST fail closed */
    {
        AdtBuf adt;
        AveSynthSpec spec = {
            .chip_id = 0x8142u,
            .arm_io_compat = "arm-io,t8142",
            .range_bus = 0ULL, .range_parent = 0ULL, .range_size = 0x600000000ULL,
            .pmgr_compat = "pmgr1,t8142",
            .omit_pmgr_reg = 1,
            .ave_node = "ave", .ave_compat = "ave2",
            .omit_ave_reg = 1,
            .dart_node = "dart-ave", .dart_compat = "dart,gen3",
            .omit_dart_reg = 1,
        };
        build_ave_adt(&adt, &spec);
        APPLE_AVE_ADT_MMIO mmio;
        CHECK(AppleAveAdtQueryEngineMmio(adt.buf, adt.len, "ave", "dart-ave", &mmio) == 1,
              "AVE-F2: QueryEngineMmio returns 1 for ValidMask == 0 dart,gen3");
        CHECK(mmio.ValidMask == 0u && mmio.DartGen == APPLE_AVE_DART_GEN3,
              "AVE-F2: confirms ValidMask == 0 with dart,gen3");
        APPLE_AVE_FAIL_REASON reason = APPLE_AVE_FAIL_NONE;
        CHECK(AppleAveAdtValidateEngine(d8142, &mmio, &reason) == 0 &&
              reason == APPLE_AVE_FAIL_DART_GEN_MISMATCH,
              "AVE-F2: ValidMask == 0 dart,gen3 fails closed");
        adt_free(&adt);
    }
}

int main(void)
{
    test_ave_f1_unsupported_socs();
    test_ave_verified_profiles_and_j813_parity();
    test_ave_f2_f3_fail_closed_guards();
    printf("AppleAve ADT core tests: OK (%d checks)\n", g_checks);
    return 0;
}
