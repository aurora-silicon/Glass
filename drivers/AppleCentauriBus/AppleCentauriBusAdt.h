/* SPDX-License-Identifier: MIT */
#ifndef APPLE_CENTAURI_BUS_ADT_H
#define APPLE_CENTAURI_BUS_ADT_H

/*
 * Dynamic _CRS and live-ADT 6-window validation for AppleCentauriBus
 * (ACPI\AURA8130) across Apple Silicon Macs with an N1 Centauri chip.
 *
 * Canonical 6-window slot ordering:
 *   0: ECAM  (0x200000, 4-KiB aligned) - /arm-io/apcie reg[0]
 *   1: DART  (0x20000,  4-KiB aligned) - /arm-io/dart-apcie0 reg[0] (size >= 0x20000)
 *   2: PORT  (0x4000,   4-KiB aligned) - /arm-io/apcie reg[8] (Gen2) or reg[10] (Gen3)
 *   3: PHY   (0x1000,   4-KiB aligned) - /arm-io/apcie reg[10] (Gen2) or reg[12] (Gen3)
 *   4: PAD   (0x4,      4-byte aligned) - GPIO phandle + pin*4 from pci-bridge0/function-perst
 *   5: BAR   (0x600000, 4-KiB aligned) - /arm-io/apcie PCIe ranges (flags=0x02000000, pci=0x80000000)
 */

#include <stddef.h>
#include <stdint.h>

#include "../../common/adt/AppleAdtCore.h"

typedef struct _APPLE_CENTAURI_ADT_WINDOWS {
    uint32_t Valid;
    uint32_t ChipId;
    uint32_t IsGen3Apcie;
    uint32_t HasLiveWindows;
    uint64_t Bases[6];
} APPLE_CENTAURI_ADT_WINDOWS;

static __inline int
AppleCentauriIsN1CapableChipId(uint32_t chipId)
{
    /* M5 base (T8142: J813/J815/J704), T8152 (J804) & future M6+ base SoCs,
     * and M5 Pro/Max (T6050/T6051: J714s/J716s/J714c/J716c) & future Pro/Max/Ultra.
     * Excludes M1-M4 Broadcom SoCs (0x8103, 0x8112, 0x8122, 0x8132, 0x6000..0x6041). */
    if (chipId == 0x8142u)
        return 1;
    if (chipId >= 0x8152u && chipId <= 0x8fffu)
        return 1;
    if (chipId >= 0x6050u && chipId <= 0x6fffu)
        return 1;
    return 0;
}

static __inline int
AppleCentauriValidateSixWindowGeometry(const uint64_t bases[6])
{
    static const uint32_t kSizes[6] = {
        0x200000u, 0x20000u, 0x4000u, 0x1000u, 4u, 0x600000u
    };

    for (uint32_t i = 0u; i < 6u; ++i) {
        uint64_t alignMask = (i == 4u) ? 3ULL : 0xfffULL;
        if (bases[i] < UINT64_C(0x100000000))
            return 0;
        if ((bases[i] & alignMask) != 0ULL)
            return 0;
        if (bases[i] > UINT64_MAX - (uint64_t)kSizes[i])
            return 0;
    }

    for (uint32_t i = 0u; i < 6u; ++i) {
        uint64_t endI = bases[i] + (uint64_t)kSizes[i];
        for (uint32_t j = i + 1u; j < 6u; ++j) {
            uint64_t endJ = bases[j] + (uint64_t)kSizes[j];
            if (bases[i] < endJ && bases[j] < endI)
                return 0;
        }
    }
    return 1;
}

typedef struct _APPLE_CENTAURI_ADT_PASS0 {
    uint32_t ChipId;
    uint32_t CompatChipId;
    uint32_t IsGen3Apcie;
    APPLE_ADT_ARMIO_RANGE Ranges[APPLE_ADT_MAX_ARMIO_RANGES];
    uint32_t RangeCount;

    const uint8_t *ApcieReg;
    uint32_t ApcieRegSize;

    uint64_t DartBus;
    uint64_t DartSize;
    uint32_t HaveDart;

    uint64_t BarPa;
    uint32_t HaveBar;

    uint32_t PerstPhandle;
    uint32_t PerstPin;
    uint32_t HavePerst;
} APPLE_CENTAURI_ADT_PASS0;

