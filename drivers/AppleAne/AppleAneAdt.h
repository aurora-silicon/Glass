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
    uint32_t ChosenChipId;
    uint32_t CompatChipId;
    uint32_t AneType;
    uint32_t PmgrIsPmgr2;

    uint32_t RangeCount;
    APPLE_ADT_ARMIO_RANGE Ranges[APPLE_ADT_MAX_ARMIO_RANGES];

    uint32_t AneRegCount;
    uint64_t AneRegBus[APPLE_ANE_ADT_MAX_ANE_REGS];
    uint64_t AneRegSize[APPLE_ANE_ADT_MAX_ANE_REGS];

    uint32_t DartRegCount;
    uint64_t DartRegBus[APPLE_ANE_ADT_MAX_DART_REGS];
    uint64_t DartRegSize[APPLE_ANE_ADT_MAX_DART_REGS];

    uint32_t PmgrRegCount;
    uint64_t PmgrRegBus[APPLE_ANE_ADT_MAX_PMGR_REGS];
    uint64_t PmgrRegSize[APPLE_ANE_ADT_MAX_PMGR_REGS];
} APPLE_ANE_ADT_WALK_CTX;

static __inline int
AppleAneAdtCompatHasPrefix(const uint8_t *value, uint32_t size, const char *prefix)
{
    uint32_t start = 0u;
    if (!value || size == 0u || !prefix || prefix[0] == '\0')
        return 0;
    for (uint32_t end = 0u; ; ++end) {
        if (end == size || value[end] == 0u) {
            if (end > start &&
                AppleAdtHasPrefix((const char *)value + start, end - start, prefix))
                return 1;
            if (end == size)
                break;
            start = end + 1u;
        }
    }
    return 0;
}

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
        case 0x8142u:
        case 0x8152u:
            return detectedChip;
        default:
            return 0u;
        }
    }

    switch (aneType) {
    case 0x310u: return 0x8152u;
    case 0x210u: return 0x8142u;
    case 0x0e0u: return 0x6031u;
    case 0x0c0u: return 0x6030u;
    default:     return 0u;
    }
}

