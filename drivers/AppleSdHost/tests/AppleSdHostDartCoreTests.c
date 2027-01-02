/* SPDX-License-Identifier: MIT */
#include "../AppleSdHostDartCore.h"
#include "../../../common/adt/AppleAdtCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REG_WORDS (0x1800u / 4u)

struct fixture {
    uint32_t registers[REG_WORDS];
    uint32_t writes;
    uint32_t enable_writes;
    uint32_t disable_writes;
    uint32_t tlb_busy_reads;
    int tlb_command_written;
    int corrupt_tcr_readback;
};

static int failures;

static void check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "AppleSdHostDartCore: FAIL: %s\n", message);
        ++failures;
    }
}

static int read32(void *context, uint32_t offset, uint32_t *value)
{
    struct fixture *fixture = context;

    if (value == NULL || (offset & 3u) != 0u || offset / 4u >= REG_WORDS)
        return -1;
    if (offset == NTASI_SD_DART_TLB_COMMAND && fixture->tlb_command_written &&
        fixture->tlb_busy_reads != 0u) {
        --fixture->tlb_busy_reads;
        *value = NTASI_SD_DART_TLB_BUSY;
        return 0;
    }
    *value = fixture->registers[offset / 4u];
    if (fixture->corrupt_tcr_readback &&
        offset == NTASI_SD_DART_TCR_BASE + 4u &&
        *value == NTASI_SD_DART_TCR_FULL_BYPASS)
        *value = NTASI_SD_DART_TCR_TRANSLATE;
    return 0;
}

static int write32(void *context, uint32_t offset, uint32_t value)
{
    struct fixture *fixture = context;

    if ((offset & 3u) != 0u || offset / 4u >= REG_WORDS)
        return -1;
    ++fixture->writes;
    if (offset == NTASI_SD_DART_ENABLE_STREAMS)
        ++fixture->enable_writes;
    if (offset == NTASI_SD_DART_DISABLE_STREAMS)
        ++fixture->disable_writes;
    if (offset == NTASI_SD_DART_TLB_COMMAND)
        fixture->tlb_command_written = 1;
    fixture->registers[offset / 4u] = value;
    return 0;
}

static int barrier(void *context)
{
    (void)context;
    return 0;
}

static void init_fixture(struct fixture *fixture,
                         struct ntasi_sd_dart_io *io)
{
    memset(fixture, 0, sizeof(*fixture));
    fixture->registers[NTASI_SD_DART_PARAMS0 / 4u] =
        NTASI_SD_DART_PAGE_SHIFT <<
        NTASI_SD_DART_PARAMS0_PAGE_SHIFT_SHIFT;
    fixture->registers[NTASI_SD_DART_PARAMS4 / 4u] =
        NTASI_SD_DART_PARAMS4_FULL_BYPASS;
    fixture->registers[NTASI_SD_DART_PARAMS8 / 4u] =
        42u << NTASI_SD_DART_PARAMS8_PA_WIDTH_SHIFT;
    fixture->registers[NTASI_SD_DART_PARAMSC / 4u] = 256u;
    io->context = fixture;
    io->read32 = read32;
    io->write32 = write32;
    io->barrier = barrier;
}

static void test_read_only_probe(void)
{
    struct fixture fixture;
    struct ntasi_sd_dart_io io;
    struct ntasi_sd_dart_snapshot snapshot;

    init_fixture(&fixture, &io);
    check(ntasi_sd_dart_probe(&snapshot, &io, 1u) == NTASI_SD_DART_OK,
          "valid T8110 probe succeeds");
    check(snapshot.valid && snapshot.sid_count == 256u &&
              snapshot.page_shift == 14u && snapshot.pa_width == 42u,
          "probe decodes the measured geometry");
    check(fixture.writes == 0u, "probe performs no writes");

    fixture.registers[NTASI_SD_DART_PARAMS4 / 4u] = 0u;
    check(ntasi_sd_dart_probe(&snapshot, &io, 1u) ==
              NTASI_SD_DART_ERR_UNSUPPORTED,
          "full bypass support is mandatory");
    check(fixture.writes == 0u, "unsupported probe remains read-only");
}

