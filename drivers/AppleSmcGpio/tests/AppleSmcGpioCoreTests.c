/* SPDX-License-Identifier: MIT */
#include "../AppleSmcGpioCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-smc-gpio: FAIL: %s\n", what);
        exit(1);
    }
}

static uint32_t key4(const char *name)
{
    return ((uint32_t)(uint8_t)name[0] << 24) |
           ((uint32_t)(uint8_t)name[1] << 16) |
           ((uint32_t)(uint8_t)name[2] << 8) | (uint32_t)(uint8_t)name[3];
}

/* macsmc_gpio_key (gpio-macsmc.c:92-95) with the "gP" base (:254, :287):
 * lowercase ASCII hex of the pin ORed into the low key bytes. */
static void test_key_map(void)
{
    uint32_t key;

    check(ntasi_smcgpio_key_for_pin(25, &key) == NTASI_SMCGPIO_OK,
          "pin 25 has a key");
    check(key == key4("gP19"), "pin 25 -> gP19");
    check(key == 0x67503139u, "gP19 literal");

    check(ntasi_smcgpio_key_for_pin(26, &key) == NTASI_SMCGPIO_OK,
          "pin 26 has a key");
    check(key == key4("gP1a"), "pin 26 -> gP1a (lowercase hex)");
    check(key == 0x67503161u, "gP1a literal");

    check(ntasi_smcgpio_key_for_pin(0, &key) == NTASI_SMCGPIO_OK &&
              key == key4("gP00"),
          "pin 0 -> gP00");
    check(ntasi_smcgpio_key_for_pin(63, &key) == NTASI_SMCGPIO_OK &&
              key == key4("gP3f"),
          "pin 63 -> gP3f");

    /* The namespace is 64 pins (MAX_GPIO, gpio-macsmc.c:17, :279). */
    check(ntasi_smcgpio_key_for_pin(64, &key) ==
              NTASI_SMCGPIO_ERR_ARGUMENT && key == 0,
          "pin 64 outside the namespace");
    check(ntasi_smcgpio_key_for_pin(UINT32_C(0xFFFFFFFF), &key) ==
              NTASI_SMCGPIO_ERR_ARGUMENT,
          "huge pin refused");
}

/* The SMCG _DSD "ntasp,smc-gpio-key-format" selects the key family: "gP"
 * (apple,smc-gpio, the default) or "gp" (apple,smc-low-gpio, J514s gp19). */
static void test_key_format(void)
{
    uint32_t format = 0xFFu;
    uint32_t key;

    check(ntasi_smcgpio_key_format_parse("gP%02x", &format) ==
              NTASI_SMCGPIO_OK && format == NTASI_SMCGPIO_KEY_FORMAT_GPIO,
          "gP%02x -> smc-gpio");
    check(ntasi_smcgpio_key_format_parse("gp%02x", &format) ==
              NTASI_SMCGPIO_OK && format == NTASI_SMCGPIO_KEY_FORMAT_LOW_GPIO,
          "gp%02x -> smc-low-gpio");
    /* Anything else is refused and falls back to the default family. */
    format = 0xFFu;
    check(ntasi_smcgpio_key_format_parse("gq%02x", &format) ==
              NTASI_SMCGPIO_ERR_REFUSED &&
              format == NTASI_SMCGPIO_KEY_FORMAT_GPIO,
          "unknown format refused, default kept");
    check(ntasi_smcgpio_key_format_parse("gp%02X", &format) ==
              NTASI_SMCGPIO_ERR_REFUSED,
          "case of the hex conversion matters");
    check(ntasi_smcgpio_key_format_parse("", &format) ==
              NTASI_SMCGPIO_ERR_REFUSED,
          "empty format refused");
    check(ntasi_smcgpio_key_format_parse(NULL, &format) ==
              NTASI_SMCGPIO_ERR_ARGUMENT &&
              format == NTASI_SMCGPIO_KEY_FORMAT_GPIO,
          "NULL format refused");
    check(ntasi_smcgpio_key_format_parse("gp%02x", NULL) ==
              NTASI_SMCGPIO_ERR_ARGUMENT,
          "NULL out refused");

    check(ntasi_smcgpio_key_for_pin_format(
              25, NTASI_SMCGPIO_KEY_FORMAT_LOW_GPIO, &key) ==
              NTASI_SMCGPIO_OK && key == key4("gp19"),
          "low-gpio pin 25 -> gp19");
    check(ntasi_smcgpio_key_for_pin_format(
              26, NTASI_SMCGPIO_KEY_FORMAT_LOW_GPIO, &key) ==
              NTASI_SMCGPIO_OK && key == key4("gp1a"),
          "low-gpio pin 26 -> gp1a");
    check(ntasi_smcgpio_key_for_pin_format(
              25, NTASI_SMCGPIO_KEY_FORMAT_GPIO, &key) ==
              NTASI_SMCGPIO_OK && key == key4("gP19"),
          "smc-gpio pin 25 -> gP19");
    check(ntasi_smcgpio_key_for_pin_format(25, 2u, &key) ==
              NTASI_SMCGPIO_ERR_ARGUMENT && key == 0,
          "unknown format value refused");
    check(ntasi_smcgpio_key_for_pin_format(
              64, NTASI_SMCGPIO_KEY_FORMAT_LOW_GPIO, &key) ==
              NTASI_SMCGPIO_ERR_ARGUMENT,
          "low-gpio pin 64 outside the namespace");
}

