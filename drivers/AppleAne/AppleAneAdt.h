/* SPDX-License-Identifier: MIT */
/*
 * AppleAneAdt.h - Zero-allocation live-ADT MMIO, DART, PMGR, and SoC identity
 * discovery for AppleAne (H15 T6030/T6031/T6034, H17 T8142, H18 T8152).
 *
 * Pure C11 header with zero WDK dependencies so both the kernel driver and
 * host tests exercise identical ADT parsing and fail-closed SoC classification.
 */
#ifndef APPLE_ANE_ADT_H_
#define APPLE_ANE_ADT_H_

#include "AppleAdtCore.h"

#define APPLE_ANE_ADT_MAX_DARTS       4u
#define APPLE_ANE_ADT_MAX_ANE_REGS    16u
#define APPLE_ANE_ADT_MAX_DART_REGS   8u
#define APPLE_ANE_ADT_MAX_PMGR_REGS   16u

#define APPLE_ANE_ADT_RES_ENGINE      (1u << 0)
#define APPLE_ANE_ADT_RES_DARTS       (1u << 1)
#define APPLE_ANE_ADT_RES_PMGR        (1u << 2)
#define APPLE_ANE_ADT_RES_POSTMBOX    (1u << 3)
#define APPLE_ANE_ADT_RES_PSD         (1u << 4)
#define APPLE_ANE_ADT_RES_PMGR0       (1u << 5)
#define APPLE_ANE_ADT_RES_PMGR_SUB    (1u << 6)
#define APPLE_ANE_ADT_RES_DAPF_MMIO   (1u << 7)

typedef struct _APPLE_ANE_ADT_MMIO {
    uint32_t ChipId;
    uint32_t AneType;
    uint32_t ValidMask;
    uint32_t PmgrIsPmgr2;

    uint64_t EnginePa;
    uint64_t EngineSize;

    uint32_t DartCount;
    uint64_t DartPa[APPLE_ANE_ADT_MAX_DARTS];
    uint64_t DartSize[APPLE_ANE_ADT_MAX_DARTS];

    uint64_t DapfMmioPa;
    uint64_t DapfMmioSize;

    uint64_t PmgrPa;
    uint64_t PmgrSize;

    /* T8152+ PMGR2 / ASCWrap-v8 post-office resources */
    uint64_t PostOfficeMboxPa;
    uint64_t PsdPa;
    uint64_t Pmgr0Pa;
    uint64_t PmgrSubPa;
} APPLE_ANE_ADT_MMIO;

typedef struct _APPLE_ANE_ADT_WALK_CTX {
    APPLE_ADT_ARMIO_ROOT Root;
    uint32_t AneType;

    uint32_t AneRegCount;
    uint64_t AneRegBus[APPLE_ANE_ADT_MAX_ANE_REGS];
    uint64_t AneRegSize[APPLE_ANE_ADT_MAX_ANE_REGS];

    uint32_t DartRegCount;
    uint64_t DartRegBus[APPLE_ANE_ADT_MAX_DART_REGS];
    uint64_t DartRegSize[APPLE_ANE_ADT_MAX_DART_REGS];

    APPLE_ADT_PMGR_BANKS Pmgr;
} APPLE_ANE_ADT_WALK_CTX;

/*
 * Fail-closed SoC profile classifier matching Glass#288:
 *   - Returns the verified supported SoC ID (0x6030, 0x6031, 0x6034, 0x8142,
 *     0x8152), or 0 for any unsupported/unknown chip.
 *   - AneType fallback is ONLY permitted when detectedChip == 0 so an
 *     unsupported SoC sharing an AneType value can never alias onto T8142.
 */
static __inline uint32_t
AppleAneAdtSelectSupportedSoc(uint32_t detectedChip, uint32_t aneType)
{
    if (detectedChip != 0u) {
        switch (detectedChip) {
        case 0x6030u:
        case 0x6031u:
        case 0x6034u:
        case 0x6050u:
        case 0x8142u:
        case 0x8152u:
            return detectedChip;
        case 0x6051u:
            return 0x6050u;
        default:
            return 0u;
        }
    }

    switch (aneType) {
    case 0x310u: return 0x8152u;
    case 0x220u: return 0x6050u;
    case 0x210u: return 0x8142u;
    case 0x0e0u: return 0x6031u;
    case 0x0c0u: return 0x6030u;
    default:     return 0u;
    }
}

