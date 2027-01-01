/* SPDX-License-Identifier: MIT */
/*
 * AppleAveAdtCore.h - Pure-C11 live-ADT M1-M6 discovery, declarative engine
 * profile table, firmware layout policy, DART/PMGR validation, and fail-closed
 * resolution for AppleAve.
 *
 * Zero WDK dependencies so both AppleAve.c and macOS Clang ASan/UBSan host
 * tests execute identical ADT parsing, multi-bank PMGR matching (including
 * T6050 pmgr4 reg[46]), firmware CRC/layout classification, and fail-closed
 * silicon checks.
 */
#ifndef APPLE_AVE_ADT_CORE_H_
#define APPLE_AVE_ADT_CORE_H_

#include "AppleAdtCore.h"

#define APPLE_AVE_ADT_MAX_PMGR_REGS     16u
#define APPLE_AVE_ADT_MAX_ENGINES       2u
#define APPLE_AVE_ADT_MAX_FABRIC        4u
#define APPLE_AVE_ADT_MAX_CAND_PAIRS    6u

#define APPLE_AVE_ADT_RES_COPROC        (1u << 0)
#define APPLE_AVE_ADT_RES_MBOX          (1u << 1)
#define APPLE_AVE_ADT_RES_DART0         (1u << 2)
#define APPLE_AVE_ADT_RES_DART1         (1u << 3)
#define APPLE_AVE_ADT_RES_PMGR          (1u << 4)
#define APPLE_AVE_ADT_RES_PMGR_CHILD    (1u << 5)

#ifndef APPLE_AVE_LAYOUT_UNKNOWN
#define APPLE_AVE_LAYOUT_UNKNOWN        0u
#define APPLE_AVE_LAYOUT_9003_78_0      1u
#define APPLE_AVE_LAYOUT_26A428         2u
#define APPLE_AVE_LAYOUT_26B123         3u
#endif

/* Known verified firmware TEXT CRC32s across M3-M5 builds. */
#define APPLE_AVE_CRC_9003_78_0         0x69c54454u
#define APPLE_AVE_CRC_T6031_26B123      0xd9f7ebdfu
#define APPLE_AVE_CRC_T8122_26B123      0x918d70d3u
#define APPLE_AVE_CRC_T8132_26B123      0x99fc929au
#define APPLE_AVE_CRC_T6040_25G83       0x68d5f9f6u
#define APPLE_AVE_CRC_T6041_25G83       0x9a080cadu
#define APPLE_AVE_CRC_T8142_26A428      0x8a3784bdu
#define APPLE_AVE_CRC_T8142_26B123      0x24eb4625u
#define APPLE_AVE_CRC_T6050_26A428      0x87279429u
#define APPLE_AVE_CRC_T6050_26C5035     0xc25b4ddbu

typedef enum _APPLE_AVE_DART_GEN {
    APPLE_AVE_DART_UNKNOWN = 0u,
    APPLE_AVE_DART_T8020   = 1u,
    APPLE_AVE_DART_T6000   = 2u,
    APPLE_AVE_DART_T8110   = 3u,
    APPLE_AVE_DART_GEN3    = 4u,
} APPLE_AVE_DART_GEN;

typedef enum _APPLE_AVE_COPROC_FAMILY {
    APPLE_AVE_COPROC_V40  = 0u,
    APPLE_AVE_COPROC_6070 = 1u,
} APPLE_AVE_COPROC_FAMILY;

typedef enum _APPLE_AVE_FW_LAYOUT_POLICY {
    APPLE_AVE_FW_POLICY_UNKNOWN = 0u,
    APPLE_AVE_FW_POLICY_COUNTED_26B123,       /* T8122, T6030, T6031/T6034 */
    APPLE_AVE_FW_POLICY_LEGACY_9003_BOOTWORD, /* T6040, T6041 (masks 0x4224) */
    APPLE_AVE_FW_POLICY_STRICT_26A428_M5,     /* T8142 (J813/J815 strict CRC) */
    APPLE_AVE_FW_POLICY_STRICT_26A428_T6050,  /* T6050 (strict 26A428 / 26C5035 CRC) */
    APPLE_AVE_FW_POLICY_STAGE2_DENIED_26B123, /* T8152 (DART-only RO __TEXT) */
} APPLE_AVE_FW_LAYOUT_POLICY;

typedef enum _APPLE_AVE_FAIL_REASON {
    APPLE_AVE_FAIL_NONE = 0u,
    APPLE_AVE_FAIL_UNSUPPORTED_SOC,
    APPLE_AVE_FAIL_BAD_AVE_COMPAT,
    APPLE_AVE_FAIL_DART_GEN_MISMATCH,
    APPLE_AVE_FAIL_PMGR_GEN_MISMATCH,
    APPLE_AVE_FAIL_PMGR_BANK_MISSING,
} APPLE_AVE_FAIL_REASON;

typedef struct _APPLE_AVE_ADT_MMIO {
    uint32_t ChipId;
    uint32_t ValidMask;
    uint32_t PmgrIsPmgr2;
    uint32_t PmgrIsPmgr1;

    uint32_t HasAveCompat;
    uint32_t AveCompatOk;
    APPLE_AVE_DART_GEN DartGen;

    uint64_t CoprocPa;
    uint64_t CoprocSize;
    uint64_t MboxPa;
    uint64_t MboxSize;

    uint64_t Dart0Pa;
    uint64_t Dart0Size;
    uint64_t Dart1Pa;
    uint64_t Dart1Size;

    uint64_t AvePmgrRegPa;
    uint64_t AvePmgrRegSize;
    uint32_t HasAvePmgrReg;

    uint32_t PmgrRegCount;
    uint64_t PmgrRegPa[APPLE_AVE_ADT_MAX_PMGR_REGS];
    uint64_t PmgrRegSize[APPLE_AVE_ADT_MAX_PMGR_REGS];

    uint64_t PmgrChildPa;
    uint64_t PmgrChildSize;

    /* Raw /arm-io/pmgr reg[] pointer & arm-io ranges so multi-bank PMGR
     * matching reaches past index 15 (e.g. T6050 pmgr4 at reg[46]). */
    uint32_t PmgrTotalBanks;
    uint32_t RangeCount;
    APPLE_ADT_ARMIO_RANGE Ranges[APPLE_ADT_MAX_ARMIO_RANGES];
    const uint8_t *PmgrRegProp;
    uint32_t PmgrRegPropSize;
} APPLE_AVE_ADT_MMIO;

