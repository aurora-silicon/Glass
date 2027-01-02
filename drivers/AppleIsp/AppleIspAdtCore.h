/* SPDX-License-Identifier: MIT */
/*
 * AppleIspAdtCore.h - Pure-C11 live-ADT M1-M6 discovery, compatible/DART
 * classification, and fail-closed backend routing for AppleIsp.
 *
 * Zero WDK dependencies so both the kernel driver and Clang ASan/UBSan host
 * tests run the exact same ADT parsing and multi-SoC dispatch rules.
 *
 * Verified backend routing (grounded in real M1-M6 ADTs & Linux isp-drv.c):
 *   - T6020 (0x6020): LEGACY_T6020 (gated by ntasi_isp_t6020_legacy_allowed)
 *   - T6030 (0x6030): DIRECT_T6030 (ISP15, isp,t8101/h13-generic, dart,t8110, >=9 _CRS)
 *   - T6031 / T6034 (0x6031 / 0x6034): DIRECT_T6031 / DIRECT_T6034 (ISP15, >=9 _CRS)
 *   - T6050 (0x6050): DIRECT_T6050 (ISP17c, isp,isp-generic-ex, dart,t8110; J714s parity)
 *   - T8142 (0x8142): DIRECT_T8142 (ISP17a, isp,isp-generic-ex, dart,t8110; J813 parity)
 *   - T8152 (0x8152): T8152 (iop-isp,ascwrap-v8, dart,gen3, 16 _CRS windows)
 *   - All other M1-M6 SoCs, desktop chassis missing /arm-io/isp*, incompatible
 *     DART/ISP compatibles, or conflicting _CRS: strictly fail closed.
 */
#ifndef APPLE_ISP_ADT_CORE_H_
#define APPLE_ISP_ADT_CORE_H_

#include "AppleAdtCore.h"
#include "AppleIspCore.h"

#define APPLE_ISP_ADT_MAX_ISP_REGS      8u
#define APPLE_ISP_ADT_MAX_DART_REGS     8u

#define APPLE_ISP_ADT_T6030_COPROC_PA   0x2c8000000ULL
#define APPLE_ISP_ADT_T6031_COPROC_PA   0x38c000000ULL
#define APPLE_ISP_ADT_T6050_COPROC_PA   0x580000000ULL
#define APPLE_ISP_ADT_T8142_COPROC_PA   0x4a0000000ULL
#define APPLE_ISP_ADT_T8152_RES_COUNT   16u
#define APPLE_ISP_ADT_T6031_RES_MIN     9u

#define APPLE_ISP_ADT_RES_COPROC        (1u << 0)
#define APPLE_ISP_ADT_RES_PMGR          (1u << 1)
#define APPLE_ISP_ADT_RES_DARTS         (1u << 2)
#define APPLE_ISP_ADT_RES_DAPF          (1u << 3)

typedef enum _APPLE_ISP_BACKEND_KIND {
    APPLE_ISP_BACKEND_NONE         = 0u,
    APPLE_ISP_BACKEND_LEGACY_T6020 = 1u,
    APPLE_ISP_BACKEND_DIRECT_T6030 = 2u,
    APPLE_ISP_BACKEND_DIRECT_T6031 = 3u,
    APPLE_ISP_BACKEND_DIRECT_T6034 = 4u,
    APPLE_ISP_BACKEND_DIRECT_T8142 = 5u,
    APPLE_ISP_BACKEND_T8152        = 6u,
    APPLE_ISP_BACKEND_DIRECT_T6050 = 7u,
} APPLE_ISP_BACKEND_KIND;

typedef enum _APPLE_ISP_COMPAT_KIND {
    APPLE_ISP_COMPAT_UNKNOWN     = 0u,
    APPLE_ISP_COMPAT_H13_GENERIC = 1u, /* isp,h13-generic (M1/M2/M3 Max) */
    APPLE_ISP_COMPAT_T8101       = 2u, /* isp,t8101 (T6030 M3 Pro) */
    APPLE_ISP_COMPAT_GENERIC_1   = 3u, /* isp,isp-generic-1 (M4 family) */
    APPLE_ISP_COMPAT_GENERIC_EX  = 4u, /* isp,isp-generic-ex (T8140/T8142/T6050) */
    APPLE_ISP_COMPAT_ASCWRAP_V8  = 5u, /* iop-isp,ascwrap-v8 (T8152 M6) */
} APPLE_ISP_COMPAT_KIND;

