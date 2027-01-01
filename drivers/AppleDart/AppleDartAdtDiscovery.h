/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_DART_ADT_DISCOVERY_H
#define NTASI_APPLE_DART_ADT_DISCOVERY_H

/*
 * Live-ADT discovery of all /arm-io* / dart-* register apertures on the
 * running Apple Silicon SoC (including dual-die Ultra /arm-io0 and /arm-io1).
 *
 * Uses common/dart/AppleDartCommon.h for exact compatible classification so
 * dart,gen3 / dart,t8152 are never collapsed into IsT8110.
 *
 * Only reg[0] is recorded per dart-* node, except for dart,t6000 dual-bank
 * DARTs where reg[0..1] are recorded. On dart,t8110 (e.g. j700) and other
 * generations, reg[1] can be a shared clock-protection slice rather than a
 * DART register bank and must NOT be recorded.
 */

#include <stddef.h>
#include <stdint.h>

#include "../../common/adt/AppleAdtCore.h"
#include "../../common/dart/AppleDartCommon.h"

#define APPLE_DART_ADT_MAX_INSTANCES 128u

typedef struct _APPLE_DART_ADT_INSTANCE {
    uint64_t PhysBase;
    uint64_t Size;
    uint32_t IsT8110;
    uint32_t IsApcie;
    uint32_t Gen;    /* enum apple_dart_gen */
    uint32_t IsGen3;
} APPLE_DART_ADT_INSTANCE;

typedef struct _APPLE_DART_ADT_INVENTORY {
    uint32_t ChipId;
    uint32_t Count;
    APPLE_DART_ADT_INSTANCE Entries[APPLE_DART_ADT_MAX_INSTANCES];
} APPLE_DART_ADT_INVENTORY;

typedef struct _APPLE_DART_ADT_WALK_CTX {
    APPLE_DART_ADT_INVENTORY *Inv;
    APPLE_ADT_ARMIO_ROOT Root;
    const char *CurrentArmIoPtr;
    const char *CurrentNodePtr;
    uint32_t CurrentGen;
    uint32_t CurrentIsApcie;
    uint32_t CurrentRegCount;
    uint64_t CurrentRegBus[2];
    uint64_t CurrentRegSize[2];
} APPLE_DART_ADT_WALK_CTX;

static __inline void
AppleDartAdtApplyGenToEntry(APPLE_DART_ADT_INSTANCE *entry, uint32_t gen)
{
    if (gen == (uint32_t)APPLE_DART_GEN_UNKNOWN)
        return;
    if (entry->Gen == (uint32_t)APPLE_DART_GEN_UNKNOWN || entry->Gen == gen) {
        entry->Gen = gen;
    } else {
        entry->Gen = (uint32_t)APPLE_DART_GEN_CONFLICT;
    }
    entry->IsT8110 = (entry->Gen == (uint32_t)APPLE_DART_GEN_T8110) ? 1u : 0u;
    entry->IsGen3 = (entry->Gen == (uint32_t)APPLE_DART_GEN_GEN3) ? 1u : 0u;
}

static __inline void
AppleDartAdtRecordInstance(APPLE_DART_ADT_INVENTORY *inv, uint64_t physBase,
                           uint64_t regSize, uint32_t gen, uint32_t isApcie)
{
    if (physBase < UINT64_C(0x100000000) || (physBase & UINT64_C(0x3fff)) != 0ULL)
        return;
    if (regSize < UINT64_C(0x4000) || physBase > UINT64_MAX - regSize)
        return;

    for (uint32_t i = 0u; i < inv->Count; ++i) {
        if (inv->Entries[i].PhysBase == physBase) {
            if (regSize > inv->Entries[i].Size)
                inv->Entries[i].Size = regSize;
            AppleDartAdtApplyGenToEntry(&inv->Entries[i], gen);
            inv->Entries[i].IsApcie |= isApcie;
            return;
        }
    }

    if (inv->Count >= APPLE_DART_ADT_MAX_INSTANCES)
        return;

    inv->Entries[inv->Count].PhysBase = physBase;
    inv->Entries[inv->Count].Size = regSize;
    inv->Entries[inv->Count].Gen = (uint32_t)APPLE_DART_GEN_UNKNOWN;
    inv->Entries[inv->Count].IsT8110 = 0u;
    inv->Entries[inv->Count].IsGen3 = 0u;
    inv->Entries[inv->Count].IsApcie = isApcie;
    AppleDartAdtApplyGenToEntry(&inv->Entries[inv->Count], gen);
    inv->Count++;
}

