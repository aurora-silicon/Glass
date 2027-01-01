/* SPDX-License-Identifier: MIT */
#ifndef APPLE_BCM_DART_ADT_H
#define APPLE_BCM_DART_ADT_H

/*
 * Portable live-ADT /arm-io/dart-apcie0 inspection and direct-bypass policy
 * resolver shared by AppleBcmWifi.sys and AppleBcmBluetooth.sys.
 *
 * Broadcom PCIe Wi-Fi/BT parts (BCM4378 / BCM4387 / BCM4388) span multiple
 * Apple Silicon DART generations:
 *   - T8103 (M1, dart,t8020): 36-bit PA, direct T8020 bypass, Wi-Fi SID 0,
 *     BT SID 1, PAGE_WRITECOMBINE BAR mapping.
 *   - T6000/T6001/T6002 (M1 Pro/Max/Ultra, dart,t6000): 42-bit PA, direct
 *     T6000 bypass, Wi-Fi & BT SID 1, PAGE_WRITECOMBINE BAR mapping.
 *   - T8112 (M2 Air/13" MBP/mini — BCM4378/BCM4387!), T6020/T6021/T6022,
 *     T8122/T603x, T8132/T604x, T8142 J704 (dart,t8110): owned by
 *     AppleDart.sys, PAGE_NOCACHE BAR mapping, NEVER direct T8020 bypass.
 *
 * Keying direct bypass off Broadcom PCI device ID breaks M2 (T8112) Macs and
 * hardcoding per-SoC DART physical addresses breaks any non-matching MMIO
 * layout. Instead, this header inspects live ADT /arm-io/dart-apcie0 (compatible +
 * translated reg[0]) as the single source of truth for both drivers and both
 * BAR protection and DART client open/acquire.
 *
 * Pure portable C11: no WDK/WDF dependencies, host-testable under ASan/UBSan.
 */

#include <stddef.h>
#include <stdint.h>

#include "../../common/adt/AppleAdtCore.h"
#include "AppleDartClientAbi.h"

#define APPLE_BCM_DART_APCIE0_MIN_SIZE UINT64_C(0x4000)
#define APPLE_BCM_DART_MMIO_MIN_PA     UINT64_C(0x100000000)
#define APPLE_BCM_DART_MMIO_ALIGN_MASK UINT64_C(0x3fff)

#define APPLE_T8103_DART_WIFI_SID 0u
#define APPLE_T8103_DART_BT_SID   1u
#define APPLE_T6000_DART_WIFI_SID 1u
#define APPLE_T6000_DART_BT_SID   1u
#define APPLE_BCM_DART_SID_UNSET  0xffffffffu

typedef enum _APPLE_BCM_DART_BYPASS_PTE_FORMAT {
    APPLE_BCM_DART_BYPASS_PTE_T8020 = 0,
    APPLE_BCM_DART_BYPASS_PTE_T6000 = 1,
} APPLE_BCM_DART_BYPASS_PTE_FORMAT;

typedef enum _APPLE_BCM_DART_ADT_COMPAT {
    APPLE_BCM_DART_ADT_COMPAT_NONE = 0,
    APPLE_BCM_DART_ADT_COMPAT_T8020 = 1,
    APPLE_BCM_DART_ADT_COMPAT_T6000 = 2,
    APPLE_BCM_DART_ADT_COMPAT_T8110 = 3,
    APPLE_BCM_DART_ADT_COMPAT_GEN3 = 4,
    APPLE_BCM_DART_ADT_COMPAT_UNKNOWN = 5,
    APPLE_BCM_DART_ADT_COMPAT_CONFLICT = 6,
} APPLE_BCM_DART_ADT_COMPAT;

typedef enum _APPLE_BCM_DART_OVERRIDE {
    APPLE_BCM_DART_OVERRIDE_AUTO = 0,         /* DartBypass registry value absent */
    APPLE_BCM_DART_OVERRIDE_DISABLE = 1,      /* DartBypass == 0 (force AppleDart.sys) */
    APPLE_BCM_DART_OVERRIDE_FORCE_DIRECT = 2, /* DartBypass != 0 (verified against ADT) */
} APPLE_BCM_DART_OVERRIDE;