typedef enum _APPLE_ISP_DART_GEN {
    APPLE_ISP_DART_UNKNOWN = 0u,
    APPLE_ISP_DART_T8020   = 1u,
    APPLE_ISP_DART_T6000   = 2u,
    APPLE_ISP_DART_T8110   = 3u,
    APPLE_ISP_DART_GEN3    = 4u,
} APPLE_ISP_DART_GEN;

typedef enum _APPLE_ISP_ADT_FAIL_REASON {
    APPLE_ISP_ADT_FAIL_NONE = 0u,
    APPLE_ISP_ADT_FAIL_NO_ADT_AND_NO_CRS,
    APPLE_ISP_ADT_FAIL_UNSUPPORTED_SOC,
    APPLE_ISP_ADT_FAIL_NO_ISP_NODE,
    APPLE_ISP_ADT_FAIL_COMPAT_MISMATCH,
    APPLE_ISP_ADT_FAIL_DART_GEN_MISMATCH,
    APPLE_ISP_ADT_FAIL_CRS_MISMATCH,
} APPLE_ISP_ADT_FAIL_REASON;

typedef struct _APPLE_ISP_ADT_MMIO {
    uint32_t ChipId;
    uint32_t ValidMask;
    uint32_t HasIspNode;
    uint32_t HasDartNode;
    uint32_t PmgrIsPmgr1;
    uint32_t PmgrIsPmgr2;

    APPLE_ISP_COMPAT_KIND IspCompat;
    APPLE_ISP_DART_GEN DartGen;

    uint64_t IspCoprocPa;
    uint64_t IspCoprocSize;
    uint64_t PmgrPa;
    uint64_t PmgrSize;

    uint32_t DartCount;
    uint64_t DartPa[3];
    uint64_t DartSize[3];
    uint64_t DapfPa;
    uint64_t DapfSize;
} APPLE_ISP_ADT_MMIO;

typedef struct _APPLE_ISP_ADT_DECISION {
    APPLE_ISP_BACKEND_KIND Backend;
    APPLE_ISP_ADT_FAIL_REASON FailReason;
    uint32_t ChipId;
    uint32_t FromAdt;
    APPLE_ISP_ADT_MMIO Adt;
} APPLE_ISP_ADT_DECISION;

typedef struct _APPLE_ISP_ADT_WALK_CTX {
    APPLE_ADT_ARMIO_ROOT Root;

    uint32_t HasIspNode;
    APPLE_ISP_COMPAT_KIND IspCompat;
    uint32_t IspRegCount;
    uint64_t IspRegBus[APPLE_ISP_ADT_MAX_ISP_REGS];
    uint64_t IspRegSize[APPLE_ISP_ADT_MAX_ISP_REGS];

    uint32_t HasDartNode;
    APPLE_ISP_DART_GEN DartGen;
    uint32_t DartRegCount;
    uint64_t DartRegBus[APPLE_ISP_ADT_MAX_DART_REGS];
    uint64_t DartRegSize[APPLE_ISP_ADT_MAX_DART_REGS];

    APPLE_ADT_PMGR_BANKS Pmgr;
} APPLE_ISP_ADT_WALK_CTX;

typedef struct _APPLE_ISP_SOC_RULE {
    uint32_t ChipId;
    APPLE_ISP_BACKEND_KIND Backend;
    APPLE_ISP_DART_GEN ExpectedDartGen;
    uint32_t AllowedCompatMask;
    uint64_t DefaultCoprocPa;
} APPLE_ISP_SOC_RULE;

#define APPLE_ISP_COMPAT_BIT(k) (1u << (uint32_t)(k))

