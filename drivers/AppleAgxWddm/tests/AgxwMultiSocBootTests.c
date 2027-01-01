/* SPDX-License-Identifier: MIT */
/*
 * Multi-SoC GPU boot, live-ADT OPP/PMGR, and fuse/revision gating E2E host tests
 * covering T8103, T8112, T6000, T6020, T6030, T6031, T6034, T8122, T8132 (8c & 10c),
 * T6040, and T6041.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_agx3_boot.h"
#include "agxw_agx3_params.h"
#include "agxw_g14_v27_2_abi.h"
#include "agxw_g14_v27_2_boot.h"
#include "agxw_g15_boot.h"
#include "agxw_g16x_boot.h"
#include "agxw_profile.h"
#include "../../../common/adt/AppleAdtCore.h"

static void fail_check(const char *msg, int line)
{
    fprintf(stderr, "FAIL (%s:%d): %s\n", __FILE__, line, msg);
    exit(1);
}

#define CHECK(cond)                      \
    do                                   \
    {                                    \
        if (!(cond))                     \
            fail_check(#cond, __LINE__); \
    } while (0)

static uint32_t rd32_le(const uint8_t *buf, size_t off)
{
    return (uint32_t)buf[off] | ((uint32_t)buf[off + 1u] << 8) |
           ((uint32_t)buf[off + 2u] << 16) | ((uint32_t)buf[off + 3u] << 24);
}

static uint64_t rd64_le(const uint8_t *buf, size_t off)
{
    return (uint64_t)rd32_le(buf, off) | ((uint64_t)rd32_le(buf, off + 4u) << 32);
}

static void wr32_le(uint8_t *buf, size_t off, uint32_t v)
{
    buf[off] = (uint8_t)v;
    buf[off + 1u] = (uint8_t)(v >> 8);
    buf[off + 2u] = (uint8_t)(v >> 16);
    buf[off + 3u] = (uint8_t)(v >> 24);
}

static void wr64_le(uint8_t *buf, size_t off, uint64_t v)
{
    wr32_le(buf, off, (uint32_t)v);
    wr32_le(buf, off + 4u, (uint32_t)(v >> 32));
}

/* ============================================================================
 * 1. Synthetic Apple ADT binary builder for AppleAdtQueryGpuOpps() E2E tests
 * ============================================================================ */

struct adt_builder {
    uint8_t *buf;
    uint32_t cap;
    uint32_t pos;
};

static void adt_put_u32(struct adt_builder *a, uint32_t v)
{
    CHECK(a->pos + 4u <= a->cap);
    wr32_le(a->buf, a->pos, v);
    a->pos += 4u;
}

static void adt_put_prop(struct adt_builder *a, const char *name, const void *val, uint32_t sz)
{
    uint32_t aligned = (sz + 3u) & ~3u;
    size_t nlen = strlen(name);
    CHECK(nlen < 32u && a->pos + 36u + aligned <= a->cap);
    memset(a->buf + a->pos, 0, 32u);
    memcpy(a->buf + a->pos, name, nlen);
    a->pos += 32u;
    adt_put_u32(a, sz);
    if (sz > 0u)
        memcpy(a->buf + a->pos, val, sz);
    if (aligned > sz)
        memset(a->buf + a->pos + sz, 0, aligned - sz);
    a->pos += aligned;
}

static void adt_put_prop_str(struct adt_builder *a, const char *name, const char *s)
{
    adt_put_prop(a, name, s, (uint32_t)strlen(s) + 1u);
}

static void adt_put_prop_u32(struct adt_builder *a, const char *name, uint32_t v)
{
    uint8_t b[4];
    wr32_le(b, 0u, v);
    adt_put_prop(a, name, b, 4u);
}