typedef enum _APPLE_BCM_DART_POLICY_STATUS {
    APPLE_BCM_DART_POLICY_OK = 0,
    APPLE_BCM_DART_POLICY_ERR_INVALID_ARG = -1,
    APPLE_BCM_DART_POLICY_ERR_ADT_UNAVAILABLE = -2,
    APPLE_BCM_DART_POLICY_ERR_INCOMPATIBLE_DART = -3,
    APPLE_BCM_DART_POLICY_ERR_INVALID_REG = -4,
    APPLE_BCM_DART_POLICY_ERR_INVALID_RID = -5,
} APPLE_BCM_DART_POLICY_STATUS;

typedef struct _APPLE_BCM_DART_ADT_INFO {
    uint32_t AdtAvailable;
    uint32_t NodeFound;
    uint32_t RegValid;
    uint32_t Compat; /* APPLE_BCM_DART_ADT_COMPAT */
    uint64_t DartPa;
    uint64_t DartSize;
    uint32_t ChipId;
    uint32_t Reserved;
} APPLE_BCM_DART_ADT_INFO;

typedef struct _APPLE_BCM_DART_POLICY {
    int32_t Status;               /* APPLE_BCM_DART_POLICY_STATUS */
    uint32_t Override;            /* APPLE_BCM_DART_OVERRIDE */
    uint32_t UseDirectBypass;     /* 1 => direct T8020/T6000 bypass, 0 => AppleDart.sys */
    uint32_t UseWriteCombineBars; /* 1 => PAGE_WRITECOMBINE, 0 => PAGE_NOCACHE */
    uint64_t BypassDartBase;      /* live ADT /arm-io/dart-apcie0 reg[0] PA */
    uint32_t BypassSid;           /* resolved SID or APPLE_BCM_DART_SID_UNSET if Rid==0 */
    uint32_t BypassPteFormat;     /* APPLE_BCM_DART_BYPASS_PTE_FORMAT */
    APPLE_BCM_DART_ADT_INFO DartInfo;
} APPLE_BCM_DART_POLICY, *PAPPLE_BCM_DART_POLICY;

static __inline const char *
AppleBcmDartCompatName(uint32_t compat)
{
    switch (compat) {
    case APPLE_BCM_DART_ADT_COMPAT_T8020:
        return "dart,t8020";
    case APPLE_BCM_DART_ADT_COMPAT_T6000:
        return "dart,t6000";
    case APPLE_BCM_DART_ADT_COMPAT_T8110:
        return "dart,t8110";
    case APPLE_BCM_DART_ADT_COMPAT_GEN3:
        return "dart,gen3";
    case APPLE_BCM_DART_ADT_COMPAT_UNKNOWN:
        return "unknown";
    case APPLE_BCM_DART_ADT_COMPAT_CONFLICT:
        return "conflict";
    default:
        return "none";
    }
}

static __inline const char *
AppleBcmDartOverrideName(uint32_t overrideMode)
{
    switch (overrideMode) {
    case APPLE_BCM_DART_OVERRIDE_AUTO:
        return "auto";
    case APPLE_BCM_DART_OVERRIDE_DISABLE:
        return "disable";
    case APPLE_BCM_DART_OVERRIDE_FORCE_DIRECT:
        return "force-direct";
    default:
        return "invalid";
    }
}

static __inline int
AppleBcmDartBypassSidForRid(uint32_t compat, uint32_t rid, uint32_t *sidOut)
{
    if (sidOut == NULL)
        return 0;
    *sidOut = APPLE_BCM_DART_SID_UNSET;

    if (compat == (uint32_t)APPLE_BCM_DART_ADT_COMPAT_T8020) {
        if (rid == NTASI_DART_CLIENT_WIFI_RID) {
            *sidOut = APPLE_T8103_DART_WIFI_SID;
            return 1;
        }
        if (rid == NTASI_DART_CLIENT_BLUETOOTH_RID) {
            *sidOut = APPLE_T8103_DART_BT_SID;
            return 1;
        }
        return 0;
    }

    if (compat == (uint32_t)APPLE_BCM_DART_ADT_COMPAT_T6000) {
        if (rid == NTASI_DART_CLIENT_WIFI_RID) {
            *sidOut = APPLE_T6000_DART_WIFI_SID;
            return 1;
        }
        if (rid == NTASI_DART_CLIENT_BLUETOOTH_RID) {
            *sidOut = APPLE_T6000_DART_BT_SID;
            return 1;
        }
        return 0;
    }

    return 0;
}