/* CMD_OUTPUT | value (gpio-macsmc.c:30, :187-198). */
static void test_output_command(void)
{
    check(NTASI_SMCGPIO_CMD_OUTPUT == 0x01000000u, "CMD_OUTPUT literal");
    check(ntasi_smcgpio_output_command(true) == 0x01000001u,
          "assert command CMD_OUTPUT|1");
    check(ntasi_smcgpio_output_command(false) == 0x01000000u,
          "deassert command CMD_OUTPUT|0");
}

static void test_allow_list(void)
{
    uint32_t pin;

    for (pin = 0; pin < NTASI_SMCGPIO_TOTAL_PINS; ++pin) {
        int expected = (pin == NTASI_SMCGPIO_PIN_AFE_RESET ||
                        pin == NTASI_SMCGPIO_PIN_STM_RESET ||
                        pin == NTASI_SMCGPIO_PIN_T8142_AFE_RESET ||
                        pin == NTASI_SMCGPIO_PIN_J613_AFE_RESET);

        check(ntasi_smcgpio_pin_allowed(pin) == (expected != 0),
              "only the published reset pins are allowed");
    }
    check(!ntasi_smcgpio_pin_allowed(29),
          "pin 29 has no published consumer and stays refused");
    check(!ntasi_smcgpio_pin_allowed(24),
          "J613 stm-reset (24) has no consumer and stays refused");
    /* Pin 22 is PCIe port power (t602x-j414-j416.dtsi:101): driving it
     * would cut power to live hardware. It must stay refused. */
    check(!ntasi_smcgpio_pin_allowed(22), "PCIe pwren pin 22 refused");
    check(!ntasi_smcgpio_pin_allowed(64), "out-of-range pin not allowed");
}

static void test_mtp_reset_mask(void)
{
    uint32_t mask = 0xFFFFFFFFu;

    check(ntasi_smcgpio_mtp_reset_mask(NTASI_SMCGPIO_PIN_T8142_AFE_RESET,
                                       &mask) == NTASI_SMCGPIO_OK &&
              mask == 0x10000000u,
          "J815 afe-reset (28) gives the mask the boot job used by hand");
    check(ntasi_smcgpio_mtp_reset_mask(NTASI_SMCGPIO_PIN_AFE_RESET, &mask) ==
                  NTASI_SMCGPIO_OK &&
              mask == 0x02000000u,
          "J414s afe-reset (25)");
    check(ntasi_smcgpio_mtp_reset_mask(NTASI_SMCGPIO_PIN_J613_AFE_RESET,
                                       &mask) == NTASI_SMCGPIO_OK &&
              mask == 0x00000100u,
          "J613 afe-reset (8)");
    mask = 0xFFFFFFFFu;
    check(ntasi_smcgpio_mtp_reset_mask(22, &mask) ==
                  NTASI_SMCGPIO_ERR_REFUSED &&
              mask == 0,
          "a pin outside the allow-list (PCIe pwren 22) names nothing");
    mask = 0xFFFFFFFFu;
    check(ntasi_smcgpio_mtp_reset_mask(29, &mask) ==
                  NTASI_SMCGPIO_ERR_REFUSED &&
              mask == 0,
          "J815 stm-reset (29) has no consumer and stays refused");
    mask = 0xFFFFFFFFu;
    check(ntasi_smcgpio_mtp_reset_mask(64, &mask) ==
                  NTASI_SMCGPIO_ERR_REFUSED &&
              mask == 0,
          "out-of-range pin");
    check(ntasi_smcgpio_mtp_reset_mask(28, NULL) == NTASI_SMCGPIO_ERR_ARGUMENT,
          "NULL output");
}