/* Legacy physical ANE engine base addresses used ONLY as a fallback when live
 * ADT is unavailable or omits both chip-id and ane-type. */
#define APPLE_ANE_ADT_LEGACY_T6030_ENGINE_PA 0x308000000ULL
#define APPLE_ANE_ADT_LEGACY_T6031_ENGINE_PA 0x3C8000000ULL
#define APPLE_ANE_ADT_LEGACY_T6050_ENGINE_PA 0x508000000ULL
#define APPLE_ANE_ADT_LEGACY_T8142_ENGINE_PA 0x420000000ULL
#define APPLE_ANE_ADT_LEGACY_T8152_ENGINE_PA 0x418000000ULL

static __inline uint32_t
AppleAneAdtLegacySocFromEngineBase(uint64_t engineBase)
{
    switch (engineBase) {
    case APPLE_ANE_ADT_LEGACY_T6030_ENGINE_PA: return 0x6030u;
    case APPLE_ANE_ADT_LEGACY_T6031_ENGINE_PA: return 0x6031u;
    case APPLE_ANE_ADT_LEGACY_T6050_ENGINE_PA: return 0x6050u;
    case APPLE_ANE_ADT_LEGACY_T8142_ENGINE_PA: return 0x8142u;
    case APPLE_ANE_ADT_LEGACY_T8152_ENGINE_PA: return 0x8152u;
    default:                                   return 0u;
    }
}

/*
 * ADT-first SoC profile resolution for AppleAne:
 *   1. When live ADT is available and reports chip-id or ane-type, classify
 *      strictly via AppleAneAdtSelectSupportedSoc() and fail closed (0) on any
 *      unrecognized/unsupported silicon — NEVER falling back to _CRS bases.
 *   2. ONLY when live ADT is unavailable (or provides neither chip-id nor
 *      ane-type), fall back to legacy _CRS engine-base matching; unknown bases
 *      still fail closed (0).
 */
static __inline uint32_t
AppleAneAdtResolveProfileSoc(
    int adtAvailable,
    uint32_t adtChipId,
    uint32_t adtAneType,
    uint64_t crsEngineBase)
{
    if (adtAvailable && (adtChipId != 0u || adtAneType != 0u))
        return AppleAneAdtSelectSupportedSoc(adtChipId, adtAneType);
    return AppleAneAdtLegacySocFromEngineBase(crsEngineBase);
}

static __inline const char *
AppleAneAdtArchNameAscii(uint32_t socId)
{
    switch (socId) {
    case 0x6030u: return "Apple M3 Pro ANE (T6030 H15)";
    case 0x6031u: return "Apple M3 Max ANE (T6031 H15)";
    case 0x6034u: return "Apple M3 Max ANE (T6034 H15)";
    case 0x6050u: return "Apple M5 Pro ANE (T6050 H17)";
    case 0x6051u: return "Apple M5 Max ANE (T6051 H17)";
    case 0x8142u: return "Apple M5 ANE (T8142 H17)";
    case 0x8152u: return "Apple M6 ANE (T8152 H18)";
    default:      return "Apple Neural Engine";
    }
}

static __inline const char *
AppleAneAdtBiosNameAscii(uint32_t socId)
{
    switch (socId) {
    case 0x6030u:
    case 0x6031u:
    case 0x6034u: return "Apple H15 RTKit";
    case 0x6050u:
    case 0x6051u:
    case 0x8142u: return "Apple H17 RTKit";
    case 0x8152u: return "Apple H18 RTKit";
    default:      return "Apple ANE RTKit";
    }
}

