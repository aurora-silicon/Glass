/* SPDX-License-Identifier: MIT */
#include "../AppleDisplayDcpResourceCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-display-dcp-resources: FAIL: %s\n", what);
        exit(1);
    }
}

static const struct asi_disp_dcp_memory_resource shuffled_memory[] = {
    {ASI_DISP_DCP_REG3_BASE, ASI_DISP_DCP_REG3_LENGTH},
    {ASI_DISP_DCP_REG1_BASE, ASI_DISP_DCP_REG1_LENGTH},
    {ASI_DISP_DISP0_DART_BASE, ASI_DISP_DISP0_DART_LENGTH},
    {ASI_DISP_DCP_REG0_BASE, ASI_DISP_DCP_REG0_LENGTH},
    {ASI_DISP_DCP_REG2_BASE, ASI_DISP_DCP_REG2_LENGTH},
    {ASI_DISP_DCP_DART_BASE, ASI_DISP_DCP_DART_LENGTH},
};

static const struct asi_disp_dcp_memory_resource memory_with_framebuffer[] = {
    {ASI_DISP_DCP_REG3_BASE, ASI_DISP_DCP_REG3_LENGTH},
    {UINT64_C(0x103df798000), UINT64_C(0x01700000)},
    {ASI_DISP_DCP_REG1_BASE, ASI_DISP_DCP_REG1_LENGTH},
    {ASI_DISP_DISP0_DART_BASE, ASI_DISP_DISP0_DART_LENGTH},
    {ASI_DISP_DCP_REG0_BASE, ASI_DISP_DCP_REG0_LENGTH},
    {ASI_DISP_DCP_REG2_BASE, ASI_DISP_DCP_REG2_LENGTH},
    {ASI_DISP_DCP_DART_BASE, ASI_DISP_DCP_DART_LENGTH},
};

static void test_polling_inventory(void)
{
    struct asi_disp_dcp_resource_inventory inventory;

    check(asi_disp_dcp_resources_validate(
              shuffled_memory,
              sizeof(shuffled_memory) / sizeof(shuffled_memory[0]),
              NULL, 0, &inventory) == ASI_DISP_DCP_RESOURCE_OK,
          "accept exact memory resources without unproven interrupts");
    check(inventory.polling_only && !inventory.interrupts_ready,
          "zero interrupts selects bounded polling");
    check(inventory.memory[ASI_DISP_DCP_RESOURCE_DCP_DART].start ==
              ASI_DISP_DCP_DART_BASE &&
              inventory.memory[ASI_DISP_DCP_RESOURCE_DISP0_DART].start ==
                  ASI_DISP_DISP0_DART_BASE,
          "normalize shuffled resources by role");
    check(ASI_DISP_DCP_REG3_BASE + ASI_DISP_DCP_ASC_CPU_OFFSET ==
              ASI_DISP_DCP_ASC_CPU_BASE &&
              ASI_DISP_DCP_REG3_BASE + ASI_DISP_DCP_MAILBOX_OFFSET ==
                  ASI_DISP_DCP_MAILBOX_BASE,
          "ASC CPU and mailbox offsets stay inside REG3 aperture");
    check(ASI_DISP_DCP_MAILBOX_OFFSET +
                  ASI_DISP_DCP_MAILBOX_LENGTH <=
              ASI_DISP_DCP_REG3_LENGTH,
          "mailbox aperture is bounded by REG3");
}

static void test_complete_interrupt_inventory(void)
{
    struct asi_disp_dcp_resource_inventory inventory;
    const uint32_t shuffled_interrupts[] = {934, 911, 935, 932, 933};

    check(asi_disp_dcp_resources_validate(
              shuffled_memory,
              sizeof(shuffled_memory) / sizeof(shuffled_memory[0]),
              shuffled_interrupts,
              sizeof(shuffled_interrupts) / sizeof(shuffled_interrupts[0]),
              &inventory) == ASI_DISP_DCP_RESOURCE_OK,
          "accept complete shuffled interrupt set");
    check(!inventory.polling_only && inventory.interrupts_ready,
          "complete interrupt set enables ISR inventory");
    /* Grant order, not role order. Vectors arrive translated (GSIV 935 shows
     * up as 2305 on this machine), so there is no role to normalise to, and
     * dense storage is what makes the nonzero-scan rebuild exact. */
    check(inventory.interrupts[0] == 934 &&
              inventory.interrupts[1] == 911 &&
              inventory.interrupts[2] == 935 &&
              inventory.interrupts[3] == 932 &&
              inventory.interrupts[4] == 933,
          "store interrupts in grant order");
}

