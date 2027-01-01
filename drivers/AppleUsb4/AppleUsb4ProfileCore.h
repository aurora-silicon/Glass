/* SPDX-License-Identifier: MIT */
#ifndef AURORA_APPLE_USB4_PROFILE_CORE_H
#define AURORA_APPLE_USB4_PROFILE_CORE_H

/*
 * Portable, WDK-free multi-SoC profile selector for AppleUsb4.
 *
 * Unrecognized SoCs MUST fail closed instead of silently aliasing to T6031 or
 * T8142 PMGR/CIO-reset/LSTX/ACIO layouts.
 */

#include <stdint.h>

/* Matches AURA_USBC_HW_DESC_FLAG_ACIO_V1 in AppleTypeCIoctl.h. */
#define APPLE_USB4_HW_DESC_FLAG_ACIO_V1 (1u << 1)

typedef enum _APPLE_USB4_PROFILE_ID {
    AppleUsb4ProfileNone = 0,
    AppleUsb4ProfileT6030,
    AppleUsb4ProfileT6031,
    AppleUsb4ProfileT8142,
    AppleUsb4ProfileT6050,
    AppleUsb4ProfileT8152,
} APPLE_USB4_PROFILE_ID;

static __inline APPLE_USB4_PROFILE_ID
AppleUsb4SelectProfileId(uint32_t ChipId, int HasHwDesc, uint32_t HwDescFlags)
{
    switch (ChipId) {
    case 0x8142u:
        return AppleUsb4ProfileT8142;
    case 0x6050u:
    case 0x6051u:
        return AppleUsb4ProfileT6050;
    case 0x6030u:
        return AppleUsb4ProfileT6030;
    case 0x8152u:
        return AppleUsb4ProfileT8152;
    case 0x6031u:
    case 0x6034u:
    case 0x8122u:
        return AppleUsb4ProfileT6031;
    case 0x8132u:
    case 0x6040u:
    case 0x6041u:
        if (HasHwDesc != 0 && (HwDescFlags & APPLE_USB4_HW_DESC_FLAG_ACIO_V1) == 0u) {
            return AppleUsb4ProfileT8142;
        }
        return AppleUsb4ProfileT6031;
    default:
        return AppleUsb4ProfileNone;
    }
}

#endif /* AURORA_APPLE_USB4_PROFILE_CORE_H */