static void test_crosscheck(void)
{
    check(ntasi_smcgpio_key_crosscheck(25, 0x67503139u),
          "matching ADT key accepted for pin 25");
    check(ntasi_smcgpio_key_crosscheck(26, 0x67503161u),
          "matching ADT key accepted for pin 26");
    check(ntasi_smcgpio_key_crosscheck(28, 0x67503163u),
          "matching ADT key accepted for pin 28 (gP1c)");
    check(ntasi_smcgpio_key_crosscheck(8, 0x67503038u),
          "matching ADT key accepted for pin 8 (gP08)");
    /* Uppercase hex, the low-gpio "gp" base, or any other disagreement
     * refuses the pin instead of trusting either side. */
    check(!ntasi_smcgpio_key_crosscheck(26, key4("gP1A")),
          "uppercase hex variant refused");
    check(!ntasi_smcgpio_key_crosscheck(25, key4("gp19")),
          "smc-low-gpio base refused");
    check(!ntasi_smcgpio_key_crosscheck(64, key4("gP40")),
          "out-of-range pin never cross-checks");
}

static void test_mask_planning(void)
{
    struct ntasi_smcgpio_op ops[4];
    size_t count;
    uint64_t connected = NTASI_SMCGPIO_ALLOWED_MASK;

    /* The consumer's real requests: one pin asserted, then deasserted
     * (AppleMtpHid writes value 1 then value 0 through each single-pin
     * connection). */
    check(ntasi_smcgpio_plan_mask_write(UINT64_C(1) << 25, 0, connected,
                                        ops, 4, &count) ==
              NTASI_SMCGPIO_OK,
          "assert plan succeeds");
    check(count == 1 && ops[0].pin == 25 && ops[0].level,
          "assert plan drives pin 25 high");
    check(ntasi_smcgpio_plan_mask_write(0, UINT64_C(1) << 26, connected,
                                        ops, 4, &count) ==
              NTASI_SMCGPIO_OK,
          "deassert plan succeeds");
    check(count == 1 && ops[0].pin == 26 && !ops[0].level,
          "deassert plan drives pin 26 low");

    /* Both pins in one request, ascending order. */
    check(ntasi_smcgpio_plan_mask_write(UINT64_C(1) << 26,
                                        UINT64_C(1) << 25, connected, ops, 4,
                                        &count) == NTASI_SMCGPIO_OK,
          "two-pin plan succeeds");
    check(count == 2 && ops[0].pin == 25 && !ops[0].level &&
              ops[1].pin == 26 && ops[1].level,
          "two-pin plan ordered ascending with per-pin levels");

    /* Fail-closed refusals; each must emit zero operations. */
    check(ntasi_smcgpio_plan_mask_write(UINT64_C(1) << 25,
                                        UINT64_C(1) << 25, connected, ops, 4,
                                        &count) == NTASI_SMCGPIO_ERR_REFUSED &&
              count == 0,
          "overlapping set/clear refused");
    check(ntasi_smcgpio_plan_mask_write(UINT64_C(1) << 22, 0, connected,
                                        ops, 4, &count) ==
              NTASI_SMCGPIO_ERR_REFUSED && count == 0,
          "unpublished pin 22 refused");
    check(ntasi_smcgpio_plan_mask_write(
              (UINT64_C(1) << 25) | (UINT64_C(1) << 22), 0, connected, ops,
              4, &count) == NTASI_SMCGPIO_ERR_REFUSED && count == 0,
          "a request naming one bad pin drives none of its pins");
    check(ntasi_smcgpio_plan_mask_write(UINT64_C(1) << 25, 0,
                                        UINT64_C(1) << 26, ops, 4,
                                        &count) ==
              NTASI_SMCGPIO_ERR_REFUSED && count == 0,
          "unconnected pin refused");
    check(ntasi_smcgpio_plan_mask_write(UINT64_C(1) << 25, 0,
                                        connected | (UINT64_C(1) << 22),
                                        ops, 4, &count) ==
              NTASI_SMCGPIO_ERR_REFUSED && count == 0,
          "corrupt connected mask outside the allow-list refused");
    check(ntasi_smcgpio_plan_mask_write(0, 0, connected, ops, 4, &count) ==
              NTASI_SMCGPIO_ERR_ARGUMENT,
          "empty request rejected");
    check(ntasi_smcgpio_plan_mask_write(
              (UINT64_C(1) << 25) | (UINT64_C(1) << 26), 0, connected, ops,
              1, &count) == NTASI_SMCGPIO_ERR_ARGUMENT,
          "insufficient capacity rejected");
}