static __inline int
AppleCentauriAdtPass0Callback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_CENTAURI_ADT_PASS0 *ctx = (APPLE_CENTAURI_ADT_PASS0 *)userCtx;
    (void)propRawSize;

    if (depth == 1u) {
        if (AppleAdtStrEq(path[1], pathLen[1], "chosen") &&
            AppleAdtStrEq(propName, 32u, "chip-id") && propSize >= 4u) {
            uint32_t id = AppleAdtRd32(propVal);
            if (id >= 0x6000u && id <= 0xffffu)
                ctx->ChipId = id;
        } else if (AppleAdtStrEq(path[1], pathLen[1], "arm-io")) {
            if (AppleAdtStrEq(propName, 32u, "ranges")) {
                ctx->RangeCount = AppleAdtParseArmIoRanges(
                    propVal, propSize, ctx->Ranges, APPLE_ADT_MAX_ARMIO_RANGES);
            } else if (AppleAdtStrEq(propName, 32u, "compatible")) {
                ctx->CompatChipId = AppleAdtChipIdFromCompatible(propVal, propSize);
            }
        }
        return 1;
    }

    if (depth == 2u && AppleAdtStrEq(path[1], pathLen[1], "arm-io")) {
        if (AppleAdtStrEq(path[2], pathLen[2], "apcie")) {
            if (AppleAdtStrEq(propName, 32u, "compatible")) {
                if (AppleAdtCompatListContains(propVal, propSize, "apcie,t8152") ||
                    AppleAdtCompatListContains(propVal, propSize, "apcie,gen3"))
                    ctx->IsGen3Apcie = 1u;
            } else if (AppleAdtStrEq(propName, 32u, "reg")) {
                ctx->ApcieReg = propVal;
                ctx->ApcieRegSize = propSize;
            } else if (AppleAdtStrEq(propName, 32u, "ranges") && propSize >= 28u) {
                uint32_t n = propSize / 28u;
                for (uint32_t i = 0u; i < n; ++i) {
                    const uint8_t *e = propVal + (size_t)i * 28u;
                    uint32_t flags = AppleAdtRd32(e + 0u);
                    uint64_t pciAddr = AppleAdtRd64(e + 4u);
                    uint64_t hostAddr = AppleAdtRd64(e + 12u);
                    uint64_t rangeSz = AppleAdtRd64(e + 20u);
                    if (flags == 0x02000000u && pciAddr == UINT64_C(0x80000000) &&
                        rangeSz >= UINT64_C(0x600000)) {
                        ctx->BarPa = hostAddr;
                        ctx->HaveBar = 1u;
                        break;
                    }
                }
            }
        } else if (AppleAdtStrEq(path[2], pathLen[2], "dart-apcie0")) {
            if (AppleAdtStrEq(propName, 32u, "compatible")) {
                if (AppleAdtCompatListContains(propVal, propSize, "dart,gen3"))
                    ctx->IsGen3Apcie = 1u;
            } else if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u) {
                uint64_t bus = AppleAdtRd64(propVal + 0u);
                uint64_t sz = AppleAdtRd64(propVal + 8u);
                /* N1 Centauri DART aperture is 128 KiB (0x20000); Broadcom Macs
                 * use 16 KiB (0x4000) and must fail closed here. */
                if (sz >= UINT64_C(0x20000)) {
                    ctx->DartBus = bus;
                    ctx->DartSize = sz;
                    ctx->HaveDart = 1u;
                }
            }
        }
        return 1;
    }

    if (depth == 3u && AppleAdtStrEq(path[1], pathLen[1], "arm-io") &&
        AppleAdtStrEq(path[2], pathLen[2], "apcie") &&
        AppleAdtStrEq(path[3], pathLen[3], "pci-bridge0") &&
        AppleAdtStrEq(propName, 32u, "function-perst") && propSize >= 16u) {
        uint32_t phandle = AppleAdtRd32(propVal + 0u);
        uint32_t fourcc = AppleAdtRd32(propVal + 4u);
        uint32_t pin = AppleAdtRd32(propVal + 8u);
        if (phandle != 0u && fourcc == 0x4750494fu) { /* 'OIPG' */
            ctx->PerstPhandle = phandle;
            ctx->PerstPin = pin;
            ctx->HavePerst = 1u;
        }
    }

    return 1;
}

