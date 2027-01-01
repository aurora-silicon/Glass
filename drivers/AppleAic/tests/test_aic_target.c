/* SPDX-License-Identifier: MIT */
#include "../aic_target.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>

static void expect_target(uint32_t type, uint32_t value0, uint32_t value1,
                          uint64_t present, uint32_t current, uint32_t count,
                          uint32_t expected)
{
    uint32_t target = UINT32_MAX;

    assert(ntasi_aic_target_resolve_single(type, value0, value1, present,
                                           current, count, &target) ==
           NTASI_AIC_TARGET_OK);
    assert(target == expected);
}

static void test_line_state_admission(void)
{
    /*
     * The 0xA0 INTERNAL_POWER_ERROR rule.
     *
     * AppleAicSetLineState's answer here becomes an NTSTATUS, and a negative
     * one is UNRECOVERABLE when the caller is KiIntSteerSetDestination (RVA
     * 0x294808 on the pinned 26200.8037 kernel): 0x29485c `tbnz w0,#31`
     * bugchecks 0xA0 with Arg2 0x102 and Arg4 0xC00000BB.  A
     * `pnputil /restart-device` on ACPI\NTAS0011\0 produced exactly that on
     * 2026-08-01.  So these assertions are load-bearing, not cosmetic.
     */

    /* What ACPI-described Apple device lines actually look like: accepted
     * before this rule existed and still accepted, byte-identically. */
    assert(ntasi_aic_line_state_is_expressible(
        NTASI_AIC_TRIGGER_LEVEL_SENSITIVE, NTASI_AIC_POLARITY_ACTIVE_HIGH,
        0, 1) == 1);
    assert(ntasi_aic_line_state_is_expressible(
        NTASI_AIC_TRIGGER_LATCHED, NTASI_AIC_POLARITY_ACTIVE_HIGH,
        0, 1) == 1);

    /* THE REGRESSION.  The HAL's destination-change worker (RVA 0x47e208)
     * rebuilds a 0x38-byte INTERRUPT_LINE_STATE from its own per-line cache
     * rather than from the ACPI descriptor, so a re-target can arrive with an
     * unspecified polarity.  The old gate answered STATUS_NOT_SUPPORTED and
     * killed the machine.  UNKNOWN is the absence of a request; ACTIVE_HIGH is
     * the only polarity AICv2 has. */
    assert(ntasi_aic_line_state_is_expressible(
        NTASI_AIC_TRIGGER_LEVEL_SENSITIVE, NTASI_AIC_POLARITY_UNKNOWN,
        0, 1) == 1);
    assert(ntasi_aic_line_state_is_expressible(
        NTASI_AIC_TRIGGER_LATCHED, NTASI_AIC_POLARITY_UNKNOWN, 0, 1) == 1);

    /* A DISABLE programs MASK_SET and nothing else.  Refusing one can only
     * strand a line, so every shape of disable is expressible -- including the
     * ones an enable would legitimately refuse. */
    assert(ntasi_aic_line_state_is_expressible(
        NTASI_AIC_TRIGGER_LEVEL_SENSITIVE, NTASI_AIC_POLARITY_ACTIVE_LOW,
        0, 0) == 1);
    assert(ntasi_aic_line_state_is_expressible(
        NTASI_AIC_TRIGGER_LATCHED, NTASI_AIC_POLARITY_ACTIVE_BOTH, 1, 0) == 1);
    assert(ntasi_aic_line_state_is_expressible(99, 99, 1, 0) == 1);

    /* STILL REFUSED, because AIC cannot do them and pretending would send an
     * interrupt nowhere.  This is the half of the contract that keeps the fix
     * honest rather than a blanket "return success". */
    assert(ntasi_aic_line_state_is_expressible(
        NTASI_AIC_TRIGGER_LEVEL_SENSITIVE, NTASI_AIC_POLARITY_ACTIVE_LOW,
        0, 1) == 0);
    assert(ntasi_aic_line_state_is_expressible(
        NTASI_AIC_TRIGGER_LATCHED, NTASI_AIC_POLARITY_ACTIVE_LOW, 0, 1) == 0);
    assert(ntasi_aic_line_state_is_expressible(
        NTASI_AIC_TRIGGER_LEVEL_SENSITIVE, NTASI_AIC_POLARITY_ACTIVE_BOTH,
        0, 1) == 0);
    /* Both-edge emulation is a software contract this driver does not offer,
     * even when the polarity itself would have been fine. */
    assert(ntasi_aic_line_state_is_expressible(
        NTASI_AIC_TRIGGER_LEVEL_SENSITIVE, NTASI_AIC_POLARITY_ACTIVE_HIGH,
        1, 1) == 0);
    /* An out-of-range trigger mode is a malformed request, not a new one. */
    assert(ntasi_aic_line_state_is_expressible(
        2, NTASI_AIC_POLARITY_ACTIVE_HIGH, 0, 1) == 0);

    /* The new rule is a strict SUPERSET of the old one: nothing that booted
     * before can be refused now.  Exhaustive over the whole 4x4x2 space. */
    {
        uint32_t trigger;
        uint32_t polarity;
        int both;

        for (trigger = 0; trigger < 4; ++trigger)
            for (polarity = 0; polarity < 4; ++polarity)
                for (both = 0; both < 2; ++both) {
                    int old_rule =
                        (trigger == NTASI_AIC_TRIGGER_LEVEL_SENSITIVE ||
                         trigger == NTASI_AIC_TRIGGER_LATCHED) &&
                        polarity == NTASI_AIC_POLARITY_ACTIVE_HIGH;
                    int enabled;

                    for (enabled = 0; enabled < 2; ++enabled) {
                        int now = ntasi_aic_line_state_is_expressible(
                            trigger, polarity, both, enabled);

                        if (old_rule && both == 0)
                            assert(now == 1);
                        if (now == 0)
                            assert(enabled == 1);
                    }
                }
    }

    puts("aic_target: AICv2 line-state admission (0xA0 steering rule) passed");
}

