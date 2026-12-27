/* SPDX-License-Identifier: MIT */
/*
 * AppleAveAdt.h - Zero-allocation live-ADT MMIO base discovery and override
 * helpers for AppleAve (T6030, T6031/T6034 dual-engine ave0+ave1, T8142, T8152).
 *
 * Pure C11 header with zero WDK dependencies so both AppleAve.c and host tests
 * execute identical /arm-io/ave*, /arm-io/dart-ave*, /arm-io/pmgr*, and
 * /arm-io/ranges translation plus fail-closed SoC selection.
 */
#ifndef APPLE_AVE_ADT_H_
#define APPLE_AVE_ADT_H_

#include "AppleAdtCore.h"

#define APPLE_AVE_ADT_MAX_PMGR_REGS     16u

#define APPLE_AVE_ADT_RES_COPROC        (1u << 0)
#define APPLE_AVE_ADT_RES_MBOX          (1u << 1)
#define APPLE_AVE_ADT_RES_DART0         (1u << 2)
#define APPLE_AVE_ADT_RES_DART1         (1u << 3)
#define APPLE_AVE_ADT_RES_PMGR          (1u << 4)
#define APPLE_AVE_ADT_RES_PMGR_CHILD    (1u << 5)

typedef struct _APPLE_AVE_ADT_MMIO {
    uint32_t ChipId;
    uint32_t ValidMask;
    uint32_t PmgrIsPmgr2;
    uint32_t PmgrIsPmgr1;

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
} APPLE_AVE_ADT_MMIO;

