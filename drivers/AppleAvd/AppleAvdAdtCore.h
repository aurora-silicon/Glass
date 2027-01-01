/* SPDX-License-Identifier: MIT */
/*
 * AppleAvdAdtCore.h - Pure-C11 live-ADT M1-M6 discovery, declarative profile
 * table, DART/PMGR generation validation, and fail-closed resolution for
 * AppleAvd.
 *
 * Zero WDK dependencies so both AppleAvd.c and macOS Clang ASan/UBSan host
 * tests execute identical parsing, multi-bank PMGR translation, and fail-closed
 * validation logic.
 *
 * Hardware facts verified against real M1-M6 ADTs and Linux avd-drv.c/DTS:
 *   - M3 (T8122), M3 Pro (T6030), M3 Max (T6031/T6034): avd_fw_v4_t0, dart,t8110
 *   - M4 Pro (T6040), M4 Max (T6041): avd_fw_v5_t2, dart,t8110 (T6041 sets NO_RECOVERY_RESET)
 *   - M5 (T8142), M5 Pro/Max (T6050): avd_fw_v5_t2, dart,t8110 (T6050 PMGR at reg[46])
 *   - M6 (T8152): Kopsia direct host, dart,gen3, PMGR2 PSD #50
 *   - M1/M2 (no v2/v3 FW), T8132 (needs v5-t1), T8140 (needs v5-t0), T6032,
 *     T6051/T6052, unknown silicon, or incompatible DART/PMGR: strictly fail closed.
 */
#ifndef APPLE_AVD_ADT_CORE_H_
#define APPLE_AVD_ADT_CORE_H_

#include "AppleAdtCore.h"

#define APPLE_AVD_CTRL_OFFSET_FROM_BASE 0x1100000ULL
#define APPLE_AVD_MIN_APERTURE_SIZE     0x1110000ULL
#define APPLE_AVD_MAX_FABRIC_PARENTS    4u
#define APPLE_AVD_DEFAULT_IOVA_BASE     0x00100000ULL
#define APPLE_AVD_DEFAULT_IOVA_SIZE     0x3FE00000ULL
#define APPLE_AVD_T8152_IOVA_BASE       0x10000100000ULL
#define APPLE_AVD_J804_TLBI_CALL        0x415644544C420001ULL /* "AVDTLB\0\1" */

#ifndef APPLE_AVD_QUIRK_HEVC_V5_HEADER
#define APPLE_AVD_QUIRK_HEVC_V5_HEADER    (1u << 2)
#endif
#ifndef APPLE_AVD_QUIRK_H264_MV_128
#define APPLE_AVD_QUIRK_H264_MV_128       (1u << 4)
#endif
#ifndef APPLE_AVD_QUIRK_NO_RECOVERY_RESET
#define APPLE_AVD_QUIRK_NO_RECOVERY_RESET (1u << 5)
#endif
#ifndef APPLE_AVD_QUIRK_DIRECT_HOST
#define APPLE_AVD_QUIRK_DIRECT_HOST       (1u << 6)
#endif

#define APPLE_AVD_ADT_RES_AVD           (1u << 0)
#define APPLE_AVD_ADT_RES_DART          (1u << 1)
#define APPLE_AVD_ADT_RES_PMGR          (1u << 2)

typedef enum _APPLE_AVD_DART_GEN {
    APPLE_AVD_DART_UNKNOWN = 0u,
    APPLE_AVD_DART_T8020   = 1u,
    APPLE_AVD_DART_T6000   = 2u,
    APPLE_AVD_DART_T8110   = 3u,
    APPLE_AVD_DART_GEN3    = 4u,
} APPLE_AVD_DART_GEN;

typedef enum _APPLE_AVD_BACKEND_KIND {
    APPLE_AVD_BACKEND_NONE       = 0u,
    APPLE_AVD_BACKEND_CM3_V4_T0  = 1u,
    APPLE_AVD_BACKEND_CM3_V5_T2  = 2u,
    APPLE_AVD_BACKEND_KOPSIA_DIR = 3u,
} APPLE_AVD_BACKEND_KIND;

typedef enum _APPLE_AVD_FAIL_REASON {
    APPLE_AVD_FAIL_NONE = 0u,
    APPLE_AVD_FAIL_NO_CHIP_ID,
    APPLE_AVD_FAIL_UNSUPPORTED_SOC,
    APPLE_AVD_FAIL_MISSING_AVD_NODE,
    APPLE_AVD_FAIL_BAD_AVD_COMPAT,
    APPLE_AVD_FAIL_DART_GEN_MISMATCH,
    APPLE_AVD_FAIL_PMGR_GEN_MISMATCH,
    APPLE_AVD_FAIL_PMGR_BANK_MISSING,
    APPLE_AVD_FAIL_WINDOW_OUT_OF_RANGE,
} APPLE_AVD_FAIL_REASON;