typedef struct _APPLE_CENTAURI_ADT_PASS1 {
    uint32_t TargetPhandle;
    const char *CurNode;
    uint32_t CurPhandle;
    uint64_t CurRegBus;
    uint64_t CurRegSize;
    uint32_t HaveCurPhandle;
    uint32_t HaveCurReg;

    uint64_t GpioBus;
    uint64_t GpioSize;
    uint32_t Found;
} APPLE_CENTAURI_ADT_PASS1;

static __inline int
AppleCentauriAdtPass1Callback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_CENTAURI_ADT_PASS1 *ctx = (APPLE_CENTAURI_ADT_PASS1 *)userCtx;
    (void)propRawSize;

    if (depth != 2u || !AppleAdtStrEq(path[1], pathLen[1], "arm-io"))
        return 1;

    if (ctx->CurNode != path[2]) {
        ctx->CurNode = path[2];
        ctx->CurPhandle = 0u;
        ctx->CurRegBus = 0ULL;
        ctx->CurRegSize = 0ULL;
        ctx->HaveCurPhandle = 0u;
        ctx->HaveCurReg = 0u;
    }

    if (AppleAdtStrEq(propName, 32u, "AAPL,phandle") && propSize >= 4u) {
        ctx->CurPhandle = AppleAdtRd32(propVal);
        ctx->HaveCurPhandle = 1u;
    } else if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u) {
        ctx->CurRegBus = AppleAdtRd64(propVal + 0u);
        ctx->CurRegSize = AppleAdtRd64(propVal + 8u);
        ctx->HaveCurReg = 1u;
    }

    if (ctx->HaveCurPhandle && ctx->HaveCurReg &&
        ctx->CurPhandle == ctx->TargetPhandle) {
        ctx->GpioBus = ctx->CurRegBus;
        ctx->GpioSize = ctx->CurRegSize;
        ctx->Found = 1u;
        return 0;
    }

    return 1;
}

