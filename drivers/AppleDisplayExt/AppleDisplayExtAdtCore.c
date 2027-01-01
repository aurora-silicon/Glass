/* SPDX-License-Identifier: MIT */
/*
 * AppleDisplayExtAdtCore.c -- Pure fail-closed ADT discovery and hardware
 * resolution for AppleDisplayExt (P0-32: FM-DE1..FM-DE10).
 */
#include "AppleDisplayExtAdtCore.h"

#include <string.h>

static bool DispExtMatchIndexedNode(
    const char *Name,
    uint32_t NameLen,
    const char *Prefix,
    uint32_t *OutIndex)
{
    size_t pLen = strlen(Prefix);
    uint32_t actualLen = 0u;

    while (actualLen < NameLen && Name[actualLen] != '\0') {
        actualLen++;
    }
    if (actualLen < pLen) {
        return false;
    }
    if (memcmp(Name, Prefix, pLen) != 0) {
        return false;
    }
    if (actualLen == pLen) {
        /* Unindexed node (e.g. /arm-io/dcpext, /arm-io/dart-dcpext on M1/M2/M3) -> slot 0. */
        *OutIndex = 0u;
        return true;
    }
    if (actualLen == pLen + 1u &&
        Name[pLen] >= '0' &&
        Name[pLen] < (char)('0' + DISPEXT_ADT_MAX_SLOTS)) {
        *OutIndex = (uint32_t)(Name[pLen] - '0');
        return true;
    }
    return false;
}

static bool DispExtTranslateArmIoWindow(
    const DISPEXT_ADT_SCAN *Scan,
    uint64_t BusAddr,
    uint64_t WindowSize,
    uint64_t *OutPa)
{
    uint32_t i;

    if (OutPa != NULL) {
        *OutPa = 0ULL;
    }
    if (Scan == NULL || OutPa == NULL || WindowSize == 0ULL ||
        Scan->RangesOverflow || Scan->RangeCount == 0u) {
        return false;
    }
    for (i = 0u; i < Scan->RangeCount; i++) {
        uint64_t start  = Scan->Ranges[i].BusAddr;
        uint64_t parent = Scan->Ranges[i].ParentAddr;
        uint64_t rSize  = Scan->Ranges[i].Size;
        if (BusAddr >= start) {
            uint64_t off = BusAddr - start;
            if (off <= rSize && WindowSize <= rSize - off) {
                if (parent > UINT64_MAX - off) {
                    return false;
                }
                *OutPa = parent + off;
                return true;
            }
        }
    }
    return false;
}

DISPEXT_DART_KIND DispExtAdtClassifyDartCompat(
    const uint8_t *PropVal,
    uint32_t PropSize)
{
    if (PropVal == NULL || PropSize == 0u) {
        return DispExtDartUnknown;
    }
    /* Match Gen3 (M6 / T8152) first so it never silently falls through to T8110. */
    if (AppleAdtCompatListContains(PropVal, PropSize, "dart,gen3") ||
        AppleAdtCompatListContains(PropVal, PropSize, "dart,t8152")) {
        return DispExtDartGen3;
    }
    if (AppleAdtCompatListContains(PropVal, PropSize, "dart,t8020")) {
        return DispExtDartT8020;
    }
    if (AppleAdtCompatListContains(PropVal, PropSize, "dart,t6000")) {
        return DispExtDartT6000;
    }
    if (AppleAdtCompatListContains(PropVal, PropSize, "dart,t8110")) {
        return DispExtDartT8110;
    }
    return DispExtDartUnknown;
}

const char *DispExtDartKindName(DISPEXT_DART_KIND Kind)
{
    switch (Kind) {
    case DispExtDartT8020: return "t8020";
    case DispExtDartT6000: return "t6000";
    case DispExtDartT8110: return "t8110";
    case DispExtDartGen3:  return "gen3";
    default:               return "unknown";
    }
}