typedef struct _APPLE_AVE_MMIO_BASES {
    uint32_t EngineIndex;
    uint32_t UsePmgr2Psd;
    uint32_t FirstPmgrDomainOff;
    uint32_t PmgrBankIndex;
    uint64_t PmgrBase;
    uint64_t Pmgr0Base;
    uint64_t PmgrSubBase;
    uint64_t Dart0Base;
    uint64_t Dart1Base;
    uint64_t MboxBase;
    uint32_t MboxSize;
    uint64_t CoprocBase;
    uint32_t CoprocSize;
} APPLE_AVE_MMIO_BASES;

typedef struct _APPLE_AVE_ADT_ENGINE_DESC {
    uint32_t SocId;
    uint32_t EngineIndex;
    const char *AdtNodeName;
    const char *DartNodeName;
    APPLE_AVE_COPROC_FAMILY CoprocFamily;
    APPLE_AVE_DART_GEN ExpectedDartGen;
    APPLE_AVE_FW_LAYOUT_POLICY FwLayoutPolicy;
    uint32_t TextStage2Denied;
    uint32_t RequireKnownLayout;
    uint32_t TextBootWordOff;
    uint32_t PmgrBankIndex;
    uint64_t PmgrBase;
    uint32_t PmgrSize;
    uint64_t Pmgr0Base;
    uint64_t PmgrSubBase;
    uint32_t FabricParentCount;
    uint32_t FabricParents[APPLE_AVE_ADT_MAX_FABRIC];
    uint32_t PmgrDomains[6];
    uint64_t Dart0Base;
    uint64_t Dart1Base;
    uint32_t DartSize;
    uint64_t MboxBase;
    uint32_t MboxSize;
    uint32_t MboxIdleOff;
    uint64_t CoprocBase;
    uint32_t CoprocSize;
    uint64_t VcbarMask;
    uint32_t RestoreDataFirst;
    uint32_t LfsRefScale;
    uint32_t CandPairCount;
    uint32_t CandPairs[APPLE_AVE_ADT_MAX_CAND_PAIRS][2];
    uint32_t UsePmgr2Psd;
    uint32_t PsdOffset;
} APPLE_AVE_ADT_ENGINE_DESC;

typedef struct _APPLE_AVE_ADT_WALK_CTX {
    const char *AveNodeName;
    const char *AveFallbackName;
    const char *DartNodeName;
    const char *DartFallbackName;

    APPLE_ADT_ARMIO_ROOT Root;

    uint32_t AveMatchedExact;
    uint32_t HasAveCompat;
    uint32_t AveCompatOk;
    uint32_t HasCoproc;
    uint64_t CoprocBus;
    uint64_t CoprocSize;
    uint32_t HasMbox;
    uint64_t MboxBus;
    uint64_t MboxSize;
    uint32_t HasAvePmgr;
    uint64_t AvePmgrBus;
    uint64_t AvePmgrSize;

    uint32_t DartMatchedExact;
    APPLE_AVE_DART_GEN DartGen;
    uint32_t HasDart0;
    uint64_t Dart0Bus;
    uint64_t Dart0Size;
    uint32_t HasDart1;
    uint64_t Dart1Bus;
    uint64_t Dart1Size;

    APPLE_ADT_PMGR_BANKS Pmgr;
    const uint8_t *PmgrRegProp;
    uint32_t PmgrRegPropSize;

    uint32_t HasPmgrChild;
    uint64_t PmgrChildBus;
    uint64_t PmgrChildSize;
} APPLE_AVE_ADT_WALK_CTX;

