/* SPDX-License-Identifier: MIT */
/*
 * Host tests for AppleIspCore.
 *
 * The config-index test is the important one: selecting any config other than 0
 * on this machine crashes the ISP firmware with no host-side diagnostic, because
 * every other config needs the Neural Engine for MLVNR denoising.
 */

#include <stdio.h>
#include <string.h>

#include "../AppleIspCore.h"

static int failures;

#define check(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            failures++;                                                                  \
        }                                                                                \
    } while (0)

static void test_config_index_is_pinned_to_zero(void)
{
    uint32_t i;

    /* Every mode, including ones that do not exist, maps to config 0. */
    for (i = 0; i < NTASI_ISP_J414S_MODE_COUNT; i++)
        check(ntasi_isp_mode_config_index(i) == 0u);
    check(ntasi_isp_mode_config_index(999) == 0u);

    /* And nothing else is ever permitted. */
    check(ntasi_isp_config_index_is_permitted(0));
    for (i = 1; i < 16; i++)
        check(!ntasi_isp_config_index_is_permitted(i));
    check(!ntasi_isp_config_index_is_permitted(0xffffffffu));
}

static void test_mode_table_matches_the_dtsi(void)
{
    uint32_t i;

    check(NTASI_ISP_J414S_MODE_COUNT == 10);

    for (i = 0; i < NTASI_ISP_J414S_MODE_COUNT; i++) {
        const struct ntasi_isp_mode *m = &ntasi_isp_j414s_modes[i];

        /* The sensor is a 1920x1920 square in config 0. */
        check(m->input_width == NTASI_ISP_J414S_SENSOR_DIM);
        check(m->input_height == NTASI_ISP_J414S_SENSOR_DIM);

        /* Every crop must fit inside the sensor. */
        check((uint32_t)m->crop_x + m->crop_width <= NTASI_ISP_J414S_SENSOR_DIM);
        check((uint32_t)m->crop_y + m->crop_height <= NTASI_ISP_J414S_SENSOR_DIM);

        /* The output must not be larger than the crop it comes from. */
        check(m->output_width <= m->crop_width);
        check(m->output_height <= m->crop_height);

        /* The landscape flag must agree with the geometry. */
        check(m->landscape == (m->output_width > m->output_height));
    }

    /* Spot-check the first and last entries against isp-imx558-cfg0.dtsi. */
    check(ntasi_isp_j414s_modes[0].output_width == 1920);
    check(ntasi_isp_j414s_modes[0].output_height == 1080);
    check(ntasi_isp_j414s_modes[0].crop_y == 420);
    check(ntasi_isp_j414s_modes[9].output_width == 480);
    check(ntasi_isp_j414s_modes[9].output_height == 640);
    check(ntasi_isp_j414s_modes[9].crop_x == 240);

    /* Five landscape, five portrait.  Publishing the portrait ones is what
     * caused nine months of application bugs upstream. */
    check(ntasi_isp_landscape_mode_count() == 5);
}

static void test_stride_alignment(void)
{
    /* The ISP writes on a 64-byte stride.  width*bpp is NOT the stride. */
    check(NTASI_ISP_STRIDE_ALIGN == 64);
    check(ntasi_isp_stride(1920, 1) == 1920);   /* already aligned */
    check(ntasi_isp_stride(1280, 1) == 1280);
    check(ntasi_isp_stride(640, 1) == 640);
    check(ntasi_isp_stride(1080, 1) == 1088);   /* 1080 -> +8 */
    check(ntasi_isp_stride(1440, 1) == 1472);   /* 1440 -> +32 */
    check(ntasi_isp_stride(720, 1) == 768);     /* 720 -> +48 */
    check(ntasi_isp_stride(960, 1) == 960);
    check(ntasi_isp_stride(480, 1) == 512);     /* 480 -> +32 */

    /* Multi-byte pixels. */
    check(ntasi_isp_stride(1920, 2) == 3840);
    check(ntasi_isp_stride(1080, 2) == 2176);

    /* Every result must be 64-aligned and never smaller than the raw row. */
    {
        uint32_t i;
        for (i = 0; i < NTASI_ISP_J414S_MODE_COUNT; i++) {
            uint32_t w = ntasi_isp_j414s_modes[i].output_width;
            uint32_t s = ntasi_isp_stride(w, 1);
            check(s % NTASI_ISP_STRIDE_ALIGN == 0);
            check(s >= w);
            check(s - w < NTASI_ISP_STRIDE_ALIGN);
        }
    }
}