static int DispExtAdtScanCallback(
    const char *const *Path,
    const uint32_t *PathLen,
    uint32_t Depth,
    const char *PropName,
    const uint8_t *PropVal,
    uint32_t PropSize,
    uint32_t PropRawSize,
    void *UserCtx)
{
    DISPEXT_ADT_SCAN *Scan = (DISPEXT_ADT_SCAN *)UserCtx;
    uint32_t slot = 0u;
    (void)PropRawSize;

    if (Depth == 1u && AppleAdtStrEq(Path[1], PathLen[1], "arm-io")) {
        if (AppleAdtStrEq(PropName, 32u, "ranges")) {
            if (PropSize < 24u || (PropSize % 24u) != 0u ||
                (PropSize / 24u) > DISPEXT_ADT_MAX_RANGES) {
                Scan->RangesOverflow = true;
                Scan->RangeCount = 0u;
            } else {
                uint32_t n = PropSize / 24u;
                uint32_t i;
                Scan->RangesOverflow = false;
                Scan->RangeCount = n;
                for (i = 0u; i < n; i++) {
                    const uint8_t *e = PropVal + (size_t)i * 24u;
                    Scan->Ranges[i].BusAddr    = AppleAdtRd64(e + 0u);
                    Scan->Ranges[i].ParentAddr = AppleAdtRd64(e + 8u);
                    Scan->Ranges[i].Size       = AppleAdtRd64(e + 16u);
                }
            }
        }
        return 1;
    }

    if (Depth < 2u || !AppleAdtStrEq(Path[1], PathLen[1], "arm-io")) {
        return 1;
    }

    if (Depth == 2u) {
        if (DispExtMatchIndexedNode(Path[2], PathLen[2], "dcpext", &slot)) {
            if (AppleAdtStrEq(PropName, 32u, "reg") && PropSize >= 16u) {
                Scan->Slots[slot].CoprocBus  = AppleAdtRd64(PropVal + 0u);
                Scan->Slots[slot].CoprocSize = AppleAdtRd64(PropVal + 8u);
                Scan->Slots[slot].HasCoproc  = true;
            } else if ((AppleAdtStrEq(PropName, 32u, "power-gates") ||
                        AppleAdtStrEq(PropName, 32u, "clock-gates")) &&
                       PropSize >= 4u && Scan->Slots[slot].PowerGateId == 0u) {
                Scan->Slots[slot].PowerGateId = AppleAdtRd32(PropVal);
            }
        } else if (DispExtMatchIndexedNode(Path[2], PathLen[2], "dart-dcpext", &slot)) {
            if (AppleAdtStrEq(PropName, 32u, "reg") && PropSize >= 16u) {
                Scan->Slots[slot].DcpDartBus  = AppleAdtRd64(PropVal + 0u);
                Scan->Slots[slot].DcpDartSize = AppleAdtRd64(PropVal + 8u);
                Scan->Slots[slot].HasDcpDart  = true;
            } else if (AppleAdtStrEq(PropName, 32u, "compatible")) {
                Scan->Slots[slot].DcpDartKind =
                    DispExtAdtClassifyDartCompat(PropVal, PropSize);
            }
        } else if (DispExtMatchIndexedNode(Path[2], PathLen[2], "dart-dispext", &slot)) {
            if (AppleAdtStrEq(PropName, 32u, "reg") && PropSize >= 16u) {
                Scan->Slots[slot].DispDartBus  = AppleAdtRd64(PropVal + 0u);
                Scan->Slots[slot].DispDartSize = AppleAdtRd64(PropVal + 8u);
                Scan->Slots[slot].HasDispDart  = true;
            } else if (AppleAdtStrEq(PropName, 32u, "compatible")) {
                Scan->Slots[slot].DispDartKind =
                    DispExtAdtClassifyDartCompat(PropVal, PropSize);
            }
        }
        return 1;
    }

    if (Depth == 3u) {
        uint32_t childSlot = 0u;
        if (DispExtMatchIndexedNode(Path[2], PathLen[2], "dart-dcpext", &slot)) {
            if (DispExtMatchIndexedNode(Path[3], PathLen[3], "mapper-dcpext", &childSlot) &&
                childSlot == slot &&
                AppleAdtStrEq(PropName, 32u, "reg") && PropSize >= 4u) {
                Scan->Slots[slot].DcpDartSid = AppleAdtRd32(PropVal);
                Scan->Slots[slot].HasDcpSid  = true;
            }
        } else if (DispExtMatchIndexedNode(Path[2], PathLen[2], "dart-dispext", &slot)) {
            if (DispExtMatchIndexedNode(Path[3], PathLen[3], "mapper-dispext", &childSlot) &&
                childSlot == slot &&
                AppleAdtStrEq(PropName, 32u, "reg") && PropSize >= 4u) {
                Scan->Slots[slot].DispDartSid = AppleAdtRd32(PropVal);
                Scan->Slots[slot].HasDispSid  = true;
            }
        }
    }
    return 1;
}