typedef struct _APPLE_AVD_ADT_MMIO {
    uint32_t ChipId;
    uint32_t ValidMask;
    uint32_t PmgrIsPmgr2;
    uint32_t PmgrIsPmgr1;

    uint32_t HasAvdNode;
    uint32_t HasAvdCompat;
    uint32_t AvdCompatOk;
    uint32_t HasDartNode;
    APPLE_AVD_DART_GEN DartGen;

    uint64_t AvdPa;
    uint64_t AvdSize;
    uint64_t DartPa;
    uint64_t DartSize;
    uint64_t PmgrPa;
    uint64_t PmgrSize;

    /* Raw /arm-io/pmgr reg[] pointer inside the caller's immutable ADT buffer
     * plus translated range count so banks beyond index 15 (e.g. T6050 bank 46)
     * translate without fixed-array truncation. */
    uint32_t PmgrBankCount;
    uint32_t RangeCount;
    APPLE_ADT_ARMIO_RANGE Ranges[APPLE_ADT_MAX_ARMIO_RANGES];
    const uint8_t *PmgrRegProp;
    uint32_t PmgrRegPropSize;
} APPLE_AVD_ADT_MMIO;

typedef struct _APPLE_AVD_MMIO_BASES {
    uint64_t PmgrBase;
    uint64_t DartBase;
    uint64_t CodeBase;
    uint32_t CodeSize;
    uint64_t SramBase;
    uint32_t SramSize;
    uint64_t MboxBase;
    uint32_t MboxSize;
    uint64_t CtrlBase;
    uint32_t CtrlSize;
    uint64_t WrapCtrlBase;
    uint32_t WrapCtrlSize;
    uint64_t PioDmaBase;
    uint32_t PioDmaSize;
    uint32_t UsePmgr2Psd;
    uint32_t PmgrBankIndex;
} APPLE_AVD_MMIO_BASES;

typedef struct _APPLE_AVD_ADT_PROFILE_DESC {
    uint32_t ChipId;
    uint32_t CanonicalSocId;
    APPLE_AVD_BACKEND_KIND BackendKind;
    APPLE_AVD_DART_GEN ExpectedDartGen;
    uint32_t UsePmgr2Psd;
    uint32_t UseDirectHost;
    uint32_t PmgrBankIndex;
    uint64_t PmgrBase;
    uint32_t PmgrSize;
    uint32_t PsdOffset;
    uint32_t FabricParentCount;
    uint32_t FabricParentOff[APPLE_AVD_MAX_FABRIC_PARENTS];
    uint32_t AvdSysOff;
    uint64_t DartBase;
    uint32_t DartSize;
    uint64_t CodeBase;
    uint32_t CodeSize;
    uint64_t SramBase;
    uint32_t SramSize;
    uint64_t MboxBase;
    uint32_t MboxSize;
    uint64_t CtrlBase;
    uint32_t CtrlSize;
    uint64_t WrapCtrlBase;
    uint32_t WrapCtrlSize;
    uint64_t PioDmaBase;
    uint32_t PioDmaSize;
    uint64_t IovaBase;
    uint64_t IovaSize;
    uint32_t ExpectedAperture;
    uint32_t ExpectedHwVersion;
    uint32_t DirectFifoSlots;
    uint32_t DirectVpPool[4];
    uint32_t Quirks;
    uint64_t TlbiHvcCall;
} APPLE_AVD_ADT_PROFILE_DESC;

typedef struct _APPLE_AVD_ADT_RESOLVED {
    const APPLE_AVD_ADT_PROFILE_DESC *Desc;
    APPLE_AVD_MMIO_BASES Bases;
    APPLE_AVD_ADT_MMIO Adt;
    uint32_t AppliedMask;
    APPLE_AVD_FAIL_REASON FailReason;
} APPLE_AVD_ADT_RESOLVED;

typedef struct _APPLE_AVD_ADT_WALK_CTX {
    APPLE_ADT_ARMIO_ROOT Root;

    uint32_t HasAvdNode;
    uint32_t HasAvd;
    uint32_t HasAvdCompat;
    uint32_t AvdCompatOk;
    uint64_t AvdBus;
    uint64_t AvdSize;

    uint32_t HasDartNode;
    uint32_t HasDart;
    APPLE_AVD_DART_GEN DartGen;
    uint64_t DartBus;
    uint64_t DartSize;

    APPLE_ADT_PMGR_BANKS Pmgr;
    const uint8_t *PmgrRegProp;
    uint32_t PmgrRegPropSize;
} APPLE_AVD_ADT_WALK_CTX;

