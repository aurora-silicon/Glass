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
    uint64_t mask = UINT64_MAX;
    uint64_t allowed = NTASI_SMCGPIO_ALLOWED_MASK;

    check(ntasi_smcgpio_mtp_reset_mask(NTASI_SMCGPIO_PIN_T8142_AFE_RESET,
                                       &mask) == NTASI_SMCGPIO_OK &&
              mask == UINT64_C(0x10000000),
          "J815 afe-reset (28) gives the mask the boot job used by hand");
    check(ntasi_smcgpio_mtp_reset_mask(NTASI_SMCGPIO_PIN_AFE_RESET, &mask) ==
                  NTASI_SMCGPIO_OK &&
              mask == UINT64_C(0x02000000),
          "J414s afe-reset (25)");
    check(ntasi_smcgpio_mtp_reset_mask(NTASI_SMCGPIO_PIN_J613_AFE_RESET,
                                       &mask) == NTASI_SMCGPIO_OK &&
              mask == UINT64_C(0x00000100),
          "J613 afe-reset (8)");
    mask = UINT64_MAX;
    check(ntasi_smcgpio_mtp_reset_mask(22, &mask) ==
                  NTASI_SMCGPIO_ERR_REFUSED &&
              mask == 0,
          "a pin outside the allow-list (PCIe pwren 22) names nothing");
    mask = UINT64_MAX;
    check(ntasi_smcgpio_mtp_reset_mask(29, &mask) ==
                  NTASI_SMCGPIO_ERR_REFUSED &&
              mask == 0,
          "J815 stm-reset (29) has no consumer and stays refused");
    mask = UINT64_MAX;
    check(ntasi_smcgpio_mtp_reset_mask(64, &mask) ==
                  NTASI_SMCGPIO_ERR_REFUSED &&
              mask == 0,
          "out-of-range pin");
    check(ntasi_smcgpio_mtp_reset_mask(28, NULL) == NTASI_SMCGPIO_ERR_ARGUMENT,
          "NULL output");

    /* Dynamic _DSD afe-reset pins across the full 64-pin namespace (0..63),
     * including pins outside the static 4-pin allowlist and pins >= 32. */
    mask = UINT64_MAX;
    check(ntasi_smcgpio_mtp_reset_mask_any(0, &mask) == NTASI_SMCGPIO_OK &&
              mask == UINT64_C(1),
          "dynamic pin 0");
    check(ntasi_smcgpio_mtp_reset_mask_any(12, &mask) == NTASI_SMCGPIO_OK &&
              mask == (UINT64_C(1) << 12),
          "dynamic pin 12 outside static allowlist");
    allowed = NTASI_SMCGPIO_ALLOWED_MASK | mask;
    check(ntasi_smcgpio_pin_allowed_in_mask(12, allowed),
          "pin 12 permitted when present in board AllowedPinMask");
    check(!ntasi_smcgpio_pin_allowed_in_mask(22, allowed),
          "unrelated PCIe pwren pin 22 stays refused");

    check(ntasi_smcgpio_mtp_reset_mask_any(31, &mask) == NTASI_SMCGPIO_OK &&
              mask == (UINT64_C(1) << 31),
          "dynamic pin 31");
    check(ntasi_smcgpio_mtp_reset_mask_any(32, &mask) == NTASI_SMCGPIO_OK &&
              mask == (UINT64_C(1) << 32),
          "dynamic pin 32 (above 32-bit boundary)");
    check(ntasi_smcgpio_mtp_reset_mask_any(40, &mask) == NTASI_SMCGPIO_OK &&
              mask == (UINT64_C(1) << 40),
          "dynamic pin 40");
    allowed = NTASI_SMCGPIO_ALLOWED_MASK | mask;
    check(ntasi_smcgpio_pin_allowed_in_mask(40, allowed),
          "pin 40 permitted when present in board AllowedPinMask");
    check(!ntasi_smcgpio_pin_allowed_in_mask(45, allowed),
          "unrelated high pin 45 stays refused");

    check(ntasi_smcgpio_mtp_reset_mask_any(63, &mask) == NTASI_SMCGPIO_OK &&
              mask == (UINT64_C(1) << 63),
          "dynamic pin 63 (top of 64-pin namespace)");
    mask = UINT64_MAX;
    check(ntasi_smcgpio_mtp_reset_mask_any(64, &mask) ==
                  NTASI_SMCGPIO_ERR_REFUSED &&
              mask == 0,
          "dynamic pin 64 refused and clears mask");
    mask = UINT64_MAX;
    check(ntasi_smcgpio_mtp_reset_mask_any(UINT32_C(0xFFFFFFFF), &mask) ==
                  NTASI_SMCGPIO_ERR_REFUSED &&
              mask == 0,
          "dynamic huge pin refused and clears mask");
    check(ntasi_smcgpio_mtp_reset_mask_any(40, NULL) ==
              NTASI_SMCGPIO_ERR_ARGUMENT,
          "dynamic NULL output");
    check(!ntasi_smcgpio_pin_allowed_in_mask(64, UINT64_MAX),
          "pin 64 refused even against full 64-bit mask");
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
 * the two-byte u16 (the 0x100 force-discharge bit it already had |
 * clamp(percent,[10,99]), or 0 for no limit).  A present key of an unexpected
 * width is refused.  CL-* are the failure modes in AppleSmcGpioCore.h.
 */
