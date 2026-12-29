/* SPDX-License-Identifier: MIT */
#ifndef AURORA_COMMON_ADT_WIN_H
#define AURORA_COMMON_ADT_WIN_H

/*
 * Safe, HVCI-compliant Windows ARM64 kernel helpers for mapping and unmapping
 * Aura EL2's live Apple Device Tree (ADT).
 *
 * Always resolves the 36-bit vs 42-bit EL2 alias from ID_AA64MMFR0_EL1.PARange
 * via AppleAdtAuraEl2PaFromMmfr0() and maps strictly with PAGE_READONLY
 * (Normal WB cached, non-executable) via MmMapIoSpaceEx() so unaligned ADT
 * reads never fault and HVCI never sees RWX mappings.
 */

#if !defined(_NTDDK_) && !defined(_WDMDDK_) && !defined(_NTIFS_)
#include <ntddk.h>
#endif
#include <intrin.h>

#include "AppleAdtCore.h"

typedef struct _APPLE_ADT_WIN_MAP {
    const uint8_t *Bytes;
    uint32_t Size;
    uint32_t ChipId;
    uint64_t PhysAddr;
} APPLE_ADT_WIN_MAP, *PAPPLE_ADT_WIN_MAP;

static __inline uint64_t
AppleAdtWinAuraEl2Pa(void)
{
#if defined(_M_ARM64) || defined(__aarch64__)
    uint64_t mmfr0 = (uint64_t)_ReadStatusReg(ARM64_SYSREG(3, 0, 0, 7, 0));
    return AppleAdtAuraEl2PaFromMmfr0(mmfr0);
#else
    return APPLE_ADT_AURA_EL2_PA_42BIT;
#endif
}

static __inline VOID
AppleAdtWinUnmap(_Inout_ PAPPLE_ADT_WIN_MAP Map)
{
    if (Map == NULL)
        return;
    if (Map->Bytes != NULL && Map->Size != 0u)
        MmUnmapIoSpace((PVOID)Map->Bytes, (SIZE_T)Map->Size);
    Map->Bytes = NULL;
    Map->Size = 0u;
    Map->ChipId = 0u;
    Map->PhysAddr = 0ULL;
}

/*
 * Map a specific byte prefix (or chip-sized window) of the live Aura EL2 ADT
 * with PAGE_READONLY.
 */
static __inline BOOLEAN
AppleAdtWinMapBytes(_In_ uint32_t MapBytes, _Out_ PAPPLE_ADT_WIN_MAP OutMap)
{
    PHYSICAL_ADDRESS pa;
    const uint8_t *va;

    if (OutMap == NULL || MapBytes == 0u)
        return FALSE;
    RtlZeroMemory(OutMap, sizeof(*OutMap));

    OutMap->PhysAddr = AppleAdtWinAuraEl2Pa();
    pa.QuadPart = (LONGLONG)OutMap->PhysAddr;
    va = (const uint8_t *)MmMapIoSpaceEx(pa, (SIZE_T)MapBytes, PAGE_READONLY);
    if (va == NULL) {
        OutMap->PhysAddr = 0ULL;
        return FALSE;
    }

    OutMap->Bytes = va;
    OutMap->Size = MapBytes;
    return TRUE;
}

/*
 * Map the 256 KiB safe probe prefix (APPLE_ADT_PROBE_BYTES) and detect chipId
 * without mapping the full tree.
 */
static __inline BOOLEAN
AppleAdtWinMapProbe(_Out_ PAPPLE_ADT_WIN_MAP OutMap)
{
    if (!AppleAdtWinMapBytes(APPLE_ADT_PROBE_BYTES, OutMap))
        return FALSE;
    OutMap->ChipId = AppleAdtDetectChipId(OutMap->Bytes, OutMap->Size);
    return TRUE;
}

/*
 * Probe the live ADT to return only the detected chip ID (0 on failure).
 */
static __inline uint32_t
AppleAdtWinDetectChipId(void)
{
    APPLE_ADT_WIN_MAP probe;
    uint32_t chipId;

    if (!AppleAdtWinMapProbe(&probe))
        return 0u;
    chipId = probe.ChipId;
    AppleAdtWinUnmap(&probe);
    return chipId;
}

/*
 * Map the full live Aura EL2 ADT for a known chip ID (using
 * AppleAdtMapBytesForChip(ChipId)) with PAGE_READONLY.
 */
static __inline BOOLEAN
AppleAdtWinMapForChip(_In_ uint32_t ChipId, _Out_ PAPPLE_ADT_WIN_MAP OutMap)
{
    uint32_t mapBytes = AppleAdtMapBytesForChip(ChipId);

    if (!AppleAdtWinMapBytes(mapBytes, OutMap))
        return FALSE;
    OutMap->ChipId = ChipId;
    return TRUE;
}

/*
 * Standard two-step live ADT map:
 *   1. Probe APPLE_ADT_PROBE_BYTES with PAGE_READONLY -> AppleAdtDetectChipId()
 *   2. Unmap probe; map AppleAdtMapBytesForChip(chipId) with PAGE_READONLY.
 *
 * Fails closed (returns FALSE) if the probe map fails, chipId == 0, or the
 * full map fails.  Caller must unmap via AppleAdtWinUnmap(&map).
 */
static __inline BOOLEAN
AppleAdtWinMapLive(_Out_ PAPPLE_ADT_WIN_MAP OutMap)
{
    uint32_t chipId;

    if (OutMap == NULL)
        return FALSE;
    RtlZeroMemory(OutMap, sizeof(*OutMap));

    chipId = AppleAdtWinDetectChipId();
    if (chipId == 0u)
        return FALSE;
    return AppleAdtWinMapForChip(chipId, OutMap);
}

#endif /* AURORA_COMMON_ADT_WIN_H */
