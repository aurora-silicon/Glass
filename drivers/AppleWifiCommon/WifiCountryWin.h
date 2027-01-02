/* SPDX-License-Identifier: MIT */
#ifndef APPLE_WIFI_COUNTRY_WIN_H
#define APPLE_WIFI_COUNTRY_WIN_H

/*
 * Shared Wi-Fi / Bluetooth MAC & BD_ADDR validation, live-ADT resolution, and
 * KMDF registry helpers for Apple Silicon wireless drivers (AppleBcmWifi,
 * AppleBcmBluetooth, AppleCentauriWifi, AppleCentauriBluetooth).
 *
 * Pure C11/C17 validation and ADT-buffer resolution helpers live unconditionally
 * above the WDK guard so host ASan/UBSan tests compile the exact same logic.
 *
 * Windows KMDF helpers (country-code registry/Geo readers and live Aura EL2 ADT
 * wrappers) activate automatically when <ntddk.h> / <wdf.h> are included before
 * this header. Bluetooth drivers that do not link WifiCountry.c may define
 * APPLE_WIFI_COMMON_MAC_ONLY before including this header to omit the country
 * registry helpers.
 */

#include <stddef.h>
#include <stdint.h>

#include "../../common/adt/AppleAdtCore.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum _APPLE_WIFI_MAC_SOURCE {
    APPLE_WIFI_MAC_SRC_NONE = 0,
    APPLE_WIFI_MAC_SRC_REGISTRY = 1,
    APPLE_WIFI_MAC_SRC_LIVE_ADT = 2
} APPLE_WIFI_MAC_SOURCE;

typedef enum _APPLE_WIFI_MAC_RESULT {
    APPLE_WIFI_MAC_OK = 0,
    APPLE_WIFI_MAC_ERR_INVALID_REGISTRY = 1,
    APPLE_WIFI_MAC_ERR_MISSING = 2
} APPLE_WIFI_MAC_RESULT;

/*
 * Detect Broadcom's firmware placeholder BD_ADDR (93:76:00:xx:<id_lo>:<id_hi>
 * in HCI little-endian wire order, or <id_hi>:<id_lo>:xx:00:76:93 in
 * display/network big-endian order).
 */
static __inline int
AppleWifiMacIsBroadcomDummy(const uint8_t Addr[6])
{
    if (Addr == NULL) {
        return 0;
    }
    if (Addr[0] == 0x93u && Addr[1] == 0x76u && Addr[2] == 0x00u) {
        return 1;
    }
    if (Addr[0] == 0x43u && Addr[3] == 0x00u && Addr[4] == 0x76u &&
        Addr[5] == 0x93u) {
        return 1;
    }
    return 0;
}

/*
 * Validate a 6-byte Wi-Fi MAC address in display/network byte order.
 * Rejects NULL, all-zero, broadcast (ff:ff:ff:ff:ff:ff), multicast
 * (byte[0] & 1), and Broadcom dummy placeholder addresses.
 */
static __inline int
AppleWifiMacIsValidUnicast(const uint8_t Mac[6])
{
    if (Mac == NULL) {
        return 0;
    }
    if (!AppleAdtIsValidUnicastMac(Mac)) {
        return 0;
    }
    if (AppleWifiMacIsBroadcomDummy(Mac)) {
        return 0;
    }
    return 1;
}

/*
 * Validate a 6-byte Bluetooth BD_ADDR in display/network byte order (as stored
 * in Apple ADT /arm-io/bluetooth local-mac-address, /chosen
 * mac-address-bluetooth0, and registry BluetoothAddress).
 * Rejects NULL, all-zero, all-FF, multicast (byte[0] & 1), and Broadcom dummy
 * placeholder addresses (93:76:00:... / 43:xx:xx:00:76:93).
 */
static __inline int
AppleWifiBtAddrIsValid(const uint8_t Addr[6])
{
    return AppleWifiMacIsValidUnicast(Addr);
}

/*
 * Derive a deterministic, dual-boot-safe Windows BD_ADDR (display/network byte
 * order) from the factory live-ADT Bluetooth MAC so Windows and macOS do not
 * share the same controller address and invalidate each other's multi-host
 * peripheral link keys (for example AirPods / iCloud pairing).
 *
 * For factory IEEE-assigned OUIs (LAA bit 0x02 clear), set the IEEE 802
 * locally administered bit (Mac[0] |= 0x02). If an ADT entry already carries
 * the LAA bit, flip bit 0 of the last octet so the derived address stays
 * locally administered, unicast, and distinct from macOS.
 */