static void test_adt_gpu_opp_parser(void)
{
    uint8_t *buf = (uint8_t *)calloc(1u, 32768u);
    CHECK(buf != NULL);

    /* Case A: T8112-style /arm-io/sgx perf-states + perf-states-sram + PMGR PS chain. */
    {
        struct adt_builder a = {buf, 32768u, 0u};
        uint32_t ranges[6] = {0u, 0u, 0x00000000u, 0x00000002u, 0x00000000u, 0x00000001u};
        uint8_t pmgr_reg[16];
        uint8_t pmgr_ps_regs[12];
        uint8_t pmgr_devs[96];
        uint8_t pstates[9 * 8];
        uint8_t sram[9 * 8];
        uint32_t gates[2] = {357u, 358u};
        static const uint32_t freqs[9] = {
            0u, 444000000u, 612000000u, 808000000u, 968000000u,
            1110000000u, 1236000000u, 1338000000u, 1398000000u
        };
        static const uint32_t mvs[9] = {
            400u, 600u, 635u, 675u, 725u, 780u, 845u, 910u, 955u
        };
        static const uint32_t smvs[9] = {
            780u, 780u, 780u, 780u, 780u, 780u, 845u, 910u, 955u
        };
        APPLE_ADT_GPU_OPPS out;

        memset(pmgr_reg, 0, sizeof(pmgr_reg));
        wr64_le(pmgr_reg, 0u, UINT64_C(0x3b700000));
        wr64_le(pmgr_reg, 8u, UINT64_C(0x1000));

        memset(pmgr_ps_regs, 0, sizeof(pmgr_ps_regs));
        wr32_le(pmgr_ps_regs, 0u, 0u);
        wr32_le(pmgr_ps_regs, 4u, 0u);
        wr32_le(pmgr_ps_regs, 8u, 0x1000u);

        memset(pmgr_devs, 0, sizeof(pmgr_devs));
        /* dev 0: id2=357 (ps_pmp), parent=0, addrOff=0x82 (0x82*8=0x410), psreg=0 */
        pmgr_devs[0 + 10] = 0x82u;
        pmgr_devs[0 + 11] = 0u;
        pmgr_devs[0 + 26] = (uint8_t)(357u & 0xffu);
        pmgr_devs[0 + 27] = (uint8_t)(357u >> 8);
        /* dev 1: id2=358 (ps_gfx), parent=357, addrOff=0x86 (0x86*8=0x430), psreg=0 */
        pmgr_devs[48 + 4] = (uint8_t)(357u & 0xffu);
        pmgr_devs[48 + 5] = (uint8_t)(357u >> 8);
        pmgr_devs[48 + 10] = 0x86u;
        pmgr_devs[48 + 11] = 0u;
        pmgr_devs[48 + 26] = (uint8_t)(358u & 0xffu);
        pmgr_devs[48 + 27] = (uint8_t)(358u >> 8);

        for (uint32_t i = 0u; i < 9u; i++) {
            wr32_le(pstates, (size_t)i * 8u, freqs[i]);
            wr32_le(pstates, (size_t)i * 8u + 4u, mvs[i]);
            wr32_le(sram, (size_t)i * 8u, freqs[i]);
            wr32_le(sram, (size_t)i * 8u + 4u, smvs[i]);
        }

        /* Root: 1 prop, 1 child ("arm-io") */
        adt_put_u32(&a, 1u);
        adt_put_u32(&a, 1u);
        adt_put_prop_str(&a, "name", "device-tree");

        /* /arm-io: 2 props, 2 children ("pmgr", "sgx") */
        adt_put_u32(&a, 2u);
        adt_put_u32(&a, 2u);
        adt_put_prop_str(&a, "name", "arm-io");
        adt_put_prop(&a, "ranges", ranges, sizeof(ranges));

        /* /arm-io/pmgr */
        adt_put_u32(&a, 4u);
        adt_put_u32(&a, 0u);
        adt_put_prop_str(&a, "name", "pmgr");
        adt_put_prop(&a, "reg", pmgr_reg, sizeof(pmgr_reg));
        adt_put_prop(&a, "ps-regs", pmgr_ps_regs, sizeof(pmgr_ps_regs));
        adt_put_prop(&a, "devices", pmgr_devs, sizeof(pmgr_devs));

        /* /arm-io/sgx */
        adt_put_u32(&a, 8u);
        adt_put_u32(&a, 0u);
        adt_put_prop_str(&a, "name", "sgx");
        adt_put_prop_u32(&a, "perf-state-count", 9u);
        adt_put_prop_u32(&a, "gpu-num-perf-states", 8u);
        adt_put_prop_u32(&a, "perf-state-table-count", 1u);
        adt_put_prop(&a, "perf-states", pstates, sizeof(pstates));
        adt_put_prop(&a, "perf-states-sram", sram, sizeof(sram));
        adt_put_prop_u32(&a, "gpu-perf-base-pstate", 1u);
        adt_put_prop(&a, "power-gates", gates, sizeof(gates));

        CHECK(AppleAdtQueryGpuOpps(buf, a.pos, &out) == 1);
        CHECK(out.Valid == 1u && out.Count == 9u && out.TableCount == 1u);
        CHECK(out.HasSramTable == 1u && out.BasePstate == 1u);
        CHECK(out.FreqMhz[1] == 444u && out.FreqMhz[8] == 1398u);
        CHECK(out.CoreMv[0][8] == 955u && out.SramMv[0][1] == 780u && out.SramMv[0][8] == 955u);
        CHECK(out.PmgrPsCount == 2u);
        CHECK(out.PmgrPsPas[0] == UINT64_C(0x23b700410));
        CHECK(out.PmgrPsPas[1] == UINT64_C(0x23b700430));
    }

    /* Case B: T6020/T6022 G14X 2-table OPP + real 7-state {24 MHz XO idle, 444..1236 MHz}
     * CS/AFR aux perf-states (both single-die and dual-die T6022 with distinct die-1 state-0 mV). */
    {
        struct adt_builder a = {buf, 32768u, 0u};
        uint8_t pstates[2 * 7 * 8];
        uint8_t cs_aux[16 + 7 * 16 + 8];
        uint8_t afr_aux_2die[16 + 2 * 7 * 16 + 8];
        static const uint32_t freqs[7] = {
            0u, 444000000u, 612000000u, 808000000u, 1000000000u, 1200000000u, 1398000000u
        };
        static const uint32_t cs_freqs[7] = {
            24000000u, 444000000u, 612000000u, 808000000u, 968000000u, 1110000000u, 1236000000u
        };
        static const uint32_t afr_freqs[7] = {
            24000000u, 400000000u, 560000000u, 720000000u, 880000000u, 1040000000u, 1200000000u
        };
        APPLE_ADT_GPU_OPPS out;

        for (uint32_t t = 0u; t < 2u; t++) {
            for (uint32_t i = 0u; i < 7u; i++) {
                size_t off = ((size_t)t * 7u + i) * 8u;
                wr32_le(pstates, off, freqs[i]);
                wr32_le(pstates, off + 4u, i == 0u ? 400u : (610u + i * 50u + t * 10u));
            }
        }
        /* Single-die 7-state CS with 24 MHz XO idle state 0 @ 668 mV */
        wr64_le(cs_aux, 0u, 1u);
        wr64_le(cs_aux, 8u, 7u);
        for (uint32_t i = 0u; i < 7u; i++) {
            size_t off = 16u + (size_t)i * 16u;
            wr64_le(cs_aux, off, i == 0u ? 668000ULL : (uint64_t)(600u + i * 40u) * 1000ULL);
            wr64_le(cs_aux, off + 8u, (uint64_t)cs_freqs[i]);
        }
        wr64_le(cs_aux, 16u + 7u * 16u, 812000ULL);

        /* Dual-die (T6022) 7-state AFR with 24 MHz XO idle state 0: die0=668 mV, die1=684 mV */
        wr64_le(afr_aux_2die, 0u, 2u);
        wr64_le(afr_aux_2die, 8u, 7u);
        for (uint32_t i = 0u; i < 7u; i++) {
            size_t off0 = 16u + (size_t)i * 16u;
            size_t off1 = 16u + (7u + (size_t)i) * 16u;
            wr64_le(afr_aux_2die, off0, i == 0u ? 668000ULL : (uint64_t)(605u + i * 40u) * 1000ULL);
            wr64_le(afr_aux_2die, off0 + 8u, (uint64_t)afr_freqs[i]);
            wr64_le(afr_aux_2die, off1, i == 0u ? 684000ULL : (uint64_t)(620u + i * 40u) * 1000ULL);
            wr64_le(afr_aux_2die, off1 + 8u, (uint64_t)afr_freqs[i]);
        }
        wr64_le(afr_aux_2die, 16u + 2u * 7u * 16u, 812000ULL);

        adt_put_u32(&a, 1u);
        adt_put_u32(&a, 1u);
        adt_put_prop_str(&a, "name", "device-tree");
        adt_put_u32(&a, 1u);
        adt_put_u32(&a, 1u);
        adt_put_prop_str(&a, "name", "arm-io");
        adt_put_u32(&a, 7u);
        adt_put_u32(&a, 0u);
        adt_put_prop_str(&a, "name", "sgx");
        adt_put_prop_u32(&a, "perf-state-count", 7u);
        adt_put_prop_u32(&a, "perf-state-table-count", 2u);
        adt_put_prop(&a, "perf-states", pstates, sizeof(pstates));
        adt_put_prop(&a, "cs-perf-states", cs_aux, sizeof(cs_aux));
        adt_put_prop(&a, "afr-perf-states", afr_aux_2die, sizeof(afr_aux_2die));
        adt_put_prop_u32(&a, "gpu-pwr-sample-period-aic-clks", 200000u);

        CHECK(AppleAdtQueryGpuOpps(buf, a.pos, &out) == 1);
        CHECK(out.Count == 7u && out.TableCount == 2u && out.PowerSampleAicClks == 200000u);
        CHECK(out.CoreMv[0][6] == 910u && out.CoreMv[1][6] == 920u);
        CHECK(out.Cs.Valid == 1u && out.Cs.Count == 7u && out.Cs.SramFloorMv == 812u);
        CHECK(out.Cs.FreqMhz[0] == 24u && out.Cs.VoltMv[0][0] == 668u && out.Cs.FreqMhz[6] == 1236u);
        CHECK(out.Afr.Valid == 1u && out.Afr.Count == 7u && out.Afr.Dies == 2u);
        CHECK(out.Afr.FreqMhz[0] == 24u && out.Afr.VoltMv[0][0] == 668u &&
              out.Afr.VoltMv[1][0] == 684u && out.Afr.VoltMv[1][6] == 860u &&
              out.Afr.FreqMhz[6] == 1200u);
    }

    /* Case C: PMGR voltage-states9 fallback when /arm-io/sgx perf-states is zeroed. */
    {
        struct adt_builder a = {buf, 32768u, 0u};
        uint8_t zero_ps[7 * 8];
        uint8_t volt9[6 * 8];
        APPLE_ADT_GPU_OPPS out;
        memset(zero_ps, 0, sizeof(zero_ps));
        for (uint32_t i = 0u; i < 6u; i++) {
            wr32_le(volt9, (size_t)i * 8u, (396u + i * 180u) * 1000000u);
            wr32_le(volt9, (size_t)i * 8u + 4u, 600u + i * 60u);
        }
        adt_put_u32(&a, 1u);
        adt_put_u32(&a, 1u);
        adt_put_prop_str(&a, "name", "device-tree");
        adt_put_u32(&a, 1u);
        adt_put_u32(&a, 2u);
        adt_put_prop_str(&a, "name", "arm-io");
        adt_put_u32(&a, 2u);
        adt_put_u32(&a, 0u);
        adt_put_prop_str(&a, "name", "pmgr");
        adt_put_prop(&a, "voltage-states9", volt9, sizeof(volt9));
        adt_put_u32(&a, 2u);
        adt_put_u32(&a, 0u);
        adt_put_prop_str(&a, "name", "sgx");
        adt_put_prop(&a, "perf-states", zero_ps, sizeof(zero_ps));

        CHECK(AppleAdtQueryGpuOpps(buf, a.pos, &out) == 1);
        CHECK(out.Count == 7u && out.FreqMhz[0] == 0u && out.FreqMhz[1] == 396u &&
              out.FreqMhz[6] == 1296u);
    }

    /* Case D: Negative test — mismatched perf-state-count vs gpu-num-perf-states rejected. */
    {
        struct adt_builder a = {buf, 32768u, 0u};
        uint8_t pstates[7 * 8];
        APPLE_ADT_GPU_OPPS out;
        for (uint32_t i = 0u; i < 7u; i++) {
            wr32_le(pstates, (size_t)i * 8u, i == 0u ? 0u : (300u + i * 150u) * 1000000u);
            wr32_le(pstates, (size_t)i * 8u + 4u, 600u + i * 40u);
        }
        adt_put_u32(&a, 1u);
        adt_put_u32(&a, 1u);
        adt_put_prop_str(&a, "name", "device-tree");
        adt_put_u32(&a, 1u);
        adt_put_u32(&a, 1u);
        adt_put_prop_str(&a, "name", "arm-io");
        adt_put_u32(&a, 4u);
        adt_put_u32(&a, 0u);
        adt_put_prop_str(&a, "name", "sgx");
        adt_put_prop_u32(&a, "perf-state-count", 7u);
        adt_put_prop_u32(&a, "gpu-num-perf-states", 8u); /* mismatch: 7 != 8+1 */
        adt_put_prop(&a, "perf-states", pstates, sizeof(pstates));

        CHECK(AppleAdtQueryGpuOpps(buf, a.pos, &out) == 0);
        CHECK(out.Valid == 0u);
    }

    /* Case E: Real T6020-shaped PMGR with 19 ps-regs entries (pmgr_gfx at index 18)
     * and 2-parent ps_gfx (parent[0]=ps_afr, parent[1]=ps_gpx, ps_gpx->ps_afr),
     * plus fail-closed rejection when a non-virtual device references out-of-range psregIdx. */
    {
        struct adt_builder a = {buf, 32768u, 0u};
        uint8_t ranges[24];
        uint8_t pmgr_reg[2 * 16];
        uint8_t pmgr_ps_regs[19 * 12];
        uint8_t pmgr_devs[3 * 48];
        uint64_t chain[APPLE_ADT_PMGR_MAX_CHAIN];
        uint32_t cnt;

        /* /arm-io ranges: bus 0x0 -> pa 0x200000000, size 0x300000000 */
        wr64_le(ranges, 0u, UINT64_C(0));
        wr64_le(ranges, 8u, UINT64_C(0x200000000));
        wr64_le(ranges, 16u, UINT64_C(0x300000000));

        /* reg[0] = 0x8e3d0000 (pa 0x28e3d0000), reg[1] = 0x204e80000 (pa 0x404e80000) */
        wr64_le(pmgr_reg, 0u, UINT64_C(0x8e3d0000));
        wr64_le(pmgr_reg, 8u, UINT64_C(0x4000));
        wr64_le(pmgr_reg, 16u, UINT64_C(0x204e80000));
        wr64_le(pmgr_reg, 24u, UINT64_C(0x4000));

        memset(pmgr_ps_regs, 0, sizeof(pmgr_ps_regs));
        /* ps-regs[4]: reg[0] + 0x000 (ps_afr bank @ 0x28e3d0000) */
        wr32_le(pmgr_ps_regs, 4u * 12u + 0u, 0u);
        wr32_le(pmgr_ps_regs, 4u * 12u + 4u, 0x000u);
        /* ps-regs[18]: reg[1] + 0x000 (pmgr_gfx bank @ 0x404e80000 — index >= 16!) */
        wr32_le(pmgr_ps_regs, 18u * 12u + 0u, 1u);
        wr32_le(pmgr_ps_regs, 18u * 12u + 4u, 0x000u);

        memset(pmgr_devs, 0, sizeof(pmgr_devs));
        /* dev[0]: ps_afr (id2=381, psregIdx=4, addrOff=0x3d -> +0x1e8) */
        pmgr_devs[10] = 0x3du;
        pmgr_devs[11] = 4u;
        pmgr_devs[26] = (uint8_t)(381u & 0xffu);
        pmgr_devs[27] = (uint8_t)(381u >> 8);
        /* dev[1]: ps_gpx (id2=577, parent0=381, psregIdx=18, addrOff=0x20 -> +0x100) */
        pmgr_devs[48u + 4u] = (uint8_t)(381u & 0xffu);
        pmgr_devs[48u + 5u] = (uint8_t)(381u >> 8);
        pmgr_devs[48u + 10u] = 0x20u;
        pmgr_devs[48u + 11u] = 18u;
        pmgr_devs[48u + 26u] = (uint8_t)(577u & 0xffu);
        pmgr_devs[48u + 27u] = (uint8_t)(577u >> 8);
        /* dev[2]: ps_gfx (id2=578, parent0=381, parent1=577, psregIdx=18, addrOff=0x21 -> +0x108) */
        pmgr_devs[96u + 4u] = (uint8_t)(381u & 0xffu);
        pmgr_devs[96u + 5u] = (uint8_t)(381u >> 8);
        pmgr_devs[96u + 6u] = (uint8_t)(577u & 0xffu);
        pmgr_devs[96u + 7u] = (uint8_t)(577u >> 8);
        pmgr_devs[96u + 10u] = 0x21u;
        pmgr_devs[96u + 11u] = 18u;
        pmgr_devs[96u + 26u] = (uint8_t)(578u & 0xffu);
        pmgr_devs[96u + 27u] = (uint8_t)(578u >> 8);

        adt_put_u32(&a, 1u);
        adt_put_u32(&a, 1u);
        adt_put_prop_str(&a, "name", "device-tree");
        adt_put_u32(&a, 2u);
        adt_put_u32(&a, 1u);
        adt_put_prop_str(&a, "name", "arm-io");
        adt_put_prop(&a, "ranges", ranges, sizeof(ranges));
        adt_put_u32(&a, 4u);
        adt_put_u32(&a, 0u);
        adt_put_prop_str(&a, "name", "pmgr");
        adt_put_prop(&a, "reg", pmgr_reg, sizeof(pmgr_reg));
        adt_put_prop(&a, "ps-regs", pmgr_ps_regs, sizeof(pmgr_ps_regs));
        adt_put_prop(&a, "devices", pmgr_devs, sizeof(pmgr_devs));

        cnt = AppleAdtResolvePmgrPsChain(buf, a.pos, 578u, chain, APPLE_ADT_PMGR_MAX_CHAIN);
        CHECK(cnt == 3u);
        CHECK(chain[0] == UINT64_C(0x28e3d01e8)); /* ps_afr */
        CHECK(chain[1] == UINT64_C(0x404e80100)); /* ps_gpx (parent[1] on leaf page) */
        CHECK(chain[2] == UINT64_C(0x404e80108)); /* ps_gfx (leaf at ps-regs[18]) */

        /* Fail closed: out-of-range psregIdx=19 must return 0 rather than dropping leaf. */
        a.pos = 0u;
        pmgr_devs[96u + 11u] = 19u;
        adt_put_u32(&a, 1u);
        adt_put_u32(&a, 1u);
        adt_put_prop_str(&a, "name", "device-tree");
        adt_put_u32(&a, 2u);
        adt_put_u32(&a, 1u);
        adt_put_prop_str(&a, "name", "arm-io");
        adt_put_prop(&a, "ranges", ranges, sizeof(ranges));
        adt_put_u32(&a, 4u);
        adt_put_u32(&a, 0u);
        adt_put_prop_str(&a, "name", "pmgr");
        adt_put_prop(&a, "reg", pmgr_reg, sizeof(pmgr_reg));
        adt_put_prop(&a, "ps-regs", pmgr_ps_regs, sizeof(pmgr_ps_regs));
        adt_put_prop(&a, "devices", pmgr_devs, sizeof(pmgr_devs));
        CHECK(AppleAdtResolvePmgrPsChain(buf, a.pos, 578u, chain, APPLE_ADT_PMGR_MAX_CHAIN) == 0u);
    }

    free(buf);
}