static const APPLE_ISP_SOC_RULE g_AppleIspSocRules[] = {
    {
        .ChipId = 0x6020u,
        .Backend = APPLE_ISP_BACKEND_LEGACY_T6020,
        .ExpectedDartGen = APPLE_ISP_DART_T8110,
        .AllowedCompatMask = APPLE_ISP_COMPAT_BIT(APPLE_ISP_COMPAT_H13_GENERIC),
        .DefaultCoprocPa = NTASI_ISP_COPROC_BASE,
    },
    {
        .ChipId = 0x6030u,
        .Backend = APPLE_ISP_BACKEND_DIRECT_T6030,
        .ExpectedDartGen = APPLE_ISP_DART_T8110,
        .AllowedCompatMask = APPLE_ISP_COMPAT_BIT(APPLE_ISP_COMPAT_T8101) |
                             APPLE_ISP_COMPAT_BIT(APPLE_ISP_COMPAT_H13_GENERIC),
        .DefaultCoprocPa = APPLE_ISP_ADT_T6030_COPROC_PA,
    },
    {
        .ChipId = 0x6031u,
        .Backend = APPLE_ISP_BACKEND_DIRECT_T6031,
        .ExpectedDartGen = APPLE_ISP_DART_T8110,
        .AllowedCompatMask = APPLE_ISP_COMPAT_BIT(APPLE_ISP_COMPAT_H13_GENERIC),
        .DefaultCoprocPa = APPLE_ISP_ADT_T6031_COPROC_PA,
    },
    {
        .ChipId = 0x6034u,
        .Backend = APPLE_ISP_BACKEND_DIRECT_T6034,
        .ExpectedDartGen = APPLE_ISP_DART_T8110,
        .AllowedCompatMask = APPLE_ISP_COMPAT_BIT(APPLE_ISP_COMPAT_H13_GENERIC),
        .DefaultCoprocPa = APPLE_ISP_ADT_T6031_COPROC_PA,
    },
    {
        .ChipId = 0x6050u,
        .Backend = APPLE_ISP_BACKEND_DIRECT_T6050,
        .ExpectedDartGen = APPLE_ISP_DART_T8110,
        .AllowedCompatMask = APPLE_ISP_COMPAT_BIT(APPLE_ISP_COMPAT_GENERIC_EX),
        .DefaultCoprocPa = APPLE_ISP_ADT_T6050_COPROC_PA,
    },
    {
        .ChipId = 0x8142u,
        .Backend = APPLE_ISP_BACKEND_DIRECT_T8142,
        .ExpectedDartGen = APPLE_ISP_DART_T8110,
        .AllowedCompatMask = APPLE_ISP_COMPAT_BIT(APPLE_ISP_COMPAT_GENERIC_EX),
        .DefaultCoprocPa = APPLE_ISP_ADT_T8142_COPROC_PA,
    },
    {
        .ChipId = 0x8152u,
        .Backend = APPLE_ISP_BACKEND_T8152,
        .ExpectedDartGen = APPLE_ISP_DART_GEN3,
        .AllowedCompatMask = APPLE_ISP_COMPAT_BIT(APPLE_ISP_COMPAT_ASCWRAP_V8),
        .DefaultCoprocPa = 0ULL,
    },
};

static __inline const APPLE_ISP_SOC_RULE *
AppleIspAdtLookupSocRule(uint32_t chipId)
{
    if (chipId == 0u)
        return NULL;
    for (size_t i = 0u; i < sizeof(g_AppleIspSocRules) / sizeof(g_AppleIspSocRules[0]); ++i) {
        if (g_AppleIspSocRules[i].ChipId == chipId)
            return &g_AppleIspSocRules[i];
    }
    return NULL;
}

static __inline APPLE_ISP_COMPAT_KIND
AppleIspAdtClassifyCompat(const uint8_t *propVal, uint32_t propSize)
{
    if (!propVal || propSize == 0u)
        return APPLE_ISP_COMPAT_UNKNOWN;
    if (AppleAdtCompatListContains(propVal, propSize, "iop-isp,ascwrap-v8"))
        return APPLE_ISP_COMPAT_ASCWRAP_V8;
    if (AppleAdtCompatListContains(propVal, propSize, "isp,isp-generic-ex"))
        return APPLE_ISP_COMPAT_GENERIC_EX;
    if (AppleAdtCompatListContains(propVal, propSize, "isp,isp-generic-1"))
        return APPLE_ISP_COMPAT_GENERIC_1;
    if (AppleAdtCompatListContains(propVal, propSize, "isp,t8101"))
        return APPLE_ISP_COMPAT_T8101;
    if (AppleAdtCompatListContains(propVal, propSize, "isp,h13-generic"))
        return APPLE_ISP_COMPAT_H13_GENERIC;
    return APPLE_ISP_COMPAT_UNKNOWN;
}