/*
 * The DEVICE_CONTROL preprocess ownership decision.  What is pinned here is
 * the measured GpioClx routing seam (msgpioclx 26100 ARM64): the class
 * extension serves the diagnostic IOCTL only for resource-hub connection
 * files -- whose file name is the 16-hex-digit connection id, so 34 bytes
 * with the leading backslash -- and refuses it on a device-interface open,
 * whose remaining file name is empty.  The preprocess must own exactly the
 * refused case and nothing else, or it either steals GpioClx's working
 * connection dispatch or leaves the battery transport dead.
 */
static void test_diag_preprocess_ownership(void)
{
    /* CTL_CODE(FILE_DEVICE_GPIO=0x48, 0x2, METHOD_BUFFERED, FILE_ANY_ACCESS);
     * AppleSmcGpio.c C_ASSERTs this against <gpio.h>. */
    check(NTASI_SMCGPIO_DIAG_IOCTL == 0x480008u, "diag IOCTL literal");
    /* The v2 wire ABI the battery marshals (AppleSmcBatteryLink.c). */
    check(NTASI_SMCGPIO_DIAG_IN_SIZE == 24u, "diag IN wire size (v3 fan fields)");
    check(NTASI_SMCGPIO_DIAG_OUT_SIZE == 80u, "diag OUT wire size");

    check(ntasi_smcgpio_diag_preprocess_owns(0x480008u, true, 0),
          "diag IOCTL on an interface handle is ours");
    check(!ntasi_smcgpio_diag_preprocess_owns(0x480008u, true, 34),
          "diag IOCTL on a resource-hub connection handle stays GpioClx's");
    check(!ntasi_smcgpio_diag_preprocess_owns(0x480008u, false, 0),
          "a file-less kernel IRP is never ours");
    /* GpioClx's own IOCTLs and unknown codes pass down on ANY handle. */
    check(!ntasi_smcgpio_diag_preprocess_owns(0x480000u, true, 0),
          "READ_PINS passes down");
    check(!ntasi_smcgpio_diag_preprocess_owns(0x480004u, true, 0),
          "WRITE_PINS passes down");
    check(!ntasi_smcgpio_diag_preprocess_owns(0x48000Cu, true, 0),
          "0x48000C passes down");
    check(!ntasi_smcgpio_diag_preprocess_owns(0x480010u, true, 0),
          "COMMIT_FUNCTION_CONFIG_PINS passes down");
    check(!ntasi_smcgpio_diag_preprocess_owns(0x480014u, true, 0),
          "an unknown code passes down");
}

/*
 * Battery charge-limit percent -> SMC key/value mapping, mirroring the
 * fan write-small clamp doctrine.  Provenance for every constant and rule is
 * Linux macsmc-power.c (see AppleSmcGpioCore.h): CHWA is the modern one-byte
 * flag (fixed 80% cap, enabled when the requested end threshold <= 95), CHLS
 * the legacy two-byte u16 (0x100 force-discharge bit | clamp(percent,[10,99]),
 * or 0 for no limit).  A present key of an unexpected width is refused.
 */
