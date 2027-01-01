/* SPDX-License-Identifier: MIT */
#include "../aic2_layout.h"
#include "../aic2_ipi.h"
#include "../aic2_platform.h"
#include "../aic2_runtime.h"

#include <assert.h>
#include <stdio.h>

static struct ntasi_aic2_layout j316s_layout(void)
{
    struct ntasi_aic2_csrt_v1 csrt = ntasi_aic2_t6000_j316s_fixture();
    struct ntasi_aic2_layout layout;

    assert(ntasi_aic2_layout_from_csrt(&csrt, &layout) == NTASI_AIC2_OK);
    return layout;
}

static void test_live_j316s_fixture(void)
{
    struct ntasi_aic2_layout layout = j316s_layout();
    uint64_t address;
    uint32_t bit;

    assert(layout.event_address == UINT64_C(0x28e10c000));
    assert(layout.global_config_address == UINT64_C(0x28e100014));
    assert(layout.sw_set_offset == UINT32_C(0x6000));
    assert(layout.sw_clear_offset == UINT32_C(0x6200));
    assert(layout.mask_set_offset == UINT32_C(0x6400));
    assert(layout.mask_clear_offset == UINT32_C(0x6600));
    assert(layout.hw_state_offset == UINT32_C(0x6800));
    assert(layout.computed_die_stride == UINT32_C(0x4a00));
    assert(layout.main_cpu_count == 10);

    assert(ntasi_aic2_bank_address(&layout, NTASI_AIC2_MASK_CLEAR, 1207,
                                   &address, &bit) == NTASI_AIC2_OK);
    assert(address == UINT64_C(0x28e106694));
    assert(bit == UINT32_C(0x00800000));
    assert(ntasi_aic2_bank_address(&layout, NTASI_AIC2_SW_CLEAR, 1207,
                                   &address, &bit) == NTASI_AIC2_OK);
    assert(address == UINT64_C(0x28e106294));
    assert(bit == UINT32_C(0x00800000));
    assert(ntasi_aic2_config_address(&layout, 1207, &address) ==
           NTASI_AIC2_OK);
    assert(address == UINT64_C(0x28e1032dc));
    assert(ntasi_aic2_enable_value(&layout, UINT32_C(0xe2000000)) ==
           UINT32_C(0xe2000001));
    assert(ntasi_aic2_validate_capabilities(
               &(struct ntasi_aic2_csrt_v1){
                   .nr_irq = 1806, .nr_die = 1, .max_irq = 4096, .max_die = 8,
               },
               UINT32_C(1806), UINT32_C(0x08001000)) == NTASI_AIC2_OK);
}

static void test_t6020_m2_pro_fixture(void)
{
    struct ntasi_aic2_csrt_v1 csrt = ntasi_aic2_t6020_m2_pro_fixture();
    struct ntasi_aic2_layout layout;

    assert(csrt.chip_id == UINT32_C(0x6020));
    assert(csrt.main_cpu_count == 12);
    assert(csrt.controller_base == UINT64_C(0x28e100000));
    assert(csrt.controller_size == UINT64_C(0xc000));
    assert(csrt.event_base == UINT64_C(0x28e10c000));
    assert(csrt.event_size == UINT64_C(0x1000));
    assert(csrt.event_offset == 0);
    assert(csrt.nr_irq == 1961);
    assert(ntasi_aic2_validate_capabilities(
               &csrt, UINT32_C(0x000807a9), UINT32_C(0x08001000)) ==
           NTASI_AIC2_OK);
    assert(ntasi_aic2_layout_from_csrt(&csrt, &layout) == NTASI_AIC2_OK);
    assert(layout.event_address == UINT64_C(0x28e10c000));
}