static __inline const char *
AppleAneAdtArchNameAscii(uint32_t socId)
{
    switch (socId) {
    case 0x6030u: return "Apple M3 Pro ANE (T6030 H15)";
    case 0x6031u: return "Apple M3 Max ANE (T6031 H15)";
    case 0x6034u: return "Apple M3 Max ANE (T6034 H15)";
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
        if (AppleAdtStrEq(path[1], pathLen[1], "chosen")) {
            if (AppleAdtStrEq(propName, 32u, "chip-id") && propSize >= 4u) {
                uint32_t c = AppleAdtRd32(propVal);
                if (c >= 0x6000u && c <= 0xFFFFu)
                    w->ChosenChipId = c;
            }
        } else if (AppleAdtStrEq(path[1], pathLen[1], "arm-io")) {
            if (AppleAdtStrEq(propName, 32u, "compatible")) {
                w->CompatChipId = AppleAdtChipIdFromCompatible(propVal, propSize);
            } else if (AppleAdtStrEq(propName, 32u, "ranges") && propSize >= 24u) {
                w->RangeCount = AppleAdtParseArmIoRanges(
                    propVal, propSize, w->Ranges, APPLE_ADT_MAX_ARMIO_RANGES);
            }
        }
        return 1;
    }

    if (depth != 2u || !AppleAdtStrEq(path[1], pathLen[1], "arm-io"))
        return 1;

    if (AppleAdtStrEq(path[2], pathLen[2], "ane") ||
        AppleAdtStrEq(path[2], pathLen[2], "ane0")) {
        if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u && w->AneRegCount == 0u) {
            uint32_t n = propSize / 16u;
            if (n > APPLE_ANE_ADT_MAX_ANE_REGS)
                n = APPLE_ANE_ADT_MAX_ANE_REGS;
            for (uint32_t i = 0u; i < n; ++i) {
                w->AneRegBus[i] = AppleAdtRd64(propVal + (size_t)i * 16u);
                w->AneRegSize[i] = AppleAdtRd64(propVal + (size_t)i * 16u + 8u);
            }
            w->AneRegCount = n;
        } else if (AppleAdtStrEq(propName, 32u, "ane-type") && propSize >= 4u) {
            w->AneType = AppleAdtRd32(propVal);
        }
    } else if (AppleAdtStrEq(path[2], pathLen[2], "dart-ane") ||
               AppleAdtStrEq(path[2], pathLen[2], "dart-ane0")) {
        if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u && w->DartRegCount == 0u) {
            uint32_t n = propSize / 16u;
            if (n > APPLE_ANE_ADT_MAX_DART_REGS)
                n = APPLE_ANE_ADT_MAX_DART_REGS;
            for (uint32_t i = 0u; i < n; ++i) {
                w->DartRegBus[i] = AppleAdtRd64(propVal + (size_t)i * 16u);
                w->DartRegSize[i] = AppleAdtRd64(propVal + (size_t)i * 16u + 8u);
            }
            w->DartRegCount = n;
        }
    } else if (AppleAdtStrEq(path[2], pathLen[2], "pmgr")) {
        if (AppleAdtStrEq(propName, 32u, "compatible")) {
            if (AppleAneAdtCompatHasPrefix(propVal, propSize, "pmgr2,"))
                w->PmgrIsPmgr2 = 1u;
        } else if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u &&
                   w->PmgrRegCount == 0u) {
            uint32_t n = propSize / 16u;
            if (n > APPLE_ANE_ADT_MAX_PMGR_REGS)
                n = APPLE_ANE_ADT_MAX_PMGR_REGS;
            for (uint32_t i = 0u; i < n; ++i) {
                w->PmgrRegBus[i] = AppleAdtRd64(propVal + (size_t)i * 16u);
                w->PmgrRegSize[i] = AppleAdtRd64(propVal + (size_t)i * 16u + 8u);
            }
            w->PmgrRegCount = n;
        }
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

    out->ChipId = (w.ChosenChipId != 0u) ? w.ChosenChipId : w.CompatChipId;
    out->AneType = w.AneType;
    out->PmgrIsPmgr2 = w.PmgrIsPmgr2;

    /* 1. Translate /arm-io/dart-ane* reg[] into DART apertures (64 KiB aligned)
     *    plus optional DAPF MMIO window (16 KiB aligned sub-page, e.g. +0x4000). */
    for (uint32_t i = 0u; i < w.DartRegCount; ++i) {
        uint64_t sz = w.DartRegSize[i];
        if (sz < 0x4000ULL)
            continue;
        uint64_t pa = AppleAdtTranslateArmIoAddr(w.Ranges, w.RangeCount, w.DartRegBus[i], sz);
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
            uint64_t pa = AppleAdtTranslateArmIoAddr(w.Ranges, w.RangeCount, w.AneRegBus[i], sz);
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
    if (!w.PmgrIsPmgr2) {
        for (uint32_t i = 0u; i < w.PmgrRegCount; ++i) {
            uint64_t sz = w.PmgrRegSize[i];
            if (sz < 0x1000ULL)
                continue;
            uint64_t pa = AppleAdtTranslateArmIoAddr(w.Ranges, w.RangeCount, w.PmgrRegBus[i], sz);
            if (pa != 0ULL && (pa & 0x3FFFULL) == 0ULL) {
                pmgrPas[pmgrCount] = pa;
                pmgrSizes[pmgrCount] = sz;
                pmgrCount++;
            }
        }

        for (uint32_t i = 0u; i < w.AneRegCount && out->PmgrPa == 0ULL; ++i) {
            uint64_t sz = w.AneRegSize[i];
            if (sz < 0x4000ULL || sz > 0x100000ULL)
                continue;
            uint64_t pa = AppleAdtTranslateArmIoAddr(w.Ranges, w.RangeCount, w.AneRegBus[i], sz);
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