static __inline int
AppleAneAdtWalkCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_ANE_ADT_WALK_CTX *w = (APPLE_ANE_ADT_WALK_CTX *)userCtx;
    (void)propRawSize;

    if (depth == 1u) {
        (void)AppleAdtHandleArmIoRootProp(&w->Root, path, pathLen, depth,
                                          propName, propVal, propSize);
        return 1;
    }

    if (depth != 2u || !AppleAdtStrEq(path[1], pathLen[1], "arm-io"))
        return 1;

    if (AppleAdtStrEq(path[2], pathLen[2], "ane") ||
        AppleAdtStrEq(path[2], pathLen[2], "ane0")) {
        if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u && w->AneRegCount == 0u) {
            w->AneRegCount = AppleAdtParseRegPairs(
                propVal, propSize, w->AneRegBus, w->AneRegSize,
                APPLE_ANE_ADT_MAX_ANE_REGS);
        } else if (AppleAdtStrEq(propName, 32u, "ane-type") && propSize >= 4u) {
            w->AneType = AppleAdtRd32(propVal);
        }
    } else if (AppleAdtStrEq(path[2], pathLen[2], "dart-ane") ||
               AppleAdtStrEq(path[2], pathLen[2], "dart-ane0")) {
        if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u && w->DartRegCount == 0u) {
            w->DartRegCount = AppleAdtParseRegPairs(
                propVal, propSize, w->DartRegBus, w->DartRegSize,
                APPLE_ANE_ADT_MAX_DART_REGS);
        }
    } else if (AppleAdtStrEq(path[2], pathLen[2], "pmgr")) {
        AppleAdtHandlePmgrProp(&w->Pmgr, propName, propVal, propSize);
    }

    return 1;
}