/* ============================================================================
 * 2. Shared Mock Host Allocator / UAT Page Pool for G14 v27.2, G15 & G16X E2E
 * ============================================================================ */

#define MOCK_PAGE_SIZE 0x4000u
#define MOCK_MAX_ALLOCS 512u
#define MOCK_PA_BASE UINT64_C(0x100000000)

struct mock_alloc {
    uint8_t *cpu;
    uint64_t pa;
    uint32_t pages;
    uint64_t *pa_list;
};

struct mock_rx_msg {
    uint64_t lo;
    uint64_t hi;
};

struct mock_gpu_env {
    struct mock_alloc allocs[MOCK_MAX_ALLOCS];
    uint32_t alloc_count;
    uint64_t next_pa;
    uint64_t tick;

    /* Pre-allocated firmware regions */
    uint8_t *handoff;
    uint8_t *ttbs;
    uint8_t *pagetables;
    uint8_t *shared_l2;
    uint8_t *lower_root;
    uint8_t *fw_text;
    uint64_t handoff_pa;
    uint64_t ttbs_pa;
    uint64_t pagetables_pa;
    uint64_t shared_l2_pa;
    uint64_t lower_root_pa;

    /* Identity registers */
    uint32_t id_ver;
    uint32_t id_cnt1;
    uint32_t id_unk18;
    uint32_t id_cl;
    uint32_t cm0;
    uint32_t cm1;
    uint32_t cm2;

    /* PMGR register tracking: window 2 (primary) and window 3 (aux) */
    uint32_t pmgr_win2[0x1000 / 4u];
    uint32_t pmgr_win3[0x1000 / 4u];
    uint32_t pmgr_writes_w2[16];
    uint32_t pmgr_writes_w2_val[16];
    uint32_t pmgr_writes_w2_count;
    uint32_t pmgr_writes_w3[16];
    uint32_t pmgr_writes_w3_count;

    /* SGX PMGR tracking for G15 (e80100 / e80110 / e801e0 / e80250) */
    uint32_t sgx_pmgr_afr_val;
    uint32_t sgx_pmgr_gfx_val;
    uint32_t sgx_host_ready;

    /* ASC + RTKit responder */
    uint32_t asc_ctrl;
    uint32_t mode; /* 0 = G14 v27.2, 1 = G15 */
    struct mock_rx_msg rx[32];
    uint32_t rx_head;
    uint32_t rx_tail;
    uint64_t tx_lo_pending;
    struct agxw_g17_boot *boot;
    int rtkit_booted;
};

static uint8_t *mock_alloc_pages(struct mock_gpu_env *e, uint32_t pages, uint64_t *pa_out,
                                 uint64_t **list_out)
{
    uint8_t *mem;
    uint64_t *plist;
    uint64_t pa;
    CHECK(e->alloc_count < MOCK_MAX_ALLOCS && pages > 0u);
    mem = (uint8_t *)calloc((size_t)pages, MOCK_PAGE_SIZE);
    plist = (uint64_t *)calloc((size_t)pages, sizeof(uint64_t));
    CHECK(mem != NULL && plist != NULL);
    pa = e->next_pa;
    e->next_pa += (uint64_t)pages * MOCK_PAGE_SIZE;
    for (uint32_t i = 0u; i < pages; i++)
        plist[i] = pa + (uint64_t)i * MOCK_PAGE_SIZE;
    e->allocs[e->alloc_count].cpu = mem;
    e->allocs[e->alloc_count].pa = pa;
    e->allocs[e->alloc_count].pages = pages;
    e->allocs[e->alloc_count].pa_list = plist;
    e->alloc_count++;
    if (pa_out != NULL)
        *pa_out = pa;
    if (list_out != NULL)
        *list_out = plist;
    return mem;
}

static void mock_env_init(struct mock_gpu_env *e, uint32_t mode)
{
    memset(e, 0, sizeof(*e));
    e->mode = mode;
    e->next_pa = MOCK_PA_BASE;
    e->handoff = mock_alloc_pages(e, 1u, &e->handoff_pa, NULL);
    e->ttbs = mock_alloc_pages(e, 1u, &e->ttbs_pa, NULL);
    e->pagetables = mock_alloc_pages(e, 17u, &e->pagetables_pa, NULL);
    e->shared_l2 = mock_alloc_pages(e, 1u, &e->shared_l2_pa, NULL);
    e->lower_root = mock_alloc_pages(e, 1u, &e->lower_root_pa, NULL);
    e->fw_text = mock_alloc_pages(e, 1u, NULL, NULL);
    e->sgx_pmgr_afr_val = 0x00u;
    e->sgx_pmgr_gfx_val = 0x00u;
    e->sgx_host_ready = 1u;
}

static void mock_env_free(struct mock_gpu_env *e)
{
    for (uint32_t i = 0u; i < e->alloc_count; i++) {
        free(e->allocs[i].cpu);
        free(e->allocs[i].pa_list);
    }
    memset(e, 0, sizeof(*e));
}

static void mock_push_rx(struct mock_gpu_env *e, uint64_t lo, uint64_t hi)
{
    uint32_t next = (e->rx_tail + 1u) % 32u;
    CHECK(next != e->rx_head);
    e->rx[e->rx_tail].lo = lo;
    e->rx[e->rx_tail].hi = hi;
    e->rx_tail = next;
}

static int mock_uat_alloc(void *ctx, uint32_t level, struct agxw_kernel_uat_page *out)
{
    struct mock_gpu_env *e = (struct mock_gpu_env *)ctx;
    uint64_t pa = 0u;
    uint8_t *cpu = mock_alloc_pages(e, 1u, &pa, NULL);
    (void)level;
    out->physical_address = pa;
    out->cpu_cookie = (uint64_t)(uintptr_t)cpu;
    out->platform_cookie = pa;
    return 0;
}

static void mock_uat_free(void *ctx, const struct agxw_kernel_uat_page *p)
{
    (void)ctx;
    (void)p;
}

static int mock_uat_read(void *ctx, const struct agxw_kernel_uat_page *page, uint32_t offset,
                         uint64_t *value)
{
    (void)ctx;
    if (page == NULL || page->cpu_cookie == 0u || value == NULL ||
        (offset & 7u) != 0u || offset > MOCK_PAGE_SIZE - 8u)
        return -1;
    *value = rd64_le((const uint8_t *)(uintptr_t)page->cpu_cookie, (size_t)offset);
    return 0;
}

static int mock_uat_write(void *ctx, const struct agxw_kernel_uat_page *page, uint32_t offset,
                          uint64_t v)
{
    (void)ctx;
    if (page == NULL || page->cpu_cookie == 0u ||
        (offset & 7u) != 0u || offset > MOCK_PAGE_SIZE - 8u)
        return -1;
    wr64_le((uint8_t *)(uintptr_t)page->cpu_cookie, (size_t)offset, v);
    return 0;
}