bool DispExtAdtScanBuffer(
    const uint8_t *AdtBytes,
    uint32_t AdtSize,
    uint32_t ChipId,
    DISPEXT_ADT_SCAN *Scratch,
    DISPEXT_ADT_INVENTORY *OutInv)
{
    uint32_t s;

    if (OutInv == NULL) {
        return false;
    }
    memset(OutInv, 0, sizeof(*OutInv));
    OutInv->ChipId = ChipId;
    if (AdtBytes == NULL || AdtSize < 8u || Scratch == NULL) {
        return false;
    }
    memset(Scratch, 0, sizeof(*Scratch));

    if (!AppleAdtWalkProps(AdtBytes, AdtSize, DispExtAdtScanCallback, Scratch)) {
        return false;
    }
    if (Scratch->RangesOverflow || Scratch->RangeCount == 0u) {
        return false;
    }

    for (s = 0u; s < DISPEXT_ADT_MAX_SLOTS; s++) {
        const DISPEXT_ADT_RAW_SLOT *Src = &Scratch->Slots[s];
        DISPEXT_RESOLVED_SLOT *Dst = &OutInv->Slots[s];
        uint64_t coprocSize;
        uint64_t dcpDartSize;
        uint64_t dispDartSize;
        uint64_t coprocPa = 0ULL;
        uint64_t dcpDartPa = 0ULL;
        uint64_t dispDartPa = 0ULL;

        if (!Src->HasCoproc || !Src->HasDcpDart || !Src->HasDispDart ||
            Src->CoprocSize < (DISPEXT_DEFAULT_MBOX_OFF + 0x4000u)) {
            continue;
        }
        coprocSize   = (Src->CoprocSize >= 0x10000u) ? 0x10000u : Src->CoprocSize;
        dcpDartSize  = (Src->DcpDartSize >= 0x4000u && Src->DcpDartSize <= 0x40000u)
                           ? Src->DcpDartSize
                           : 0x4000u;
        dispDartSize = (Src->DispDartSize >= 0x4000u && Src->DispDartSize <= 0x40000u)
                           ? Src->DispDartSize
                           : 0x4000u;

        /* Fail closed if any window fails /arm-io/ranges bounds translation. */
        if (!DispExtTranslateArmIoWindow(Scratch, Src->CoprocBus, coprocSize, &coprocPa) ||
            !DispExtTranslateArmIoWindow(Scratch, Src->DcpDartBus, dcpDartSize, &dcpDartPa) ||
            !DispExtTranslateArmIoWindow(Scratch, Src->DispDartBus, dispDartSize, &dispDartPa)) {
            continue;
        }
        Dst->Valid        = true;
        Dst->CoprocPa     = coprocPa;
        Dst->CoprocSize   = coprocSize;
        Dst->DcpDartPa    = dcpDartPa;
        Dst->DcpDartSize  = dcpDartSize;
        Dst->DispDartPa   = dispDartPa;
        Dst->DispDartSize = dispDartSize;
        Dst->DcpDartKind  = Src->DcpDartKind;
        Dst->DispDartKind = Src->DispDartKind;
        Dst->HasDcpSid    = Src->HasDcpSid;
        Dst->DcpDartSid   = Src->DcpDartSid;
        Dst->HasDispSid   = Src->HasDispSid;
        Dst->DispDartSid  = Src->DispDartSid;
        if (Src->PowerGateId != 0u) {
            Dst->PmgrPsCount = AppleAdtResolvePmgrPsChain(
                AdtBytes, AdtSize, Src->PowerGateId, Dst->PmgrPsPas, APPLE_ADT_PMGR_MAX_CHAIN);
        }
        OutInv->ValidSlotCount++;
    }
    return OutInv->ValidSlotCount > 0u;
}

static bool DispExtDartKindSupported(DISPEXT_DART_KIND Kind)
{
    return Kind == DispExtDartT8110 || Kind == DispExtDartT6000;
}

bool DispExtAdtSlotIsUsable(
    const DISPEXT_ADT_INVENTORY *Inv,
    uint32_t SlotIdx)
{
    const DISPEXT_RESOLVED_SLOT *Slot;

    if (Inv == NULL || SlotIdx >= DISPEXT_ADT_MAX_SLOTS) {
        return false;
    }
    Slot = &Inv->Slots[SlotIdx];
    return Slot->Valid &&
           Slot->HasDcpSid &&
           Slot->HasDispSid &&
           Slot->CoprocPa != 0ULL &&
           Slot->DcpDartPa != 0ULL &&
           Slot->DispDartPa != 0ULL &&
           DispExtDartKindSupported(Slot->DcpDartKind) &&
           DispExtDartKindSupported(Slot->DispDartKind);
}

uint32_t DispExtAdtUsableSlotCount(
    const DISPEXT_ADT_INVENTORY *Inv)
{
    uint32_t s;
    uint32_t count = 0u;

    if (Inv == NULL) {
        return 0u;
    }
    for (s = 0u; s < DISPEXT_ADT_MAX_SLOTS; s++) {
        if (DispExtAdtSlotIsUsable(Inv, s)) {
            count++;
        }
    }
    return count;
}