static const APPLE_AVE_ADT_ENGINE_DESC g_AppleAveAdtEngines[] = {
    /* T8122 (M3 / J615): single encoder, 6070 coproc, 26B123, {17, 17}. */
    {
        .SocId = 0x8122u,
        .EngineIndex = 0u,
        .AdtNodeName = "ave",
        .DartNodeName = "dart-ave",
        .CoprocFamily = APPLE_AVE_COPROC_6070,
        .ExpectedDartGen = APPLE_AVE_DART_T8110,
        .FwLayoutPolicy = APPLE_AVE_FW_POLICY_COUNTED_26B123,
        .TextStage2Denied = 0u,
        .RequireKnownLayout = 0u,
        .TextBootWordOff = 0u,
        .PmgrBase = 0x2D0700000ULL,
        .PmgrSize = 0x10000u,
        .FabricParentCount = 0u,
        .FabricParents = { 0u, 0u, 0u, 0u },
        .PmgrDomains = { 0x418u, 0x8000u, 0x8008u, 0x8010u, 0x8018u, 0x8020u },
        .Dart0Base = 0x315030000ULL,
        .Dart1Base = 0x315040000ULL,
        .DartSize = 0x4000u,
        .MboxBase = 0x315050000ULL,
        .MboxSize = 0x4000u,
        .MboxIdleOff = 0x38u,
        .CoprocBase = 0x315800000ULL,
        .CoprocSize = 0x800000u,
        .VcbarMask = 0x000003fffffff800ULL,
        .RestoreDataFirst = 1u,
        .LfsRefScale = 2u,
        .CandPairCount = 3u,
        .CandPairs = { { 17u, 17u }, { 18u, 18u }, { 19u, 19u } },
    },
    /* T6030 (M3 Pro / J514s): single encoder, 6070 coproc, 26B123. */
    {
        .SocId = 0x6030u,
        .EngineIndex = 0u,
        .AdtNodeName = "ave",
        .DartNodeName = "dart-ave",
        .CoprocFamily = APPLE_AVE_COPROC_6070,
        .ExpectedDartGen = APPLE_AVE_DART_T8110,
        .FwLayoutPolicy = APPLE_AVE_FW_POLICY_COUNTED_26B123,
        .TextStage2Denied = 0u,
        .RequireKnownLayout = 0u,
        .TextBootWordOff = 0u,
        .PmgrBase = 0x350700000ULL,
        .PmgrSize = 0x10000u,
        .FabricParentCount = 3u,
        .FabricParents = { 0x3A0u, 0x3A8u, 0x3B0u, 0u },
        .PmgrDomains = { 0x3D0u, 0x8000u, 0x8008u, 0x8010u, 0x8018u, 0x8020u },
        .Dart0Base = 0x2CD030000ULL,
        .Dart1Base = 0x2CD040000ULL,
        .DartSize = 0x4000u,
        .MboxBase = 0x2CD050000ULL,
        .MboxSize = 0x4000u,
        .MboxIdleOff = 0x38u,
        .CoprocBase = 0x2CD800000ULL,
        .CoprocSize = 0x800000u,
        .VcbarMask = 0x000003fffffff800ULL,
        .RestoreDataFirst = 1u,
        .LfsRefScale = 2u,
        .CandPairCount = 6u,
        .CandPairs = {
            { 19u, 19u }, { 18u, 18u }, { 17u, 17u },
            { 20u, 20u }, { 19u, 17u }, { 18u, 17u },
        },
    },
    /* T6031 / T6034 (M3 Max / J516c): engine 0 (ave0). */
    {
        .SocId = 0x6031u,
        .EngineIndex = 0u,
        .AdtNodeName = "ave0",
        .DartNodeName = "dart-ave0",
        .CoprocFamily = APPLE_AVE_COPROC_6070,
        .ExpectedDartGen = APPLE_AVE_DART_T8110,
        .FwLayoutPolicy = APPLE_AVE_FW_POLICY_COUNTED_26B123,
        .TextStage2Denied = 0u,
        .RequireKnownLayout = 0u,
        .TextBootWordOff = 0u,
        .PmgrBase = 0x292800000ULL,
        .PmgrSize = 0x1000u,
        .FabricParentCount = 4u,
        .FabricParents = { 0x2B0u, 0x340u, 0x380u, 0x3D0u },
        .PmgrDomains = { 0x430u, 0x498u, 0x538u, 0x540u, 0x548u, 0x638u },
        .Dart0Base = 0x285030000ULL,
        .Dart1Base = 0x285040000ULL,
        .DartSize = 0x4000u,
        .MboxBase = 0x285050000ULL,
        .MboxSize = 0x4000u,
        .MboxIdleOff = 0x38u,
        .CoprocBase = 0x285800000ULL,
        .CoprocSize = 0x800000u,
        .VcbarMask = 0x000003fffffff800ULL,
        .RestoreDataFirst = 1u,
        .LfsRefScale = 2u,
        .CandPairCount = 6u,
        .CandPairs = {
            { 19u, 19u }, { 18u, 18u }, { 17u, 17u },
            { 20u, 20u }, { 19u, 17u }, { 18u, 17u },
        },
    },
    /* T6031 / T6034 (M3 Max / J516c): engine 1 (ave1, pmgr reg[2] = 0x292280000). */
    {
        .SocId = 0x6031u,
        .EngineIndex = 1u,
        .AdtNodeName = "ave1",
        .DartNodeName = "dart-ave1",
        .CoprocFamily = APPLE_AVE_COPROC_6070,
        .ExpectedDartGen = APPLE_AVE_DART_T8110,
        .FwLayoutPolicy = APPLE_AVE_FW_POLICY_COUNTED_26B123,
        .TextStage2Denied = 0u,
        .RequireKnownLayout = 0u,
        .TextBootWordOff = 0u,
        .PmgrBankIndex = 2u,
        .PmgrBase = 0x292280000ULL,
        .PmgrSize = 0x10000u,
        .FabricParentCount = 3u,
        .FabricParents = { 0x198u, 0x1A8u, 0x1B8u, 0u },
        .PmgrDomains = { 0x510u, 0x8000u, 0x8008u, 0x8010u, 0x8018u, 0x8020u },
        .Dart0Base = 0x3C5030000ULL,
        .Dart1Base = 0x3C5040000ULL,
        .DartSize = 0x4000u,
        .MboxBase = 0x3C5050000ULL,
        .MboxSize = 0x4000u,
        .MboxIdleOff = 0x38u,
        .CoprocBase = 0x3C5800000ULL,
        .CoprocSize = 0x800000u,
        .VcbarMask = 0x000003fffffff800ULL,
        .RestoreDataFirst = 1u,
        .LfsRefScale = 2u,
        .CandPairCount = 6u,
        .CandPairs = {
            { 19u, 19u }, { 18u, 18u }, { 17u, 17u },
            { 20u, 20u }, { 19u, 17u }, { 18u, 17u },
        },
    },
    /* T6040 (M4 Pro / J616s): ave0, v40 coproc, MboxIdleOff=0, ps_fab0_soc (+0x168), 9003.78.0. */
    {
        .SocId = 0x6040u,
        .EngineIndex = 0u,
        .AdtNodeName = "ave0",
        .DartNodeName = "dart-ave0",
        .CoprocFamily = APPLE_AVE_COPROC_V40,
        .ExpectedDartGen = APPLE_AVE_DART_T8110,
        .FwLayoutPolicy = APPLE_AVE_FW_POLICY_LEGACY_9003_BOOTWORD,
        .TextStage2Denied = 0u,
        .RequireKnownLayout = 1u,
        .TextBootWordOff = 0x4224u,
        .PmgrBankIndex = 0u,
        .PmgrBase = 0x502800000ULL,
        .PmgrSize = 0x10000u,
        .FabricParentCount = 1u,
        .FabricParents = { 0x168u, 0u, 0u, 0u },
        .PmgrDomains = { 0x278u, 0x8000u, 0x8008u, 0x8010u, 0x8018u, 0x8020u },
        .Dart0Base = 0x2830A0000ULL,
        .Dart1Base = 0x283080000ULL,
        .DartSize = 0xC000u,
        .MboxBase = 0x283050000ULL,
        .MboxSize = 0x4000u,
        .MboxIdleOff = 0u,
        .CoprocBase = 0x283800000ULL,
        .CoprocSize = 0x800000u,
        .VcbarMask = ~0ULL,
        .RestoreDataFirst = 1u,
        .LfsRefScale = 2u,
        .CandPairCount = 2u,
        .CandPairs = { { 27u, 25u }, { 27u, 27u } },
    },
    /* T6041 (M4 Max / J616c): verified ave0 only (ave1 VENC1_DMA PMGR unverified), ps_fab0_soc (+0x168). */
    {
        .SocId = 0x6041u,
        .EngineIndex = 0u,
        .AdtNodeName = "ave0",
        .DartNodeName = "dart-ave0",
        .CoprocFamily = APPLE_AVE_COPROC_V40,
        .ExpectedDartGen = APPLE_AVE_DART_T8110,
        .FwLayoutPolicy = APPLE_AVE_FW_POLICY_LEGACY_9003_BOOTWORD,
        .TextStage2Denied = 0u,
        .RequireKnownLayout = 1u,
        .TextBootWordOff = 0x4224u,
        .PmgrBankIndex = 0u,
        .PmgrBase = 0x502800000ULL,
        .PmgrSize = 0x10000u,
        .FabricParentCount = 1u,
        .FabricParents = { 0x168u, 0u, 0u, 0u },
        .PmgrDomains = { 0x278u, 0x8000u, 0x8008u, 0x8010u, 0x8018u, 0x8020u },
        .Dart0Base = 0x2830A0000ULL,
        .Dart1Base = 0x283080000ULL,
        .DartSize = 0xC000u,
        .MboxBase = 0x283050000ULL,
        .MboxSize = 0x4000u,
        .MboxIdleOff = 0u,
        .CoprocBase = 0x283800000ULL,
        .CoprocSize = 0x800000u,
        .VcbarMask = ~0ULL,
        .RestoreDataFirst = 1u,
        .LfsRefScale = 2u,
        .CandPairCount = 2u,
        .CandPairs = { { 27u, 25u }, { 27u, 27u } },
    },
    /* T8142 (M5 / J813 / J815): single encoder, v40 coproc, strict 26A428/26B123. */
    {
        .SocId = 0x8142u,
        .EngineIndex = 0u,
        .AdtNodeName = "ave",
        .DartNodeName = "dart-ave",
        .CoprocFamily = APPLE_AVE_COPROC_V40,
        .ExpectedDartGen = APPLE_AVE_DART_T8110,
        .FwLayoutPolicy = APPLE_AVE_FW_POLICY_STRICT_26A428_M5,
        .TextStage2Denied = 0u,
        .RequireKnownLayout = 1u,
        .TextBootWordOff = 0u,
        .PmgrBase = 0x380700000ULL,
        .PmgrSize = 0x10000u,
        .FabricParentCount = 0u,
        .FabricParents = { 0u, 0u, 0u, 0u },
        .PmgrDomains = { 0x0298u, 0x8000u, 0x8008u, 0x8010u, 0x8018u, 0x8020u },
        .Dart0Base = 0x281080000ULL,
        .Dart1Base = 0x2810A0000ULL,
        .DartSize = 0xC000u,
        .MboxBase = 0x281050000ULL,
        .MboxSize = 0x4000u,
        .MboxIdleOff = 0x118u,
        .CoprocBase = 0x281800000ULL,
        .CoprocSize = 0x800000u,
        .VcbarMask = ~0ULL,
        .RestoreDataFirst = 1u,
        .LfsRefScale = 2u,
        .CandPairCount = 3u,
        .CandPairs = { { 27u, 27u }, { 27u, 25u }, { 29u, 27u } },
    },
    /* T6050 (M5 Pro / Max): engine 0 (ave0), pmgr4 reg[46] (0x2380600000),
     * enable-only fabric parent ps_fab0_soc (+0x1a8). */
    {
        .SocId = 0x6050u,
        .EngineIndex = 0u,
        .AdtNodeName = "ave0",
        .DartNodeName = "dart-ave0",
        .CoprocFamily = APPLE_AVE_COPROC_V40,
        .ExpectedDartGen = APPLE_AVE_DART_T8110,
        .FwLayoutPolicy = APPLE_AVE_FW_POLICY_STRICT_26A428_T6050,
        .TextStage2Denied = 0u,
        .RequireKnownLayout = 1u,
        .TextBootWordOff = 0u,
        .PmgrBankIndex = 46u,
        .PmgrBase = 0x2380600000ULL,
        .PmgrSize = 0x10000u,
        .FabricParentCount = 1u,
        .FabricParents = { 0x1A8u, 0u, 0u, 0u },
        .PmgrDomains = { 0x1C0u, 0x8000u, 0x8008u, 0x8010u, 0x8018u, 0x8020u },
        .Dart0Base = 0x22830A0000ULL,
        .Dart1Base = 0x2283080000ULL,
        .DartSize = 0xC000u,
        .MboxBase = 0x2283050000ULL,
        .MboxSize = 0x4000u,
        .MboxIdleOff = 0x118u,
        .CoprocBase = 0x2283800000ULL,
        .CoprocSize = 0x800000u,
        .VcbarMask = ~0ULL,
        .RestoreDataFirst = 1u,
        .LfsRefScale = 2u,
        .CandPairCount = 2u,
        .CandPairs = { { 28u, 28u }, { 27u, 27u } },
    },
    /* T6050 (M5 Max): engine 1 (ave1, skipped cleanly on M5 Pro when absent),
     * pmgr4 reg[46] (0x2380600000), enable-only fabric parent ps_fab2_soc (+0x1b8). */
    {
        .SocId = 0x6050u,
        .EngineIndex = 1u,
        .AdtNodeName = "ave1",
        .DartNodeName = "dart-ave1",
        .CoprocFamily = APPLE_AVE_COPROC_V40,
        .ExpectedDartGen = APPLE_AVE_DART_T8110,
        .FwLayoutPolicy = APPLE_AVE_FW_POLICY_STRICT_26A428_T6050,
        .TextStage2Denied = 0u,
        .RequireKnownLayout = 1u,
        .TextBootWordOff = 0u,
        .PmgrBankIndex = 46u,
        .PmgrBase = 0x2380600000ULL,
        .PmgrSize = 0x10000u,
        .FabricParentCount = 1u,
        .FabricParents = { 0x1B8u, 0u, 0u, 0u },
        .PmgrDomains = { 0x1F0u, 0x8028u, 0x8030u, 0x8038u, 0x8040u, 0x8048u },
        .Dart0Base = 0x23A30A0000ULL,
        .Dart1Base = 0x23A3080000ULL,
        .DartSize = 0xC000u,
        .MboxBase = 0x23A3050000ULL,
        .MboxSize = 0x4000u,
        .MboxIdleOff = 0x118u,
        .CoprocBase = 0x23A3800000ULL,
        .CoprocSize = 0x800000u,
        .VcbarMask = ~0ULL,
        .RestoreDataFirst = 1u,
        .LfsRefScale = 2u,
        .CandPairCount = 2u,
        .CandPairs = { { 28u, 28u }, { 27u, 27u } },
    },
    /* T8152 (M6 / J804): single encoder, single Gen3 DART, PMGR2 PSD #51. */
    {
        .SocId = 0x8152u,
        .EngineIndex = 0u,
        .AdtNodeName = "ave",
        .DartNodeName = "dart-ave",
        .CoprocFamily = APPLE_AVE_COPROC_V40,
        .ExpectedDartGen = APPLE_AVE_DART_GEN3,
        .FwLayoutPolicy = APPLE_AVE_FW_POLICY_STAGE2_DENIED_26B123,
        .TextStage2Denied = 1u,
        .RequireKnownLayout = 0u,
        .TextBootWordOff = 0u,
        .PmgrBase = 0x303A10000ULL,
        .PmgrSize = 0x4000u,
        .Pmgr0Base = 0x300700000ULL,
        .PmgrSubBase = 0x300708000ULL,
        .FabricParentCount = 0u,
        .FabricParents = { 0u, 0u, 0u, 0u },
        .PmgrDomains = { 0u, 0u, 0u, 0u, 0u, 0u },
        .Dart0Base = 0x283020000ULL,
        .Dart1Base = 0ULL,
        .DartSize = 0xC000u,
        .MboxBase = 0x283050000ULL,
        .MboxSize = 0x4000u,
        .MboxIdleOff = 0x118u,
        .CoprocBase = 0x281000000ULL,
        .CoprocSize = 0x7F4000u,
        .VcbarMask = ~0ULL,
        .RestoreDataFirst = 1u,
        .LfsRefScale = 2u,
        .CandPairCount = 6u,
        .CandPairs = {
            { 27u, 27u }, { 28u, 28u }, { 29u, 29u },
            { 30u, 30u }, { 31u, 31u }, { 29u, 27u },
        },
        .UsePmgr2Psd = 1u,
        .PsdOffset = 0x3300u,
    },
};