static int mock_uat_resolve(void *ctx, uint64_t pa, struct agxw_kernel_uat_page *out)
{
    struct mock_gpu_env *e = (struct mock_gpu_env *)ctx;
    for (uint32_t i = 0u; i < e->alloc_count; i++) {
        uint64_t start = e->allocs[i].pa;
        uint64_t end = start + (uint64_t)e->allocs[i].pages * MOCK_PAGE_SIZE;
        if (pa >= start && pa < end && ((pa - start) & (MOCK_PAGE_SIZE - 1u)) == 0u) {
            out->physical_address = pa;
            out->cpu_cookie = (uint64_t)(uintptr_t)(e->allocs[i].cpu + (size_t)(pa - start));
            out->platform_cookie = pa;
            return 0;
        }
    }
    return -1;
}

static int mock_graph_alloc(void *ctx, uint32_t obj, uint32_t pages, struct agxw_g17_buffer *buf)
{
    struct mock_gpu_env *e = (struct mock_gpu_env *)ctx;
    uint64_t pa = 0u;
    uint64_t *plist = NULL;
    uint8_t *cpu = mock_alloc_pages(e, pages, &pa, &plist);
    (void)obj;
    buf->cpu = cpu;
    buf->pages = plist;
    buf->cookie = pa;
    buf->page_count = pages;
    return 0;
}

static int mock_graph_release(void *ctx, struct agxw_g17_buffer *buf)
{
    (void)ctx;
    (void)buf;
    return 0;
}

static int mock_graph_sync(void *ctx, const struct agxw_g17_buffer *buf)
{
    (void)ctx;
    (void)buf;
    return 0;
}

static void mock_noop_u32(void *ctx, uint32_t v)
{
    struct mock_gpu_env *e = (struct mock_gpu_env *)ctx;
    e->tick += (uint64_t)v * 24u;
}

static uint64_t mock_counter(void *ctx)
{
    struct mock_gpu_env *e = (struct mock_gpu_env *)ctx;
    e->tick += 24u;
    return e->tick;
}

static void mock_noop_void(void *ctx) { (void)ctx; }

static int mock_alloc_dma(void *ctx, uint32_t role, uint8_t ep, uint64_t size, uint64_t *pa)
{
    struct mock_gpu_env *e = (struct mock_gpu_env *)ctx;
    uint32_t pages = (uint32_t)((size + MOCK_PAGE_SIZE - 1u) / MOCK_PAGE_SIZE);
    (void)role;
    (void)ep;
    if (pages == 0u)
        pages = 1u;
    (void)mock_alloc_pages(e, pages, pa, NULL);
    return 0;
}

static void mock_on_tx_g14(struct mock_gpu_env *e, uint64_t lo, uint64_t hi)
{
    uint8_t ep = (uint8_t)(hi & 0xffu);
    struct agxw_g14v27_boot_state *s =
        (e->boot != NULL) ? (struct agxw_g14v27_boot_state *)e->boot->g14 : NULL;

    if (ep == 0u) {
        uint32_t type = (uint32_t)((lo >> 52) & 0xffu);
        if (type == 2u) { /* HELLO_REPLY -> send EPMAP (base 0 cont, base 1 last) */
            uint64_t bitmap = (UINT64_C(1) << 0) | (UINT64_C(1) << 1) |
                              (UINT64_C(1) << 0x20) | (UINT64_C(1) << 0x21);
            mock_push_rx(e, (UINT64_C(8) << 52) | (bitmap & 0xffffffffu), 0u);
            mock_push_rx(e, (UINT64_C(8) << 52) | (UINT64_C(1) << 51) | (UINT64_C(1) << 32) |
                             ((bitmap >> 32) & 0xffffffffu), 0u);
            /* Spontaneous IOP PWR ACK + handoff magic */
            mock_push_rx(e, (UINT64_C(7) << 52) | 0x220u, 0u);
            wr64_le(e->handoff, G14V27_HANDOFF_MAGIC_FW_OFF, G14V27_HANDOFF_MAGIC_VALUE);
            /* Link PAGETABLES L1[2] -> shared_l2 */
            wr64_le(e->pagetables, 2u * 8u, e->shared_l2_pa | 3u);
        } else if (type == 11u) { /* SET_AP_PWR -> AP_PWR_ACK */
            mock_push_rx(e, (UINT64_C(11) << 52) | (lo & 0xffffu), 0u);
        } else if (type == 6u) { /* SET_IOP_PWR sleep */
            mock_push_rx(e, (UINT64_C(7) << 52) | (lo & 0xffffu), 0u);
        }
    } else if (ep == 0x20u && s != NULL) {
        /* InitData received: mark status +0x14 == 1 */
        wr32_le(s->status.buf.cpu, 0x14u, 1u);
    } else if (ep == 0x21u && s != NULL) {
        int is_x = (s->chip != NULL && s->chip->is_g14x != 0u);
        if (lo == G14V27_DEVICE_CONTROL_KICK) {
            uint8_t *dstate = s->channels[2u * G14V27_DEVCTL_RING].buf.cpu;
            uint32_t w = rd32_le(dstate, 0x20u);
            size_t glb_idle = is_x ? G14V27_GLB_IDLE_GEN_G14X : G14V27_GLB_IDLE_GEN;
            size_t ctl_ack = is_x ? G14V27_CTL_IDLE_ACK_G14X : G14V27_CTL_IDLE_ACK;
            size_t ctl_inst = is_x ? G14V27_CTL_INSTALL_REQ_G14X : G14V27_CTL_INSTALL_REQ;
            wr32_le(dstate, 0x00u, w);
            wr32_le(dstate, 0x10u, w);
            wr32_le(s->control.buf.cpu, ctl_ack, rd32_le(s->globals.buf.cpu, glb_idle));
            wr32_le(s->control.buf.cpu, ctl_inst, 0u);
        } else if (lo == G14V27_KICK_CP) {
            struct agxw_g14v27_dm_queue *cpq = &s->queues[G14V27_DM_COMPUTE];
            wr32_le(cpq->positions.buf.cpu, 0x00u, 1u);
            wr32_le(s->stamps.buf.cpu, (size_t)cpq->event_slot * G14V27_EVENT_STAMP_STRIDE, 0x100u);
        }
    }
}

static void mock_on_tx_g15(struct mock_gpu_env *e, uint64_t lo, uint64_t hi)
{
    uint8_t ep = (uint8_t)(hi & 0xffu);
    struct agxw_g15_boot_state *s =
        (e->boot != NULL) ? (struct agxw_g15_boot_state *)e->boot->g15 : NULL;

    if (ep == 0u) {
        uint32_t type = (uint32_t)((lo >> 52) & 0xffu);
        if (type == 2u) { /* HELLO_REPLY -> EPMAP (base 0 cont, base 1 last) + EP1 crashlog req */
            uint64_t bitmap = (UINT64_C(1) << 0) | (UINT64_C(1) << 1) |
                              (UINT64_C(1) << 0x20) | (UINT64_C(1) << 0x21);
            mock_push_rx(e, (UINT64_C(8) << 52) | (bitmap & 0xffffffffu), 0u);
            mock_push_rx(e, (UINT64_C(8) << 52) | (UINT64_C(1) << 51) | (UINT64_C(1) << 32) |
                             ((bitmap >> 32) & 0xffffffffu), 0u);
            mock_push_rx(e, (UINT64_C(1) << 52) | (UINT64_C(8) << 44) | UINT64_C(0x100000), 1u);
            mock_push_rx(e, (UINT64_C(7) << 52) | 0x20u, 0u);
        } else if (type == 11u) {
            mock_push_rx(e, (UINT64_C(11) << 52) | (lo & 0xffffu), 0u);
        } else if (type == 6u) {
            mock_push_rx(e, (UINT64_C(7) << 52) | (lo & 0xffffu), 0u);
        }
    } else if (ep == 0x20u && s != NULL) {
        wr32_le(s->init[AGXW_G15_ID_CONTROL].buf.cpu, 0x14u, 1u);
    } else if (ep == 0x21u && s != NULL) {
        uint8_t *dstate = s->init[AGXW_G15_ID_DEVCTRL_STATE].buf.cpu;
        uint32_t w = rd32_le(dstate, 0x20u);
        wr32_le(dstate, 0x00u, w);
        wr32_le(dstate, 0x10u, w);
        wr32_le(s->init[AGXW_G15_ID_FIRMWARE_DATA].buf.cpu, 0x51b4u, 0u);
        wr32_le(s->init[AGXW_G15_ID_FIRMWARE_DATA].buf.cpu, 0xedc8u, w);
    }
}

static uint32_t mock_mmio_r32(void *ctx, uint32_t win, uint32_t off)
{
    struct mock_gpu_env *e = (struct mock_gpu_env *)ctx;
    if (win == AGXW_G17_WINDOW_SGX) {
        if (off == G14V27_SGX_ID_VERSION)
            return e->id_ver;
        if (off == G14V27_SGX_ID_COUNTS_1)
            return e->id_cnt1;
        if (off == G14V27_SGX_ID_UNK18)
            return e->id_unk18;
        if (off == G14V27_SGX_ID_CLUSTERS)
            return e->id_cl;
        if (off == G14V27_SGX_CORE_MASK_0 || off == G14V27_SGX_CORE_MASKS_G14X)
            return e->cm0;
        if (off == G14V27_SGX_CORE_MASK_1 || off == G14V27_SGX_CORE_MASKS_G14X + 4u)
            return e->cm1;
        if (off == G14V27_SGX_CORE_MASKS_G14X + 8u)
            return e->cm2;
        if (off == 0xe80000u || off == 0xe80100u)
            return e->sgx_pmgr_afr_val;
        if (off == 0xe80110u || off == 0xe801e0u || off == 0xe80250u)
            return e->sgx_pmgr_gfx_val;
        if (off == 0xd60060u)
            return e->sgx_host_ready;
        return 0u;
    }
    if (win == AGXW_G17_WINDOW_GFX) {
        if (off == 0x0044u)
            return e->asc_ctrl;
        if (off == 0x8110u)
            return 0u; /* A2I not full */
        if (off == 0x8114u)
            return (e->rx_head == e->rx_tail) ? (1u << 17) : 0u;
        return 0u;
    }
    if (win == AGXW_G17_WINDOW_GFX1 && off < 0x1000u)
        return e->pmgr_win2[off / 4u];
    if (win == AGXW_G14_WINDOW_PMGR_AUX && off < 0x1000u)
        return e->pmgr_win3[off / 4u];
    return 0u;
}