static void test_charge_limit_mapping(void)
{
    struct ntasi_smc_charge_plan plan;

    /* Neither key present -> fail closed (the SoC may expose neither). */
    check(ntasi_smc_plan_charge_limit(80, false, 0, false, 0, 0, &plan) ==
              NTASI_SMC_CHARGE_ERR_UNSUPPORTED,
          "no charge-limit key -> unsupported");
    /* Argument guards. */
    check(ntasi_smc_plan_charge_limit(101, true, 1, false, 0, 0, &plan) ==
              NTASI_SMC_CHARGE_ERR_ARGUMENT,
          "percent > 100 refused");
    check(ntasi_smc_plan_charge_limit(80, true, 1, false, 0, 0, NULL) ==
              NTASI_SMC_CHARGE_ERR_ARGUMENT,
          "null plan refused");

    /* -- CHWA (modern flag): width doctrine + enable window --------------- */
    check(ntasi_smc_plan_charge_limit(80, true, 2, false, 0, 0, &plan) ==
              NTASI_SMC_CHARGE_ERR_WIDTH,
          "CHWA of a surprise width refused, not written");

    check(ntasi_smc_plan_charge_limit(80, true, 1, false, 0, 0, &plan) ==
              NTASI_SMC_CHARGE_OK,
          "CHWA 80% plan ok");
    check(plan.method == NTASI_SMC_CHARGE_METHOD_CHWA && plan.chwa_value == 1 &&
              plan.write_size == 1 && plan.applied_percent == 80,
          "CHWA 80 -> flag=1, effective 80%");
    check(ntasi_smc_plan_charge_limit(1, true, 1, false, 0, 0, &plan) ==
              NTASI_SMC_CHARGE_OK && plan.chwa_value == 1,
          "CHWA 1 -> enable (bottom of window)");
    check(ntasi_smc_plan_charge_limit(95, true, 1, false, 0, 0, &plan) ==
              NTASI_SMC_CHARGE_OK && plan.chwa_value == 1,
          "CHWA 95 (write threshold) -> enable");

    /* 0 and 96..100 are "no limit" -> disable, effective 100. */
    check(ntasi_smc_plan_charge_limit(0, true, 1, false, 0, 0, &plan) ==
              NTASI_SMC_CHARGE_OK && plan.chwa_value == 0 &&
              plan.applied_percent == 100,
          "CHWA 0 -> disable, effective 100%");
    check(ntasi_smc_plan_charge_limit(96, true, 1, false, 0, 0, &plan) ==
              NTASI_SMC_CHARGE_OK && plan.chwa_value == 0,
          "CHWA 96 (> write threshold) -> disable");
    check(ntasi_smc_plan_charge_limit(100, true, 1, false, 0, 0, &plan) ==
              NTASI_SMC_CHARGE_OK && plan.chwa_value == 0 &&
              plan.applied_percent == 100,
          "CHWA 100 -> disable, effective 100%");

    /* CHWA is preferred over CHLS when both exist (macsmc detection order). */
    check(ntasi_smc_plan_charge_limit(80, true, 1, true, 2, 0, &plan) ==
              NTASI_SMC_CHARGE_OK &&
              plan.method == NTASI_SMC_CHARGE_METHOD_CHWA,
          "CHWA preferred over CHLS");

    /* -- CHLS (legacy u16): width doctrine + encoding + clamp ------------- */
    check(ntasi_smc_plan_charge_limit(80, false, 0, true, 1, 0, &plan) ==
              NTASI_SMC_CHARGE_ERR_WIDTH,
          "CHLS of a surprise width refused, not written");

    check(ntasi_smc_plan_charge_limit(80, false, 0, true, 2, 0, &plan) ==
              NTASI_SMC_CHARGE_OK,
          "CHLS 80% plan ok");
    check(plan.method == NTASI_SMC_CHARGE_METHOD_CHLS &&
              plan.chls_value == 80u && plan.write_size == 2 &&
              plan.applied_percent == 80,
          "CL-1: CHLS 80 -> 0x50, no forced discharge, effective 80%");
    check(ntasi_smc_plan_charge_limit(99, false, 0, true, 2, 0, &plan) ==
              NTASI_SMC_CHARGE_OK && plan.chls_value == 99u &&
              plan.applied_percent == 99,
          "CHLS 99 -> 0x63");
    /* 1..9 clamps up to the firmware minimum of 10. */
    check(ntasi_smc_plan_charge_limit(5, false, 0, true, 2, 0, &plan) ==
              NTASI_SMC_CHARGE_OK && plan.chls_value == 10u &&
              plan.applied_percent == 10,
          "CHLS 5 -> clamped up to 10");
    /* 0 and 100 mean no limit -> value 0, effective 100. */
    check(ntasi_smc_plan_charge_limit(0, false, 0, true, 2, 0, &plan) ==
              NTASI_SMC_CHARGE_OK && plan.chls_value == 0 &&
              plan.applied_percent == 100,
          "CHLS 0 -> no limit");
    check(ntasi_smc_plan_charge_limit(100, false, 0, true, 2, 0, &plan) ==
              NTASI_SMC_CHARGE_OK && plan.chls_value == 0 &&
              plan.applied_percent == 100,
          "CHLS 100 -> no limit");

    /* CL-1: the discharge bit is carried over, nothing else is. */
    check(ntasi_smc_plan_charge_limit(80, false, 0, true, 2, 0x0150u, &plan) ==
              NTASI_SMC_CHARGE_OK && plan.chls_value == 0x0150u,
          "CL-1: a chosen forced discharge survives a new limit");
    check(ntasi_smc_plan_charge_limit(80, false, 0, true, 2, 0xfe5au, &plan) ==
              NTASI_SMC_CHARGE_OK && plan.chls_value == 0x0050u,
          "CL-1: other old bits do not");
    check(ntasi_smc_plan_charge_limit(100, false, 0, true, 2, 0x0150u, &plan) ==
              NTASI_SMC_CHARGE_OK && plan.chls_value == 0,
          "CL-1: no limit ends the forced discharge");
}

static void test_charge_limit_restore(void)
{
    static const struct { uint32_t method; uint16_t value; uint32_t percent; }
    reads[] = {
        { NTASI_SMC_CHARGE_METHOD_CHWA, 0, 100 },
        { NTASI_SMC_CHARGE_METHOD_CHWA, 1, 80 },
        { NTASI_SMC_CHARGE_METHOD_CHLS, 0x0000, 100 },
        { NTASI_SMC_CHARGE_METHOD_CHLS, 0x0100, 100 }, /* the bit alone */
        { NTASI_SMC_CHARGE_METHOD_CHLS, 0x0009, 100 },
        { NTASI_SMC_CHARGE_METHOD_CHLS, 0x000a, 10 },
        { NTASI_SMC_CHARGE_METHOD_CHLS, 0x0050, 80 },
        { NTASI_SMC_CHARGE_METHOD_CHLS, 0x0550, 80 }, /* another system's */
        { NTASI_SMC_CHARGE_METHOD_CHLS, 0x0063, 99 },
        { NTASI_SMC_CHARGE_METHOD_CHLS, 0x0064, 100 },
        { NTASI_SMC_CHARGE_METHOD_CHLS, 0x00ff, 100 },
        { NTASI_SMC_CHARGE_METHOD_NONE, 0x0050, 100 },
    };
    size_t i;

    for (i = 0; i < sizeof(reads) / sizeof(reads[0]); i++)
        check(ntasi_smc_charge_limit_read(reads[i].method, reads[i].value) ==
                  reads[i].percent,
              "the threshold a key value stands for");

    check(ntasi_smc_charge_limit_owed(80, 100), "a lost limit is put back");
    check(ntasi_smc_charge_limit_owed(10, 100) &&
              ntasi_smc_charge_limit_owed(99, 100),
          "from the lowest to the highest");
    check(!ntasi_smc_charge_limit_owed(0, 100), "CL-3: never set");
    check(!ntasi_smc_charge_limit_owed(100, 100), "CL-3: set to no limit");
    check(!ntasi_smc_charge_limit_owed(80, 80), "CL-4: still in force");
    check(!ntasi_smc_charge_limit_owed(80, 90), "CL-4: another system's stays");
    check(!ntasi_smc_charge_limit_owed(9, 100) &&
              !ntasi_smc_charge_limit_owed(101, 100) &&
              !ntasi_smc_charge_limit_owed(0xffffffffu, 100),
          "CL-5: a damaged value is ignored");
}