static __inline uint32_t
AppleAveAdtSupportedSoc(uint32_t chipId)
{
    switch (chipId) {
    case 0x8122u: return 0x8122u;
    case 0x6030u: return 0x6030u;
    case 0x6031u:
    case 0x6034u: return 0x6031u;
    case 0x6040u: return 0x6040u;
    case 0x6041u: return 0x6041u;
    case 0x8142u: return 0x8142u;
    case 0x6050u: return 0x6050u;
    case 0x8152u: return 0x8152u;
    default:      return 0u;
    }
}

static __inline uint32_t
AppleAveAdtEngineCount(uint32_t chipId)
{
    uint32_t canonical = AppleAveAdtSupportedSoc(chipId);
    uint32_t count = 0u;
    if (canonical == 0u)
        return 0u;
    for (size_t i = 0u; i < sizeof(g_AppleAveAdtEngines) / sizeof(g_AppleAveAdtEngines[0]); ++i) {
        if (g_AppleAveAdtEngines[i].SocId == canonical)
            count++;
    }
    return count;
}

static __inline const APPLE_AVE_ADT_ENGINE_DESC *
AppleAveAdtLookupEngine(uint32_t chipId, uint32_t engineIndex)
{
    uint32_t canonical = AppleAveAdtSupportedSoc(chipId);
    if (canonical == 0u)
        return NULL;
    for (size_t i = 0u; i < sizeof(g_AppleAveAdtEngines) / sizeof(g_AppleAveAdtEngines[0]); ++i) {
        if (g_AppleAveAdtEngines[i].SocId == canonical &&
            g_AppleAveAdtEngines[i].EngineIndex == engineIndex) {
            return &g_AppleAveAdtEngines[i];
        }
    }
    return NULL;
}

