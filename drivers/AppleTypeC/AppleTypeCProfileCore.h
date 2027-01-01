/* SPDX-License-Identifier: MIT */
#ifndef AURORA_APPLE_TYPEC_PROFILE_CORE_H
#define AURORA_APPLE_TYPEC_PROFILE_CORE_H

/*
 * Portable, WDK-free multi-SoC profile selector for AppleTypeC.
 *
 * Unrecognized SoCs (including M1/M2 I2C CD321x machines and unverified future
 * silicon) MUST fail closed instead of silently aliasing to another chip's
 * PIPEHANDLER, USB2PHY, DP crossbar, and SPMI/Ace3 register map.
 */

#include <stdint.h>

typedef enum _APPLE_TYPEC_PROFILE_ID {
    AppleTypeCProfileNone = 0,
    AppleTypeCProfileT8122,
    AppleTypeCProfileT6030,
    AppleTypeCProfileT6031,
    AppleTypeCProfileT8132,
    AppleTypeCProfileT6040,
    AppleTypeCProfileT8142,
    AppleTypeCProfileT6050,
    AppleTypeCProfileT8152,
} APPLE_TYPEC_PROFILE_ID;

static __inline APPLE_TYPEC_PROFILE_ID
AppleTypeCSelectProfileId(uint32_t ChipId)
{
    switch (ChipId) {
    case 0x8142u:
        return AppleTypeCProfileT8142;
    case 0x6050u:
    case 0x6051u:
        return AppleTypeCProfileT6050;
    case 0x8122u:
        return AppleTypeCProfileT8122;
    case 0x8132u:
        return AppleTypeCProfileT8132;
    case 0x6040u:
    case 0x6041u:
        return AppleTypeCProfileT6040;
    case 0x8152u:
        return AppleTypeCProfileT8152;
    case 0x6030u:
        return AppleTypeCProfileT6030;
    case 0x6031u:
    case 0x6034u:
        return AppleTypeCProfileT6031;
    default:
        return AppleTypeCProfileNone;
    }
}

#endif /* AURORA_APPLE_TYPEC_PROFILE_CORE_H */