static void mock_mmio_w32(void *ctx, uint32_t win, uint32_t off, uint32_t v)
{
    struct mock_gpu_env *e = (struct mock_gpu_env *)ctx;
    if (win == AGXW_G17_WINDOW_SGX) {
        if (off == 0xe80000u || off == 0xe80100u)
            e->sgx_pmgr_afr_val = (v & 0xfu) | ((v & 0xfu) << 4);
        else if (off == 0xe80110u || off == 0xe801e0u || off == 0xe80250u)
            e->sgx_pmgr_gfx_val = (v & 0xfu) | ((v & 0xfu) << 4);
        return;
    }
    if (win == AGXW_G17_WINDOW_GFX && off == 0x0044u) {
        uint32_t prev = e->asc_ctrl;
        e->asc_ctrl = v;
        if ((prev & 0x10u) == 0u && (v & 0x10u) != 0u && !e->rtkit_booted) {
            e->rtkit_booted = 1;
            if (e->mode == 1u) {
                /* G15 firmware adopts roots and writes PPL handoff magic right after ASC RUN. */
                wr64_le(e->handoff, 0x08u, UINT64_C(0x4b1d000000000003));
                wr64_le(e->pagetables, 2u * 8u, e->shared_l2_pa | 0x403u);
            }
            /* RTKit v12 HELLO: type=1, min=12, max=12 */
            mock_push_rx(e, (UINT64_C(1) << 52) | (UINT64_C(12) << 16) | 12u, 0u);
        }
        return;
    }
    if (win == AGXW_G17_WINDOW_GFX1 && off < 0x1000u) {
        uint32_t tgt = v & 0xfu;
        e->pmgr_win2[off / 4u] = (v & ~0xffu) | tgt | (tgt << 4);
        if (e->pmgr_writes_w2_count < 16u) {
            e->pmgr_writes_w2[e->pmgr_writes_w2_count] = off;
            e->pmgr_writes_w2_val[e->pmgr_writes_w2_count] = v;
            e->pmgr_writes_w2_count++;
        }
        return;
    }
    if (win == AGXW_G14_WINDOW_PMGR_AUX && off < 0x1000u) {
        uint32_t tgt = v & 0xfu;
        e->pmgr_win3[off / 4u] = (v & ~0xffu) | tgt | (tgt << 4);
        if (e->pmgr_writes_w3_count < 16u) {
            e->pmgr_writes_w3[e->pmgr_writes_w3_count++] = off;
        }
        return;
    }
}

static uint64_t mock_mmio_r64(void *ctx, uint32_t win, uint32_t off)
{
    struct mock_gpu_env *e = (struct mock_gpu_env *)ctx;
    if (win == AGXW_G17_WINDOW_GFX && e->rx_head != e->rx_tail) {
        if (off == 0x8830u)
            return e->rx[e->rx_head].lo;
        if (off == 0x8838u) {
            uint64_t hi = e->rx[e->rx_head].hi;
            e->rx_head = (e->rx_head + 1u) % 32u;
            return hi;
        }
    }
    return 0u;
}

static void mock_mmio_w64(void *ctx, uint32_t win, uint32_t off, uint64_t v)
{
    struct mock_gpu_env *e = (struct mock_gpu_env *)ctx;
    if (win == AGXW_G17_WINDOW_GFX) {
        if (off == 0x8800u) {
            e->tx_lo_pending = v;
        } else if (off == 0x8808u) {
            if (e->mode == 0u)
                mock_on_tx_g14(e, e->tx_lo_pending, v);
            else
                mock_on_tx_g15(e, e->tx_lo_pending, v);
        }
    }
}

static void fill_common_boot_cfg(struct mock_gpu_env *e, struct agxw_g17_boot_ops *ops,
                                 struct agxw_g17_boot_config *cfg)
{
    memset(ops, 0, sizeof(*ops));
    ops->context = e;
    ops->read32 = mock_mmio_r32;
    ops->write32 = mock_mmio_w32;
    ops->read64 = mock_mmio_r64;
    ops->write64 = mock_mmio_w64;
    ops->sleep_us = mock_noop_u32;
    ops->stall_us = mock_noop_u32;
    ops->counter = mock_counter;
    ops->barrier = mock_noop_void;
    ops->tlbi_all = mock_noop_void;
    ops->alloc_dma = mock_alloc_dma;

    memset(cfg, 0, sizeof(*cfg));
    cfg->regions[AGXW_G17_REGION_HANDOFF] = (struct agxw_g17_memory_region){
        e->handoff_pa, MOCK_PAGE_SIZE, e->handoff};
    cfg->regions[AGXW_G17_REGION_TTBS] = (struct agxw_g17_memory_region){
        e->ttbs_pa, MOCK_PAGE_SIZE, e->ttbs};
    cfg->regions[AGXW_G17_REGION_PAGETABLES] = (struct agxw_g17_memory_region){
        e->pagetables_pa, 17u * MOCK_PAGE_SIZE, e->pagetables};
    cfg->regions[AGXW_G17_REGION_SHARED_L2] = (struct agxw_g17_memory_region){
        e->shared_l2_pa, MOCK_PAGE_SIZE, e->shared_l2};
    cfg->regions[AGXW_G17_REGION_DATA_GFX] = (struct agxw_g17_memory_region){
        UINT64_C(0x180000000), UINT64_C(0x140000), NULL};
    cfg->g15c_text = (struct agxw_g17_memory_region){
        UINT64_C(0x170000000), UINT64_C(0x70000), e->fw_text};
    cfg->g15c_shared_ro = (struct agxw_g17_memory_region){
        UINT64_C(0x190000000), UINT64_C(0x8000), NULL};
    cfg->lower_root.physical_address = e->lower_root_pa;
    cfg->lower_root.cpu_cookie = (uint64_t)(uintptr_t)e->lower_root;
    cfg->lower_root.platform_cookie = e->lower_root_pa;
    cfg->uat_ops = (struct agxw_kernel_uat_ops){
        e, mock_uat_alloc, mock_uat_free, mock_uat_read, mock_uat_write, mock_noop_void,
        mock_uat_resolve};
    cfg->graph_ops = (struct agxw_g17_ops){e, mock_graph_alloc, mock_graph_release,
                                           mock_graph_sync};
    cfg->counter_hz = UINT64_C(24000000);
    cfg->qpc_hz = UINT64_C(24000000);
    for (uint32_t w = 0u; w < 5u; w++) {
        cfg->counter_windows[w].counter_ticks = 24000u;
        cfg->counter_windows[w].qpc_ticks = 24000u;
    }
}

/* ============================================================================
 * 3. P0-30 E2E Tests: G13/G14 v27.2 Live-ADT OPP, Fail-Closed & Per-SoC PMGR
 * ============================================================================ */