static __inline APPLE_ISP_DART_GEN
AppleIspAdtClassifyDartCompat(const uint8_t *propVal, uint32_t propSize)
{
    if (!propVal || propSize == 0u)
        return APPLE_ISP_DART_UNKNOWN;
    if (AppleAdtCompatListContains(propVal, propSize, "dart,gen3") ||
        AppleAdtCompatListContains(propVal, propSize, "dart,t8152"))
        return APPLE_ISP_DART_GEN3;
    if (AppleAdtCompatListContains(propVal, propSize, "dart,t8110"))
        return APPLE_ISP_DART_T8110;
    if (AppleAdtCompatListContains(propVal, propSize, "dart,t6000"))
        return APPLE_ISP_DART_T6000;
    if (AppleAdtCompatListContains(propVal, propSize, "dart,t8020"))
        return APPLE_ISP_DART_T8020;
    return APPLE_ISP_DART_UNKNOWN;
}

static __inline int
AppleIspAdtWalkCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_ISP_ADT_WALK_CTX *w = (APPLE_ISP_ADT_WALK_CTX *)userCtx;
    (void)propRawSize;

    if (depth == 1u) {
        (void)AppleAdtHandleArmIoRootProp(&w->Root, path, pathLen, depth,
                                          propName, propVal, propSize);
        return 1;
    }

    if (depth != 2u || !AppleAdtStrEq(path[1], pathLen[1], "arm-io"))
        return 1;

    if (AppleAdtStrEq(path[2], pathLen[2], "isp") ||
        AppleAdtStrEq(path[2], pathLen[2], "isp0")) {
        w->HasIspNode = 1u;
        if (AppleAdtStrEq(propName, 32u, "compatible") && propSize > 0u) {
            w->IspCompat = AppleIspAdtClassifyCompat(propVal, propSize);
        } else if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u && w->IspRegCount == 0u) {
            w->IspRegCount = AppleAdtParseRegPairs(
                propVal, propSize, w->IspRegBus, w->IspRegSize, APPLE_ISP_ADT_MAX_ISP_REGS);
        }
    } else if (AppleAdtStrEq(path[2], pathLen[2], "dart-isp") ||
               AppleAdtStrEq(path[2], pathLen[2], "dart-isp0")) {
        w->HasDartNode = 1u;
        if (AppleAdtStrEq(propName, 32u, "compatible") && propSize > 0u) {
            w->DartGen = AppleIspAdtClassifyDartCompat(propVal, propSize);
        } else if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u && w->DartRegCount == 0u) {
            w->DartRegCount = AppleAdtParseRegPairs(
                propVal, propSize, w->DartRegBus, w->DartRegSize, APPLE_ISP_ADT_MAX_DART_REGS);
        }
    } else if (AppleAdtStrEq(path[2], pathLen[2], "pmgr")) {
        AppleAdtHandlePmgrProp(&w->Pmgr, propName, propVal, propSize);
    }

    return 1;
}

