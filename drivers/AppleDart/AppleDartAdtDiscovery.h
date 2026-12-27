/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_DART_ADT_DISCOVERY_H
#define NTASI_APPLE_DART_ADT_DISCOVERY_H

/*
 * Live-ADT discovery of all /arm-io/dart-* register apertures on the running
 * Apple Silicon SoC.
 *
 * Replaces single-SoC hardcoded DART physical addresses (such as J414s's
 * 0x594000000) with a fail-closed check against the running machine's actual
 * ADT: every DART aperture reported by ACPI DRTB/_CRS must match a translated
 * /arm-io/dart-* `reg` entry present in live ADT.
 */

#include <stddef.h>
#include <stdint.h>

#include "../../common/adt/AppleAdtCore.h"

#define APPLE_DART_ADT_MAX_INSTANCES 32u

typedef struct _APPLE_DART_ADT_INSTANCE {
    uint64_t PhysBase;
    uint64_t Size;
    uint32_t IsT8110;
    uint32_t IsApcie;
} APPLE_DART_ADT_INSTANCE;

typedef struct _APPLE_DART_ADT_INVENTORY {
    uint32_t ChipId;
    uint32_t Count;
    APPLE_DART_ADT_INSTANCE Entries[APPLE_DART_ADT_MAX_INSTANCES];
} APPLE_DART_ADT_INVENTORY;

typedef struct _APPLE_DART_ADT_WALK_CTX {
    APPLE_DART_ADT_INVENTORY *Inv;
    APPLE_ADT_ARMIO_RANGE Ranges[APPLE_ADT_MAX_ARMIO_RANGES];
    uint32_t RangeCount;
    uint32_t CompatChipId;
    const char *CurrentNodePtr;
    uint32_t CurrentFirstIdx;
    uint32_t CurrentIsT8110;
    uint32_t CurrentIsApcie;
} APPLE_DART_ADT_WALK_CTX;

static __inline int
AppleDartAdtNodeHasPrefix(const char *name, uint32_t nameLen, const char *prefix)
{
    uint32_t i = 0u;
    if (!name || !prefix)
        return 0;
    while (prefix[i] != '\0') {
        if (i >= nameLen || name[i] != prefix[i])
            return 0;
        ++i;
    }
    return 1;
}

static __inline void
AppleDartAdtRecordInstance(APPLE_DART_ADT_INVENTORY *inv, uint64_t physBase,
                           uint64_t regSize, uint32_t isT8110, uint32_t isApcie)
{
    if (physBase < UINT64_C(0x100000000) || (physBase & UINT64_C(0x3fff)) != 0ULL)
        return;
    if (regSize < UINT64_C(0x4000) || physBase > UINT64_MAX - regSize)
        return;

    for (uint32_t i = 0u; i < inv->Count; ++i) {
        if (inv->Entries[i].PhysBase == physBase) {
            if (regSize > inv->Entries[i].Size)
                inv->Entries[i].Size = regSize;
            inv->Entries[i].IsT8110 |= isT8110;
            inv->Entries[i].IsApcie |= isApcie;
            return;
        }
    }

    if (inv->Count >= APPLE_DART_ADT_MAX_INSTANCES)
        return;

    inv->Entries[inv->Count].PhysBase = physBase;
    inv->Entries[inv->Count].Size = regSize;
    inv->Entries[inv->Count].IsT8110 = isT8110;
    inv->Entries[inv->Count].IsApcie = isApcie;
    inv->Count++;
}

static __inline int
AppleDartAdtWalkCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_DART_ADT_WALK_CTX *ctx = (APPLE_DART_ADT_WALK_CTX *)userCtx;
    (void)propRawSize;

    if (depth == 1u) {
        if (AppleAdtStrEq(path[1], pathLen[1], "chosen") &&
            AppleAdtStrEq(propName, 32u, "chip-id") && propSize >= 4u) {
            uint32_t id = AppleAdtRd32(propVal);
            if (id >= 0x6000u && id <= 0xffffu)
                ctx->Inv->ChipId = id;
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

    if (depth == 2u && AppleAdtStrEq(path[1], pathLen[1], "arm-io") &&
        AppleDartAdtNodeHasPrefix(path[2], pathLen[2], "dart-")) {
        if (ctx->CurrentNodePtr != path[2]) {
            ctx->CurrentNodePtr = path[2];
            ctx->CurrentFirstIdx = ctx->Inv->Count;
            ctx->CurrentIsT8110 = 0u;
            ctx->CurrentIsApcie =
                AppleDartAdtNodeHasPrefix(path[2], pathLen[2], "dart-apcie")
                    ? 1u
                    : 0u;
        }

        if (AppleAdtStrEq(propName, 32u, "compatible")) {
            if (AppleAdtCompatListContains(propVal, propSize, "dart,t8110") ||
                AppleAdtCompatListContains(propVal, propSize, "dart,gen3")) {
                ctx->CurrentIsT8110 = 1u;
                for (uint32_t i = ctx->CurrentFirstIdx; i < ctx->Inv->Count; ++i)
                    ctx->Inv->Entries[i].IsT8110 = 1u;
            }
        } else if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u) {
            uint32_t tuples = propSize / 16u;
            for (uint32_t t = 0u; t < tuples; ++t) {
                uint64_t busAddr = AppleAdtRd64(propVal + (size_t)t * 16u);
                uint64_t regSize = AppleAdtRd64(propVal + (size_t)t * 16u + 8u);
                uint64_t physAddr;

                if (regSize < UINT64_C(0x4000))
                    continue;
                physAddr = AppleAdtTranslateArmIoAddr(
                    ctx->Ranges, ctx->RangeCount, busAddr, regSize);
                AppleDartAdtRecordInstance(ctx->Inv, physAddr, regSize,
                                           ctx->CurrentIsT8110,
                                           ctx->CurrentIsApcie);
            }
        }
    }

    return 1;
}

static __inline int
AppleDartAdtDiscoverAll(const uint8_t *buf, uint32_t size,
                        APPLE_DART_ADT_INVENTORY *out)
{
    APPLE_DART_ADT_WALK_CTX ctx;
    uint8_t *p;

    if (!out)
        return 0;
    p = (uint8_t *)out;
    for (size_t i = 0; i < sizeof(*out); ++i)
        p[i] = 0u;

    if (!buf || size < 64u)
        return 0;

    p = (uint8_t *)&ctx;
    for (size_t i = 0; i < sizeof(ctx); ++i)
        p[i] = 0u;
    ctx.Inv = out;

    (void)AppleAdtWalkProps(buf, size, AppleDartAdtWalkCallback, &ctx);
    if (out->ChipId == 0u)
        out->ChipId = ctx.CompatChipId;

    return out->Count > 0u ? 1 : 0;
}

static __inline int
AppleDartAdtContainsBase(const APPLE_DART_ADT_INVENTORY *inv, uint64_t dartBase,
                         uint64_t dartLength)
{
    if (!inv || dartBase == 0ULL || dartLength == 0ULL)
        return 0;
    for (uint32_t i = 0u; i < inv->Count && i < APPLE_DART_ADT_MAX_INSTANCES;
         ++i) {
        if (inv->Entries[i].PhysBase == dartBase &&
            inv->Entries[i].Size >= dartLength)
            return 1;
    }
    return 0;
}

#endif /* NTASI_APPLE_DART_ADT_DISCOVERY_H */
