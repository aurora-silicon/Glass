/* SPDX-License-Identifier: MIT */
#include "../aic3_layout.h"
#include "../aic3_platform.h"

#include <assert.h>
#include <stdio.h>

static void test_t6050_layout(void)
{
    struct ntasi_aic3_csrt_v1 csrt = ntasi_aic3_t6050_fixture();
    struct ntasi_aic3_layout layout;

    assert(ntasi_aic3_layout_from_csrt(&csrt, &layout) == NTASI_AIC3_OK);
    assert(layout.config_offset == UINT32_C(0x10000));
    assert(layout.sw_set_offset == UINT32_C(0x14000));
    assert(layout.sw_clear_offset == UINT32_C(0x14200));
    assert(layout.mask_set_offset == UINT32_C(0x14400));
    assert(layout.mask_clear_offset == UINT32_C(0x14600));
    assert(layout.hw_state_offset == UINT32_C(0x14800));
    assert(layout.computed_die_stride == UINT32_C(0x4a00));
    assert(layout.event_address == UINT64_C(0x280440000));
}

static void test_irq_702_mask_clear(void)
{
    struct ntasi_aic3_csrt_v1 csrt = ntasi_aic3_t6050_fixture();
    struct ntasi_aic3_layout layout;
    uint64_t address;
    uint32_t bit;

    assert(ntasi_aic3_layout_from_csrt(&csrt, &layout) == NTASI_AIC3_OK);
    assert(ntasi_aic3_bank_address(&layout, NTASI_AIC3_MASK_CLEAR, 702,
                                   &address, &bit) == NTASI_AIC3_OK);
    assert(address == UINT64_C(0x280414654));
    assert(bit == UINT32_C(0x40000000));
}

static void test_ranges_and_event(void)
{
    struct ntasi_aic3_csrt_v1 csrt = ntasi_aic3_t6050_fixture();
    struct ntasi_aic3_layout layout;
    struct ntasi_aic3_event event;
    uint64_t address;
    uint32_t bit;
    uint32_t die;
    uint32_t irq;

    assert(ntasi_aic3_layout_from_csrt(&csrt, &layout) == NTASI_AIC3_OK);
    assert(ntasi_aic3_decode_irq(&layout, 3103, &die, &irq) == NTASI_AIC3_OK);
    assert(die == 0 && irq == 3103);
    assert(ntasi_aic3_decode_irq(&layout, 3104, &die, &irq) == NTASI_AIC3_ERR_RANGE);
    assert(ntasi_aic3_decode_irq(&layout, 4096, &die, &irq) == NTASI_AIC3_ERR_RANGE);
    assert(ntasi_aic3_bank_address(&layout, NTASI_AIC3_MASK_SET, 3103,
                                   &address, &bit) == NTASI_AIC3_OK);
    assert(bit == UINT32_C(0x80000000));

    event = ntasi_aic3_decode_event(UINT32_C(0x020102be));
    assert(event.die == 2);
    assert(event.type == NTASI_AIC3_EVENT_TYPE_HW);
    assert(event.irq == 702);
}

static void test_rejects_bad_contracts(void)
{
    struct ntasi_aic3_csrt_v1 csrt = ntasi_aic3_t6050_fixture();
    struct ntasi_aic3_layout layout;

    csrt.signature = 0;
    assert(ntasi_aic3_layout_from_csrt(&csrt, &layout) == NTASI_AIC3_ERR_ABI);

    csrt = ntasi_aic3_t6050_fixture();
    csrt.nr_irq = csrt.max_irq + 1;
    assert(ntasi_aic3_layout_from_csrt(&csrt, &layout) == NTASI_AIC3_ERR_RANGE);

    csrt = ntasi_aic3_t6050_fixture();
    csrt.intmaskset_stride = UINT32_C(0x4800);
    assert(ntasi_aic3_layout_from_csrt(&csrt, &layout) == NTASI_AIC3_ERR_LAYOUT);
}

/*
 * T8142 / J813.  Asserts the values m1n1 measures on the live machine, so that
 * if anyone "tidies" the fixture the divergence from hardware is caught here
 * rather than as a silent registration failure at boot.
 */