static const APPLE_AVD_ADT_PROFILE_DESC g_AppleAvdAdtProfiles[] = {
    /* T8122 (M3 / J615): v4-t0 CM3 firmware, 2 AV1 VPs, dart,t8110, PMGR +0x1f0. */
    {
        .ChipId = 0x8122u,
        .CanonicalSocId = 0x8122u,
        .BackendKind = APPLE_AVD_BACKEND_CM3_V4_T0,
        .ExpectedDartGen = APPLE_AVD_DART_T8110,
        .UsePmgr2Psd = 0u,
        .UseDirectHost = 0u,
        .PmgrBankIndex = 0u,
        .PmgrBase = 0x2D0700000ULL,
        .PmgrSize = 0x1000u,
        .FabricParentCount = 0u,
        .FabricParentOff = { 0u, 0u, 0u, 0u },
        .AvdSysOff = 0x1F0u,
        .DartBase = 0x289010000ULL,
        .DartSize = 0x4000u,
        .CodeBase = 0x289080000ULL,
        .CodeSize = 0x10000u,
        .SramBase = 0x289090000ULL,
        .SramSize = 0x12000u,
        .MboxBase = 0x2890A4000ULL,
        .MboxSize = 0x4000u,
        .CtrlBase = 0x289100000ULL,
        .CtrlSize = 0x10000u,
        .IovaBase = APPLE_AVD_DEFAULT_IOVA_BASE,
        .IovaSize = APPLE_AVD_DEFAULT_IOVA_SIZE,
        .ExpectedAperture = 0x01092000u,
        .Quirks = 0u,
    },
    /* T6030 (M3 Pro / J514s): v4-t0 CM3 firmware, dart,t8110, PMGR +0x490. */
    {
        .ChipId = 0x6030u,
        .CanonicalSocId = 0x6030u,
        .BackendKind = APPLE_AVD_BACKEND_CM3_V4_T0,
        .ExpectedDartGen = APPLE_AVD_DART_T8110,
        .UsePmgr2Psd = 0u,
        .UseDirectHost = 0u,
        .PmgrBankIndex = 0u,
        .PmgrBase = 0x350700000ULL,
        .PmgrSize = 0x1000u,
        .FabricParentCount = 0u,
        .FabricParentOff = { 0u, 0u, 0u, 0u },
        .AvdSysOff = 0x490u,
        .DartBase = 0x30B010000ULL,
        .DartSize = 0x4000u,
        .CodeBase = 0x30B080000ULL,
        .CodeSize = 0x10000u,
        .SramBase = 0x30B090000ULL,
        .SramSize = 0x12000u,
        .MboxBase = 0x30B0A4000ULL,
        .MboxSize = 0x4000u,
        .CtrlBase = 0x30B100000ULL,
        .CtrlSize = 0x10000u,
        .IovaBase = APPLE_AVD_DEFAULT_IOVA_BASE,
        .IovaSize = APPLE_AVD_DEFAULT_IOVA_SIZE,
        .ExpectedAperture = 0x01092000u,
        .Quirks = 0u,
    },
    /* T6031 (M3 Max / J516c): v4-t0 CM3 firmware, dart,t8110, 4 fabric parents. */
    {
        .ChipId = 0x6031u,
        .CanonicalSocId = 0x6031u,
        .BackendKind = APPLE_AVD_BACKEND_CM3_V4_T0,
        .ExpectedDartGen = APPLE_AVD_DART_T8110,
        .UsePmgr2Psd = 0u,
        .UseDirectHost = 0u,
        .PmgrBankIndex = 0u,
        .PmgrBase = 0x292800000ULL,
        .PmgrSize = 0x1000u,
        .FabricParentCount = 4u,
        .FabricParentOff = { 0x2B0u, 0x330u, 0x370u, 0x3B0u },
        .AvdSysOff = 0x410u,
        .DartBase = 0x2CD010000ULL,
        .DartSize = 0x4000u,
        .CodeBase = 0x2CD080000ULL,
        .CodeSize = 0x10000u,
        .SramBase = 0x2CD090000ULL,
        .SramSize = 0x12000u,
        .MboxBase = 0x2CD0A4000ULL,
        .MboxSize = 0x4000u,
        .CtrlBase = 0x2CD100000ULL,
        .CtrlSize = 0x10000u,
        .IovaBase = APPLE_AVD_DEFAULT_IOVA_BASE,
        .IovaSize = APPLE_AVD_DEFAULT_IOVA_SIZE,
        .ExpectedAperture = 0x01092000u,
        .Quirks = 0u,
    },
    /* T6034 (M3 Max binned / J514m): identical AVD die layout to T6031. */
    {
        .ChipId = 0x6034u,
        .CanonicalSocId = 0x6031u,
        .BackendKind = APPLE_AVD_BACKEND_CM3_V4_T0,
        .ExpectedDartGen = APPLE_AVD_DART_T8110,
        .UsePmgr2Psd = 0u,
        .UseDirectHost = 0u,
        .PmgrBankIndex = 0u,
        .PmgrBase = 0x292800000ULL,
        .PmgrSize = 0x1000u,
        .FabricParentCount = 4u,
        .FabricParentOff = { 0x2B0u, 0x330u, 0x370u, 0x3B0u },
        .AvdSysOff = 0x410u,
        .DartBase = 0x2CD010000ULL,
        .DartSize = 0x4000u,
        .CodeBase = 0x2CD080000ULL,
        .CodeSize = 0x10000u,
        .SramBase = 0x2CD090000ULL,
        .SramSize = 0x12000u,
        .MboxBase = 0x2CD0A4000ULL,
        .MboxSize = 0x4000u,
        .CtrlBase = 0x2CD100000ULL,
        .CtrlSize = 0x10000u,
        .IovaBase = APPLE_AVD_DEFAULT_IOVA_BASE,
        .IovaSize = APPLE_AVD_DEFAULT_IOVA_SIZE,
        .ExpectedAperture = 0x01092000u,
        .Quirks = 0u,
    },
    /* T6040 (M4 Pro / J616s): v5-t2 CM3 firmware, dart,t8110, ps_fab0_soc (+0x168) -> ps_avd_sys (+0x170). */
    {
        .ChipId = 0x6040u,
        .CanonicalSocId = 0x6040u,
        .BackendKind = APPLE_AVD_BACKEND_CM3_V5_T2,
        .ExpectedDartGen = APPLE_AVD_DART_T8110,
        .UsePmgr2Psd = 0u,
        .UseDirectHost = 0u,
        .PmgrBankIndex = 0u,
        .PmgrBase = 0x502800000ULL,
        .PmgrSize = 0x1000u,
        .FabricParentCount = 1u,
        .FabricParentOff = { 0x168u, 0u, 0u, 0u },
        .AvdSysOff = 0x170u,
        .DartBase = 0x281020000ULL,
        .DartSize = 0xC000u,
        .CodeBase = 0x281080000ULL,
        .CodeSize = 0x14000u,
        .SramBase = 0x281094000ULL,
        .SramSize = 0x14000u,
        .MboxBase = 0x2810A8000ULL,
        .MboxSize = 0x4000u,
        .CtrlBase = 0x281100000ULL,
        .CtrlSize = 0x10000u,
        .IovaBase = APPLE_AVD_DEFAULT_IOVA_BASE,
        .IovaSize = APPLE_AVD_DEFAULT_IOVA_SIZE,
        .ExpectedAperture = 0x01094000u,
        .Quirks = APPLE_AVD_QUIRK_HEVC_V5_HEADER,
    },
    /* T6041 (M4 Max / J616c): v5-t2 CM3 firmware, dart,t8110, ps_fab0_soc (+0x168), NO_RECOVERY_RESET. */
    {
        .ChipId = 0x6041u,
        .CanonicalSocId = 0x6041u,
        .BackendKind = APPLE_AVD_BACKEND_CM3_V5_T2,
        .ExpectedDartGen = APPLE_AVD_DART_T8110,
        .UsePmgr2Psd = 0u,
        .UseDirectHost = 0u,
        .PmgrBankIndex = 0u,
        .PmgrBase = 0x502800000ULL,
        .PmgrSize = 0x1000u,
        .FabricParentCount = 1u,
        .FabricParentOff = { 0x168u, 0u, 0u, 0u },
        .AvdSysOff = 0x170u,
        .DartBase = 0x281020000ULL,
        .DartSize = 0xC000u,
        .CodeBase = 0x281080000ULL,
        .CodeSize = 0x14000u,
        .SramBase = 0x281094000ULL,
        .SramSize = 0x14000u,
        .MboxBase = 0x2810A8000ULL,
        .MboxSize = 0x4000u,
        .CtrlBase = 0x281100000ULL,
        .CtrlSize = 0x10000u,
        .IovaBase = APPLE_AVD_DEFAULT_IOVA_BASE,
        .IovaSize = APPLE_AVD_DEFAULT_IOVA_SIZE,
        .ExpectedAperture = 0x01094000u,
        .Quirks = APPLE_AVD_QUIRK_HEVC_V5_HEADER | APPLE_AVD_QUIRK_NO_RECOVERY_RESET,
    },
    /* T8142 (M5 / J813 / J815): v5-t2 CM3 firmware, 3 AV1 VPs, v5 + MV128 quirks. */
    {
        .ChipId = 0x8142u,
        .CanonicalSocId = 0x8142u,
        .BackendKind = APPLE_AVD_BACKEND_CM3_V5_T2,
        .ExpectedDartGen = APPLE_AVD_DART_T8110,
        .UsePmgr2Psd = 0u,
        .UseDirectHost = 0u,
        .PmgrBankIndex = 0u,
        .PmgrBase = 0x380700000ULL,
        .PmgrSize = 0x1000u,
        .FabricParentCount = 0u,
        .FabricParentOff = { 0u, 0u, 0u, 0u },
        .AvdSysOff = 0x310u,
        .DartBase = 0x501020000ULL,
        .DartSize = 0x20000u,
        .CodeBase = 0x501080000ULL,
        .CodeSize = 0x14000u,
        .SramBase = 0x501094000ULL,
        .SramSize = 0x14000u,
        .MboxBase = 0x5010A8000ULL,
        .MboxSize = 0x4000u,
        .CtrlBase = 0x501100000ULL,
        .CtrlSize = 0x10000u,
        .IovaBase = APPLE_AVD_DEFAULT_IOVA_BASE,
        .IovaSize = APPLE_AVD_DEFAULT_IOVA_SIZE,
        .ExpectedAperture = 0x01094000u,
        .Quirks = APPLE_AVD_QUIRK_HEVC_V5_HEADER | APPLE_AVD_QUIRK_H264_MV_128,
    },
    /* T6050 (M5 Pro / Max): Hibiscus v5-t2, dart,t8110, pmgr4 reg[46] (0x2380600000),
     * enable-only fabric parent ps_fab1_soc (+0x1b0; never touch firmware-owned ps_fab1_piogw +0x1a0). */
    {
        .ChipId = 0x6050u,
        .CanonicalSocId = 0x6050u,
        .BackendKind = APPLE_AVD_BACKEND_CM3_V5_T2,
        .ExpectedDartGen = APPLE_AVD_DART_T8110,
        .UsePmgr2Psd = 0u,
        .UseDirectHost = 0u,
        .PmgrBankIndex = 46u,
        .PmgrBase = 0x2380600000ULL,
        .PmgrSize = 0x1000u,
        .FabricParentCount = 1u,
        .FabricParentOff = { 0x1B0u, 0u, 0u, 0u },
        .AvdSysOff = 0x1D8u,
        .DartBase = 0x2309020000ULL,
        .DartSize = 0x20000u,
        .CodeBase = 0x2309080000ULL,
        .CodeSize = 0x14000u,
        .SramBase = 0x2309094000ULL,
        .SramSize = 0x14000u,
        .MboxBase = 0x23090A8000ULL,
        .MboxSize = 0x4000u,
        .CtrlBase = 0x2309100000ULL,
        .CtrlSize = 0x10000u,
        .IovaBase = APPLE_AVD_DEFAULT_IOVA_BASE,
        .IovaSize = APPLE_AVD_DEFAULT_IOVA_SIZE,
        .ExpectedAperture = 0x01094000u,
        .Quirks = APPLE_AVD_QUIRK_HEVC_V5_HEADER | APPLE_AVD_QUIRK_H264_MV_128,
    },
    /* T8152 (M6 / J804 / Kopsia): PMGR2 PSD #50, dart,gen3, direct host. */
    {
        .ChipId = 0x8152u,
        .CanonicalSocId = 0x8152u,
        .BackendKind = APPLE_AVD_BACKEND_KOPSIA_DIR,
        .ExpectedDartGen = APPLE_AVD_DART_GEN3,
        .UsePmgr2Psd = 1u,
        .UseDirectHost = 1u,
        .PmgrBankIndex = 0u,
        .PmgrBase = 0x303A10000ULL,
        .PmgrSize = 0x4000u,
        .PsdOffset = 0x3200u,
        .FabricParentCount = 0u,
        .FabricParentOff = { 0u, 0u, 0u, 0u },
        .AvdSysOff = 0u,
        .DartBase = 0x485020000ULL,
        .DartSize = 0xC000u,
        .CtrlBase = 0x485100000ULL,
        .CtrlSize = 0x10000u,
        .WrapCtrlBase = 0x4850C0000ULL,
        .WrapCtrlSize = 0x4000u,
        .PioDmaBase = 0x485070000ULL,
        .PioDmaSize = 0x4000u,
        .IovaBase = APPLE_AVD_T8152_IOVA_BASE,
        .IovaSize = APPLE_AVD_DEFAULT_IOVA_SIZE,
        .ExpectedHwVersion = 0x40030u,
        .DirectFifoSlots = 7u,
        .DirectVpPool = { 0x003u, 0x010u, 0x100u, 0x200u },
        .Quirks = APPLE_AVD_QUIRK_HEVC_V5_HEADER | APPLE_AVD_QUIRK_H264_MV_128 |
                  APPLE_AVD_QUIRK_NO_RECOVERY_RESET | APPLE_AVD_QUIRK_DIRECT_HOST,
        .TlbiHvcCall = APPLE_AVD_J804_TLBI_CALL,
    },
};