static void test_boot_framebuffer_inventory(void)
{
    struct asi_disp_dcp_resource_inventory inventory;

    check(asi_disp_dcp_resources_validate(
              memory_with_framebuffer,
              sizeof(memory_with_framebuffer) /
                  sizeof(memory_with_framebuffer[0]),
              NULL, 0, &inventory) == ASI_DISP_DCP_RESOURCE_OK,
          "accept one boot-framebuffer ownership resource");
    check(inventory.boot_framebuffer_present &&
              inventory.boot_framebuffer.start == UINT64_C(0x103df798000) &&
              inventory.boot_framebuffer.length == UINT64_C(0x01700000),
          "separate framebuffer ownership from DCP MMIO roles");
    check(inventory.memory[ASI_DISP_DCP_RESOURCE_REG3].start ==
              ASI_DISP_DCP_REG3_BASE,
          "framebuffer does not shift normalized DCP resources");
    check(asi_disp_boot_framebuffer_matches(
              &inventory, UINT64_C(0x103df798000), 12096u, 1964u),
          "acquired POST interval matches published framebuffer resource");
    check(!asi_disp_boot_framebuffer_matches(
              &inventory, UINT64_C(0x103df79c000), 12096u, 1964u),
          "reject acquired POST base that differs from boot resource");
    inventory.boot_framebuffer.length = 12096u * 1964u - 1u;
    check(!asi_disp_boot_framebuffer_matches(
              &inventory, UINT64_C(0x103df798000), 12096u, 1964u),
          "reject framebuffer resource shorter than acquired POST interval");
}