static __inline void
AppleDartAdtCommitNode(APPLE_DART_ADT_WALK_CTX *ctx)
{
    uint32_t maxTuples;
    uint32_t t;

    if (ctx->CurrentNodePtr == NULL)
        return;

    /* Record reg[0] only, EXCEPT for dual-bank dart,t6000 nodes (reg[0..1]). */
    maxTuples =
        (ctx->CurrentGen == (uint32_t)APPLE_DART_GEN_T6000) ? 2u : 1u;

    for (t = 0u; t < ctx->CurrentRegCount && t < maxTuples; ++t) {
        uint64_t regSize = ctx->CurrentRegSize[t];
        uint64_t physAddr;

        if (regSize < UINT64_C(0x4000))
            continue;
        physAddr = AppleAdtTranslateArmIoAddr(
            ctx->Root.Ranges, ctx->Root.RangeCount, ctx->CurrentRegBus[t],
            regSize);
        AppleDartAdtRecordInstance(ctx->Inv, physAddr, regSize, ctx->CurrentGen,
                                   ctx->CurrentIsApcie);
    }

    ctx->CurrentNodePtr = NULL;
    ctx->CurrentGen = (uint32_t)APPLE_DART_GEN_UNKNOWN;
    ctx->CurrentIsApcie = 0u;
    ctx->CurrentRegCount = 0u;
    ctx->CurrentRegBus[0] = 0ULL;
    ctx->CurrentRegBus[1] = 0ULL;
    ctx->CurrentRegSize[0] = 0ULL;
    ctx->CurrentRegSize[1] = 0ULL;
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
        AppleDartAdtCommitNode(ctx);
        /* Capture /chosen chip-id via shared helper, and track per-root ranges
         * directly in ctx->Root.Ranges for every /arm-io* (including dual-die
         * /arm-io0 and /arm-io1) without duplicating the 24-entry range array. */
        if (AppleAdtStrEq(path[1], pathLen[1], "chosen")) {
            (void)AppleAdtHandleArmIoRootProp(&ctx->Root, path, pathLen, depth,
                                              propName, propVal, propSize);
        } else if (AppleAdtHasPrefix(path[1], pathLen[1], "arm-io")) {
            if (ctx->CurrentArmIoPtr != path[1]) {
                ctx->CurrentArmIoPtr = path[1];
                ctx->Root.RangeCount = 0u;
            }
            if (AppleAdtStrEq(propName, 32u, "ranges") && propSize >= 24u) {
                ctx->Root.RangeCount = AppleAdtParseArmIoRanges(
                    propVal, propSize, ctx->Root.Ranges,
                    APPLE_ADT_MAX_ARMIO_RANGES);
            } else if (AppleAdtStrEq(propName, 32u, "compatible") &&
                       ctx->Root.CompatChipId == 0u) {
                ctx->Root.CompatChipId =
                    AppleAdtChipIdFromCompatible(propVal, propSize);
            }
        } else {
            ctx->CurrentArmIoPtr = NULL;
            ctx->Root.RangeCount = 0u;
        }
        return 1;
    }

    if (depth == 2u && AppleAdtHasPrefix(path[1], pathLen[1], "arm-io") &&
        AppleAdtHasPrefix(path[2], pathLen[2], "dart-")) {
        if (ctx->CurrentNodePtr != path[2]) {
            AppleDartAdtCommitNode(ctx);
            ctx->CurrentNodePtr = path[2];
            ctx->CurrentGen = (uint32_t)APPLE_DART_GEN_UNKNOWN;
            ctx->CurrentIsApcie =
                AppleAdtHasPrefix(path[2], pathLen[2], "dart-apcie")
                    ? 1u
                    : 0u;
        }

        if (AppleAdtStrEq(propName, 32u, "compatible")) {
            uint32_t gen =
                (uint32_t)apple_dart_classify_compat_list(propVal, propSize);
            if (gen != (uint32_t)APPLE_DART_GEN_UNKNOWN) {
                if (ctx->CurrentGen == (uint32_t)APPLE_DART_GEN_UNKNOWN ||
                    ctx->CurrentGen == gen) {
                    ctx->CurrentGen = gen;
                } else {
                    ctx->CurrentGen = (uint32_t)APPLE_DART_GEN_CONFLICT;
                }
            }
        } else if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u) {
            uint32_t tuples = propSize / 16u;
            uint32_t t;

            if (tuples > 2u)
                tuples = 2u;
            ctx->CurrentRegCount = tuples;
            for (t = 0u; t < tuples; ++t) {
                ctx->CurrentRegBus[t] = AppleAdtRd64(propVal + (size_t)t * 16u);
                ctx->CurrentRegSize[t] =
                    AppleAdtRd64(propVal + (size_t)t * 16u + 8u);
            }
        }
    } else if (depth == 2u && ctx->CurrentNodePtr != NULL) {
        AppleDartAdtCommitNode(ctx);
    }

    return 1;
}