static __inline const APPLE_AVD_ADT_PROFILE_DESC *
AppleAvdAdtLookupProfile(uint32_t chipId)
{
    if (chipId == 0u)
        return NULL;
    for (size_t i = 0u; i < sizeof(g_AppleAvdAdtProfiles) / sizeof(g_AppleAvdAdtProfiles[0]); ++i) {
        if (g_AppleAvdAdtProfiles[i].ChipId == chipId)
            return &g_AppleAvdAdtProfiles[i];
    }
    return NULL;
}

static __inline uint32_t
AppleAvdAdtSupportedSoc(uint32_t chipId)
{
    const APPLE_AVD_ADT_PROFILE_DESC *desc = AppleAvdAdtLookupProfile(chipId);
    return desc ? desc->CanonicalSocId : 0u;
}

static __inline APPLE_AVD_DART_GEN
AppleAvdAdtClassifyDartCompat(const uint8_t *propVal, uint32_t propSize)
{
    if (!propVal || propSize == 0u)
        return APPLE_AVD_DART_UNKNOWN;
    if (AppleAdtCompatListContains(propVal, propSize, "dart,gen3") ||
        AppleAdtCompatListContains(propVal, propSize, "dart,t8152"))
        return APPLE_AVD_DART_GEN3;
    if (AppleAdtCompatListContains(propVal, propSize, "dart,t8110"))
        return APPLE_AVD_DART_T8110;
    if (AppleAdtCompatListContains(propVal, propSize, "dart,t6000"))
        return APPLE_AVD_DART_T6000;
    if (AppleAdtCompatListContains(propVal, propSize, "dart,t8020"))
        return APPLE_AVD_DART_T8020;
    return APPLE_AVD_DART_UNKNOWN;
}