static void test_firmware_version_pairing(void)
{
    check(ntasi_isp_firmware_version(12, 3, 0) == NTASI_ISP_FW_12_3);
    check(ntasi_isp_firmware_version(12, 3, 1) == NTASI_ISP_FW_12_3);
    check(ntasi_isp_firmware_version(12, 4, 0) == NTASI_ISP_FW_12_4);
    check(ntasi_isp_firmware_version(13, 5, 0) == NTASI_ISP_FW_13_5);

    /* A shipping M2 Pro pairs as 13.5.0.  Anything else fails closed. */
    check(ntasi_isp_firmware_version(12, 3, 2) == NTASI_ISP_FW_UNKNOWN);
    check(ntasi_isp_firmware_version(12, 4, 1) == NTASI_ISP_FW_UNKNOWN);
    check(ntasi_isp_firmware_version(13, 5, 1) == NTASI_ISP_FW_UNKNOWN);
    check(ntasi_isp_firmware_version(14, 0, 0) == NTASI_ISP_FW_UNKNOWN);
    check(ntasi_isp_firmware_version(0, 0, 0) == NTASI_ISP_FW_UNKNOWN);
}

static void test_power_domain_order(void)
{
    uint32_t i, j;

    check(NTASI_ISP_PS_COUNT == 7);

    /* The binding says the driver enables them in DT order, so the order is a
     * contract.  Pin the exact sequence. */
    check(ntasi_isp_power_domain_order[0] == NTASI_ISP_PS_ISP_CPU);
    check(ntasi_isp_power_domain_order[1] == NTASI_ISP_PS_ISP_FE);
    check(ntasi_isp_power_domain_order[2] == NTASI_ISP_PS_DPRX);
    check(ntasi_isp_power_domain_order[3] == NTASI_ISP_PS_ISP_VIS);
    check(ntasi_isp_power_domain_order[4] == NTASI_ISP_PS_ISP_BE);
    check(ntasi_isp_power_domain_order[5] == NTASI_ISP_PS_ISP_CLR);
    check(ntasi_isp_power_domain_order[6] == NTASI_ISP_PS_ISP_RAW);

    /* No duplicates. */
    for (i = 0; i < NTASI_ISP_PS_COUNT; i++)
        for (j = i + 1; j < NTASI_ISP_PS_COUNT; j++)
            check(ntasi_isp_power_domain_order[i] != ntasi_isp_power_domain_order[j]);

    /* All seven must fit inside pmgr_east, which is 0xc000 long. */
    for (i = 0; i < NTASI_ISP_PS_COUNT; i++)
        check(ntasi_isp_power_domain_order[i] + 4 <= 0xc000u);

    /* ps_dprx is DisplayPort RX: the sensor is DP-attached, not MIPI CSI. */
    check(NTASI_ISP_PS_DPRX == 0x4010);
}

static void test_pmgr_east_cross_check(void)
{
    /*
     * The T6020 ISP hardware descriptor's pmu_base is pmgr_east + 0x4000, i.e.
     * exactly ps_isp_cpu.  This is an independent confirmation that the audio
     * documentation's pmgr_east base is right and the "main pmgr" answer is
     * wrong.
     */
    check(NTASI_ISP_PMU_BASE == NTASI_ISP_PMGR_EAST_BASE + NTASI_ISP_PS_ISP_CPU);
    check(NTASI_ISP_PMGR_EAST_BASE == 0x290280000ull);
}