static void test_dual_die_ultra_and_64cpu_masks(void)
{
    uint64_t ultra_mpidrs[64];
    uint64_t mask = 0;
    uint32_t target = UINT32_MAX;
    uint32_t cpu;

    /*
     * Build a 64-CPU dual-die topology (8 clusters x 8 cores; die 0 uses
     * Aff1 0x00..0x03, die 1 uses Aff1 0x08..0x0b; clusters 0 and 4 are
     * E-cores with Aff2=0, remaining clusters are P-cores with Aff2=1).
     */
    for (cpu = 0; cpu < 64; ++cpu) {
        uint64_t die = cpu / 32u;
        uint64_t cluster_in_die = (cpu % 32u) / 8u;
        uint64_t core = cpu % 8u;
        uint64_t aff1 = (die << 3) | cluster_in_die;
        uint64_t aff2 = cluster_in_die == 0 ? 0 : 1;

        ultra_mpidrs[cpu] = (aff2 << 16) | (aff1 << 8) | core;
    }

    /* Resolve Die-1 P-cluster (CPUs 40..47 -> bits 40..47 in 64-bit mask). */
    assert(ntasi_aic_target_resolve_mask(
               NTASI_AIC_TARGET_LOGICAL_CLUSTERED, UINT32_C(0x1090),
               UINT32_C(0xff), ultra_mpidrs, UINT64_MAX, 0, 64, &mask) ==
           NTASI_AIC_TARGET_OK);
    assert(mask == (UINT64_C(0xff) << 40));

    /* Resolve highest CPU (CPU 63 -> MPIDR 0x10b07) by physical MPIDR. */
    assert(ntasi_aic_target_resolve_mask(
               NTASI_AIC_TARGET_PHYSICAL, UINT32_C(0x10b07), 0,
               ultra_mpidrs, UINT64_MAX, 0, 64, &mask) == NTASI_AIC_TARGET_OK);
    assert(mask == (UINT64_C(1) << 63));

    /* ALL_INCLUDING_SELF & ALL_EXCLUDING_SELF preserve all 64 bits. */
    assert(ntasi_aic_target_resolve_mask(
               NTASI_AIC_TARGET_ALL_INCLUDING_SELF, 0, 0, ultra_mpidrs,
               UINT64_MAX, 63, 64, &mask) == NTASI_AIC_TARGET_OK);
    assert(mask == UINT64_MAX);
    assert(ntasi_aic_target_resolve_mask(
               NTASI_AIC_TARGET_ALL_EXCLUDING_SELF, 0, 0, ultra_mpidrs,
               UINT64_MAX, 63, 64, &mask) == NTASI_AIC_TARGET_OK);
    assert(mask == ~(UINT64_C(1) << 63));

    /* Forwarding from Die-0 CPU 0 to Die-1 CPU 63 works above bit 31. */
    assert(ntasi_aic_forward_select(UINT64_C(1) << 63, UINT64_MAX, 0,
                                    &target) == NTASI_AIC_FORWARD_REMOTE);
    assert(target == 63);
    assert(ntasi_aic_forward_select(UINT64_C(1) << 63, UINT64_MAX, 63,
                                    &target) == NTASI_AIC_FORWARD_LOCAL);

    /* Reject >64 processor_count fail-closed. */
    assert(ntasi_aic_target_resolve_mask(
               NTASI_AIC_TARGET_SELF_ONLY, 0, 0, ultra_mpidrs,
               UINT64_MAX, 0, 65, &mask) == NTASI_AIC_TARGET_ERR_ARGUMENT);

    puts("aic_target: dual-die Ultra and 64-CPU mask contracts passed");
}