static __inline void
AppleWifiBtDeriveWindowsAddr(uint8_t Mac[6])
{
    if (Mac == NULL) {
        return;
    }
    if ((Mac[0] & 0x02u) == 0u) {
        Mac[0] |= 0x02u;
    } else {
        Mac[5] ^= 0x01u;
    }
}

/*
 * Reverse a 6-byte address between display/network (big-endian) order and
 * Bluetooth HCI wire (little-endian bdaddr_t) order. Safe when In == Out.
 */
static __inline void
AppleWifiReverseMac6(const uint8_t In[6], uint8_t Out[6])
{
    uint8_t tmp[6];
    unsigned i;

    if (In == NULL || Out == NULL) {
        return;
    }
    for (i = 0u; i < 6u; ++i) {
        tmp[i] = In[5u - i];
    }
    for (i = 0u; i < 6u; ++i) {
        Out[i] = tmp[i];
    }
}

static __inline int
AppleWifiAdtWifiMacCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_ADT_WIFI_MAC_QUERY *q = (APPLE_ADT_WIFI_MAC_QUERY *)userCtx;
    unsigned i;

    if (propSize != 6u || (propRawSize & 0x80000000u) != 0u ||
        !AppleWifiMacIsValidUnicast(propVal)) {
        return 1;
    }

    if (AppleAdtStrEq(propName, 32u, "local-mac-address") &&
        depth >= 2u && AppleAdtIsArmIoNodeName(path[1], pathLen[1])) {
        int isWlanNode = 0;

        if (depth == 2u && AppleAdtStrEq(path[2], pathLen[2], "wlan")) {
            isWlanNode = 1;
        } else if (depth == 4u &&
                   AppleAdtHasPrefix(path[2], pathLen[2], "apcie") &&
                   AppleAdtHasPrefix(path[3], pathLen[3], "pci-bridge") &&
                   (AppleAdtStrEq(path[4], pathLen[4], "centauri-alpha") ||
                    AppleAdtStrEq(path[4], pathLen[4], "wlan"))) {
            isWlanNode = 1;
        }
        if (isWlanNode) {
            for (i = 0u; i < 6u; ++i) {
                q->ArmIoWlanMac[i] = propVal[i];
            }
            q->ArmIoWlanValid = 1;
        }
    } else if (depth == 1u &&
               AppleAdtStrEq(path[1], pathLen[1], "chosen") &&
               AppleAdtStrEq(propName, 32u, "mac-address-wifi0")) {
        for (i = 0u; i < 6u; ++i) {
            q->ChosenWifiMac[i] = propVal[i];
        }
        q->ChosenWifiValid = 1;
    }
    return 1;
}

/*
 * Resolve factory Wi-Fi MAC from an ADT buffer: prefers /arm-io* /wlan or
 * /arm-io* /apcie* /pci-bridge* /{centauri-alpha,wlan} local-mac-address,
 * falls back to /chosen mac-address-wifi0, and validates with
 * AppleWifiMacIsValidUnicast() (so template, multicast, zero, or Broadcom
 * dummy values in a device node still fall back cleanly to /chosen).
 * Zeroes OutMac on failure.
 */
static __inline int
AppleWifiAdtQueryWifiMac(const uint8_t *AdtBuf, uint32_t AdtSize,
                         uint8_t OutMac[6])
{
    APPLE_ADT_WIFI_MAC_QUERY q;
    uint8_t *z = (uint8_t *)&q;
    unsigned i;

    if (OutMac == NULL) {
        return 0;
    }
    for (i = 0u; i < 6u; ++i) {
        OutMac[i] = 0u;
    }
    if (AdtBuf == NULL || AdtSize < 64u) {
        return 0;
    }
    for (size_t k = 0u; k < sizeof(q); ++k) {
        z[k] = 0u;
    }

    (void)AppleAdtWalkProps(AdtBuf, AdtSize, AppleWifiAdtWifiMacCallback, &q);
    if (q.ArmIoWlanValid) {
        for (i = 0u; i < 6u; ++i) {
            OutMac[i] = q.ArmIoWlanMac[i];
        }
        return 1;
    }
    if (q.ChosenWifiValid) {
        for (i = 0u; i < 6u; ++i) {
            OutMac[i] = q.ChosenWifiMac[i];
        }
        return 1;
    }
    return 0;
}

