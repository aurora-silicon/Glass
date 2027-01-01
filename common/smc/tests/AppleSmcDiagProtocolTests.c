/* SPDX-License-Identifier: MIT */
#include "../AppleSmcDiagProtocol.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(bool cond, const char *what)
{
    if (!cond) {
        fprintf(stderr, "common-smc: FAIL: %s\n", what);
        exit(1);
    }
}

static void test_abi_layout(void)
{
    check(APPLE_SMC_DIAG_IOCTL == 0x00480008u, "IOCTL code literal");
    check(sizeof(APPLE_SMCGPIO_DIAG_IN) == 24u, "DIAG_IN v3 size");
    check(offsetof(APPLE_SMCGPIO_DIAG_IN, FanIndex) == APPLE_SMCGPIO_DIAG_IN_V2_SIZE,
          "DIAG_IN v2 size matches offset of FanIndex");
    check(sizeof(APPLE_SMCGPIO_DIAG_OUT) == 80u, "DIAG_OUT size");
    check(offsetof(APPLE_SMCGPIO_DIAG_OUT, ShmemAddress) == 8u, "ShmemAddress offset");
    check(offsetof(APPLE_SMCGPIO_DIAG_OUT, ConnectedMask) == 24u, "ConnectedMask offset");
    check(offsetof(APPLE_SMCGPIO_DIAG_OUT, Data) == 36u, "Data offset");
    check(offsetof(APPLE_SMCGPIO_DIAG_OUT, KeySize) == 68u, "KeySize offset");
    check(offsetof(APPLE_SMCGPIO_DIAG_OUT, KeyTypeCode) == 72u, "KeyTypeCode offset");
    check(offsetof(APPLE_SMCGPIO_DIAG_OUT, KeyFlags) == 76u, "KeyFlags offset");
}

static void test_float_bits_to_deci_c(void)
{
    int32_t dc = -999;

    /* NULL output pointer rejected */
    check(!AppleSmcFloatBitsToDeciC(0x42200000u, NULL), "NULL out rejected");

    /* Zero, -0.0, subnormals, negatives, Inf, NaN rejected and leave *out untouched */
    check(!AppleSmcFloatBitsToDeciC(0x00000000u, &dc) && dc == -999, "+0.0 rejected");
    check(!AppleSmcFloatBitsToDeciC(0x80000000u, &dc) && dc == -999, "-0.0 rejected");
    check(!AppleSmcFloatBitsToDeciC(0x00000001u, &dc) && dc == -999, "min subnormal rejected");
    check(!AppleSmcFloatBitsToDeciC(0x007FFFFFu, &dc) && dc == -999, "max subnormal rejected");
    check(!AppleSmcFloatBitsToDeciC(0xC0800000u, &dc) && dc == -999, "-4.0 rejected");
    check(!AppleSmcFloatBitsToDeciC(0xC2200000u, &dc) && dc == -999, "-40.0 rejected");
    check(!AppleSmcFloatBitsToDeciC(0x7F800000u, &dc) && dc == -999, "+Inf rejected");
    check(!AppleSmcFloatBitsToDeciC(0xFF800000u, &dc) && dc == -999, "-Inf rejected");
    check(!AppleSmcFloatBitsToDeciC(0x7FC00000u, &dc) && dc == -999, "qNaN rejected");
    check(!AppleSmcFloatBitsToDeciC(0x7F800001u, &dc) && dc == -999, "sNaN rejected");

    /* Out-of-range finite positive values rejected */
    check(!AppleSmcFloatBitsToDeciC(0x407FFFFFu, &dc) && dc == -999, "3.9999998 (exp < 2) rejected");
    check(!AppleSmcFloatBitsToDeciC(0x40800000u, &dc) && dc == -999, "4.0 (< 5.0 C) rejected");
    check(!AppleSmcFloatBitsToDeciC(0x409CCCCDu, &dc) && dc == -999, "4.9 (< 5.0 C) rejected");
    check(!AppleSmcFloatBitsToDeciC(0x4316199Au, &dc) && dc == -999, "150.1 (> 150.0 C) rejected");
    check(!AppleSmcFloatBitsToDeciC(0x43480000u, &dc) && dc == -999, "200.0 rejected");
    check(!AppleSmcFloatBitsToDeciC(0x44000000u, &dc) && dc == -999, "512.0 (exp > 8) rejected");
    check(!AppleSmcFloatBitsToDeciC(0x7F7FFFFFu, &dc) && dc == -999, "FLT_MAX rejected");

    /* Exact boundary and rounding cases */
    check(AppleSmcFloatBitsToDeciC(0x40A00000u, &dc) && dc == 50, "5.0 C -> 50");
    check(AppleSmcFloatBitsToDeciC(0x41133333u, &dc) && dc == 92, "9.2 C -> 92");
    check(AppleSmcFloatBitsToDeciC(0x41700000u, &dc) && dc == 150, "15.0 C -> 150");
    check(AppleSmcFloatBitsToDeciC(0x422B0000u, &dc) && dc == 428, "42.75 C rounds half-up -> 428");
    check(AppleSmcFloatBitsToDeciC(0x42B90000u, &dc) && dc == 925, "92.5 C -> 925");
    check(AppleSmcFloatBitsToDeciC(0x43070000u, &dc) && dc == 1350, "135.0 C -> 1350");
    check(AppleSmcFloatBitsToDeciC(0x43160000u, &dc) && dc == 1500, "150.0 C -> 1500");
}

static void test_cooldown_reply(void)
{
    APPLE_SMCGPIO_DIAG_OUT out;

    memset(&out, 0, sizeof(out));
    out.Data[0] = 0x30u;
    out.Data[1] = 0x75u;
    out.Data[4] = 7u;
    check(APPLE_SMCGPIO_DIAG_GET_COOLDOWN == 11u, "GET_COOLDOWN function literal");
    check(AppleSmcCooldownMsLeft(NULL) == 0u, "cool-down: no reply");
    check(AppleSmcCooldownMsLeft(&out) == 0u, "cool-down: a reply without a size");
    out.Size = 4u;
    check(AppleSmcCooldownMsLeft(&out) == 0u, "cool-down: a short reply");
    out.Size = APPLE_SMC_COOLDOWN_REPLY_SIZE;
    check(AppleSmcCooldownMsLeft(&out) == 30000u, "cool-down: 30000 ms, little-endian");
    {
        const uint64_t until = AppleSmcCooldownUntil(30000u, 5000u);

        check(AppleSmcCooldownHolds(until, 5000u) && AppleSmcCooldownHolds(until, 34999u), "cool-down: holds without a new answer");
        check(!AppleSmcCooldownHolds(until, 35000u), "cool-down: ends by the clock");
        check(!AppleSmcCooldownHolds(AppleSmcCooldownUntil(0u, 5000u), 5000u), "cool-down: an answer of 0 ends it");
        check(!AppleSmcCooldownHolds(0u, 0u), "cool-down: none at the start");
    }
}

int main(void)
{
    test_abi_layout();
    test_float_bits_to_deci_c();
    test_cooldown_reply();
    printf("common-smc: diag protocol ABI + float-to-deciC contract passed\n");
    return 0;
}