/* -- the SoC's sleep (AppleSmcGpioCore.h W1..W12) ------------------------ */

#define ACC NTASI_SMC_WAKE_WORD_ACCEPTED
#define LATE NTASI_SMC_WAKE_WORD_LATE
#define WARNED NTASI_SMC_WAKE_WORD_WARNED
#define PMVC NTASI_SMC_WAKE_WORD_PMVC

static uint64_t wake_word(uint32_t wakes, uint64_t flags, uint32_t next_id)
{
    return ACC | wakes | flags |
           ((uint64_t)next_id << NTASI_SMC_WAKE_WORD_NEXT_ID_SHIFT);
}

/* Runs every owed action with the given outcome; returns them in order. */
static size_t wake_drain(struct ntasi_smc_wake *w, bool ok,
                         enum ntasi_smc_wake_action *out, size_t max)
{
    size_t n = 0;
    enum ntasi_smc_wake_action a;

    while ((a = ntasi_smc_wake_next(w)) != NTASI_SMC_WAKE_NONE && n < max) {
        out[n++] = a;
        ntasi_smc_wake_done(w, a, ok);
    }
    return n;
}

static void test_wake_word_layout(void)
{
    /* Aura's hv_s2r_smc.h: wakes 0..31, LATE 32, WARNED 33, PMVC 34,
     * next id 43..46, ACCEPTED 63; the keys as its KEY() packs them. */
    check(NTASI_SMC_WAKE_WORD_WAKES == 0xffffffffull, "wakes field");
    check(LATE == (1ull << 32) && WARNED == (1ull << 33) && PMVC == (1ull << 34),
          "flag bits");
    check(NTASI_SMC_WAKE_WORD_NEXT_ID_SHIFT == 43u, "next id field");
    check(ACC == (1ull << 63), "accepted bit");
    check(NTASI_SMC_KEY_MBSE == key4("MBSE") && NTASI_SMC_MBSE_WAKA == key4("waka") &&
              NTASI_SMC_KEY_PMVC == key4("pmVC") && NTASI_SMC_PMVC_WAKE == 0x100u,
          "W8 keys and values");
}

static void test_wake_refusals(void)
{
    struct ntasi_smc_wake w;

    /* W12, W3: nothing registered, no vote. */
    ntasi_smc_wake_init(&w);
    check(!ntasi_smc_wake_may_vote(&w, true, false), "W12 no vote unregistered");
    check(ntasi_smc_wake_next(&w) == NTASI_SMC_WAKE_NONE, "W12 nothing owed");

    /* W3: an Aura without op 7 answers 0; flags without ACCEPTED are ignored. */
    ntasi_smc_wake_word(&w, 0, true);
    check(!w.registered && !ntasi_smc_wake_may_vote(&w, true, false), "W3 answer 0");
    ntasi_smc_wake_word(&w, (wake_word(3, LATE | WARNED | PMVC, 5) & ~ACC), false);
    check(!w.registered && !w.known && ntasi_smc_wake_next(&w) == NTASI_SMC_WAKE_NONE,
          "W3 no ACCEPTED, nothing taken from the word");

    /* W3: accepted, no sleep yet: vote. */
    ntasi_smc_wake_word(&w, wake_word(0, 0, 0), true);
    check(w.registered && ntasi_smc_wake_may_vote(&w, true, false), "W3 accepted votes");
    /* W1/W2: the session must be up and owe no answer. */
    check(!ntasi_smc_wake_may_vote(&w, false, false), "W1 session down");
    check(!ntasi_smc_wake_may_vote(&w, true, true), "W2 answer owed");
    /* W3: registering 0 takes the vote away. */
    ntasi_smc_wake_unregistered(&w);
    check(!ntasi_smc_wake_may_vote(&w, true, false), "W3 unregistered");
    check(!ntasi_smc_wake_may_vote(NULL, true, false), "NULL state");
}

static void test_wake_plans(void)
{
    struct ntasi_smc_wake w;
    enum ntasi_smc_wake_action a[8];
    size_t n;

    /* W5: wakes = 0 is no sleep, even with flags. */
    ntasi_smc_wake_init(&w);
    ntasi_smc_wake_word(&w, wake_word(0, LATE | WARNED | PMVC, 7), false);
    check(ntasi_smc_wake_next(&w) == NTASI_SMC_WAKE_NONE, "W5 wakes 0 owes nothing");

    /* W7, W8: a clean sleep with both notices owed, not after a boot. */
    ntasi_smc_wake_word(&w, wake_word(1, WARNED | PMVC, 9), false);
    check(!ntasi_smc_wake_may_vote(&w, true, false), "W10 no vote while owed");
    n = wake_drain(&w, true, a, 8);
    check(n == 3 && a[0] == NTASI_SMC_WAKE_NEXT_ID && a[1] == NTASI_SMC_WAKE_WAKA &&
              a[2] == NTASI_SMC_WAKE_PMVC,
          "W7 then W8 waka then pmVC");
    check(w.next_id == 9, "W7 next id from the word");
    check(ntasi_smc_wake_may_vote(&w, true, false), "W10 votes once done");

    /* W5: the same word again (latched) does nothing. */
    ntasi_smc_wake_word(&w, wake_word(1, WARNED | PMVC, 9), false);
    check(ntasi_smc_wake_next(&w) == NTASI_SMC_WAKE_NONE, "W5 latched word acted on once");
    /* ... nor after a session boot. */
    ntasi_smc_wake_word(&w, wake_word(1, LATE | WARNED | PMVC, 9), true);
    check(ntasi_smc_wake_next(&w) == NTASI_SMC_WAKE_NONE, "W5 survives a restart");

    /* W5: equality, not order (Aura's count restarts after hibernation). */
    ntasi_smc_wake_word(&w, wake_word(1, PMVC, 0), false);
    check(ntasi_smc_wake_next(&w) == NTASI_SMC_WAKE_NONE, "W5 same count");
    ntasi_smc_wake_word(&w, wake_word(2, 0, 4), false);
    n = wake_drain(&w, true, a, 8);
    check(n == 1 && a[0] == NTASI_SMC_WAKE_NEXT_ID && w.next_id == 4, "W7 only an id");
    ntasi_smc_wake_word(&w, wake_word(1, PMVC, 2), false);
    n = wake_drain(&w, true, a, 8);
    check(n == 2 && a[0] == NTASI_SMC_WAKE_NEXT_ID && a[1] == NTASI_SMC_WAKE_PMVC,
          "W5 a lower count is a new sleep");
    check(w.next_id == 2, "W7 next id 2");

    /* W7: next id is 4 bits. */
    ntasi_smc_wake_word(&w, wake_word(3, 0, 15) | (1ull << 47), false);
    n = wake_drain(&w, true, a, 8);
    check(n == 1 && w.next_id == 15, "W7 next id 15, neighbour bits ignored");
}