static __inline void
AppleAveAdtInitBasesFromDesc(const APPLE_AVE_ADT_ENGINE_DESC *desc, APPLE_AVE_MMIO_BASES *bases)
{
    uint8_t *p = (uint8_t *)bases;
    for (size_t i = 0u; i < sizeof(*bases); ++i)
        p[i] = 0u;
    if (!desc || !bases)
        return;

    bases->EngineIndex = desc->EngineIndex;
    bases->UsePmgr2Psd = desc->UsePmgr2Psd;
    bases->FirstPmgrDomainOff = desc->PmgrDomains[0];
    bases->PmgrBankIndex = desc->PmgrBankIndex;
    bases->PmgrBase = desc->PmgrBase;
    bases->Pmgr0Base = desc->Pmgr0Base;
    bases->PmgrSubBase = desc->PmgrSubBase;
    bases->Dart0Base = desc->Dart0Base;
    bases->Dart1Base = desc->Dart1Base;
    bases->MboxBase = desc->MboxBase;
    bases->MboxSize = desc->MboxSize;
    bases->CoprocBase = desc->CoprocBase;
    bases->CoprocSize = desc->CoprocSize;
}

static __inline void
AppleAveAdtResolveFwLayout(
    APPLE_AVE_FW_LAYOUT_POLICY policy,
    uint32_t textCrc32,
    uint32_t textSize,
    uint32_t *outLayoutId,
    uint32_t *outFrameControl)
{
    if (!outLayoutId || !outFrameControl)
        return;
    *outLayoutId = APPLE_AVE_LAYOUT_UNKNOWN;
    *outFrameControl = 0u;

    switch (policy) {
    case APPLE_AVE_FW_POLICY_STAGE2_DENIED_26B123:
        *outLayoutId = APPLE_AVE_LAYOUT_26B123;
        return;

    case APPLE_AVE_FW_POLICY_STRICT_26A428_M5:
        if (textCrc32 == APPLE_AVE_CRC_T8142_26A428) {
            *outLayoutId = APPLE_AVE_LAYOUT_26A428;
            *outFrameControl = 0u;
        } else if (textCrc32 == APPLE_AVE_CRC_T8142_26B123) {
            *outLayoutId = APPLE_AVE_LAYOUT_26A428;
            *outFrameControl = 1u;
        }
        return;

    case APPLE_AVE_FW_POLICY_STRICT_26A428_T6050:
        if (textCrc32 == APPLE_AVE_CRC_T6050_26A428 ||
            textCrc32 == APPLE_AVE_CRC_T6050_26C5035) {
            *outLayoutId = APPLE_AVE_LAYOUT_26A428;
        }
        return;

    case APPLE_AVE_FW_POLICY_LEGACY_9003_BOOTWORD:
        if (textCrc32 == APPLE_AVE_CRC_T6040_25G83 ||
            textCrc32 == APPLE_AVE_CRC_T6041_25G83 ||
            textCrc32 == APPLE_AVE_CRC_9003_78_0) {
            *outLayoutId = APPLE_AVE_LAYOUT_9003_78_0;
        }
        return;

    case APPLE_AVE_FW_POLICY_COUNTED_26B123:
        if (textCrc32 == APPLE_AVE_CRC_T6031_26B123 ||
            textCrc32 == APPLE_AVE_CRC_T8122_26B123 ||
            textCrc32 == APPLE_AVE_CRC_T8132_26B123 ||
            textSize == 0x154000u || textSize == 0x134000u) {
            *outLayoutId = APPLE_AVE_LAYOUT_26B123;
        } else if (textSize == 0x14C000u) {
            *outLayoutId = APPLE_AVE_LAYOUT_9003_78_0;
        }
        return;

    default:
        return;
    }
}