uint32_t DispExtAdtSelectSlotForPort(
    const DISPEXT_ADT_INVENTORY *Inv,
    uint32_t Port)
{
    uint32_t usable[DISPEXT_ADT_MAX_SLOTS];
    uint32_t usableCount = 0u;
    uint32_t Slot;

    if (Inv == NULL) {
        return 0u;
    }
    if (Port < DISPEXT_ADT_MAX_SLOTS && DispExtAdtSlotIsUsable(Inv, Port)) {
        return Port;
    }
    for (Slot = 0u; Slot < DISPEXT_ADT_MAX_SLOTS; Slot++) {
        if (DispExtAdtSlotIsUsable(Inv, Slot)) {
            usable[usableCount++] = Slot;
        }
    }
    if (usableCount == 0u) {
        return 0u;
    }
    return usable[Port % usableCount];
}

DISPEXT_RESOLVE_STATUS DispExtAdtResolveSlot(
    const DISPEXT_ADT_INVENTORY *Inv,
    uint32_t SlotIdx,
    const DISPEXT_PNP_MEM *PnpMem,
    DISPEXT_RESOLVED_HW *OutHw)
{
    const DISPEXT_RESOLVED_SLOT *Adt = NULL;

    if (OutHw == NULL) {
        return DispExtResolveErrConfig;
    }
    memset(OutHw, 0, sizeof(*OutHw));
    if (Inv == NULL || SlotIdx >= DISPEXT_ADT_MAX_SLOTS) {
        return DispExtResolveErrConfig;
    }

    OutHw->ChipId = Inv->ChipId;
    OutHw->MboxOffset = DISPEXT_DEFAULT_MBOX_OFF;
    if (Inv->Slots[SlotIdx].Valid) {
        Adt = &Inv->Slots[SlotIdx];
    }

    /* Fail closed if live ADT did not supply slot metadata (DART kind + explicit SIDs).
     * Neither Tier 1 (_CRS) nor Tier 2 (ADT) may invent a DART variant or SID, and
     * no hardcoded Tier-3 T8142 PA/SID fallback exists. */
    if (Adt == NULL) {
        return DispExtResolveErrConfig;
    }

    OutHw->DcpDartKind  = Adt->DcpDartKind;
    OutHw->DispDartKind = Adt->DispDartKind;

    if (!Adt->HasDcpSid || !Adt->HasDispSid) {
        return DispExtResolveErrConfig;
    }

    /* Tier 1: PnP _CRS memory descriptors for slot 0 paired with explicit ADT DART/SID metadata. */
    if (SlotIdx == 0u && PnpMem != NULL && PnpMem->Count >= 3u &&
        PnpMem->Len[0] >= (DISPEXT_DEFAULT_MBOX_OFF + 0x4000u) &&
        PnpMem->Len[1] >= 0x4000u && PnpMem->Len[2] >= 0x4000u) {
        OutHw->CoprocPa     = PnpMem->Pa[0];
        OutHw->CoprocSize   = (PnpMem->Len[0] >= 0x10000u) ? 0x10000u : PnpMem->Len[0];
        OutHw->DcpDartPa    = PnpMem->Pa[1];
        OutHw->DcpDartSize  = PnpMem->Len[1];
        OutHw->DispDartPa   = PnpMem->Pa[2];
        OutHw->DispDartSize = PnpMem->Len[2];
        OutHw->HwSource     = DISPEXT_HW_SOURCE_PNP;
    } else {
        /* Tier 2: Dynamic live ADT discovery across all Apple Silicon SoCs. */
        OutHw->CoprocPa     = Adt->CoprocPa;
        OutHw->CoprocSize   = Adt->CoprocSize;
        OutHw->DcpDartPa    = Adt->DcpDartPa;
        OutHw->DcpDartSize  = Adt->DcpDartSize;
        OutHw->DispDartPa   = Adt->DispDartPa;
        OutHw->DispDartSize = Adt->DispDartSize;
        OutHw->HwSource     = DISPEXT_HW_SOURCE_ADT;
    }

    OutHw->DcpDartSid  = Adt->DcpDartSid;
    OutHw->DispDartSid = Adt->DispDartSid;
    OutHw->PmgrPsCount = Adt->PmgrPsCount;
    memcpy(OutHw->PmgrPsPas, Adt->PmgrPsPas, sizeof(OutHw->PmgrPsPas));

    if (OutHw->CoprocPa == 0ULL || OutHw->DcpDartPa == 0ULL || OutHw->DispDartPa == 0ULL) {
        return DispExtResolveErrConfig;
    }

    if (!DispExtDartKindSupported(OutHw->DcpDartKind) ||
        !DispExtDartKindSupported(OutHw->DispDartKind)) {
        return DispExtResolveErrUnsupported;
    }

    return DispExtResolveOk;
}