static void test_g14_v27_2_multi_soc_opp_and_pmgr(void)
{
    /* 3a. Fail-closed check: all 7 non-T8103 SoCs MUST refuse boot without live-ADT OPPs. */
    static const uint32_t kNonT8103[] = {
        0x8112u, 0x6000u, 0x6001u, 0x6002u, 0x6020u, 0x6021u, 0x6022u, 0xdeadbu
    };
    for (size_t i = 0u; i < sizeof(kNonT8103) / sizeof(kNonT8103[0]); i++) {
        struct mock_gpu_env env;
        struct agxw_g17_boot *b = (struct agxw_g17_boot *)calloc(1u, sizeof(*b));
        struct agxw_g17_boot_ops ops;
        struct agxw_g17_boot_config cfg;
        CHECK(b != NULL);
        mock_env_init(&env, 0u);
        fill_common_boot_cfg(&env, &ops, &cfg);
        cfg.is_g14_v27_2 = 1u;
        cfg.chip_id = kNonT8103[i];
        cfg.opp_table = NULL;
        env.boot = b;

        CHECK(agxw_g14_v27_2_boot_run(b, &ops, &cfg) == AGXW_G17_BOOT_ERR_ARGUMENT);
        CHECK(b->trace.failed_stage == AGXW_G17_STAGE_ADMIT);
        CHECK(env.pmgr_writes_w2_count == 0u && env.asc_ctrl == 0u);
        free(b);
        mock_env_free(&env);
    }

    /* 3b. Fail-closed check: G14X (T6020) without CS/AFR aux OPPs MUST refuse at ADMIT. */
    {
        struct mock_gpu_env env;
        struct agxw_g17_boot *b = (struct agxw_g17_boot *)calloc(1u, sizeof(*b));
        struct agxw_g17_boot_ops ops;
        struct agxw_g17_boot_config cfg;
        struct agxw_gpu_opp_table opp;
        CHECK(b != NULL);
        mock_env_init(&env, 0u);
        fill_common_boot_cfg(&env, &ops, &cfg);
        memset(&opp, 0, sizeof(opp));
        opp.count = 7u;
        opp.table_count = 2u;
        for (uint32_t k = 1u; k < 7u; k++) {
            opp.freq_mhz[k] = 400u + k * 150u;
            opp.core_mv[0][k] = 600u + k * 50u;
            opp.core_mv[1][k] = 605u + k * 50u;
        }
        cfg.is_g14_v27_2 = 1u;
        cfg.chip_id = 0x6020u;
        cfg.opp_table = &opp;
        env.boot = b;

        CHECK(agxw_g14_v27_2_boot_run(b, &ops, &cfg) == AGXW_G17_BOOT_ERR_ARGUMENT);
        CHECK(b->trace.failed_stage == AGXW_G17_STAGE_ADMIT);
        free(b);
        mock_env_free(&env);
    }

    /* 3c. T8103 built-in OPP boot + PMGR power-on (0x3d8/0x3f8) + gpu_off (0x3f8). */
    {
        struct mock_gpu_env env;
        struct agxw_g17_boot *b = (struct agxw_g17_boot *)calloc(1u, sizeof(*b));
        struct agxw_g17_boot_ops ops;
        struct agxw_g17_boot_config cfg;
        struct agxw_g17_gpu_off_result off_res;
        struct agxw_g14v27_boot_state *s;
        CHECK(b != NULL);
        mock_env_init(&env, 0u);
        env.id_ver = 0x04021000u; /* G13G B0 */
        env.id_cnt1 = 0x00010108u;
        env.id_cl = 0x00001000u; /* 1 cluster */
        env.cm0 = 0xffu;
        env.pmgr_win2[0x3d8u / 4u] = 0x10000000u; /* AUTO_ENABLE set, PS=0 */
        env.pmgr_win2[0x3f8u / 4u] = 0x10000000u;
        fill_common_boot_cfg(&env, &ops, &cfg);
        cfg.is_g14_v27_2 = 1u;
        cfg.chip_id = 0x8103u;
        env.boot = b;

        CHECK(agxw_g14_v27_2_boot_run(b, &ops, &cfg) == AGXW_G17_BOOT_OK);
        s = (struct agxw_g14v27_boot_state *)b->g14;
        CHECK(s != NULL && s->has_pmgr_window == 1u);
        CHECK(env.pmgr_writes_w2_count == 2u);
        CHECK(env.pmgr_writes_w2[0] == 0x3d8u && env.pmgr_writes_w2[1] == 0x3f8u);
        CHECK(rd32_le(s->hardware.buf.cpu, G14V27_HW_MAX_PSTATE_OFF) == 6u);
        CHECK(rd32_le(s->hardware.buf.cpu, G14V27_HW_PERF_FREQ_OFF + 6u * 4u) == 1278u);
        CHECK(rd32_le(s->controller.buf.cpu, 0x09f0u) == G14V27_PWR_MAX_POWER_F32);
        CHECK(rd32_le(s->controller.buf.cpu, 0x09fcu) == G14V27_PWR_PSTATE_RELATED_K);
        CHECK(rd32_le(s->controller.buf.cpu, 0x0b84u) == G14V27_BOOST_STATE_UNK_K);
        CHECK(rd32_le(s->power.buf.cpu, 0x024u) == 30000u);

        CHECK(agxw_g14_v27_2_boot_gpu_off(b, &off_res) == AGXW_G17_BOOT_OK);
        CHECK(env.pmgr_writes_w2_count == 3u && env.pmgr_writes_w2[2] == 0x3f8u);
        CHECK((env.pmgr_writes_w2_val[2] & 0xfu) == 0u);
        free(b);
        mock_env_free(&env);
    }

    /* 3d. T8112 (M2) live-ADT 9-OPP boot + PMGR 0x410/0x430 + gpu_off 0x430. */
    {
        struct mock_gpu_env env;
        struct agxw_g17_boot *b = (struct agxw_g17_boot *)calloc(1u, sizeof(*b));
        struct agxw_g17_boot_ops ops;
        struct agxw_g17_boot_config cfg;
        struct agxw_gpu_opp_table opp;
        struct agxw_g17_perf_snapshot perf;
        struct agxw_g17_gpu_off_result off_res;
        struct agxw_g14v27_boot_state *s;
        static const uint32_t freqs[9] = {0u, 444u, 612u, 808u, 968u, 1110u, 1236u, 1338u, 1398u};
        static const uint32_t mvs[9] = {400u, 600u, 635u, 675u, 725u, 780u, 845u, 910u, 955u};
        CHECK(b != NULL);
        mock_env_init(&env, 0u);
        env.id_ver = 0x05021000u; /* G14G B0 */
        env.id_cnt1 = 0x0001010au;
        env.id_cl = 0x00001000u;
        env.cm0 = 0x3ffu;
        env.pmgr_win2[0x410u / 4u] = 0x10000000u;
        env.pmgr_win2[0x430u / 4u] = 0x10000000u;
        fill_common_boot_cfg(&env, &ops, &cfg);
        memset(&opp, 0, sizeof(opp));
        opp.count = 9u;
        opp.table_count = 1u;
        opp.base_pstate = 1u;
        for (uint32_t k = 0u; k < 9u; k++) {
            opp.freq_mhz[k] = freqs[k];
            opp.core_mv[0][k] = mvs[k];
        }
        cfg.is_g14_v27_2 = 1u;
        cfg.chip_id = 0x8112u;
        cfg.opp_table = &opp;
        env.boot = b;

        CHECK(agxw_g14_v27_2_boot_run(b, &ops, &cfg) == AGXW_G17_BOOT_OK);
        s = (struct agxw_g14v27_boot_state *)b->g14;
        CHECK(s->has_pmgr_window == 1u);
        CHECK(env.pmgr_writes_w2_count == 2u);
        CHECK(env.pmgr_writes_w2[0] == 0x410u && env.pmgr_writes_w2[1] == 0x430u);
        CHECK(rd32_le(s->hardware.buf.cpu, G14V27_HW_MAX_PSTATE_OFF) == 8u);
        CHECK(rd32_le(s->hardware.buf.cpu, G14V27_HW_PERF_FREQ_OFF + 8u * 4u) == 1398u);
        CHECK(rd32_le(s->hardware.buf.cpu, G14V27_HW_PERF_CORE_VOLT_OFF + 8u * 0x40u) == 955u);
        CHECK(rd32_le(s->hardware.buf.cpu, G14V27_HW_PERF_SRAM_VOLT_OFF + 1u * 0x40u) == 780u);
        CHECK(rd32_le(s->controller.buf.cpu, 0x0a14u) == 22800u);
        CHECK(rd32_le(s->controller.buf.cpu, 0x0a04u) == 800u);
        CHECK(rd32_le(s->globals.buf.cpu, 0x0084u) == 22800u);
        CHECK(rd32_le(s->globals.buf.cpu, 0x0088u) == 800u);
        CHECK(rd32_le(s->power.buf.cpu, 0x024u) == 0u); /* No T8103 power-zone-0 pollution! */

        wr32_le(s->controller.buf.cpu, G14V27_CTRL_STATE_OFF, 8u);
        CHECK(agxw_g14_v27_2_boot_read_perf(b, &perf) == AGXW_G17_BOOT_OK);
        CHECK(perf.max_pstate == 8u && perf.freq_mhz == 1398u && perf.voltage_mv == 955u);

        CHECK(agxw_g14_v27_2_boot_gpu_off(b, &off_res) == AGXW_G17_BOOT_OK);
        CHECK(env.pmgr_writes_w2_count == 3u && env.pmgr_writes_w2[2] == 0x430u);
        free(b);
        mock_env_free(&env);
    }

    /* 3e. T6000 (M1 Pro) split-bank PMGR (aux win3 0x1e8 ps_afr + win2 0x3c0 ps_gfx) & 2-table OPP. */
    {
        struct mock_gpu_env env;
        struct agxw_g17_boot *b = (struct agxw_g17_boot *)calloc(1u, sizeof(*b));
        struct agxw_g17_boot_ops ops;
        struct agxw_g17_boot_config cfg;
        struct agxw_gpu_opp_table opp;
        struct agxw_g17_gpu_off_result off_res;
        struct agxw_g14v27_boot_state *s;
        static const uint32_t freqs[7] = {0u, 389u, 528u, 720u, 924u, 1128u, 1296u};
        CHECK(b != NULL);
        mock_env_init(&env, 0u);
        env.id_ver = 0x04031000u; /* G13S B0 */
        env.id_cnt1 = 0x00010208u;
        env.id_cl = 0x00002000u; /* 2 clusters */
        env.cm0 = 0xffffu;
        env.pmgr_win3[0x1e8u / 4u] = 0x10000000u;
        env.pmgr_win2[0x3c0u / 4u] = 0x10000000u;
        fill_common_boot_cfg(&env, &ops, &cfg);
        memset(&opp, 0, sizeof(opp));
        opp.count = 7u;
        opp.table_count = 2u;
        opp.base_pstate = 1u;
        for (uint32_t k = 0u; k < 7u; k++) {
            opp.freq_mhz[k] = freqs[k];
            opp.core_mv[0][k] = (k == 0u) ? 400u : (600u + k * 55u);
            opp.core_mv[1][k] = (k == 0u) ? 400u : (610u + k * 55u);
        }
        cfg.is_g14_v27_2 = 1u;
        cfg.chip_id = 0x6000u;
        cfg.opp_table = &opp;
        env.boot = b;

        CHECK(agxw_g14_v27_2_boot_run(b, &ops, &cfg) == AGXW_G17_BOOT_OK);
        s = (struct agxw_g14v27_boot_state *)b->g14;
        CHECK(env.pmgr_writes_w3_count == 1u && env.pmgr_writes_w3[0] == 0x1e8u);
        CHECK(env.pmgr_writes_w2_count == 1u && env.pmgr_writes_w2[0] == 0x3c0u);
        CHECK(rd32_le(s->hardware.buf.cpu, G14V27_HW_PERF_FREQ_OFF + 6u * 4u) == 1296u);
        CHECK(rd32_le(s->hardware.buf.cpu, G14V27_HW_PERF_CORE_VOLT_OFF + 6u * 0x40u + 0u) == 930u);
        CHECK(rd32_le(s->hardware.buf.cpu, G14V27_HW_PERF_CORE_VOLT_OFF + 6u * 0x40u + 4u) == 940u);
        CHECK(rd32_le(s->controller.buf.cpu, 0x0a14u) == 40000u);
        CHECK(agxw_g14_v27_2_boot_gpu_off(b, &off_res) == AGXW_G17_BOOT_OK);
        CHECK(env.pmgr_writes_w2_count == 2u && env.pmgr_writes_w2[1] == 0x3c0u);
        free(b);
        mock_env_free(&env);
    }

    /* 3f. T6020 (M2 Pro G14X) 3-step split-page PMGR (aux win3 0x1e8 ps_afr ->
     * win2 0x100 ps_gpx -> win2 0x108 ps_gfx) + real 7-state {24 MHz XO idle, 444..1236 MHz}
     * live CS/AFR OPPs. */
    {
        struct mock_gpu_env env;
        struct agxw_g17_boot *b = (struct agxw_g17_boot *)calloc(1u, sizeof(*b));
        struct agxw_g17_boot_ops ops;
        struct agxw_g17_boot_config cfg;
        struct agxw_gpu_opp_table opp;
        struct agxw_g17_gpu_off_result off_res;
        struct agxw_g14v27_boot_state *s;
        static const uint32_t cs_f[7] = {24u, 444u, 612u, 808u, 968u, 1110u, 1236u};
        static const uint32_t afr_f[7] = {24u, 400u, 560u, 720u, 880u, 1040u, 1200u};
        CHECK(b != NULL);
        mock_env_init(&env, 0u);
        env.id_ver = 0x06031000u; /* G14S B0 */
        env.id_cnt1 = 0x0001020au;
        env.cm0 = 0x000fffffu; /* 20 cores */
        env.pmgr_win3[0x1e8u / 4u] = 0x10000000u;
        env.pmgr_win2[0x100u / 4u] = 0x10000000u;
        env.pmgr_win2[0x108u / 4u] = 0x10000000u;
        fill_common_boot_cfg(&env, &ops, &cfg);
        memset(&opp, 0, sizeof(opp));
        opp.count = 9u;
        opp.table_count = 2u;
        opp.base_pstate = 1u;
        for (uint32_t k = 1u; k < 9u; k++) {
            opp.freq_mhz[k] = 350u + k * 131u; /* max 1398 */
            opp.core_mv[0][k] = 600u + k * 44u;
            opp.core_mv[1][k] = 605u + k * 44u;
        }
        opp.cs.count = 7u;
        opp.cs.dies = 1u;
        opp.afr.count = 7u;
        opp.afr.dies = 1u;
        for (uint32_t k = 0u; k < 7u; k++) {
            opp.cs.freq_mhz[k] = cs_f[k];
            opp.cs.volt_mv[0][k] = (k == 0u) ? 668u : (610u + k * 35u);
            opp.afr.freq_mhz[k] = afr_f[k];
            opp.afr.volt_mv[0][k] = (k == 0u) ? 668u : (615u + k * 35u);
        }
        cfg.is_g14_v27_2 = 1u;
        cfg.chip_id = 0x6020u;
        cfg.opp_table = &opp;
        cfg.g14_pmgr_has_override = 1u;
        cfg.g14_pmgr_prereq_off = 0x1e8u;
        cfg.g14_pmgr_prereq_win = AGXW_G14_WINDOW_PMGR_AUX;
        cfg.g14_pmgr_prereq2_off = 0x100u;
        cfg.g14_pmgr_prereq2_win = AGXW_G17_WINDOW_GFX1;
        cfg.g14_pmgr_gfx_off = 0x108u;
        env.boot = b;

        CHECK(agxw_g14_v27_2_boot_run(b, &ops, &cfg) == AGXW_G17_BOOT_OK);
        s = (struct agxw_g14v27_boot_state *)b->g14;
        CHECK(env.pmgr_writes_w3_count == 1u && env.pmgr_writes_w3[0] == 0x1e8u);
        CHECK(env.pmgr_writes_w2_count == 2u);
        CHECK(env.pmgr_writes_w2[0] == 0x100u && env.pmgr_writes_w2[1] == 0x108u);
        CHECK(rd32_le(s->hardware.buf.cpu, G14V27_HW_AUX_PSTATES_CS_OFF + 0x00u) == 6u);
        CHECK(rd32_le(s->hardware.buf.cpu, G14V27_HW_AUX_PSTATES_CS_OFF + 0x08u) == 24u);
        CHECK(rd32_le(s->hardware.buf.cpu, G14V27_HW_AUX_PSTATES_CS_OFF + 0x08u + 6u * 4u) ==
              1236u);
        CHECK(rd32_le(s->hardware.buf.cpu, G14V27_HW_AUX_PSTATES_AFR_OFF + 0x08u) == 24u);
        CHECK(rd32_le(s->hardware.buf.cpu, G14V27_HW_AUX_PSTATES_AFR_OFF + 0x08u + 6u * 4u) ==
              1200u);
        CHECK(rd32_le(s->hardware.buf.cpu, G14V27_HW_AUX_PSTATES_CS_OFF + 0xc8u + 2u * 4u) == 812u);
        CHECK(agxw_g14_v27_2_boot_gpu_off(b, &off_res) == AGXW_G17_BOOT_OK);
        CHECK(env.pmgr_writes_w2_count == 3u && env.pmgr_writes_w2[2] == 0x108u);
        free(b);
        mock_env_free(&env);
    }
}