static __inline APPLE_AVE_DART_GEN
AppleAveAdtClassifyDartCompat(const uint8_t *propVal, uint32_t propSize)
{
    if (!propVal || propSize == 0u)
        return APPLE_AVE_DART_UNKNOWN;
    if (AppleAdtCompatListContains(propVal, propSize, "dart,gen3") ||
        AppleAdtCompatListContains(propVal, propSize, "dart,t8152"))
        return APPLE_AVE_DART_GEN3;
    if (AppleAdtCompatListContains(propVal, propSize, "dart,t8110"))
        return APPLE_AVE_DART_T8110;
    if (AppleAdtCompatListContains(propVal, propSize, "dart,t6000"))
        return APPLE_AVE_DART_T6000;
    if (AppleAdtCompatListContains(propVal, propSize, "dart,t8020"))
        return APPLE_AVE_DART_T8020;
    return APPLE_AVE_DART_UNKNOWN;
}

static __inline int
AppleAveAdtTranslatePmgrBank(
    const APPLE_AVE_ADT_MMIO *adt,
    uint32_t bankIndex,
    uint64_t *outPa,
    uint64_t *outSize)
{
    if (!adt || !outPa || !outSize)
        return 0;
    *outPa = 0ULL;
    *outSize = 0ULL;

    if (bankIndex < adt->PmgrRegCount) {
        *outPa = adt->PmgrRegPa[bankIndex];
        *outSize = adt->PmgrRegSize[bankIndex];
        return (*outPa != 0ULL) ? 1 : 0;
    }

    if (!adt->PmgrRegProp || bankIndex >= adt->PmgrTotalBanks)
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
AppleAveAdtValidateEngine(
    const APPLE_AVE_ADT_ENGINE_DESC *desc,
    const APPLE_AVE_ADT_MMIO *adt,
    APPLE_AVE_FAIL_REASON *outReason)
{
    if (outReason)
        *outReason = APPLE_AVE_FAIL_NONE;
    if (!desc) {
        if (outReason) *outReason = APPLE_AVE_FAIL_UNSUPPORTED_SOC;
        return 0;
    }
    if (!adt)
        return 1;

    if (adt->HasAveCompat && !adt->AveCompatOk) {
        if (outReason) *outReason = APPLE_AVE_FAIL_BAD_AVE_COMPAT;
        return 0;
    }
    if (adt->DartGen != APPLE_AVE_DART_UNKNOWN &&
        adt->DartGen != desc->ExpectedDartGen) {
        if (outReason) *outReason = APPLE_AVE_FAIL_DART_GEN_MISMATCH;
        return 0;
    }
    if ((desc->UsePmgr2Psd && adt->PmgrIsPmgr1) ||
        (!desc->UsePmgr2Psd && adt->PmgrIsPmgr2)) {
        if (outReason) *outReason = APPLE_AVE_FAIL_PMGR_GEN_MISMATCH;
        return 0;
    }
    if (desc->PmgrBankIndex > 0u && adt->PmgrTotalBanks > 0u) {
        uint64_t checkPa = 0ULL;
        uint64_t checkSz = 0ULL;
        if (!AppleAveAdtTranslatePmgrBank(adt, desc->PmgrBankIndex, &checkPa, &checkSz)) {
            if (outReason) *outReason = APPLE_AVE_FAIL_PMGR_BANK_MISSING;
            return 0;
        }
    }
    return 1;
}

static __inline int
AppleAveAdtWalkCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_AVE_ADT_WALK_CTX *w = (APPLE_AVE_ADT_WALK_CTX *)userCtx;
    (void)propRawSize;

    if (depth == 1u) {
        (void)AppleAdtHandleArmIoRootProp(&w->Root, path, pathLen, depth,
                                          propName, propVal, propSize);
        return 1;
    }

    if (depth != 2u || !AppleAdtStrEq(path[1], pathLen[1], "arm-io"))
        return 1;

    if (w->AveNodeName &&
        (AppleAdtStrEq(path[2], pathLen[2], w->AveNodeName) ||
         (w->AveFallbackName && !w->AveMatchedExact &&
          AppleAdtStrEq(path[2], pathLen[2], w->AveFallbackName)))) {
        int isExact = AppleAdtStrEq(path[2], pathLen[2], w->AveNodeName);
        if (AppleAdtStrEq(propName, 32u, "compatible") && propSize > 0u &&
            (isExact || !w->AveMatchedExact)) {
            w->HasAveCompat = 1u;
            if (AppleAdtCompatListHasPrefix(propVal, propSize, "ave"))
                w->AveCompatOk = 1u;
        } else if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 48u &&
                   (isExact || !w->AveMatchedExact)) {
            if (isExact)
                w->AveMatchedExact = 1u;
            w->CoprocBus = AppleAdtRd64(propVal + 16u);
            w->CoprocSize = AppleAdtRd64(propVal + 24u);
            w->HasCoproc = (w->CoprocSize != 0ULL) ? 1u : 0u;
            w->MboxBus = AppleAdtRd64(propVal + 32u);
            w->MboxSize = AppleAdtRd64(propVal + 40u);
            w->HasMbox = (w->MboxSize != 0ULL) ? 1u : 0u;
            if (propSize >= 64u) {
                w->AvePmgrBus = AppleAdtRd64(propVal + 48u);
                w->AvePmgrSize = AppleAdtRd64(propVal + 56u);
                w->HasAvePmgr = (w->AvePmgrSize != 0ULL) ? 1u : 0u;
            } else {
                w->AvePmgrBus = 0ULL;
                w->AvePmgrSize = 0ULL;
                w->HasAvePmgr = 0u;
            }
        }
    } else if (w->DartNodeName &&
               (AppleAdtStrEq(path[2], pathLen[2], w->DartNodeName) ||
                (w->DartFallbackName && !w->DartMatchedExact &&
                 AppleAdtStrEq(path[2], pathLen[2], w->DartFallbackName)))) {
        int isExact = AppleAdtStrEq(path[2], pathLen[2], w->DartNodeName);
        if (AppleAdtStrEq(propName, 32u, "compatible") && propSize > 0u &&
            (isExact || !w->DartMatchedExact)) {
            w->DartGen = AppleAveAdtClassifyDartCompat(propVal, propSize);
        } else if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u &&
                   (isExact || !w->DartMatchedExact)) {
            if (isExact)
                w->DartMatchedExact = 1u;
            w->Dart0Bus = AppleAdtRd64(propVal + 0u);
            w->Dart0Size = AppleAdtRd64(propVal + 8u);
            w->HasDart0 = (w->Dart0Size != 0ULL) ? 1u : 0u;
            if (propSize >= 32u) {
                w->Dart1Bus = AppleAdtRd64(propVal + 16u);
                w->Dart1Size = AppleAdtRd64(propVal + 24u);
                w->HasDart1 = (w->Dart1Size != 0ULL) ? 1u : 0u;
            } else {
                w->Dart1Bus = 0ULL;
                w->Dart1Size = 0ULL;
                w->HasDart1 = 0u;
            }
        }
    } else if (AppleAdtStrEq(path[2], pathLen[2], "pmgr")) {
        AppleAdtHandlePmgrProp(&w->Pmgr, propName, propVal, propSize);
        if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u && !w->PmgrRegProp) {
            w->PmgrRegProp = propVal;
            w->PmgrRegPropSize = propSize;
        }
    } else if (AppleAdtStrEq(path[2], pathLen[2], "pmgr-child")) {
        if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u && !w->HasPmgrChild) {
            w->PmgrChildBus = AppleAdtRd64(propVal + 0u);
            w->PmgrChildSize = AppleAdtRd64(propVal + 8u);
            w->HasPmgrChild = (w->PmgrChildSize != 0ULL) ? 1u : 0u;
        }
    }

    return 1;
}