static void test_wake_late(void)
{
    struct ntasi_smc_wake w;
    enum ntasi_smc_wake_action a[8];
    size_t n;

    /* W6: LATE restarts, no id (the boot starts its own count), then notices. */
    ntasi_smc_wake_init(&w);
    ntasi_smc_wake_word(&w, wake_word(0, 0, 0), true);
    ntasi_smc_wake_word(&w, wake_word(1, LATE | WARNED | PMVC, 6), false);
    check(ntasi_smc_wake_next(&w) == NTASI_SMC_WAKE_RESTART, "W6 restart first");
    ntasi_smc_wake_done(&w, NTASI_SMC_WAKE_RESTART, true);
    /* The restart's own registration reads the same latched word: no second restart. */
    ntasi_smc_wake_word(&w, wake_word(1, LATE | WARNED | PMVC, 6), true);
    n = wake_drain(&w, true, a, 8);
    check(n == 2 && a[0] == NTASI_SMC_WAKE_WAKA && a[1] == NTASI_SMC_WAKE_PMVC,
          "W6 one restart, then W8; no W7 after a boot");

    /* W6: a failed restart is still recorded; the next boot's registration is fresh. */
    ntasi_smc_wake_word(&w, wake_word(2, LATE, 3), false);
    check(ntasi_smc_wake_next(&w) == NTASI_SMC_WAKE_RESTART, "W6 restart owed");
    ntasi_smc_wake_done(&w, NTASI_SMC_WAKE_RESTART, false);
    check(ntasi_smc_wake_next(&w) == NTASI_SMC_WAKE_NONE, "W6 restart recorded before it is tried");
    check(!w.stuck, "W6 a failed restart is not a failed notice");
    ntasi_smc_wake_word(&w, wake_word(2, LATE, 3), true);
    check(ntasi_smc_wake_next(&w) == NTASI_SMC_WAKE_NONE, "W6 no restart after a boot");

    /* W6: LATE arriving first at a fresh registration (a boot before the look). */
    ntasi_smc_wake_word(&w, wake_word(3, LATE | WARNED, 1), true);
    n = wake_drain(&w, true, a, 8);
    check(n == 1 && a[0] == NTASI_SMC_WAKE_WAKA, "W6 fresh LATE: no restart, no id");

    /* W6: LATE owed, then a boot happens for another reason before it ran. */
    ntasi_smc_wake_word(&w, wake_word(4, LATE, 2), false);
    ntasi_smc_wake_word(&w, wake_word(4, LATE, 2), true);
    check(ntasi_smc_wake_next(&w) == NTASI_SMC_WAKE_NONE, "W6 a boot settles an owed restart");
    /* W7 likewise: an id owed, then a boot. */
    ntasi_smc_wake_word(&w, wake_word(5, 0, 2), false);
    ntasi_smc_wake_word(&w, wake_word(5, 0, 2), true);
    check(ntasi_smc_wake_next(&w) == NTASI_SMC_WAKE_NONE, "W7 a boot settles an owed id");
}

static void test_wake_failures(void)
{
    struct ntasi_smc_wake w;
    enum ntasi_smc_wake_action a[8];
    size_t n;
    uint32_t i;

    /* W8: a failed notice stays owed and is tried again, in order. */
    ntasi_smc_wake_init(&w);
    ntasi_smc_wake_word(&w, wake_word(1, WARNED | PMVC, 0), true);
    check(ntasi_smc_wake_next(&w) == NTASI_SMC_WAKE_WAKA, "W8 waka first");
    ntasi_smc_wake_done(&w, NTASI_SMC_WAKE_WAKA, false);
    check(ntasi_smc_wake_next(&w) == NTASI_SMC_WAKE_WAKA, "W8 waka again after a failure");
    check(!ntasi_smc_wake_may_vote(&w, true, false), "W10 no vote with waka owed");
    ntasi_smc_wake_done(&w, NTASI_SMC_WAKE_WAKA, true);
    check(ntasi_smc_wake_next(&w) == NTASI_SMC_WAKE_PMVC, "W8 then pmVC");

    /* W9: NTASI_SMC_WAKE_TRIES failures in all: stuck, nothing owed, never votes. */
    for (i = 2; i < NTASI_SMC_WAKE_TRIES; i++) {
        ntasi_smc_wake_done(&w, NTASI_SMC_WAKE_PMVC, false);
        check(!w.stuck && ntasi_smc_wake_next(&w) == NTASI_SMC_WAKE_PMVC, "W9 below the limit");
    }
    check(w.failures == NTASI_SMC_WAKE_TRIES - 1u, "W9 failures counted per sleep");
    /* a success does not reset the count within one sleep... */
    ntasi_smc_wake_word(&w, wake_word(1, WARNED | PMVC, 0), false);
    check(w.failures == NTASI_SMC_WAKE_TRIES - 1u, "W9 same sleep keeps its count");
    ntasi_smc_wake_done(&w, NTASI_SMC_WAKE_PMVC, false);
    check(w.stuck, "W9 stuck at the limit");
    check(ntasi_smc_wake_next(&w) == NTASI_SMC_WAKE_NONE, "W9 nothing more once stuck");
    check(!ntasi_smc_wake_may_vote(&w, true, false), "W9 never votes once stuck");
    /* W9: a later sleep does not unstick it either. */
    ntasi_smc_wake_word(&w, wake_word(2, 0, 0), true);
    check(w.stuck && !ntasi_smc_wake_may_vote(&w, true, false), "W9 until the driver loads again");
    ntasi_smc_wake_init(&w);
    check(!w.stuck, "W9 a new load starts clean");

    /* W9: a new sleep starts its own count. */
    ntasi_smc_wake_word(&w, wake_word(1, PMVC, 0), true);
    ntasi_smc_wake_done(&w, NTASI_SMC_WAKE_PMVC, false);
    ntasi_smc_wake_word(&w, wake_word(2, PMVC, 0), true);
    check(w.failures == 0u, "W9 count per sleep");
    n = wake_drain(&w, true, a, 8);
    check(n == 1 && a[0] == NTASI_SMC_WAKE_PMVC, "W9 new sleep's pmVC");

    /* An action that is not owed changes nothing. */
    ntasi_smc_wake_done(&w, NTASI_SMC_WAKE_WAKA, false);
    ntasi_smc_wake_done(&w, NTASI_SMC_WAKE_NONE, false);
    check(w.failures == 0u && !w.stuck, "done() for nothing owed is ignored");
    ntasi_smc_wake_done(NULL, NTASI_SMC_WAKE_WAKA, false);
    check(ntasi_smc_wake_next(NULL) == NTASI_SMC_WAKE_NONE, "NULL next");
}

