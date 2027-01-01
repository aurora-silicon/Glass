/* SPDX-License-Identifier: MIT */
#ifndef AURORA_COMMON_SMC_DIAG_PROTOCOL_H
#define AURORA_COMMON_SMC_DIAG_PROTOCOL_H

/*
 * Shared Apple SMC diagnostic IOCTL contract (served by AppleSmcGpio on
 * GUID_DEVINTERFACE_APPLE_SMC).
 *
 * Portable across WDK kernel drivers, Win32 tools, and freestanding C11 host
 * tests.  drivers/AppleSmcGpio/AppleSmcGpioIoctl.h re-exports this header so
 * existing consumers keep working unchanged.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(_MSC_VER)
#define APPLE_SMC_PROTO_INLINE static __inline
#else
#define APPLE_SMC_PROTO_INLINE static inline
#endif

/*
 * IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION:
 *   CTL_CODE(FILE_DEVICE_GPIO (0x48), 0x2, METHOD_BUFFERED, FILE_ANY_ACCESS)
 * Served ahead of GpioClx by AppleSmcGpio's WDM DEVICE_CONTROL preprocess on
 * GUID_DEVINTERFACE_APPLE_SMC handles.
 */
#define APPLE_SMC_DIAG_IOCTL 0x00480008u

/* {7f3ea6f2-96a4-4c0f-b6a8-2a8a55e0be26} -- byte-identical to
 * GUID_DEVINTERFACE_APPLE_SMC in drivers/AppleSmc/AppleSmcIoctl.h. */
#define APPLE_SMC_INTERFACE_GUID_INIT \
    { 0x7f3ea6f2u, 0x96a4u, 0x4c0fu, \
      { 0xb6u, 0xa8u, 0x2au, 0x8au, 0x55u, 0xe0u, 0xbeu, 0x26u } }

#if defined(GUID_DEFINED) || defined(_NTDDK_) || defined(_WDMDDK_) || defined(_NTIFS_) || defined(_WINNT_)
#if defined(__clang__) || defined(__GNUC__)
__attribute__((unused))
#endif
static const GUID kAppleSmcInterfaceGuid = APPLE_SMC_INTERFACE_GUID_INIT;
#endif

#define APPLE_SMCGPIO_DIAG_VERSION 3u
/* Version 2 (READ_KEY/GET_KEY_INFO/GET_STATUS, the smaller input struct)
 * remains accepted forever: the deployed battery miniport speaks it. */
#define APPLE_SMCGPIO_DIAG_VERSION_MIN 2u

#define APPLE_SMCGPIO_DIAG_GET_STATUS 1u
#define APPLE_SMCGPIO_DIAG_READ_KEY 2u
/*
 * Added at version 2 for the battery miniport.  Its decoder refuses any
 * payload whose width is not the one that key has always had, so the caller
 * must learn the width from the firmware rather than invent it: a key whose
 * size changed is a key whose meaning we no longer know.
 */
#define APPLE_SMCGPIO_DIAG_GET_KEY_INFO 3u
/*
 * Added at version 3: fan control.  The ONLY writable objects on this
 * surface are the fan target/mode keys of fans the firmware itself
 * enumerates (F<n>Tg flt, F<n>Md ui8, n < FNum); the target is clamped into
 * the firmware's own [F<n>Mn, F<n>Mx] envelope, read live per call.
 */
#define APPLE_SMCGPIO_DIAG_SET_FAN_TARGET 4u
#define APPLE_SMCGPIO_DIAG_SET_FAN_AUTO 5u
/*
 * Added at version 3: walk the SMC key directory so a monitor can enumerate
 * every sensor the firmware publishes rather than probing a fixed list.
 */
#define APPLE_SMCGPIO_DIAG_GET_KEY_BY_INDEX 6u
/*
 * Added at version 3: battery charge limiting (percent 0..100 in Size).  The
 * SMC can lose the limit over a restart, so the driver keeps the last one set
 * here (Parameters\ChargeLimitPercent) and puts it back at a start that finds
 * no limit.
 */
#define APPLE_SMCGPIO_DIAG_SET_CHARGE_LIMIT 7u
/*
 * Added at version 3 (driver 0.7.5.0): drive the board's multitouch reset line
 * (Key[0] = 0 asserts, 1 releases; active-low).
 */
#define APPLE_SMCGPIO_DIAG_SET_MTP_RESET 8u
/*
 * Added at version 3 (driver 0.7.9.0): control board DP-to-HDMI converter
 * power rails discovered from live ADT /arm-io/dp2hdmi-gpio0.
 *   Key[0] == 1: query prior HDMI +5 V latch, then enable PCON + HDMI +5 V.
 *   Key[0] == 0: disable HDMI +5 V and PCON power.
 *   Key[0] == 2: read-only query of HDMI +5 V latch into Data[0..7].
 */
#define APPLE_SMCGPIO_DIAG_SET_DP2HDMI_POWER 9u
/*
 * Added at version 3: tell the SMC the machine's power mode, APPLE_SMC_POWER_MODE_* in Size. The driver
 * writes the record itself, and only when the firmware's own key has the record's size.
 */