typedef struct _APPLE_BCM_DART_ADT_WALK_CTX {
    APPLE_ADT_ARMIO_ROOT Root;
    uint32_t SawValidRoot;
    uint32_t NodeFound;
    uint32_t HaveReg;
    uint32_t RegMalformed;
    uint32_t HaveCompat;
    uint32_t Compat;
    uint64_t DartBus;
    uint64_t DartSize;
} APPLE_BCM_DART_ADT_WALK_CTX;

static __inline int
AppleBcmDartTranslateArmIoReg(const APPLE_ADT_ARMIO_RANGE *ranges,
                              uint32_t rangeCount, uint64_t busAddr,
                              uint64_t regSize, uint64_t *paOut)
{
    uint64_t pa = busAddr;

    if (paOut == NULL || regSize < APPLE_BCM_DART_APCIE0_MIN_SIZE)
        return 0;

    if (rangeCount > 0u && ranges != NULL) {
        int matched = 0;
        for (uint32_t i = 0u; i < rangeCount; ++i) {
            uint64_t b = ranges[i].BusAddr;
            uint64_t s = ranges[i].Size;
            if (busAddr >= b) {
                uint64_t off = busAddr - b;
                if (off <= s && regSize <= s - off) {
                    if (off > UINT64_MAX - ranges[i].ParentAddr)
                        return 0;
                    pa = ranges[i].ParentAddr + off;
                    matched = 1;
                    break;
                }
            }
        }
        if (!matched)
            return 0;
    }

    if (pa < APPLE_BCM_DART_MMIO_MIN_PA ||
        (pa & APPLE_BCM_DART_MMIO_ALIGN_MASK) != 0ULL ||
        regSize > UINT64_MAX - pa) {
        return 0;
    }

    *paOut = pa;
    return 1;
}

static __inline uint32_t
AppleBcmDartClassifyCompat(const uint8_t *propVal, uint32_t propSize)
{
    int hasT8020 = AppleAdtCompatListContains(propVal, propSize, "dart,t8020");
    int hasT6000 = AppleAdtCompatListContains(propVal, propSize, "dart,t6000");
    int hasT8110 = AppleAdtCompatListContains(propVal, propSize, "dart,t8110");
    int hasGen3 = AppleAdtCompatListContains(propVal, propSize, "dart,gen3");
    int matchCount = hasT8020 + hasT6000 + hasT8110 + hasGen3;

    if (matchCount > 1)
        return (uint32_t)APPLE_BCM_DART_ADT_COMPAT_CONFLICT;
    if (hasT8020)
        return (uint32_t)APPLE_BCM_DART_ADT_COMPAT_T8020;
    if (hasT6000)
        return (uint32_t)APPLE_BCM_DART_ADT_COMPAT_T6000;
    if (hasT8110)
        return (uint32_t)APPLE_BCM_DART_ADT_COMPAT_T8110;
    if (hasGen3)
        return (uint32_t)APPLE_BCM_DART_ADT_COMPAT_GEN3;
    return propSize > 0u ? (uint32_t)APPLE_BCM_DART_ADT_COMPAT_UNKNOWN
                         : (uint32_t)APPLE_BCM_DART_ADT_COMPAT_NONE;
}