static void test_wake_reload(void)
{
    struct ntasi_smc_wake w;
    enum ntasi_smc_wake_action a[8];
    size_t n;

    /* W11: a fresh load reads a word from an earlier sleep: notices only. */
    ntasi_smc_wake_init(&w);
    ntasi_smc_wake_word(&w, wake_word(4, LATE | WARNED | PMVC, 11), true);
    n = wake_drain(&w, true, a, 8);
    check(n == 2 && a[0] == NTASI_SMC_WAKE_WAKA && a[1] == NTASI_SMC_WAKE_PMVC,
          "W11 first word after a load: notices, no restart, no id");
    check(w.known && w.wakes == 4u, "W11 count kept");
    /* W3: the driver goes away and comes back (D0 exit/entry): owed work survives. */
    ntasi_smc_wake_word(&w, wake_word(5, WARNED, 0), false);
    ntasi_smc_wake_unregistered(&w);
    check(ntasi_smc_wake_next(&w) == NTASI_SMC_WAKE_NEXT_ID, "W3 owed survives unregistering");
    ntasi_smc_wake_word(&w, wake_word(5, WARNED, 0), true);
    check(ntasi_smc_wake_next(&w) == NTASI_SMC_WAKE_WAKA,
          "W3 the boot settles the id; the notice stays owed");
}

/* -- a lock hold (ntasi_smc_wake_sync) against a fake driver ------------- */

enum fake_call { CALL_OP7 = 1, CALL_BOOT, CALL_ID, CALL_WRITE, CALL_DELAY };

struct fake_driver {
    uint64_t shmem;         /* 0: session down */
    uint64_t next_shmem;    /* what a boot gives */
    uint64_t words[8];      /* op 7 answers, in turn; the last repeats */
    size_t word_count;
    size_t word_next;
    bool boot_ok;
    unsigned write_fails;   /* this many writes fail first */
    struct {
        enum fake_call call;
        uint64_t a;
        uint64_t b;
    } log[32];
    size_t n;
};

static void fake_log(struct fake_driver *d, enum fake_call call, uint64_t a, uint64_t b)
{
    check(d->n < 32, "fake log space");
    d->log[d->n].call = call;
    d->log[d->n].a = a;
    d->log[d->n].b = b;
    d->n++;
}

static uint64_t fake_smc_buffer(void *ctx, uint64_t pa)
{
    struct fake_driver *d = ctx;
    uint64_t word;

    fake_log(d, CALL_OP7, pa, 0);
    if (d->word_count == 0)
        return 0;
    word = d->words[d->word_next < d->word_count ? d->word_next : d->word_count - 1];
    d->word_next++;
    return pa ? word : 0;
}

static uint64_t fake_shmem(void *ctx)
{
    return ((struct fake_driver *)ctx)->shmem;
}

static bool fake_boot(void *ctx)
{
    struct fake_driver *d = ctx;

    fake_log(d, CALL_BOOT, 0, 0);
    d->shmem = d->boot_ok ? d->next_shmem : 0;
    return d->boot_ok;
}

static bool fake_set_next_id(void *ctx, uint8_t id)
{
    fake_log(ctx, CALL_ID, id, 0);
    return true;
}

static bool fake_write_u32(void *ctx, uint32_t key, uint32_t value)
{
    struct fake_driver *d = ctx;

    fake_log(d, CALL_WRITE, key, value);
    if (d->write_fails) {
        d->write_fails--;
        return false;
    }
    return true;
}

static void fake_delay_ms(void *ctx, uint32_t ms)
{
    fake_log(ctx, CALL_DELAY, ms, 0);
}

static const struct ntasi_smc_wake_ops fake_ops = {
    .smc_buffer = fake_smc_buffer,
    .shmem = fake_shmem,
    .boot = fake_boot,
    .set_next_id = fake_set_next_id,
    .write_u32 = fake_write_u32,
    .delay_ms = fake_delay_ms,
};

static void fake_reset(struct fake_driver *d, uint64_t shmem)
{
    memset(d, 0, sizeof(*d));
    d->shmem = shmem;
    d->next_shmem = shmem + 0x4000u;
    d->boot_ok = true;
}

static void fake_words(struct fake_driver *d, uint64_t a, uint64_t b)
{
    d->words[0] = a;
    d->words[1] = b;
    d->word_count = 2;
    d->word_next = 0;
}

static bool logged(const struct fake_driver *d, size_t i, enum fake_call call, uint64_t a,
                   uint64_t b)
{
    return i < d->n && d->log[i].call == call && d->log[i].a == a && d->log[i].b == b;
}

