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
#include "../AppleCentauriCommon/CentauriPlatformCore.h"

typedef struct _APPLE_CENTAURI_ADT_PASS0 {
    APPLE_ADT_ARMIO_ROOT Root;
    uint32_t IsGen3Apcie;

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
        (void)AppleAdtHandleArmIoRootProp(&ctx->Root, path, pathLen, depth,
                                          propName, propVal, propSize);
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
    chipId = AppleAdtRootChipId(&p0.Root);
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

    bases[0] = AppleAdtTranslateArmIoAddr(p0.Root.Ranges, p0.Root.RangeCount, ecamBus,
                                         UINT64_C(0x200000));
    bases[1] = AppleAdtTranslateArmIoAddr(p0.Root.Ranges, p0.Root.RangeCount, p0.DartBus,
                                         UINT64_C(0x20000));
    bases[2] = AppleAdtTranslateArmIoAddr(p0.Root.Ranges, p0.Root.RangeCount, portBus,
                                         UINT64_C(0x4000));
    bases[3] = AppleAdtTranslateArmIoAddr(p0.Root.Ranges, p0.Root.RangeCount, phyBus,
                                         UINT64_C(0x1000));
    bases[4] = AppleAdtTranslateArmIoAddr(p0.Root.Ranges, p0.Root.RangeCount, padBus, 4ULL);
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

#endif /* APPLE_CENTAURI_BUS_ADT_H */