static __inline int
AppleBcmDartAdtWalkCallback(const char *const *path, const uint32_t *pathLen,
                            uint32_t depth, const char *propName,
                            const uint8_t *propVal, uint32_t propSize,
                            uint32_t propRawSize, void *userCtx)
{
    APPLE_BCM_DART_ADT_WALK_CTX *ctx = (APPLE_BCM_DART_ADT_WALK_CTX *)userCtx;
    (void)propRawSize;

    if (depth == 0u) {
        if (AppleAdtStrEq(path[0], pathLen[0], "device-tree"))
            ctx->SawValidRoot = 1u;
        return 1;
    }

    if (depth == 1u) {
        (void)AppleAdtHandleArmIoRootProp(&ctx->Root, path, pathLen, depth,
                                          propName, propVal, propSize);
        return 1;
    }

    /* Strictly match depth-2 /arm-io/dart-apcie0; ignore depth-3 child mappers. */
    if (depth == 2u && AppleAdtStrEq(path[1], pathLen[1], "arm-io") &&
        AppleAdtStrEq(path[2], pathLen[2], "dart-apcie0")) {
        ctx->NodeFound = 1u;
        if (AppleAdtStrEq(propName, 32u, "reg")) {
            if (!ctx->HaveReg && !ctx->RegMalformed) {
                if (propSize >= 16u && (propSize % 16u) == 0u) {
                    ctx->DartBus = AppleAdtRd64(propVal + 0u);
                    ctx->DartSize = AppleAdtRd64(propVal + 8u);
                    ctx->HaveReg = 1u;
                } else {
                    ctx->RegMalformed = 1u;
                }
            }
        } else if (AppleAdtStrEq(propName, 32u, "compatible")) {
            uint32_t classified = AppleBcmDartClassifyCompat(propVal, propSize);
            if (!ctx->HaveCompat) {
                ctx->Compat = classified;
                ctx->HaveCompat = 1u;
            } else if (ctx->Compat != classified) {
                ctx->Compat = (uint32_t)APPLE_BCM_DART_ADT_COMPAT_CONFLICT;
            }
        }
    }

    return 1;
}

/*
 * Inspect live ADT for /arm-io/dart-apcie0 compatible + translated reg[0].
 * Returns 1 when /arm-io/dart-apcie0 was found in a valid ADT, 0 otherwise.
 */
static __inline int
AppleBcmDartAdtQueryPcie0(const uint8_t *buf, uint32_t size,
                          APPLE_BCM_DART_ADT_INFO *out)
{
    APPLE_BCM_DART_ADT_WALK_CTX ctx;
    uint8_t *p;

    if (out == NULL)
        return 0;
    p = (uint8_t *)out;
    for (size_t i = 0u; i < sizeof(*out); ++i)
        p[i] = 0u;

    if (buf == NULL || size < 64u)
        return 0;

    {
        uint32_t nProps = AppleAdtRd32(buf + 0u);
        uint32_t nChildren = AppleAdtRd32(buf + 4u);
        if (nProps == 0u || nProps >= 512u || nChildren == 0u ||
            nChildren >= 512u)
            return 0;
    }

    p = (uint8_t *)&ctx;
    for (size_t i = 0u; i < sizeof(ctx); ++i)
        p[i] = 0u;

    (void)AppleAdtWalkProps(buf, size, AppleBcmDartAdtWalkCallback, &ctx);
    if (!ctx.SawValidRoot)
        return 0;

    out->AdtAvailable = 1u;
    out->ChipId = AppleAdtRootChipId(&ctx.Root);
    if (!ctx.NodeFound)
        return 0;

    out->NodeFound = 1u;
    out->Compat = ctx.HaveCompat ? ctx.Compat
                                 : (uint32_t)APPLE_BCM_DART_ADT_COMPAT_NONE;

    if (ctx.HaveReg && !ctx.RegMalformed) {
        uint64_t pa = 0ULL;
        if (AppleBcmDartTranslateArmIoReg(ctx.Root.Ranges, ctx.Root.RangeCount,
                                          ctx.DartBus, ctx.DartSize, &pa)) {
            out->RegValid = 1u;
            out->DartPa = pa;
            out->DartSize = ctx.DartSize;
        }
    }

    return 1;
}

/*
 * Resolve direct-bypass vs AppleDart.sys policy and BAR mapping attribute from
 * optional registry override + live ADT /arm-io/dart-apcie0 facts.
 *
 * Pass Rid == 0 when only device-level mode/BAR/base resolution is needed (the
 * SID is left as APPLE_BCM_DART_SID_UNSET and resolved at Acquire time).
 *
 * Returns 1 on a valid resolved policy (out->Status == OK), 0 on fail-closed
 * refusal (out->Status < 0).
 */