static void test_probe_rejects_live_or_faulted_state(void)
{
    struct fixture fixture;
    struct ntasi_sd_dart_io io;
    struct ntasi_sd_dart_snapshot snapshot;

    init_fixture(&fixture, &io);
    fixture.registers[(NTASI_SD_DART_TTBR_BASE + 4u) / 4u] =
        NTASI_SD_DART_TTBR_VALID;
    check(ntasi_sd_dart_probe(&snapshot, &io, 1u) ==
              NTASI_SD_DART_ERR_LIVE,
          "valid inherited translation root is rejected");

    init_fixture(&fixture, &io);
    fixture.registers[NTASI_SD_DART_ENABLE_STREAMS / 4u] = 1u << 1;
    fixture.registers[(NTASI_SD_DART_TCR_BASE + 4u) / 4u] =
        NTASI_SD_DART_TCR_TRANSLATE;
    check(ntasi_sd_dart_probe(&snapshot, &io, 1u) ==
              NTASI_SD_DART_ERR_LIVE,
          "enabled translating stream is rejected");

    init_fixture(&fixture, &io);
    fixture.registers[NTASI_SD_DART_ERROR / 4u] =
        NTASI_SD_DART_ERROR_FLAG;
    check(ntasi_sd_dart_probe(&snapshot, &io, 1u) ==
              NTASI_SD_DART_ERR_FAULT,
          "latched DART fault is rejected");
    check(fixture.writes == 0u, "unsafe probes perform no writes");
}

static void test_probe_accepts_existing_full_bypass(void)
{
    struct fixture fixture;
    struct ntasi_sd_dart_io io;
    struct ntasi_sd_dart_snapshot snapshot;

    init_fixture(&fixture, &io);
    fixture.registers[NTASI_SD_DART_ENABLE_STREAMS / 4u] = 1u << 1;
    fixture.registers[(NTASI_SD_DART_TCR_BASE + 4u) / 4u] =
        NTASI_SD_DART_TCR_FULL_BYPASS;
    check(ntasi_sd_dart_probe(&snapshot, &io, 1u) == NTASI_SD_DART_OK &&
              snapshot.preexisting_bypass == 1u &&
              snapshot.stream_enabled == 1u,
          "dedicated stream's existing full-bypass state is adoptable");
}

static void test_enable_and_disable(void)
{
    struct fixture fixture;
    struct ntasi_sd_dart_io io;
    struct ntasi_sd_dart_domain domain;

    init_fixture(&fixture, &io);
    fixture.tlb_busy_reads = 2u;
    check(ntasi_sd_dart_enable_bypass(&domain, &io, 1, 1u, 32u) ==
              NTASI_SD_DART_OK,
          "bypass transition succeeds");
    check(domain.bypass_enabled == 1 && fixture.enable_writes == 1u &&
              fixture.disable_writes == 1u,
          "stream is enabled only after one fail-closed transition");
    check(fixture.registers[(NTASI_SD_DART_TCR_BASE + 4u) / 4u] ==
              NTASI_SD_DART_TCR_FULL_BYPASS &&
              fixture.registers[(NTASI_SD_DART_TTBR_BASE + 4u) / 4u] == 0u,
          "bypass has no translation root");
    check(ntasi_sd_dart_disable(&domain, &io, 1, 1u, 32u) ==
              NTASI_SD_DART_OK,
          "teardown blocks the stream");
    check(domain.bypass_enabled == 0 &&
              fixture.registers[(NTASI_SD_DART_TCR_BASE + 4u) / 4u] == 0u,
          "teardown leaves TCR blocked");
}

static void test_fail_closed_gates(void)
{
    struct fixture fixture;
    struct ntasi_sd_dart_io io;
    struct ntasi_sd_dart_domain domain;

    init_fixture(&fixture, &io);
    check(ntasi_sd_dart_enable_bypass(&domain, &io, 0, 1u, 32u) ==
              NTASI_SD_DART_ERR_BUS_MASTER_ACTIVE,
          "active PCI bus mastering rejects the transition");
    check(fixture.writes == 0u, "bus-master rejection performs no writes");

    fixture.registers[NTASI_SD_DART_PROTECT / 4u] =
        NTASI_SD_DART_PROTECT_TCR_TTBR;
    check(ntasi_sd_dart_enable_bypass(&domain, &io, 1, 1u, 32u) ==
              NTASI_SD_DART_ERR_PROTECTED,
          "protected TCR/TTBR reject the transition");
    check(fixture.writes == 0u, "protected rejection performs no writes");
}

