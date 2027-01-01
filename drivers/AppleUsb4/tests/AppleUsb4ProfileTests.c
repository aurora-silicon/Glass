/* SPDX-License-Identifier: MIT */
/*
 * Host failure-mode tests for AppleUsb4 multi-SoC profile selection:
 *   - FM-U4-1: Unrecognized chip ID with valid HwDesc (ACIO_V1 set) fails
 *              closed instead of aliasing to T6031.
 *   - FM-U4-2: Unrecognized chip ID with valid HwDesc (ACIO_V1 clear) fails
 *              closed instead of aliasing to T8142.
 *   - FM-U4-3: M1/M2 SoCs and future/unverified chip IDs fail closed both
 *              with and without HwDesc.
 *   - FM-U4-4: Every verified USB4 SoC (T8122, T6030, T6031, T6034, T8132,
 *              T6040, T6041, T8142, T6050, T6051, T8152) selects its exact
 *              profile cleanly, including ACIO_V1 dispatch on M4 chips.
 */
#include "../AppleUsb4ProfileCore.h"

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
        APPLE_USB4_PROFILE_ID Expected;
        const char *Label;
    } kFixedSupported[] = {
        { 0x8142u, AppleUsb4ProfileT8142, "T8142 (M5)" },
        { 0x6050u, AppleUsb4ProfileT6050, "T6050 (M5 Pro)" },
        { 0x6051u, AppleUsb4ProfileT6050, "T6051 (M5 Max)" },
        { 0x6030u, AppleUsb4ProfileT6030, "T6030 (M3 Pro)" },
        { 0x8152u, AppleUsb4ProfileT8152, "T8152 (M6)" },
        { 0x6031u, AppleUsb4ProfileT6031, "T6031 (M3 Max)" },
        { 0x6034u, AppleUsb4ProfileT6031, "T6034 (M3 Max 14c)" },
        { 0x8122u, AppleUsb4ProfileT6031, "T8122 (M3)" },
    };

    static const uint32_t kM4Chips[] = { 0x8132u, 0x6040u, 0x6041u };

    static const uint32_t kUnsupported[] = {
        0x0000u,
        0x8103u, 0x6000u, 0x6001u, 0x6002u, /* M1 family */
        0x8112u, 0x6020u, 0x6021u, 0x6022u, /* M2 family */
        0x6032u,                             /* M3 Ultra (unverified) */
        0x6052u, 0x8162u, 0x6060u,          /* future unverified SoCs */
        0x8140u, 0xFFFFu, 0xFFFFFFFFu,
    };

    for (size_t i = 0; i < sizeof(kFixedSupported) / sizeof(kFixedSupported[0]); i++) {
        Check(AppleUsb4SelectProfileId(kFixedSupported[i].ChipId, 0, 0u) ==
                  kFixedSupported[i].Expected,
              kFixedSupported[i].Label);
        Check(AppleUsb4SelectProfileId(kFixedSupported[i].ChipId, 1, 0u) ==
                  kFixedSupported[i].Expected,
              kFixedSupported[i].Label);
        Check(AppleUsb4SelectProfileId(kFixedSupported[i].ChipId, 1,
                                       APPLE_USB4_HW_DESC_FLAG_ACIO_V1) ==
                  kFixedSupported[i].Expected,
              kFixedSupported[i].Label);
    }

    for (size_t i = 0; i < sizeof(kM4Chips) / sizeof(kM4Chips[0]); i++) {
        Check(AppleUsb4SelectProfileId(kM4Chips[i], 0, 0u) == AppleUsb4ProfileT6031,
              "M4 without HwDesc defaults to ACIO v1 T6031 profile");
        Check(AppleUsb4SelectProfileId(kM4Chips[i], 1, APPLE_USB4_HW_DESC_FLAG_ACIO_V1) ==
                  AppleUsb4ProfileT6031,
              "M4 with ACIO_V1 flag selects T6031 profile");
        Check(AppleUsb4SelectProfileId(kM4Chips[i], 1, 0u) == AppleUsb4ProfileT8142,
              "M4 without ACIO_V1 flag selects T8142 layout profile");
    }

    for (size_t i = 0; i < sizeof(kUnsupported) / sizeof(kUnsupported[0]); i++) {
        char msg[128];
        snprintf(msg, sizeof(msg), "unsupported chip 0x%x fails closed (no HwDesc)",
                 (unsigned)kUnsupported[i]);
        Check(AppleUsb4SelectProfileId(kUnsupported[i], 0, 0u) == AppleUsb4ProfileNone, msg);

        snprintf(msg, sizeof(msg), "unsupported chip 0x%x fails closed (HwDesc ACIO_V1=1)",
                 (unsigned)kUnsupported[i]);
        Check(AppleUsb4SelectProfileId(kUnsupported[i], 1, APPLE_USB4_HW_DESC_FLAG_ACIO_V1) ==
                  AppleUsb4ProfileNone,
              msg);

        snprintf(msg, sizeof(msg), "unsupported chip 0x%x fails closed (HwDesc ACIO_V1=0)",
                 (unsigned)kUnsupported[i]);
        Check(AppleUsb4SelectProfileId(kUnsupported[i], 1, 0u) == AppleUsb4ProfileNone, msg);
    }

    if (gFailures != 0u) {
        fprintf(stderr, "AppleUsb4ProfileTests: %u failure(s) out of %u checks\n",
                gFailures, gChecks);
        return 1;
    }
    printf("apple-usb4-profile: passed (%u checks)\n", gChecks);
    return 0;
}