typedef struct _APPLE_AVE_MMIO_BASES {
    uint32_t EngineIndex;
    uint32_t UsePmgr2Psd;
    uint32_t FirstPmgrDomainOff;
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

typedef struct _APPLE_AVE_ADT_WALK_CTX {
    const char *AveNodeName;
    const char *AveFallbackName;
    const char *DartNodeName;
    const char *DartFallbackName;

    uint32_t ChosenChipId;
    uint32_t CompatChipId;

    uint32_t RangeCount;
    APPLE_ADT_ARMIO_RANGE Ranges[APPLE_ADT_MAX_ARMIO_RANGES];

    uint32_t AveMatchedExact;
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
    uint32_t HasDart0;
    uint64_t Dart0Bus;
    uint64_t Dart0Size;
    uint32_t HasDart1;
    uint64_t Dart1Bus;
    uint64_t Dart1Size;

    uint32_t PmgrIsPmgr2;
    uint32_t PmgrIsPmgr1;
    uint32_t PmgrRegCount;
    uint64_t PmgrRegBus[APPLE_AVE_ADT_MAX_PMGR_REGS];
    uint64_t PmgrRegSize[APPLE_AVE_ADT_MAX_PMGR_REGS];

    uint32_t HasPmgrChild;
    uint64_t PmgrChildBus;
    uint64_t PmgrChildSize;
} APPLE_AVE_ADT_WALK_CTX;

static __inline int
AppleAveAdtCompatHasPrefix(const uint8_t *value, uint32_t size, const char *prefix)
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
 * Fail-closed SoC classifier for AVE firmware ABI support.
 * Returns canonical SocId (0x6030, 0x6031, 0x8142, 0x8152; 0x6034 maps to
 * 0x6031), or 0 for unsupported SoCs.
 */
static __inline uint32_t
AppleAveAdtSupportedSoc(uint32_t chipId)
{
    switch (chipId) {
    case 0x6030u: return 0x6030u;
    case 0x6031u:
    case 0x6034u: return 0x6031u;
    case 0x8142u: return 0x8142u;
    case 0x8152u: return 0x8152u;
    default:      return 0u;
    }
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

    if (w->AveNodeName &&
        (AppleAdtStrEq(path[2], pathLen[2], w->AveNodeName) ||
         (w->AveFallbackName && !w->AveMatchedExact &&
          AppleAdtStrEq(path[2], pathLen[2], w->AveFallbackName)))) {
        int isExact = AppleAdtStrEq(path[2], pathLen[2], w->AveNodeName);
        if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 48u &&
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
        if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u &&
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
        if (AppleAdtStrEq(propName, 32u, "compatible")) {
            if (AppleAveAdtCompatHasPrefix(propVal, propSize, "pmgr2,"))
                w->PmgrIsPmgr2 = 1u;
            if (AppleAveAdtCompatHasPrefix(propVal, propSize, "pmgr1,"))
                w->PmgrIsPmgr1 = 1u;
        } else if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u &&
                   w->PmgrRegCount == 0u) {
            uint32_t n = propSize / 16u;
            if (n > APPLE_AVE_ADT_MAX_PMGR_REGS)
                n = APPLE_AVE_ADT_MAX_PMGR_REGS;
            for (uint32_t i = 0u; i < n; ++i) {
                w->PmgrRegBus[i] = AppleAdtRd64(propVal + (size_t)i * 16u);
                w->PmgrRegSize[i] = AppleAdtRd64(propVal + (size_t)i * 16u + 8u);
            }
            w->PmgrRegCount = n;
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

    out->ChipId = (w.ChosenChipId != 0u) ? w.ChosenChipId : w.CompatChipId;
    out->PmgrIsPmgr2 = w.PmgrIsPmgr2;
    out->PmgrIsPmgr1 = w.PmgrIsPmgr1;

    if (w.HasCoproc && w.CoprocSize >= 0x400000ULL && w.CoprocSize <= 0x1000000ULL) {
        uint64_t pa = AppleAdtTranslateArmIoAddr(w.Ranges, w.RangeCount, w.CoprocBus, w.CoprocSize);
        if (pa != 0ULL && (pa & 0x3FFFULL) == 0ULL) {
            out->CoprocPa = pa;
            out->CoprocSize = w.CoprocSize;
            out->ValidMask |= APPLE_AVE_ADT_RES_COPROC;
        }
    }

    if (w.HasMbox && w.MboxSize >= 0x4000ULL && w.MboxSize <= 0x10000ULL) {
        uint64_t pa = AppleAdtTranslateArmIoAddr(w.Ranges, w.RangeCount, w.MboxBus, w.MboxSize);
        if (pa != 0ULL && (pa & 0x3FFFULL) == 0ULL) {
            out->MboxPa = pa;
            out->MboxSize = w.MboxSize;
            out->ValidMask |= APPLE_AVE_ADT_RES_MBOX;
        }
    }

    if (w.HasAvePmgr) {
        uint64_t pa = AppleAdtTranslateArmIoAddr(w.Ranges, w.RangeCount, w.AvePmgrBus, w.AvePmgrSize);
        if (pa != 0ULL) {
            out->AvePmgrRegPa = pa;
            out->AvePmgrRegSize = w.AvePmgrSize;
            out->HasAvePmgrReg = 1u;
        }
    }

    if (w.HasDart0 && w.Dart0Size >= 0x4000ULL) {
        uint64_t pa = AppleAdtTranslateArmIoAddr(w.Ranges, w.RangeCount, w.Dart0Bus, w.Dart0Size);
        if (pa != 0ULL && (pa & 0x3FFFULL) == 0ULL) {
            out->Dart0Pa = pa;
            out->Dart0Size = w.Dart0Size;
            out->ValidMask |= APPLE_AVE_ADT_RES_DART0;
        }
    }

    if (w.HasDart1 && w.Dart1Size >= 0x4000ULL) {
        uint64_t pa = AppleAdtTranslateArmIoAddr(w.Ranges, w.RangeCount, w.Dart1Bus, w.Dart1Size);
        if (pa != 0ULL && (pa & 0x3FFFULL) == 0ULL) {
            out->Dart1Pa = pa;
            out->Dart1Size = w.Dart1Size;
            out->ValidMask |= APPLE_AVE_ADT_RES_DART1;
        }
    }

    for (uint32_t i = 0u; i < w.PmgrRegCount; ++i) {
        uint64_t sz = w.PmgrRegSize[i];
        if (sz < 0x1000ULL)
            continue;
        uint64_t pa = AppleAdtTranslateArmIoAddr(w.Ranges, w.RangeCount, w.PmgrRegBus[i], sz);
        if (pa != 0ULL && (pa & 0x3FFFULL) == 0ULL) {
            out->PmgrRegPa[out->PmgrRegCount] = pa;
            out->PmgrRegSize[out->PmgrRegCount] = sz;
            out->PmgrRegCount++;
        }
    }
    if (out->PmgrRegCount > 0u)
        out->ValidMask |= APPLE_AVE_ADT_RES_PMGR;

    if (w.HasPmgrChild && w.PmgrChildSize >= 0x4000ULL) {
        uint64_t pa = AppleAdtTranslateArmIoAddr(w.Ranges, w.RangeCount,
                                                w.PmgrChildBus, w.PmgrChildSize);
        if (pa != 0ULL && (pa & 0x3FFFULL) == 0ULL) {
            out->PmgrChildPa = pa;
            out->PmgrChildSize = w.PmgrChildSize;
            out->ValidMask |= APPLE_AVE_ADT_RES_PMGR_CHILD;
        }
    }

    return (out->ValidMask != 0u) ? 1 : 0;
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
            for (uint32_t k = 0u; k < adt->PmgrRegCount; ++k) {
                if (adt->PmgrRegPa[k] == wantBase) {
                    resolvedPmgr = wantBase;
                    break;
                }
            }
            if (resolvedPmgr == 0ULL && adt->PmgrRegCount == 0u &&
                (wantBase & 0xFFFFULL) == 0ULL) {
                resolvedPmgr = wantBase;
            }
        }
        if (resolvedPmgr == 0ULL && bases->EngineIndex == 0u && adt->PmgrRegCount > 0u)
            resolvedPmgr = adt->PmgrRegPa[0];
        if (resolvedPmgr != 0ULL) {
            bases->PmgrBase = resolvedPmgr;
            applied |= APPLE_AVE_ADT_RES_PMGR;
        }
    }

    return applied;
}

#endif /* APPLE_AVE_ADT_H_ */
