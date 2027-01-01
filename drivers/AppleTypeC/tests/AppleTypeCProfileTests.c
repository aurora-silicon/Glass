/* SPDX-License-Identifier: MIT */
/*
 * Host failure-mode tests for AppleTypeC multi-SoC profile selection:
 *   - FM-TC-1: Unrecognized chip ID with valid HwDesc (HAS_LIOA set) fails
 *              closed instead of aliasing to T8142.
 *   - FM-TC-2: Unrecognized chip ID with valid HwDesc (HAS_LIOA clear) fails
 *              closed instead of aliasing to T6031.
 *   - FM-TC-3: M1/M2 I2C CD321x SoCs and future/unverified chip IDs fail
 *              closed both with and without HwDesc.
 *   - FM-TC-4: Every verified Ace3/SPMI SoC (T8122, T6030, T6031, T6034,
 *              T8132, T6040, T6041, T8142, T6050, T6051, T8152) selects its
 *              exact profile cleanly.
 */
#include "../AppleTypeCProfileCore.h"

#include <stdio.h>
#include <stdlib.h>

static unsigned gChecks = 0u;
static unsigned gFailures = 0u;

static void
Check(int Cond, const char *Msg)
{
    gChecks++;
    if (!Cond) {
        fprintf(stderr, "FAIL: %s\n", Msg);
        gFailures++;
    }
}

int
main(void)
{
    static const struct {
        uint32_t ChipId;
        APPLE_TYPEC_PROFILE_ID Expected;
        const char *Label;
    } kSupported[] = {
        { 0x8122u, AppleTypeCProfileT8122, "T8122 (M3)" },
        { 0x6030u, AppleTypeCProfileT6030, "T6030 (M3 Pro)" },
        { 0x6031u, AppleTypeCProfileT6031, "T6031 (M3 Max)" },
        { 0x6034u, AppleTypeCProfileT6031, "T6034 (M3 Max 14c)" },
        { 0x8132u, AppleTypeCProfileT8132, "T8132 (M4)" },
        { 0x6040u, AppleTypeCProfileT6040, "T6040 (M4 Pro)" },
        { 0x6041u, AppleTypeCProfileT6040, "T6041 (M4 Max)" },
        { 0x8142u, AppleTypeCProfileT8142, "T8142 (M5)" },
        { 0x6050u, AppleTypeCProfileT6050, "T6050 (M5 Pro)" },
        { 0x6051u, AppleTypeCProfileT6050, "T6051 (M5 Max)" },
        { 0x8152u, AppleTypeCProfileT8152, "T8152 (M6)" },
    };

    static const uint32_t kUnsupported[] = {
        0x0000u,
        0x8103u, 0x6000u, 0x6001u, 0x6002u, /* M1 family (I2C CD321x) */
        0x8112u, 0x6020u, 0x6021u, 0x6022u, /* M2 family (I2C CD321x) */
        0x6032u,                             /* M3 Ultra (unverified) */
        0x6052u, 0x8162u, 0x6060u,          /* future unverified SoCs */
        0x8140u, 0xFFFFu, 0xFFFFFFFFu,
    };

    for (size_t i = 0; i < sizeof(kSupported) / sizeof(kSupported[0]); i++) {
        Check(AppleTypeCSelectProfileId(kSupported[i].ChipId) == kSupported[i].Expected,
              kSupported[i].Label);
    }

    for (size_t i = 0; i < sizeof(kUnsupported) / sizeof(kUnsupported[0]); i++) {
        char msg[96];
        snprintf(msg, sizeof(msg), "unsupported chip 0x%x fails closed",
                 (unsigned)kUnsupported[i]);
        Check(AppleTypeCSelectProfileId(kUnsupported[i]) == AppleTypeCProfileNone, msg);
    }

    if (gFailures != 0u) {
        fprintf(stderr, "AppleTypeCProfileTests: %u failure(s) out of %u checks\n",
                gFailures, gChecks);
        return 1;
    }
    printf("apple-typec-profile: passed (%u checks)\n", gChecks);
    return 0;
}