static void test_sync_registration(void)
{
    struct ntasi_smc_wake w;
    struct fake_driver d;

    /* W13: nothing to register while the session is down. */
    ntasi_smc_wake_init(&w);
    fake_reset(&d, 0);
    fake_words(&d, wake_word(0, 0, 0), wake_word(0, 0, 0));
    ntasi_smc_wake_booted(&w);
    ntasi_smc_wake_sync(&w, &fake_ops, &d, false);
    check(d.n == 0 && !w.registered, "W13 no op 7 without a session");

    /* W3: the first hold with a session registers it, once. */
    d.shmem = 0x30de70000u;
    ntasi_smc_wake_sync(&w, &fake_ops, &d, false);
    check(d.n == 1 && logged(&d, 0, CALL_OP7, 0x30de70000u, 0), "W3 registered at the next hold");
    check(w.registered && ntasi_smc_wake_may_vote(&w, true, false), "W3 accepted: votes");
    ntasi_smc_wake_sync(&w, &fake_ops, &d, false);
    ntasi_smc_wake_sync(&w, &fake_ops, &d, false);
    check(d.n == 1, "W13 one op 7 per boot, not per hold");

    /* W4: cold means look again, with the same buffer. */
    ntasi_smc_wake_sync(&w, &fake_ops, &d, true);
    check(d.n == 2 && logged(&d, 1, CALL_OP7, 0x30de70000u, 0), "W4 cold registers again");

    /* W13: an Aura without op 7 is asked once per boot, and never voted for. */
    ntasi_smc_wake_init(&w);
    fake_reset(&d, 0x30de70000u);
    ntasi_smc_wake_booted(&w);
    ntasi_smc_wake_sync(&w, &fake_ops, &d, false);
    ntasi_smc_wake_sync(&w, &fake_ops, &d, false);
    check(d.n == 1 && !w.registered && !ntasi_smc_wake_may_vote(&w, true, false),
          "W3, W13 old Aura: asked once, no vote");
    ntasi_smc_wake_ask(&w);
    ntasi_smc_wake_sync(&w, &fake_ops, &d, false);
    check(d.n == 2, "W13 a gate bound later asks again");

    /* W12: nothing asks without a reason. */
    ntasi_smc_wake_init(&w);
    fake_reset(&d, 0x30de70000u);
    ntasi_smc_wake_sync(&w, &fake_ops, &d, false);
    check(d.n == 0 && !ntasi_smc_wake_may_vote(&w, true, false), "W12 never asked: no op 7");
    ntasi_smc_wake_sync(NULL, &fake_ops, &d, true);
    ntasi_smc_wake_sync(&w, NULL, &d, true);
    check(d.n == 0, "NULL state or ops");
}

static void test_sync_wake(void)
{
    struct ntasi_smc_wake w;
    struct fake_driver d;

    /* W7, W8: a clean sleep with both notices owed, in Linux's order. */
    ntasi_smc_wake_init(&w);
    fake_reset(&d, 0x30de70000u);
    fake_words(&d, wake_word(0, 0, 0), wake_word(1, WARNED | PMVC, 5));
    ntasi_smc_wake_booted(&w);
    ntasi_smc_wake_sync(&w, &fake_ops, &d, false);
    ntasi_smc_wake_sync(&w, &fake_ops, &d, true);
    check(d.n == 6, "W7, W8 five steps after the sleep");
    check(logged(&d, 1, CALL_OP7, 0x30de70000u, 0), "W4 op 7 first");
    check(logged(&d, 2, CALL_ID, 5, 0), "W7 then the id");
    check(logged(&d, 3, CALL_WRITE, NTASI_SMC_KEY_MBSE, NTASI_SMC_MBSE_WAKA), "W8 waka");
    check(logged(&d, 4, CALL_DELAY, NTASI_SMC_WAKE_PMVC_DELAY_MS, 0), "W8 15 ms");
    check(logged(&d, 5, CALL_WRITE, NTASI_SMC_KEY_PMVC, NTASI_SMC_PMVC_WAKE), "W8 pmVC");
    check(ntasi_smc_wake_may_vote(&w, true, false), "W10 votes when done");
    ntasi_smc_wake_sync(&w, &fake_ops, &d, true);
    check(d.n == 7, "W5 a latched word is read, not acted on again");

    /* W6: LATE boots the session once and registers the new buffer as fresh. */
    ntasi_smc_wake_init(&w);
    fake_reset(&d, 0x30de70000u);
    fake_words(&d, wake_word(0, 0, 0), wake_word(1, LATE | WARNED, 3));
    ntasi_smc_wake_booted(&w);
    ntasi_smc_wake_sync(&w, &fake_ops, &d, false);
    ntasi_smc_wake_sync(&w, &fake_ops, &d, true);
    check(d.n == 5, "W6 four steps after a LATE sleep");
    check(logged(&d, 2, CALL_BOOT, 0, 0), "W6 restart");
    check(logged(&d, 3, CALL_OP7, 0x30de74000u, 0), "W6 the new buffer registered");
    check(logged(&d, 4, CALL_WRITE, NTASI_SMC_KEY_MBSE, NTASI_SMC_MBSE_WAKA),
          "W6, W8 waka after, and no id after a boot");
    check(ntasi_smc_wake_may_vote(&w, true, false), "W6 votes when done");

    /* W14: the restart's boot fails: no second try, no vote; the next boot is fresh. */
    ntasi_smc_wake_init(&w);
    fake_reset(&d, 0x30de70000u);
    fake_words(&d, wake_word(0, 0, 0), wake_word(1, LATE | PMVC, 3));
    ntasi_smc_wake_booted(&w);
    ntasi_smc_wake_sync(&w, &fake_ops, &d, false);
    d.boot_ok = false;
    ntasi_smc_wake_sync(&w, &fake_ops, &d, true);
    check(d.n == 4 && logged(&d, 2, CALL_BOOT, 0, 0), "W14 one boot tried");
    check(logged(&d, 3, CALL_OP7, 0, 0), "W14 the dead session's buffer is taken back");
    check(!ntasi_smc_wake_may_vote(&w, false, false) && !w.registered,
          "W14 down and unregistered after a failed restart");
    ntasi_smc_wake_sync(&w, &fake_ops, &d, false);
    ntasi_smc_wake_sync(&w, &fake_ops, &d, true);
    check(d.n == 4, "W14 no second restart, nothing without a session");
    d.shmem = 0x30de78000u; /* ensure-session booted it */
    ntasi_smc_wake_booted(&w);
    ntasi_smc_wake_sync(&w, &fake_ops, &d, false);
    check(d.n == 7 && logged(&d, 4, CALL_OP7, 0x30de78000u, 0) && logged(&d, 5, CALL_DELAY, 15, 0) &&
              logged(&d, 6, CALL_WRITE, NTASI_SMC_KEY_PMVC, NTASI_SMC_PMVC_WAKE),
          "W14 the next boot registers fresh and sends what is owed");
}