static __inline int
AppleDartAdtDiscoverAllWithCtx(const uint8_t *buf, uint32_t size,
                               APPLE_DART_ADT_INVENTORY *out,
                               APPLE_DART_ADT_WALK_CTX *ctx)
{
    uint8_t *p;

    if (!out || !ctx)
        return 0;
    p = (uint8_t *)out;
    for (size_t i = 0; i < sizeof(*out); ++i)
        p[i] = 0u;

    if (!buf || size < 64u)
        return 0;

    p = (uint8_t *)ctx;
    for (size_t i = 0; i < sizeof(*ctx); ++i)
        p[i] = 0u;
    ctx->Inv = out;

    (void)AppleAdtWalkProps(buf, size, AppleDartAdtWalkCallback, ctx);
    AppleDartAdtCommitNode(ctx);
    out->ChipId = AppleAdtRootChipId(&ctx->Root);

    return out->Count > 0u ? 1 : 0;
}

static __inline int
AppleDartAdtDiscoverAll(const uint8_t *buf, uint32_t size,
                        APPLE_DART_ADT_INVENTORY *out)
{
    APPLE_DART_ADT_WALK_CTX ctx;
    return AppleDartAdtDiscoverAllWithCtx(buf, size, out, &ctx);
}

static __inline int
AppleDartAdtFindBase(const APPLE_DART_ADT_INVENTORY *inv, uint64_t dartBase,
                     uint64_t dartLength, APPLE_DART_ADT_INSTANCE *out)
{
    if (!inv || dartBase == 0ULL || dartLength == 0ULL)
        return 0;
    for (uint32_t i = 0u; i < inv->Count && i < APPLE_DART_ADT_MAX_INSTANCES;
         ++i) {
        if (inv->Entries[i].PhysBase == dartBase &&
            inv->Entries[i].Size >= dartLength) {
            if (out != NULL)
                *out = inv->Entries[i];
            return 1;
        }
    }
    return 0;
}

static __inline int
AppleDartAdtContainsBase(const APPLE_DART_ADT_INVENTORY *inv, uint64_t dartBase,
                         uint64_t dartLength)
{
    return AppleDartAdtFindBase(inv, dartBase, dartLength, NULL);
}

#endif /* NTASI_APPLE_DART_ADT_DISCOVERY_H */