/* ============================================================================
 * 4. P0-31 E2E Tests: G15/G16 Fuse/Revision & Binned-SKU Matrix
 * ============================================================================ */

static void test_g15_g16_binned_and_revision_matrix(void)
{
    static const struct {
        const char *name;
        uint32_t chip_id;
        uint32_t is_g15c;
        uint32_t id_ver;
        uint32_t id_cnt1;
        uint32_t cm0;
        uint32_t cm1;
        int expect_rc;
        uint32_t expect_cores;
        uint64_t expect_mccs;
        uint32_t expect_slot3_len;
    } kCases[] = {
        /* T6030 M3 Pro: 18c B1, binned 14c B0 */
        {"T6030-18c-B1",   0x6030u, 2u, 0x07031100u, 0x00110209u, 0x0007fdffu, 0u,
         AGXW_G17_BOOT_OK, 18u, 0u, 0u},
        {"T6030-14c-B0",   0x6030u, 2u, 0x07031000u, 0x00110209u, 0x0006f5bdu, 0u,
         AGXW_G17_BOOT_OK, 14u, 0u, 0u},
        /* T6031 M3 Max: 40c B1 + alternate steppings B0 and C0 */
        {"T6031-40c-B1",   0x6031u, 1u, 0x07041100u, 0x0021040au, 0xffffffffu, 0xffu,
         AGXW_G17_BOOT_OK, 40u, 0xffu, 0xc0000u},
        {"T6031-40c-B0",   0x6031u, 1u, 0x07041000u, 0x0021040au, 0xffffffffu, 0xffu,
         AGXW_G17_BOOT_OK, 40u, 0xffu, 0xc0000u},
        {"T6031-40c-C0",   0x6031u, 1u, 0x07042000u, 0x0021040au, 0xffffffffu, 0xffu,
         AGXW_G17_BOOT_OK, 40u, 0xffu, 0xc0000u},
        /* T6034 binned 30-core M3 Max (6 MCCs = 0x3f, slot 3 = 0x90000): both 3x10 & 4x10 */
        {"T6034-30c-3x10", 0x6034u, 1u, 0x07041100u, 0x0021030au, 0x3fffffffu, 0u,
         AGXW_G17_BOOT_OK, 30u, 0x3fu, 0x90000u},
        {"T6034-30c-4x10", 0x6034u, 1u, 0x07041000u, 0x0021040au, 0x3fffffffu, 0u,
         AGXW_G17_BOOT_OK, 30u, 0x3fu, 0x90000u},
        /* T8122 M3: C0, alternate stepping B0, binned 8c */
        {"T8122-10c-C0",   0x8122u, 1u, 0x07022000u, 0x00010100u, 0x3ffu, 0u,
         AGXW_G17_BOOT_OK, 10u, 0u, 0x30000u},
        {"T8122-8c-B0",    0x8122u, 1u, 0x07021000u, 0x00010100u, 0x2feu, 0u,
         AGXW_G17_BOOT_OK, 8u, 0u, 0x30000u},
        /* T8132 M4: 10c B1, 8c binned mask B1, 8c id_cnt B0 */
        {"T8132-10c-B1",   0x8132u, 1u, 0x0a021100u, 0x0011010au, 0x3ffu, 0u,
         AGXW_G17_BOOT_OK, 10u, 0u, 0x30000u},
        {"T8132-8c-mask",  0x8132u, 1u, 0x0a021100u, 0x0011010au, 0x2feu, 0u,
         AGXW_G17_BOOT_OK, 8u, 0u, 0x30000u},
        {"T8132-8c-B0",    0x8132u, 1u, 0x0a021000u, 0x00110108u, 0xffu, 0u,
         AGXW_G17_BOOT_OK, 8u, 0u, 0x30000u},
        /* Negative identity rejections */
        {"T6031-bad-rev",  0x6031u, 1u, 0x0704ff00u, 0x0021040au, 0xffffffffu, 0xffu,
         AGXW_G17_BOOT_ERR_IDENTITY, 0u, 0u, 0u},
        {"T8132-straybit", 0x8132u, 1u, 0x0a021100u, 0x0011010au, 0x4ffu, 0u,
         AGXW_G17_BOOT_ERR_IDENTITY, 0u, 0u, 0u},
        {"T6034-zerocore", 0x6034u, 1u, 0x07041100u, 0x0021030au, 0u, 0u,
         AGXW_G17_BOOT_ERR_IDENTITY, 0u, 0u, 0u},
    };

    CHECK(agxw_g15_chip_lookup(0x6034u) != NULL);
    CHECK(agxw_g15_chip_lookup(0x6034u)->chip_id == 0x6034u);
    CHECK(agxw_g15_chip_lookup(0x6034u)->active_mccs == 0x3fu);
    CHECK(agxw_g15_chip_lookup(0x6031u)->active_mccs == 0xffu);

    for (size_t i = 0u; i < sizeof(kCases) / sizeof(kCases[0]); i++) {
        struct mock_gpu_env env;
        struct agxw_g17_boot *b = (struct agxw_g17_boot *)calloc(1u, sizeof(*b));
        struct agxw_g17_boot_ops ops;
        struct agxw_g17_boot_config cfg;
        int rc;
        CHECK(b != NULL);
        mock_env_init(&env, 1u);
        env.id_ver = kCases[i].id_ver;
        env.id_cnt1 = kCases[i].id_cnt1;
        env.cm0 = kCases[i].cm0;
        env.cm1 = kCases[i].cm1;
        fill_common_boot_cfg(&env, &ops, &cfg);
        cfg.is_g15c = kCases[i].is_g15c;
        cfg.chip_id = kCases[i].chip_id;
        env.boot = b;

        rc = agxw_g15_boot_run(b, &ops, &cfg);
        if (rc != kCases[i].expect_rc) {
            fprintf(stderr, "Case %s failed: got %d want %d (stage %u)\n",
                    kCases[i].name, rc, kCases[i].expect_rc, b->trace.failed_stage);
            exit(1);
        }
        if (kCases[i].expect_rc == AGXW_G17_BOOT_OK) {
            struct agxw_g15_boot_state *s = (struct agxw_g15_boot_state *)b->g15;
            const uint8_t *m = (const uint8_t *)s->init[AGXW_G15_ID_MAIN].buf.cpu;
            CHECK(b->trace.total_cores == kCases[i].expect_cores);
            if (kCases[i].expect_mccs != 0u) {
                CHECK(rd64_le(m, 0x10a8u) == kCases[i].expect_mccs);
                CHECK(rd32_le(m, 0x268cu) == kCases[i].expect_cores);
            }
            if (kCases[i].expect_slot3_len != 0u) {
                CHECK(rd32_le(m, 0x640u + 3u * 0x28u + 0x10u) == kCases[i].expect_slot3_len);
            }
        }
        free(b);
        mock_env_free(&env);
    }
}