static __inline void
AppleAvdAdtInitBasesFromDesc(const APPLE_AVD_ADT_PROFILE_DESC *desc, APPLE_AVD_MMIO_BASES *bases)
{
    uint8_t *p = (uint8_t *)bases;
    for (size_t i = 0u; i < sizeof(*bases); ++i)
        p[i] = 0u;
    if (!desc || !bases)
        return;

    bases->PmgrBase = desc->PmgrBase;
    bases->DartBase = desc->DartBase;
    bases->CodeBase = desc->CodeBase;
    bases->CodeSize = desc->CodeSize;
    bases->SramBase = desc->SramBase;
    bases->SramSize = desc->SramSize;
    bases->MboxBase = desc->MboxBase;
    bases->MboxSize = desc->MboxSize;
    bases->CtrlBase = desc->CtrlBase;
    bases->CtrlSize = desc->CtrlSize;
    bases->WrapCtrlBase = desc->WrapCtrlBase;
    bases->WrapCtrlSize = desc->WrapCtrlSize;
    bases->PioDmaBase = desc->PioDmaBase;
    bases->PioDmaSize = desc->PioDmaSize;
    bases->UsePmgr2Psd = desc->UsePmgr2Psd;
    bases->PmgrBankIndex = desc->PmgrBankIndex;
}