static __inline int
AppleAveAdtQueryEngineMmio(
    const uint8_t *buf,
    uint32_t size,
    const char *aveNodeName,
    const char *dartNodeName,
    APPLE_AVE_ADT_MMIO *out)
{
    APPLE_AVE_ADT_WALK_CTX w;
    uint8_t *p;

    if (!buf || size < 64u || !aveNodeName || !dartNodeName || !out)
        return 0;

    p = (uint8_t *)out;
    for (size_t i = 0u; i < sizeof(*out); ++i)
        p[i] = 0u;
    p = (uint8_t *)&w;
    for (size_t i = 0u; i < sizeof(w); ++i)
        p[i] = 0u;

    w.AveNodeName = aveNodeName;
    if (AppleAdtStrEq(aveNodeName, 16u, "ave"))
        w.AveFallbackName = "ave0";
    else if (AppleAdtStrEq(aveNodeName, 16u, "ave0"))
        w.AveFallbackName = "ave";

    w.DartNodeName = dartNodeName;
    if (AppleAdtStrEq(dartNodeName, 16u, "dart-ave"))
        w.DartFallbackName = "dart-ave0";
    else if (AppleAdtStrEq(dartNodeName, 16u, "dart-ave0"))
        w.DartFallbackName = "dart-ave";

    if (!AppleAdtWalkProps(buf, size, AppleAveAdtWalkCallback, &w))
        return 0;

    out->ChipId = AppleAdtRootChipId(&w.Root);
    out->PmgrIsPmgr2 = w.Pmgr.IsPmgr2;
    out->PmgrIsPmgr1 = w.Pmgr.IsPmgr1;
    out->HasAveCompat = w.HasAveCompat;
    out->AveCompatOk = w.AveCompatOk;
    out->DartGen = w.DartGen;
    out->RangeCount = w.Root.RangeCount;
    for (uint32_t i = 0u; i < w.Root.RangeCount && i < APPLE_ADT_MAX_ARMIO_RANGES; ++i)
        out->Ranges[i] = w.Root.Ranges[i];
    out->PmgrRegProp = w.PmgrRegProp;
    out->PmgrRegPropSize = w.PmgrRegPropSize;
    out->PmgrTotalBanks = w.PmgrRegPropSize / 16u;

    if (w.HasCoproc && w.CoprocSize >= 0x400000ULL && w.CoprocSize <= 0x1000000ULL) {
        uint64_t pa = AppleAdtTranslateArmIoAddr(w.Root.Ranges, w.Root.RangeCount, w.CoprocBus, w.CoprocSize);
        if (pa != 0ULL && (pa & 0x3FFFULL) == 0ULL) {
            out->CoprocPa = pa;
            out->CoprocSize = w.CoprocSize;
            out->ValidMask |= APPLE_AVE_ADT_RES_COPROC;
        }
    }

    if (w.HasMbox && w.MboxSize >= 0x4000ULL && w.MboxSize <= 0x10000ULL) {
        uint64_t pa = AppleAdtTranslateArmIoAddr(w.Root.Ranges, w.Root.RangeCount, w.MboxBus, w.MboxSize);
        if (pa != 0ULL && (pa & 0x3FFFULL) == 0ULL) {
            out->MboxPa = pa;
            out->MboxSize = w.MboxSize;
            out->ValidMask |= APPLE_AVE_ADT_RES_MBOX;
        }
    }

    if (w.HasAvePmgr) {
        uint64_t pa = AppleAdtTranslateArmIoAddr(w.Root.Ranges, w.Root.RangeCount, w.AvePmgrBus, w.AvePmgrSize);
        if (pa != 0ULL) {
            out->AvePmgrRegPa = pa;
            out->AvePmgrRegSize = w.AvePmgrSize;
            out->HasAvePmgrReg = 1u;
        }
    }

    if (w.HasDart0 && w.Dart0Size >= 0x4000ULL) {
        uint64_t pa = AppleAdtTranslateArmIoAddr(w.Root.Ranges, w.Root.RangeCount, w.Dart0Bus, w.Dart0Size);
        if (pa != 0ULL && (pa & 0x3FFFULL) == 0ULL) {
            out->Dart0Pa = pa;
            out->Dart0Size = w.Dart0Size;
            out->ValidMask |= APPLE_AVE_ADT_RES_DART0;
        }
    }

    if (w.HasDart1 && w.Dart1Size >= 0x4000ULL) {
        uint64_t pa = AppleAdtTranslateArmIoAddr(w.Root.Ranges, w.Root.RangeCount, w.Dart1Bus, w.Dart1Size);
        if (pa != 0ULL && (pa & 0x3FFFULL) == 0ULL) {
            out->Dart1Pa = pa;
            out->Dart1Size = w.Dart1Size;
            out->ValidMask |= APPLE_AVE_ADT_RES_DART1;
        }
    }

    out->PmgrRegCount = AppleAdtTranslatePmgrBanks(
        &w.Pmgr, w.Root.Ranges, w.Root.RangeCount,
        out->PmgrRegPa, out->PmgrRegSize, APPLE_AVE_ADT_MAX_PMGR_REGS);
    if (out->PmgrRegCount > 0u)
        out->ValidMask |= APPLE_AVE_ADT_RES_PMGR;

    if (w.HasPmgrChild && w.PmgrChildSize >= 0x4000ULL) {
        uint64_t pa = AppleAdtTranslateArmIoAddr(w.Root.Ranges, w.Root.RangeCount,
                                                w.PmgrChildBus, w.PmgrChildSize);
        if (pa != 0ULL && (pa & 0x3FFFULL) == 0ULL) {
            out->PmgrChildPa = pa;
            out->PmgrChildSize = w.PmgrChildSize;
            out->ValidMask |= APPLE_AVE_ADT_RES_PMGR_CHILD;
        }
    }

    return (out->ChipId != 0u || out->ValidMask != 0u || out->HasAveCompat ||
            out->DartGen != APPLE_AVE_DART_UNKNOWN ||
            out->PmgrIsPmgr1 || out->PmgrIsPmgr2) ? 1 : 0;
}