static void test_fail_closed_rejections(void)
{
    struct asi_disp_dcp_resource_inventory inventory;
    struct asi_disp_dcp_memory_resource bad_memory
        [ASI_DISP_DCP_RESOURCE_COUNT];
    const uint32_t partial_interrupts[] = {932, 933};
    const uint32_t single_interrupt[] = {935};
    const uint32_t translated_interrupt[] = {2305};
    const uint32_t zero_interrupt[] = {0};
    const uint32_t foreign_interrupts[] = {935, 940};
    const uint32_t overlong_interrupts[] = {911, 932, 933, 934, 935, 935};
    const uint32_t duplicate_interrupts[] = {911, 932, 933, 934, 934};

    memcpy(bad_memory, shuffled_memory, sizeof(bad_memory));
    bad_memory[0].length--;
    check(asi_disp_dcp_resources_validate(
              bad_memory, ASI_DISP_DCP_RESOURCE_COUNT, NULL, 0,
              &inventory) == ASI_DISP_DCP_RESOURCE_ERR_MEMORY,
          "reject off-by-one MMIO length");
    memcpy(bad_memory, shuffled_memory, sizeof(bad_memory));
    bad_memory[1] = bad_memory[0];
    check(asi_disp_dcp_resources_validate(
              bad_memory, ASI_DISP_DCP_RESOURCE_COUNT, NULL, 0,
              &inventory) == ASI_DISP_DCP_RESOURCE_ERR_MEMORY,
          "reject duplicate MMIO role");
    /* A partial grant is ACCEPTED now, and must be: DISP.asl grants 935
     * alone on purpose, and demanding all five rejected the only publication
     * the firmware ever makes, failing StartDevice. What must still fail
     * closed is a vector that is not one of the five, a repeat, and an over
     * long list. Those are checked below. */
    check(asi_disp_dcp_resources_validate(
              shuffled_memory, ASI_DISP_DCP_RESOURCE_COUNT,
              partial_interrupts,
              sizeof(partial_interrupts) / sizeof(partial_interrupts[0]),
              &inventory) == ASI_DISP_DCP_RESOURCE_OK &&
              inventory.interrupts_ready && !inventory.polling_only,
          "accept a partial interrupt publication");
    check(asi_disp_dcp_resources_validate(
              shuffled_memory, ASI_DISP_DCP_RESOURCE_COUNT,
              single_interrupt, 1u, &inventory) ==
                  ASI_DISP_DCP_RESOURCE_OK &&
              inventory.interrupts_ready &&
              inventory.interrupts[0] == 935u &&
              inventory.interrupts[1] == 0u,
          "accept the shipping 935-only grant");
    /* The vector the miniport is actually handed for GSIV 935 on this
     * machine. Rejecting it is what killed the devnode. */
    check(asi_disp_dcp_resources_validate(
              shuffled_memory, ASI_DISP_DCP_RESOURCE_COUNT,
              translated_interrupt, 1u, &inventory) ==
                  ASI_DISP_DCP_RESOURCE_OK &&
              inventory.interrupts_ready &&
              inventory.interrupts[0] == 2305u,
          "accept a HAL-translated vector, not just a raw GSIV");
    check(asi_disp_dcp_resources_validate(
              shuffled_memory, ASI_DISP_DCP_RESOURCE_COUNT,
              zero_interrupt, 1u, &inventory) ==
                  ASI_DISP_DCP_RESOURCE_ERR_INTERRUPT,
          "reject a zero vector");
    {
        /* The role-indexed array must round-trip through the dense rebuild,
         * which is exactly what the two re-validation callers do. Reading it
         * as a dense prefix fed {0,0,0,0,935} back in and failed. */
        uint32_t dense[ASI_DISP_DCP_INTERRUPT_COUNT];
        struct asi_disp_dcp_resource_inventory again;
        size_t dense_count;

        /* Re-establish the 935-only inventory: the checks above reused
         * `inventory` and the last of them deliberately failed. */
        check(asi_disp_dcp_resources_validate(
                  shuffled_memory, ASI_DISP_DCP_RESOURCE_COUNT,
                  single_interrupt, 1u, &inventory) ==
                      ASI_DISP_DCP_RESOURCE_OK,
              "re-validate the 935-only grant before the rebuild");
        dense_count = asi_disp_dcp_resources_granted_interrupts(
            &inventory, dense, ASI_DISP_DCP_INTERRUPT_COUNT);

        check(dense_count == 1u && dense[0] == 935u,
              "dense rebuild yields exactly the granted vector");
        check(asi_disp_dcp_resources_validate(
                  shuffled_memory, ASI_DISP_DCP_RESOURCE_COUNT,
                  dense, dense_count, &again) == ASI_DISP_DCP_RESOURCE_OK &&
                  again.interrupts[0] == 935u,
              "a validated inventory re-validates through the rebuild");
    }
    /* A vector outside the raw table is ACCEPTED and must be: every real grant
     * is translated. Provenance comes from the list, which is our own _CRS. */
    check(asi_disp_dcp_resources_validate(
              shuffled_memory, ASI_DISP_DCP_RESOURCE_COUNT,
              foreign_interrupts,
              sizeof(foreign_interrupts) / sizeof(foreign_interrupts[0]),
              &inventory) == ASI_DISP_DCP_RESOURCE_OK,
          "accept vectors outside the raw GSIV table");
    check(asi_disp_dcp_resources_validate(
              shuffled_memory, ASI_DISP_DCP_RESOURCE_COUNT,
              overlong_interrupts,
              sizeof(overlong_interrupts) / sizeof(overlong_interrupts[0]),
              &inventory) == ASI_DISP_DCP_RESOURCE_ERR_COUNT,
          "reject more vectors than the five that exist");
    check(asi_disp_dcp_resources_validate(
              shuffled_memory, ASI_DISP_DCP_RESOURCE_COUNT,
              duplicate_interrupts,
              sizeof(duplicate_interrupts) /
                  sizeof(duplicate_interrupts[0]),
              &inventory) == ASI_DISP_DCP_RESOURCE_ERR_INTERRUPT,
          "reject duplicate interrupt line");
    check(asi_disp_dcp_resources_validate(
              shuffled_memory, ASI_DISP_DCP_RESOURCE_COUNT - 1u,
              NULL, 0, &inventory) == ASI_DISP_DCP_RESOURCE_ERR_COUNT,
          "reject missing MMIO range");
    {
        struct asi_disp_dcp_memory_resource overlapping
            [ASI_DISP_DCP_MEMORY_RESOURCE_COUNT];
        memcpy(overlapping, memory_with_framebuffer, sizeof(overlapping));
        overlapping[1].start = ASI_DISP_DCP_REG0_BASE + 0x1000u;
        check(asi_disp_dcp_resources_validate(
                  overlapping, ASI_DISP_DCP_MEMORY_RESOURCE_COUNT,
                  NULL, 0, &inventory) == ASI_DISP_DCP_RESOURCE_ERR_MEMORY,
              "reject framebuffer resource overlapping DCP MMIO");
    }
}

int main(void)
{
    test_polling_inventory();
    test_complete_interrupt_inventory();
    test_boot_framebuffer_inventory();
    test_fail_closed_rejections();
    printf("apple-display-dcp-resources: exact inventory passed\n");
    return 0;
}
