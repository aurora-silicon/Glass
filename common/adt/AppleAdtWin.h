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
AppleAdtWinReadMmfr0(void)
{
#if defined(_M_ARM64) || defined(__aarch64__)
    return (uint64_t)_ReadStatusReg(ARM64_SYSREG(3, 0, 0, 7, 0));
#else
    return 3ULL; /* 42-bit PARange fallback for non-ARM64 host builds */
#endif
}

static __inline uint64_t
AppleAdtWinAuraEl2Pa(void)
{
    return AppleAdtAuraEl2PaFromMmfr0(AppleAdtWinReadMmfr0());
}

/*
 * Query Aura EL2 for the exact live ADT alias base and aligned size via
 * AURAFBCT op 3 (HV_AURA_CAP_ADT_INFO) + op 4 (HV_FB_SHADOW_CTL_QUERY_ADT).
 * Returns FALSE on older Aura firmware, non-Aura EL2, or malformed responses so
 * callers seamlessly fall back to AppleAdtMapBytesForChip().
 */
static __inline BOOLEAN
AppleAdtWinQueryAuraWindow(_Out_ uint64_t *OutPa, _Out_ uint32_t *OutSize)
{
    if (OutPa == NULL || OutSize == NULL)
        return FALSE;
    *OutPa = 0ULL;
    *OutSize = 0u;

#if (defined(_M_ARM64) || defined(__aarch64__)) && defined(__clang__)
    {
        register uint64_t x0 __asm__("x0") = APPLE_ADT_AURAFBCT_MAGIC;
        register uint64_t x1 __asm__("x1") = APPLE_ADT_AURAFBCT_QUERY_CAPS;
        __asm__ __volatile__(
            "hvc #0"
            : "+r"(x0), "+r"(x1)
            :
            : "x2", "x3", "memory");
        if (!AppleAdtAuraCapsHaveAdtInfo(x0))
            return FALSE;
    }
    {
        register uint64_t x0 __asm__("x0") = APPLE_ADT_AURAFBCT_MAGIC;
        register uint64_t x1 __asm__("x1") = APPLE_ADT_AURAFBCT_QUERY_ADT;
        register uint64_t x2 __asm__("x2") = 0ULL;
        register uint64_t x3 __asm__("x3") = 0ULL;
        __asm__ __volatile__(
            "hvc #0"
            : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
            :
            : "memory");
        return AppleAdtValidateAuraQueryResult(
                   x0, x1, x2, x3, AppleAdtWinReadMmfr0(), OutPa, OutSize)
                   ? TRUE
                   : FALSE;
    }
#else
    return FALSE;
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

static __inline BOOLEAN
AppleAdtWinMapAtPa(
    _In_ uint64_t PhysAddr,
    _In_ uint32_t MapBytes,
    _Out_ PAPPLE_ADT_WIN_MAP OutMap)
{
    PHYSICAL_ADDRESS pa;
    const uint8_t *va;

    if (OutMap == NULL || PhysAddr == 0ULL || MapBytes == 0u)
        return FALSE;
    RtlZeroMemory(OutMap, sizeof(*OutMap));

    pa.QuadPart = (LONGLONG)PhysAddr;
    va = (const uint8_t *)MmMapIoSpaceEx(pa, (SIZE_T)MapBytes, PAGE_READONLY);
    if (va == NULL)
        return FALSE;

    OutMap->PhysAddr = PhysAddr;
    OutMap->Bytes = va;
    OutMap->Size = MapBytes;
    return TRUE;
}

/*
 * Map a specific byte prefix (or chip-sized window) of the live Aura EL2 ADT
 * with PAGE_READONLY.
 */
static __inline BOOLEAN
AppleAdtWinMapBytes(_In_ uint32_t MapBytes, _Out_ PAPPLE_ADT_WIN_MAP OutMap)
{
    uint64_t auraPa = 0ULL;
    uint32_t auraSize = 0u;

    if (OutMap == NULL || MapBytes == 0u)
        return FALSE;
    if (AppleAdtWinQueryAuraWindow(&auraPa, &auraSize)) {
        uint32_t clamped = (MapBytes < auraSize) ? MapBytes : auraSize;
        return AppleAdtWinMapAtPa(auraPa, clamped, OutMap);
    }
    return AppleAdtWinMapAtPa(AppleAdtWinAuraEl2Pa(), MapBytes, OutMap);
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
 * Map the full live Aura EL2 ADT for a known chip ID with PAGE_READONLY.
 * Uses Aura's exact {adt_pa, adt_size} when HV_AURA_CAP_ADT_INFO is advertised,
 * otherwise falls back to AppleAdtMapBytesForChip(ChipId).
 */
static __inline BOOLEAN
AppleAdtWinMapForChip(_In_ uint32_t ChipId, _Out_ PAPPLE_ADT_WIN_MAP OutMap)
{
    uint64_t auraPa = 0ULL;
    uint32_t auraSize = 0u;

    if (OutMap == NULL)
        return FALSE;
    if (AppleAdtWinQueryAuraWindow(&auraPa, &auraSize)) {
        if (!AppleAdtWinMapAtPa(auraPa, auraSize, OutMap))
            return FALSE;
        OutMap->ChipId = ChipId;
        return TRUE;
    }

    if (!AppleAdtWinMapAtPa(
            AppleAdtWinAuraEl2Pa(), AppleAdtMapBytesForChip(ChipId), OutMap))
        return FALSE;
    OutMap->ChipId = ChipId;
    return TRUE;
}

/*
 * Standard live ADT map:
 *   - When Aura advertises HV_AURA_CAP_ADT_INFO (BIT(6)), maps exact
 *     {adt_pa, adt_size} in a single PAGE_READONLY mapping and detects ChipId.
 *   - Otherwise falls back to the two-step probe (256 KiB) -> chip-sized map.
 *
 * Fails closed (returns FALSE) if mapping fails or chipId == 0.
 * Caller must unmap via AppleAdtWinUnmap(&map).
 */
static __inline BOOLEAN
AppleAdtWinMapLive(_Out_ PAPPLE_ADT_WIN_MAP OutMap)
{
    uint64_t auraPa = 0ULL;
    uint32_t auraSize = 0u;
    uint32_t chipId;

    if (OutMap == NULL)
        return FALSE;
    RtlZeroMemory(OutMap, sizeof(*OutMap));

    if (AppleAdtWinQueryAuraWindow(&auraPa, &auraSize)) {
        if (!AppleAdtWinMapAtPa(auraPa, auraSize, OutMap))
            return FALSE;
        chipId = AppleAdtDetectChipId(OutMap->Bytes, OutMap->Size);
        if (chipId == 0u) {
            AppleAdtWinUnmap(OutMap);
            return FALSE;
        }
        OutMap->ChipId = chipId;
        return TRUE;
    }

    chipId = AppleAdtWinDetectChipId();
    if (chipId == 0u)
        return FALSE;
    return AppleAdtWinMapForChip(chipId, OutMap);
}

#endif /* AURORA_COMMON_ADT_WIN_H */