static __inline int
AppleAneAdtQueryMmio(const uint8_t *buf, uint32_t size, APPLE_ANE_ADT_MMIO *out)
{
    APPLE_ANE_ADT_WALK_CTX w;
    APPLE_ADT_ANE_MMIO_RESOURCES t8152;
    uint64_t pmgrPas[APPLE_ANE_ADT_MAX_PMGR_REGS];
    uint64_t pmgrSizes[APPLE_ANE_ADT_MAX_PMGR_REGS];
    uint32_t pmgrCount = 0u;
    uint8_t *p;

    if (!buf || size < 64u || !out)
        return 0;

    p = (uint8_t *)out;
    for (size_t i = 0u; i < sizeof(*out); ++i)
        p[i] = 0u;
    p = (uint8_t *)&w;
    for (size_t i = 0u; i < sizeof(w); ++i)
        p[i] = 0u;

    if (!AppleAdtWalkProps(buf, size, AppleAneAdtWalkCallback, &w))
        return 0;

    out->ChipId = AppleAdtRootChipId(&w.Root);
    out->AneType = w.AneType;
    out->PmgrIsPmgr2 = w.Pmgr.IsPmgr2;

    /* 1. Translate /arm-io/dart-ane* reg[] into DART apertures (64 KiB aligned)
     *    plus optional DAPF MMIO window (16 KiB aligned sub-page, e.g. +0x4000). */
    for (uint32_t i = 0u; i < w.DartRegCount; ++i) {
        uint64_t sz = w.DartRegSize[i];
        if (sz < 0x4000ULL)
            continue;
        uint64_t pa = AppleAdtTranslateArmIoAddr(w.Root.Ranges, w.Root.RangeCount, w.DartRegBus[i], sz);
        if (pa == 0ULL)
            continue;
        if ((pa & 0xFFFFULL) == 0ULL) {
            if (out->DartCount < APPLE_ANE_ADT_MAX_DARTS) {
                out->DartPa[out->DartCount] = pa;
                out->DartSize[out->DartCount] = sz;
                out->DartCount++;
            }
        } else if ((pa & 0x3FFFULL) == 0ULL && out->DapfMmioPa == 0ULL) {
            out->DapfMmioPa = pa;
            out->DapfMmioSize = sz;
            out->ValidMask |= APPLE_ANE_ADT_RES_DAPF_MMIO;
        }
    }
    if (out->DartCount > 0u)
        out->ValidMask |= APPLE_ANE_ADT_RES_DARTS;

    /* 2. Translate /arm-io/ane* reg[] to find the 16..64 MiB engine aperture.
     *    H15 ascwrap-v6 puts wrapper at reg[0] (0x6c000) and the 32 MiB engine
     *    at reg[2] (0x2000000), while H18 ascwrap-v8 puts the engine at reg[0]
     *    (0x1970000). Prefer an aperture containing dart-ane reg[0] if present. */
    {
        uint64_t firstPa = 0ULL;
        uint64_t firstSz = 0ULL;
        uint64_t matchedPa = 0ULL;
        uint64_t matchedSz = 0ULL;

        for (uint32_t i = 0u; i < w.AneRegCount; ++i) {
            uint64_t sz = w.AneRegSize[i];
            if (sz < 0x1000000ULL || sz > 0x4000000ULL)
                continue;
            uint64_t pa = AppleAdtTranslateArmIoAddr(w.Root.Ranges, w.Root.RangeCount, w.AneRegBus[i], sz);
            if (pa == 0ULL || (pa & 0xFFFFULL) != 0ULL)
                continue;
            if (firstPa == 0ULL) {
                firstPa = pa;
                firstSz = sz;
            }
            if (matchedPa == 0ULL && out->DartCount > 0u &&
                out->DartPa[0] >= pa && (out->DartPa[0] - pa) < sz) {
                matchedPa = pa;
                matchedSz = sz;
            }
        }

        if (matchedPa != 0ULL) {
            out->EnginePa = matchedPa;
            out->EngineSize = matchedSz;
            out->ValidMask |= APPLE_ANE_ADT_RES_ENGINE;
        } else if (firstPa != 0ULL) {
            out->EnginePa = firstPa;
            out->EngineSize = firstSz;
            out->ValidMask |= APPLE_ANE_ADT_RES_ENGINE;
        }
    }

    /* 3. Translate /arm-io/pmgr reg[] for PMGR1 SoCs (T6030, T6031/T6034, T8142).
     *    When /arm-io/ane* itself references a PMGR block (e.g. J516c ane0 reg[3]
     *    == pmgr reg[2] == 0x292280000), prefer that exact match over pmgr reg[0]. */
    if (!w.Pmgr.IsPmgr2) {
        pmgrCount = AppleAdtTranslatePmgrBanks(
            &w.Pmgr, w.Root.Ranges, w.Root.RangeCount,
            pmgrPas, pmgrSizes, APPLE_ANE_ADT_MAX_PMGR_REGS);

        for (uint32_t i = 0u; i < w.AneRegCount && out->PmgrPa == 0ULL; ++i) {
            uint64_t sz = w.AneRegSize[i];
            if (sz < 0x4000ULL || sz > 0x100000ULL)
                continue;
            uint64_t pa = AppleAdtTranslateArmIoAddr(w.Root.Ranges, w.Root.RangeCount, w.AneRegBus[i], sz);
            if (pa == 0ULL || (pa & 0x3FFFULL) != 0ULL)
                continue;
            for (uint32_t k = 0u; k < pmgrCount; ++k) {
                if (pmgrPas[k] == pa) {
                    out->PmgrPa = pa;
                    out->PmgrSize = sz;
                    out->ValidMask |= APPLE_ANE_ADT_RES_PMGR;
                    break;
                }
            }
        }

        if (out->PmgrPa == 0ULL && pmgrCount > 0u) {
            out->PmgrPa = pmgrPas[0];
            out->PmgrSize = pmgrSizes[0];
            out->ValidMask |= APPLE_ANE_ADT_RES_PMGR;
        }
    }

    /* 4. Reuse shared AppleAdtCore T8152+ post-office & PMGR2 PSD / pmgr-child parser. */
    if (AppleAdtQueryAneMmioResources(buf, size, &t8152)) {
        if ((t8152.ValidMask & APPLE_ADT_ANE_RES_POSTMBOX) != 0u) {
            out->PostOfficeMboxPa = t8152.PostOfficeMboxPa;
            out->ValidMask |= APPLE_ANE_ADT_RES_POSTMBOX;
        }
        if ((t8152.ValidMask & APPLE_ADT_ANE_RES_PSD) != 0u) {
            out->PsdPa = t8152.PsdPa;
            out->ValidMask |= APPLE_ANE_ADT_RES_PSD;
        }
        if ((t8152.ValidMask & APPLE_ADT_ANE_RES_PMGR0) != 0u) {
            out->Pmgr0Pa = t8152.Pmgr0Pa;
            out->ValidMask |= APPLE_ANE_ADT_RES_PMGR0;
        }
        if ((t8152.ValidMask & APPLE_ADT_ANE_RES_PMGR_SUB) != 0u) {
            out->PmgrSubPa = t8152.PmgrSubPa;
            out->ValidMask |= APPLE_ANE_ADT_RES_PMGR_SUB;
        }
    }

    return (out->ValidMask != 0u) ? 1 : 0;
}

#endif /* APPLE_ANE_ADT_H_ */