static void test_register_offsets(void)
{
    uint32_t i;

    check(NTASI_ISP_COPROC_CONTROL == 0x1400044);
    check(NTASI_ISP_COPROC_STATUS == 0x1400048);
    check(NTASI_ISP_COPROC_CONTROL_RUN == 0x10);
    check(NTASI_ISP_COPROC_EDPRCR == 0x1010310);
    check(NTASI_ISP_COPROC_RVBAR == 0x1050000);

    /* Every coproc register must fall inside the 0x2000000 coproc window. */
    check(NTASI_ISP_COPROC_RVBAR < NTASI_ISP_COPROC_SIZE);
    check(NTASI_ISP_COPROC_CONTROL < NTASI_ISP_COPROC_SIZE);
    check(ntasi_isp_irq_mask_offset(5) < NTASI_ISP_COPROC_SIZE);

    check(ntasi_isp_irq_mask_offset(0) == 0x1400a00);
    check(ntasi_isp_irq_mask_offset(5) == 0x1400a14);
    check(NTASI_ISP_COPROC_IRQ_MASK_COUNT == 6);

    for (i = 0; i < NTASI_ISP_GPIO_COUNT; i++)
        check(ntasi_isp_gpio_offset(i) < NTASI_ISP_GPIO_SIZE);
    check(ntasi_isp_gpio_offset(7) == NTASI_ISP_GPIO_7);
    check(NTASI_ISP_GPIO_CLOCK_EN == 0x20);

    /* The mbox and gpio windows do not overlap even though they are adjacent. */
    check(NTASI_ISP_GPIO_BASE >= NTASI_ISP_MBOX_BASE + 0x100 ||
          NTASI_ISP_GPIO_BASE + NTASI_ISP_GPIO_SIZE <= NTASI_ISP_MBOX_BASE);

    /* Firmware surfaces and static-asserted struct sizes. */
    check(NTASI_ISP_FIRMWARE_IPC_SIZE == 0x1c000);
    check(NTASI_ISP_FIRMWARE_DATA_SIZE == 0x28000);
    check(NTASI_ISP_BOOTARGS_SIZE == 0x180);
    check(NTASI_ISP_CHAN_DESC_SIZE == 0x100);
    check(NTASI_ISP_FW_MAGIC_STAGE1 == 0x8042006);

    /* J414s overrides the inherited J314 platform-id of 3. */
    check(NTASI_ISP_J414S_PLATFORM_ID == 7);
}

static void test_boot_step_names(void)
{
    int i;

    for (i = 0; i < (int)NTASI_ISP_STEP_COUNT; i++) {
        const char *name = ntasi_isp_boot_step_name((enum ntasi_isp_boot_step)i);

        check(name != NULL);
        check(name[0] != '\0');
    }
    check(ntasi_isp_boot_step_name(NTASI_ISP_STEP_COUNT) == NULL);

    /* Power domains first, magic-number wait last. */
    check(NTASI_ISP_STEP_POWER_DOMAINS == 0);
    check(NTASI_ISP_STEP_WAIT_MAGIC == (int)NTASI_ISP_STEP_COUNT - 1);
    /* CONTROL must be zeroed before it is set to RUN. */
    check(NTASI_ISP_STEP_CONTROL_ZERO < NTASI_ISP_STEP_CONTROL_RUN);
    /* And WFI must be confirmed before CONTROL is touched at all. */
    check(NTASI_ISP_STEP_RESET_WAIT_WFI < NTASI_ISP_STEP_CONTROL_ZERO);
}

