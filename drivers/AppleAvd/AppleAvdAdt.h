/* SPDX-License-Identifier: MIT */
/*
 * AppleAvdAdt.h - Zero-allocation live-ADT MMIO base discovery and override
 * helpers for AppleAvd (T6030, T6031/T6034, T8142, T8152).
 *
 * Pure C11 header with zero WDK dependencies so both AppleAvd.c and host tests
 * execute identical /arm-io/avd*, /arm-io/dart-avd*, /arm-io/pmgr translation
 * and fail-closed SoC selection.
 */
#ifndef APPLE_AVD_ADT_H_
#define APPLE_AVD_ADT_H_

#include "AppleAdtCore.h"

#define APPLE_AVD_CTRL_OFFSET_FROM_BASE 0x1100000ULL
#define APPLE_AVD_MIN_APERTURE_SIZE     0x1110000ULL

#define APPLE_AVD_ADT_RES_AVD           (1u << 0)
#define APPLE_AVD_ADT_RES_DART          (1u << 1)
#define APPLE_AVD_ADT_RES_PMGR          (1u << 2)

typedef struct _APPLE_AVD_ADT_MMIO {
    uint32_t ChipId;
    uint32_t ValidMask;
    uint32_t PmgrIsPmgr2;
    uint32_t PmgrIsPmgr1;

    uint64_t AvdPa;
    uint64_t AvdSize;
    uint64_t DartPa;
    uint64_t DartSize;
    uint64_t PmgrPa;
    uint64_t PmgrSize;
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
} APPLE_AVD_MMIO_BASES;

typedef struct _APPLE_AVD_ADT_WALK_CTX {
    uint32_t ChosenChipId;
    uint32_t CompatChipId;

    uint32_t RangeCount;
    APPLE_ADT_ARMIO_RANGE Ranges[APPLE_ADT_MAX_ARMIO_RANGES];

    uint32_t HasAvd;
    uint64_t AvdBus;
    uint64_t AvdSize;

    uint32_t HasDart;
    uint64_t DartBus;
    uint64_t DartSize;

    uint32_t HasPmgr;
    uint32_t PmgrIsPmgr2;
    uint32_t PmgrIsPmgr1;
    uint64_t PmgrBus;
    uint64_t PmgrSize;
} APPLE_AVD_ADT_WALK_CTX;

static __inline int
AppleAvdAdtCompatHasPrefix(const uint8_t *value, uint32_t size, const char *prefix)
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
 * Fail-closed SoC classifier for AVD firmware/direct-host ABI support.
 * Returns canonical SocId (0x6030, 0x6031, 0x8142, 0x8152; 0x6034 maps to
 * 0x6031), or 0 for unsupported SoCs.
 */
static __inline uint32_t
AppleAvdAdtSupportedSoc(uint32_t chipId)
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

    if (AppleAdtStrEq(path[2], pathLen[2], "avd") ||
        AppleAdtStrEq(path[2], pathLen[2], "avd0")) {
        if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u && !w->HasAvd) {
            w->AvdBus = AppleAdtRd64(propVal + 0u);
            w->AvdSize = AppleAdtRd64(propVal + 8u);
            w->HasAvd = (w->AvdSize != 0ULL) ? 1u : 0u;
        }
    } else if (AppleAdtStrEq(path[2], pathLen[2], "dart-avd") ||
               AppleAdtStrEq(path[2], pathLen[2], "dart-avd0")) {
        if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u && !w->HasDart) {
            w->DartBus = AppleAdtRd64(propVal + 0u);
            w->DartSize = AppleAdtRd64(propVal + 8u);
            w->HasDart = (w->DartSize != 0ULL) ? 1u : 0u;
        }
    } else if (AppleAdtStrEq(path[2], pathLen[2], "pmgr")) {
        if (AppleAdtStrEq(propName, 32u, "compatible")) {
            if (AppleAvdAdtCompatHasPrefix(propVal, propSize, "pmgr2,"))
                w->PmgrIsPmgr2 = 1u;
            if (AppleAvdAdtCompatHasPrefix(propVal, propSize, "pmgr1,"))
                w->PmgrIsPmgr1 = 1u;
        } else if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u && !w->HasPmgr) {
            w->PmgrBus = AppleAdtRd64(propVal + 0u);
            w->PmgrSize = AppleAdtRd64(propVal + 8u);
            w->HasPmgr = (w->PmgrSize != 0ULL) ? 1u : 0u;
        }
    }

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

    out->ChipId = (w.ChosenChipId != 0u) ? w.ChosenChipId : w.CompatChipId;
    out->PmgrIsPmgr2 = w.PmgrIsPmgr2;
    out->PmgrIsPmgr1 = w.PmgrIsPmgr1;

    if (w.HasAvd && w.AvdSize >= APPLE_AVD_MIN_APERTURE_SIZE) {
        uint64_t pa = AppleAdtTranslateArmIoAddr(w.Ranges, w.RangeCount, w.AvdBus, w.AvdSize);
        if (pa != 0ULL && (pa & 0xFFFFULL) == 0ULL) {
            out->AvdPa = pa;
            out->AvdSize = w.AvdSize;
            out->ValidMask |= APPLE_AVD_ADT_RES_AVD;
        }
    }

    if (w.HasDart && w.DartSize >= 0x4000ULL) {
        uint64_t pa = AppleAdtTranslateArmIoAddr(w.Ranges, w.RangeCount, w.DartBus, w.DartSize);
        if (pa != 0ULL && (pa & 0x3FFFULL) == 0ULL) {
            out->DartPa = pa;
            out->DartSize = w.DartSize;
            out->ValidMask |= APPLE_AVD_ADT_RES_DART;
        }
    }

    if (w.HasPmgr && w.PmgrSize >= 0x1000ULL) {
        uint64_t pa = AppleAdtTranslateArmIoAddr(w.Ranges, w.RangeCount, w.PmgrBus, w.PmgrSize);
        if (pa != 0ULL && (pa & 0x3FFFULL) == 0ULL) {
            out->PmgrPa = pa;
            out->PmgrSize = w.PmgrSize;
            out->ValidMask |= APPLE_AVD_ADT_RES_PMGR;
        }
    }

    return (out->ValidMask != 0u) ? 1 : 0;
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

    if ((adt->ValidMask & APPLE_AVD_ADT_RES_PMGR) != 0u) {
        int pmgrGenOk = bases->UsePmgr2Psd ? !adt->PmgrIsPmgr1 : !adt->PmgrIsPmgr2;
        if (pmgrGenOk) {
            bases->PmgrBase = adt->PmgrPa;
            applied |= APPLE_AVD_ADT_RES_PMGR;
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

#endif /* APPLE_AVD_ADT_H_ */