static void test_runtime(void)
{
    struct ntasi_aic2_layout layout = j316s_layout();
    struct ntasi_aic2_active_event active = {0};
    struct ntasi_aic2_begin_result begin;
    struct ntasi_aic2_eoi_operation eoi;

    assert(NTASI_AIC2_LINE_TIMER_PHYS == UINT32_C(0xfffff001));
    assert(NTASI_AIC2_LINE_TIMER_VIRT == UINT32_C(0xfffff002));
    assert(NTASI_AIC2_LINE_TIMER_SEC == UINT32_C(0xfffff003));
    assert(NTASI_AIC2_LINE_TIMER_HYP == UINT32_C(0xfffff004));
    assert(NTASI_AIC2_LINE_CPU_PMU_E == UINT32_C(0xfffff005));
    assert(NTASI_AIC2_LINE_CPU_PMU == UINT32_C(0xfffff006));
    assert(NTASI_AIC2_LINE_FAST_IPI == UINT32_C(0xfffff007));

    assert(ntasi_aic2_begin_event(&layout, UINT32_C(0x000104b7),
                                  &active, &begin) ==
           NTASI_AIC2_RUNTIME_OK);
    assert(begin.kind == NTASI_AIC2_BEGIN_LINE && begin.flat_irq == 1207);
    assert(ntasi_aic2_complete_event(&layout, &active, UINT32_C(0x000104b7),
                                     true, &eoi) ==
           NTASI_AIC2_RUNTIME_OK);
    assert(eoi.write_mask_clear);
    assert(eoi.address == UINT64_C(0x28e106694));
    assert(eoi.value == UINT32_C(0x00800000));

    assert(ntasi_aic2_begin_event(&layout, UINT32_C(0x00010025),
                                  &active, &begin) ==
           NTASI_AIC2_RUNTIME_OK);
    assert(ntasi_aic2_complete_event(&layout, &active, UINT32_C(0x00010024),
                                     true, &eoi) ==
           NTASI_AIC2_RUNTIME_ERR_ACTIVE);
    assert(active.valid);
    assert(ntasi_aic2_complete_event(&layout, &active, UINT32_C(0x00010025),
                                     true, &eoi) ==
           NTASI_AIC2_RUNTIME_OK);

    assert(ntasi_aic2_begin_event(&layout, UINT32_C(0x00010025),
                                  &active, &begin) ==
           NTASI_AIC2_RUNTIME_OK);
    assert(active.valid);
    assert(ntasi_aic2_begin_event(
               &layout, NTASI_AIC2_FIQ_GUEST_VIRT, &active, &begin) ==
           NTASI_AIC2_RUNTIME_OK);
    assert(begin.kind == NTASI_AIC2_BEGIN_LINE);
    assert(begin.flat_irq == NTASI_AIC2_LINE_TIMER_VIRT);
    assert(active.valid && active.raw_event == UINT32_C(0x00010025));
    assert(ntasi_aic2_complete_event(&layout, &active, UINT32_C(0x00010025),
                                     true, &eoi) ==
           NTASI_AIC2_RUNTIME_OK);

    assert(ntasi_aic2_begin_event(
               &layout, NTASI_AIC2_FIQ_GUEST_PHYS, &active, &begin) ==
           NTASI_AIC2_RUNTIME_OK);
    assert(begin.kind == NTASI_AIC2_BEGIN_LINE);
    assert(begin.flat_irq == NTASI_AIC2_LINE_TIMER_PHYS);
    assert(!active.valid);

    /* CPU-local FIQs can be polled repeatedly without an AIC EOI. */
    assert(ntasi_aic2_begin_event(
               &layout, NTASI_AIC2_FIQ_GUEST_VIRT, &active, &begin) ==
           NTASI_AIC2_RUNTIME_OK);
    assert(begin.kind == NTASI_AIC2_BEGIN_LINE);
    assert(begin.flat_irq == NTASI_AIC2_LINE_TIMER_VIRT);
    assert(!active.valid);

    assert(ntasi_aic2_begin_event(
               &layout,
               ((uint32_t)NTASI_AIC2_EVENT_TYPE_IPI << 16) |
                   NTASI_AIC2_IPI_REASON_OTHER,
               &active, &begin) == NTASI_AIC2_RUNTIME_OK);
    assert(begin.kind == NTASI_AIC2_BEGIN_IPI);
    assert(begin.flat_irq == NTASI_AIC2_LINE_FAST_IPI);

    assert(ntasi_aic2_begin_event(&layout, UINT32_C(6), &active, &begin) ==
           NTASI_AIC2_RUNTIME_ERR_EVENT);
}

static void test_fail_closed(void)
{
    struct ntasi_aic2_csrt_v1 csrt = ntasi_aic2_t6000_j316s_fixture();
    struct ntasi_aic2_layout layout;

    csrt.aic_version = 3;
    assert(ntasi_aic2_layout_from_csrt(&csrt, &layout) ==
           NTASI_AIC2_ERR_ABI);
    csrt = ntasi_aic2_t6000_j316s_fixture();
    csrt.irq_config_offset = UINT32_C(0x10000);
    assert(ntasi_aic2_layout_from_csrt(&csrt, &layout) ==
           NTASI_AIC2_ERR_ABI);
    csrt = ntasi_aic2_t6000_j316s_fixture();
    csrt.controller_size = UINT64_C(0x4000);
    assert(ntasi_aic2_layout_from_csrt(&csrt, &layout) ==
           NTASI_AIC2_ERR_LAYOUT);
    csrt = ntasi_aic2_t6000_j316s_fixture();
    assert(ntasi_aic2_validate_capabilities(
               &csrt, UINT32_C(1805), UINT32_C(0x08001000)) ==
           NTASI_AIC2_ERR_ABI);
}