static void test_command_ids(void)
{
    check(NTASI_ISP_CMD_START == 0x0000);
    check(NTASI_ISP_CMD_CH_START == 0x0100);
    check(NTASI_ISP_CMD_CH_BUFFER_RETURN == 0x0104);
    check(NTASI_ISP_CMD_CH_CAMERA_CONFIG_SELECT == 0x0107);
    check(NTASI_ISP_CMD_CH_INFO_GET == 0x010d);
    check(NTASI_ISP_CMD_CH_SET_FILE_LOAD == 0x0111);
    check(NTASI_ISP_CMD_FLICKER_SENSOR_SET == 0x0024);
}

/*
 * The firmware carveout, from the live ADT's isp0 `segment-ranges`.  These are
 * the numbers Mu has to keep out of the UEFI memory map; if this test is ever
 * "fixed" to match a changed constant, the ADT was recaptured and
 * tools/verify-j414s-av-adt.py --section isp will say so first.
 */
static void test_firmware_carveout_geometry(void)
{
    /* Both segments live in DRAM. */
    check(NTASI_ISP_FW_TEXT_PHYS >= NTASI_ISP_DRAM_BASE);
    check(NTASI_ISP_FW_DATA_PHYS >= NTASI_ISP_DRAM_BASE);

    /* Everything is DART-page aligned in base and size. */
    check(NTASI_ISP_FW_TEXT_PHYS % NTASI_ISP_DART_PAGE_SIZE == 0);
    check(NTASI_ISP_FW_DATA_PHYS % NTASI_ISP_DART_PAGE_SIZE == 0);
    check(NTASI_ISP_FW_TEXT_SIZE % NTASI_ISP_DART_PAGE_SIZE == 0);
    check(NTASI_ISP_FW_DATA_SIZE % NTASI_ISP_DART_PAGE_SIZE == 0);

    /* The IOVA image is contiguous... */
    check(NTASI_ISP_FW_TEXT_IOVA + NTASI_ISP_FW_TEXT_SIZE == NTASI_ISP_FW_DATA_IOVA);
    check(NTASI_ISP_FW_DATA_IOVA + NTASI_ISP_FW_DATA_SIZE == NTASI_ISP_FW_IOVA_SPAN);
    check(NTASI_ISP_FW_IOVA_SPAN < NTASI_ISP_DART_VM_SIZE);

    /* ...while the physical backing is not: there is a real hole. */
    check(NTASI_ISP_FW_TEXT_PHYS + NTASI_ISP_FW_TEXT_SIZE < NTASI_ISP_FW_DATA_PHYS);

    /* The union is what gets reserved. */
    check(NTASI_ISP_FW_CARVEOUT_PHYS == NTASI_ISP_FW_TEXT_PHYS);
    check(NTASI_ISP_FW_CARVEOUT_END == NTASI_ISP_FW_DATA_PHYS + NTASI_ISP_FW_DATA_SIZE);
    check(NTASI_ISP_FW_CARVEOUT_SIZE ==
          NTASI_ISP_FW_CARVEOUT_END - NTASI_ISP_FW_CARVEOUT_PHYS);
    check(NTASI_ISP_FW_CARVEOUT_SIZE > NTASI_ISP_FW_IOVA_SPAN);
}