static __inline int
AppleIspAdtQueryMmio(const uint8_t *buf, uint32_t size, APPLE_ISP_ADT_MMIO *out)
{
    APPLE_ISP_ADT_WALK_CTX w;
    uint64_t pmgrPas[4];
    uint64_t pmgrSizes[4];
    uint32_t pmgrCount;
    uint8_t *p;

    if (!buf || size < 64u || !out)
        return 0;

    p = (uint8_t *)out;
    for (size_t i = 0u; i < sizeof(*out); ++i)
        p[i] = 0u;
    p = (uint8_t *)&w;
    for (size_t i = 0u; i < sizeof(w); ++i)
        p[i] = 0u;

    if (!AppleAdtWalkProps(buf, size, AppleIspAdtWalkCallback, &w))
        return 0;

    out->ChipId = AppleAdtRootChipId(&w.Root);
    out->HasIspNode = w.HasIspNode;
    out->HasDartNode = w.HasDartNode;
    out->IspCompat = w.IspCompat;
    out->DartGen = w.DartGen;
    out->PmgrIsPmgr1 = w.Pmgr.IsPmgr1;
    out->PmgrIsPmgr2 = w.Pmgr.IsPmgr2;

    /* Locate main ISP coprocessor aperture (>= 16 MiB, 64 KiB aligned). */
    for (uint32_t i = 0u; i < w.IspRegCount; ++i) {
        uint64_t sz = w.IspRegSize[i];
        if (sz < 0x1000000ULL)
            continue;
        uint64_t pa = AppleAdtTranslateArmIoAddr(w.Root.Ranges, w.Root.RangeCount, w.IspRegBus[i], sz);
        if (pa != 0ULL && (pa & 0xFFFFULL) == 0ULL) {
            out->IspCoprocPa = pa;
            out->IspCoprocSize = sz;
            out->ValidMask |= APPLE_ISP_ADT_RES_COPROC;
            break;
        }
    }

    /* Translate PMGR bank (preferring any PMGR bank explicitly listed in /arm-io/isp reg[]). */
    pmgrCount = AppleAdtTranslatePmgrBanks(&w.Pmgr, w.Root.Ranges, w.Root.RangeCount,
                                           pmgrPas, pmgrSizes, 4u);
    for (uint32_t i = 0u; i < w.IspRegCount && out->PmgrPa == 0ULL; ++i) {
        uint64_t sz = w.IspRegSize[i];
        if (sz < 0x100ULL || sz > 0x100000ULL)
            continue;
        uint64_t pa = AppleAdtTranslateArmIoAddr(w.Root.Ranges, w.Root.RangeCount, w.IspRegBus[i], sz);
        if (pa == 0ULL || (pa & 0x3FFFULL) != 0ULL)
            continue;
        for (uint32_t k = 0u; k < pmgrCount; ++k) {
            if (pmgrPas[k] == pa) {
                out->PmgrPa = pa;
                out->PmgrSize = pmgrSizes[k];
                out->ValidMask |= APPLE_ISP_ADT_RES_PMGR;
                break;
            }
        }
    }
    if (out->PmgrPa == 0ULL && pmgrCount > 0u) {
        out->PmgrPa = pmgrPas[0];
        out->PmgrSize = pmgrSizes[0];
        out->ValidMask |= APPLE_ISP_ADT_RES_PMGR;
    }

    /* Translate /arm-io/dart-isp* reg[0..2] (LLT, BULK, RT) and reg[5] (DAPF). */
    for (uint32_t i = 0u; i < w.DartRegCount && i < 3u; ++i) {
        uint64_t sz = w.DartRegSize[i];
        if (sz < 0x4000ULL)
            continue;
        uint64_t pa = AppleAdtTranslateArmIoAddr(w.Root.Ranges, w.Root.RangeCount, w.DartRegBus[i], sz);
        if (pa != 0ULL && (pa & 0x3FFFULL) == 0ULL) {
            out->DartPa[out->DartCount] = pa;
            out->DartSize[out->DartCount] = sz;
            out->DartCount++;
        }
    }
    if (out->DartCount == 3u)
        out->ValidMask |= APPLE_ISP_ADT_RES_DARTS;

    if (w.DartRegCount >= 6u && w.DartRegSize[5] >= 0x4000ULL) {
        uint64_t pa = AppleAdtTranslateArmIoAddr(w.Root.Ranges, w.Root.RangeCount,
                                                w.DartRegBus[5], w.DartRegSize[5]);
        if (pa != 0ULL && (pa & 0x3FFFULL) == 0ULL) {
            out->DapfPa = pa;
            out->DapfSize = w.DartRegSize[5];
            out->ValidMask |= APPLE_ISP_ADT_RES_DAPF;
        }
    }

    return (out->ChipId != 0u || out->ValidMask != 0u) ? 1 : 0;
}