static void test_sync_failures(void)
{
    struct ntasi_smc_wake w;
    struct fake_driver d;

    /* W8: a failed waka stops the hold; the next hold tries it again, then pmVC. */
    ntasi_smc_wake_init(&w);
    fake_reset(&d, 0x30de70000u);
    fake_words(&d, wake_word(0, 0, 0), wake_word(1, LATE | WARNED | PMVC, 0));
    ntasi_smc_wake_booted(&w);
    ntasi_smc_wake_sync(&w, &fake_ops, &d, false);
    d.word_next = 1;
    ntasi_smc_wake_booted(&w); /* a fresh registration: no restart */
    d.write_fails = 1;
    ntasi_smc_wake_sync(&w, &fake_ops, &d, false);
    check(d.n == 3 && logged(&d, 2, CALL_WRITE, NTASI_SMC_KEY_MBSE, NTASI_SMC_MBSE_WAKA),
          "W8 a failed waka ends the hold");
    check(!ntasi_smc_wake_may_vote(&w, true, false), "W10 no vote with waka owed");
    ntasi_smc_wake_sync(&w, &fake_ops, &d, false);
    check(d.n == 6 && logged(&d, 3, CALL_WRITE, NTASI_SMC_KEY_MBSE, NTASI_SMC_MBSE_WAKA) &&
              logged(&d, 4, CALL_DELAY, 15, 0) &&
              logged(&d, 5, CALL_WRITE, NTASI_SMC_KEY_PMVC, NTASI_SMC_PMVC_WAKE),
          "W8 the next hold finishes, no op 7 needed");

    /* W9: three failures and the driver is stuck: nothing more is sent, ever. */
    ntasi_smc_wake_init(&w);
    fake_reset(&d, 0x30de70000u);
    fake_words(&d, wake_word(2, WARNED | PMVC, 0), wake_word(2, WARNED | PMVC, 0));
    ntasi_smc_wake_booted(&w);
    d.write_fails = 10;
    ntasi_smc_wake_sync(&w, &fake_ops, &d, false);
    ntasi_smc_wake_sync(&w, &fake_ops, &d, false);
    ntasi_smc_wake_sync(&w, &fake_ops, &d, false);
    check(w.stuck && d.n == 4, "W9 three tries, then stuck");
    ntasi_smc_wake_sync(&w, &fake_ops, &d, true);
    check(d.n == 5 && logged(&d, 4, CALL_OP7, 0x30de70000u, 0),
          "W9 stuck: a cold hold reads the word and sends nothing");
    check(!ntasi_smc_wake_may_vote(&w, true, false), "W9 stuck never votes");
}

static void test_sync_release(void)
{
    struct ntasi_smc_wake w;
    struct fake_driver d;

    /* W16: nothing owed: the release decides without a call. */
    ntasi_smc_wake_init(&w);
    fake_reset(&d, 0x30de70000u);
    fake_words(&d, wake_word(0, 0, 0), wake_word(0, 0, 0));
    ntasi_smc_wake_booted(&w);
    ntasi_smc_wake_sync(&w, &fake_ops, &d, false);
    check(d.n == 1 && ntasi_smc_wake_release(&w, &fake_ops, &d, true, false),
          "W16 registered: the release votes");
    check(d.n == 1, "W16 no op 7 at a release with nothing asked");
    check(!ntasi_smc_wake_release(&w, &fake_ops, &d, false, false), "W16 W1 session down");
    check(!ntasi_smc_wake_release(&w, &fake_ops, &d, true, true), "W16 W2 answer owed");

    /* W15: the session boots again inside the hold; the old registration does not count. */
    d.shmem = 0x30de74000u;
    ntasi_smc_wake_booted(&w);
    check(!ntasi_smc_wake_may_vote(&w, true, false), "W15 no vote while a registration is owed");
    check(ntasi_smc_wake_release(&w, &fake_ops, &d, true, false) && d.n == 2 &&
              logged(&d, 1, CALL_OP7, 0x30de74000u, 0),
          "W15 the release registers the new buffer, then votes");

    /* W15: a release that cannot register does not vote. */
    ntasi_smc_wake_booted(&w);
    d.shmem = 0;
    check(!ntasi_smc_wake_release(&w, &fake_ops, &d, true, false) && d.n == 2,
          "W15 session down at the release: no op 7, no vote");
    check(!ntasi_smc_wake_release(NULL, &fake_ops, &d, true, false) &&
              !ntasi_smc_wake_release(&w, NULL, &d, true, false),
          "NULL state or ops");

    /* W4: a cold hold with the session down is not forgotten. */
    ntasi_smc_wake_init(&w);
    fake_reset(&d, 0x30de70000u);
    fake_words(&d, wake_word(0, 0, 0), wake_word(1, WARNED, 0));
    ntasi_smc_wake_booted(&w);
    ntasi_smc_wake_sync(&w, &fake_ops, &d, false);
    d.shmem = 0;
    ntasi_smc_wake_sync(&w, &fake_ops, &d, true);
    check(d.n == 1, "W4 cold without a session: no op 7 yet");
    d.shmem = 0x30de70000u;
    ntasi_smc_wake_sync(&w, &fake_ops, &d, false);
    check(d.n == 4 && logged(&d, 1, CALL_OP7, 0x30de70000u, 0) && logged(&d, 2, CALL_ID, 0, 0) &&
              logged(&d, 3, CALL_WRITE, NTASI_SMC_KEY_MBSE, NTASI_SMC_MBSE_WAKA),
          "W4 the next hold with a session reads the word and sends what is owed");
}

static struct ntasi_smc_thermal_poll cool_standby(void)
{
    struct ntasi_smc_thermal_poll p = {
        .read_ok = true, .hot = false, .hotspot_decic = 450, .critical_streak = 0u,
        .fan_manual = false, .epoch = true, .role_up = true,
    };
    return p;
}

static bool stretched(struct ntasi_smc_thermal_poll p)
{
    struct ntasi_smc_thermal_cadence c = ntasi_smc_thermal_cadence(&p);

    return c.no_wake_ms != 0u;
}