static __inline int
AppleCentauriAdtDiscoverWindows(const uint8_t *buf, uint32_t size,
                                APPLE_CENTAURI_ADT_WINDOWS *out)
{
    APPLE_CENTAURI_ADT_PASS0 p0;
    APPLE_CENTAURI_ADT_PASS1 p1;
    uint32_t chipId;
    uint32_t portIdx;
    uint32_t phyIdx;
    uint64_t ecamBus, ecamSz;
    uint64_t portBus, portSz;
    uint64_t phyBus, phySz;
    uint64_t padBus;
    uint64_t bases[6];
    uint8_t *z;

    if (!out)
        return 0;
    z = (uint8_t *)out;
    for (size_t i = 0; i < sizeof(*out); ++i)
        z[i] = 0u;

    if (!buf || size < 64u)
        return 0;

    z = (uint8_t *)&p0;
    for (size_t i = 0; i < sizeof(p0); ++i)
        z[i] = 0u;

    (void)AppleAdtWalkProps(buf, size, AppleCentauriAdtPass0Callback, &p0);
    chipId = p0.ChipId != 0u ? p0.ChipId : p0.CompatChipId;
    if (!AppleCentauriIsN1CapableChipId(chipId))
        return 0;

    portIdx = p0.IsGen3Apcie ? 10u : 8u;
    phyIdx = p0.IsGen3Apcie ? 12u : 10u;

    if (!p0.ApcieReg || p0.ApcieRegSize < (phyIdx + 1u) * 16u ||
        !p0.HaveDart || !p0.HaveBar || !p0.HavePerst)
        return 0;

    ecamBus = AppleAdtRd64(p0.ApcieReg + 0u);
    ecamSz = AppleAdtRd64(p0.ApcieReg + 8u);
    portBus = AppleAdtRd64(p0.ApcieReg + (size_t)portIdx * 16u + 0u);
    portSz = AppleAdtRd64(p0.ApcieReg + (size_t)portIdx * 16u + 8u);
    phyBus = AppleAdtRd64(p0.ApcieReg + (size_t)phyIdx * 16u + 0u);
    phySz = AppleAdtRd64(p0.ApcieReg + (size_t)phyIdx * 16u + 8u);

    if (ecamSz < UINT64_C(0x200000) || portSz < UINT64_C(0x4000) ||
        phySz < UINT64_C(0x1000))
        return 0;

    z = (uint8_t *)&p1;
    for (size_t i = 0; i < sizeof(p1); ++i)
        z[i] = 0u;
    p1.TargetPhandle = p0.PerstPhandle;
    (void)AppleAdtWalkProps(buf, size, AppleCentauriAdtPass1Callback, &p1);
    if (!p1.Found)
        return 0;
    if (p0.PerstPin >= 0x100000u ||
        ((uint64_t)p0.PerstPin + 1ULL) * 4ULL > p1.GpioSize)
        return 0;

    padBus = p1.GpioBus + (uint64_t)p0.PerstPin * 4ULL;

    bases[0] = AppleAdtTranslateArmIoAddr(p0.Ranges, p0.RangeCount, ecamBus,
                                         UINT64_C(0x200000));
    bases[1] = AppleAdtTranslateArmIoAddr(p0.Ranges, p0.RangeCount, p0.DartBus,
                                         UINT64_C(0x20000));
    bases[2] = AppleAdtTranslateArmIoAddr(p0.Ranges, p0.RangeCount, portBus,
                                         UINT64_C(0x4000));
    bases[3] = AppleAdtTranslateArmIoAddr(p0.Ranges, p0.RangeCount, phyBus,
                                         UINT64_C(0x1000));
    bases[4] = AppleAdtTranslateArmIoAddr(p0.Ranges, p0.RangeCount, padBus, 4ULL);
    bases[5] = p0.BarPa;

    if (!AppleCentauriValidateSixWindowGeometry(bases))
        return 0;

    out->Valid = 1u;
    out->ChipId = chipId;
    out->IsGen3Apcie = p0.IsGen3Apcie;
    out->HasLiveWindows = 1u;
    for (uint32_t i = 0u; i < 6u; ++i)
        out->Bases[i] = bases[i];
    return 1;
}