typedef struct _APPLE_WIFI_ADT_BT_MAC_QUERY {
    int ArmIoBtValid;
    uint8_t ArmIoBtMac[6];
    int ChosenBtValid;
    uint8_t ChosenBtMac[6];
} APPLE_WIFI_ADT_BT_MAC_QUERY;

static __inline int
AppleWifiAdtBtMacCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_WIFI_ADT_BT_MAC_QUERY *q = (APPLE_WIFI_ADT_BT_MAC_QUERY *)userCtx;
    uint8_t candidate[6];
    unsigned i;

    if (propSize != 6u || (propRawSize & 0x80000000u) != 0u) {
        return 1;
    }

    if (depth >= 2u && AppleAdtIsArmIoNodeName(path[1], pathLen[1])) {
        int isBtNode = 0;

        if (depth == 2u &&
            (AppleAdtStrEq(path[2], pathLen[2], "bluetooth") ||
             AppleAdtStrEq(path[2], pathLen[2], "bluetooth-pcie") ||
             AppleAdtStrEq(path[2], pathLen[2], "bluetooth0"))) {
            isBtNode = 1;
        } else if (depth == 4u &&
                   AppleAdtHasPrefix(path[2], pathLen[2], "apcie") &&
                   AppleAdtHasPrefix(path[3], pathLen[3], "pci-bridge") &&
                   (AppleAdtStrEq(path[4], pathLen[4], "bluetooth") ||
                    AppleAdtStrEq(path[4], pathLen[4], "bluetooth-pcie") ||
                    AppleAdtStrEq(path[4], pathLen[4], "centauri-beta"))) {
            isBtNode = 1;
        }
        if (isBtNode) {
            if (AppleAdtStrEq(propName, 32u, "local-mac-address")) {
                if (AppleWifiBtAddrIsValid(propVal)) {
                    for (i = 0u; i < 6u; ++i) {
                        q->ArmIoBtMac[i] = propVal[i];
                    }
                    q->ArmIoBtValid = 1;
                }
            } else if (AppleAdtStrEq(propName, 32u, "local-bd-address")) {
                /* DT/ADT local-bd-address is LSB-first; normalize to display/network order. */
                AppleWifiReverseMac6(propVal, candidate);
                if (AppleWifiBtAddrIsValid(candidate)) {
                    for (i = 0u; i < 6u; ++i) {
                        q->ArmIoBtMac[i] = candidate[i];
                    }
                    q->ArmIoBtValid = 1;
                }
            }
        }
    } else if (depth == 1u &&
               AppleAdtStrEq(path[1], pathLen[1], "chosen") &&
               AppleAdtStrEq(propName, 32u, "mac-address-bluetooth0")) {
        if (AppleWifiBtAddrIsValid(propVal)) {
            for (i = 0u; i < 6u; ++i) {
                q->ChosenBtMac[i] = propVal[i];
            }
            q->ChosenBtValid = 1;
        }
    }
    return 1;
}

/*
 * Resolve factory Bluetooth BD_ADDR (display/network byte order) from an ADT
 * buffer: prefers /arm-io/bluetooth local-mac-address, falls back to /chosen
 * mac-address-bluetooth0, rejecting invalid, multicast, and Broadcom dummy
 * addresses. Zeroes OutMac on failure.
 */
static __inline int
AppleWifiAdtQueryBtMac(const uint8_t *AdtBuf, uint32_t AdtSize,
                       uint8_t OutMac[6])
{
    APPLE_WIFI_ADT_BT_MAC_QUERY q;
    uint8_t *z = (uint8_t *)&q;
    unsigned i;

    if (OutMac == NULL) {
        return 0;
    }
    for (i = 0u; i < 6u; ++i) {
        OutMac[i] = 0u;
    }
    if (AdtBuf == NULL || AdtSize < 64u) {
        return 0;
    }
    for (size_t k = 0u; k < sizeof(q); ++k) {
        z[k] = 0u;
    }

    (void)AppleAdtWalkProps(AdtBuf, AdtSize, AppleWifiAdtBtMacCallback, &q);
    if (q.ArmIoBtValid) {
        for (i = 0u; i < 6u; ++i) {
            OutMac[i] = q.ArmIoBtMac[i];
        }
        return 1;
    }
    if (q.ChosenBtValid) {
        for (i = 0u; i < 6u; ++i) {
            OutMac[i] = q.ChosenBtMac[i];
        }
        return 1;
    }
    return 0;
}