static void test_carveout_overlap_gate(void)
{
    const uint64_t base = NTASI_ISP_FW_CARVEOUT_PHYS;
    const uint64_t size = NTASI_ISP_FW_CARVEOUT_SIZE;

    /* Exact match, and any interior byte, must be caught. */
    check(ntasi_isp_range_hits_firmware_carveout(base, size));
    check(ntasi_isp_range_hits_firmware_carveout(base, 1));
    check(ntasi_isp_range_hits_firmware_carveout(base + size - 1, 1));
    /* The physical hole between __TEXT and __DATA is inside the union, so it
     * must also be refused -- it is not ours to hand out. */
    check(ntasi_isp_range_hits_firmware_carveout(
        NTASI_ISP_FW_TEXT_PHYS + NTASI_ISP_FW_TEXT_SIZE, 0x1000));

    /* Straddling either edge counts. */
    check(ntasi_isp_range_hits_firmware_carveout(base - 0x1000, 0x2000));
    check(ntasi_isp_range_hits_firmware_carveout(base + size - 0x1000, 0x2000));

    /* Abutting on either side does not. */
    check(!ntasi_isp_range_hits_firmware_carveout(base - 0x1000, 0x1000));
    check(!ntasi_isp_range_hits_firmware_carveout(base + size, 0x1000));

    /* Degenerate and wrapping inputs. */
    check(!ntasi_isp_range_hits_firmware_carveout(base, 0));
    check(ntasi_isp_range_hits_firmware_carveout(base, UINT64_MAX));

    /* Coverage predicate: only a range containing the whole union passes. */
    check(ntasi_isp_range_covers_firmware_carveout(base, size));
    check(ntasi_isp_range_covers_firmware_carveout(base - 0x1000, size + 0x2000));
    check(!ntasi_isp_range_covers_firmware_carveout(base, size - 1));
    check(!ntasi_isp_range_covers_firmware_carveout(base + 1, size));
    check(!ntasi_isp_range_covers_firmware_carveout(base, 0));
}

static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void test_imx958_setfile_h17_fixup(void)
{
    static const uint32_t lsc_tags[5] = {
        0xc003u, 0xc01bu, 0xc01cu, 0xc01fu, 0xc021u
    };
    uint8_t buf[1024];
    size_t off;
    uint32_t i;

    /* NULL, short, and wrong-magic inputs fail closed. */
    check(!ntasi_isp_setfile_is_imx958(NULL, 64u));
    check(ntasi_isp_setfile_fixup_h17(NULL, 64u) == 0u);
    memset(buf, 0, sizeof(buf));
    check(!ntasi_isp_setfile_is_imx958(buf, 0x1fu));
    check(!ntasi_isp_setfile_is_imx958(buf, 0x40u));
    buf[0] = 0x22u;
    buf[1] = 0x24u;
    buf[2] = 0x01u;
    buf[3] = 0x06u;
    check(ntasi_isp_setfile_is_imx958(buf, 0x20u));
    check(ntasi_isp_setfile_fixup_h17(buf, 0x1fu) == 0u);

    /* Build synthetic setfile with:
     *  - a non-LSC section (0xc001) whose record must NOT be touched,
     *  - all 5 LSC tags, each containing 1 matching record + 1 non-matching
     *    stride + 1 non-0x20x0x20 sentinel followed by an unreachable match,
     *  - an LSC section with width=0x8000 (stride=0 must not overflow/patch),
     *  - a trailing corrupt section with sec_size = UINT32_MAX. */
    off = 0x14u;
    {
        uint32_t payload = 10u + 18u;
        put_le32(buf + off, 8u + payload);
        put_le32(buf + off + 8u, 0xc001u);
        put_le16(buf + off + 12u + 10u + 2u, 0x20u);
        put_le16(buf + off + 12u + 10u + 4u, 0x20u);
        put_le16(buf + off + 12u + 10u + 8u, 128u);
        put_le16(buf + off + 12u + 10u + 14u, 64u);
        off += 4u + 8u + payload;
    }

    for (i = 0u; i < 5u; i++) {
        uint32_t payload = 10u + 4u * 18u;
        size_t r0 = off + 12u + 10u;
        size_t r1 = r0 + 18u;
        size_t r2 = r1 + 18u;
        size_t r3 = r2 + 18u;

        put_le32(buf + off, 8u + payload);
        put_le32(buf + off + 8u, lsc_tags[i]);

        /* r0: matching stride == 2 * width -> patched to 0. */
        put_le16(buf + r0 + 2u, 0x20u);
        put_le16(buf + r0 + 4u, 0x20u);
        put_le16(buf + r0 + 8u, 64u);
        put_le16(buf + r0 + 14u, 32u);

        /* r1: non-matching stride -> preserved. */
        put_le16(buf + r1 + 2u, 0x20u);
        put_le16(buf + r1 + 4u, 0x20u);
        put_le16(buf + r1 + 8u, 99u);
        put_le16(buf + r1 + 14u, 32u);

        /* r2: sentinel (m0 != 0x20) -> stops loop before r3. */
        put_le16(buf + r2 + 2u, 0x10u);
        put_le16(buf + r2 + 4u, 0x20u);

        /* r3: would match, but past sentinel -> preserved. */
        put_le16(buf + r3 + 2u, 0x20u);
        put_le16(buf + r3 + 4u, 0x20u);
        put_le16(buf + r3 + 8u, 128u);
        put_le16(buf + r3 + 14u, 64u);

        off += 4u + 8u + payload;
    }

    /* Overflow-size trailing section must stop cleanly without OOB access. */
    put_le32(buf + off, 0xffffffffu);
    put_le32(buf + off + 8u, 0xc003u);

    check(ntasi_isp_setfile_fixup_h17(buf, off + 16u) == 5u);
    /* Non-LSC section untouched (stride remains 128). */
    check(buf[0x14u + 12u + 10u + 8u] == 128u);
    /* Second pass is strictly idempotent (0 changes). */
    check(ntasi_isp_setfile_fixup_h17(buf, off + 16u) == 0u);
}