#define APPLE_SMCGPIO_DIAG_SET_POWER_MODE 10u
#define APPLE_SMC_POWER_MODE_AUTOMATIC 0u
#define APPLE_SMC_POWER_MODE_LOW       1u
/*
 * Added at version 3 (driver 0.7.17.0): has the SMC asked for a cool-down?
 * Size = APPLE_SMC_COOLDOWN_REPLY_SIZE, little-endian in Data:
 *   Data[0..3]: how many milliseconds the request still holds, 0 for none;
 *   Data[4..7]: how many requests came since the driver started.
 * An older driver refuses it with STATUS_INVALID_DEVICE_REQUEST.
 */
#define APPLE_SMCGPIO_DIAG_GET_COOLDOWN 11u
#define APPLE_SMC_COOLDOWN_REPLY_SIZE 8u

typedef struct _APPLE_SMCGPIO_DIAG_IN {
    uint32_t Version;  /* APPLE_SMCGPIO_DIAG_VERSION (2 accepted for v2 fns) */
    uint32_t Function; /* APPLE_SMCGPIO_DIAG_* */
    uint8_t  Key[4];   /* READ_KEY and GET_KEY_INFO only */
    uint32_t Size;     /* READ_KEY: 1..32; SET_CHARGE_LIMIT: percent 0..100 */
    /* Version 3 fields; v2 callers send the struct without them. */
    uint32_t FanIndex;      /* SET_FAN_* only, < firmware FNum */
    uint32_t TargetRpmBits; /* SET_FAN_TARGET only, float32 RPM bit pattern */
} APPLE_SMCGPIO_DIAG_IN, *PAPPLE_SMCGPIO_DIAG_IN;

/* Size of the version-2 input struct (through Size), for compatibility. */
#define APPLE_SMCGPIO_DIAG_IN_V2_SIZE 16u

#define APPLE_SMCGPIO_DIAG_MAX_READ 32u

typedef struct _APPLE_SMCGPIO_DIAG_OUT {
    uint32_t SessionUp;
    uint32_t Crashed;
    uint64_t ShmemAddress;
    uint32_t NotificationCount;
    uint32_t LastResultCode;
    uint64_t ConnectedMask;
    uint32_t Size;                              /* READ_KEY only */
    uint8_t  Data[APPLE_SMCGPIO_DIAG_MAX_READ]; /* READ_KEY only */
    /* GET_KEY_INFO only: the firmware's own width and type for the key. */
    uint32_t KeySize;
    uint8_t  KeyTypeCode[4];                    /* four ASCII, e.g. "ui16" */
    uint32_t KeyFlags;
} APPLE_SMCGPIO_DIAG_OUT, *PAPPLE_SMCGPIO_DIAG_OUT;

/* The milliseconds a GET_COOLDOWN reply says the request still holds; a reply of any other shape
 * is no request. */
APPLE_SMC_PROTO_INLINE uint32_t
AppleSmcCooldownMsLeft(const APPLE_SMCGPIO_DIAG_OUT *Out)
{
    if (Out == NULL || Out->Size != APPLE_SMC_COOLDOWN_REPLY_SIZE)
        return 0u;
    return (uint32_t)Out->Data[0] | ((uint32_t)Out->Data[1] << 8) |
           ((uint32_t)Out->Data[2] << 16) | ((uint32_t)Out->Data[3] << 24);
}

/*
 * When the request with MsLeft to go ends, and whether it still holds.  Both on one clock, in ms,
 * which goes on through a sleep.
 */
APPLE_SMC_PROTO_INLINE uint64_t
AppleSmcCooldownUntil(uint32_t MsLeft, uint64_t NowMs)
{
    return MsLeft != 0u ? NowMs + MsLeft : 0u;
}

APPLE_SMC_PROTO_INLINE int
AppleSmcCooldownHolds(uint64_t UntilMs, uint64_t NowMs)
{
    return NowMs < UntilMs;
}

/*
 * Pure-integer IEEE-754 binary32 -> deci-Celsius (tenths of a degree C)
 * converter for SMC temperature/power float keys, avoiding kernel FPU use.
 *
 * Accepts positive finite readings whose rounded value lies in [50, 1500]
 * (5.0 C .. 150.0 C).  Rejects NULL output, negative values, zero/subnormals,
 * Inf/NaN, and out-of-range values without modifying *outDeciC.
 */
APPLE_SMC_PROTO_INLINE bool
AppleSmcFloatBitsToDeciC(uint32_t bits, int32_t *outDeciC)
{
    uint32_t sign = (bits >> 31) & 1u;
    int32_t expRaw = (int32_t)((bits >> 23) & 0xFFu);
    uint32_t frac = bits & 0x7FFFFFu;
    int32_t exp;
    uint64_t sig;
    uint64_t deci;

    if (outDeciC == NULL || sign != 0u || expRaw == 0 || expRaw == 0xFF)
        return false;

    exp = expRaw - 127;
    if (exp < 2 || exp > 8) /* < 4.0 or >= 512.0 */
        return false;

    sig = (UINT64_C(1) << 23) | (uint64_t)frac;
    deci = (((sig * UINT64_C(10)) << (unsigned int)exp) + (UINT64_C(1) << 22)) >> 23;
    if (deci < 50u || deci > 1500u)
        return false;

    *outDeciC = (int32_t)deci;
    return true;
}

#endif /* AURORA_COMMON_SMC_DIAG_PROTOCOL_H */