/*
 * Unified address resolution policy:
 *   1. Explicit registry override present -> validate and return it verbatim,
 *      or fail closed (APPLE_WIFI_MAC_ERR_INVALID_REGISTRY) if invalid.
 *      (Allows opting back into the exact factory MAC when syncing macOS keys.)
 *   2. Registry override absent -> resolve from live ADT buffer (Wi-Fi keeps
 *      the factory MAC; Bluetooth derives a deterministic dual-boot-safe LAA
 *      BD_ADDR via AppleWifiBtDeriveWindowsAddr so Windows and macOS do not
 *      overwrite each other's peripheral link keys).
 *   3. Neither valid -> fail closed (APPLE_WIFI_MAC_ERR_MISSING), OutMac zeroed.
 */
static __inline APPLE_WIFI_MAC_RESULT
AppleWifiResolveMac(
    int RegPresent,
    const uint8_t *RegBytes,
    size_t RegLength,
    const uint8_t *AdtBuf,
    uint32_t AdtSize,
    int IsBluetooth,
    uint8_t OutMac[6],
    APPLE_WIFI_MAC_SOURCE *SourceOut)
{
    unsigned i;

    if (SourceOut != NULL) {
        *SourceOut = APPLE_WIFI_MAC_SRC_NONE;
    }
    if (OutMac == NULL) {
        return APPLE_WIFI_MAC_ERR_MISSING;
    }
    for (i = 0u; i < 6u; ++i) {
        OutMac[i] = 0u;
    }

    if (RegPresent) {
        int valid = (RegBytes != NULL && RegLength == 6u) &&
                    (IsBluetooth ? AppleWifiBtAddrIsValid(RegBytes)
                                 : AppleWifiMacIsValidUnicast(RegBytes));
        if (!valid) {
            return APPLE_WIFI_MAC_ERR_INVALID_REGISTRY;
        }
        for (i = 0u; i < 6u; ++i) {
            OutMac[i] = RegBytes[i];
        }
        if (SourceOut != NULL) {
            *SourceOut = APPLE_WIFI_MAC_SRC_REGISTRY;
        }
        return APPLE_WIFI_MAC_OK;
    }

    if (IsBluetooth ? AppleWifiAdtQueryBtMac(AdtBuf, AdtSize, OutMac)
                    : AppleWifiAdtQueryWifiMac(AdtBuf, AdtSize, OutMac)) {
        if (IsBluetooth) {
            AppleWifiBtDeriveWindowsAddr(OutMac);
        }
        if (SourceOut != NULL) {
            *SourceOut = APPLE_WIFI_MAC_SRC_LIVE_ADT;
        }
        return APPLE_WIFI_MAC_OK;
    }
    return APPLE_WIFI_MAC_ERR_MISSING;
}

#ifdef __cplusplus
}
#endif

#if defined(_NTDDK_) || defined(_WDMDDK_) || defined(_NTIFS_)

#if defined(_M_ARM64)
#include "../../common/adt/AppleAdtWin.h"
#endif

static __inline BOOLEAN
AppleWifiWinReadLiveAdtWifiMac(UCHAR OutMac[6])
{
    if (OutMac == NULL) {
        return FALSE;
    }
    RtlZeroMemory(OutMac, 6u);
#if defined(_M_ARM64)
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }
    {
        APPLE_ADT_WIN_MAP adt;
        int found;

        if (!AppleAdtWinMapLive(&adt)) {
            return FALSE;
        }
        found = AppleWifiAdtQueryWifiMac(adt.Bytes, adt.Size, OutMac);
        AppleAdtWinUnmap(&adt);
        if (!found) {
            RtlZeroMemory(OutMac, 6u);
            return FALSE;
        }
        return TRUE;
    }
#else
    return FALSE;
#endif
}

static __inline BOOLEAN
AppleWifiWinReadLiveAdtBtMac(UCHAR OutMac[6])
{
    if (OutMac == NULL) {
        return FALSE;
    }
    RtlZeroMemory(OutMac, 6u);
#if defined(_M_ARM64)
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }
    {
        APPLE_ADT_WIN_MAP adt;
        int found;

        if (!AppleAdtWinMapLive(&adt)) {
            return FALSE;
        }
        found = AppleWifiAdtQueryBtMac(adt.Bytes, adt.Size, OutMac);
        AppleAdtWinUnmap(&adt);
        if (!found) {
            RtlZeroMemory(OutMac, 6u);
            return FALSE;
        }
        return TRUE;
    }