static __inline uint64_t
AppleAveAdtMatchPmgrBankPa(const APPLE_AVE_ADT_MMIO *adt, uint64_t wantBase)
{
    if (!adt || wantBase == 0ULL)
        return 0ULL;

    for (uint32_t k = 0u; k < adt->PmgrRegCount; ++k) {
        if (adt->PmgrRegPa[k] == wantBase)
            return wantBase;
    }

    /* Scan banks beyond index 15 directly from raw /arm-io/pmgr reg[] (e.g. T6050 bank 46). */
    if (adt->PmgrRegProp && adt->PmgrTotalBanks > adt->PmgrRegCount) {
        uint32_t limit = adt->PmgrTotalBanks;
        if (limit > 128u)
            limit = 128u;
        for (uint32_t k = adt->PmgrRegCount; k < limit; ++k) {
            uint32_t off = k * 16u;
            if (off + 16u > adt->PmgrRegPropSize)
                break;
            uint64_t bus = AppleAdtRd64(adt->PmgrRegProp + off);
            uint64_t sz = AppleAdtRd64(adt->PmgrRegProp + off + 8u);
            if (sz < 0x1000ULL)
                continue;
            uint64_t pa = AppleAdtTranslateArmIoAddr(adt->Ranges, adt->RangeCount, bus, sz);
            if (pa == wantBase)
                return wantBase;
        }
    }

    return 0ULL;
}

static __inline uint32_t
AppleAveAdtApplyOverrides(const APPLE_AVE_ADT_MMIO *adt, APPLE_AVE_MMIO_BASES *bases)
{
    uint32_t applied = 0u;

    if (!adt || !bases)
        return 0u;

    if ((adt->ValidMask & APPLE_AVE_ADT_RES_COPROC) != 0u &&
        adt->CoprocSize >= (uint64_t)bases->CoprocSize) {
        bases->CoprocBase = adt->CoprocPa;
        applied |= APPLE_AVE_ADT_RES_COPROC;
    }

    if ((adt->ValidMask & APPLE_AVE_ADT_RES_MBOX) != 0u &&
        adt->MboxSize >= (uint64_t)bases->MboxSize) {
        bases->MboxBase = adt->MboxPa;
        applied |= APPLE_AVE_ADT_RES_MBOX;
    }

    if ((adt->ValidMask & APPLE_AVE_ADT_RES_DART0) != 0u) {
        bases->Dart0Base = adt->Dart0Pa;
        applied |= APPLE_AVE_ADT_RES_DART0;
    }

    if ((adt->ValidMask & APPLE_AVE_ADT_RES_DART1) != 0u &&
        bases->Dart1Base != 0ULL) {
        bases->Dart1Base = adt->Dart1Pa;
        applied |= APPLE_AVE_ADT_RES_DART1;
    }

    if (bases->UsePmgr2Psd) {
        if (adt->PmgrRegCount > 0u && !adt->PmgrIsPmgr1) {
            bases->PmgrBase = adt->PmgrRegPa[0];
            applied |= APPLE_AVE_ADT_RES_PMGR;
        }
        if ((adt->ValidMask & APPLE_AVE_ADT_RES_PMGR_CHILD) != 0u &&
            adt->PmgrChildPa <= (~0ULL) - 0x8000ULL) {
            bases->Pmgr0Base = adt->PmgrChildPa;
            bases->PmgrSubBase = adt->PmgrChildPa + 0x8000ULL;
            applied |= APPLE_AVE_ADT_RES_PMGR_CHILD;
        }
    } else if (!adt->PmgrIsPmgr2) {
        uint64_t resolvedPmgr = 0ULL;
        if (adt->HasAvePmgrReg && adt->AvePmgrRegPa >= (uint64_t)bases->FirstPmgrDomainOff) {
            uint64_t wantBase = adt->AvePmgrRegPa - (uint64_t)bases->FirstPmgrDomainOff;
            resolvedPmgr = AppleAveAdtMatchPmgrBankPa(adt, wantBase);
            if (resolvedPmgr == 0ULL && adt->PmgrRegCount == 0u &&
                adt->PmgrTotalBanks == 0u && (wantBase & 0xFFFFULL) == 0ULL) {
                resolvedPmgr = wantBase;
            }
        }
        if (resolvedPmgr == 0ULL) {
            if (bases->PmgrBankIndex > 0u) {
                uint64_t bankPa = 0ULL;
                uint64_t bankSz = 0ULL;
                if (AppleAveAdtTranslatePmgrBank(adt, bases->PmgrBankIndex, &bankPa, &bankSz))
                    resolvedPmgr = bankPa;
            } else if (bases->EngineIndex == 0u && adt->PmgrRegCount > 0u) {
                resolvedPmgr = adt->PmgrRegPa[0];
            }
        }
        if (resolvedPmgr != 0ULL) {
            bases->PmgrBase = resolvedPmgr;
            applied |= APPLE_AVE_ADT_RES_PMGR;
        }
    }

    return applied;
}

#endif /* APPLE_AVE_ADT_CORE_H_ */