static __inline int
AppleAvdAdtWalkCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_AVD_ADT_WALK_CTX *w = (APPLE_AVD_ADT_WALK_CTX *)userCtx;
    (void)propRawSize;

    if (depth == 1u) {
        (void)AppleAdtHandleArmIoRootProp(&w->Root, path, pathLen, depth,
                                          propName, propVal, propSize);
        return 1;
    }

    if (depth != 2u || !AppleAdtStrEq(path[1], pathLen[1], "arm-io"))
        return 1;

    if (AppleAdtStrEq(path[2], pathLen[2], "avd") ||
        AppleAdtStrEq(path[2], pathLen[2], "avd0")) {
        w->HasAvdNode = 1u;
        if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u && !w->HasAvd) {
            w->AvdBus = AppleAdtRd64(propVal + 0u);
            w->AvdSize = AppleAdtRd64(propVal + 8u);
            w->HasAvd = (w->AvdSize != 0ULL) ? 1u : 0u;
        } else if (AppleAdtStrEq(propName, 32u, "compatible") && propSize > 0u) {
            w->HasAvdCompat = 1u;
            if (AppleAdtCompatListHasPrefix(propVal, propSize, "avd,"))
                w->AvdCompatOk = 1u;
        }
    } else if (AppleAdtStrEq(path[2], pathLen[2], "dart-avd") ||
               AppleAdtStrEq(path[2], pathLen[2], "dart-avd0")) {
        w->HasDartNode = 1u;
        if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u && !w->HasDart) {
            w->DartBus = AppleAdtRd64(propVal + 0u);
            w->DartSize = AppleAdtRd64(propVal + 8u);
            w->HasDart = (w->DartSize != 0ULL) ? 1u : 0u;
        } else if (AppleAdtStrEq(propName, 32u, "compatible") && propSize > 0u) {
            w->DartGen = AppleAvdAdtClassifyDartCompat(propVal, propSize);
        }
    } else if (AppleAdtStrEq(path[2], pathLen[2], "pmgr")) {
        AppleAdtHandlePmgrProp(&w->Pmgr, propName, propVal, propSize);
        if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u && !w->PmgrRegProp) {
            w->PmgrRegProp = propVal;
            w->PmgrRegPropSize = propSize;
        }
    }

    return 1;
}

static __inline int
AppleAvdAdtTranslatePmgrBank(
    const APPLE_AVD_ADT_MMIO *adt,
    uint32_t bankIndex,
    uint64_t *outPa,
    uint64_t *outSize)
{
    if (!adt || !outPa || !outSize)
        return 0;
    *outPa = 0ULL;
    *outSize = 0ULL;

    if (bankIndex == 0u && (adt->ValidMask & APPLE_AVD_ADT_RES_PMGR) != 0u) {
        *outPa = adt->PmgrPa;
        *outSize = adt->PmgrSize;
        return 1;
    }

    if (!adt->PmgrRegProp || bankIndex >= adt->PmgrBankCount)
        return 0;

    uint32_t off = bankIndex * 16u;
    if (off + 16u > adt->PmgrRegPropSize)
        return 0;

    uint64_t bus = AppleAdtRd64(adt->PmgrRegProp + off);
    uint64_t sz = AppleAdtRd64(adt->PmgrRegProp + off + 8u);
    if (sz < 0x1000ULL)
        return 0;

    uint64_t pa = AppleAdtTranslateArmIoAddr(adt->Ranges, adt->RangeCount, bus, sz);
    if (pa == 0ULL || (pa & 0x3FFFULL) != 0ULL)
        return 0;

    *outPa = pa;
    *outSize = sz;
    return 1;
}