static __inline int
AppleBcmDartResolvePolicy(uint32_t overrideMode,
                          const APPLE_BCM_DART_ADT_INFO *dartInfo,
                          uint32_t rid, APPLE_BCM_DART_POLICY *out)
{
    uint8_t *p;
    int isDirectCompat = 0;
    uint32_t pteFormat = (uint32_t)APPLE_BCM_DART_BYPASS_PTE_T8020;

    if (out == NULL)
        return 0;
    p = (uint8_t *)out;
    for (size_t i = 0u; i < sizeof(*out); ++i)
        p[i] = 0u;

    out->Override = overrideMode;
    out->BypassSid = APPLE_BCM_DART_SID_UNSET;
    if (dartInfo != NULL)
        out->DartInfo = *dartInfo;

    if (overrideMode != (uint32_t)APPLE_BCM_DART_OVERRIDE_AUTO &&
        overrideMode != (uint32_t)APPLE_BCM_DART_OVERRIDE_DISABLE &&
        overrideMode != (uint32_t)APPLE_BCM_DART_OVERRIDE_FORCE_DIRECT) {
        out->Status = (int32_t)APPLE_BCM_DART_POLICY_ERR_INVALID_ARG;
        return 0;
    }

    /* Explicit DartBypass=0 debug override: always route to AppleDart.sys. */
    if (overrideMode == (uint32_t)APPLE_BCM_DART_OVERRIDE_DISABLE) {
        out->Status = (int32_t)APPLE_BCM_DART_POLICY_OK;
        return 1;
    }

    /* Live ADT unavailable or /arm-io/dart-apcie0 missing. */
    if (dartInfo == NULL || !dartInfo->AdtAvailable || !dartInfo->NodeFound) {
        if (overrideMode == (uint32_t)APPLE_BCM_DART_OVERRIDE_FORCE_DIRECT) {
            out->Status = (int32_t)APPLE_BCM_DART_POLICY_ERR_ADT_UNAVAILABLE;
            return 0;
        }
        /* AUTO without live ADT: never guess hardcoded PAs; route to AppleDart.sys. */
        out->Status = (int32_t)APPLE_BCM_DART_POLICY_OK;
        return 1;
    }

    /* Contradictory compatible tokens always fail closed. */
    if (dartInfo->Compat == (uint32_t)APPLE_BCM_DART_ADT_COMPAT_CONFLICT) {
        out->Status = (int32_t)APPLE_BCM_DART_POLICY_ERR_INCOMPATIBLE_DART;
        return 0;
    }

    if (dartInfo->Compat == (uint32_t)APPLE_BCM_DART_ADT_COMPAT_T8020) {
        isDirectCompat = 1;
        pteFormat = (uint32_t)APPLE_BCM_DART_BYPASS_PTE_T8020;
    } else if (dartInfo->Compat == (uint32_t)APPLE_BCM_DART_ADT_COMPAT_T6000) {
        isDirectCompat = 1;
        pteFormat = (uint32_t)APPLE_BCM_DART_BYPASS_PTE_T6000;
    }

    if (!isDirectCompat) {
        /* dart,t8110 / dart,gen3 / unknown: forced direct bypass MUST fail closed. */
        if (overrideMode == (uint32_t)APPLE_BCM_DART_OVERRIDE_FORCE_DIRECT) {
            out->Status = (int32_t)APPLE_BCM_DART_POLICY_ERR_INCOMPATIBLE_DART;
            return 0;
        }
        out->Status = (int32_t)APPLE_BCM_DART_POLICY_OK;
        return 1;
    }

    /* Direct-bypass DART (dart,t8020 or dart,t6000): live ADT reg MUST be valid. */
    if (!dartInfo->RegValid || dartInfo->DartPa < APPLE_BCM_DART_MMIO_MIN_PA ||
        (dartInfo->DartPa & APPLE_BCM_DART_MMIO_ALIGN_MASK) != 0ULL ||
        dartInfo->DartSize < APPLE_BCM_DART_APCIE0_MIN_SIZE) {
        out->Status = (int32_t)APPLE_BCM_DART_POLICY_ERR_INVALID_REG;
        return 0;
    }

    if (rid != 0u) {
        uint32_t sid = APPLE_BCM_DART_SID_UNSET;
        if (!AppleBcmDartBypassSidForRid(dartInfo->Compat, rid, &sid)) {
            out->Status = (int32_t)APPLE_BCM_DART_POLICY_ERR_INVALID_RID;
            return 0;
        }
        out->BypassSid = sid;
    }

    out->UseDirectBypass = 1u;
    out->UseWriteCombineBars = 1u;
    out->BypassDartBase = dartInfo->DartPa;
    out->BypassPteFormat = pteFormat;
    out->Status = (int32_t)APPLE_BCM_DART_POLICY_OK;
    return 1;
}

#endif /* APPLE_BCM_DART_ADT_H */