static void test_fast_ipi_encoding(void)
{
    static const uint64_t j414s_mpidrs[] = {
        UINT64_C(0x00000), UINT64_C(0x00001), UINT64_C(0x00002),
        UINT64_C(0x00003), UINT64_C(0x10100), UINT64_C(0x10101),
        UINT64_C(0x10102), UINT64_C(0x10200), UINT64_C(0x10201),
        UINT64_C(0x10202),
    };
    struct ntasi_aic2_ipi_request request;
    size_t source;
    size_t target;

    assert(ntasi_aic2_build_fast_ipi(UINT64_C(0x10100),
                                     UINT64_C(0x10103), true,
                                     &request) == 0);
    assert(request.reg == NTASI_AIC2_IPI_LOCAL);
    assert(request.value == UINT64_C(3));

    assert(ntasi_aic2_build_fast_ipi(UINT64_C(0x00001),
                                     UINT64_C(0x10202), true,
                                     &request) == 0);
    assert(request.reg == NTASI_AIC2_IPI_GLOBAL);
    assert(request.value == UINT64_C(0x00020002));
    assert(NTASI_AIC2_FAST_IPI_PENDING == UINT64_C(1));

    /*
     * J414s has sparse logical CPU indices but only Aff0/Aff1 participate in
     * Apple's AIC2 Fast-IPI request encoding.  Exercise every source/target
     * pair so a future change cannot accidentally use the Windows logical
     * index as the RR value or derive a target from AIC2 IRQ_CFG metadata.
     */
    for (source = 0; source < sizeof(j414s_mpidrs) / sizeof(j414s_mpidrs[0]);
         ++source) {
        for (target = 0;
             target < sizeof(j414s_mpidrs) / sizeof(j414s_mpidrs[0]);
             ++target) {
            uint64_t source_cluster = (j414s_mpidrs[source] >> 8) & 0xff;
            uint64_t target_cluster = (j414s_mpidrs[target] >> 8) & 0xff;
            uint64_t expected = (j414s_mpidrs[target] & 0xff) |
                                (target_cluster << 16);

            assert(ntasi_aic2_build_fast_ipi(
                       j414s_mpidrs[source], j414s_mpidrs[target], true,
                       &request) == 0);
            if (source_cluster == target_cluster) {
                assert(request.reg == NTASI_AIC2_IPI_LOCAL);
                assert(request.value == (j414s_mpidrs[target] & 0xff));
            } else {
                assert(request.reg == NTASI_AIC2_IPI_GLOBAL);
                assert(request.value == expected);
            }

            /* The explicit global form remains target-correct intra-cluster. */
            assert(ntasi_aic2_build_fast_ipi(
                       j414s_mpidrs[source], j414s_mpidrs[target], false,
                       &request) == 0);
            assert(request.reg == NTASI_AIC2_IPI_GLOBAL);
            assert(request.value == expected);
        }
    }
    assert(ntasi_aic2_build_fast_ipi(0, 0, true, NULL) != 0);
}