static __inline void
AppleIspAdtResolveBackend(
    int adtAvailable,
    const APPLE_ISP_ADT_MMIO *adt,
    const uint64_t *crsMemBases,
    const uint64_t *crsMemLens,
    uint32_t crsMemCount,
    APPLE_ISP_ADT_DECISION *out)
{
    uint8_t *p;

    if (!out)
        return;

    p = (uint8_t *)out;
    for (size_t i = 0u; i < sizeof(*out); ++i)
        p[i] = 0u;

    /* Path 1: Live ADT available with recognized chip-id -> live-ADT-first strict routing. */
    if (adtAvailable && adt && adt->ChipId != 0u) {
        const APPLE_ISP_SOC_RULE *rule = AppleIspAdtLookupSocRule(adt->ChipId);
        out->ChipId = adt->ChipId;
        out->FromAdt = 1u;
        out->Adt = *adt;

        if (!rule) {
            out->FailReason = APPLE_ISP_ADT_FAIL_UNSUPPORTED_SOC;
            return;
        }

        if (!adt->HasIspNode) {
            out->FailReason = APPLE_ISP_ADT_FAIL_NO_ISP_NODE;
            return;
        }

        if (adt->IspCompat != APPLE_ISP_COMPAT_UNKNOWN &&
            (rule->AllowedCompatMask & APPLE_ISP_COMPAT_BIT(adt->IspCompat)) == 0u) {
            out->FailReason = APPLE_ISP_ADT_FAIL_COMPAT_MISMATCH;
            return;
        }

        if (adt->DartGen != APPLE_ISP_DART_UNKNOWN &&
            adt->DartGen != rule->ExpectedDartGen) {
            out->FailReason = APPLE_ISP_ADT_FAIL_DART_GEN_MISMATCH;
            return;
        }

        switch (rule->Backend) {
        case APPLE_ISP_BACKEND_LEGACY_T6020:
            if (!ntasi_isp_t6020_legacy_allowed(adt->ChipId, crsMemBases, crsMemLens, crsMemCount)) {
                out->FailReason = APPLE_ISP_ADT_FAIL_CRS_MISMATCH;
                return;
            }
            out->Backend = APPLE_ISP_BACKEND_LEGACY_T6020;
            return;

        case APPLE_ISP_BACKEND_DIRECT_T6030:
        case APPLE_ISP_BACKEND_DIRECT_T6031:
        case APPLE_ISP_BACKEND_DIRECT_T6034: {
            uint64_t wantBase = ((adt->ValidMask & APPLE_ISP_ADT_RES_COPROC) != 0u)
                                    ? adt->IspCoprocPa
                                    : rule->DefaultCoprocPa;
            if (crsMemCount < APPLE_ISP_ADT_T6031_RES_MIN || !crsMemBases ||
                crsMemBases[0] != wantBase) {
                out->FailReason = APPLE_ISP_ADT_FAIL_CRS_MISMATCH;
                return;
            }
            out->Backend = rule->Backend;
            return;
        }

        case APPLE_ISP_BACKEND_DIRECT_T6050:
        case APPLE_ISP_BACKEND_DIRECT_T8142: {
            /* T8142 and T6050 support resource-less ACPI\AURAISP0 (crsMemCount == 0)
             * AND explicit _CRS matching live-ADT / canonical coproc PA. */
            if (crsMemCount > 0u) {
                uint64_t wantBase = ((adt->ValidMask & APPLE_ISP_ADT_RES_COPROC) != 0u)
                                        ? adt->IspCoprocPa
                                        : rule->DefaultCoprocPa;
                if (!crsMemBases || crsMemBases[0] != wantBase) {
                    out->FailReason = APPLE_ISP_ADT_FAIL_CRS_MISMATCH;
                    return;
                }
            }
            out->Backend = rule->Backend;
            return;
        }

        case APPLE_ISP_BACKEND_T8152:
            if (crsMemCount != APPLE_ISP_ADT_T8152_RES_COUNT) {
                out->FailReason = APPLE_ISP_ADT_FAIL_CRS_MISMATCH;
                return;
            }
            out->Backend = APPLE_ISP_BACKEND_T8152;
            return;

        default:
            out->FailReason = APPLE_ISP_ADT_FAIL_UNSUPPORTED_SOC;
            return;
        }
    }

    /* Path 2: Live ADT unavailable -> strictly verified legacy _CRS fallback only. */
    if (crsMemCount == 0u || !crsMemBases || !crsMemLens) {
        out->FailReason = APPLE_ISP_ADT_FAIL_NO_ADT_AND_NO_CRS;
        return;
    }

    if (ntasi_isp_t6020_legacy_allowed(0u, crsMemBases, crsMemLens, crsMemCount)) {
        out->Backend = APPLE_ISP_BACKEND_LEGACY_T6020;
        return;
    }
    if (crsMemCount >= APPLE_ISP_ADT_T6031_RES_MIN &&
        crsMemBases[0] == APPLE_ISP_ADT_T6030_COPROC_PA) {
        out->Backend = APPLE_ISP_BACKEND_DIRECT_T6030;
        return;
    }
    if (crsMemCount >= APPLE_ISP_ADT_T6031_RES_MIN &&
        crsMemBases[0] == APPLE_ISP_ADT_T6031_COPROC_PA) {
        out->Backend = APPLE_ISP_BACKEND_DIRECT_T6031;
        return;
    }
    if (crsMemBases[0] == APPLE_ISP_ADT_T6050_COPROC_PA) {
        out->Backend = APPLE_ISP_BACKEND_DIRECT_T6050;
        return;
    }
    if (crsMemBases[0] == APPLE_ISP_ADT_T8142_COPROC_PA) {
        out->Backend = APPLE_ISP_BACKEND_DIRECT_T8142;
        return;
    }

    out->FailReason = APPLE_ISP_ADT_FAIL_CRS_MISMATCH;
}

#endif /* APPLE_ISP_ADT_CORE_H_ */