int main(void)
{
    uint32_t target = UINT32_MAX;
    uint64_t mask = 0;
    const uint64_t j414s_mpidrs[10] = {
        UINT64_C(0x00000), UINT64_C(0x00001), UINT64_C(0x00002),
        UINT64_C(0x00003), UINT64_C(0x10100), UINT64_C(0x10101),
        UINT64_C(0x10102), UINT64_C(0x10200), UINT64_C(0x10201),
        UINT64_C(0x10202),
    };

    expect_target(NTASI_AIC_TARGET_PHYSICAL, 3, 0, 0xf, 0, 4, 3);
    expect_target(NTASI_AIC_TARGET_SELF_ONLY, 0, 0, 0xf, 2, 4, 2);
    expect_target(NTASI_AIC_TARGET_INVALID, 0, 0, 0xf, 1, 4, 1);
    expect_target(NTASI_AIC_TARGET_ALL_INCLUDING_SELF, 0, 0, 0xb, 3, 4, 3);
    expect_target(NTASI_AIC_TARGET_ALL_EXCLUDING_SELF, 0, 0, 0xf, 0, 4, 1);
    expect_target(NTASI_AIC_TARGET_LOGICAL_FLAT, 0xc, 0, 0xf, 0, 4, 2);
    /* Exact state observed for Windows' QEMU NVMe GSI/AIC line 37. */
    expect_target(NTASI_AIC_TARGET_LOGICAL_CLUSTERED, 0, 1, 0xf, 3, 4, 0);
    expect_target(NTASI_AIC_TARGET_LOGICAL_CLUSTERED, 0, 8, 0xf, 0, 4, 3);

    assert(ntasi_aic_target_resolve_single(
               NTASI_AIC_TARGET_PHYSICAL, 4, 0, 0xf, 0, 4, &target) ==
           NTASI_AIC_TARGET_ERR_EMPTY);
    assert(ntasi_aic_target_resolve_single(
               NTASI_AIC_TARGET_LOGICAL_FLAT, 8, 0, 3, 0, 4, &target) ==
           NTASI_AIC_TARGET_ERR_EMPTY);
    assert(ntasi_aic_target_resolve_single(
               NTASI_AIC_TARGET_LOGICAL_CLUSTERED, 1, 1, 0xf, 0, 4,
               &target) == NTASI_AIC_TARGET_ERR_UNSUPPORTED);
    assert(ntasi_aic_target_resolve_single(
               NTASI_AIC_TARGET_HYPERVISOR, 0, 0, 0xf, 0, 4, &target) ==
           NTASI_AIC_TARGET_ERR_UNSUPPORTED);
    assert(ntasi_aic_target_resolve_single(
               NTASI_AIC_TARGET_PHYSICAL, 0, 0, 1, 0, 0, &target) ==
           NTASI_AIC_TARGET_ERR_ARGUMENT);
    assert(ntasi_aic_target_resolve_single(
               NTASI_AIC_TARGET_PHYSICAL, 0, 0, 1, 0, 1, NULL) ==
           NTASI_AIC_TARGET_ERR_ARGUMENT);

    /* Exact three-cluster target corpus captured on live J414s hardware. */
    assert(ntasi_aic_compact_mpidr(UINT64_C(0x10102)) == UINT32_C(0x10102));
    assert(ntasi_aic_target_resolve_cluster_mpidr(
               j414s_mpidrs, UINT32_C(0x3ff), 10, UINT32_C(0x0),
               UINT32_C(0xf), &mask) == NTASI_AIC_TARGET_OK);
    assert(mask == UINT32_C(0x00f));
    assert(ntasi_aic_target_resolve_cluster_mpidr(
               j414s_mpidrs, UINT32_C(0x3ff), 10, UINT32_C(0x1010),
               UINT32_C(0x7), &mask) == NTASI_AIC_TARGET_OK);
    assert(mask == UINT32_C(0x070));
    assert(ntasi_aic_target_resolve_cluster_mpidr(
               j414s_mpidrs, UINT32_C(0x3ff), 10, UINT32_C(0x1020),
               UINT32_C(0x7), &mask) == NTASI_AIC_TARGET_OK);
    assert(mask == UINT32_C(0x380));
    assert(ntasi_aic_target_resolve_physical_mpidr(
               j414s_mpidrs, UINT32_C(0x3ff), 10, UINT32_C(0x10202),
               &target) == NTASI_AIC_TARGET_OK);
    assert(target == 9);

    /*
     * Admissible-delivery-set contract (AIC2/AIC3 have no per-IRQ target
     * register, so the accept path needs the whole set, not one CPU).
     *
     * The two cluster cases below are the exact masks Windows 26200.8037
     * requested on hardware for the J414s xHCI controllers: GSIV 37 connected
     * with 0xf (the four E-cores) and GSIV 39 with 0x70 (P-cluster 0x101).
     */
    assert(ntasi_aic_target_resolve_mask(
               NTASI_AIC_TARGET_LOGICAL_CLUSTERED, UINT32_C(0x0),
               UINT32_C(0xf), j414s_mpidrs, UINT32_C(0x3ff), 0, 10,
               &mask) == NTASI_AIC_TARGET_OK);
    assert(mask == UINT32_C(0x00f));
    assert(ntasi_aic_target_resolve_mask(
               NTASI_AIC_TARGET_LOGICAL_CLUSTERED, UINT32_C(0x1010),
               UINT32_C(0x7), j414s_mpidrs, UINT32_C(0x3ff), 0, 10,
               &mask) == NTASI_AIC_TARGET_OK);
    assert(mask == UINT32_C(0x070));
    /* PhysicalTarget is a compact MPIDR, never a flat logical index. */
    assert(ntasi_aic_target_resolve_mask(
               NTASI_AIC_TARGET_PHYSICAL, UINT32_C(0x10202), 0,
               j414s_mpidrs, UINT32_C(0x3ff), 0, 10, &mask) ==
           NTASI_AIC_TARGET_OK);
    assert(mask == (UINT32_C(1) << 9));
    assert(ntasi_aic_target_resolve_mask(
               NTASI_AIC_TARGET_ALL_INCLUDING_SELF, 0, 0, j414s_mpidrs,
               UINT32_C(0x3ff), 0, 10, &mask) == NTASI_AIC_TARGET_OK);
    assert(mask == UINT32_C(0x3ff));
    assert(ntasi_aic_target_resolve_mask(
               NTASI_AIC_TARGET_ALL_EXCLUDING_SELF, 0, 0, j414s_mpidrs,
               UINT32_C(0x3ff), 4, 10, &mask) == NTASI_AIC_TARGET_OK);
    assert(mask == UINT32_C(0x3ef));
    assert(ntasi_aic_target_resolve_mask(
               NTASI_AIC_TARGET_SELF_ONLY, 0, 0, j414s_mpidrs,
               UINT32_C(0x3ff), 7, 10, &mask) == NTASI_AIC_TARGET_OK);
    assert(mask == (UINT32_C(1) << 7));
    assert(ntasi_aic_target_resolve_mask(
               NTASI_AIC_TARGET_LOGICAL_FLAT, UINT32_C(0x3f0), 0,
               j414s_mpidrs, UINT32_C(0x3ff), 0, 10, &mask) ==
           NTASI_AIC_TARGET_OK);
    assert(mask == UINT32_C(0x3f0));
    /* A present-mask intersection must never invent an offline processor. */
    assert(ntasi_aic_target_resolve_mask(
               NTASI_AIC_TARGET_LOGICAL_FLAT, UINT32_C(0x3f0), 0,
               j414s_mpidrs, UINT32_C(0x00f), 0, 10, &mask) ==
           NTASI_AIC_TARGET_ERR_EMPTY);
    assert(ntasi_aic_target_resolve_mask(
               NTASI_AIC_TARGET_REMAP_INDEX, 0, 0, j414s_mpidrs,
               UINT32_C(0x3ff), 0, 10, &mask) ==
           NTASI_AIC_TARGET_ERR_UNSUPPORTED);
    assert(ntasi_aic_target_resolve_mask(
               NTASI_AIC_TARGET_PHYSICAL, 0, 0, NULL, UINT32_C(0x3ff), 0, 10,
               &mask) == NTASI_AIC_TARGET_ERR_ARGUMENT);
    assert(ntasi_aic_target_resolve_mask(
               NTASI_AIC_TARGET_PHYSICAL, 0, 0, j414s_mpidrs,
               UINT32_C(0x3ff), 0, 10, NULL) ==
           NTASI_AIC_TARGET_ERR_ARGUMENT);

    /*
     * Forwarding admission.  This is the exact 0x12 scenario: line 1274 is
     * connected with mask 0xf, and AIC2 hands the event to CPU 9, which has
     * no ISR for that vector.
     */
    assert(ntasi_aic_forward_select(UINT32_C(0x00f), UINT32_C(0x3ff), 9,
                                    &target) == NTASI_AIC_FORWARD_REMOTE);
    assert(target == 0);
    assert(ntasi_aic_forward_select(UINT32_C(0x070), UINT32_C(0x3ff), 0,
                                    &target) == NTASI_AIC_FORWARD_REMOTE);
    assert(target == 4);
    /* An accepting CPU already inside the set dispatches locally. */
    assert(ntasi_aic_forward_select(UINT32_C(0x00f), UINT32_C(0x3ff), 2,
                                    &target) == NTASI_AIC_FORWARD_LOCAL);
    assert(ntasi_aic_forward_select(UINT32_C(0x070), UINT32_C(0x3ff), 6,
                                    &target) == NTASI_AIC_FORWARD_LOCAL);
    /* Fail open: unknown set, or a set naming only absent processors. */
    assert(ntasi_aic_forward_select(0, UINT32_C(0x3ff), 9, &target) ==
           NTASI_AIC_FORWARD_LOCAL);
    assert(ntasi_aic_forward_select(UINT32_C(0x300), UINT32_C(0x00f), 0,
                                    &target) == NTASI_AIC_FORWARD_LOCAL);
    assert(ntasi_aic_forward_select(UINT32_C(0x00f), UINT32_C(0x3ff), 9,
                                    NULL) == NTASI_AIC_TARGET_ERR_ARGUMENT);
    /* An all-CPU connection never forwards, whichever core accepts. */
    for (target = 0; target < 10; ++target) {
        uint32_t chosen = UINT32_MAX;

        assert(ntasi_aic_forward_select(UINT32_C(0x3ff), UINT32_C(0x3ff),
                                        target, &chosen) ==
               NTASI_AIC_FORWARD_LOCAL);
    }

    test_line_state_admission();
    test_dual_die_ultra_and_64cpu_masks();

    puts("aic_target: all tests passed");
    return 0;
}