static void test_readback_failure_rolls_back(void)
{
    struct fixture fixture;
    struct ntasi_sd_dart_io io;
    struct ntasi_sd_dart_domain domain;

    init_fixture(&fixture, &io);
    fixture.corrupt_tcr_readback = 1;
    check(ntasi_sd_dart_enable_bypass(&domain, &io, 1, 1u, 32u) ==
              NTASI_SD_DART_ERR_READBACK,
          "bad bypass readback returns the originating error");
    check(domain.rollback_status == NTASI_SD_DART_OK &&
              domain.bypass_enabled == 0,
          "bad readback rolls back successfully");
    check(fixture.registers[(NTASI_SD_DART_TCR_BASE + 4u) / 4u] == 0u &&
              fixture.registers[(NTASI_SD_DART_TTBR_BASE + 4u) / 4u] == 0u &&
              fixture.enable_writes == 0u,
          "rollback proves a blocked, never-enabled stream");
}

/*
 * Multi-gen SDXC DART tests (FM-S1 through FM-S7):
 *  - FM-S1: Live ADT parsing resolves real SID from iommus / mapper reg (not hardcoded 1)
 *  - FM-S2/S3/S4/S5: dart,t6000 full bypass (0x1100), RMW ENABLED_STREAMS (0xfc)
 *           preserving sibling streams, all-4 TTBR check/clear, T8020 TLB flush
 *  - FM-S6: dart,t8110 v2.2/v2.4 bit-15 FLUSH_SID (0x8100|sid) + Gen3 PARAMS3 trap
 *  - FM-S7: dart,gen3 fails closed with ZERO MMIO accesses
 */