static __inline int
AppleCentauriValidateCrsWindows(
    const uint64_t *crsBases,
    const uint32_t *crsLens,
    uint32_t memCount,
    const APPLE_CENTAURI_ADT_WINDOWS *adt,
    uint64_t outWindowBases[6],
    uint32_t *outChipId,
    uint32_t *outDefaultBoardId,
    uint32_t *outIsT8152)
{
    static const uint32_t kSizes[6] = {
        0x200000u, 0x20000u, 0x4000u, 0x1000u, 4u, 0x600000u
    };
    typedef struct _CENTAURI_BASELINE_BOARD {
        uint32_t ChipId;
        uint32_t DefaultBoardId;
        uint32_t IsT8152;
        uint64_t Bases[6];
        uint64_t PadRangeStart;
        uint64_t PadRangeEnd;
    } CENTAURI_BASELINE_BOARD;
    static const CENTAURI_BASELINE_BOARD kBaselines[3] = {
        { 0x8142u, 0x24u, 0u,
          { UINT64_C(0x1cb0000000), UINT64_C(0x488000000), UINT64_C(0x488028000),
            UINT64_C(0x48f010000), UINT64_C(0x39a000300), UINT64_C(0xb80000000) },
          0ULL, 0ULL },
        { 0x8152u, 0x22u, 1u,
          { UINT64_C(0x1cb0000000), UINT64_C(0x388000000), UINT64_C(0x388028000),
            UINT64_C(0x38f010000), 0ULL, UINT64_C(0xb80000000) },
          UINT64_C(0x31a000000), UINT64_C(0x31a044000) },
        { 0x6050u, 0x22u, 0u,
          { UINT64_C(0x1cb0000000), UINT64_C(0x410000000), UINT64_C(0x410028000),
            UINT64_C(0x417010000), 0ULL, UINT64_C(0xb80000000) },
          UINT64_C(0x29c000000), UINT64_C(0x29c044000) },
    };

    uint64_t slotBases[6] = { 0, 0, 0, 0, 0, 0 };
    uint32_t seen = 0u;

    if (!crsBases || !crsLens || !outWindowBases || !outChipId ||
        !outDefaultBoardId || !outIsT8152 || memCount != 6u)
        return 0;

    for (uint32_t i = 0u; i < 6u; ++i) {
        int matched = 0;
        for (uint32_t j = 0u; j < 6u; ++j) {
            if (crsLens[i] == kSizes[j]) {
                if ((seen & (1u << j)) != 0u)
                    return 0;
                seen |= (1u << j);
                slotBases[j] = crsBases[i];
                matched = 1;
                break;
            }
        }
        if (!matched)
            return 0;
    }

    if (seen != 0x3fu || !AppleCentauriValidateSixWindowGeometry(slotBases))
        return 0;

    /* 1. Live-ADT full 6-window authority: exact match required, accepts any
     *    Apple Silicon N1 Mac dynamically and rejects spoofed _CRS bases. */
    if (adt != NULL && adt->Valid != 0u && adt->HasLiveWindows != 0u) {
        if (!AppleCentauriIsN1CapableChipId(adt->ChipId))
            return 0;
        for (uint32_t j = 0u; j < 6u; ++j) {
            if (slotBases[j] != adt->Bases[j])
                return 0;
        }
        for (uint32_t j = 0u; j < 6u; ++j)
            outWindowBases[j] = slotBases[j];
        *outChipId = adt->ChipId;
        *outIsT8152 = (adt->IsGen3Apcie != 0u || adt->ChipId == 0x8152u) ? 1u : 0u;
        *outDefaultBoardId = (adt->ChipId == 0x8142u) ? 0x24u : 0x22u;
        return 1;
    }

    /* 2. Exact baseline preservation for J813/J815/J704, J804, and J714s/T6050
     *    when full live-ADT window discovery is unavailable. */
    for (uint32_t p = 0u; p < 3u; ++p) {
        int match = 1;
        for (uint32_t j = 0u; j < 6u; ++j) {
            int ok = (j == 4u && kBaselines[p].PadRangeEnd != 0ULL)
                         ? (slotBases[4] >= kBaselines[p].PadRangeStart &&
                            slotBases[4] < kBaselines[p].PadRangeEnd)
                         : (slotBases[j] == kBaselines[p].Bases[j]);
            if (!ok) {
                match = 0;
                break;
            }
        }
        if (match) {
            uint32_t chip = kBaselines[p].ChipId;
            if (adt != NULL && adt->Valid != 0u) {
                if (!AppleCentauriIsN1CapableChipId(adt->ChipId))
                    return 0;
                if (chip == 0x6050u && adt->ChipId == 0x6051u)
                    chip = 0x6051u;
            }
            for (uint32_t j = 0u; j < 6u; ++j)
                outWindowBases[j] = slotBases[j];
            *outChipId = chip;
            *outIsT8152 = kBaselines[p].IsT8152;
            *outDefaultBoardId = kBaselines[p].DefaultBoardId;
            return 1;
        }
    }

    /* 3. Chip-only live-ADT structural fallback for any N1-capable SoC whose
     *    _CRS passed all 6-window structural/alignment/non-overlap checks. */
    if (adt != NULL && adt->Valid != 0u &&
        AppleCentauriIsN1CapableChipId(adt->ChipId)) {
        for (uint32_t j = 0u; j < 6u; ++j)
            outWindowBases[j] = slotBases[j];
        *outChipId = adt->ChipId;
        *outIsT8152 = (adt->IsGen3Apcie != 0u || adt->ChipId == 0x8152u) ? 1u : 0u;
        *outDefaultBoardId = (adt->ChipId == 0x8142u) ? 0x24u : 0x22u;
        return 1;
    }

    return 0;
}

#endif /* APPLE_CENTAURI_BUS_ADT_H */
