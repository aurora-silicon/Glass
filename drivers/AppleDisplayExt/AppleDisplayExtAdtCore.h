/* SPDX-License-Identifier: MIT */
/*
 * AppleDisplayExtAdtCore.h -- Pure, WDK-free fail-closed ADT discovery and
 * hardware resolution for AppleDisplayExt (P0-32: FM-DE1..FM-DE10).
 *
 * Contract:
 *   - No hardcoded per-SoC (T8142/J813) Tier-3 PA/SID fallback.
 *   - Explicit DART kind classification (UNKNOWN / T8020 / T6000 / T8110 / GEN3);
 *     never silently falls through to T8110 on dart,gen3 / dart,t8152 or unknown.
 *   - Explicit SID resolution required for both dart-dcpext and dart-dispext;
 *     missing SIDs fail closed instead of defaulting to T8142 SID 23u or 0u.
 */
#ifndef NTASI_APPLE_DISPLAY_EXT_ADT_CORE_H
#define NTASI_APPLE_DISPLAY_EXT_ADT_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleAdtCore.h"

#define DISPEXT_DEFAULT_MBOX_OFF    0x08000u
#define DISPEXT_HW_SOURCE_NONE      0u
#define DISPEXT_HW_SOURCE_PNP       1u
#define DISPEXT_HW_SOURCE_ADT       2u

#define DISPEXT_ADT_MAX_SLOTS       4u
#define DISPEXT_ADT_MAX_RANGES      32u

typedef enum _DISPEXT_DART_KIND {
    DispExtDartUnknown = 0,
    DispExtDartT8020   = 1,
    DispExtDartT6000   = 2,
    DispExtDartT8110   = 3,
    DispExtDartGen3    = 4,
} DISPEXT_DART_KIND;

typedef enum _DISPEXT_RESOLVE_STATUS {
    DispExtResolveOk             = 0,
    DispExtResolveErrConfig      = 1,
    DispExtResolveErrUnsupported = 2,
} DISPEXT_RESOLVE_STATUS;

typedef struct _DISPEXT_ADT_RANGE {
    uint64_t BusAddr;
    uint64_t ParentAddr;
    uint64_t Size;
} DISPEXT_ADT_RANGE;

typedef struct _DISPEXT_ADT_RAW_SLOT {
    bool              HasCoproc;
    uint64_t          CoprocBus;
    uint64_t          CoprocSize;
    bool              HasDcpDart;
    uint64_t          DcpDartBus;
    uint64_t          DcpDartSize;
    DISPEXT_DART_KIND DcpDartKind;
    bool              HasDcpSid;
    uint32_t          DcpDartSid;
    bool              HasDispDart;
    uint64_t          DispDartBus;
    uint64_t          DispDartSize;
    DISPEXT_DART_KIND DispDartKind;
    bool              HasDispSid;
    uint32_t          DispDartSid;
    uint32_t          PowerGateId;
} DISPEXT_ADT_RAW_SLOT;

typedef struct _DISPEXT_ADT_SCAN {
    uint32_t             RangeCount;
    bool                 RangesOverflow;
    DISPEXT_ADT_RANGE    Ranges[DISPEXT_ADT_MAX_RANGES];
    DISPEXT_ADT_RAW_SLOT Slots[DISPEXT_ADT_MAX_SLOTS];
} DISPEXT_ADT_SCAN;

/* One dcpext slot of the live ADT, bus addresses translated. */
typedef struct _DISPEXT_RESOLVED_SLOT {
    bool              Valid;
    DISPEXT_DART_KIND DcpDartKind;
    DISPEXT_DART_KIND DispDartKind;
    bool              HasDcpSid;
    bool              HasDispSid;
    uint32_t          DcpDartSid;
    uint32_t          DispDartSid;
    uint64_t          CoprocPa;
    uint64_t          CoprocSize;
    uint64_t          DcpDartPa;
    uint64_t          DcpDartSize;
    uint64_t          DispDartPa;
    uint64_t          DispDartSize;
    uint32_t          PmgrPsCount;
    uint64_t          PmgrPsPas[APPLE_ADT_PMGR_MAX_CHAIN];
} DISPEXT_RESOLVED_SLOT;

typedef struct _DISPEXT_ADT_INVENTORY {
    uint32_t              ChipId;
    uint32_t              ValidSlotCount;
    DISPEXT_RESOLVED_SLOT Slots[DISPEXT_ADT_MAX_SLOTS];
} DISPEXT_ADT_INVENTORY;

typedef struct _DISPEXT_PNP_MEM {
    uint32_t Count;
    uint64_t Pa[4];
    uint64_t Len[4];
} DISPEXT_PNP_MEM;

typedef struct _DISPEXT_RESOLVED_HW {
    uint32_t          ChipId;
    uint32_t          HwSource;
    uint32_t          MboxOffset;
    uint64_t          CoprocPa;
    uint64_t          CoprocSize;
    uint64_t          DcpDartPa;
    uint64_t          DcpDartSize;
    uint64_t          DispDartPa;
    uint64_t          DispDartSize;
    DISPEXT_DART_KIND DcpDartKind;
    DISPEXT_DART_KIND DispDartKind;
    uint32_t          DcpDartSid;
    uint32_t          DispDartSid;
    uint32_t          PmgrPsCount;
    uint64_t          PmgrPsPas[APPLE_ADT_PMGR_MAX_CHAIN];
} DISPEXT_RESOLVED_HW;

DISPEXT_DART_KIND DispExtAdtClassifyDartCompat(
    const uint8_t *PropVal,
    uint32_t PropSize);

const char *DispExtDartKindName(DISPEXT_DART_KIND Kind);

bool DispExtAdtScanBuffer(
    const uint8_t *AdtBytes,
    uint32_t AdtSize,
    uint32_t ChipId,
    DISPEXT_ADT_SCAN *Scratch,
    DISPEXT_ADT_INVENTORY *OutInv);

bool DispExtAdtSlotIsUsable(
    const DISPEXT_ADT_INVENTORY *Inv,
    uint32_t SlotIdx);

uint32_t DispExtAdtUsableSlotCount(
    const DISPEXT_ADT_INVENTORY *Inv);

uint32_t DispExtAdtSelectSlotForPort(
    const DISPEXT_ADT_INVENTORY *Inv,
    uint32_t Port);

DISPEXT_RESOLVE_STATUS DispExtAdtResolveSlot(
    const DISPEXT_ADT_INVENTORY *Inv,
    uint32_t SlotIdx,
    const DISPEXT_PNP_MEM *PnpMem,
    DISPEXT_RESOLVED_HW *OutHw);

#endif /* NTASI_APPLE_DISPLAY_EXT_ADT_CORE_H */