/* ============================================================================
 * 5. G16X (T6040/T6041) Identity Gate & Full 11-SoC GET_PARAMS Matrix
 * ============================================================================ */

static void test_g16x_identity_and_params_matrix(void)
{
    /* G16X identity validation: reject bad stepping, zero cores, stray bits. */
    static const struct {
        uint32_t chip_id;
        uint32_t id_ver;
        uint32_t id_cnt1;
        uint32_t cm0;
        uint32_t cm1;
        int expect_identity_fail;
    } kG16x[] = {
        {0x6040u, 0x0a03ff00u, 0x0011020au, 0x000fffffu, 0u, 1}, /* invalid stepping */
        {0x6040u, 0x0a031100u, 0x0011020au, 0u,          0u, 1}, /* zero active cores */
        {0x6040u, 0x0a031100u, 0x0011020au, 0x001fffffu, 0u, 1}, /* stray bit 20 */
        {0x6041u, 0x0a041100u, 0x0011040au, 0xffffffffu, 0x1ffu, 1}, /* stray bit 40 */
        {0x6040u, 0x0a041100u, 0x0011040au, 0xffffffffu, 0xffu, 1},  /* chip_id mismatch */
    };
    for (size_t i = 0u; i < sizeof(kG16x) / sizeof(kG16x[0]); i++) {
        struct mock_gpu_env env;
        struct agxw_g17_boot *b = (struct agxw_g17_boot *)calloc(1u, sizeof(*b));
        struct agxw_g17_boot_ops ops;
        struct agxw_g17_boot_config cfg;
        int rc;
        CHECK(b != NULL);
        mock_env_init(&env, 1u);
        env.id_ver = kG16x[i].id_ver;
        env.id_cnt1 = kG16x[i].id_cnt1;
        env.cm0 = kG16x[i].cm0;
        env.cm1 = kG16x[i].cm1;
        fill_common_boot_cfg(&env, &ops, &cfg);
        cfg.is_g16x = 1u;
        cfg.chip_id = kG16x[i].chip_id;
        env.boot = b;

        rc = agxw_g16x_boot_run(b, &ops, &cfg);
        CHECK(kG16x[i].expect_identity_fail != 0);
        CHECK(rc == AGXW_G17_BOOT_ERR_IDENTITY);
        CHECK(b->trace.failed_stage == AGXW_G17_STAGE_IDENTITY);
        free(b);
        mock_env_free(&env);
    }

    /* Full 11-SoC GET_PARAMS verification (+ binned SKUs + T6032 refusal). */
    static const struct {
        uint32_t profile_id;
        uint32_t id_ver;
        uint32_t id_cnt1;
        uint32_t cm0;
        uint32_t cm1;
        uint32_t expect_gen;
        uint32_t expect_chip;
        uint32_t expect_clusters;
        uint32_t expect_cpc;
    } kParams[] = {
        {AGXW_PROFILE_J313,      0x04021000u, 0x00010108u, 0xffu,       0u,     13u, 0x8103u, 1u, 8u},
        {AGXW_PROFILE_T8112,     0x05021000u, 0x0001010au, 0x3ffu,      0u,     14u, 0x8112u, 1u, 10u},
        {AGXW_PROFILE_T6000_V27, 0x04031000u, 0x00010208u, 0xffffu,     0u,     13u, 0x6000u, 2u, 8u},
        {AGXW_PROFILE_T6020,     0x06031000u, 0x0001020au, 0x000fffffu, 0u,     14u, 0x6020u, 2u, 10u},
        {AGXW_PROFILE_J514S,     0x07031100u, 0x00110209u, 0x0006f5bdu, 0u,     15u, 0x6030u, 2u, 10u},
        {AGXW_PROFILE_J516C,     0x07041100u, 0x0021040au, 0xffffffffu, 0xffu,  15u, 0x6031u, 4u, 10u},
        {AGXW_PROFILE_J516C,     0x07041000u, 0x0021030au, 0x3fffffffu, 0u,     15u, 0x6031u, 3u, 10u},
        {AGXW_PROFILE_T8122,     0x07022000u, 0x00010100u, 0x3ffu,      0u,     15u, 0x8122u, 1u, 10u},
        {AGXW_PROFILE_T8132,     0x0a021100u, 0x0011010au, 0x3ffu,      0u,     16u, 0x8132u, 1u, 10u},
        {AGXW_PROFILE_T8132,     0x0a021000u, 0x00110108u, 0xffu,       0u,     16u, 0x8132u, 1u, 8u},
        {AGXW_PROFILE_T6040,     0x0a031100u, 0x0011020au, 0x0007f7feu, 0u,     16u, 0x6040u, 2u, 10u},
        {AGXW_PROFILE_T6041,     0x0a041100u, 0x0011040au, 0xffffffffu, 0xffu,  16u, 0x6041u, 4u, 10u},
    };
    for (size_t i = 0u; i < sizeof(kParams) / sizeof(kParams[0]); i++) {
        const struct agxw_hardware_profile *prof = agxw_profile_lookup(kParams[i].profile_id);
        struct agxw_g17_params_identity id;
        struct agxw_g17_params_global out;
        CHECK(prof != NULL);
        memset(&id, 0, sizeof(id));
        id.id_version = kParams[i].id_ver;
        id.id_counts_1 = kParams[i].id_cnt1;
        id.core_masks[0] = kParams[i].cm0;
        id.core_masks[1] = kParams[i].cm1;
        CHECK(agxw_g17_params_build(&id, prof, &out) == AGXW_G17_PARAMS_OK);
        CHECK(out.gpu_generation == kParams[i].expect_gen);
        CHECK(out.chip_id == kParams[i].expect_chip);
        CHECK(out.num_clusters_total == kParams[i].expect_clusters);
        CHECK(out.num_cores_per_cluster == kParams[i].expect_cpc);
    }

    /* T6032 M3 Ultra (family 0x07 variant 0x06) must stay refused cleanly. */
    {
        const struct agxw_hardware_profile *prof = agxw_profile_lookup(AGXW_PROFILE_J516C);
        struct agxw_g17_params_identity id = {0x07061100u, 0x0022040au, {0xffffffffu, 0xffu, 0u}};
        struct agxw_g17_params_global out;
        CHECK(agxw_g17_params_build(&id, prof, &out) == AGXW_G17_PARAMS_ERR_NODEV);
    }

    /* I1-I4: Zero-initialized identity before probe produces neutral branding
     * (never G14S/J414s), then populates cleanly from measured G17/G18 params. */
    {
        struct agxw_adapter_identity ident;
        wchar_t arch[AGXW_ARCH_NAME_CCH];
        wchar_t name[AGXW_ADAPTER_NAME_CCH];
        const struct agxw_hardware_profile *j813 = agxw_profile_lookup(AGXW_PROFILE_J813);
        struct agxw_g17_params_identity raw = {0x0b021000u, 0x0011010au, {0x3ffu, 0u, 0u}};
        struct agxw_g17_params_global params;

        memset(&ident, 0x5au, sizeof(ident));
        agxw_adapter_identity_init_unprobed(&ident);
        CHECK(ident.chip_id == 0u && ident.gpu_generation == 0u &&
              ident.gpu_variant == 0u && ident.gpu_revision == 0u &&
              ident.features == 0u && ident.params_blob_size == 0u);
        CHECK(agxw_gpu_architecture(&ident, arch) == 0);
        CHECK(arch[0] == L'A' && arch[1] == L'G' && arch[2] == L'X' && arch[3] == L'\0');
        agxw_adapter_name(&ident, name);
        CHECK(name[0] == L'A' && name[21] == L'\0'); /* "Apple Silicon AGX GPU" */

        CHECK(agxw_g17_params_build(&raw, j813, &params) == AGXW_G17_PARAMS_OK);
        agxw_g17_params_identity_fill(&params, &ident);
        CHECK(ident.magic == AGXW_ADAPTER_IDENTITY_MAGIC &&
              ident.version == AGXW_ADAPTER_IDENTITY_VERSION &&
              ident.struct_size == sizeof(ident) &&
              ident.contract_version == AGXW_CONTRACT_VERSION &&
              ident.chip_id == 0x8142u && ident.gpu_generation == 17u &&
              ident.gpu_variant == (uint32_t)'G' &&
              ident.params_blob_size == AGXW_PARAMS_GLOBAL_G17_SIZE);
        CHECK(agxw_gpu_architecture(&ident, arch) == 1);
        CHECK(arch[0] == L'G' && arch[1] == L'1' && arch[2] == L'7' &&
              arch[3] == L'G' && arch[4] == L'\0');
    }

    /* M1/M2: Profile-level post-office capability matches gpu_gen >= 18. */
    {
        CHECK(agxw_profile_uses_post_office(agxw_profile_lookup(AGXW_PROFILE_J804)) == 1);
        CHECK(agxw_profile_uses_post_office(agxw_profile_lookup(AGXW_PROFILE_J813)) == 0);
        CHECK(agxw_profile_uses_post_office(agxw_profile_lookup(AGXW_PROFILE_T6050_S)) == 0);
        CHECK(agxw_profile_uses_post_office(agxw_profile_lookup(AGXW_PROFILE_T6050_C)) == 0);
        CHECK(agxw_profile_uses_post_office(agxw_profile_lookup(AGXW_PROFILE_J516C)) == 0);
        CHECK(agxw_profile_uses_post_office(agxw_profile_lookup(AGXW_PROFILE_J313)) == 0);
        CHECK(agxw_profile_uses_post_office(NULL) == 0);
    }
}

int main(void)
{
    test_adt_gpu_opp_parser();
    test_g14_v27_2_multi_soc_opp_and_pmgr();
    test_g15_g16_binned_and_revision_matrix();
    test_g16x_identity_and_params_matrix();
    puts("agxw-multi-soc-boot: PASS (T8103, T8112, T6000, T6020, T6030, T6031, T6034, "
         "T8122, T8132 8c/10c, T6040, T6041)");
    return 0;
}