static void test_charge_limit_mapping(void)
{
    struct ntasi_smc_charge_plan plan;

    /* Neither key present -> fail closed (the SoC may expose neither). */
    check(ntasi_smc_plan_charge_limit(80, false, 0, false, 0, &plan) ==
              NTASI_SMC_CHARGE_ERR_UNSUPPORTED,
          "no charge-limit key -> unsupported");
    /* Argument guards. */
    check(ntasi_smc_plan_charge_limit(101, true, 1, false, 0, &plan) ==
              NTASI_SMC_CHARGE_ERR_ARGUMENT,
          "percent > 100 refused");
    check(ntasi_smc_plan_charge_limit(80, true, 1, false, 0, NULL) ==
              NTASI_SMC_CHARGE_ERR_ARGUMENT,
          "null plan refused");

    /* -- CHWA (modern flag): width doctrine + enable window --------------- */
    check(ntasi_smc_plan_charge_limit(80, true, 2, false, 0, &plan) ==
              NTASI_SMC_CHARGE_ERR_WIDTH,
          "CHWA of a surprise width refused, not written");

    check(ntasi_smc_plan_charge_limit(80, true, 1, false, 0, &plan) ==
              NTASI_SMC_CHARGE_OK,
          "CHWA 80% plan ok");
    check(plan.method == NTASI_SMC_CHARGE_METHOD_CHWA && plan.chwa_value == 1 &&
              plan.write_size == 1 && plan.applied_percent == 80,
          "CHWA 80 -> flag=1, effective 80%");
    check(ntasi_smc_plan_charge_limit(1, true, 1, false, 0, &plan) ==
              NTASI_SMC_CHARGE_OK && plan.chwa_value == 1,
          "CHWA 1 -> enable (bottom of window)");
    check(ntasi_smc_plan_charge_limit(95, true, 1, false, 0, &plan) ==
              NTASI_SMC_CHARGE_OK && plan.chwa_value == 1,
          "CHWA 95 (write threshold) -> enable");

    /* 0 and 96..100 are "no limit" -> disable, effective 100. */
    check(ntasi_smc_plan_charge_limit(0, true, 1, false, 0, &plan) ==
              NTASI_SMC_CHARGE_OK && plan.chwa_value == 0 &&
              plan.applied_percent == 100,
          "CHWA 0 -> disable, effective 100%");
    check(ntasi_smc_plan_charge_limit(96, true, 1, false, 0, &plan) ==
              NTASI_SMC_CHARGE_OK && plan.chwa_value == 0,
          "CHWA 96 (> write threshold) -> disable");
    check(ntasi_smc_plan_charge_limit(100, true, 1, false, 0, &plan) ==
              NTASI_SMC_CHARGE_OK && plan.chwa_value == 0 &&
              plan.applied_percent == 100,
          "CHWA 100 -> disable, effective 100%");

    /* CHWA is preferred over CHLS when both exist (macsmc detection order). */
    check(ntasi_smc_plan_charge_limit(80, true, 1, true, 2, &plan) ==
              NTASI_SMC_CHARGE_OK &&
              plan.method == NTASI_SMC_CHARGE_METHOD_CHWA,
          "CHWA preferred over CHLS");

    /* -- CHLS (legacy u16): width doctrine + encoding + clamp ------------- */
    check(ntasi_smc_plan_charge_limit(80, false, 0, true, 1, &plan) ==
              NTASI_SMC_CHARGE_ERR_WIDTH,
          "CHLS of a surprise width refused, not written");

    check(ntasi_smc_plan_charge_limit(80, false, 0, true, 2, &plan) ==
              NTASI_SMC_CHARGE_OK,
          "CHLS 80% plan ok");
    check(plan.method == NTASI_SMC_CHARGE_METHOD_CHLS &&
              plan.chls_value == (0x100u | 80u) && plan.write_size == 2 &&
              plan.applied_percent == 80,
          "CHLS 80 -> 0x150 (force-discharge | 80), effective 80%");
    check(ntasi_smc_plan_charge_limit(99, false, 0, true, 2, &plan) ==
              NTASI_SMC_CHARGE_OK && plan.chls_value == (0x100u | 99u) &&
              plan.applied_percent == 99,
          "CHLS 99 -> 0x163");
    /* 1..9 clamps up to the firmware minimum of 10. */
    check(ntasi_smc_plan_charge_limit(5, false, 0, true, 2, &plan) ==
              NTASI_SMC_CHARGE_OK && plan.chls_value == (0x100u | 10u) &&
              plan.applied_percent == 10,
          "CHLS 5 -> clamped up to 10");
    /* 0 and 100 mean no limit -> value 0, effective 100. */
    check(ntasi_smc_plan_charge_limit(0, false, 0, true, 2, &plan) ==
              NTASI_SMC_CHARGE_OK && plan.chls_value == 0 &&
              plan.applied_percent == 100,
          "CHLS 0 -> no limit");
    check(ntasi_smc_plan_charge_limit(100, false, 0, true, 2, &plan) ==
              NTASI_SMC_CHARGE_OK && plan.chls_value == 0 &&
              plan.applied_percent == 100,
          "CHLS 100 -> no limit");
}