struct adt_writer {
    uint8_t *buf;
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

static void adt_emit(struct adt_writer *w, const void *src, size_t n)
{
    check(w->pos + n <= w->cap, "adt buffer capacity");
    memcpy(w->buf + w->pos, src, n);
    w->pos += n;
}

static void adt_node(struct adt_writer *w, uint32_t nprops, uint32_t nchildren)
{
    uint8_t h[8];
    put32(h, nprops);
    put32(h + 4, nchildren);
    adt_emit(w, h, sizeof(h));
}

static void adt_prop(struct adt_writer *w, const char *name, const void *val,
                     uint32_t sz)
{
    uint8_t h[36];
    uint32_t pad = (4u - (sz & 3u)) & 3u;
    static const uint8_t z[4] = {0, 0, 0, 0};

    memset(h, 0, sizeof(h));
    memcpy(h, name, strlen(name));
    put32(h + 32, sz);
    adt_emit(w, h, sizeof(h));
    if (sz != 0u)
        adt_emit(w, val, sz);
    if (pad != 0u)
        adt_emit(w, z, pad);
}

static void adt_str(struct adt_writer *w, const char *name, const char *s)
{
    adt_prop(w, name, s, (uint32_t)(strlen(s) + 1u));
}

static void adt_u32(struct adt_writer *w, const char *name, uint32_t v)
{
    uint8_t raw[4];
    put32(raw, v);
    adt_prop(w, name, raw, sizeof(raw));
}

static uint32_t build_sdxc_adt(uint8_t *buf, size_t cap,
                               const char *armio_name,
                               const char *dart_compat,
                               uint64_t dart_pa, uint64_t dart_size,
                               int use_iommus_prop, uint32_t iommus_sid,
                               int mapper_has_reg, uint32_t mapper_reg_sid,
                               int dart_has_piodma_sid, uint32_t piodma_sid)
{
    struct adt_writer w = {buf, cap, 0u};
    uint8_t ranges[24];
    uint8_t reg[16];
    uint8_t iommus[8];

    put64(ranges + 0, 0u);
    put64(ranges + 8, UINT64_C(0x500000000));
    put64(ranges + 16, UINT64_C(0x100000000));

    put64(reg + 0, dart_pa - UINT64_C(0x500000000));
    put64(reg + 8, dart_size);

    adt_node(&w, 1u, 1u);
    adt_str(&w, "name", "device-tree");

    adt_node(&w, 2u, 2u);
    adt_str(&w, "name", armio_name);
    adt_prop(&w, "ranges", ranges, sizeof(ranges));

    /* apcie -> pci-bridge1 -> pcie-sdreader */
    adt_node(&w, 1u, 1u);
    adt_str(&w, "name", "apcie");
    adt_node(&w, 1u, 1u);
    adt_str(&w, "name", "pci-bridge1");
    adt_node(&w, use_iommus_prop ? 3u : 2u, 0u);
    adt_str(&w, "name", "pcie-sdreader");
    adt_u32(&w, "iommu-parent", 83u);
    if (use_iommus_prop) {
        put32(iommus + 0, 82u);
        put32(iommus + 4, iommus_sid);
        adt_prop(&w, "iommus", iommus, sizeof(iommus));
    }

    /* dart-apcie1 -> mapper-apcie1 */
    adt_node(&w, dart_has_piodma_sid ? 5u : 4u, 1u);
    adt_str(&w, "name", "dart-apcie1");
    adt_str(&w, "compatible", dart_compat);
    adt_prop(&w, "reg", reg, sizeof(reg));
    adt_u32(&w, "AAPL,phandle", 82u);
    if (dart_has_piodma_sid)
        adt_u32(&w, "sid", piodma_sid);

    adt_node(&w, mapper_has_reg ? 4u : 3u, 0u);
    adt_str(&w, "name", "mapper-apcie1");
    adt_str(&w, "compatible", "iommu-mapper");
    adt_u32(&w, "AAPL,phandle", 83u);
    if (mapper_has_reg)
        adt_u32(&w, "reg", mapper_reg_sid);

    return (uint32_t)w.pos;
}

static void test_adt_sid_and_multigen_discovery(void)
{
    uint8_t adt[4096];
    uint32_t len;
    struct ntasi_sd_dart_adt_info info;

    /* FM-S1: Explicit SID in endpoint iommus property takes precedence */
    len = build_sdxc_adt(adt, sizeof(adt), "arm-io", "dart,t8110",
                         UINT64_C(0x595000000), 0x8000u, 1, 5u, 1, 3u, 1, 15u);
    check(ntasi_sd_dart_discover_from_adt(adt, len, &info) == 1 &&
              info.gen == APPLE_DART_GEN_T8110 &&
              info.dart_pa == UINT64_C(0x595000000) &&
              info.dart_size == 0x8000u && info.sid == 5u &&
              info.sid_source == NTASI_SD_DART_SID_SOURCE_IOMMUS,
          "FM-S1: endpoint iommus SID parsed accurately");

    /* FM-S1: Child mapper reg property parsed when iommus is absent */
    len = build_sdxc_adt(adt, sizeof(adt), "arm-io0", "dart,t6000",
                         UINT64_C(0x582008000), 0x4000u, 0, 0u, 1, 4u, 1, 15u);
    check(ntasi_sd_dart_discover_from_adt(adt, len, &info) == 1 &&
              info.gen == APPLE_DART_GEN_T6000 &&
              info.dart_pa == UINT64_C(0x582008000) && info.sid == 4u &&
              info.sid_source == NTASI_SD_DART_SID_SOURCE_MAPPER_REG,
          "FM-S1/S2: dart,t6000 under /arm-io0 resolves mapper reg SID=4");

    /* Real-ADT regression (j516c): parent dart-apcie1 has `sid = 0x0f` (PIODMA)
     * while child mapper-apcie1 has no `reg` -> MUST resolve PCIe default SID 1,
     * NEVER parent PIODMA SID 15! */
    len = build_sdxc_adt(adt, sizeof(adt), "arm-io", "dart,t8110",
                         UINT64_C(0x595000000), 0x4000u, 0, 0u, 0, 0u, 1, 0x0fu);
    check(ntasi_sd_dart_discover_from_adt(adt, len, &info) == 1 &&
              info.gen == APPLE_DART_GEN_T8110 && info.sid == 1u &&
              info.sid_source == NTASI_SD_DART_SID_SOURCE_PCIE_DEFAULT,
          "FM-S1 (j516c regression): ignores parent dart sid=0x0f (PIODMA) and uses PCIe default SID 1");

    /* Standard Apple ADT PCIe mapper (no reg on mapper-apcie1) defaults to PCIe SID 1 */
    len = build_sdxc_adt(adt, sizeof(adt), "arm-io", "dart,t6000",
                         UINT64_C(0x582008000), 0x4000u, 0, 0u, 0, 0u, 0, 0u);
    check(ntasi_sd_dart_discover_from_adt(adt, len, &info) == 1 &&
              info.gen == APPLE_DART_GEN_T6000 && info.sid == 1u &&
              info.sid_source == NTASI_SD_DART_SID_SOURCE_PCIE_DEFAULT,
          "FM-S2: standard dart,t6000 PCIe mapper resolves cleanly");

    /* FM-S7: Gen3 classified as GEN3 (NOT collapsed to T8110) */
    len = build_sdxc_adt(adt, sizeof(adt), "arm-io", "dart,gen3",
                         UINT64_C(0x58a000000), 0x20000u, 0, 0u, 0, 0u, 0, 0u);
    check(ntasi_sd_dart_discover_from_adt(adt, len, &info) == 1 &&
              info.gen == APPLE_DART_GEN_GEN3,
          "FM-S7: dart,gen3 classified distinctly for fail-closed PIO");

    /*
     * Glass#302: Large synthetic T6041 (0x6041) ADT (>= 0x9c4c0 bytes) with
     * dart-apcie1 placed beyond the old 0x98000 map window, plus early-stop on
     * unrelated trailing truncation and fail-closed on target truncation.
     */
    {
        const uint32_t chip_map = AppleAdtMapBytesForChip(0x6041u);
        uint8_t *big = (uint8_t *)calloc(1u, APPLE_ADT_MAP_BYTES_EL2_MAX);
        struct adt_writer w;
        uint8_t ranges[24];
        uint8_t reg[16];
        uint32_t dart_off, mapper_off;

        check(big != NULL && chip_map >= 0xA0000u &&
                  chip_map <= APPLE_ADT_MAP_BYTES_EL2_MAX,
              "Glass#302: T6041 map window covers 0xA0000 within EL2 max");
        memset(&w, 0, sizeof(w));
        w.buf = big;
        w.cap = APPLE_ADT_MAP_BYTES_EL2_MAX;

        put64(ranges + 0, 0x0ULL);
        put64(ranges + 8, UINT64_C(0x400000000));
        put64(ranges + 16, UINT64_C(0x200000000));
        put64(reg + 0, UINT64_C(0x11000000));
        put64(reg + 8, UINT64_C(0x4000));

        adt_node(&w, 1u, 3u);
        adt_str(&w, "name", "device-tree");
        adt_node(&w, 2u, 0u);
        adt_str(&w, "name", "chosen");
        adt_u32(&w, "chip-id", 0x6041u);

        adt_node(&w, 2u, 4u);
        adt_str(&w, "name", "arm-io");
        adt_prop(&w, "ranges", ranges, sizeof(ranges));

        /* Push apcie0 + dart-apcie1 past 0x98000. */
        adt_node(&w, 2u, 0u);
        adt_str(&w, "name", "pad-before-sdxc");
        {
            uint32_t pad_sz = 0x98400u;
            uint8_t *zeros = (uint8_t *)calloc(1u, pad_sz);
            check(zeros != NULL, "Glass#302: alloc pad");
            adt_prop(&w, "blob", zeros, pad_sz);
            free(zeros);
        }

        adt_node(&w, 1u, 1u);
        adt_str(&w, "name", "apcie0");
        adt_node(&w, 1u, 1u);
        adt_str(&w, "name", "pci-bridge1");
        adt_node(&w, 2u, 0u);
        adt_str(&w, "name", "pcie-sdreader");
        adt_u32(&w, "iommu-parent", 0x99u);

        dart_off = (uint32_t)w.pos;
        adt_node(&w, 4u, 1u);
        adt_str(&w, "name", "dart-apcie1");
        adt_str(&w, "compatible", "dart,t8110");
        adt_prop(&w, "reg", reg, sizeof(reg));
        adt_u32(&w, "AAPL,phandle", 0x98u);
        mapper_off = (uint32_t)w.pos;
        adt_node(&w, 3u, 0u);
        adt_str(&w, "name", "mapper-apcie1");
        adt_str(&w, "compatible", "iommu-mapper");
        adt_u32(&w, "AAPL,phandle", 0x99u);

        adt_node(&w, 1u, 0u);
        adt_str(&w, "name", "usb-drd0");

        adt_node(&w, 2u, 0u);
        adt_str(&w, "name", "product");
        {
            uint32_t tail_sz = 0x4200u;
            uint8_t *zeros = (uint8_t *)calloc(1u, tail_sz);
            check(zeros != NULL, "Glass#302: alloc tail");
            adt_prop(&w, "blob", zeros, tail_sz);
            free(zeros);
        }

        check(dart_off > 0x98000u && w.pos >= 0x9c4c0u && w.pos <= chip_map,
              "Glass#302: synthetic T6041 ADT exceeds 0x9c4c0 and fits chip_map");
        check(ntasi_sd_dart_discover_from_adt(big, chip_map, &info) == 1 &&
                  info.found == 1u && info.gen == APPLE_DART_GEN_T8110 &&
                  info.dart_pa == UINT64_C(0x411000000) &&
                  info.dart_size == 0x4000u && info.sid == 1u,
              "Glass#302: ntasi_sd_dart_discover_from_adt finds T6041 dart-apcie1 past 0x98000");

        /* Truncation inside dart-apcie1 / mapper-apcie1 must fail closed. */
        check(ntasi_sd_dart_discover_from_adt(big, dart_off + 16u, &info) == 0 &&
                  info.found == 0u,
              "Glass#302: truncation inside dart-apcie1 fails closed");
        check(ntasi_sd_dart_discover_from_adt(big, mapper_off + 16u, &info) == 0 &&
                  info.found == 0u,
              "Glass#302: truncation inside mapper-apcie1 fails closed");

        /* Truncation inside unrelated trailing /product still succeeds via early-stop. */
        {
            uint32_t trunc_len = (uint32_t)(w.pos - 0x2000u);
            uint8_t *trunc = (uint8_t *)malloc(trunc_len);
            check(trunc != NULL, "Glass#302: alloc truncated copy");
            memcpy(trunc, big, trunc_len);
            check(ntasi_sd_dart_discover_from_adt(trunc, trunc_len, &info) == 1 &&
                      info.found == 1u && info.dart_pa == UINT64_C(0x411000000),
                  "Glass#302: unrelated trailing truncation still resolves dart-apcie1");
            free(trunc);
        }

        free(big);
    }
}

static void test_t6000_bypass_and_sibling_preservation(void)
{
    struct fixture fixture;
    struct ntasi_sd_dart_io io;
    struct ntasi_sd_dart_snapshot snap;
    struct ntasi_sd_dart_domain domain;
    const uint32_t sid = 4u;

    memset(&fixture, 0, sizeof(fixture));
    fixture.registers[APPLE_DART_REG_PARAMS1 / 4u] = 14u << 24;
    fixture.registers[APPLE_DART_REG_PARAMS2 / 4u] =
        APPLE_DART_PARAMS2_BYPASS_SUPPORT;
    /* Sibling stream SID 0 is already enabled and MUST NOT be disturbed! */
    fixture.registers[APPLE_DART_T8020_REG_ENABLED_STREAMS / 4u] = (1u << 0);
    io.context = &fixture;
    io.read32 = read32;
    io.write32 = write32;
    io.barrier = barrier;

    check(ntasi_sd_dart_probe_gen(&snap, &io, APPLE_DART_GEN_T6000, 0x4000u,
                                  sid) == NTASI_SD_DART_OK &&
              snap.valid && snap.sid == sid &&
              snap.gen == (uint8_t)APPLE_DART_GEN_T6000,
          "FM-S2: dart,t6000 probe succeeds for non-1 SID");

    /* Live inherited TTBR[2] (not just TTBR[0]) MUST be rejected! */
    fixture.registers[(APPLE_DART_T8020_REG_TTBR_BASE + 16u * sid + 8u) / 4u] =
        APPLE_DART_T8020_TTBR_VALID;
    check(ntasi_sd_dart_probe_gen(&snap, &io, APPLE_DART_GEN_T6000, 0x4000u,
                                  sid) == NTASI_SD_DART_ERR_LIVE,
          "FM-S4: dart,t6000 rejects live inherited TTBR[2]");
    fixture.registers[(APPLE_DART_T8020_REG_TTBR_BASE + 16u * sid + 8u) / 4u] = 0u;

    /* Enable full bypass on SID 4 */
    check(ntasi_sd_dart_enable_bypass_gen(&domain, &io, APPLE_DART_GEN_T6000,
                                          0x4000u, 1, sid, 32u) ==
              NTASI_SD_DART_OK &&
              domain.bypass_enabled == 1,
          "FM-S2: dart,t6000 bypass transition succeeds");
    check(fixture.registers[(APPLE_DART_T8020_REG_TCR_BASE + 4u * sid) / 4u] ==
              APPLE_DART_T8020_TCR_FULL_BYPASS,
          "FM-S2: dart,t6000 programs T8020 full-bypass TCR (0x1100)");
    check(fixture.registers[APPLE_DART_T8020_REG_ENABLED_STREAMS / 4u] ==
              ((1u << 0) | (1u << sid)),
          "FM-S3: dart,t6000 RMW enable preserves sibling SID 0");
    check(fixture.registers[APPLE_DART_T8020_REG_STREAM_SELECT / 4u] ==
              (1u << sid) &&
              fixture.registers[APPLE_DART_T8020_REG_STREAM_COMMAND / 4u] ==
                  APPLE_DART_T8020_CMD_INVALIDATE,
          "FM-S2: dart,t6000 flushes via 0x34/0x20");

    /* Disable SID 4 preserves sibling SID 0 */
    check(ntasi_sd_dart_disable_gen(&domain, &io, APPLE_DART_GEN_T6000,
                                    0x4000u, 1, sid, 32u) == NTASI_SD_DART_OK &&
              domain.bypass_enabled == 0 &&
              fixture.registers[(APPLE_DART_T8020_REG_TCR_BASE + 4u * sid) / 4u] == 0u &&
              fixture.registers[APPLE_DART_T8020_REG_ENABLED_STREAMS / 4u] ==
                  (1u << 0),
          "FM-S3: dart,t6000 disable clears SID 4 and preserves sibling SID 0");
}

static void test_t8110_v2_and_gen3_fail_closed(void)
{
    struct fixture fixture;
    struct ntasi_sd_dart_io io;
    struct ntasi_sd_dart_snapshot snap;
    struct ntasi_sd_dart_domain domain;

    /* FM-S6: T8110 v2.4 uses bit-15 flush (0x8100 | sid) */
    init_fixture(&fixture, &io);
    fixture.registers[NTASI_SD_DART_PARAMS8 / 4u] =
        (42u << 24) | (42u << 16) | 0x0204u;
    check(ntasi_sd_dart_enable_bypass_gen(&domain, &io, APPLE_DART_GEN_T8110,
                                          0x4000u, 1, 2u, 32u) ==
              NTASI_SD_DART_OK &&
              fixture.registers[NTASI_SD_DART_TLB_COMMAND / 4u] == 0x8102u,
          "FM-S6: T8110 v2.4 bypass flushes with bit-15 (0x8102)");

    /* FM-S6: T8110 probe rejects PARAMS3 version >= 0x0300 (Gen3) */
    init_fixture(&fixture, &io);
    fixture.registers[NTASI_SD_DART_PARAMS8 / 4u] =
        (42u << 24) | (42u << 16) | 0x0300u;
    check(ntasi_sd_dart_probe_gen(&snap, &io, APPLE_DART_GEN_T8110, 0x4000u,
                                  1u) == NTASI_SD_DART_ERR_PARAMS,
          "FM-S6: T8110 probe rejects Gen3 version 0x0300");

    /* FM-S7: Gen3 fails closed with ZERO MMIO writes/reads */
    init_fixture(&fixture, &io);
    check(ntasi_sd_dart_probe_gen(&snap, &io, APPLE_DART_GEN_GEN3, 0x20000u,
                                  1u) == NTASI_SD_DART_ERR_UNSUPPORTED &&
              fixture.writes == 0u,
          "FM-S7: Gen3 probe fails closed cleanly without touching v2 regs");
    check(ntasi_sd_dart_enable_bypass_gen(&domain, &io, APPLE_DART_GEN_GEN3,
                                          0x20000u, 1, 1u, 32u) ==
              NTASI_SD_DART_ERR_UNSUPPORTED &&
              fixture.writes == 0u,
          "FM-S7: Gen3 enable bypass fails closed with zero writes");
}

int main(void)
{
    test_read_only_probe();
    test_probe_rejects_live_or_faulted_state();
    test_probe_accepts_existing_full_bypass();
    test_enable_and_disable();
    test_fail_closed_gates();
    test_readback_failure_rolls_back();
    test_adt_sid_and_multigen_discovery();
    test_t6000_bypass_and_sibling_preservation();
    test_t8110_v2_and_gen3_fail_closed();
    if (failures != 0)
        return 1;
    puts("AppleSdHostDartCore: PASS");
    return 0;
}