static void test_dual_die_ultra_fast_ipi_and_die1_irqs(void)
{
    /* Real M2 Ultra (T6022) dual-die MPIDRs from Linux t6022.dtsi:
     * Die 0: E 0x00000..3, P0 0x10100..3, P1 0x10200..3
     * Die 1: E 0x00800..3, P2 0x10900..3, P3 0x10a00..3 */
    static const uint64_t t6022_mpidrs[] = {
        UINT64_C(0x00000), UINT64_C(0x00003),
        UINT64_C(0x10100), UINT64_C(0x10103),
        UINT64_C(0x10200), UINT64_C(0x10203),
        UINT64_C(0x00800), UINT64_C(0x00803),
        UINT64_C(0x10900), UINT64_C(0x10903),
        UINT64_C(0x10a00), UINT64_C(0x10a03),
    };
    struct ntasi_aic2_ipi_request request;
    struct ntasi_aic2_csrt_v1 csrt;
    struct ntasi_aic2_layout layout;
    struct ntasi_aic2_active_event active = {0};
    struct ntasi_aic2_begin_result begin;
    struct ntasi_aic2_eoi_operation eoi;
    uint64_t die0_addr, die1_addr;
    uint32_t die0_bit, die1_bit;
    size_t s, t;

    /* Exhaustive cross-die / cross-class Fast-IPI routing check. */
    for (s = 0; s < sizeof(t6022_mpidrs) / sizeof(t6022_mpidrs[0]); ++s) {
        for (t = 0; t < sizeof(t6022_mpidrs) / sizeof(t6022_mpidrs[0]); ++t) {
            uint64_t s_aff2 = (t6022_mpidrs[s] >> 16) & 0xff;
            uint64_t t_aff2 = (t6022_mpidrs[t] >> 16) & 0xff;
            uint64_t s_aff1 = (t6022_mpidrs[s] >> 8) & 0xff;
            uint64_t t_aff1 = (t6022_mpidrs[t] >> 8) & 0xff;
            uint64_t t_aff0 = t6022_mpidrs[t] & 0xff;

            assert(ntasi_aic2_build_fast_ipi(
                       t6022_mpidrs[s], t6022_mpidrs[t], true,
                       &request) == 0);
            if (s_aff2 == t_aff2 && s_aff1 == t_aff1) {
                assert(request.reg == NTASI_AIC2_IPI_LOCAL);
                assert(request.value == t_aff0);
            } else {
                assert(request.reg == NTASI_AIC2_IPI_GLOBAL);
                assert(request.value == (t_aff0 | (t_aff1 << 16)));
                /* IPI_RR_TYPE[29:28] must remain 0 (IMMEDIATE). */
                assert((request.value & (UINT64_C(3) << 28)) == 0);
            }
        }
    }

    /* Synthetic differing Aff2 with identical Aff1 must NOT take LOCAL. */
    assert(ntasi_aic2_build_fast_ipi(UINT64_C(0x00001), UINT64_C(0x10001),
                                     true, &request) == 0);
    assert(request.reg == NTASI_AIC2_IPI_GLOBAL);
    assert(request.value == UINT64_C(0x00000001));

    /* Differing Aff3 with identical Aff2/Aff1 must NOT take LOCAL. */
    assert(ntasi_aic2_build_fast_ipi(UINT64_C(0x0000000000010101),
                                     UINT64_C(0x0000000100010101),
                                     true, &request) == 0);
    assert(request.reg == NTASI_AIC2_IPI_GLOBAL);
    assert(request.value == UINT64_C(0x00010001));

    /* T6002 & T6022 dual-die CSRT layout, Die-1 bank stride, and MSI gates. */
    csrt = ntasi_aic2_t6002_m1_ultra_fixture();
    assert(ntasi_aic2_is_t6000_msi_profile(
        csrt.aic_version, csrt.chip_id, csrt.nr_irq));
    assert(ntasi_aic2_layout_from_csrt(&csrt, &layout) == NTASI_AIC2_OK);
    assert(layout.nr_die == 2 && layout.main_cpu_count == 20);

    csrt = ntasi_aic2_t6022_m2_ultra_fixture();
    assert(ntasi_aic2_is_t6022_msi_profile(
        csrt.aic_version, csrt.chip_id, csrt.nr_irq));
    assert(ntasi_aic2_validate_capabilities(
               &csrt, UINT32_C(0x010807a9), UINT32_C(0x08001000)) ==
           NTASI_AIC2_OK);
    assert(ntasi_aic2_layout_from_csrt(&csrt, &layout) == NTASI_AIC2_OK);
    assert(layout.nr_die == 2 && layout.main_cpu_count == 24);

    assert(ntasi_aic2_bank_address(&layout, NTASI_AIC2_MASK_CLEAR, 1207,
                                   &die0_addr, &die0_bit) == NTASI_AIC2_OK);
    assert(ntasi_aic2_bank_address(&layout, NTASI_AIC2_MASK_CLEAR, 4096 + 1207,
                                   &die1_addr, &die1_bit) == NTASI_AIC2_OK);
    assert(die1_addr == die0_addr + layout.intmaskclear_stride);
    assert(die1_bit == die0_bit);

    /* Die-1 hardware event decode -> flat IRQ (max_irq + irq) -> EOI unmask. */
    assert(ntasi_aic2_begin_event(&layout, UINT32_C(0x010104b7),
                                  &active, &begin) == NTASI_AIC2_RUNTIME_OK);
    assert(begin.kind == NTASI_AIC2_BEGIN_LINE);
    assert(begin.flat_irq == 4096u + 1207u);
    assert(ntasi_aic2_complete_event(&layout, &active, UINT32_C(0x010104b7),
                                     true, &eoi) == NTASI_AIC2_RUNTIME_OK);
    assert(eoi.write_mask_clear && eoi.address == die1_addr &&
           eoi.value == die1_bit);

    /* Fail closed when controller_size only fits Die 0 on a dual-die CSRT. */
    csrt.controller_size = UINT64_C(0x7000);
    assert(ntasi_aic2_layout_from_csrt(&csrt, &layout) ==
           NTASI_AIC2_ERR_LAYOUT);
}

int main(void)
{
    test_live_j316s_fixture();
    test_t6020_m2_pro_fixture();
    test_runtime();
    test_fail_closed();
    test_fast_ipi_encoding();
    test_dual_die_ultra_fast_ipi_and_die1_irqs();
    puts("aic2-core: j316s + T6020 + Ultra dual-die layout/runtime contracts passed");
    return 0;
}