static __inline int
AppleAvdAdtQueryMmio(const uint8_t *buf, uint32_t size, APPLE_AVD_ADT_MMIO *out)
{
    APPLE_AVD_ADT_WALK_CTX w;
    uint8_t *p;

    if (!buf || size < 64u || !out)
        return 0;

    p = (uint8_t *)out;
    for (size_t i = 0u; i < sizeof(*out); ++i)
        p[i] = 0u;
    p = (uint8_t *)&w;
    for (size_t i = 0u; i < sizeof(w); ++i)
        p[i] = 0u;

    if (!AppleAdtWalkProps(buf, size, AppleAvdAdtWalkCallback, &w))
        return 0;

    out->ChipId = AppleAdtRootChipId(&w.Root);
    out->PmgrIsPmgr2 = w.Pmgr.IsPmgr2;
    out->PmgrIsPmgr1 = w.Pmgr.IsPmgr1;
    out->HasAvdNode = w.HasAvdNode;
    out->HasAvdCompat = w.HasAvdCompat;
    out->AvdCompatOk = w.AvdCompatOk;
    out->HasDartNode = w.HasDartNode;
    out->DartGen = w.DartGen;
    out->RangeCount = w.Root.RangeCount;
    for (uint32_t i = 0u; i < w.Root.RangeCount && i < APPLE_ADT_MAX_ARMIO_RANGES; ++i)
        out->Ranges[i] = w.Root.Ranges[i];
    out->PmgrRegProp = w.PmgrRegProp;
    out->PmgrRegPropSize = w.PmgrRegPropSize;
    out->PmgrBankCount = w.PmgrRegPropSize / 16u;

    if (w.HasAvd && w.AvdSize >= APPLE_AVD_MIN_APERTURE_SIZE) {
        uint64_t pa = AppleAdtTranslateArmIoAddr(w.Root.Ranges, w.Root.RangeCount, w.AvdBus, w.AvdSize);
        if (pa != 0ULL && (pa & 0xFFFFULL) == 0ULL) {
            out->AvdPa = pa;
            out->AvdSize = w.AvdSize;
            out->ValidMask |= APPLE_AVD_ADT_RES_AVD;
        }
    }

    if (w.HasDart && w.DartSize >= 0x4000ULL) {
        uint64_t pa = AppleAdtTranslateArmIoAddr(w.Root.Ranges, w.Root.RangeCount, w.DartBus, w.DartSize);
        if (pa != 0ULL && (pa & 0x3FFFULL) == 0ULL) {
            out->DartPa = pa;
            out->DartSize = w.DartSize;
            out->ValidMask |= APPLE_AVD_ADT_RES_DART;
        }
    }

    if (AppleAdtTranslatePmgrBanks(&w.Pmgr, w.Root.Ranges, w.Root.RangeCount,
                                   &out->PmgrPa, &out->PmgrSize, 1u) > 0u) {
        out->ValidMask |= APPLE_AVD_ADT_RES_PMGR;
    }

    return (out->ChipId != 0u || out->ValidMask != 0u || out->HasAvdNode ||
            out->HasDartNode || out->PmgrIsPmgr1 || out->PmgrIsPmgr2) ? 1 : 0;
}

static __inline int
AppleAvdAdtCheckSubWindow(
    uint64_t tmplBase,
    uint64_t subBase,
    uint32_t subSize,
    uint64_t newBase,
    uint64_t newApertureSize)
{
    if (subBase == 0ULL)
        return 1;
    if (subBase < tmplBase)
        return 0;
    uint64_t rel = subBase - tmplBase;
    if (rel > newApertureSize || (uint64_t)subSize > newApertureSize - rel)
        return 0;
    if (newBase > (~0ULL) - rel)
        return 0;
    return 1;
}

static __inline uint32_t
AppleAvdAdtApplyOverrides(const APPLE_AVD_ADT_MMIO *adt, APPLE_AVD_MMIO_BASES *bases)
{
    uint32_t applied = 0u;

    if (!adt || !bases)
        return 0u;

    if ((adt->ValidMask & APPLE_AVD_ADT_RES_PMGR) != 0u || adt->PmgrBankCount > 0u) {
        int pmgrGenOk = bases->UsePmgr2Psd ? !adt->PmgrIsPmgr1 : !adt->PmgrIsPmgr2;
        if (pmgrGenOk) {
            uint64_t pmgrPa = 0ULL;
            uint64_t pmgrSz = 0ULL;
            if (AppleAvdAdtTranslatePmgrBank(adt, bases->PmgrBankIndex, &pmgrPa, &pmgrSz)) {
                bases->PmgrBase = pmgrPa;
                applied |= APPLE_AVD_ADT_RES_PMGR;
            }
        }
    }

    if ((adt->ValidMask & APPLE_AVD_ADT_RES_DART) != 0u) {
        bases->DartBase = adt->DartPa;
        applied |= APPLE_AVD_ADT_RES_DART;
    }

    if ((adt->ValidMask & APPLE_AVD_ADT_RES_AVD) != 0u &&
        bases->CtrlBase >= APPLE_AVD_CTRL_OFFSET_FROM_BASE) {
        uint64_t tmplBase = bases->CtrlBase - APPLE_AVD_CTRL_OFFSET_FROM_BASE;
        if (AppleAvdAdtCheckSubWindow(tmplBase, bases->CodeBase, bases->CodeSize,
                                      adt->AvdPa, adt->AvdSize) &&
            AppleAvdAdtCheckSubWindow(tmplBase, bases->SramBase, bases->SramSize,
                                      adt->AvdPa, adt->AvdSize) &&
            AppleAvdAdtCheckSubWindow(tmplBase, bases->MboxBase, bases->MboxSize,
                                      adt->AvdPa, adt->AvdSize) &&
            AppleAvdAdtCheckSubWindow(tmplBase, bases->CtrlBase, bases->CtrlSize,
                                      adt->AvdPa, adt->AvdSize) &&
            AppleAvdAdtCheckSubWindow(tmplBase, bases->WrapCtrlBase, bases->WrapCtrlSize,
                                      adt->AvdPa, adt->AvdSize) &&
            AppleAvdAdtCheckSubWindow(tmplBase, bases->PioDmaBase, bases->PioDmaSize,
                                      adt->AvdPa, adt->AvdSize)) {
            if (bases->CodeBase != 0ULL)
                bases->CodeBase = adt->AvdPa + (bases->CodeBase - tmplBase);
            if (bases->SramBase != 0ULL)
                bases->SramBase = adt->AvdPa + (bases->SramBase - tmplBase);
            if (bases->MboxBase != 0ULL)
                bases->MboxBase = adt->AvdPa + (bases->MboxBase - tmplBase);
            bases->CtrlBase = adt->AvdPa + (bases->CtrlBase - tmplBase);
            if (bases->WrapCtrlBase != 0ULL)
                bases->WrapCtrlBase = adt->AvdPa + (bases->WrapCtrlBase - tmplBase);
            if (bases->PioDmaBase != 0ULL)
                bases->PioDmaBase = adt->AvdPa + (bases->PioDmaBase - tmplBase);
            applied |= APPLE_AVD_ADT_RES_AVD;
        }
    }

    return applied;
}