static void test_t8142_layout(void)
{
    struct ntasi_aic3_csrt_v1 csrt = ntasi_aic3_t8142_fixture();
    struct ntasi_aic3_layout layout;

    assert(ntasi_aic3_layout_from_csrt(&csrt, &layout) == NTASI_AIC3_OK);
    assert(layout.controller_base == UINT64_C(0x381000000));
    assert(layout.config_offset == UINT32_C(0x10000));
    /* EVENT is controller_base + the ADT's aic-iack-offset of 0x40000. */
    assert(layout.event_address == UINT64_C(0x381040000));
    assert(layout.nr_irq == 2400);
    assert(layout.max_irq == 4096);
    assert(layout.nr_die == 1);
    assert(layout.max_die == 2);

    /*
     * The driver derives 0x4a00 (config 4096*4 = 0x4000, plus five bitmaps of
     * (4096>>5)*4 = 0x200) and the ADT publishes 0x4a00, so the two agree and
     * the strides are not load-bearing on this part.
     *
     * They do NOT agree inside m1n1: aic23_init()'s own fallback computes
     * 0x4800 and is overridden by the ADT.  That is an m1n1-side detail --
     * do not carry the 0x4800 figure across into anything driver-side.
     */
    assert(layout.computed_die_stride == UINT32_C(0x4a00));
    assert(layout.extintrcfg_stride == UINT32_C(0x4a00));
    assert(layout.intmaskset_stride == UINT32_C(0x4a00));
    assert(layout.intmaskclear_stride == UINT32_C(0x4a00));

    /*
     * reserved[0] carries the CPU count on AIC3 -- there is no
     * main_cpu_count field.  from_aic3() rejects zero, so a fixture that
     * forgets this fails registration with no diagnostic.
     */
    assert(csrt.reserved[0] == 10);

    /* m1n1 reserves [2352, 2400) for its own timer SW IRQs (hv_exc.c:94). */
    assert(layout.nr_irq - (2 * 24) == 2352);
}

static void test_t6032_dual_die_ultra_layout(void)
{
    struct ntasi_aic3_csrt_v1 csrt = ntasi_aic3_t6032_fixture();
    struct ntasi_aic3_layout layout;
    uint64_t die0_addr, die1_addr;
    uint32_t die0_bit, die1_bit;
    uint32_t die, irq;

    assert(ntasi_aic3_is_t6032_msi_profile(
        csrt.aic_version, csrt.chip_id, csrt.nr_irq));
    assert(ntasi_aic3_layout_from_csrt(&csrt, &layout) == NTASI_AIC3_OK);
    assert(layout.nr_die == 2 && layout.max_die == 2);
    assert(layout.nr_irq == 2528 && layout.max_irq == 4096);
    assert(csrt.reserved[0] == 32);

    /* Die-1 flat IRQ decoding and gap enforcement. */
    assert(ntasi_aic3_decode_irq(&layout, 4096u + 702u, &die, &irq) ==
           NTASI_AIC3_OK);
    assert(die == 1 && irq == 702u);
    assert(ntasi_aic3_decode_irq(&layout, 2528u, &die, &irq) ==
           NTASI_AIC3_ERR_RANGE);
    assert(ntasi_aic3_decode_irq(&layout, 4096u + 2528u, &die, &irq) ==
           NTASI_AIC3_ERR_RANGE);

    /* Die-1 bank and config addresses advance by the exact die stride. */
    assert(ntasi_aic3_bank_address(&layout, NTASI_AIC3_MASK_SET, 702u,
                                   &die0_addr, &die0_bit) == NTASI_AIC3_OK);
    assert(ntasi_aic3_bank_address(&layout, NTASI_AIC3_MASK_SET, 4096u + 702u,
                                   &die1_addr, &die1_bit) == NTASI_AIC3_OK);
    assert(die1_addr == die0_addr + layout.intmaskset_stride);
    assert(die1_bit == die0_bit);

    assert(ntasi_aic3_config_address(&layout, 702u, &die0_addr) ==
           NTASI_AIC3_OK);
    assert(ntasi_aic3_config_address(&layout, 4096u + 702u, &die1_addr) ==
           NTASI_AIC3_OK);
    assert(die1_addr == die0_addr + layout.extintrcfg_stride);

    /* Fail closed if controller_size only covers Die 0 on a dual-die CSRT. */
    csrt.controller_size = UINT64_C(0x15000);
    assert(ntasi_aic3_layout_from_csrt(&csrt, &layout) ==
           NTASI_AIC3_ERR_LAYOUT);
}

int main(void)
{
    test_t6050_layout();
    test_t8142_layout();
    test_t6032_dual_die_ultra_layout();
    test_irq_702_mask_clear();
    test_ranges_and_event();
    test_rejects_bad_contracts();
    puts("aic3-core: all tests passed");
    return 0;
}