static void test_thermal_cadence(void)
{
    struct ntasi_smc_thermal_poll p = cool_standby();
    struct ntasi_smc_thermal_cadence c = ntasi_smc_thermal_cadence(&p);
    unsigned bits;

    check(c.due_ms == NTASI_SMC_THERMAL_POLL_MS && c.no_wake_ms == NTASI_SMC_THERMAL_NO_WAKE_MS,
          "cool in standby: 2 s due, no-wake tolerance");
    check(NTASI_SMC_THERMAL_POLL_MS + NTASI_SMC_THERMAL_NO_WAKE_MS <= 30000u &&
              NTASI_SMC_THERMAL_POLL_MS + NTASI_SMC_THERMAL_NO_WAKE_MS > 10000u,
          "T5 bounded, and past Aura's 10 s alarm minimum");

    /* T1 */
    p = cool_standby(); p.read_ok = false;
    check(!stretched(p), "T1 no sensor read");
    p = cool_standby(); p.hot = true;
    c = ntasi_smc_thermal_cadence(&p);
    check(c.due_ms == NTASI_SMC_THERMAL_HOT_POLL_MS && c.no_wake_ms == 0u, "T1 hot: 1 s, no tolerance");
    p = cool_standby(); p.hotspot_decic = NTASI_SMC_FAN_START_DECIC;
    check(!stretched(p), "T1 at the fan's start line");
    p.hotspot_decic = NTASI_SMC_FAN_START_DECIC - 1;
    check(stretched(p), "T1 just below the fan's start line");
    p = cool_standby(); p.critical_streak = 1u;
    check(!stretched(p), "T1 critical streak counting");
    /* T2 */
    p = cool_standby(); p.fan_manual = true;
    check(!stretched(p), "T2 the driver moves a fan");
    /* T3 */
    p = cool_standby(); p.epoch = false;
    c = ntasi_smc_thermal_cadence(&p);
    check(c.due_ms == NTASI_SMC_THERMAL_POLL_MS && c.no_wake_ms == 0u, "T3 no epoch: today's cadence");
    p = cool_standby(); p.role_up = false;
    check(!stretched(p), "T3 the role cannot vote");
    c = ntasi_smc_thermal_cadence(NULL);
    check(c.due_ms == NTASI_SMC_THERMAL_POLL_MS && c.no_wake_ms == 0u, "T3 NULL: today's cadence");

    /* T3, T4 over every mix: the due time is today's, a tolerance only with all of it */
    for (bits = 0u; bits < 128u; bits++) {
        p.read_ok = (bits & 1u) != 0u;
        p.hot = (bits & 2u) != 0u;
        p.hotspot_decic = (bits & 4u) ? 900 : -50;
        p.critical_streak = (bits & 8u) ? 2u : 0u;
        p.fan_manual = (bits & 16u) != 0u;
        p.epoch = (bits & 32u) != 0u;
        p.role_up = (bits & 64u) != 0u;
        c = ntasi_smc_thermal_cadence(&p);
        check(c.due_ms == (p.hot ? NTASI_SMC_THERMAL_HOT_POLL_MS : NTASI_SMC_THERMAL_POLL_MS),
              "T4 the due time never moves");
        check((c.no_wake_ms != 0u) == (bits == (1u | 32u | 64u)),
              "T1..T3 a tolerance only when cool, read, fanless, in standby, with the role up");
        check(c.no_wake_ms == 0u || c.no_wake_ms == NTASI_SMC_THERMAL_NO_WAKE_MS, "T5 one bound");
    }
}

static void test_cooldown_hold(void)
{
    struct ntasi_smc_cooldown c = {0u, 0u};

    check(ntasi_smc_cooldown_ms_left(&c, 0u) == 0u, "cool-down: none at the start");
    check(ntasi_smc_cooldown_request(&c, 1000u) && c.requests == 1u, "cool-down: a new request");
    check(ntasi_smc_cooldown_ms_left(&c, 1000u) == NTASI_SMC_COOLDOWN_HOLD_MS,
          "cool-down: holds from its time");
    check(ntasi_smc_cooldown_ms_left(&c, 1000u + NTASI_SMC_COOLDOWN_HOLD_MS - 1u) == 1u,
          "cool-down: the last millisecond");
    check(ntasi_smc_cooldown_ms_left(&c, 1000u + NTASI_SMC_COOLDOWN_HOLD_MS) == 0u,
          "cool-down: over");
    /* asked again while it holds: from the last one, not a new one */
    check(!ntasi_smc_cooldown_request(&c, 21000u) && c.requests == 2u, "cool-down: asked again");
    check(ntasi_smc_cooldown_ms_left(&c, 31000u) == NTASI_SMC_COOLDOWN_HOLD_MS - 10000u,
          "cool-down: counts from the last request");
    /* after it ended, or after a long sleep, the next is a new one */
    check(ntasi_smc_cooldown_ms_left(&c, UINT64_C(86400000)) == 0u, "cool-down: a day later");
    check(ntasi_smc_cooldown_request(&c, UINT64_C(86400000)), "cool-down: new after the end");
    c.requests = UINT32_MAX;
    (void)ntasi_smc_cooldown_request(&c, UINT64_C(86400000));
    check(c.requests == UINT32_MAX, "cool-down: the count stops at its end");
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

static void test_thermal_pressure_decode(void)
{
    static const uint8_t zero[4] = { 0x00u, 0x00u, 0x00u, 0x00u };
    static const uint8_t be_1[4] = { 0x00u, 0x00u, 0x00u, 0x01u };
    static const uint8_t be_3[4] = { 0x00u, 0x00u, 0x00u, 0x03u };
    static const uint8_t be_16[4] = { 0x00u, 0x00u, 0x00u, 0x10u };
    static const uint8_t le_1[4] = { 0x01u, 0x00u, 0x00u, 0x00u };
    static const uint8_t le_2[4] = { 0x02u, 0x00u, 0x00u, 0x00u };
    static const uint8_t le_3[4] = { 0x03u, 0x00u, 0x00u, 0x00u };
    static const uint8_t le_16[4] = { 0x10u, 0x00u, 0x00u, 0x00u };

    check(ntasi_smc_decode_thermal_pressure(NULL) == 0u,
          "mTPL NULL input returns 0");
    check(ntasi_smc_decode_thermal_pressure(zero) == 0u,
          "mTPL zero decodes to 0");
    check(ntasi_smc_decode_thermal_pressure(be_1) == 1u,
          "mTPL big-endian 1");
    check(ntasi_smc_decode_thermal_pressure(be_3) == 3u,
          "mTPL big-endian 3");
    check(ntasi_smc_decode_thermal_pressure(be_16) == 16u,
          "mTPL big-endian 16 boundary");
    check(ntasi_smc_decode_thermal_pressure(le_1) == 1u,
          "mTPL little-endian 1 (not 0x01000000)");
    check(ntasi_smc_decode_thermal_pressure(le_2) == 2u,
          "mTPL little-endian 2 (not 0x02000000)");
    check(ntasi_smc_decode_thermal_pressure(le_3) == 3u,
          "mTPL little-endian 3");
    check(ntasi_smc_decode_thermal_pressure(le_16) == 16u,
          "mTPL little-endian 16");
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
    test_charge_limit_restore();
    test_wake_word_layout();
    test_wake_refusals();
    test_wake_plans();
    test_wake_late();
    test_wake_failures();
    test_wake_reload();
    test_sync_registration();
    test_sync_wake();
    test_sync_failures();
    test_sync_release();
    test_thermal_cadence();
    test_cooldown_hold();
    test_mmio_window_classification();
    test_thermal_pressure_decode();
    printf("AppleSmcGpioCore: pin/key policy contract passed\n");
    return 0;
}
