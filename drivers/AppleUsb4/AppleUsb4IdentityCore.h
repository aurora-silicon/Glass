/* SPDX-License-Identifier: MIT */
#ifndef AURORA_APPLE_USB4_IDENTITY_CORE_H
#define AURORA_APPLE_USB4_IDENTITY_CORE_H

/*
 * Portable, WDK-free per-machine USB4 / ThunderboltIP identity derivation.
 *
 * Derives a deterministic, non-colliding XDomain LocalDomainUuid and
 * locally-administered unicast per-port Ethernet MAC address from live ADT
 * machine identity (root /chosen serial-number, /chosen unique-chip-id / ecid,
 * root mlb-serial-number, and /chosen mac-address-wifi0), preventing Mac-to-Mac
 * XDomain UUID and MAC collisions when two Aurora Windows Macs are connected
 * over USB4 / Thunderbolt.
 */

#include <stddef.h>
#include <stdint.h>

#include "../../common/adt/AppleAdtCore.h"

#define APPLE_USB4_IDENTITY_SERIAL_MAX 64u
#define APPLE_USB4_IDENTITY_ECID_MAX   16u

typedef struct _APPLE_USB4_IDENTITY {
    uint8_t  Serial[APPLE_USB4_IDENTITY_SERIAL_MAX];
    uint32_t SerialLen;
    uint8_t  Ecid[APPLE_USB4_IDENTITY_ECID_MAX];
    uint32_t EcidLen;
    uint8_t  MlbSerial[APPLE_USB4_IDENTITY_SERIAL_MAX];
    uint32_t MlbSerialLen;
    uint8_t  WifiMac[6];
    uint8_t  WifiMacValid;
    uint32_t ChipId;
    uint32_t BoardId;
} APPLE_USB4_IDENTITY;

static __inline uint32_t
AppleUsb4IdentityCopyTrimmedString(const uint8_t *src, uint32_t srcLen,
                                   uint8_t *dst, uint32_t dstCap)
{
    uint32_t len = 0u;

    if (src == NULL || dst == NULL || dstCap == 0u)
        return 0u;
    while (len < srcLen && len < dstCap && src[len] != 0u) {
        dst[len] = src[len];
        len++;
    }
    return len;
}

static __inline int
AppleUsb4IdentityBytesNonZero(const uint8_t *buf, uint32_t len)
{
    uint8_t acc = 0u;
    for (uint32_t i = 0u; i < len; ++i)
        acc |= buf[i];
    return acc != 0u ? 1 : 0;
}

static __inline int
AppleUsb4AdtIdentityCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_USB4_IDENTITY *id = (APPLE_USB4_IDENTITY *)userCtx;
    (void)propRawSize;

    if (id == NULL || propVal == NULL || propSize == 0u)
        return 1;

    if (depth == 0u) {
        if (AppleAdtStrEq(propName, 32u, "serial-number") && id->SerialLen == 0u) {
            id->SerialLen = AppleUsb4IdentityCopyTrimmedString(
                propVal, propSize, id->Serial, APPLE_USB4_IDENTITY_SERIAL_MAX);
        } else if (AppleAdtStrEq(propName, 32u, "mlb-serial-number") && id->MlbSerialLen == 0u) {
            id->MlbSerialLen = AppleUsb4IdentityCopyTrimmedString(
                propVal, propSize, id->MlbSerial, APPLE_USB4_IDENTITY_SERIAL_MAX);
        } else if ((AppleAdtStrEq(propName, 32u, "unique-chip-id") ||
                    AppleAdtStrEq(propName, 32u, "ecid")) &&
                   id->EcidLen == 0u && propSize >= 4u && propSize <= APPLE_USB4_IDENTITY_ECID_MAX &&
                   AppleUsb4IdentityBytesNonZero(propVal, propSize)) {
            for (uint32_t i = 0u; i < propSize; ++i)
                id->Ecid[i] = propVal[i];
            id->EcidLen = propSize;
        }
        return 1;
    }

    if (depth == 1u && AppleAdtStrEq(path[1], pathLen[1], "chosen")) {
        if (AppleAdtStrEq(propName, 32u, "serial-number") && id->SerialLen == 0u) {
            id->SerialLen = AppleUsb4IdentityCopyTrimmedString(
                propVal, propSize, id->Serial, APPLE_USB4_IDENTITY_SERIAL_MAX);
        } else if ((AppleAdtStrEq(propName, 32u, "unique-chip-id") ||
                    AppleAdtStrEq(propName, 32u, "ecid")) &&
                   id->EcidLen == 0u && propSize >= 4u && propSize <= APPLE_USB4_IDENTITY_ECID_MAX &&
                   AppleUsb4IdentityBytesNonZero(propVal, propSize)) {
            for (uint32_t i = 0u; i < propSize; ++i)
                id->Ecid[i] = propVal[i];
            id->EcidLen = propSize;
        } else if (AppleAdtStrEq(propName, 32u, "chip-id") && propSize >= 4u && id->ChipId == 0u) {
            id->ChipId = AppleAdtRd32(propVal);
        } else if (AppleAdtStrEq(propName, 32u, "board-id") && propSize >= 4u && id->BoardId == 0u) {
            id->BoardId = AppleAdtRd32(propVal);
        } else if (AppleAdtStrEq(propName, 32u, "mac-address-wifi0") &&
                   propSize == 6u && !id->WifiMacValid &&
                   AppleUsb4IdentityBytesNonZero(propVal, 6u)) {
            for (uint32_t i = 0u; i < 6u; ++i)
                id->WifiMac[i] = propVal[i];
            id->WifiMacValid = 1u;
        }
    }
    return 1;
}