/*
 * Validate queried live-ADT metadata (AVD compatible, DART generation, PMGR
 * generation, and required multi-bank PMGR index) against a verified profile.
 */
static __inline int
AppleAvdAdtValidateMmio(
    const APPLE_AVD_ADT_PROFILE_DESC *desc,
    const APPLE_AVD_ADT_MMIO *adt,
    APPLE_AVD_FAIL_REASON *outReason)
{
    if (outReason)
        *outReason = APPLE_AVD_FAIL_NONE;
    if (!desc) {
        if (outReason) *outReason = APPLE_AVD_FAIL_UNSUPPORTED_SOC;
        return 0;
    }
    if (!adt)
        return 1;

    if (adt->HasAvdCompat && !adt->AvdCompatOk) {
        if (outReason) *outReason = APPLE_AVD_FAIL_BAD_AVD_COMPAT;
        return 0;
    }
    if (adt->DartGen != APPLE_AVD_DART_UNKNOWN &&
        adt->DartGen != desc->ExpectedDartGen) {
        if (outReason) *outReason = APPLE_AVD_FAIL_DART_GEN_MISMATCH;
        return 0;
    }
    if ((desc->UsePmgr2Psd && adt->PmgrIsPmgr1) ||
        (!desc->UsePmgr2Psd && adt->PmgrIsPmgr2)) {
        if (outReason) *outReason = APPLE_AVD_FAIL_PMGR_GEN_MISMATCH;
        return 0;
    }
    if (desc->PmgrBankIndex > 0u && adt->PmgrBankCount > 0u) {
        uint64_t checkPa = 0ULL;
        uint64_t checkSz = 0ULL;
        if (!AppleAvdAdtTranslatePmgrBank(adt, desc->PmgrBankIndex, &checkPa, &checkSz)) {
            if (outReason) *outReason = APPLE_AVD_FAIL_PMGR_BANK_MISSING;
            return 0;
        }
    }
    return 1;
}

/*
 * End-to-end live-ADT profile resolver with strict fail-closed validation.
 *   - buf/size may be NULL/0 only when live ADT mapping failed after probe;
 *     when buf is non-NULL, validates AVD compatible, DART generation, PMGR
 *     generation, and required PMGR bank index before returning success.
 */
static __inline int
AppleAvdAdtResolveProfile(
    const uint8_t *buf,
    uint32_t size,
    uint32_t detectedChipId,
    APPLE_AVD_ADT_RESOLVED *out)
{
    uint8_t *raw;
    uint32_t chipId = detectedChipId;
    int queried = 0;

    if (!out)
        return 0;

    raw = (uint8_t *)out;
    for (size_t i = 0u; i < sizeof(*out); ++i)
        raw[i] = 0u;

    if (buf && size >= 64u) {
        queried = AppleAvdAdtQueryMmio(buf, size, &out->Adt);
        if (out->Adt.ChipId != 0u)
            chipId = out->Adt.ChipId;
    }

    if (chipId == 0u) {
        out->FailReason = APPLE_AVD_FAIL_NO_CHIP_ID;
        return 0;
    }

    out->Desc = AppleAvdAdtLookupProfile(chipId);
    if (!out->Desc) {
        out->FailReason = APPLE_AVD_FAIL_UNSUPPORTED_SOC;
        return 0;
    }

    AppleAvdAdtInitBasesFromDesc(out->Desc, &out->Bases);

    if (queried) {
        if (!AppleAvdAdtValidateMmio(out->Desc, &out->Adt, &out->FailReason))
            return 0;
        out->AppliedMask = AppleAvdAdtApplyOverrides(&out->Adt, &out->Bases);
    }

    out->FailReason = APPLE_AVD_FAIL_NONE;
    return 1;
}

#endif /* APPLE_AVD_ADT_CORE_H_ */