/*
 * Portable _CRS MMIO window classification (ASCWrap-v4 2-window vs ASCWrap-v8
 * 3-window).
 *
 * Failure modes enumerated before implementation:
 *  - NULL window array or NULL output struct;
 *  - window count other than 2 or 3 (0, 1, 4);
 *  - zero physical base on any window (ASC, SRAM, or Mailbox);
 *  - undersized ASC (< 0xC000), SRAM (< 0x1000), or Mailbox (< 0x1000);
 *  - uint64 base + length overflow on any window;
 *  - pairwise overlapping windows (partial, contained, or identical);
 *  - 2-window T8152 tuple missing its separate post-office mailbox window
 *    (must fail closed so T8152 never touches +0x8000);
 *  - 3-window ASCWrap-v8 at non-T8152 physical addresses (future M6+/T605x
 *    boards must be detected by shape, not pinned to T8152 constants).
 */
static void test_mmio_window_classification(void)
{
    struct ntasi_smc_mmio_layout layout;

    /* Valid 2-window legacy ASCWrap-v4 (e.g. J414s / J516c / J813). */
    {
        const struct ntasi_smc_mmio_window v4[2] = {
            { UINT64_C(0x290400000), 0x10000u },
            { UINT64_C(0x290500000), 0x100000u },
        };

        check(ntasi_smc_classify_mmio_windows(v4, 2u, &layout) ==
                  NTASI_SMC_MMIO_OK,
              "legacy 2-window ASCWrap-v4 accepted");
        check(layout.variant == NTASI_SMC_MMIO_VARIANT_ASCWRAP_V4 &&
                  !layout.postoffice && layout.mailbox_window_index == 0u &&
                  layout.mailbox_offset == NTASI_SMC_MAILBOX_OFFSET,
              "v4 selects ASC window +0x8000 mailbox");
    }

    /* Valid 3-window T8152 (J804/J873) ASCWrap-v8. */
    {
        const struct ntasi_smc_mmio_window t8152[3] = {
            { NTASI_SMC_T8152_ASC_BASE, NTASI_SMC_T8152_ASC_LENGTH },
            { NTASI_SMC_T8152_SRAM_BASE, NTASI_SMC_T8152_SRAM_LENGTH },
            { NTASI_SMC_T8152_MBOX_BASE, NTASI_SMC_T8152_MBOX_LENGTH },
        };

        check(ntasi_smc_classify_mmio_windows(t8152, 3u, &layout) ==
                  NTASI_SMC_MMIO_OK,
              "T8152 3-window ASCWrap-v8 accepted");
        check(layout.variant == NTASI_SMC_MMIO_VARIANT_ASCWRAP_V8 &&
                  layout.postoffice && layout.mailbox_window_index == 2u &&
                  layout.mailbox_offset == NTASI_SMC_POSTOFFICE_OFFSET,
              "T8152 v8 selects window[2] +0x80 post-office mailbox");
    }

    /* Valid 3-window ASCWrap-v8 at DIFFERENT PAs (future M6+/T605x board). */
    {
        const struct ntasi_smc_mmio_window future_v8[3] = {
            { UINT64_C(0x410600000), 0x74000u },
            { UINT64_C(0x411E00000), 0x120000u },
            { UINT64_C(0x410710000), 0x4000u },
        };

        check(ntasi_smc_classify_mmio_windows(future_v8, 3u, &layout) ==
                  NTASI_SMC_MMIO_OK,
              "generic 3-window ASCWrap-v8 accepted by shape");
        check(layout.variant == NTASI_SMC_MMIO_VARIANT_ASCWRAP_V8 &&
                  layout.postoffice && layout.mailbox_window_index == 2u &&
                  layout.mailbox_offset == NTASI_SMC_POSTOFFICE_OFFSET,
              "generic v8 selects window[2] +0x80 post-office mailbox");
    }

    /* Fail-closed: 2-window T8152 missing its separate mailbox window. */
    {
        const struct ntasi_smc_mmio_window t8152_two[2] = {
            { NTASI_SMC_T8152_ASC_BASE, NTASI_SMC_T8152_ASC_LENGTH },
            { NTASI_SMC_T8152_SRAM_BASE, NTASI_SMC_T8152_SRAM_LENGTH },
        };

        check(ntasi_smc_classify_mmio_windows(t8152_two, 2u, &layout) ==
                  NTASI_SMC_MMIO_ERR_MISSING_POSTOFFICE,
              "2-window T8152 without mailbox fails closed");
    }

    /* Argument & count guards. */
    {
        const struct ntasi_smc_mmio_window w[4] = {
            { UINT64_C(0x290400000), 0x10000u },
            { UINT64_C(0x290500000), 0x10000u },
            { UINT64_C(0x290600000), 0x4000u },
            { UINT64_C(0x290700000), 0x4000u },
        };

        check(ntasi_smc_classify_mmio_windows(NULL, 2u, &layout) ==
                  NTASI_SMC_MMIO_ERR_ARGUMENT,
              "NULL windows rejected");
        check(ntasi_smc_classify_mmio_windows(w, 2u, NULL) ==
                  NTASI_SMC_MMIO_ERR_ARGUMENT,
              "NULL out rejected");
        check(ntasi_smc_classify_mmio_windows(w, 0u, &layout) ==
                  NTASI_SMC_MMIO_ERR_COUNT,
              "0 windows rejected");
        check(ntasi_smc_classify_mmio_windows(w, 1u, &layout) ==
                  NTASI_SMC_MMIO_ERR_COUNT,
              "1 window rejected");
        check(ntasi_smc_classify_mmio_windows(w, 4u, &layout) ==
                  NTASI_SMC_MMIO_ERR_COUNT,
              "4 windows rejected");
    }

    /* Zero base rejected on every slot. */
    {
        const struct ntasi_smc_mmio_window z0[2] = {
            { 0u, 0x10000u },
            { UINT64_C(0x290500000), 0x10000u },
        };
        const struct ntasi_smc_mmio_window z1[2] = {
            { UINT64_C(0x290400000), 0x10000u },
            { 0u, 0x10000u },
        };
        const struct ntasi_smc_mmio_window z2[3] = {
            { UINT64_C(0x410600000), 0x74000u },
            { UINT64_C(0x411E00000), 0x120000u },
            { 0u, 0x4000u },
        };

        check(ntasi_smc_classify_mmio_windows(z0, 2u, &layout) ==
                  NTASI_SMC_MMIO_ERR_BASE_ZERO,
              "zero ASC base rejected");
        check(ntasi_smc_classify_mmio_windows(z1, 2u, &layout) ==
                  NTASI_SMC_MMIO_ERR_BASE_ZERO,
              "zero SRAM base rejected");
        check(ntasi_smc_classify_mmio_windows(z2, 3u, &layout) ==
                  NTASI_SMC_MMIO_ERR_BASE_ZERO,
              "zero mailbox base rejected");
    }

    /* Undersized windows rejected. */
    {
        const struct ntasi_smc_mmio_window short_asc[2] = {
            { UINT64_C(0x290400000), NTASI_SMC_ASC_WINDOW_MIN - 1u },
            { UINT64_C(0x290500000), 0x10000u },
        };
        const struct ntasi_smc_mmio_window short_sram[2] = {
            { UINT64_C(0x290400000), 0x10000u },
            { UINT64_C(0x290500000), NTASI_SMC_SRAM_WINDOW_MIN - 1u },
        };
        const struct ntasi_smc_mmio_window short_mbox[3] = {
            { UINT64_C(0x410600000), 0x74000u },
            { UINT64_C(0x411E00000), 0x120000u },
            { UINT64_C(0x410710000), NTASI_SMC_POSTOFFICE_WINDOW_MIN - 1u },
        };

        check(ntasi_smc_classify_mmio_windows(short_asc, 2u, &layout) ==
                  NTASI_SMC_MMIO_ERR_SIZE,
              "undersized ASC rejected");
        check(ntasi_smc_classify_mmio_windows(short_sram, 2u, &layout) ==
                  NTASI_SMC_MMIO_ERR_SIZE,
              "undersized SRAM rejected");
        check(ntasi_smc_classify_mmio_windows(short_mbox, 3u, &layout) ==
                  NTASI_SMC_MMIO_ERR_SIZE,
              "undersized mailbox rejected");
    }

    /* uint64 overflow rejected. */
    {
        const struct ntasi_smc_mmio_window wrap[3] = {
            { UINT64_C(0x410600000), 0x74000u },
            { UINT64_C(0x411E00000), 0x120000u },
            { UINT64_MAX - 0x1000u, 0x4000u },
        };

        check(ntasi_smc_classify_mmio_windows(wrap, 3u, &layout) ==
                  NTASI_SMC_MMIO_ERR_OVERFLOW,
              "uint64 wrap on window rejected");
    }

    /* Pairwise overlap rejected (all 3 pairs + adjacent boundary accepted). */
    {
        const struct ntasi_smc_mmio_window ov01[2] = {
            { UINT64_C(0x290400000), 0x20000u },
            { UINT64_C(0x290410000), 0x10000u },
        };
        const struct ntasi_smc_mmio_window ov02[3] = {
            { UINT64_C(0x410600000), 0x74000u },
            { UINT64_C(0x411E00000), 0x120000u },
            { UINT64_C(0x410670000), 0x4000u },
        };
        const struct ntasi_smc_mmio_window ov12[3] = {
            { UINT64_C(0x410600000), 0x74000u },
            { UINT64_C(0x411E00000), 0x120000u },
            { UINT64_C(0x411F1F000), 0x4000u },
        };
        const struct ntasi_smc_mmio_window adjacent[3] = {
            { UINT64_C(0x410600000), 0x10000u },
            { UINT64_C(0x410610000), 0x10000u },
            { UINT64_C(0x410620000), 0x4000u },
        };

        check(ntasi_smc_classify_mmio_windows(ov01, 2u, &layout) ==
                  NTASI_SMC_MMIO_ERR_OVERLAP,
              "ASC/SRAM overlap rejected");
        check(ntasi_smc_classify_mmio_windows(ov02, 3u, &layout) ==
                  NTASI_SMC_MMIO_ERR_OVERLAP,
              "ASC/Mailbox overlap rejected");
        check(ntasi_smc_classify_mmio_windows(ov12, 3u, &layout) ==
                  NTASI_SMC_MMIO_ERR_OVERLAP,
              "SRAM/Mailbox overlap rejected");
        check(ntasi_smc_classify_mmio_windows(adjacent, 3u, &layout) ==
                  NTASI_SMC_MMIO_OK && layout.postoffice,
              "touching-but-disjoint 3 windows accepted");
    }
}

int main(void)
{
    test_key_map();
    test_key_format();
    test_output_command();
    test_allow_list();
    test_mtp_reset_mask();
    test_crosscheck();
    test_mask_planning();
    test_diag_preprocess_ownership();
    test_charge_limit_mapping();
    test_mmio_window_classification();
    printf("AppleSmcGpioCore: pin/key policy contract passed\n");
    return 0;
}