static __inline int
AppleUsb4QueryAdtIdentity(const uint8_t *adtBytes, uint32_t adtSize,
                          APPLE_USB4_IDENTITY *out)
{
    uint8_t *raw;

    if (out == NULL)
        return 0;
    raw = (uint8_t *)out;
    for (size_t i = 0u; i < sizeof(*out); ++i)
        raw[i] = 0u;
    if (adtBytes == NULL || adtSize < 64u)
        return 0;

    (void)AppleAdtWalkProps(adtBytes, adtSize, AppleUsb4AdtIdentityCallback, out);
    return (out->SerialLen != 0u || out->EcidLen != 0u ||
            out->MlbSerialLen != 0u || out->WifiMacValid != 0u) ? 1 : 0;
}

/* SplitMix64 finalizer for strong full-width avalanche across all 64 bits. */
static __inline uint64_t
AppleUsb4Mix64(uint64_t x)
{
    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    x ^= x >> 31;
    return x;
}

typedef struct _APPLE_USB4_HASH128 {
    uint64_t lo;
    uint64_t hi;
} APPLE_USB4_HASH128;

static __inline void
AppleUsb4HashInit(APPLE_USB4_HASH128 *h, uint64_t domainTag)
{
    h->lo = UINT64_C(0xcbf29ce484222325) ^ AppleUsb4Mix64(domainTag);
    h->hi = UINT64_C(0x84222325cbf29ce4) ^ AppleUsb4Mix64(domainTag ^ UINT64_C(0x9e3779b97f4a7c15));
}

static __inline void
AppleUsb4HashFeed(APPLE_USB4_HASH128 *h, uint8_t fieldTag,
                  const uint8_t *data, uint32_t len)
{
    /* Length- and tag-framed absorption prevents concatenation/suffix collisions. */
    h->lo = AppleUsb4Mix64(h->lo ^ ((uint64_t)fieldTag << 56) ^ (uint64_t)len);
    h->hi = AppleUsb4Mix64(h->hi ^ ((uint64_t)len << 32) ^ (uint64_t)fieldTag);
    for (uint32_t i = 0u; i < len; ++i) {
        uint64_t b = (uint64_t)data[i];
        h->lo = (h->lo ^ b) * UINT64_C(0x100000001b3);
        h->hi = (h->hi ^ (b + (uint64_t)i * 17u)) * UINT64_C(0x100000001b3);
        if ((i & 7u) == 7u) {
            uint64_t cross = AppleUsb4Mix64(h->lo ^ h->hi);
            h->lo ^= cross;
            h->hi ^= AppleUsb4Mix64(cross + UINT64_C(0x9e3779b97f4a7c15));
        }
    }
    h->lo = AppleUsb4Mix64(h->lo ^ h->hi);
    h->hi = AppleUsb4Mix64(h->hi ^ (h->lo + UINT64_C(0x517cc1b727220a95)));
}

static __inline void
AppleUsb4HashFeedU32(APPLE_USB4_HASH128 *h, uint8_t fieldTag, uint32_t val)
{
    uint8_t b[4];
    b[0] = (uint8_t)(val & 0xFFu);
    b[1] = (uint8_t)((val >> 8) & 0xFFu);
    b[2] = (uint8_t)((val >> 16) & 0xFFu);
    b[3] = (uint8_t)((val >> 24) & 0xFFu);
    AppleUsb4HashFeed(h, fieldTag, b, 4u);
}

static __inline int
AppleUsb4IdentityHasMachineEntropy(const APPLE_USB4_IDENTITY *id)
{
    if (id == NULL)
        return 0;
    return (id->SerialLen != 0u || id->EcidLen != 0u ||
            id->MlbSerialLen != 0u || id->WifiMacValid != 0u) ? 1 : 0;
}

