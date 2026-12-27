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
#define APPLE_AVD_ADT_MAX_PMGR_REGS     16u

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
    uint32_t PmgrRegCount;
    uint64_t PmgrRegPa[APPLE_AVD_ADT_MAX_PMGR_REGS];
    uint64_t PmgrRegSize[APPLE_AVD_ADT_MAX_PMGR_REGS];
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
    APPLE_ADT_ARMIO_ROOT Root;

    uint32_t HasAvd;
    uint64_t AvdBus;
    uint64_t AvdSize;

    uint32_t HasDart;
    uint64_t DartBus;
    uint64_t DartSize;

    APPLE_ADT_PMGR_BANKS Pmgr;
} APPLE_AVD_ADT_WALK_CTX;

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
    case 0x6050u: return 0x6050u;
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
        (void)AppleAdtHandleArmIoRootProp(&w->Root, path, pathLen, depth,
                                          propName, propVal, propSize);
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
        AppleAdtHandlePmgrProp(&w->Pmgr, propName, propVal, propSize);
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

    out->ChipId = AppleAdtRootChipId(&w.Root);
    out->PmgrIsPmgr2 = w.Pmgr.IsPmgr2;
    out->PmgrIsPmgr1 = w.Pmgr.IsPmgr1;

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

    out->PmgrRegCount = AppleAdtTranslatePmgrBanks(
        &w.Pmgr, w.Root.Ranges, w.Root.RangeCount,
        out->PmgrRegPa, out->PmgrRegSize, APPLE_AVD_ADT_MAX_PMGR_REGS);
    if (out->PmgrRegCount > 0u) {
        out->PmgrPa = out->PmgrRegPa[0];
        out->PmgrSize = out->PmgrRegSize[0];
        out->ValidMask |= APPLE_AVD_ADT_RES_PMGR;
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
            /* Single-bank /arm-io/pmgr overrides PmgrBase directly. On multi-bank
             * SoCs (e.g. T6050 where AVD_SYS lives in ps_groups[4] 0x2380600000
             * while reg[0] is 0x280900000), never clobber the profile's bank with
             * reg[0]; match the bank in PmgrRegPa[] instead. */
            if (adt->PmgrRegCount == 1u) {
                bases->PmgrBase = adt->PmgrRegPa[0];
                applied |= APPLE_AVD_ADT_RES_PMGR;
            } else {
                for (uint32_t k = 0u; k < adt->PmgrRegCount; ++k) {
                    if (adt->PmgrRegPa[k] == bases->PmgrBase) {
                        applied |= APPLE_AVD_ADT_RES_PMGR;
                        break;
                    }
                }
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

#endif /* APPLE_AVD_ADT_H_ */