static void test_t6020_legacy_fail_closed(void)
{
    static const uint64_t valid_bases[NTASI_ISP_T6020_RES_REQUIRED] = {
        NTASI_ISP_COPROC_BASE,
        NTASI_ISP_MBOX_BASE,
        NTASI_ISP_GPIO_BASE,
        NTASI_ISP_MBOX2_BASE,
        NTASI_ISP_PMGR_EAST_BASE,
        NTASI_ISP_DART_LLT_BASE,
        NTASI_ISP_DART_BULK_BASE,
        NTASI_ISP_DART_RT_BASE,
    };
    static const uint64_t valid_lens[NTASI_ISP_T6020_RES_REQUIRED] = {
        NTASI_ISP_COPROC_SIZE,
        NTASI_ISP_MBOX_SIZE,
        NTASI_ISP_GPIO_SIZE,
        NTASI_ISP_MBOX2_SIZE,
        NTASI_ISP_PMGR_WINDOW_SIZE,
        NTASI_ISP_DART_REG_SIZE,
        NTASI_ISP_DART_REG_SIZE,
        NTASI_ISP_DART_REG_SIZE,
    };
    static const uint32_t non_t6020_chips[] = {
        0x8103u, 0x6000u, 0x6001u, 0x6002u,
        0x8112u, 0x6021u, 0x6022u,
        0x8122u, 0x6030u, 0x6031u, 0x6032u, 0x6034u,
        0x8132u, 0x6040u, 0x6041u,
        0x8140u, 0x8142u, 0x6050u, 0x6051u, 0x8152u,
    };
    uint64_t bad_bases[NTASI_ISP_T6020_RES_REQUIRED + 1u];
    uint64_t bad_lens[NTASI_ISP_T6020_RES_REQUIRED + 1u];
    uint32_t i;

    /* Valid J414s / T6020 with live ADT chip-id == 0x6020 passes. */
    check(ntasi_isp_t6020_legacy_allowed(NTASI_ISP_T6020_CHIP_ID,
                                         valid_bases, valid_lens,
                                         NTASI_ISP_T6020_RES_REQUIRED));

    /* Legacy J414s without live ADT (chip-id == 0) passes ONLY with verified 8-window signature. */
    check(ntasi_isp_t6020_legacy_allowed(0u, valid_bases, valid_lens,
                                         NTASI_ISP_T6020_RES_REQUIRED));

    /* Larger page-rounded lengths still satisfy minimum lengths. */
    memcpy(bad_lens, valid_lens, sizeof(valid_lens));
    bad_lens[4] = 0x5000u;
    check(ntasi_isp_t6020_legacy_allowed(NTASI_ISP_T6020_CHIP_ID,
                                         valid_bases, bad_lens,
                                         NTASI_ISP_T6020_RES_REQUIRED));

    /* Any recognized non-T6020 SoC MUST fail closed, even with spoofed T6020 _CRS. */
    for (i = 0u; i < sizeof(non_t6020_chips) / sizeof(non_t6020_chips[0]); i++) {
        check(!ntasi_isp_t6020_legacy_allowed(non_t6020_chips[i],
                                              valid_bases, valid_lens,
                                              NTASI_ISP_T6020_RES_REQUIRED));
    }

    /* Resource-less, NULL, short, or extra _CRS lists fail closed even on 0x6020 or chip-id 0. */
    check(!ntasi_isp_t6020_legacy_allowed(0u, NULL, NULL, 0u));
    check(!ntasi_isp_t6020_legacy_allowed(NTASI_ISP_T6020_CHIP_ID, NULL, NULL, 0u));
    check(!ntasi_isp_t6020_legacy_allowed(0u, valid_bases, valid_lens, 7u));
    check(!ntasi_isp_t6020_legacy_allowed(NTASI_ISP_T6020_CHIP_ID, valid_bases, valid_lens, 7u));
    memcpy(bad_bases, valid_bases, sizeof(valid_bases));
    memcpy(bad_lens, valid_lens, sizeof(valid_lens));
    bad_bases[8] = 0x3860ec000ull;
    bad_lens[8] = 0x4000u;
    check(!ntasi_isp_t6020_legacy_allowed(0u, bad_bases, bad_lens, 9u));
    check(!ntasi_isp_t6020_legacy_allowed(NTASI_ISP_T6020_CHIP_ID, bad_bases, bad_lens, 9u));

    /* Any single wrong base address or reordered pair fails closed. */
    for (i = 0u; i < NTASI_ISP_T6020_RES_REQUIRED; i++) {
        memcpy(bad_bases, valid_bases, sizeof(valid_bases));
        bad_bases[i] += 0x1000ull;
        check(!ntasi_isp_t6020_legacy_allowed(0u, bad_bases, valid_lens,
                                              NTASI_ISP_T6020_RES_REQUIRED));
        check(!ntasi_isp_t6020_legacy_allowed(NTASI_ISP_T6020_CHIP_ID,
                                              bad_bases, valid_lens,
                                              NTASI_ISP_T6020_RES_REQUIRED));
    }

    /* Any undersized window fails closed. */
    for (i = 0u; i < NTASI_ISP_T6020_RES_REQUIRED; i++) {
        memcpy(bad_lens, valid_lens, sizeof(valid_lens));
        bad_lens[i] -= 1u;
        check(!ntasi_isp_t6020_legacy_allowed(0u, valid_bases, bad_lens,
                                              NTASI_ISP_T6020_RES_REQUIRED));
        check(!ntasi_isp_t6020_legacy_allowed(NTASI_ISP_T6020_CHIP_ID,
                                              valid_bases, bad_lens,
                                              NTASI_ISP_T6020_RES_REQUIRED));
    }
}

int main(void)
{
    test_firmware_carveout_geometry();
    test_carveout_overlap_gate();
    test_imx958_setfile_h17_fixup();
    test_t6020_legacy_fail_closed();
    test_config_index_is_pinned_to_zero();
    test_mode_table_matches_the_dtsi();
    test_stride_alignment();
    test_firmware_version_pairing();
    test_power_domain_order();
    test_pmgr_east_cross_check();
    test_register_offsets();
    test_boot_step_names();
    test_command_ids();

    if (failures != 0) {
        printf("apple-isp: %d check(s) FAILED\n", failures);
        return 1;
    }
    printf("apple-isp: ISP coprocessor contract and config-0 pin passed\n");
    return 0;
}