#else
    return FALSE;
#endif
}

/*
 * Resolve a device Wi-Fi MAC or Bluetooth BD_ADDR (display/network byte order)
 * at PASSIVE_LEVEL with strict precedence:
 *   1. Explicit REG_BINARY (6 bytes) under Key\ValueName -> validate and return
 *      verbatim, or fail closed with STATUS_INVALID_PARAMETER.
 *   2. Absent (Key == NULL or STATUS_OBJECT_NAME_NOT_FOUND) -> read live Aura
 *      EL2 ADT (/arm-io/wlan or /arm-io/bluetooth, falling back to /chosen).
 *      Wi-Fi keeps the factory MAC; Bluetooth derives a deterministic
 *      dual-boot-safe LAA BD_ADDR via AppleWifiBtDeriveWindowsAddr().
 *   3. Neither valid -> fail closed with STATUS_OBJECT_NAME_NOT_FOUND.
 */
static __inline NTSTATUS
AppleWifiWinResolveDeviceMac(WDFKEY Key, PCUNICODE_STRING ValueName,
                             BOOLEAN IsBluetooth, UCHAR OutMac[6],
                             APPLE_WIFI_MAC_SOURCE *SourceOut)
{
    UCHAR buf[16];
    ULONG actualLen = 0;
    ULONG type = REG_NONE;
    NTSTATUS status;

    if (SourceOut != NULL) {
        *SourceOut = APPLE_WIFI_MAC_SRC_NONE;
    }
    if (OutMac == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(OutMac, 6u);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    if (Key != NULL && ValueName != NULL) {
        RtlZeroMemory(buf, sizeof(buf));
        status = WdfRegistryQueryValue(Key, ValueName, sizeof(buf), buf,
                                       &actualLen, &type);
        if (status != STATUS_OBJECT_NAME_NOT_FOUND) {
            if (!NT_SUCCESS(status) || type != REG_BINARY || actualLen != 6u ||
                !(IsBluetooth ? AppleWifiBtAddrIsValid(buf)
                              : AppleWifiMacIsValidUnicast(buf))) {
                return STATUS_INVALID_PARAMETER;
            }
            RtlCopyMemory(OutMac, buf, 6u);
            if (SourceOut != NULL) {
                *SourceOut = APPLE_WIFI_MAC_SRC_REGISTRY;
            }
            return STATUS_SUCCESS;
        }
    }

    if (IsBluetooth ? AppleWifiWinReadLiveAdtBtMac(OutMac)
                    : AppleWifiWinReadLiveAdtWifiMac(OutMac)) {
        if (IsBluetooth) {
            AppleWifiBtDeriveWindowsAddr(OutMac);
        }
        if (SourceOut != NULL) {
            *SourceOut = APPLE_WIFI_MAC_SRC_LIVE_ADT;
        }
        return STATUS_SUCCESS;
    }

    RtlZeroMemory(OutMac, 6u);
    return STATUS_OBJECT_NAME_NOT_FOUND;
}

#ifndef APPLE_WIFI_COMMON_MAC_ONLY
#include "WifiCountry.h"

static __inline BOOLEAN
AppleWifiWinQueryCountryValue(WDFKEY Key, PCUNICODE_STRING ValueName,
                              char Alpha2Out[2], BOOLEAN *PresentOut)
{
    UCHAR buf[32];
    ULONG actualLen = 0;
    ULONG type = REG_NONE;
    NTSTATUS status;

    if (PresentOut != NULL) {
        *PresentOut = FALSE;
    }
    if (Key == NULL || ValueName == NULL || Alpha2Out == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }

    RtlZeroMemory(buf, sizeof(buf));
    status = WdfRegistryQueryValue(Key, ValueName, sizeof(buf), buf,
                                   &actualLen, &type);
    if (status == STATUS_OBJECT_NAME_NOT_FOUND) {
        return FALSE;
    }
    if (PresentOut != NULL) {
        *PresentOut = TRUE;
    }
    if (!NT_SUCCESS(status)) {
        return FALSE;
    }
    if (type == REG_BINARY) {
        return AppleWifiCountryParseBytes(buf, (size_t)actualLen, Alpha2Out)
                   ? TRUE
                   : FALSE;
    }
    if (type == REG_SZ && (actualLen % sizeof(WCHAR)) == 0u) {
        return AppleWifiCountryParseUtf16((const uint16_t *)buf,
                                          (size_t)(actualLen / sizeof(WCHAR)),
                                          Alpha2Out)
                   ? TRUE
                   : FALSE;
    }
    return FALSE;
}

static __inline BOOLEAN
AppleWifiWinReadSystemCountry(char Alpha2Out[2],
                              enum apple_wifi_country_source *SourceOut)
{
    DECLARE_CONST_UNICODE_STRING(
        geoKeyPath,
        L"\\Registry\\User\\.DEFAULT\\Control Panel\\International\\Geo");
    DECLARE_CONST_UNICODE_STRING(
        intlKeyPath,
        L"\\Registry\\User\\.DEFAULT\\Control Panel\\International");
    DECLARE_CONST_UNICODE_STRING(nameVal, L"Name");
    DECLARE_CONST_UNICODE_STRING(nationVal, L"Nation");
    DECLARE_CONST_UNICODE_STRING(localeVal, L"LocaleName");
    WDFKEY key = NULL;
    UCHAR buf[64];
    ULONG actualLen = 0;
    ULONG type = REG_NONE;

    if (SourceOut != NULL) {
        *SourceOut = APPLE_WIFI_COUNTRY_SRC_NONE;
    }
    if (Alpha2Out == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }

    if (NT_SUCCESS(WdfRegistryOpenKey(NULL, &geoKeyPath, KEY_READ,
                                      WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        /* Windows 10 1803+ / Windows 11 stores direct ISO-3166 alpha-2 in
         * Geo\Name (e.g. "DE", "JP", "GB", "US"). */
        if (AppleWifiWinQueryCountryValue(key, &nameVal, Alpha2Out, NULL)) {
            WdfRegistryClose(key);
            if (SourceOut != NULL) {
                *SourceOut = APPLE_WIFI_COUNTRY_SRC_WINDOWS_GEO;
            }
            return TRUE;
        }
        /* Fallback to numeric Windows GEOID in Geo\Nation (REG_SZ or DWORD). */
        RtlZeroMemory(buf, sizeof(buf));
        actualLen = 0;
        type = REG_NONE;
        if (NT_SUCCESS(WdfRegistryQueryValue(key, &nationVal, sizeof(buf), buf,
                                             &actualLen, &type))) {
            int ok = 0;
            if (type == REG_SZ && (actualLen % sizeof(WCHAR)) == 0u) {
                ok = AppleWifiCountryParseWindowsNationUtf16(
                    (const uint16_t *)buf, (size_t)(actualLen / sizeof(WCHAR)),
                    Alpha2Out);
            } else if (type == REG_DWORD && actualLen == sizeof(ULONG)) {
                ULONG geoId = 0;
                RtlCopyMemory(&geoId, buf, sizeof(geoId));
                ok = AppleWifiCountryFromWindowsGeoId((uint32_t)geoId,
                                                      Alpha2Out);
            }
            if (ok) {
                WdfRegistryClose(key);
                if (SourceOut != NULL) {
                    *SourceOut = APPLE_WIFI_COUNTRY_SRC_WINDOWS_GEO;
                }
                return TRUE;
            }
        }
        WdfRegistryClose(key);
        key = NULL;
    }

    /* Final OS fallback: BCP-47 region subtag from .DEFAULT LocaleName
     * (e.g. "de-DE" -> "DE", "zh-Hans-CN" -> "CN"). */
    if (NT_SUCCESS(WdfRegistryOpenKey(NULL, &intlKeyPath, KEY_READ,
                                      WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        RtlZeroMemory(buf, sizeof(buf));
        actualLen = 0;
        type = REG_NONE;
        if (NT_SUCCESS(WdfRegistryQueryValue(key, &localeVal, sizeof(buf), buf,
                                             &actualLen, &type)) &&
            type == REG_SZ && (actualLen % sizeof(WCHAR)) == 0u &&
            AppleWifiCountryFromLocaleNameUtf16(
                (const uint16_t *)buf, (size_t)(actualLen / sizeof(WCHAR)),
                Alpha2Out)) {
            WdfRegistryClose(key);
            if (SourceOut != NULL) {
                *SourceOut = APPLE_WIFI_COUNTRY_SRC_WINDOWS_LOCALE;
            }
            return TRUE;
        }
        WdfRegistryClose(key);
    }

    return FALSE;
}
#endif /* !APPLE_WIFI_COMMON_MAC_ONLY */

#endif /* _NTDDK_ || _WDMDDK_ || _NTIFS_ */

#endif /* APPLE_WIFI_COUNTRY_WIN_H */