static __inline void
AppleUsb4HashFeedIdentity(APPLE_USB4_HASH128 *h,
                          const APPLE_USB4_IDENTITY *id,
                          uint32_t fallbackChipId,
                          uint32_t fallbackBoardId)
{
    uint32_t chipId = fallbackChipId;
    uint32_t boardId = fallbackBoardId;

    if (id != NULL) {
        if (id->SerialLen != 0u)
            AppleUsb4HashFeed(h, 0x01u, id->Serial, id->SerialLen);
        if (id->EcidLen != 0u)
            AppleUsb4HashFeed(h, 0x02u, id->Ecid, id->EcidLen);
        if (id->MlbSerialLen != 0u)
            AppleUsb4HashFeed(h, 0x03u, id->MlbSerial, id->MlbSerialLen);
        if (id->WifiMacValid != 0u)
            AppleUsb4HashFeed(h, 0x04u, id->WifiMac, 6u);
        if (id->ChipId != 0u)
            chipId = id->ChipId;
        if (id->BoardId != 0u)
            boardId = id->BoardId;
    }
    AppleUsb4HashFeedU32(h, 0x10u, chipId);
    AppleUsb4HashFeedU32(h, 0x11u, boardId);
}

/*
 * Derive a deterministic per-machine XDomain LocalDomainUuid (4 x u32 words).
 *
 * Preserves 0xF8 in both MSB and LSB of word 0 so macOS/Linux XDomain peers
 * continue to drive dual-lane bonding, while retaining 112 bits of per-machine
 * entropy across words 0..3 so two Aurora Windows Macs never collide.
 */
static __inline void
AppleUsb4DeriveDomainUuid(const APPLE_USB4_IDENTITY *id,
                          uint32_t fallbackChipId,
                          uint32_t fallbackBoardId,
                          uint32_t outUuid[4])
{
    APPLE_USB4_HASH128 h;
    uint32_t w0;

    if (outUuid == NULL)
        return;

    AppleUsb4HashInit(&h, UINT64_C(0x4155524155534234)); /* "AURAUSB4" */
    AppleUsb4HashFeedIdentity(&h, id, fallbackChipId, fallbackBoardId);

    w0 = (uint32_t)(h.lo & UINT64_C(0xFFFFFFFF));
    outUuid[0] = (w0 & UINT32_C(0x00FFFF00)) | UINT32_C(0xF80000F8);
    outUuid[1] = (uint32_t)(h.lo >> 32);
    outUuid[2] = (uint32_t)(h.hi & UINT64_C(0xFFFFFFFF));
    outUuid[3] = (uint32_t)(h.hi >> 32);
    if ((outUuid[1] | outUuid[2] | outUuid[3]) == 0u)
        outUuid[3] = UINT32_C(0x41555241);
}

/*
 * Derive a deterministic, locally-administered, unicast per-machine + per-port
 * Ethernet MAC address (6 bytes).
 *
 * When neither ADT machine identity nor ChipId/BoardId is available (e.g.
 * pre-bind AppleUsb4Net on a non-ADT test host), falls back to a generic
 * locally-administered Aurora MAC (02:41:55:52:41:<port>) with no SoC-specific
 * artifact.
 */
static __inline void
AppleUsb4DerivePortMac(const APPLE_USB4_IDENTITY *id,
                       uint32_t fallbackChipId,
                       uint32_t fallbackBoardId,
                       uint32_t portIndex,
                       uint8_t outMac[6])
{
    APPLE_USB4_HASH128 h;
    uint64_t digest;

    if (outMac == NULL)
        return;

    if (!AppleUsb4IdentityHasMachineEntropy(id) &&
        fallbackChipId == 0u && fallbackBoardId == 0u) {
        outMac[0] = 0x02u; /* Locally administered, unicast */
        outMac[1] = 0x41u; /* 'A' */
        outMac[2] = 0x55u; /* 'U' */
        outMac[3] = 0x52u; /* 'R' */
        outMac[4] = 0x41u; /* 'A' */
        outMac[5] = (uint8_t)(portIndex & 0xFFu);
        return;
    }

    AppleUsb4HashInit(&h, UINT64_C(0x415552414D414331)); /* "AURAMAC1" */
    AppleUsb4HashFeedIdentity(&h, id, fallbackChipId, fallbackBoardId);
    AppleUsb4HashFeedU32(&h, 0x20u, portIndex);
    digest = AppleUsb4Mix64(h.lo ^ h.hi);

    outMac[0] = (uint8_t)(((uint8_t)(digest & 0xFFu) & 0xFCu) | 0x02u);
    outMac[1] = (uint8_t)((digest >> 8) & 0xFFu);
    outMac[2] = (uint8_t)((digest >> 16) & 0xFFu);
    outMac[3] = (uint8_t)((digest >> 24) & 0xFFu);
    outMac[4] = (uint8_t)((digest >> 32) & 0xFFu);
    outMac[5] = (uint8_t)((digest >> 40) & 0xFFu);
}

#endif /* AURORA_APPLE_USB4_IDENTITY_CORE_H */
