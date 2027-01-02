/* SPDX-License-Identifier: MIT */
/*
 * AppleAdtCore.h - Shared, zero-allocation Apple Device Tree (ADT) reader.
 *
 * Parses the live iBoot ADT mapped by Aura EL2 (ADT_EL2_42_BIT = 0x5300000000)
 * to discover the running Apple Silicon SoC chip ID, coprocessor firmware
 * segment-ranges (__TEXT, __DATA), DAPF windows, sensor calibration blobs,
 * and factory wireless addresses without hardcoding per-board parsers.
 */
#ifndef APPLE_ADT_CORE_H_
#define APPLE_ADT_CORE_H_

#include <stdint.h>
#include <stddef.h>

#define APPLE_ADT_AURA_EL2_PA_36BIT  0xF30000000ULL
#define APPLE_ADT_AURA_EL2_PA_42BIT  0x5300000000ULL
#define APPLE_ADT_AURA_EL2_PA        APPLE_ADT_AURA_EL2_PA_42BIT
#define APPLE_ADT_PROBE_BYTES        0x40000u /* 256 KiB safe probe prefix (fits 384 KiB M1 ADT) */

/*
 * Aura EL2 dynamic ADT window discovery ABI (AURAFBCT ops 3 and 4, matching
 * aura/src/hv/windows/hv.h). Drivers query HV_AURA_CAP_ADT_INFO (BIT(6)) via
 * op 3 and, when advertised, retrieve exact {adt_pa, adt_size, adt_window_size}
 * via op 4 so Windows maps the true live ADT without guessing by ChipId.
 */
#define APPLE_ADT_AURAFBCT_MAGIC      UINT64_C(0x4155524146424354) /* "AURAFBCT" */
#define APPLE_ADT_AURAFBCT_QUERY_CAPS UINT64_C(3)
#define APPLE_ADT_AURAFBCT_QUERY_ADT  UINT64_C(4)
#define APPLE_ADT_AURA_CAP_VALID      (UINT64_C(1) << 63)
#define APPLE_ADT_AURA_CAP_RESERVED   UINT64_C(0x7FFFFFFF00000000)
#ifndef HV_AURA_CAP_ADT_INFO
#define HV_AURA_CAP_ADT_INFO          (1ULL << 6)
#endif
#define APPLE_ADT_QUERY_MIN_PA        UINT64_C(0x10000000)
#define APPLE_ADT_QUERY_MIN_BYTES     0x4000u   /* 16 KiB minimum aligned ADT */
#define APPLE_ADT_QUERY_MAX_BYTES     0x200000u /* 2 MiB ceiling (matches Aura hv_hib_layout) */

/*
 * Select the live Aura EL2 ADT physical alias from ID_AA64MMFR0_EL1.PARange
 * (bits [3:0]): 36-bit PA SoCs (PARange <= 1: T8103 M1, T8112 M2) use
 * ADT_EL2_36_BIT (0xF30000000); 40/42/48-bit SoCs (M1 Pro/Max+, M2 Pro/Max+,
 * M3/M4/M5/M6) use ADT_EL2_42_BIT (0x5300000000).
 */
static __inline uint64_t
AppleAdtAuraEl2PaFromMmfr0(uint64_t mmfr0)
{
    return ((mmfr0 & 0xFu) <= 1u) ? APPLE_ADT_AURA_EL2_PA_36BIT
                                  : APPLE_ADT_AURA_EL2_PA_42BIT;
}

static __inline uint64_t
AppleAdtPaLimitFromMmfr0(uint64_t mmfr0)
{
    switch ((uint32_t)(mmfr0 & 0xFu)) {
    case 0u:
        return UINT64_C(1) << 32;
    case 1u:
        return UINT64_C(1) << 36;
    case 2u:
        return UINT64_C(1) << 40;
    case 3u:
        return UINT64_C(1) << 42;
    case 4u:
        return UINT64_C(1) << 44;
    case 5u:
        return UINT64_C(1) << 48;
    default:
        return UINT64_C(1) << 52;
    }
}

static __inline int
AppleAdtAuraCapsHaveAdtInfo(uint64_t auraCaps)
{
    return (auraCaps & APPLE_ADT_AURA_CAP_VALID) != 0ULL &&
           (auraCaps & APPLE_ADT_AURA_CAP_RESERVED) == 0ULL &&
           (auraCaps & (uint64_t)HV_AURA_CAP_ADT_INFO) != 0ULL;
}

/*
 * Validate the 4-register response of AURAFBCT op 4 (HV_FB_SHADOW_CTL_QUERY_ADT):
 *   x0 = HV_AURA_CAP_VALID | 1 (mapped) or HV_AURA_CAP_VALID (unmapped)
 *   x1 = guest IPA / EL2 alias base (16 KiB aligned, within PARange)
 *   x2 = aligned live ADT byte size (16 KiB aligned, [16 KiB, 2 MiB])
 *   x3 = total truthfully backed window size (>= x2, 16 KiB aligned, <= 2 MiB)
 *
 * Returns 1 and populates *outPa / *outSize (exact backed ADT size x2) on a
 * valid mapped response; returns 0 (caller falls back) on unmapped, SMCCC -1,
 * or malformed values.
 */
static __inline int
AppleAdtValidateAuraQueryResult(
    uint64_t x0,
    uint64_t x1,
    uint64_t x2,
    uint64_t x3,
    uint64_t mmfr0,
    uint64_t *outPa,
    uint32_t *outSize)
{
    uint64_t paLimit;

    if (outPa == NULL || outSize == NULL)
        return 0;
    *outPa = 0ULL;
    *outSize = 0u;

    if ((x0 & APPLE_ADT_AURA_CAP_VALID) == 0ULL ||
        (x0 & APPLE_ADT_AURA_CAP_RESERVED) != 0ULL ||
        (x0 & 1ULL) == 0ULL)
        return 0;

    if (x1 < APPLE_ADT_QUERY_MIN_PA || (x1 & 0x3FFFULL) != 0ULL)
        return 0;
    if (x2 < (uint64_t)APPLE_ADT_QUERY_MIN_BYTES ||
        x2 > (uint64_t)APPLE_ADT_QUERY_MAX_BYTES ||
        (x2 & 0x3FFFULL) != 0ULL)
        return 0;
    if (x3 < x2 ||
        x3 > (uint64_t)APPLE_ADT_QUERY_MAX_BYTES ||
        (x3 & 0x3FFFULL) != 0ULL)
        return 0;

    paLimit = AppleAdtPaLimitFromMmfr0(mmfr0);
    if (x1 >= paLimit || x3 > paLimit - x1)
        return 0;

    *outPa = x1;
    *outSize = (uint32_t)x2;
    return 1;
}
#define APPLE_ADT_MAP_BYTES_M1       0x60000u /* 384 KiB (M1 / T8103) */
#define APPLE_ADT_MAP_BYTES_DEFAULT  0x7C000u /* 496 KiB (compact SoCs) */
#define APPLE_ADT_MAP_BYTES_LARGE    0xB0000u /* 704 KiB (Max/Pro & M4/M5 SoCs; J616c/T6041 = 0x9c4c0 / 0xA0000) */
#define APPLE_ADT_MAP_BYTES_EL2_MAX  0xB8000u /* 736 KiB (Aura ADT_EL2_WINDOW_SIZE ceiling) */
#define APPLE_ADT_MAP_BYTES_T6050    APPLE_ADT_MAP_BYTES_EL2_MAX /* 736 KiB (T6050/T6051 M5 Pro/Max) */
#define APPLE_ADT_MAP_BYTES_ULTRA    APPLE_ADT_MAP_BYTES_EL2_MAX /* 736 KiB (dual-die Ultra SoCs) */
#define APPLE_ADT_MAX_DAPF_RANGES    16u
#define APPLE_ADT_MAX_DEPTH          16u

typedef struct _APPLE_ADT_SEG {
    uint64_t Phys;
    uint64_t Iova;
    uint64_t Remap;
    uint32_t Size;
    uint32_t Flags;
} APPLE_ADT_SEG;

typedef struct _APPLE_ADT_DAPF_RANGE {
    uint64_t Start;
    uint64_t End;
    uint32_t R20;
    uint32_t R0;
    uint32_t R4;
    uint32_t Reserved;
} APPLE_ADT_DAPF_RANGE;

typedef struct _APPLE_ADT_INFO {
    uint32_t Valid;
    uint64_t AdtPhys;

    uint32_t AneFound;
    APPLE_ADT_SEG AneText;
    APPLE_ADT_SEG AneData;
    uint32_t AneType;

    uint32_t IspFound;
    APPLE_ADT_SEG IspText;
    APPLE_ADT_SEG IspData;
    uint32_t IspPlatformId;

    uint32_t AveFound;
    APPLE_ADT_SEG AveText;
    APPLE_ADT_SEG AveData;

    uint32_t AneDapfCount;
    APPLE_ADT_DAPF_RANGE AneDapf[APPLE_ADT_MAX_DAPF_RANGES];

    uint32_t IspDapfCount;
    APPLE_ADT_DAPF_RANGE IspDapf[APPLE_ADT_MAX_DAPF_RANGES];

    uint32_t BtMacValid;
    uint8_t BtMac[6];
    uint8_t WifiMacValid;
    uint8_t Pad0;
    uint8_t WifiMac[6];
    uint8_t Pad1[2];

    char TargetType[16];
} APPLE_ADT_INFO;

static __inline uint32_t
AppleAdtRd32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static __inline uint64_t
AppleAdtRd64(const uint8_t *p)
{
    return (uint64_t)AppleAdtRd32(p) | ((uint64_t)AppleAdtRd32(p + 4) << 32);
}

static __inline int
AppleAdtStrEq(const char *a, size_t maxA, const char *b)
{
    size_t i = 0;
    for (; i < maxA && b[i] != '\0'; ++i) {
        if (a[i] != b[i])
            return 0;
    }
    if (b[i] != '\0')
        return 0;
    return (i == maxA) || (a[i] == '\0');
}

static __inline int
AppleAdtHasPrefix(const char *s, uint32_t maxLen, const char *prefix)
{
    uint32_t i = 0u;
    if (!s || !prefix)
        return 0;
    while (prefix[i] != '\0') {
        if (i >= maxLen || s[i] != prefix[i])
            return 0;
        ++i;
    }
    return 1;
}

/*
 * Check whether an ADT string-list property (NUL-delimited tokens, optionally
 * without a trailing NUL on the final token) contains an exact token equal to
 * needle.
 */
static __inline int
AppleAdtCompatListContains(const uint8_t *value, uint32_t size, const char *needle)
{
    uint32_t start = 0u;
    if (!value || size == 0u || !needle || needle[0] == '\0')
        return 0;
    for (uint32_t end = 0u; ; ++end) {
        if (end == size || value[end] == 0u) {
            if (end > start &&
                AppleAdtStrEq((const char *)value + start, end - start, needle))
                return 1;
            if (end == size)
                break;
            start = end + 1u;
        }
    }
    return 0;
}

/*
 * Check whether an ADT string-list property (NUL-delimited tokens, optionally
 * without a trailing NUL on the final token) contains any token starting with
 * prefix.
 */
static __inline int
AppleAdtCompatListHasPrefix(const uint8_t *value, uint32_t size, const char *prefix)
{
    uint32_t start = 0u;
    if (!value || size == 0u || !prefix || prefix[0] == '\0')
        return 0;
    for (uint32_t end = 0u; ; ++end) {
        if (end == size || value[end] == 0u) {
            if (end > start &&
                AppleAdtHasPrefix((const char *)value + start, end - start, prefix))
                return 1;
            if (end == size)
                break;
            start = end + 1u;
        }
    }
    return 0;
}

static __inline int
AppleAdtMatchIndexedNode(const char *nodeName, uint32_t nodeLen,
                         const char *prefix, uint32_t maxIndex, uint32_t *outIdx)
{
    uint32_t pLen = 0u;
    uint32_t idx = 0u;
    if (!nodeName || !prefix || !outIdx)
        return 0;
    while (prefix[pLen] != '\0') {
        if (pLen >= nodeLen || nodeName[pLen] != prefix[pLen])
            return 0;
        ++pLen;
    }
    if (pLen >= nodeLen || nodeName[pLen] < '0' || nodeName[pLen] > '9')
        return 0;
    for (uint32_t i = pLen; i < nodeLen && nodeName[i] != '\0'; ++i) {
        if (nodeName[i] < '0' || nodeName[i] > '9')
            return 0;
        idx = idx * 10u + (uint32_t)(nodeName[i] - '0');
        if (idx >= maxIndex)
            return 0;
    }
    *outIdx = idx;
    return 1;
}

static __inline uint32_t
AppleAdtMapBytesForChip(uint32_t chipId)
{
    switch (chipId) {
    case 0x8103u:
        return APPLE_ADT_MAP_BYTES_M1;
    case 0x6000u:
    case 0x6001u:
    case 0x8112u:
    case 0x6020u:
    case 0x6021u:
    case 0x8122u:
    case 0x8140u:
        return APPLE_ADT_MAP_BYTES_DEFAULT;
    case 0x6030u:
    case 0x6031u:
    case 0x6034u:
    case 0x6040u:
    case 0x6041u:
    case 0x8132u:
    case 0x8142u:
        return APPLE_ADT_MAP_BYTES_LARGE;
    case 0x6002u:
    case 0x6022u:
    case 0x6032u:
    case 0x6050u:
    case 0x6051u:
    case 0x6052u:
    case 0x8152u:
        return APPLE_ADT_MAP_BYTES_EL2_MAX;
    default:
        return APPLE_ADT_MAP_BYTES_DEFAULT;
    }
}

static __inline void
AppleAdtParseSegRanges(const uint8_t *val, uint32_t len,
                       uint32_t *outFound, APPLE_ADT_SEG *outText, APPLE_ADT_SEG *outData)
{
    if (len < 64u || (len % 32u) != 0u)
        return;
    /* Record 0 = __TEXT, Record 1 = __DATA */
    outText->Phys  = AppleAdtRd64(val + 0);
    outText->Iova  = AppleAdtRd64(val + 8);
    outText->Remap = AppleAdtRd64(val + 16);
    outText->Size  = AppleAdtRd32(val + 24);
    outText->Flags = AppleAdtRd32(val + 28);

    outData->Phys  = AppleAdtRd64(val + 32);
    outData->Iova  = AppleAdtRd64(val + 40);
    outData->Remap = AppleAdtRd64(val + 48);
    outData->Size  = AppleAdtRd32(val + 56);
    outData->Flags = AppleAdtRd32(val + 60);

    if (outText->Phys != 0ULL && outText->Size != 0u &&
        outData->Phys != 0ULL && outData->Size != 0u) {
        *outFound = 1u;
    }
}

static __inline void
AppleAdtParseDapf(const uint8_t *val, uint32_t len,
                  uint32_t *outCount, APPLE_ADT_DAPF_RANGE *outRanges)
{
    /* Each ADT dapf-instance-0 record is 52 bytes (0x34):
     *   +0x00 u64 start, +0x08 u64 end, +0x10 u32 r20, ... */
    if (len == 0u || (len % 52u) != 0u)
        return;
    uint32_t n = len / 52u;
    if (n > APPLE_ADT_MAX_DAPF_RANGES)
        n = APPLE_ADT_MAX_DAPF_RANGES;
    for (uint32_t i = 0; i < n; ++i) {
        const uint8_t *r = val + i * 52u;
        outRanges[i].Start = AppleAdtRd64(r + 0);
        outRanges[i].End   = AppleAdtRd64(r + 8);
        outRanges[i].R20   = AppleAdtRd32(r + 16);
        outRanges[i].R4    = AppleAdtRd32(r + 24);
        outRanges[i].R0    = ((uint32_t)r[49] << 4) | (uint32_t)r[50];
        outRanges[i].Reserved = 0u;
    }
    *outCount = n;
}

/*
 * Generic zero-allocation ADT property visitor callback.
 * Return non-zero to continue walking, 0 to stop early.
 */
typedef int (*APPLE_ADT_PROP_CALLBACK)(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx);

/*
 * Iterative zero-allocation, zero-recursion ADT property walker.
 * Uses a bounded fixed-depth stack (APPLE_ADT_MAX_DEPTH) so kernel drivers
 * satisfy strict non-recursive stack-depth verification.
 */
static __inline int
AppleAdtWalkProps(const uint8_t *buf, uint32_t size, APPLE_ADT_PROP_CALLBACK cb, void *userCtx)
{
    const char *path[APPLE_ADT_MAX_DEPTH];
    uint32_t pathLen[APPLE_ADT_MAX_DEPTH];
    uint32_t remChildren[APPLE_ADT_MAX_DEPTH];
    uint32_t pos = 0u;
    uint32_t depth = 0u;

    if (!buf || size < 8u || !cb)
        return 0;

    for (;;) {
        if (depth >= APPLE_ADT_MAX_DEPTH || pos > size || size - pos < 8u)
            return 0;

        uint32_t nProps = AppleAdtRd32(buf + pos);
        uint32_t nChildren = AppleAdtRd32(buf + pos + 4u);
        pos += 8u;

        if (nProps > 512u || nChildren > 512u)
            return 0;

        uint32_t propsStart = pos;
        const char *nodeName = "";
        uint32_t nodeNameLen = 0u;
        uint32_t cursor = propsStart;

        for (uint32_t i = 0u; i < nProps; ++i) {
            if (size - cursor < 36u)
                return 0;
            const char *pName = (const char *)(buf + cursor);
            uint32_t pSize = AppleAdtRd32(buf + cursor + 32u) & 0x7fffffffu;
            uint32_t pAligned = (pSize + 3u) & ~3u;
            if (pAligned > size - (cursor + 36u))
                return 0;
            if (AppleAdtStrEq(pName, 32u, "name")) {
                nodeName = (const char *)(buf + cursor + 36u);
                nodeNameLen = pSize;
            }
            cursor += 36u + pAligned;
        }

        if (depth == 0u && !AppleAdtStrEq(nodeName, nodeNameLen, "device-tree"))
            return 0;

        path[depth] = nodeName;
        pathLen[depth] = nodeNameLen;

        uint32_t c2 = propsStart;
        for (uint32_t i = 0u; i < nProps; ++i) {
            const char *pName = (const char *)(buf + c2);
            uint32_t rawSize = AppleAdtRd32(buf + c2 + 32u);
            uint32_t pSize = rawSize & 0x7fffffffu;
            uint32_t pAligned = (pSize + 3u) & ~3u;
            const uint8_t *val = buf + c2 + 36u;

            if (!cb(path, pathLen, depth, pName, val, pSize, rawSize, userCtx))
                return 1;
            c2 += 36u + pAligned;
        }

        pos = cursor;
        remChildren[depth] = nChildren;

        while (remChildren[depth] == 0u) {
            if (depth == 0u)
                return 1;
            --depth;
        }
        --remChildren[depth];
        ++depth;
    }
}

static uint32_t
AppleAdtChipIdFromCompatible(const uint8_t *value, uint32_t size)
{
    static const struct {
        const char *Compat;
        uint32_t ChipId;
    } kArmIoChips[] = {
        { "arm-io,t8152", 0x8152u },
        { "arm-io,t8142", 0x8142u },
        { "arm-io,t8140", 0x8140u },
        { "arm-io,t8132", 0x8132u },
        { "arm-io,t8122", 0x8122u },
        { "arm-io,t8112", 0x8112u },
        { "arm-io,t8103", 0x8103u },
        { "arm-io,t6052", 0x6052u },
        { "arm-io,t6051", 0x6051u },
        { "arm-io,t6050", 0x6050u },
        { "arm-io,t6041", 0x6041u },
        { "arm-io,t6040", 0x6040u },
        { "arm-io,t6034", 0x6034u },
        { "arm-io,t6032", 0x6032u },
        { "arm-io,t6031", 0x6031u },
        { "arm-io,t6030", 0x6030u },
        { "arm-io,t6022", 0x6022u },
        { "arm-io,t6021", 0x6021u },
        { "arm-io,t6020", 0x6020u },
        { "arm-io,t6002", 0x6002u },
        { "arm-io,t6001", 0x6001u },
        { "arm-io,t6000", 0x6000u },
    };

    for (size_t i = 0; i < sizeof(kArmIoChips) / sizeof(kArmIoChips[0]); ++i) {
        if (AppleAdtCompatListContains(value, size, kArmIoChips[i].Compat))
            return kArmIoChips[i].ChipId;
    }
    return 0u;
}

typedef struct _APPLE_ADT_CHIP_ID_QUERY {
    uint32_t Chosen;
    uint32_t Compatible;
} APPLE_ADT_CHIP_ID_QUERY;

static int
AppleAdtChipIdCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_ADT_CHIP_ID_QUERY *query = (APPLE_ADT_CHIP_ID_QUERY *)userCtx;
    (void)propRawSize;

    if (depth != 1u)
        return 1;
    if (AppleAdtStrEq(path[1], pathLen[1], "chosen") &&
        AppleAdtStrEq(propName, 32u, "chip-id") && propSize >= 4u) {
        uint32_t id = AppleAdtRd32(propVal);
        if (id >= 0x6000u && id <= 0xFFFFu) {
            query->Chosen = id;
            return 0;
        }
    } else if (AppleAdtStrEq(path[1], pathLen[1], "arm-io") &&
               AppleAdtStrEq(propName, 32u, "compatible")) {
        query->Compatible = AppleAdtChipIdFromCompatible(propVal, propSize);
    }
    return 1;
}

/*
 * Prefer /chosen/chip-id and fall back to /arm-io/compatible.
 * A probed prefix may end after a valid property and before the full tree.
 */
static __inline uint32_t
AppleAdtDetectChipId(const uint8_t *buf, uint32_t size)
{
    APPLE_ADT_CHIP_ID_QUERY query = {0u, 0u};

    if (!buf || size < 64u)
        return 0u;

    uint32_t nProps = AppleAdtRd32(buf + 0u);
    uint32_t nChildren = AppleAdtRd32(buf + 4u);
    if (nProps == 0u || nProps >= 128u || nChildren == 0u || nChildren >= 128u)
        return 0u;

    (void)AppleAdtWalkProps(buf, size, AppleAdtChipIdCallback, &query);
    return query.Chosen != 0u ? query.Chosen : query.Compatible;
}

static __inline int
AppleAdtIsValidUnicastMac(const uint8_t mac[6])
{
    int anyNonZero = 0;
    int anyNonFF = 0;
    if (!mac || (mac[0] & 1u) != 0u)
        return 0;
    for (unsigned i = 0u; i < 6u; ++i) {
        if (mac[i] != 0x00u)
            anyNonZero = 1;
        if (mac[i] != 0xFFu)
            anyNonFF = 1;
    }
    return anyNonZero && anyNonFF;
}

static __inline int
AppleAdtIsArmIoNodeName(const char *name, uint32_t len)
{
    uint32_t idx = 0u;

    if (AppleAdtStrEq(name, len, "arm-io"))
        return 1;
    return AppleAdtMatchIndexedNode(name, len, "arm-io", 8u, &idx);
}

typedef struct _APPLE_ADT_WIFI_MAC_QUERY {
    int ArmIoWlanValid;
    uint8_t ArmIoWlanMac[6];
    int ChosenWifiValid;
    uint8_t ChosenWifiMac[6];
} APPLE_ADT_WIFI_MAC_QUERY;

static int
AppleAdtWifiMacCallback(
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

    if (propSize != 6u || (propRawSize & 0x80000000u) != 0u ||
        !AppleAdtIsValidUnicastMac(propVal))
        return 1;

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
            for (unsigned i = 0u; i < 6u; ++i)
                q->ArmIoWlanMac[i] = propVal[i];
            q->ArmIoWlanValid = 1;
        }
    } else if (depth == 1u &&
               AppleAdtStrEq(path[1], pathLen[1], "chosen") &&
               AppleAdtStrEq(propName, 32u, "mac-address-wifi0")) {
        for (unsigned i = 0u; i < 6u; ++i)
            q->ChosenWifiMac[i] = propVal[i];
        q->ChosenWifiValid = 1;
    }
    return 1;
}

/*
 * Resolve the factory Wi-Fi MAC address from the live ADT.
 * Prefers /arm-io* /wlan or /arm-io* /apcie* /pci-bridge* /{centauri-alpha,wlan}
 * local-mac-address and falls back to /chosen mac-address-wifi0, rejecting
 * template-flagged, multicast, all-zero, and broadcast values.
 */
static __inline int
AppleAdtQueryWifiMac(const uint8_t *buf, uint32_t size, uint8_t outMac[6])
{
    APPLE_ADT_WIFI_MAC_QUERY q;
    uint8_t *p = (uint8_t *)&q;

    if (!outMac)
        return 0;
    for (unsigned i = 0u; i < 6u; ++i)
        outMac[i] = 0u;
    if (!buf || size < 64u)
        return 0;
    for (size_t i = 0; i < sizeof(q); ++i)
        p[i] = 0u;

    (void)AppleAdtWalkProps(buf, size, AppleAdtWifiMacCallback, &q);
    if (q.ArmIoWlanValid) {
        for (unsigned i = 0u; i < 6u; ++i)
            outMac[i] = q.ArmIoWlanMac[i];
        return 1;
    }
    if (q.ChosenWifiValid) {
        for (unsigned i = 0u; i < 6u; ++i)
            outMac[i] = q.ChosenWifiMac[i];
        return 1;
    }
    return 0;
}

typedef struct _APPLE_ADT_ARMIO_SEG_QUERY {
    const char *TargetName;
    int RequirePreloaded;
    int MatchedNode;
    int Preloaded;
    uint32_t Found;
    APPLE_ADT_SEG Text;
    APPLE_ADT_SEG Data;
} APPLE_ADT_ARMIO_SEG_QUERY;

static int
AppleAdtArmIoSegCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_ADT_ARMIO_SEG_QUERY *q = (APPLE_ADT_ARMIO_SEG_QUERY *)userCtx;
    (void)propRawSize;

    if (depth < 2u || !AppleAdtStrEq(path[1], pathLen[1], "arm-io"))
        return 1;
    if (!AppleAdtStrEq(path[depth], pathLen[depth], q->TargetName))
        return 1;

    q->MatchedNode = 1;
    if (AppleAdtStrEq(propName, 32u, "pre-loaded") && propSize >= 4u) {
        if (AppleAdtRd32(propVal) != 0u)
            q->Preloaded = 1;
    } else if (AppleAdtStrEq(propName, 32u, "segment-ranges") && propSize >= 64u) {
        AppleAdtParseSegRanges(propVal, propSize, &q->Found, &q->Text, &q->Data);
    }
    return 1;
}

static __inline int
AppleAdtFindArmIoSegments(
    const uint8_t *buf,
    uint32_t size,
    const char *nodeName,
    int requirePreloaded,
    APPLE_ADT_SEG *outText,
    APPLE_ADT_SEG *outData)
{
    APPLE_ADT_ARMIO_SEG_QUERY q;
    uint8_t *p = (uint8_t *)&q;
    for (size_t i = 0; i < sizeof(q); ++i)
        p[i] = 0;
    q.TargetName = nodeName;
    q.RequirePreloaded = requirePreloaded;

    if (!AppleAdtWalkProps(buf, size, AppleAdtArmIoSegCallback, &q))
        return 0;
    if (!q.MatchedNode || !q.Found)
        return 0;
    if (requirePreloaded && !q.Preloaded)
        return 0;
    if (outText)
        *outText = q.Text;
    if (outData)
        *outData = q.Data;
    return 1;
}

static int
AppleAdtInfoCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *pName,
    const uint8_t *val,
    uint32_t pSize,
    uint32_t rawSize,
    void *userCtx)
{
    APPLE_ADT_INFO *info = (APPLE_ADT_INFO *)userCtx;
    const char *nodeName = path[depth];
    uint32_t nodeNameLen = pathLen[depth];

    int isChosen = (depth == 1u && AppleAdtStrEq(nodeName, nodeNameLen, "chosen"));
    int inArmIo  = (depth >= 2u && AppleAdtStrEq(path[1], pathLen[1], "arm-io"));
    int isAne    = inArmIo && (
        (depth == 2u && (AppleAdtStrEq(nodeName, nodeNameLen, "ane") ||
                         AppleAdtStrEq(nodeName, nodeNameLen, "ane0"))) ||
        (depth == 3u && (AppleAdtStrEq(path[2], pathLen[2], "ane") ||
                         AppleAdtStrEq(path[2], pathLen[2], "ane0"))));
    int isIsp    = inArmIo && (
        (depth == 2u && (AppleAdtStrEq(nodeName, nodeNameLen, "isp") ||
                         AppleAdtStrEq(nodeName, nodeNameLen, "isp0"))) ||
        (depth == 3u && (AppleAdtStrEq(path[2], pathLen[2], "isp") ||
                         AppleAdtStrEq(path[2], pathLen[2], "isp0"))));
    int isAve    = inArmIo && (
        (depth == 2u && (AppleAdtStrEq(nodeName, nodeNameLen, "ave") ||
                         AppleAdtStrEq(nodeName, nodeNameLen, "ave0"))) ||
        (depth == 3u && (AppleAdtStrEq(path[2], pathLen[2], "ave") ||
                         AppleAdtStrEq(path[2], pathLen[2], "ave0"))));
    int isDartAne = (inArmIo && depth == 2u &&
                     (AppleAdtStrEq(nodeName, nodeNameLen, "dart-ane") ||
                      AppleAdtStrEq(nodeName, nodeNameLen, "dart-ane0")));
    int isDartIsp = (inArmIo && depth == 2u &&
                     (AppleAdtStrEq(nodeName, nodeNameLen, "dart-isp") ||
                      AppleAdtStrEq(nodeName, nodeNameLen, "dart-isp0")));

    if (depth == 0u && AppleAdtStrEq(pName, 32u, "target-type") && pSize > 0u &&
        info->TargetType[0] == '\0') {
        uint32_t out = 0u;
        for (uint32_t i = 0u; i < pSize && out + 1u < sizeof(info->TargetType); ++i) {
            uint8_t ch = val[i];
            if (ch == 0u)
                break;
            if (ch >= 'A' && ch <= 'Z')
                ch = (uint8_t)(ch - 'A' + 'a');
            if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
                ch == '-' || ch == '_')
                info->TargetType[out++] = (char)ch;
        }
        info->TargetType[out] = '\0';
    }
    if (isChosen && pSize == 6u && (rawSize & 0x80000000u) == 0u) {
        uint8_t allZero = (uint8_t)(val[0] | val[1] | val[2] | val[3] | val[4] | val[5]);
        uint8_t allFf   = (uint8_t)(val[0] & val[1] & val[2] & val[3] & val[4] & val[5]);
        if (allZero != 0u && allFf != 0xffu) {
            if (AppleAdtStrEq(pName, 32u, "mac-address-bluetooth0")) {
                for (uint32_t b = 0; b < 6u; ++b) info->BtMac[b] = val[b];
                info->BtMacValid = 1u;
            } else if (AppleAdtStrEq(pName, 32u, "mac-address-wifi0")) {
                for (uint32_t b = 0; b < 6u; ++b) info->WifiMac[b] = val[b];
                info->WifiMacValid = 1u;
            }
        }
    }
    if (isAne) {
        if (AppleAdtStrEq(pName, 32u, "segment-ranges") && !info->AneFound) {
            AppleAdtParseSegRanges(val, pSize, &info->AneFound,
                                   &info->AneText, &info->AneData);
        } else if (AppleAdtStrEq(pName, 32u, "ane-type") && pSize >= 4u) {
            info->AneType = AppleAdtRd32(val);
        }
    }
    if (isIsp) {
        if (AppleAdtStrEq(pName, 32u, "segment-ranges") && !info->IspFound) {
            AppleAdtParseSegRanges(val, pSize, &info->IspFound,
                                   &info->IspText, &info->IspData);
        } else if ((AppleAdtStrEq(pName, 32u, "platform-id") ||
                    AppleAdtStrEq(pName, 32u, "sensor-type")) && pSize >= 4u) {
            info->IspPlatformId = AppleAdtRd32(val);
        }
    }
    if (isAve) {
        if (AppleAdtStrEq(pName, 32u, "segment-ranges") && !info->AveFound) {
            AppleAdtParseSegRanges(val, pSize, &info->AveFound,
                                   &info->AveText, &info->AveData);
        }
    }
    if (isDartAne && AppleAdtStrEq(pName, 32u, "dapf-instance-0")) {
        AppleAdtParseDapf(val, pSize, &info->AneDapfCount, info->AneDapf);
    }
    if (isDartIsp && AppleAdtStrEq(pName, 32u, "dapf-instance-0")) {
        AppleAdtParseDapf(val, pSize, &info->IspDapfCount, info->IspDapf);
    }
    return 1;
}

static __inline int
AppleAdtParseBuffer(const uint8_t *buf, uint32_t size, uint64_t adtPhys, APPLE_ADT_INFO *info)
{
    uint8_t *p = (uint8_t *)info;
    for (size_t i = 0; i < sizeof(*info); ++i)
        p[i] = 0;

    if (!AppleAdtWalkProps(buf, size, AppleAdtInfoCallback, info))
        return 0;
    info->Valid = 1u;
    info->AdtPhys = adtPhys;
    return 1;
}

/* -------------------------------------------------------------------------
 * Shared /arm-io/ranges address translation, board-id, GPU identity, and
 * USB-C / USB4 topology discovery from live ADT.
 * ------------------------------------------------------------------------- */

#define APPLE_ADT_MAX_ARMIO_RANGES 24u
#define APPLE_ADT_USB_MAX_PORTS    4u

typedef struct _APPLE_ADT_ARMIO_RANGE {
    uint64_t BusAddr;
    uint64_t ParentAddr;
    uint64_t Size;
} APPLE_ADT_ARMIO_RANGE;

static __inline uint32_t
AppleAdtParseArmIoRanges(
    const uint8_t *val,
    uint32_t len,
    APPLE_ADT_ARMIO_RANGE *ranges,
    uint32_t maxRanges)
{
    uint32_t n;
    if (!val || !ranges || maxRanges == 0u || len < 24u)
        return 0u;
    n = len / 24u;
    if (n > maxRanges)
        n = maxRanges;
    for (uint32_t i = 0u; i < n; ++i) {
        const uint8_t *e = val + (size_t)i * 24u;
        ranges[i].BusAddr    = AppleAdtRd64(e + 0u);
        ranges[i].ParentAddr = AppleAdtRd64(e + 8u);
        ranges[i].Size       = AppleAdtRd64(e + 16u);
    }
    return n;
}

static __inline uint64_t
AppleAdtTranslateArmIoAddr(
    const APPLE_ADT_ARMIO_RANGE *ranges,
    uint32_t rangeCount,
    uint64_t busAddr,
    uint64_t size)
{
    if (!ranges)
        return busAddr;
    for (uint32_t i = 0u; i < rangeCount; ++i) {
        uint64_t b = ranges[i].BusAddr;
        uint64_t s = ranges[i].Size;
        if (busAddr >= b) {
            uint64_t off = busAddr - b;
            if (off <= s && size <= s - off)
                return ranges[i].ParentAddr + off;
        }
    }
    return busAddr;
}

/*
 * Shared depth-1 (/chosen + /arm-io) metadata accumulator reused across
 * single-pass ADT walkers.
 */
typedef struct _APPLE_ADT_ARMIO_ROOT {
    uint32_t ChosenChipId;
    uint32_t CompatChipId;
    uint32_t BoardId;
    uint32_t BoardIdValid;
    uint32_t DieCount;
    uint32_t RangeCount;
    APPLE_ADT_ARMIO_RANGE Ranges[APPLE_ADT_MAX_ARMIO_RANGES];
} APPLE_ADT_ARMIO_ROOT;

static __inline int
AppleAdtHandleArmIoRootProp(
    APPLE_ADT_ARMIO_ROOT *root,
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize)
{
    if (!root || depth != 1u)
        return 0;
    if (AppleAdtStrEq(path[1], pathLen[1], "chosen")) {
        if (AppleAdtStrEq(propName, 32u, "chip-id") && propSize >= 4u) {
            uint32_t c = AppleAdtRd32(propVal);
            if (c >= 0x6000u && c <= 0xFFFFu)
                root->ChosenChipId = c;
        } else if (AppleAdtStrEq(propName, 32u, "board-id") && propSize >= 4u) {
            root->BoardId = AppleAdtRd32(propVal);
            root->BoardIdValid = 1u;
        }
        return 1;
    }
    if (AppleAdtStrEq(path[1], pathLen[1], "arm-io")) {
        if (AppleAdtStrEq(propName, 32u, "compatible")) {
            root->CompatChipId = AppleAdtChipIdFromCompatible(propVal, propSize);
        } else if (AppleAdtStrEq(propName, 32u, "ranges") && propSize >= 24u) {
            root->RangeCount = AppleAdtParseArmIoRanges(
                propVal, propSize, root->Ranges, APPLE_ADT_MAX_ARMIO_RANGES);
        } else if (AppleAdtStrEq(propName, 32u, "die-count") && propSize >= 4u) {
            root->DieCount = AppleAdtRd32(propVal);
        }
        return 1;
    }
    return 0;
}

static __inline uint32_t
AppleAdtRootChipId(const APPLE_ADT_ARMIO_ROOT *root)
{
    if (!root)
        return 0u;
    return (root->ChosenChipId != 0u) ? root->ChosenChipId : root->CompatChipId;
}

/*
 * Parse a sequence of (u64 bus, u64 size) reg tuples into parallel arrays.
 */
static __inline uint32_t
AppleAdtParseRegPairs(
    const uint8_t *val,
    uint32_t size,
    uint64_t *outBus,
    uint64_t *outSize,
    uint32_t maxPairs)
{
    uint32_t n;
    if (!val || !outBus || !outSize || maxPairs == 0u || size < 16u)
        return 0u;
    n = size / 16u;
    if (n > maxPairs)
        n = maxPairs;
    for (uint32_t i = 0u; i < n; ++i) {
        outBus[i] = AppleAdtRd64(val + (size_t)i * 16u);
        outSize[i] = AppleAdtRd64(val + (size_t)i * 16u + 8u);
    }
    return n;
}

#define APPLE_ADT_PMGR_MAX_REG_BANKS 16u

typedef struct _APPLE_ADT_PMGR_BANKS {
    uint32_t IsPmgr1;
    uint32_t IsPmgr2;
    uint32_t RegCount;
    uint64_t RegBus[APPLE_ADT_PMGR_MAX_REG_BANKS];
    uint64_t RegSize[APPLE_ADT_PMGR_MAX_REG_BANKS];
} APPLE_ADT_PMGR_BANKS;

static __inline void
AppleAdtHandlePmgrProp(
    APPLE_ADT_PMGR_BANKS *pmgr,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize)
{
    if (!pmgr || !propName)
        return;
    if (AppleAdtStrEq(propName, 32u, "compatible")) {
        if (AppleAdtCompatListHasPrefix(propVal, propSize, "pmgr2,"))
            pmgr->IsPmgr2 = 1u;
        if (AppleAdtCompatListHasPrefix(propVal, propSize, "pmgr1,"))
            pmgr->IsPmgr1 = 1u;
    } else if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u &&
               pmgr->RegCount == 0u) {
        pmgr->RegCount = AppleAdtParseRegPairs(
            propVal, propSize, pmgr->RegBus, pmgr->RegSize,
            APPLE_ADT_PMGR_MAX_REG_BANKS);
    }
}

static __inline uint32_t
AppleAdtTranslatePmgrBanks(
    const APPLE_ADT_PMGR_BANKS *pmgr,
    const APPLE_ADT_ARMIO_RANGE *ranges,
    uint32_t rangeCount,
    uint64_t *outPa,
    uint64_t *outSize,
    uint32_t maxBanks)
{
    uint32_t count = 0u;
    if (!pmgr || !outPa || !outSize || maxBanks == 0u)
        return 0u;
    for (uint32_t i = 0u; i < pmgr->RegCount && count < maxBanks; ++i) {
        uint64_t sz = pmgr->RegSize[i];
        uint64_t pa;
        if (sz < 0x1000ULL)
            continue;
        pa = AppleAdtTranslateArmIoAddr(ranges, rangeCount, pmgr->RegBus[i], sz);
        if (pa != 0ULL && (pa & 0x3FFFULL) == 0ULL) {
            outPa[count] = pa;
            outSize[count] = sz;
            count++;
        }
    }
    return count;
}

typedef struct _APPLE_ADT_BOARD_ID_QUERY {
    uint32_t BoardId;
    uint32_t Valid;
} APPLE_ADT_BOARD_ID_QUERY;

static __inline int
AppleAdtBoardIdCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_ADT_BOARD_ID_QUERY *q = (APPLE_ADT_BOARD_ID_QUERY *)userCtx;
    (void)propRawSize;
    if (depth == 1u &&
        AppleAdtStrEq(path[1], pathLen[1], "chosen") &&
        AppleAdtStrEq(propName, 32u, "board-id") &&
        propSize >= 4u) {
        q->BoardId = AppleAdtRd32(propVal);
        q->Valid = 1u;
        return 0;
    }
    return 1;
}

static __inline int
AppleAdtDetectBoardId(const uint8_t *buf, uint32_t size, uint32_t *outBoardId)
{
    APPLE_ADT_BOARD_ID_QUERY q = { 0u, 0u };
    if (!buf || size < 64u || !outBoardId)
        return 0;
    (void)AppleAdtWalkProps(buf, size, AppleAdtBoardIdCallback, &q);
    if (!q.Valid)
        return 0;
    *outBoardId = q.BoardId;
    return 1;
}

/*
 * Query root target-type (e.g. "J516c", "J704") and Broadcom wireless board
 * identity (brcm,board-type / module-instance under wlan or bluetooth nodes)
 * from live ADT.
 */
typedef struct _APPLE_ADT_TARGET_QUERY {
    char *Out;
    uint32_t OutSize;
    uint32_t Lowercase;
    uint32_t StripApSuffix;
    uint32_t Valid;
} APPLE_ADT_TARGET_QUERY;

static __inline int
AppleAdtTargetTypeCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_ADT_TARGET_QUERY *q = (APPLE_ADT_TARGET_QUERY *)userCtx;
    uint32_t out = 0u;
    (void)path;
    (void)pathLen;
    (void)propRawSize;
    if (depth == 0u && AppleAdtStrEq(propName, 32u, "target-type") &&
        propSize > 0u) {
        for (uint32_t i = 0u; i < propSize && out + 1u < q->OutSize; ++i) {
            uint8_t ch = propVal[i];
            if (ch == 0u)
                break;
            if (q->Lowercase && ch >= 'A' && ch <= 'Z')
                ch = (uint8_t)(ch - 'A' + 'a');
            if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                (ch >= '0' && ch <= '9') || ch == '-' || ch == '_')
                q->Out[out++] = (char)ch;
        }
        if (q->StripApSuffix && out > 2u &&
            (q->Out[out - 2u] == 'A' || q->Out[out - 2u] == 'a') &&
            (q->Out[out - 1u] == 'P' || q->Out[out - 1u] == 'p')) {
            out -= 2u;
        }
        q->Out[out] = '\0';
        q->Valid = (out > 0u) ? 1u : 0u;
        return 0;
    }
    return 1;
}

static __inline int
AppleAdtQueryTargetType(const uint8_t *buf, uint32_t size, char *out,
                        uint32_t outSize, uint32_t lowercase)
{
    APPLE_ADT_TARGET_QUERY q;
    if (!buf || size < 64u || !out || outSize < 2u)
        return 0;
    out[0] = '\0';
    q.Out = out;
    q.OutSize = outSize;
    q.Lowercase = lowercase;
    q.StripApSuffix = 1u;
    q.Valid = 0u;
    (void)AppleAdtWalkProps(buf, size, AppleAdtTargetTypeCallback, &q);
    return (int)q.Valid;
}

typedef struct _APPLE_ADT_WIRELESS_IDENTITY {
    char Target[32];         /* e.g. "J516c" (optional "AP" stripped) */
    char Compatible[40];     /* e.g. "apple,j516c" */
    char BoardType[48];      /* e.g. "apple,jura" */
    char ModuleInstance[32]; /* e.g. "jura" */
    uint32_t TargetValid;
    uint32_t BoardValid;
} APPLE_ADT_WIRELESS_IDENTITY;

static __inline int
AppleAdtWirelessIdCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_ADT_WIRELESS_IDENTITY *out = (APPLE_ADT_WIRELESS_IDENTITY *)userCtx;
    const char *nodeName = path[depth];
    uint32_t nodeNameLen = pathLen[depth];
    (void)propRawSize;

    if (depth == 0u && AppleAdtStrEq(propName, 32u, "target-type") &&
        propSize > 0u && !out->TargetValid) {
        uint32_t n = 0u;
        for (uint32_t i = 0u; i < propSize && n + 1u < sizeof(out->Target); ++i) {
            uint8_t ch = propVal[i];
            if (ch == 0u)
                break;
            if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                (ch >= '0' && ch <= '9'))
                out->Target[n++] = (char)ch;
        }
        if (n > 2u &&
            (out->Target[n - 2u] == 'A' || out->Target[n - 2u] == 'a') &&
            (out->Target[n - 1u] == 'P' || out->Target[n - 1u] == 'p')) {
            n -= 2u;
        }
        out->Target[n] = '\0';
        if (n > 0u && 6u + n < sizeof(out->Compatible)) {
            static const char kApple[] = "apple,";
            for (uint32_t i = 0u; i < 6u; ++i)
                out->Compatible[i] = kApple[i];
            for (uint32_t i = 0u; i < n; ++i) {
                char ch = out->Target[i];
                if (ch >= 'A' && ch <= 'Z')
                    ch = (char)(ch - 'A' + 'a');
                out->Compatible[6u + i] = ch;
            }
            out->Compatible[6u + n] = '\0';
            out->TargetValid = 1u;
        }
    }

    if (depth >= 2u && AppleAdtStrEq(path[1], pathLen[1], "arm-io") &&
        (AppleAdtStrEq(nodeName, nodeNameLen, "wlan") ||
         AppleAdtStrEq(nodeName, nodeNameLen, "bluetooth") ||
         AppleAdtStrEq(nodeName, nodeNameLen, "bluetooth-pcie")) &&
        (AppleAdtStrEq(propName, 32u, "brcm,board-type") ||
         AppleAdtStrEq(propName, 32u, "module-instance")) &&
        propSize > 0u && !out->BoardValid) {
        char raw[48];
        uint32_t n = 0u;
        for (uint32_t i = 0u; i < propSize && n + 1u < sizeof(raw); ++i) {
            uint8_t ch = propVal[i];
            if (ch == 0u)
                break;
            if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                (ch >= '0' && ch <= '9') || ch == ',' || ch == '-' || ch == '_')
                raw[n++] = (char)ch;
        }
        raw[n] = '\0';
        if (n > 0u) {
            uint32_t hasPrefix = (n > 6u &&
                raw[0] == 'a' && raw[1] == 'p' && raw[2] == 'p' &&
                raw[3] == 'l' && raw[4] == 'e' && raw[5] == ',') ? 1u : 0u;
            uint32_t tokStart = hasPrefix ? 6u : 0u;
            uint32_t tokLen = n - tokStart;
            if (tokLen > 0u && tokLen < sizeof(out->ModuleInstance) &&
                6u + tokLen < sizeof(out->BoardType)) {
                static const char kApple[] = "apple,";
                for (uint32_t i = 0u; i < 6u; ++i)
                    out->BoardType[i] = kApple[i];
                for (uint32_t i = 0u; i < tokLen; ++i) {
                    char ch = raw[tokStart + i];
                    if (ch >= 'A' && ch <= 'Z')
                        ch = (char)(ch - 'A' + 'a');
                    out->ModuleInstance[i] = ch;
                    out->BoardType[6u + i] = ch;
                }
                out->ModuleInstance[tokLen] = '\0';
                out->BoardType[6u + tokLen] = '\0';
                out->BoardValid = 1u;
            }
        }
    }
    return (out->TargetValid && out->BoardValid) ? 0 : 1;
}

static __inline int
AppleAdtQueryWirelessIdentity(const uint8_t *buf, uint32_t size,
                              APPLE_ADT_WIRELESS_IDENTITY *out)
{
    uint8_t *p = (uint8_t *)out;
    if (!buf || size < 64u || !out)
        return 0;
    for (size_t i = 0; i < sizeof(*out); ++i)
        p[i] = 0;
    (void)AppleAdtWalkProps(buf, size, AppleAdtWirelessIdCallback, out);
    return (out->TargetValid || out->BoardValid) ? 1 : 0;
}

/*
 * GPU & internal-display identity summary extracted from live ADT.
 * Profile selection mirrors enum agxw_profile_id (1..22) and explicitly
 * refuses T6032 (M3 Ultra, chip-id 0x6032 -> returns 0).
 */
typedef struct _APPLE_ADT_GPU_IDENTITY {
    uint32_t ChipId;
    uint32_t CompatChipId;
    uint32_t BoardId;
    uint32_t BoardIdValid;
    uint32_t DieCount;
    uint32_t SgxFound;
    uint32_t HasGfxAsc;
    uint32_t HasGfx1Asc;
    uint32_t HasDisp0;
    uint32_t HasDcp;
    uint32_t GpuClusters;
    uint32_t T6050Variant; /* 'S', 'C', 'D', or 0 */
} APPLE_ADT_GPU_IDENTITY;

typedef struct _APPLE_ADT_GPU_WALK_CTX {
    APPLE_ADT_GPU_IDENTITY *Out;
    uint32_t PerfStateTables;
    APPLE_ADT_ARMIO_ROOT Root;
} APPLE_ADT_GPU_WALK_CTX;

static __inline int
AppleAdtGpuIdentityCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_ADT_GPU_WALK_CTX *w = (APPLE_ADT_GPU_WALK_CTX *)userCtx;
    APPLE_ADT_GPU_IDENTITY *id = w->Out;
    (void)propRawSize;

    if (depth == 1u) {
        (void)AppleAdtHandleArmIoRootProp(&w->Root, path, pathLen, depth,
                                          propName, propVal, propSize);
        return 1;
    }

    if (depth == 2u && AppleAdtStrEq(path[1], pathLen[1], "arm-io")) {
        if (AppleAdtStrEq(path[2], pathLen[2], "sgx")) {
            id->SgxFound = 1u;
            if (AppleAdtStrEq(propName, 32u, "gpu-num-clusters") && propSize >= 4u) {
                id->GpuClusters = AppleAdtRd32(propVal);
            } else if (AppleAdtStrEq(propName, 32u, "perf-state-table-count") && propSize == 4u) {
                w->PerfStateTables = AppleAdtRd32(propVal);
            } else if (AppleAdtStrEq(propName, 32u, "compatible")) {
                if (AppleAdtCompatListContains(propVal, propSize, "gpu,t6050d") ||
                    AppleAdtCompatListContains(propVal, propSize, "gpu,g17d")) {
                    id->T6050Variant = (uint32_t)'D';
                } else if (AppleAdtCompatListContains(propVal, propSize, "gpu,t6050c") ||
                           AppleAdtCompatListContains(propVal, propSize, "gpu,t6051c") ||
                           AppleAdtCompatListContains(propVal, propSize, "gpu,t6051") ||
                           AppleAdtCompatListContains(propVal, propSize, "gpu,g17c")) {
                    id->T6050Variant = (uint32_t)'C';
                } else if (AppleAdtCompatListContains(propVal, propSize, "gpu,t6050s") ||
                           AppleAdtCompatListContains(propVal, propSize, "gpu,g17s")) {
                    id->T6050Variant = (uint32_t)'S';
                }
            }
        } else if (AppleAdtStrEq(path[2], pathLen[2], "gfx-asc")) {
            id->HasGfxAsc = 1u;
        } else if (AppleAdtStrEq(path[2], pathLen[2], "gfx1-asc")) {
            id->HasGfx1Asc = 1u;
        } else if (AppleAdtStrEq(path[2], pathLen[2], "disp0")) {
            id->HasDisp0 = 1u;
        } else if (AppleAdtStrEq(path[2], pathLen[2], "dcp")) {
            id->HasDcp = 1u;
        }
    }
    return 1;
}

static __inline int
AppleAdtQueryGpuIdentity(const uint8_t *buf, uint32_t size, APPLE_ADT_GPU_IDENTITY *out)
{
    APPLE_ADT_GPU_WALK_CTX w;
    uint8_t *p;
    if (!buf || size < 64u || !out)
        return 0;
    p = (uint8_t *)out;
    for (size_t i = 0; i < sizeof(*out); ++i)
        p[i] = 0;
    p = (uint8_t *)&w;
    for (size_t i = 0; i < sizeof(w); ++i)
        p[i] = 0;
    w.Out = out;

    (void)AppleAdtWalkProps(buf, size, AppleAdtGpuIdentityCallback, &w);
    out->ChipId = AppleAdtRootChipId(&w.Root);
    out->CompatChipId = w.Root.CompatChipId;
    out->BoardId = w.Root.BoardId;
    out->BoardIdValid = w.Root.BoardIdValid;
    out->DieCount = (w.Root.DieCount != 0u) ? w.Root.DieCount : 1u;
    /* T6050 SGX has one performance table per cluster (Aura kboot_gpu.c).
     * Use its table count only when the tree omits explicit topology.
     * Resolve after the walk so property ordering cannot override it. */
    if ((out->ChipId == 0x6050u || out->ChipId == 0x6051u) &&
        !out->GpuClusters && !out->T6050Variant &&
        (w.PerfStateTables == 2u || w.PerfStateTables == 4u || w.PerfStateTables == 8u))
        out->GpuClusters = w.PerfStateTables;
    return out->ChipId != 0u;
}

/*
 * Map live ADT GPU identity to the matching unified enum agxw_profile_id
 * (values 1..22). Returns 0 for unsupported chips or explicitly refused T6032.
 */
static __inline uint32_t
AppleAdtSelectAgxwProfileId(const APPLE_ADT_GPU_IDENTITY *id)
{
    if (!id)
        return 0u;
    switch (id->ChipId) {
    case 0x8103u: return 4u;  /* AGXW_PROFILE_J313 */
    case 0x8112u: return 7u;  /* AGXW_PROFILE_T8112 */
    case 0x6000u: return 8u;  /* AGXW_PROFILE_T6000_V27 */
    case 0x6001u: return 9u;  /* AGXW_PROFILE_T6001 */
    case 0x6002u: return 10u; /* AGXW_PROFILE_T6002 */
    case 0x6020u: return 13u; /* AGXW_PROFILE_T6020 */
    case 0x6021u: return 14u; /* AGXW_PROFILE_T6021 */
    case 0x6022u: return 15u; /* AGXW_PROFILE_T6022 */
    case 0x8122u: return 11u; /* AGXW_PROFILE_T8122 */
    case 0x6030u: return 5u;  /* AGXW_PROFILE_J514S */
    case 0x6031u:
    case 0x6034u: return 2u;  /* AGXW_PROFILE_J516C (M3 Max & binned M3 Max) */
    case 0x6032u: return 0u;  /* T6032 M3 Ultra intentionally refused */
    case 0x8132u: return 12u; /* AGXW_PROFILE_T8132 */
    case 0x6040u: return 21u; /* AGXW_PROFILE_T6040 */
    case 0x6041u: return 22u; /* AGXW_PROFILE_T6041 */
    case 0x8140u: return 16u; /* AGXW_PROFILE_T8140 */
    case 0x8142u:
        if (id->BoardIdValid && id->BoardId == 0x22u)
            return 17u; /* AGXW_PROFILE_J704 (MBP 14" M5, 13-OPP) */
        return 1u;      /* AGXW_PROFILE_J813 (MBA 13"/15" M5) */
    case 0x6050u:
        if (id->T6050Variant == (uint32_t)'D' || id->DieCount >= 2u || id->GpuClusters >= 8u)
            return 20u; /* AGXW_PROFILE_T6050_D */
        if (id->T6050Variant == (uint32_t)'C' || id->GpuClusters >= 4u)
            return 19u; /* AGXW_PROFILE_T6050_C */
        return 18u;     /* AGXW_PROFILE_T6050_S */
    case 0x6051u:
        return 19u;     /* AGXW_PROFILE_T6050_C (M5 Max: j714c/j716c/j775c) */
    case 0x8152u: return 6u;  /* AGXW_PROFILE_J804 */
    default:      return 0u;
    }
}

/*
 * USB-C / USB4 topology discovered from live ADT for AppleTypeC & AppleUsb4.
 */
typedef struct _APPLE_ADT_USB_TOPOLOGY {
    uint32_t ChipId;
    uint32_t CompatChipId;
    uint32_t BoardId;
    uint32_t BoardIdValid;
    uint32_t SpmiBusMask;  /* bit 0 = nub-spmi-a0, bit 1 = nub-spmi-a1 */
    uint32_t SpmiBusCount; /* 0..2 */
    uint32_t PortMask;     /* bit p = /arm-io/atc-phy{p} present */
    uint32_t HpmValidMask; /* bit p = HpmBus[p]/HpmUsid[p] populated */
    uint8_t  HpmBus[APPLE_ADT_USB_MAX_PORTS];
    uint8_t  HpmUsid[APPLE_ADT_USB_MAX_PORTS];
    uint8_t  MagSafeValid;
    uint8_t  MagSafeHpmBus;
    uint8_t  MagSafeHpmUsid;
    uint32_t MagSafePortType;
    uint32_t DcpExtMask;   /* bit d = /arm-io/dcpext{d} present */
    uint32_t HasLioa;
    uint32_t AopGpioValid;
    uint64_t AopGpioBus;
    uint64_t AopGpioPa;
    uint64_t AopGpioSize;
    uint32_t LstxPinValidMask;
    uint32_t LstxPins[APPLE_ADT_USB_MAX_PORTS];
    uint32_t DrdDwc3ValidMask;
    uint64_t DrdDwc3Bus[APPLE_ADT_USB_MAX_PORTS];
    uint64_t DrdDwc3Pa[APPLE_ADT_USB_MAX_PORTS];
    uint64_t DrdDwc3Size[APPLE_ADT_USB_MAX_PORTS];
    uint32_t RangeCount;
    APPLE_ADT_ARMIO_RANGE Ranges[APPLE_ADT_MAX_ARMIO_RANGES];
} APPLE_ADT_USB_TOPOLOGY;

typedef struct _APPLE_ADT_USB_WALK_CTX {
    APPLE_ADT_USB_TOPOLOGY *Out;
    APPLE_ADT_ARMIO_ROOT Root;
} APPLE_ADT_USB_WALK_CTX;

static __inline int
AppleAdtUsbTopologyCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_ADT_USB_WALK_CTX *w = (APPLE_ADT_USB_WALK_CTX *)userCtx;
    APPLE_ADT_USB_TOPOLOGY *t = w->Out;
    uint32_t idx = 0u;
    (void)propRawSize;

    if (depth == 1u) {
        (void)AppleAdtHandleArmIoRootProp(&w->Root, path, pathLen, depth,
                                          propName, propVal, propSize);
        return 1;
    }

    if (depth < 2u || !AppleAdtStrEq(path[1], pathLen[1], "arm-io"))
        return 1;

    if (depth == 2u) {
        if (AppleAdtStrEq(path[2], pathLen[2], "nub-spmi-a0")) {
            t->SpmiBusMask |= 1u;
        } else if (AppleAdtStrEq(path[2], pathLen[2], "nub-spmi-a1")) {
            t->SpmiBusMask |= 2u;
        } else if (AppleAdtMatchIndexedNode(path[2], pathLen[2], "atc-phy",
                                            APPLE_ADT_USB_MAX_PORTS, &idx)) {
            t->PortMask |= (1u << idx);
            if (AppleAdtStrEq(propName, 32u, "tunable-lioa") && propSize > 0u)
                t->HasLioa = 1u;
        } else if (AppleAdtMatchIndexedNode(path[2], pathLen[2], "usb-drd",
                                            APPLE_ADT_USB_MAX_PORTS, &idx)) {
            if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u) {
                uint64_t bus = AppleAdtRd64(propVal + 0u);
                uint64_t sz  = AppleAdtRd64(propVal + 8u);
                if (sz >= 0xD000ULL) {
                    t->DrdDwc3Bus[idx]   = bus;
                    t->DrdDwc3Size[idx]  = sz;
                    t->DrdDwc3ValidMask |= (1u << idx);
                }
            }
        } else if (AppleAdtStrEq(path[2], pathLen[2], "usb-drd")) {
            if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u &&
                (t->DrdDwc3ValidMask & 1u) == 0u) {
                uint64_t bus = AppleAdtRd64(propVal + 0u);
                uint64_t sz  = AppleAdtRd64(propVal + 8u);
                if (sz >= 0xD000ULL) {
                    t->DrdDwc3Bus[0]     = bus;
                    t->DrdDwc3Size[0]    = sz;
                    t->DrdDwc3ValidMask |= 1u;
                }
            }
        } else if (AppleAdtMatchIndexedNode(path[2], pathLen[2], "dcpext",
                                            APPLE_ADT_USB_MAX_PORTS, &idx)) {
            t->DcpExtMask |= (1u << idx);
        } else if (AppleAdtMatchIndexedNode(path[2], pathLen[2], "acio",
                                            APPLE_ADT_USB_MAX_PORTS, &idx)) {
            if (AppleAdtStrEq(propName, 32u, "gpio-lstx") && propSize >= 4u) {
                t->LstxPins[idx] = AppleAdtRd32(propVal);
                t->LstxPinValidMask |= (1u << idx);
            }
        } else if (AppleAdtStrEq(path[2], pathLen[2], "aop-gpio") ||
                   AppleAdtStrEq(path[2], pathLen[2], "aop-gpio0")) {
            if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u && !t->AopGpioValid) {
                t->AopGpioBus   = AppleAdtRd64(propVal + 0u);
                t->AopGpioSize  = AppleAdtRd64(propVal + 8u);
                t->AopGpioValid = (t->AopGpioSize != 0ULL) ? 1u : 0u;
            }
            for (uint32_t p = 0u; p < APPLE_ADT_USB_MAX_PORTS; ++p) {
                char fn[20] = "function-cio_lstx0";
                fn[17] = (char)('0' + p);
                if (AppleAdtStrEq(propName, 32u, fn) && propSize >= 12u &&
                    AppleAdtRd32(propVal + 4u) == 0x4750494fu &&
                    (t->LstxPinValidMask & (1u << p)) == 0u) {
                    t->LstxPins[p] = AppleAdtRd32(propVal + 8u);
                    t->LstxPinValidMask |= (1u << p);
                }
            }
        }
        return 1;
    }

    if (depth == 3u) {
        uint8_t spmiBus = 0xFFu;
        if (AppleAdtStrEq(path[2], pathLen[2], "nub-spmi-a0"))
            spmiBus = 0u;
        else if (AppleAdtStrEq(path[2], pathLen[2], "nub-spmi-a1"))
            spmiBus = 1u;

        if (spmiBus != 0xFFu &&
            AppleAdtMatchIndexedNode(path[3], pathLen[3], "hpm",
                                     APPLE_ADT_USB_MAX_PORTS, &idx) &&
            AppleAdtStrEq(propName, 32u, "reg") && propSize >= 4u) {
            uint8_t usid = (uint8_t)(AppleAdtRd32(propVal) & 0xFFu);
            if (usid != 0u && usid != 0xFFu) {
                t->HpmBus[idx] = spmiBus;
                t->HpmUsid[idx] = usid;
                t->HpmValidMask |= (1u << idx);
            }
        } else if (spmiBus != 0xFFu && AppleAdtStrEq(path[3], pathLen[3], "hpm5")) {
            if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 4u) {
                uint8_t usid = (uint8_t)(AppleAdtRd32(propVal) & 0xFFu);
                if (usid != 0u && usid != 0xFFu) {
                    t->MagSafeHpmBus = spmiBus;
                    t->MagSafeHpmUsid = usid;
                }
            } else if (AppleAdtStrEq(propName, 32u, "port-type") && propSize >= 4u) {
                t->MagSafePortType = AppleAdtRd32(propVal);
            }
        }
    }
    return 1;
}

static __inline int
AppleAdtQueryUsbTopology(const uint8_t *buf, uint32_t size, APPLE_ADT_USB_TOPOLOGY *out)
{
    APPLE_ADT_USB_WALK_CTX w;
    uint8_t *p;
    if (!buf || size < 64u || !out)
        return 0;
    p = (uint8_t *)out;
    for (size_t i = 0; i < sizeof(*out); ++i)
        p[i] = 0;
    p = (uint8_t *)&w;
    for (size_t i = 0; i < sizeof(w); ++i)
        p[i] = 0;
    w.Out = out;
    for (uint32_t i = 0u; i < APPLE_ADT_USB_MAX_PORTS; ++i)
        out->HpmUsid[i] = 0xFFu;
    out->MagSafeHpmUsid = 0xFFu;

    (void)AppleAdtWalkProps(buf, size, AppleAdtUsbTopologyCallback, &w);
    out->ChipId = AppleAdtRootChipId(&w.Root);
    out->CompatChipId = w.Root.CompatChipId;
    out->BoardId = w.Root.BoardId;
    out->BoardIdValid = w.Root.BoardIdValid;
    out->RangeCount = w.Root.RangeCount;
    for (uint32_t i = 0u; i < w.Root.RangeCount; ++i)
        out->Ranges[i] = w.Root.Ranges[i];
    if (out->MagSafeHpmUsid != 0xFFu && out->MagSafePortType == 0x11u)
        out->MagSafeValid = 1u;
    if (out->SpmiBusMask & 2u)
        out->SpmiBusCount = 2u;
    else if (out->SpmiBusMask & 1u)
        out->SpmiBusCount = 1u;
    if (out->AopGpioValid) {
        out->AopGpioPa = AppleAdtTranslateArmIoAddr(
            out->Ranges, out->RangeCount, out->AopGpioBus, out->AopGpioSize);
    }
    for (uint32_t i = 0u; i < APPLE_ADT_USB_MAX_PORTS; ++i) {
        if ((out->DrdDwc3ValidMask & (1u << i)) != 0u) {
            out->DrdDwc3Pa[i] = AppleAdtTranslateArmIoAddr(
                out->Ranges, out->RangeCount, out->DrdDwc3Bus[i], out->DrdDwc3Size[i]);
            if (out->DrdDwc3Pa[i] == 0ULL) {
                out->DrdDwc3ValidMask &= ~(1u << i);
            }
        }
    }
    return out->ChipId != 0u;
}

/* -------------------------------------------------------------------------
 * Live-ADT PMGR PS chain resolver & DP-to-HDMI (dp2hdmi / fixed HDMI ATC)
 * discovery for AppleSmcGpio, AppleTypeC, and AppleDisplayExt.
 * ------------------------------------------------------------------------- */

#define APPLE_ADT_PMGR_MAX_PS_BASES   64u
#define APPLE_ADT_PMGR_MAX_CHAIN      8u
#define APPLE_ADT_PMGR_DFS_STACK_MAX  16u
#define APPLE_ADT_DP2HDMI_MAX_GATES   4u

typedef struct _APPLE_ADT_PMGR_QUERY {
    APPLE_ADT_ARMIO_ROOT Root;
    const uint8_t *PmgrReg;
    uint32_t PmgrRegSize;
    const uint8_t *PmgrPsRegs;
    uint32_t PmgrPsRegsSize;
    const uint8_t *PmgrDevices;
    uint32_t PmgrDevicesSize;
} APPLE_ADT_PMGR_QUERY;

static __inline int
AppleAdtPmgrQueryCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_ADT_PMGR_QUERY *q = (APPLE_ADT_PMGR_QUERY *)userCtx;
    (void)propRawSize;

    if (depth == 1u) {
        (void)AppleAdtHandleArmIoRootProp(&q->Root, path, pathLen, depth,
                                          propName, propVal, propSize);
        return 1;
    }
    if (depth == 2u &&
        AppleAdtStrEq(path[1], pathLen[1], "arm-io") &&
        AppleAdtStrEq(path[2], pathLen[2], "pmgr")) {
        if (AppleAdtStrEq(propName, 32u, "reg")) {
            q->PmgrReg = propVal;
            q->PmgrRegSize = propSize;
        } else if (AppleAdtStrEq(propName, 32u, "ps-regs")) {
            q->PmgrPsRegs = propVal;
            q->PmgrPsRegsSize = propSize;
        } else if (AppleAdtStrEq(propName, 32u, "devices")) {
            q->PmgrDevices = propVal;
            q->PmgrDevicesSize = propSize;
        }
    }
    return 1;
}

/*
 * Resolve a PMGR device id2 (from a node's power-gates / clock-gates) into an
 * ordered root-first list of physical PS register addresses (parent -> child),
 * traversing both parent[0] and parent[1], deduplicating diamond DAGs, skipping
 * virtual wrapper entries (flags & 0x10), and failing closed (returning 0) if
 * any non-virtual domain in the chain references an out-of-range ps-regs entry.
 */
static __inline uint32_t
AppleAdtResolvePmgrPsChain(
    const uint8_t *buf,
    uint32_t size,
    uint32_t targetId2,
    uint64_t *outPsPas,
    uint32_t maxPas)
{
    typedef struct _APPLE_ADT_PMGR_DFS_FRAME {
        uint16_t Id;
        uint8_t Expanded;
        uint8_t HasPs;
        uint64_t PsPa;
    } APPLE_ADT_PMGR_DFS_FRAME;

    APPLE_ADT_PMGR_QUERY q;
    APPLE_ADT_PMGR_DFS_FRAME stack[APPLE_ADT_PMGR_DFS_STACK_MAX];
    uint32_t sp = 0u;
    uint16_t expanding[APPLE_ADT_PMGR_DFS_STACK_MAX];
    uint32_t expandingCount = 0u;
    uint16_t emitted[APPLE_ADT_PMGR_DFS_STACK_MAX];
    uint32_t emittedCount = 0u;
    uint64_t orderedPas[APPLE_ADT_PMGR_MAX_CHAIN];
    uint32_t orderedCount = 0u;
    uint32_t regCount;
    uint32_t totalPsRegs;
    uint32_t devCount;
    uint8_t *raw = (uint8_t *)&q;

    if (!buf || size < 64u || !outPsPas || maxPas == 0u || targetId2 == 0u ||
        targetId2 > 0xffffu)
        return 0u;
    for (size_t i = 0; i < sizeof(q); ++i)
        raw[i] = 0u;

    (void)AppleAdtWalkProps(buf, size, AppleAdtPmgrQueryCallback, &q);
    if (!q.PmgrReg || !q.PmgrPsRegs || !q.PmgrDevices ||
        q.PmgrRegSize < 16u || q.PmgrPsRegsSize < 12u || q.PmgrDevicesSize < 48u)
        return 0u;

    regCount = q.PmgrRegSize / 16u;
    totalPsRegs = q.PmgrPsRegsSize / 12u;
    devCount = q.PmgrDevicesSize / 48u;

    stack[sp].Id = (uint16_t)targetId2;
    stack[sp].Expanded = 0u;
    stack[sp].HasPs = 0u;
    stack[sp].PsPa = 0ULL;
    sp++;

    while (sp > 0u) {
        APPLE_ADT_PMGR_DFS_FRAME fr = stack[--sp];
        uint32_t alreadyEmitted = 0u;

        for (uint32_t i = 0u; i < emittedCount; ++i) {
            if (emitted[i] == fr.Id) {
                alreadyEmitted = 1u;
                break;
            }
        }
        if (alreadyEmitted)
            continue;

        if (fr.Expanded) {
            if (emittedCount >= APPLE_ADT_PMGR_DFS_STACK_MAX)
                return 0u;
            emitted[emittedCount++] = fr.Id;
            if (fr.HasPs) {
                uint32_t dupPa = 0u;
                for (uint32_t i = 0u; i < orderedCount; ++i) {
                    if (orderedPas[i] == fr.PsPa) {
                        dupPa = 1u;
                        break;
                    }
                }
                if (!dupPa) {
                    if (orderedCount >= APPLE_ADT_PMGR_MAX_CHAIN)
                        return 0u;
                    orderedPas[orderedCount++] = fr.PsPa;
                }
            }
            continue;
        }

        /* Cycle guard */
        {
            uint32_t inExpanding = 0u;
            for (uint32_t i = 0u; i < expandingCount; ++i) {
                if (expanding[i] == fr.Id) {
                    inExpanding = 1u;
                    break;
                }
            }
            if (inExpanding)
                continue;
        }

        /* Look up device entry by id2 (bytes 26..27). */
        {
            const uint8_t *devEntry = NULL;
            for (uint32_t d = 0u; d < devCount; ++d) {
                const uint8_t *e = q.PmgrDevices + (size_t)d * 48u;
                uint16_t id2 = (uint16_t)((uint32_t)e[26] | ((uint32_t)e[27] << 8));
                if (id2 == fr.Id) {
                    devEntry = e;
                    break;
                }
            }
            if (!devEntry) {
                if (fr.Id == (uint16_t)targetId2)
                    return 0u;
                continue;
            }

            uint8_t flags    = devEntry[0];
            uint16_t parent0 = (uint16_t)((uint32_t)devEntry[4] | ((uint32_t)devEntry[5] << 8));
            uint16_t parent1 = (uint16_t)((uint32_t)devEntry[6] | ((uint32_t)devEntry[7] << 8));
            uint8_t addrOff  = devEntry[10];
            uint8_t psregIdx = devEntry[11];
            uint64_t psPa    = 0ULL;
            uint8_t hasPs    = 0u;

            /* Skip virtual wrappers (flags & 0x10); fail closed on invalid psregIdx. */
            if ((flags & 0x10u) == 0u) {
                if ((uint32_t)psregIdx >= totalPsRegs ||
                    (uint32_t)psregIdx >= APPLE_ADT_PMGR_MAX_PS_BASES)
                    return 0u;
                const uint8_t *pe = q.PmgrPsRegs + (size_t)psregIdx * 12u;
                uint32_t regIdx = AppleAdtRd32(pe + 0u);
                uint32_t off    = AppleAdtRd32(pe + 4u);
                if (regIdx >= regCount)
                    return 0u;
                uint64_t bus = AppleAdtRd64(q.PmgrReg + (size_t)regIdx * 16u);
                uint64_t rsz = AppleAdtRd64(q.PmgrReg + (size_t)regIdx * 16u + 8u);
                uint64_t pa  = AppleAdtTranslateArmIoAddr(q.Root.Ranges, q.Root.RangeCount, bus, rsz);
                if (pa == 0ULL)
                    return 0u;
                psPa = pa + (uint64_t)off + (uint64_t)addrOff * 8ULL;
                hasPs = 1u;
            }

            if (expandingCount >= APPLE_ADT_PMGR_DFS_STACK_MAX ||
                sp + 3u > APPLE_ADT_PMGR_DFS_STACK_MAX)
                return 0u;
            expanding[expandingCount++] = fr.Id;

            /* Push self (post-order emit), then parent1, then parent0 so parent0 runs first. */
            stack[sp].Id = fr.Id;
            stack[sp].Expanded = 1u;
            stack[sp].HasPs = hasPs;
            stack[sp].PsPa = psPa;
            sp++;

            if (parent1 != 0u && parent1 != fr.Id && parent1 != parent0) {
                stack[sp].Id = parent1;
                stack[sp].Expanded = 0u;
                stack[sp].HasPs = 0u;
                stack[sp].PsPa = 0ULL;
                sp++;
            }
            if (parent0 != 0u && parent0 != fr.Id) {
                stack[sp].Id = parent0;
                stack[sp].Expanded = 0u;
                stack[sp].HasPs = 0u;
                stack[sp].PsPa = 0ULL;
                sp++;
            }
        }
    }

    uint32_t outCount = (orderedCount < maxPas) ? orderedCount : maxPas;
    for (uint32_t i = 0u; i < outCount; ++i)
        outPsPas[i] = orderedPas[i];
    return outCount;
}

typedef struct _APPLE_ADT_DP2HDMI_INFO {
    uint32_t Valid;

    /* SMC power/reset keys from /arm-io/dp2hdmi-gpio0 (pKW4 or pKW8). */
    uint32_t Dp2HdmiPwrValid;
    uint32_t Dp2HdmiPwrIs64;
    uint32_t Dp2HdmiPwrKey;
    uint32_t Dp2HdmiPwrLo;
    uint32_t Dp2HdmiPwrHi;

    uint32_t HdmiPwrValid;
    uint32_t HdmiPwrIs64;
    uint32_t HdmiPwrKey;
    uint32_t HdmiPwrLo;
    uint32_t HdmiPwrHi;

    uint32_t ResetValid;
    uint32_t ResetIs64;
    uint32_t ResetKey;
    uint32_t ResetLo;
    uint32_t ResetHi;

    /* HPD GPIO pin from /arm-io/dp2hdmi-gpio0 function-hdmi_hpd. */
    uint32_t HpdValid;
    uint32_t HpdGpioPhandle;
    uint32_t HpdGpioPin;
    uint64_t HpdGpioPa;
    uint64_t HpdGpioSize;

    /* Fixed-HDMI ATCPHY node (/arm-io/atc-phy{p} with port-type == 6). */
    uint32_t AtcPortValid;
    uint32_t AtcPortIndex;
    uint32_t AtcPlugOrientation;
    uint32_t AtcUnsupportedLayout;
    uint32_t AtcUnsupportedPortIndex;
    uint32_t AtcUnsupportedRegCount;
    uint64_t AtcCorePa;
    uint64_t AtcCoreSize;
    uint64_t AtcAxi2afPa;
    uint64_t AtcAxi2afSize;
    uint64_t AtcDpXbarPa;
    uint64_t AtcDpXbarSize;
    uint32_t AtcClockGateCount;
    uint32_t AtcClockGates[APPLE_ADT_DP2HDMI_MAX_GATES];
    uint32_t AtcPmgrPsCount;
    uint64_t AtcPmgrPsPas[APPLE_ADT_PMGR_MAX_CHAIN];
} APPLE_ADT_DP2HDMI_INFO;

typedef struct _APPLE_ADT_DP2HDMI_WALK_CTX {
    APPLE_ADT_DP2HDMI_INFO *Out;
    APPLE_ADT_ARMIO_ROOT Root;

    /* Per-atc-phy candidate slots */
    uint32_t AtcPortType[APPLE_ADT_USB_MAX_PORTS];
    uint32_t AtcPlugOrient[APPLE_ADT_USB_MAX_PORTS];
    uint32_t AtcRegCount[APPLE_ADT_USB_MAX_PORTS];
    uint32_t AtcLayoutValid[APPLE_ADT_USB_MAX_PORTS];
    uint64_t AtcCoreBus[APPLE_ADT_USB_MAX_PORTS];
    uint64_t AtcCoreSpan[APPLE_ADT_USB_MAX_PORTS];
    uint64_t AtcAxi2afBus[APPLE_ADT_USB_MAX_PORTS];
    uint64_t AtcAxi2afSz[APPLE_ADT_USB_MAX_PORTS];
    uint64_t AtcDpXbarBus[APPLE_ADT_USB_MAX_PORTS];
    uint64_t AtcDpXbarSz[APPLE_ADT_USB_MAX_PORTS];
    uint32_t AtcGateCount[APPLE_ADT_USB_MAX_PORTS];
    uint32_t AtcGates[APPLE_ADT_USB_MAX_PORTS][APPLE_ADT_DP2HDMI_MAX_GATES];

    /* Pass 2: resolve HPD GPIO phandle -> reg */
    uint32_t Pass;
    uint32_t CurGpioMatched;
    uint64_t CurGpioBus;
    uint64_t CurGpioSz;
} APPLE_ADT_DP2HDMI_WALK_CTX;

static __inline void
AppleAdtParseSmcFunc(
    const uint8_t *val,
    uint32_t size,
    uint32_t *outValid,
    uint32_t *outIs64,
    uint32_t *outKey,
    uint32_t *outLo,
    uint32_t *outHi)
{
    uint32_t tag;
    if (!val || size < 16u)
        return;
    tag = AppleAdtRd32(val + 4u);
    if (tag == 0x704b5734u /* 'pKW4' */) {
        *outValid = 1u;
        *outIs64  = 0u;
        *outKey   = AppleAdtRd32(val + 8u);
        *outLo    = AppleAdtRd32(val + 12u);
        *outHi    = 0u;
    } else if (tag == 0x704b5738u /* 'pKW8' */ && size >= 20u) {
        *outValid = 1u;
        *outIs64  = 1u;
        *outKey   = AppleAdtRd32(val + 8u);
        *outLo    = AppleAdtRd32(val + 12u);
        *outHi    = AppleAdtRd32(val + 16u);
    }
}

static __inline int
AppleAdtDp2HdmiCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_ADT_DP2HDMI_WALK_CTX *w = (APPLE_ADT_DP2HDMI_WALK_CTX *)userCtx;
    APPLE_ADT_DP2HDMI_INFO *o = w->Out;
    uint32_t idx = 0u;
    (void)propRawSize;

    if (depth == 1u) {
        if (w->Pass == 0u) {
            (void)AppleAdtHandleArmIoRootProp(&w->Root, path, pathLen, depth,
                                              propName, propVal, propSize);
        }
        return 1;
    }

    if (depth != 2u || !AppleAdtStrEq(path[1], pathLen[1], "arm-io"))
        return 1;

    if (w->Pass == 0u) {
        if (AppleAdtStrEq(path[2], pathLen[2], "dp2hdmi-gpio0") ||
            AppleAdtStrEq(path[2], pathLen[2], "dp2hdmi-gpio")) {
            if (AppleAdtStrEq(propName, 32u, "function-dp2hdmi_pwr_en")) {
                AppleAdtParseSmcFunc(propVal, propSize,
                    &o->Dp2HdmiPwrValid, &o->Dp2HdmiPwrIs64,
                    &o->Dp2HdmiPwrKey, &o->Dp2HdmiPwrLo, &o->Dp2HdmiPwrHi);
            } else if (AppleAdtStrEq(propName, 32u, "function-hdmi_pwr_en")) {
                AppleAdtParseSmcFunc(propVal, propSize,
                    &o->HdmiPwrValid, &o->HdmiPwrIs64,
                    &o->HdmiPwrKey, &o->HdmiPwrLo, &o->HdmiPwrHi);
            } else if (AppleAdtStrEq(propName, 32u, "function-reset")) {
                AppleAdtParseSmcFunc(propVal, propSize,
                    &o->ResetValid, &o->ResetIs64,
                    &o->ResetKey, &o->ResetLo, &o->ResetHi);
            } else if (AppleAdtStrEq(propName, 32u, "function-hdmi_hpd") &&
                       propSize >= 12u && AppleAdtRd32(propVal + 4u) == 0x4750494fu /* 'GPIO' */) {
                o->HpdGpioPhandle = AppleAdtRd32(propVal + 0u);
                o->HpdGpioPin     = AppleAdtRd32(propVal + 8u);
            }
        } else if (AppleAdtMatchIndexedNode(path[2], pathLen[2], "atc-phy",
                                            APPLE_ADT_USB_MAX_PORTS, &idx)) {
            if (AppleAdtStrEq(propName, 32u, "port-type") && propSize >= 4u) {
                w->AtcPortType[idx] = AppleAdtRd32(propVal);
            } else if (AppleAdtStrEq(propName, 32u, "atc-plug-orientation") && propSize >= 4u) {
                w->AtcPlugOrient[idx] = AppleAdtRd32(propVal);
            } else if (AppleAdtStrEq(propName, 32u, "reg")) {
                /*
                 * Only engage on the verified 30-entry T6030/T8122 atc-phy reg[] layout:
                 *   reg[2]  = core + 0x44000 (>= 0x4000, ATC_FABRIC)
                 *   reg[3]  = core + 0x00000 (>= 0x4000, ACIOPHY_TOP, 4 KiB aligned)
                 *   reg[14] = core + 0x07000 (>= 0x4000, TX_DP_CTRL0)
                 *   reg[25] = core + 0x16000 (>= 0x4000, AUX_TOP)
                 *   reg[28] = core + 0x20000 (>= 0x4000, ATCPHY_POWER_CTRL)
                 *   reg[2..28] all lie within [core, core + 0x4C000]
                 *   reg[29] = axi2af (>= 0x8000, 4 KiB aligned)
                 * Other layouts (e.g. 28-entry T6020 or 44-entry T604x/T605x) are skipped.
                 */
                w->AtcRegCount[idx] = propSize / 16u;
                w->AtcLayoutValid[idx] = 0u;
                if (propSize == 30u * 16u) {
                    uint64_t coreBase   = AppleAdtRd64(propVal + 3u * 16u);
                    uint64_t coreSize   = AppleAdtRd64(propVal + 3u * 16u + 8u);
                    uint64_t fabBase    = AppleAdtRd64(propVal + 2u * 16u);
                    uint64_t fabSize    = AppleAdtRd64(propVal + 2u * 16u + 8u);
                    uint64_t dpCtrlBase = AppleAdtRd64(propVal + 14u * 16u);
                    uint64_t dpCtrlSize = AppleAdtRd64(propVal + 14u * 16u + 8u);
                    uint64_t auxBase    = AppleAdtRd64(propVal + 25u * 16u);
                    uint64_t auxSize    = AppleAdtRd64(propVal + 25u * 16u + 8u);
                    uint64_t pwrBase    = AppleAdtRd64(propVal + 28u * 16u);
                    uint64_t pwrSize    = AppleAdtRd64(propVal + 28u * 16u + 8u);
                    uint64_t axiBase    = AppleAdtRd64(propVal + 29u * 16u);
                    uint64_t axiSize    = AppleAdtRd64(propVal + 29u * 16u + 8u);
                    if (coreBase != 0ULL && (coreBase & 0xFFFULL) == 0ULL && coreSize >= 0x4000ULL &&
                        fabBase == coreBase + 0x44000ULL && fabSize >= 0x4000ULL &&
                        dpCtrlBase == coreBase + 0x07000ULL && dpCtrlSize >= 0x4000ULL &&
                        auxBase == coreBase + 0x16000ULL && auxSize >= 0x4000ULL &&
                        pwrBase == coreBase + 0x20000ULL && pwrSize >= 0x4000ULL &&
                        axiBase != 0ULL && (axiBase & 0xFFFULL) == 0ULL && axiSize >= 0x8000ULL) {
                        uint64_t maxEnd = coreBase + coreSize;
                        int boundsOk = 1;
                        for (uint32_t r = 2u; r <= 28u; ++r) {
                            uint64_t rAddr = AppleAdtRd64(propVal + r * 16u);
                            uint64_t rSize = AppleAdtRd64(propVal + r * 16u + 8u);
                            uint64_t rEnd  = rAddr + rSize;
                            if (rSize == 0ULL || rEnd < rAddr ||
                                rAddr < coreBase || rEnd > coreBase + 0x4C000ULL) {
                                boundsOk = 0;
                                break;
                            }
                            if (rEnd > maxEnd)
                                maxEnd = rEnd;
                        }
                        if (boundsOk && (maxEnd - coreBase) >= 0x48000ULL) {
                            w->AtcCoreBus[idx]     = coreBase;
                            w->AtcCoreSpan[idx]    = maxEnd - coreBase;
                            w->AtcAxi2afBus[idx]   = axiBase;
                            w->AtcAxi2afSz[idx]    = axiSize;
                            w->AtcLayoutValid[idx] = 1u;
                        }
                    }
                }
            } else if (AppleAdtStrEq(propName, 32u, "clock-gates") && propSize >= 4u) {
                uint32_t n = propSize / 4u;
                if (n > APPLE_ADT_DP2HDMI_MAX_GATES)
                    n = APPLE_ADT_DP2HDMI_MAX_GATES;
                w->AtcGateCount[idx] = n;
                for (uint32_t g = 0u; g < n; ++g)
                    w->AtcGates[idx][g] = AppleAdtRd32(propVal + g * 4u);
            }
        } else if (pathLen[2] >= 11u &&
                   path[2][0] == 'a' && path[2][1] == 't' && path[2][2] == 'c' &&
                   path[2][3] >= '0' && path[2][3] <= '3' &&
                   AppleAdtStrEq(path[2] + 4, pathLen[2] - 4u, "-dpxbar")) {
            idx = (uint32_t)(path[2][3] - '0');
            if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u) {
                w->AtcDpXbarBus[idx] = AppleAdtRd64(propVal + 0u);
                w->AtcDpXbarSz[idx]  = AppleAdtRd64(propVal + 8u);
            }
        }
    } else if (o->HpdGpioPhandle != 0u) {
        /* Pass 1: find the /arm-io node whose AAPL,phandle matches HpdGpioPhandle. */
        if (AppleAdtStrEq(propName, 32u, "name")) {
            w->CurGpioMatched = 0u;
            w->CurGpioBus = 0ULL;
            w->CurGpioSz  = 0ULL;
        } else if (AppleAdtStrEq(propName, 32u, "AAPL,phandle") && propSize >= 4u) {
            if (AppleAdtRd32(propVal) == o->HpdGpioPhandle) {
                w->CurGpioMatched = 1u;
                if (w->CurGpioSz != 0ULL) {
                    o->HpdGpioPa   = AppleAdtTranslateArmIoAddr(w->Root.Ranges, w->Root.RangeCount, w->CurGpioBus, w->CurGpioSz);
                    o->HpdGpioSize = w->CurGpioSz;
                    o->HpdValid    = 1u;
                    return 0;
                }
            }
        } else if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u) {
            w->CurGpioBus = AppleAdtRd64(propVal + 0u);
            w->CurGpioSz  = AppleAdtRd64(propVal + 8u);
            if (w->CurGpioMatched && w->CurGpioSz != 0ULL) {
                o->HpdGpioPa   = AppleAdtTranslateArmIoAddr(w->Root.Ranges, w->Root.RangeCount, w->CurGpioBus, w->CurGpioSz);
                o->HpdGpioSize = w->CurGpioSz;
                o->HpdValid    = 1u;
                return 0;
            }
        }
    }
    return 1;
}

static __inline int
AppleAdtQueryDp2Hdmi(const uint8_t *buf, uint32_t size, APPLE_ADT_DP2HDMI_INFO *out)
{
    APPLE_ADT_DP2HDMI_WALK_CTX w;
    uint8_t *p;

    if (!buf || size < 64u || !out)
        return 0;
    p = (uint8_t *)out;
    for (size_t i = 0; i < sizeof(*out); ++i)
        p[i] = 0u;
    p = (uint8_t *)&w;
    for (size_t i = 0; i < sizeof(w); ++i)
        p[i] = 0u;
    w.Out = out;

    w.Pass = 0u;
    (void)AppleAdtWalkProps(buf, size, AppleAdtDp2HdmiCallback, &w);

    if (out->HpdGpioPhandle != 0u) {
        w.Pass = 1u;
        (void)AppleAdtWalkProps(buf, size, AppleAdtDp2HdmiCallback, &w);
    }

    for (uint32_t idx = 0u; idx < APPLE_ADT_USB_MAX_PORTS; ++idx) {
        if (w.AtcPortType[idx] != 6u)
            continue;
        if (!w.AtcLayoutValid[idx] || w.AtcCoreBus[idx] == 0ULL || w.AtcCoreSpan[idx] < 0x48000ULL) {
            if (!out->AtcUnsupportedLayout) {
                out->AtcUnsupportedLayout    = 1u;
                out->AtcUnsupportedPortIndex = idx;
                out->AtcUnsupportedRegCount  = w.AtcRegCount[idx];
            }
            continue;
        }
        {
            uint64_t corePa = AppleAdtTranslateArmIoAddr(
                w.Root.Ranges, w.Root.RangeCount, w.AtcCoreBus[idx], w.AtcCoreSpan[idx]);
            uint64_t axiSz  = 0x8000ULL;
            uint64_t axiPa  = AppleAdtTranslateArmIoAddr(
                w.Root.Ranges, w.Root.RangeCount, w.AtcAxi2afBus[idx], axiSz);
            if (corePa == 0ULL || axiPa == 0ULL) {
                if (!out->AtcUnsupportedLayout) {
                    out->AtcUnsupportedLayout    = 1u;
                    out->AtcUnsupportedPortIndex = idx;
                    out->AtcUnsupportedRegCount  = w.AtcRegCount[idx];
                }
                continue;
            }
            out->AtcPortValid       = 1u;
            out->AtcPortIndex       = idx;
            out->AtcPlugOrientation = w.AtcPlugOrient[idx];
            out->AtcCoreSize        = w.AtcCoreSpan[idx];
            out->AtcCorePa          = corePa;
            out->AtcAxi2afSize      = axiSz;
            out->AtcAxi2afPa        = axiPa;
            if (w.AtcDpXbarBus[idx] != 0ULL && w.AtcDpXbarSz[idx] != 0ULL) {
                out->AtcDpXbarSize = w.AtcDpXbarSz[idx];
                out->AtcDpXbarPa   = AppleAdtTranslateArmIoAddr(w.Root.Ranges, w.Root.RangeCount, w.AtcDpXbarBus[idx], w.AtcDpXbarSz[idx]);
            }
            out->AtcClockGateCount = w.AtcGateCount[idx];
            for (uint32_t g = 0u; g < w.AtcGateCount[idx]; ++g) {
                uint64_t chain[APPLE_ADT_PMGR_MAX_CHAIN];
                uint32_t cnt;
                out->AtcClockGates[g] = w.AtcGates[idx][g];
                cnt = AppleAdtResolvePmgrPsChain(buf, size, w.AtcGates[idx][g], chain, APPLE_ADT_PMGR_MAX_CHAIN);
                for (uint32_t c = 0u; c < cnt; ++c) {
                    int dup = 0;
                    for (uint32_t e = 0u; e < out->AtcPmgrPsCount; ++e) {
                        if (out->AtcPmgrPsPas[e] == chain[c]) { dup = 1; break; }
                    }
                    if (!dup && out->AtcPmgrPsCount < APPLE_ADT_PMGR_MAX_CHAIN)
                        out->AtcPmgrPsPas[out->AtcPmgrPsCount++] = chain[c];
                }
            }
            break;
        }
    }

    if ((out->Dp2HdmiPwrValid && out->HdmiPwrValid) || out->AtcPortValid) {
        out->Valid = 1u;
        return 1;
    }
    return 0;
}

typedef struct _APPLE_ADT_MTP_RESET_INFO {
    uint32_t AfeResetValid;
    uint32_t AfeResetIs64;
    uint32_t AfeResetKey;
    uint32_t AfeResetLo;
    uint32_t AfeResetHi;

    uint32_t StmResetValid;
    uint32_t StmResetIs64;
    uint32_t StmResetKey;
    uint32_t StmResetLo;
    uint32_t StmResetHi;
} APPLE_ADT_MTP_RESET_INFO;

static __inline int
AppleAdtMtpResetCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_ADT_MTP_RESET_INFO *o = (APPLE_ADT_MTP_RESET_INFO *)userCtx;
    (void)propRawSize;

    if (depth == 4u &&
        AppleAdtStrEq(path[1], pathLen[1], "arm-io") &&
        AppleAdtStrEq(path[2], pathLen[2], "dockchannel-mtp") &&
        AppleAdtStrEq(path[3], pathLen[3], "mtp-transport")) {
        if (AppleAdtStrEq(path[4], pathLen[4], "multi-touch") &&
            AppleAdtStrEq(propName, 32u, "function-afe-reset")) {
            AppleAdtParseSmcFunc(propVal, propSize,
                &o->AfeResetValid, &o->AfeResetIs64,
                &o->AfeResetKey, &o->AfeResetLo, &o->AfeResetHi);
        } else if (AppleAdtStrEq(path[4], pathLen[4], "stm") &&
                   AppleAdtStrEq(propName, 32u, "function-stm-reset")) {
            AppleAdtParseSmcFunc(propVal, propSize,
                &o->StmResetValid, &o->StmResetIs64,
                &o->StmResetKey, &o->StmResetLo, &o->StmResetHi);
        }
    }
    return 1;
}

static __inline int
AppleAdtQueryMtpReset(const uint8_t *buf, uint32_t size, APPLE_ADT_MTP_RESET_INFO *out)
{
    uint8_t *p;

    if (!buf || size < 64u || !out)
        return 0;
    p = (uint8_t *)out;
    for (size_t i = 0; i < sizeof(*out); ++i)
        p[i] = 0u;
    (void)AppleAdtWalkProps(buf, size, AppleAdtMtpResetCallback, out);
    return (out->AfeResetValid || out->StmResetValid) ? 1 : 0;
}

typedef struct _APPLE_ADT_TUNABLE_TRIPLE {
    uint32_t Offset;
    uint32_t Mask;
    uint32_t Value;
} APPLE_ADT_TUNABLE_TRIPLE;

typedef struct _APPLE_ADT_ATCPHY_TUNABLE_WALK {
    uint32_t TargetPort;
    APPLE_ADT_TUNABLE_TRIPLE *AxiOut;
    uint32_t AxiCap;
    uint32_t AxiCount;
    APPLE_ADT_TUNABLE_TRIPLE *CmnOut;
    uint32_t CmnCap;
    uint32_t CmnCount;
} APPLE_ADT_ATCPHY_TUNABLE_WALK;

static __inline void
AppleAdtAppendCompactTunables(
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t regOffset,
    uint32_t regSize,
    APPLE_ADT_TUNABLE_TRIPLE *out,
    uint32_t cap,
    uint32_t *count)
{
    uint32_t n = propSize / 12u;
    if (!propVal || !out || !count)
        return;
    for (uint32_t i = 0u; i < n && *count < cap; ++i) {
        uint32_t loc = AppleAdtRd32(propVal + i * 12u + 0u);
        uint32_t msk = AppleAdtRd32(propVal + i * 12u + 4u);
        uint32_t val = AppleAdtRd32(propVal + i * 12u + 8u);
        uint32_t off = loc & 0x00FFFFFFu;
        uint32_t width = loc >> 24;
        if ((width != 0u && width != 32u) || (off & 3u) != 0u || off + 4u > regSize)
            continue;
        out[*count].Offset = regOffset + off;
        out[*count].Mask   = msk;
        out[*count].Value  = val;
        (*count)++;
    }
}

static __inline int
AppleAdtAtcPhyDpTunablesCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_ADT_ATCPHY_TUNABLE_WALK *w = (APPLE_ADT_ATCPHY_TUNABLE_WALK *)userCtx;
    uint32_t idx = 0u;
    (void)propRawSize;

    if (depth != 2u || !AppleAdtStrEq(path[1], pathLen[1], "arm-io"))
        return 1;
    if (!AppleAdtMatchIndexedNode(path[2], pathLen[2], "atc-phy", APPLE_ADT_USB_MAX_PORTS, &idx) ||
        idx != w->TargetPort)
        return 1;

    static const struct {
        const char *Name;
        uint32_t RegOff;
        uint32_t RegSize;
        uint8_t  IsAxi;
    } kDpSpecs[] = {
        { "tunable_ATC0AXI2AF",         0x00000u, 0x08000u, 1u },
        { "tunable_ATC_FABRIC",         0x44000u, 0x04000u, 0u },
        { "tunable_CIO3PLL_CORE",       0x02A00u, 0x00200u, 0u },
        { "tunable_CIO3PLL_TOP",        0x02800u, 0x00200u, 0u },
        { "tunable_ACIOPHY_LANE_USBC0", 0x05000u, 0x01000u, 0u },
        { "tunable_ACIOPHY_PLL_TOP",    0x01000u, 0x04000u, 0u },
        { "tunable_ACIOPHY_TOP",        0x00000u, 0x04000u, 0u },
        { "tunable_AUSCMN_DIG",         0x00800u, 0x00200u, 0u },
        { "tunable_AUSPLL_CORE",        0x02200u, 0x04000u, 0u },
        { "tunable_AUX_TOP",            0x16000u, 0x04000u, 0u },
        { "tunable_AUSCMN_SHM",         0x00A00u, 0x00200u, 0u },
        { "tunable_CLKMON_CFG",         0x02600u, 0x00100u, 0u },
        { "tunable_CIO_SHIM",           0x04000u, 0x04000u, 0u },
    };

    for (size_t i = 0; i < sizeof(kDpSpecs) / sizeof(kDpSpecs[0]); ++i) {
        if (AppleAdtStrEq(propName, 32u, kDpSpecs[i].Name)) {
            if (kDpSpecs[i].IsAxi) {
                AppleAdtAppendCompactTunables(
                    propVal, propSize, kDpSpecs[i].RegOff, kDpSpecs[i].RegSize,
                    w->AxiOut, w->AxiCap, &w->AxiCount);
            } else {
                AppleAdtAppendCompactTunables(
                    propVal, propSize, kDpSpecs[i].RegOff, kDpSpecs[i].RegSize,
                    w->CmnOut, w->CmnCap, &w->CmnCount);
            }
            break;
        }
    }
    return 1;
}

static __inline void
AppleAdtQueryAtcPhyDpTunables(
    const uint8_t *buf,
    uint32_t size,
    uint32_t portIndex,
    APPLE_ADT_TUNABLE_TRIPLE *axiOut,
    uint32_t axiCap,
    uint32_t *axiCount,
    APPLE_ADT_TUNABLE_TRIPLE *cmnOut,
    uint32_t cmnCap,
    uint32_t *cmnCount)
{
    APPLE_ADT_ATCPHY_TUNABLE_WALK w;
    w.TargetPort = portIndex;
    w.AxiOut     = axiOut;
    w.AxiCap     = axiCap;
    w.AxiCount   = 0u;
    w.CmnOut     = cmnOut;
    w.CmnCap     = cmnCap;
    w.CmnCount   = 0u;
    if (buf && size >= 64u)
        (void)AppleAdtWalkProps(buf, size, AppleAdtAtcPhyDpTunablesCallback, &w);
    if (axiCount)
        *axiCount = w.AxiCount;
    if (cmnCount)
        *cmnCount = w.CmnCount;
}

/* -------------------------------------------------------------------------
 * Live-ADT SIO + external DP/HDMI audio discovery (T6030 / M1-M3 SIO-DMA).
 * ------------------------------------------------------------------------- */

#define APPLE_ADT_SIO_MAX_SEGMENTS    8u
#define APPLE_ADT_SIO_MAX_TUNABLES    512u
#define APPLE_ADT_SIO_MAX_MAP_RANGE   256u
#define APPLE_ADT_SIO_MAX_DMASHIM     512u
#define APPLE_ADT_SIO_MAX_DEVTYPE     256u
#define APPLE_ADT_SIO_MAX_PMGR_PAS    16u
#define APPLE_ADT_SIO_MAX_DP_PORTS    4u

typedef struct _APPLE_ADT_SIO_SEGMENT {
    uint64_t Phys;
    uint64_t Remap;
    uint32_t Size;
    uint32_t Flags;
} APPLE_ADT_SIO_SEGMENT;

typedef struct _APPLE_ADT_SIO_DP_PORT {
    uint32_t Valid;
    uint32_t Phandle;
    uint32_t DmaChan;
    uint32_t DataShape;
    uint32_t Fifo;
    uint32_t Threshold;
    uint32_t PowerGateId;
    uint32_t PmgrPsCount;
    uint64_t PmgrPsPas[APPLE_ADT_PMGR_MAX_CHAIN];
} APPLE_ADT_SIO_DP_PORT;

typedef struct _APPLE_ADT_SIO_DPAUDIO_INFO {
    uint32_t Valid;
    uint32_t ChipId;

    uint64_t SioAscPa;
    uint64_t SioAscSize;
    uint32_t SioIrqs[4];
    uint32_t SioIrqCount;
    uint32_t SioPowerGateId;

    uint64_t SioDartPa;
    uint64_t SioDartSize;
    uint32_t SioDartSid;
    uint32_t SioDartIsT8110;

    uint32_t SegmentCount;
    APPLE_ADT_SIO_SEGMENT Segments[APPLE_ADT_SIO_MAX_SEGMENTS];

    uint32_t TunablesLen;
    uint8_t  Tunables[APPLE_ADT_SIO_MAX_TUNABLES];
    uint32_t MapRangeLen;
    uint8_t  MapRange[APPLE_ADT_SIO_MAX_MAP_RANGE];
    uint32_t DmashimLen;
    uint8_t  Dmashim[APPLE_ADT_SIO_MAX_DMASHIM];
    uint32_t DeviceTypeLen;
    uint8_t  DeviceType[APPLE_ADT_SIO_MAX_DEVTYPE];

    uint32_t SioPmgrPsCount;
    uint64_t SioPmgrPsPas[APPLE_ADT_SIO_MAX_PMGR_PAS];

    uint32_t DcpExtAudioPhandle[APPLE_ADT_SIO_MAX_DP_PORTS];
    APPLE_ADT_SIO_DP_PORT Ports[APPLE_ADT_SIO_MAX_DP_PORTS];
} APPLE_ADT_SIO_DPAUDIO_INFO;

static __inline uint32_t
AppleAdtResolvePmgrPsChainByName(
    const uint8_t *buf,
    uint32_t size,
    const char *devName,
    uint64_t *outPsPas,
    uint32_t maxPas)
{
    APPLE_ADT_PMGR_QUERY q;
    uint8_t *raw = (uint8_t *)&q;
    uint32_t devCount;
    uint16_t foundId2 = 0u;

    if (!buf || size < 64u || !devName || !outPsPas || maxPas == 0u)
        return 0u;
    for (size_t i = 0; i < sizeof(q); ++i)
        raw[i] = 0u;

    (void)AppleAdtWalkProps(buf, size, AppleAdtPmgrQueryCallback, &q);
    if (!q.PmgrDevices || q.PmgrDevicesSize < 48u)
        return 0u;

    devCount = q.PmgrDevicesSize / 48u;
    for (uint32_t d = 0u; d < devCount; ++d) {
        const uint8_t *e = q.PmgrDevices + d * 48u;
        uint8_t flags = e[0];
        if ((flags & 0x10u) != 0u)
            continue;
        if (AppleAdtStrEq((const char *)(e + 32u), 16u, devName)) {
            foundId2 = (uint16_t)((uint32_t)e[26] | ((uint32_t)e[27] << 8));
            break;
        }
    }
    if (foundId2 == 0u)
        return 0u;
    return AppleAdtResolvePmgrPsChain(buf, size, (uint32_t)foundId2, outPsPas, maxPas);
}

static __inline void
AppleAdtAppendUniquePa(uint64_t *dst, uint32_t *count, uint32_t cap, uint64_t pa)
{
    if (!dst || !count || pa == 0ULL)
        return;
    for (uint32_t i = 0u; i < *count; ++i) {
        if (dst[i] == pa)
            return;
    }
    if (*count < cap)
        dst[(*count)++] = pa;
}

typedef struct _APPLE_ADT_SIO_WALK_CTX {
    APPLE_ADT_SIO_DPAUDIO_INFO *Out;
    APPLE_ADT_ARMIO_ROOT Root;
    uint64_t SioAscBus;
    uint64_t SioDartBus;

    /* Per-/arm-io/dp-audio{0..7} entries collected in a single pass */
    APPLE_ADT_SIO_DP_PORT DpAudioNodes[8];
} APPLE_ADT_SIO_WALK_CTX;

static __inline int
AppleAdtSioDpAudioCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_ADT_SIO_WALK_CTX *w = (APPLE_ADT_SIO_WALK_CTX *)userCtx;
    APPLE_ADT_SIO_DPAUDIO_INFO *o = w->Out;
    uint32_t idx = 0u;
    (void)propRawSize;

    if (depth == 1u) {
        (void)AppleAdtHandleArmIoRootProp(&w->Root, path, pathLen, depth,
                                          propName, propVal, propSize);
        return 1;
    }
    if (depth < 2u || !AppleAdtStrEq(path[1], pathLen[1], "arm-io"))
        return 1;

    if (depth == 2u) {
        if (AppleAdtStrEq(path[2], pathLen[2], "sio")) {
            if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u) {
                w->SioAscBus  = AppleAdtRd64(propVal + 0u);
                o->SioAscSize = AppleAdtRd64(propVal + 8u);
            } else if (AppleAdtStrEq(propName, 32u, "interrupts") && propSize >= 4u) {
                uint32_t n = propSize / 4u;
                if (n > 4u) n = 4u;
                o->SioIrqCount = n;
                for (uint32_t i = 0u; i < n; ++i)
                    o->SioIrqs[i] = AppleAdtRd32(propVal + i * 4u);
            } else if (AppleAdtStrEq(propName, 32u, "power-gates") && propSize >= 4u) {
                o->SioPowerGateId = AppleAdtRd32(propVal);
            } else if (AppleAdtStrEq(propName, 32u, "segment-ranges") && propSize >= 32u) {
                uint32_t n = propSize / 32u;
                if (n > APPLE_ADT_SIO_MAX_SEGMENTS) n = APPLE_ADT_SIO_MAX_SEGMENTS;
                o->SegmentCount = n;
                for (uint32_t i = 0u; i < n; ++i) {
                    const uint8_t *s = propVal + i * 32u;
                    o->Segments[i].Phys  = AppleAdtRd64(s + 0u);
                    o->Segments[i].Remap = AppleAdtRd64(s + 16u);
                    o->Segments[i].Size  = AppleAdtRd32(s + 24u);
                    o->Segments[i].Flags = AppleAdtRd32(s + 28u);
                }
            } else if (AppleAdtStrEq(propName, 32u, "asio-ascwrap-tunables") &&
                       propSize <= APPLE_ADT_SIO_MAX_TUNABLES) {
                o->TunablesLen = propSize;
                for (uint32_t i = 0u; i < propSize; ++i)
                    o->Tunables[i] = propVal[i];
            } else if (AppleAdtStrEq(propName, 32u, "map-range") &&
                       propSize <= APPLE_ADT_SIO_MAX_MAP_RANGE) {
                o->MapRangeLen = propSize;
                for (uint32_t i = 0u; i < propSize; ++i)
                    o->MapRange[i] = propVal[i];
            } else if (AppleAdtStrEq(propName, 32u, "dmashim") &&
                       propSize <= APPLE_ADT_SIO_MAX_DMASHIM) {
                o->DmashimLen = propSize;
                for (uint32_t i = 0u; i < propSize; ++i)
                    o->Dmashim[i] = propVal[i];
            } else if (AppleAdtStrEq(propName, 32u, "device-type") &&
                       propSize <= APPLE_ADT_SIO_MAX_DEVTYPE) {
                o->DeviceTypeLen = propSize;
                for (uint32_t i = 0u; i < propSize; ++i)
                    o->DeviceType[i] = propVal[i];
            }
        } else if (AppleAdtStrEq(path[2], pathLen[2], "dart-sio")) {
            if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u) {
                w->SioDartBus  = AppleAdtRd64(propVal + 0u);
                o->SioDartSize = AppleAdtRd64(propVal + 8u);
            } else if (AppleAdtStrEq(propName, 32u, "compatible")) {
                if (AppleAdtCompatListContains(propVal, propSize, "dart,t8110"))
                    o->SioDartIsT8110 = 1u;
            }
        } else if (AppleAdtMatchIndexedNode(path[2], pathLen[2], "dcpext",
                                            APPLE_ADT_SIO_MAX_DP_PORTS, &idx)) {
            if (AppleAdtStrEq(propName, 32u, "audio") && propSize >= 4u) {
                o->DcpExtAudioPhandle[idx] = AppleAdtRd32(propVal);
            }
        } else if (AppleAdtMatchIndexedNode(path[2], pathLen[2], "dp-audio", 8u, &idx)) {
            APPLE_ADT_SIO_DP_PORT *dp = &w->DpAudioNodes[idx];
            if (AppleAdtStrEq(propName, 32u, "AAPL,phandle") && propSize >= 4u) {
                dp->Phandle = AppleAdtRd32(propVal);
            } else if (AppleAdtStrEq(propName, 32u, "dma-channels") && propSize >= 20u) {
                dp->DmaChan   = AppleAdtRd32(propVal + 0u);
                dp->DataShape = AppleAdtRd32(propVal + 4u);
                dp->Fifo      = AppleAdtRd32(propVal + 12u);
                dp->Threshold = AppleAdtRd32(propVal + 16u);
                dp->Valid     = (dp->DmaChan != 0u) ? 1u : 0u;
            } else if (AppleAdtStrEq(propName, 32u, "power-gates") && propSize >= 4u) {
                dp->PowerGateId = AppleAdtRd32(propVal);
            }
        }
    } else if (depth == 3u &&
               AppleAdtStrEq(path[2], pathLen[2], "dart-sio") &&
               AppleAdtStrEq(path[3], pathLen[3], "mapper-sio")) {
        if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 4u) {
            o->SioDartSid = AppleAdtRd32(propVal);
        }
    }
    return 1;
}

static __inline int
AppleAdtQuerySioDpAudio(const uint8_t *buf, uint32_t size, APPLE_ADT_SIO_DPAUDIO_INFO *out)
{
    APPLE_ADT_SIO_WALK_CTX w;
    uint8_t *p;
    uint64_t chain[APPLE_ADT_PMGR_MAX_CHAIN];
    uint32_t cnt;
    uint32_t validPorts = 0u;

    if (!buf || size < 64u || !out)
        return 0;
    p = (uint8_t *)out;
    for (size_t i = 0; i < sizeof(*out); ++i)
        p[i] = 0u;
    p = (uint8_t *)&w;
    for (size_t i = 0; i < sizeof(w); ++i)
        p[i] = 0u;
    w.Out = out;

    (void)AppleAdtWalkProps(buf, size, AppleAdtSioDpAudioCallback, &w);
    out->ChipId = w.Root.ChosenChipId;
    if (out->SioAscSize == 0ULL || out->SioDartSize == 0ULL || out->DmashimLen == 0u)
        return 0;

    out->SioAscPa  = AppleAdtTranslateArmIoAddr(w.Root.Ranges, w.Root.RangeCount, w.SioAscBus, out->SioAscSize);
    out->SioDartPa = AppleAdtTranslateArmIoAddr(w.Root.Ranges, w.Root.RangeCount, w.SioDartBus, out->SioDartSize);
    if (out->SioAscPa == 0ULL || out->SioDartPa == 0ULL)
        return 0;

    /* Match each dcpext{0..3} audio phandle to its /arm-io/dp-audio{N} node. */
    for (uint32_t s = 0u; s < APPLE_ADT_SIO_MAX_DP_PORTS; ++s) {
        if (out->DcpExtAudioPhandle[s] == 0u)
            continue;
        for (uint32_t n = 0u; n < 8u; ++n) {
            if (w.DpAudioNodes[n].Valid && w.DpAudioNodes[n].Phandle == out->DcpExtAudioPhandle[s]) {
                out->Ports[s] = w.DpAudioNodes[n];
                if (out->Ports[s].DataShape == 0u) out->Ports[s].DataShape = 2u;
                if (out->Ports[s].Fifo == 0u)      out->Ports[s].Fifo      = 0x800u;
                if (out->Ports[s].Threshold == 0u) out->Ports[s].Threshold = 0x600u;
                break;
            }
        }
    }

    /* Power-on chain for SIO itself plus DMA shim domains (SPI_P, UART_P, AUDIO_P)
     * required before SIO firmware receives key 0x23 (PARAM_DMASHIM_DATA). */
    if (out->SioPowerGateId != 0u) {
        cnt = AppleAdtResolvePmgrPsChain(buf, size, out->SioPowerGateId, chain, APPLE_ADT_PMGR_MAX_CHAIN);
        for (uint32_t i = 0u; i < cnt; ++i)
            AppleAdtAppendUniquePa(out->SioPmgrPsPas, &out->SioPmgrPsCount, APPLE_ADT_SIO_MAX_PMGR_PAS, chain[i]);
    }
    {
        static const char *const kShimDomains[] = { "SPI_P", "UART_P", "AUDIO_P" };
        for (uint32_t d = 0u; d < 3u; ++d) {
            cnt = AppleAdtResolvePmgrPsChainByName(buf, size, kShimDomains[d], chain, APPLE_ADT_PMGR_MAX_CHAIN);
            for (uint32_t i = 0u; i < cnt; ++i)
                AppleAdtAppendUniquePa(out->SioPmgrPsPas, &out->SioPmgrPsCount, APPLE_ADT_SIO_MAX_PMGR_PAS, chain[i]);
        }
    }

    for (uint32_t s = 0u; s < APPLE_ADT_SIO_MAX_DP_PORTS; ++s) {
        if (out->Ports[s].Valid) {
            validPorts++;
            if (out->Ports[s].PowerGateId != 0u) {
                out->Ports[s].PmgrPsCount = AppleAdtResolvePmgrPsChain(
                    buf, size, out->Ports[s].PowerGateId,
                    out->Ports[s].PmgrPsPas, APPLE_ADT_PMGR_MAX_CHAIN);
            }
        }
    }
    if (validPorts == 0u)
        return 0;

    out->Valid = 1u;
    return 1;
}

/* -------------------------------------------------------------------------
 * Live-ADT MMIO resource discovery for T8152+ ANE (engine, ASCWrap-v8
 * post-office mailbox, PMGR2 PSD, PMGR0/PMGR sub-bank) with /arm-io/ranges
 * translation. Zero allocation, fail-closed on malformed properties.
 * ------------------------------------------------------------------------- */

#define APPLE_ADT_ANE_RES_ENGINE    (1u << 0)
#define APPLE_ADT_ANE_RES_POSTMBOX  (1u << 1)
#define APPLE_ADT_ANE_RES_PSD       (1u << 2)
#define APPLE_ADT_ANE_RES_PMGR0     (1u << 3)
#define APPLE_ADT_ANE_RES_PMGR_SUB  (1u << 4)

typedef struct _APPLE_ADT_ANE_MMIO_RESOURCES {
    uint64_t EnginePa;
    uint64_t EngineSize;
    uint64_t PostOfficeMboxPa;
    uint64_t PsdPa;
    uint64_t Pmgr0Pa;
    uint64_t PmgrSubPa;
    uint32_t ValidMask;
} APPLE_ADT_ANE_MMIO_RESOURCES;

typedef struct _APPLE_ADT_ANE_MMIO_QUERY {
    APPLE_ADT_ARMIO_ROOT Root;

    uint64_t EngineBus;
    uint64_t EngineSize;
    uint32_t HasEngine;

    uint64_t MboxBankBus;
    uint64_t MboxBankSize;
    uint32_t HasMboxBank;
    uint32_t MboxNum;
    uint32_t MboxUsingPostOffice;
    uint32_t MboxUsingAlias;
    uint32_t MboxPropError;

    APPLE_ADT_PMGR_BANKS Pmgr;

    uint64_t PmgrChildBus;
    uint64_t PmgrChildSize;
    uint64_t PmgrChildSubBus;
    uint64_t PmgrChildSubSize;
    uint32_t HasPmgrChild;
    uint32_t HasPmgrChildSub;
} APPLE_ADT_ANE_MMIO_QUERY;

static __inline int
AppleAdtParseBoolProp(const uint8_t *val, uint32_t size, uint32_t *outVal)
{
    if (size == 0u) {
        *outVal = 1u;
        return 1;
    }
    if (size == 4u) {
        *outVal = (AppleAdtRd32(val) != 0u) ? 1u : 0u;
        return 1;
    }
    if (size == 1u) {
        *outVal = (val[0] != 0u) ? 1u : 0u;
        return 1;
    }
    return 0;
}

static __inline int
AppleAdtAneMmioCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_ADT_ANE_MMIO_QUERY *q = (APPLE_ADT_ANE_MMIO_QUERY *)userCtx;
    (void)propRawSize;

    if (depth == 1u) {
        (void)AppleAdtHandleArmIoRootProp(&q->Root, path, pathLen, depth,
                                          propName, propVal, propSize);
        return 1;
    }

    if (depth != 2u || !AppleAdtStrEq(path[1], pathLen[1], "arm-io"))
        return 1;

    if (AppleAdtStrEq(path[2], pathLen[2], "ane") ||
        AppleAdtStrEq(path[2], pathLen[2], "ane0")) {
        if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u) {
            q->EngineBus = AppleAdtRd64(propVal + 0u);
            q->EngineSize = AppleAdtRd64(propVal + 8u);
            q->HasEngine = (q->EngineSize != 0ULL) ? 1u : 0u;
            if (propSize >= 48u) {
                q->MboxBankBus = AppleAdtRd64(propVal + 32u);
                q->MboxBankSize = AppleAdtRd64(propVal + 40u);
                q->HasMboxBank = (q->MboxBankSize >= 0x80ULL) ? 1u : 0u;
            }
        } else if (AppleAdtStrEq(propName, 32u, "msgbox-mailbox-num")) {
            if (propSize == 4u)
                q->MboxNum = AppleAdtRd32(propVal);
            else
                q->MboxPropError = 1u;
        } else if (AppleAdtStrEq(propName, 32u, "msgbox-using-postoffice")) {
            if (!AppleAdtParseBoolProp(propVal, propSize, &q->MboxUsingPostOffice))
                q->MboxPropError = 1u;
        } else if (AppleAdtStrEq(propName, 32u, "msgbox-using-alias")) {
            if (!AppleAdtParseBoolProp(propVal, propSize, &q->MboxUsingAlias))
                q->MboxPropError = 1u;
        }
    } else if (AppleAdtStrEq(path[2], pathLen[2], "pmgr")) {
        AppleAdtHandlePmgrProp(&q->Pmgr, propName, propVal, propSize);
    } else if (AppleAdtStrEq(path[2], pathLen[2], "pmgr-child")) {
        if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u) {
            q->PmgrChildBus = AppleAdtRd64(propVal + 0u);
            q->PmgrChildSize = AppleAdtRd64(propVal + 8u);
            q->HasPmgrChild = (q->PmgrChildSize != 0ULL) ? 1u : 0u;
            if (propSize >= 32u) {
                q->PmgrChildSubBus = AppleAdtRd64(propVal + 16u);
                q->PmgrChildSubSize = AppleAdtRd64(propVal + 24u);
                q->HasPmgrChildSub = (q->PmgrChildSubSize != 0ULL) ? 1u : 0u;
            }
        }
    }
    return 1;
}

static __inline int
AppleAdtQueryAneMmioResources(
    const uint8_t *buf,
    uint32_t size,
    APPLE_ADT_ANE_MMIO_RESOURCES *out)
{
    APPLE_ADT_ANE_MMIO_QUERY q;
    uint8_t *p;

    if (!buf || size < 64u || !out)
        return 0;
    p = (uint8_t *)out;
    for (size_t i = 0u; i < sizeof(*out); ++i)
        p[i] = 0u;
    p = (uint8_t *)&q;
    for (size_t i = 0u; i < sizeof(q); ++i)
        p[i] = 0u;

    if (!AppleAdtWalkProps(buf, size, AppleAdtAneMmioCallback, &q))
        return 0;

    if (q.HasEngine) {
        out->EnginePa = AppleAdtTranslateArmIoAddr(q.Root.Ranges, q.Root.RangeCount,
                                                  q.EngineBus, q.EngineSize);
        out->EngineSize = q.EngineSize;
        if (out->EnginePa != 0ULL)
            out->ValidMask |= APPLE_ADT_ANE_RES_ENGINE;
    }

    if (q.HasMboxBank && !q.MboxPropError && q.MboxNum < 256u) {
        uint64_t bankPa = AppleAdtTranslateArmIoAddr(q.Root.Ranges, q.Root.RangeCount,
                                                    q.MboxBankBus, q.MboxBankSize);
        uint64_t off = (2ULL * (uint64_t)q.MboxNum + (q.MboxUsingPostOffice ? 0ULL : 1ULL)) * 0x80ULL;
        if (!q.MboxUsingAlias)
            off += 0x10000ULL;
        if (bankPa != 0ULL && off <= q.MboxBankSize && q.MboxBankSize - off >= 0x80ULL &&
            bankPa <= UINT64_MAX - off) {
            out->PostOfficeMboxPa = bankPa + off;
            out->ValidMask |= APPLE_ADT_ANE_RES_POSTMBOX;
        }
    }

    if (q.Pmgr.RegCount > 0u && q.Pmgr.RegSize[0] != 0ULL && q.Pmgr.IsPmgr2) {
        out->PsdPa = AppleAdtTranslateArmIoAddr(q.Root.Ranges, q.Root.RangeCount,
                                               q.Pmgr.RegBus[0], q.Pmgr.RegSize[0]);
        if (out->PsdPa != 0ULL)
            out->ValidMask |= APPLE_ADT_ANE_RES_PSD;
    }

    if (q.HasPmgrChild) {
        out->Pmgr0Pa = AppleAdtTranslateArmIoAddr(q.Root.Ranges, q.Root.RangeCount,
                                                 q.PmgrChildBus, q.PmgrChildSize);
        if (out->Pmgr0Pa != 0ULL) {
            out->ValidMask |= APPLE_ADT_ANE_RES_PMGR0;
            if (q.PmgrChildSize >= 0x10000ULL && out->Pmgr0Pa <= UINT64_MAX - 0xC000ULL) {
                out->PmgrSubPa = out->Pmgr0Pa + 0xC000ULL;
                out->ValidMask |= APPLE_ADT_ANE_RES_PMGR_SUB;
            } else if (q.HasPmgrChildSub) {
                out->PmgrSubPa = AppleAdtTranslateArmIoAddr(q.Root.Ranges, q.Root.RangeCount,
                                                           q.PmgrChildSubBus, q.PmgrChildSubSize);
                if (out->PmgrSubPa != 0ULL)
                    out->ValidMask |= APPLE_ADT_ANE_RES_PMGR_SUB;
            }
        }
    }

    return (out->ValidMask != 0u) ? 1 : 0;
}

/*
 * SDXC / PCIe SD card reader DART discovery from live ADT.
 *
 * Resolves the SD reader endpoint under /arm-io/apcie* (pcie-sdreader / sdxc /
 * pci17a0,9755), follows its iommu-parent phandle to the owning
 * /arm-io/dart-apcie* node (either directly or via its child iommu-mapper),
 * translates reg[0] through /arm-io/ranges, and checks whether the DART is a
 * T8110-compatible DART ("dart,t8110"). Fails closed (returns 0) if no SD
 * reader or valid 16 KiB-aligned DART aperture is found.
 */
typedef struct _APPLE_ADT_SDXC_DART_INFO {
    uint32_t Found;
    uint32_t IsT8110;
    uint32_t IommuPhandle;
    uint32_t Reserved;
    uint64_t DartPa;
    uint64_t DartSize;
} APPLE_ADT_SDXC_DART_INFO;

typedef struct _APPLE_ADT_SDXC_DART_WALK_CTX {
    uint32_t Pass;
    APPLE_ADT_ARMIO_ROOT Root;

    /* Pass 0: track current PCIe endpoint under /arm-io/apcie* */
    const char *CurEpPtr;
    uint32_t CurEpIsSdxc;
    uint32_t CurEpIommuPhandle;
    uint32_t TargetPhandle;

    /* Pass 1: track current /arm-io/dart-apcie* node and its child mappers */
    const char *CurDartPtr;
    uint64_t CurDartBus;
    uint64_t CurDartSize;
    uint32_t CurDartIsT8110;
    uint32_t CurDartMatched;

    uint32_t Matched;
    uint32_t MatchedIsT8110;
    uint64_t MatchedBus;
    uint64_t MatchedSize;
} APPLE_ADT_SDXC_DART_WALK_CTX;

static __inline void
AppleAdtSdxcCommitEndpoint(APPLE_ADT_SDXC_DART_WALK_CTX *w)
{
    if (w->CurEpIsSdxc && w->CurEpIommuPhandle != 0u && w->TargetPhandle == 0u)
        w->TargetPhandle = w->CurEpIommuPhandle;
    w->CurEpPtr = NULL;
    w->CurEpIsSdxc = 0u;
    w->CurEpIommuPhandle = 0u;
}

static __inline void
AppleAdtSdxcCommitDart(APPLE_ADT_SDXC_DART_WALK_CTX *w)
{
    if (w->CurDartMatched && w->CurDartSize != 0ULL && !w->Matched) {
        w->Matched = 1u;
        w->MatchedIsT8110 = w->CurDartIsT8110;
        w->MatchedBus = w->CurDartBus;
        w->MatchedSize = w->CurDartSize;
    }
    w->CurDartPtr = NULL;
    w->CurDartBus = 0ULL;
    w->CurDartSize = 0ULL;
    w->CurDartIsT8110 = 0u;
    w->CurDartMatched = 0u;
}

static __inline int
AppleAdtSdxcDartCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_ADT_SDXC_DART_WALK_CTX *w = (APPLE_ADT_SDXC_DART_WALK_CTX *)userCtx;
    (void)propRawSize;

    if (depth == 1u) {
        if (w->Pass == 0u) {
            if (w->CurEpPtr != NULL) {
                AppleAdtSdxcCommitEndpoint(w);
                if (w->TargetPhandle != 0u)
                    return 0;
            }
            (void)AppleAdtHandleArmIoRootProp(&w->Root, path, pathLen, depth,
                                              propName, propVal, propSize);
        } else if (w->CurDartPtr != NULL) {
            AppleAdtSdxcCommitDart(w);
            if (w->Matched != 0u)
                return 0;
        }
        return 1;
    }

    if (depth < 2u || !AppleAdtStrEq(path[1], pathLen[1], "arm-io"))
        return 1;

    if (w->Pass == 0u) {
        if (depth >= 3u && AppleAdtHasPrefix(path[2], pathLen[2], "apcie")) {
            const char *leaf = path[depth];
            uint32_t leafLen = pathLen[depth];
            if (leaf != w->CurEpPtr) {
                AppleAdtSdxcCommitEndpoint(w);
                if (w->TargetPhandle != 0u)
                    return 0;
                w->CurEpPtr = leaf;
                if (AppleAdtStrEq(leaf, leafLen, "pcie-sdreader") ||
                    AppleAdtStrEq(leaf, leafLen, "sdxc")) {
                    w->CurEpIsSdxc = 1u;
                }
            }
            if (AppleAdtStrEq(propName, 32u, "compatible")) {
                if (AppleAdtCompatListContains(propVal, propSize, "pci17a0,9755") ||
                    AppleAdtCompatListContains(propVal, propSize, "pcie-sdreader") ||
                    AppleAdtCompatListContains(propVal, propSize, "sdxc")) {
                    w->CurEpIsSdxc = 1u;
                }
            } else if (AppleAdtStrEq(propName, 32u, "iommu-parent") && propSize >= 4u) {
                w->CurEpIommuPhandle = AppleAdtRd32(propVal);
            }
        } else if (w->CurEpPtr != NULL) {
            AppleAdtSdxcCommitEndpoint(w);
            if (w->TargetPhandle != 0u)
                return 0;
        }
        return 1;
    }

    /* Pass 1: match /arm-io/dart-apcie* (or its direct child mapper) against TargetPhandle. */
    if (AppleAdtHasPrefix(path[2], pathLen[2], "dart-apcie")) {
        if (path[2] != w->CurDartPtr) {
            AppleAdtSdxcCommitDart(w);
            if (w->Matched != 0u)
                return 0;
            w->CurDartPtr = path[2];
        }
        if (depth == 2u) {
            if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u) {
                w->CurDartBus = AppleAdtRd64(propVal + 0u);
                w->CurDartSize = AppleAdtRd64(propVal + 8u);
            } else if (AppleAdtStrEq(propName, 32u, "compatible")) {
                if (AppleAdtCompatListContains(propVal, propSize, "dart,t8110"))
                    w->CurDartIsT8110 = 1u;
            } else if (AppleAdtStrEq(propName, 32u, "AAPL,phandle") && propSize >= 4u) {
                if (AppleAdtRd32(propVal) == w->TargetPhandle)
                    w->CurDartMatched = 1u;
            }
        } else if (depth == 3u) {
            if (AppleAdtStrEq(propName, 32u, "AAPL,phandle") && propSize >= 4u) {
                if (AppleAdtRd32(propVal) == w->TargetPhandle)
                    w->CurDartMatched = 1u;
            }
        }
    } else if (w->CurDartPtr != NULL) {
        AppleAdtSdxcCommitDart(w);
        if (w->Matched != 0u)
            return 0;
    }

    return 1;
}

static __inline int
AppleAdtQuerySdxcDart(
    const uint8_t *buf,
    uint32_t size,
    APPLE_ADT_SDXC_DART_INFO *out)
{
    APPLE_ADT_SDXC_DART_WALK_CTX w;
    uint8_t *p;
    uint64_t pa;

    if (!buf || size < 8u || !out)
        return 0;

    p = (uint8_t *)out;
    for (size_t i = 0u; i < sizeof(*out); ++i)
        p[i] = 0u;
    p = (uint8_t *)&w;
    for (size_t i = 0u; i < sizeof(w); ++i)
        p[i] = 0u;

    w.Pass = 0u;
    if (!AppleAdtWalkProps(buf, size, AppleAdtSdxcDartCallback, &w))
        return 0;
    AppleAdtSdxcCommitEndpoint(&w);
    if (w.TargetPhandle == 0u)
        return 0;

    w.Pass = 1u;
    if (!AppleAdtWalkProps(buf, size, AppleAdtSdxcDartCallback, &w))
        return 0;
    AppleAdtSdxcCommitDart(&w);
    if (!w.Matched || w.MatchedSize < 0x4000ULL)
        return 0;

    pa = AppleAdtTranslateArmIoAddr(w.Root.Ranges, w.Root.RangeCount, w.MatchedBus, w.MatchedSize);
    if (pa == 0ULL || (pa & 0x3FFFULL) != 0ULL)
        return 0;

    out->Found = 1u;
    out->IsT8110 = w.MatchedIsT8110;
    out->IommuPhandle = w.TargetPhandle;
    out->DartPa = pa;
    out->DartSize = w.MatchedSize;
    return 1;
}

/* -------------------------------------------------------------------------
 * Dynamic SMC function-reset discovery for Centauri/N1 Wi-Fi/BT on APCIE
 * port 0 (/arm-io/apcie/pci-bridge0 or /arm-io/apcie0/pci-bridge0).
 *
 * Extracts the pKW4 (16-byte) or pKW8 (20-byte) SMC reset key and output
 * command word directly from the live ADT and verifies its provider phandle
 * against /arm-io/smc/.../smc-pmu so non-T8142 N1 SKUs (T6050/T6051/T8152)
 * work without hardcoded chip IDs, board IDs, or key literals.
 * ------------------------------------------------------------------------- */

typedef struct _APPLE_ADT_N1_RESET_INFO {
    uint32_t Valid;
    uint32_t Is64;      /* 0 = pKW4 (16 bytes), 1 = pKW8 (20 bytes) */
    uint32_t Provider;  /* Verified smc-pmu AAPL,phandle */
    uint32_t Key;       /* SMC 4CC key (e.g. 'gP13' or 'pcIO') */
    uint32_t Lo;        /* Low output command word (bit 0 clear) */
    uint32_t Hi;        /* High output word for pKW8 (0 for pKW4) */
} APPLE_ADT_N1_RESET_INFO;

typedef struct _APPLE_ADT_N1_RESET_WALK_CTX {
    uint32_t Pmu;
    uint32_t Provider;
    uint32_t Key;
    uint32_t Lo;
    uint32_t Hi;
    uint32_t Is64;
    uint32_t Parsed;
    uint32_t PmuCount;
    uint32_t ResetCount;
} APPLE_ADT_N1_RESET_WALK_CTX;

static __inline int
AppleAdtIsPrintableFourCc(uint32_t key)
{
    for (unsigned shift = 0u; shift < 32u; shift += 8u) {
        uint32_t ch = (key >> shift) & 0xFFu;
        if (ch < 0x20u || ch > 0x7Eu)
            return 0;
    }
    return 1;
}

static __inline int
AppleAdtN1ResetCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_ADT_N1_RESET_WALK_CTX *w = (APPLE_ADT_N1_RESET_WALK_CTX *)userCtx;
    (void)propRawSize;

    if (depth < 3u || !AppleAdtStrEq(path[1], pathLen[1], "arm-io"))
        return 1;

    if (depth == 3u &&
        (AppleAdtStrEq(path[2], pathLen[2], "apcie") ||
         AppleAdtStrEq(path[2], pathLen[2], "apcie0")) &&
        AppleAdtStrEq(path[3], pathLen[3], "pci-bridge0") &&
        AppleAdtStrEq(propName, 32u, "function-reset")) {
        w->ResetCount++;
        if (propSize == 16u && AppleAdtRd32(propVal + 4u) == 0x704b5734u /* 'pKW4' */) {
            w->Provider = AppleAdtRd32(propVal + 0u);
            w->Key      = AppleAdtRd32(propVal + 8u);
            w->Lo       = AppleAdtRd32(propVal + 12u);
            w->Hi       = 0u;
            w->Is64     = 0u;
            w->Parsed   = 1u;
        } else if (propSize == 20u && AppleAdtRd32(propVal + 4u) == 0x704b5738u /* 'pKW8' */) {
            w->Provider = AppleAdtRd32(propVal + 0u);
            w->Key      = AppleAdtRd32(propVal + 8u);
            w->Lo       = AppleAdtRd32(propVal + 12u);
            w->Hi       = AppleAdtRd32(propVal + 16u);
            w->Is64     = 1u;
            w->Parsed   = 1u;
        }
    } else if (depth >= 3u &&
               AppleAdtStrEq(path[2], pathLen[2], "smc") &&
               AppleAdtStrEq(path[depth], pathLen[depth], "smc-pmu") &&
               AppleAdtStrEq(propName, 32u, "AAPL,phandle")) {
        w->PmuCount++;
        if (propSize == 4u)
            w->Pmu = AppleAdtRd32(propVal);
    }
    return 1;
}

static __inline int
AppleAdtQueryN1Reset(
    const uint8_t *buf,
    uint32_t size,
    APPLE_ADT_N1_RESET_INFO *out)
{
    APPLE_ADT_N1_RESET_WALK_CTX w;
    uint8_t *p;

    if (!out)
        return 0;
    p = (uint8_t *)out;
    for (size_t i = 0u; i < sizeof(*out); ++i)
        p[i] = 0u;
    if (!buf || size < 8u)
        return 0;
    p = (uint8_t *)&w;
    for (size_t i = 0u; i < sizeof(w); ++i)
        p[i] = 0u;

    if (!AppleAdtWalkProps(buf, size, AppleAdtN1ResetCallback, &w))
        return 0;
    if (w.PmuCount != 1u || w.ResetCount != 1u || !w.Parsed ||
        w.Pmu == 0u || w.Pmu != w.Provider)
        return 0;
    if (!AppleAdtIsPrintableFourCc(w.Key))
        return 0;
    if ((w.Lo & 1u) != 0u || (w.Lo == 0u && (!w.Is64 || w.Hi == 0u)))
        return 0;

    out->Valid    = 1u;
    out->Is64     = w.Is64;
    out->Provider = w.Provider;
    out->Key      = w.Key;
    out->Lo       = w.Lo;
    out->Hi       = w.Hi;
    return 1;
}

/*
 * Live-ADT GPU OPP & PMGR power-domain query for Apple AGX drivers (G13..G18).
 *
 * Parses /arm-io/sgx perf-states (+ perf-states-sram, cs-perf-states,
 * afr-perf-states, timing/power-zone scalars, and power-gates/clock-gates ->
 * PMGR PS chain via AppleAdtResolvePmgrPsChain), with fallback to /arm-io/pmgr
 * voltage-states9 (+ voltage-states9-sram) if sgx perf-states is absent.
 *
 * Zero floating-point, zero dynamic allocation, strict bounds checking.
 */
#define APPLE_ADT_GPU_MAX_OPPS     16u
#define APPLE_ADT_GPU_MAX_TABLES   8u
#define APPLE_ADT_GPU_MAX_AUX_OPPS 16u
#define APPLE_ADT_GPU_MAX_PMGR_PAS 8u
#define APPLE_ADT_GPU_MAX_GATES    4u

typedef struct _APPLE_ADT_GPU_AUX_OPPS {
    uint32_t Valid;
    uint32_t Count; /* Total states including off state 0 (2..16) */
    uint32_t Dies;  /* 1..2 */
    uint32_t SramFloorMv; /* Optional trailing sram_floor_uv / 1000, 0 if absent */
    uint32_t FreqMhz[APPLE_ADT_GPU_MAX_AUX_OPPS];
    uint32_t VoltMv[2][APPLE_ADT_GPU_MAX_AUX_OPPS];
} APPLE_ADT_GPU_AUX_OPPS;

typedef struct _APPLE_ADT_GPU_OPPS {
    uint32_t Valid;
    uint32_t Count; /* Total states including off state 0 (2..16) */
    uint32_t TableCount; /* Per-cluster voltage lanes (1..8) */
    uint32_t BasePstate; /* Default 1 when absent/zero */
    uint32_t PowerSampleMs;
    uint32_t PowerSampleAicClks;
    uint32_t HasSramTable;
    uint32_t HasPowerZone0;
    uint32_t PowerZoneTarget0;
    uint32_t PowerZoneTargetOffset0;
    uint32_t PowerZoneFilterTc0;
    uint32_t FreqMhz[APPLE_ADT_GPU_MAX_OPPS];
    uint32_t CoreMv[APPLE_ADT_GPU_MAX_TABLES][APPLE_ADT_GPU_MAX_OPPS];
    uint32_t SramMv[APPLE_ADT_GPU_MAX_TABLES][APPLE_ADT_GPU_MAX_OPPS];
    APPLE_ADT_GPU_AUX_OPPS Cs;
    APPLE_ADT_GPU_AUX_OPPS Afr;
    uint32_t PmgrPsCount;
    uint64_t PmgrPsPas[APPLE_ADT_GPU_MAX_PMGR_PAS];
} APPLE_ADT_GPU_OPPS;

typedef struct _APPLE_ADT_GPU_OPP_WALK_CTX {
    uint32_t PerfStateCount;
    uint32_t GpuNumPerfStates;
    uint32_t PerfStateTableCount;
    uint32_t BasePstate;
    uint32_t PowerSampleMs;
    uint32_t PowerSampleAicClks;
    uint32_t PowerZoneTarget0;
    uint32_t PowerZoneTargetOffset0;
    uint32_t PowerZoneFilterTc0;
    uint32_t HasPowerZone0;
    const uint8_t *PerfStates;
    uint32_t PerfStatesLen;
    const uint8_t *PerfStatesSram;
    uint32_t PerfStatesSramLen;
    const uint8_t *CsPerfStates;
    uint32_t CsPerfStatesLen;
    const uint8_t *AfrPerfStates;
    uint32_t AfrPerfStatesLen;
    const uint8_t *PmgrVolt9;
    uint32_t PmgrVolt9Len;
    const uint8_t *PmgrVolt9Sram;
    uint32_t PmgrVolt9SramLen;
    uint32_t PowerGateCount;
    uint32_t PowerGates[APPLE_ADT_GPU_MAX_GATES];
    uint32_t ClockGateCount;
    uint32_t ClockGates[APPLE_ADT_GPU_MAX_GATES];
} APPLE_ADT_GPU_OPP_WALK_CTX;

static __inline int
AppleAdtGpuOppCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_ADT_GPU_OPP_WALK_CTX *w = (APPLE_ADT_GPU_OPP_WALK_CTX *)userCtx;
    (void)propRawSize;

    if (depth != 2u || !AppleAdtStrEq(path[1], pathLen[1], "arm-io"))
        return 1;

    if (AppleAdtStrEq(path[2], pathLen[2], "sgx")) {
        if (AppleAdtStrEq(propName, 32u, "perf-state-count") && propSize == 4u) {
            w->PerfStateCount = AppleAdtRd32(propVal);
        } else if (AppleAdtStrEq(propName, 32u, "gpu-num-perf-states") && propSize == 4u) {
            w->GpuNumPerfStates = AppleAdtRd32(propVal);
        } else if (AppleAdtStrEq(propName, 32u, "perf-state-table-count") && propSize == 4u) {
            w->PerfStateTableCount = AppleAdtRd32(propVal);
        } else if (AppleAdtStrEq(propName, 32u, "perf-states")) {
            w->PerfStates = propVal;
            w->PerfStatesLen = propSize;
        } else if (AppleAdtStrEq(propName, 32u, "perf-states-sram")) {
            w->PerfStatesSram = propVal;
            w->PerfStatesSramLen = propSize;
        } else if (AppleAdtStrEq(propName, 32u, "cs-perf-states")) {
            w->CsPerfStates = propVal;
            w->CsPerfStatesLen = propSize;
        } else if (AppleAdtStrEq(propName, 32u, "afr-perf-states")) {
            w->AfrPerfStates = propVal;
            w->AfrPerfStatesLen = propSize;
        } else if (AppleAdtStrEq(propName, 32u, "gpu-perf-base-pstate") && propSize == 4u) {
            w->BasePstate = AppleAdtRd32(propVal);
        } else if (AppleAdtStrEq(propName, 32u, "gpu-power-sample-period") && propSize == 4u) {
            w->PowerSampleMs = AppleAdtRd32(propVal);
        } else if (AppleAdtStrEq(propName, 32u, "gpu-pwr-sample-period-aic-clks") &&
                   propSize == 4u) {
            w->PowerSampleAicClks = AppleAdtRd32(propVal);
        } else if (AppleAdtStrEq(propName, 32u, "gpu-power-zone-target-0") && propSize == 4u) {
            w->PowerZoneTarget0 = AppleAdtRd32(propVal);
            w->HasPowerZone0 |= 1u;
        } else if (AppleAdtStrEq(propName, 32u, "gpu-power-zone-target-offset-0") &&
                   propSize == 4u) {
            w->PowerZoneTargetOffset0 = AppleAdtRd32(propVal);
            w->HasPowerZone0 |= 2u;
        } else if (AppleAdtStrEq(propName, 32u, "gpu-power-zone-filter-tc-0") &&
                   propSize == 4u) {
            w->PowerZoneFilterTc0 = AppleAdtRd32(propVal);
            w->HasPowerZone0 |= 4u;
        } else if (AppleAdtStrEq(propName, 32u, "power-gates") && propSize >= 4u) {
            uint32_t n = propSize / 4u;
            if (n > APPLE_ADT_GPU_MAX_GATES)
                n = APPLE_ADT_GPU_MAX_GATES;
            w->PowerGateCount = n;
            for (uint32_t i = 0u; i < n; ++i)
                w->PowerGates[i] = AppleAdtRd32(propVal + i * 4u);
        } else if (AppleAdtStrEq(propName, 32u, "clock-gates") && propSize >= 4u) {
            uint32_t n = propSize / 4u;
            if (n > APPLE_ADT_GPU_MAX_GATES)
                n = APPLE_ADT_GPU_MAX_GATES;
            w->ClockGateCount = n;
            for (uint32_t i = 0u; i < n; ++i)
                w->ClockGates[i] = AppleAdtRd32(propVal + i * 4u);
        }
    } else if (AppleAdtStrEq(path[2], pathLen[2], "pmgr")) {
        if (AppleAdtStrEq(propName, 32u, "voltage-states9")) {
            w->PmgrVolt9 = propVal;
            w->PmgrVolt9Len = propSize;
        } else if (AppleAdtStrEq(propName, 32u, "voltage-states9-sram")) {
            w->PmgrVolt9Sram = propVal;
            w->PmgrVolt9SramLen = propSize;
        }
    }
    return 1;
}

static __inline int
AppleAdtParseAuxPerfStates(
    const uint8_t *raw,
    uint32_t rawLen,
    APPLE_ADT_GPU_AUX_OPPS *out)
{
    uint64_t dies, count, entriesBytes;
    uint32_t prependOff = 0u;
    uint32_t outCount;

    if (!raw || !out || rawLen < 32u)
        return 0;

    dies = AppleAdtRd64(raw + 0u);
    count = AppleAdtRd64(raw + 8u);
    if (dies < 1u || dies > 2u || count < 1u || count > APPLE_ADT_GPU_MAX_AUX_OPPS)
        return 0;
    entriesBytes = dies * count * 16ULL;
    if (rawLen < 16u + entriesBytes)
        return 0;

    /*
     * Real Apple G14X ADTs store 7 entries where entry 0 is the 24 MHz XO idle
     * state (24,000,000 Hz, ~668 mV — or 0 / 24 Hz in DT placeholders),
     * followed by active states (>= 100 MHz). Only prepend a synthetic off
     * state 0 when entry 0 is already an active state (>= 100 MHz).
     */
    {
        uint64_t f0 = AppleAdtRd64(raw + 16u + 8u);
        uint64_t f0_mhz = (f0 + 500000ULL) / 1000000ULL;
        prependOff = (f0_mhz >= 100ULL) ? 1u : 0u;
    }
    outCount = (uint32_t)count + prependOff;
    if (outCount < 2u || outCount > APPLE_ADT_GPU_MAX_AUX_OPPS)
        return 0;

    if (prependOff) {
        out->FreqMhz[0] = 0u;
        out->VoltMv[0][0] = 400u;
        out->VoltMv[1][0] = 400u;
    }

    for (uint32_t i = 0u; i < (uint32_t)count; ++i) {
        uint32_t dst = i + prependOff;
        uint64_t v0_uv = AppleAdtRd64(raw + 16u + (size_t)i * 16u);
        uint64_t f0_hz = AppleAdtRd64(raw + 16u + (size_t)i * 16u + 8u);
        uint32_t f_mhz = (uint32_t)((f0_hz + 500000ULL) / 1000000ULL);
        uint32_t v0_mv = (uint32_t)((v0_uv + 500ULL) / 1000ULL);
        uint32_t v1_mv = v0_mv;

        if (dst == 0u) {
            if (f_mhz > 50u || v0_mv > 1500u)
                return 0;
            out->FreqMhz[0] = f_mhz;
            out->VoltMv[0][0] = (v0_mv != 0u) ? v0_mv : 400u;
            if (dies == 2u) {
                size_t d1Off = 16u + (size_t)count * 16u;
                uint64_t v1_uv = AppleAdtRd64(raw + d1Off);
                v1_mv = (uint32_t)((v1_uv + 500ULL) / 1000ULL);
                if (v1_mv > 1500u)
                    return 0;
                out->VoltMv[1][0] = (v1_mv != 0u) ? v1_mv : out->VoltMv[0][0];
            } else {
                out->VoltMv[1][0] = out->VoltMv[0][0];
            }
            continue;
        }
        if (f_mhz < 100u || f_mhz > 3000u || v0_mv < 400u || v0_mv > 1500u)
            return 0;
        if (dst > 1u && f_mhz < out->FreqMhz[dst - 1u])
            return 0;
        if (dies == 2u) {
            size_t d1Off = 16u + ((size_t)count + (size_t)i) * 16u;
            uint64_t v1_uv = AppleAdtRd64(raw + d1Off);
            v1_mv = (uint32_t)((v1_uv + 500ULL) / 1000ULL);
            if (v1_mv == 0u)
                v1_mv = v0_mv;
            if (v1_mv < 400u || v1_mv > 1500u)
                return 0;
        }
        out->FreqMhz[dst] = f_mhz;
        out->VoltMv[0][dst] = v0_mv;
        out->VoltMv[1][dst] = v1_mv;
    }

    if (out->FreqMhz[outCount - 1u] <= out->FreqMhz[1u])
        return 0;

    if (rawLen >= 16u + entriesBytes + 8u) {
        uint64_t floorUv = AppleAdtRd64(raw + 16u + (size_t)entriesBytes);
        uint32_t floorMv = (uint32_t)((floorUv + 500ULL) / 1000ULL);
        if (floorMv >= 400u && floorMv <= 1500u)
            out->SramFloorMv = floorMv;
    }

    out->Valid = 1u;
    out->Count = outCount;
    out->Dies = (uint32_t)dies;
    return 1;
}

static __inline int
AppleAdtParseSgxPerfStates(
    const APPLE_ADT_GPU_OPP_WALK_CTX *w,
    APPLE_ADT_GPU_OPPS *out)
{
    uint32_t count = 0u;
    uint32_t tables = 0u;

    if (!w->PerfStates || w->PerfStatesLen < 16u || (w->PerfStatesLen % 8u) != 0u)
        return 0;

    if (w->PerfStateCount != 0u && w->GpuNumPerfStates != 0u) {
        if (w->PerfStateCount != w->GpuNumPerfStates + 1u)
            return 0;
        count = w->PerfStateCount;
    } else if (w->PerfStateCount != 0u) {
        count = w->PerfStateCount;
    } else if (w->GpuNumPerfStates != 0u) {
        count = w->GpuNumPerfStates + 1u;
    } else if (w->PerfStateTableCount != 0u &&
               (w->PerfStatesLen % (8u * w->PerfStateTableCount)) == 0u) {
        count = w->PerfStatesLen / (8u * w->PerfStateTableCount);
    } else {
        count = w->PerfStatesLen / 8u;
    }

    if (count < 2u || count > APPLE_ADT_GPU_MAX_OPPS)
        return 0;

    if (w->PerfStateTableCount != 0u) {
        tables = w->PerfStateTableCount;
    } else if ((w->PerfStatesLen % (8u * count)) == 0u) {
        tables = w->PerfStatesLen / (8u * count);
    } else {
        return 0;
    }

    if (tables < 1u || tables > APPLE_ADT_GPU_MAX_TABLES)
        return 0;
    if (w->PerfStatesLen != 8u * count * tables)
        return 0;

    for (uint32_t i = 0u; i < count; ++i) {
        uint32_t f_hz = AppleAdtRd32(w->PerfStates + (size_t)i * 8u);
        uint32_t v_mv = AppleAdtRd32(w->PerfStates + (size_t)i * 8u + 4u);
        uint32_t f_mhz = (f_hz + 500000u) / 1000000u;

        if (i == 0u) {
            if (f_mhz != 0u || v_mv > 1500u)
                return 0;
            out->FreqMhz[0] = 0u;
            out->CoreMv[0][0] = v_mv;
            continue;
        }
        if (f_mhz < 100u || f_mhz > 3000u || v_mv < 400u || v_mv > 1500u)
            return 0;
        if (i > 1u && f_mhz < out->FreqMhz[i - 1u])
            return 0;
        out->FreqMhz[i] = f_mhz;
        out->CoreMv[0][i] = v_mv;
    }
    if (out->FreqMhz[count - 1u] <= out->FreqMhz[1u])
        return 0;

    for (uint32_t t = 1u; t < tables; ++t) {
        for (uint32_t i = 0u; i < count; ++i) {
            size_t off = ((size_t)t * (size_t)count + (size_t)i) * 8u;
            uint32_t f_hz = AppleAdtRd32(w->PerfStates + off);
            uint32_t v_mv = AppleAdtRd32(w->PerfStates + off + 4u);
            uint32_t f_mhz = (f_hz + 500000u) / 1000000u;

            if (i == 0u) {
                if (f_mhz != 0u || v_mv > 1500u)
                    return 0;
                out->CoreMv[t][0] = (v_mv != 0u) ? v_mv : out->CoreMv[0][0];
                continue;
            }
            if (f_mhz != 0u && f_mhz != out->FreqMhz[i])
                return 0;
            if (v_mv == 0u)
                v_mv = out->CoreMv[0][i];
            if (v_mv < 400u || v_mv > 1500u)
                return 0;
            out->CoreMv[t][i] = v_mv;
        }
    }

    if (w->PerfStatesSram != NULL && w->PerfStatesSramLen == 8u * count * tables) {
        uint32_t sramOk = 1u;
        for (uint32_t t = 0u; t < tables && sramOk; ++t) {
            for (uint32_t i = 0u; i < count; ++i) {
                size_t off = ((size_t)t * (size_t)count + (size_t)i) * 8u;
                uint32_t sv = AppleAdtRd32(w->PerfStatesSram + off + 4u);
                if (i == 0u) {
                    if (sv > 1500u) {
                        sramOk = 0u;
                        break;
                    }
                    out->SramMv[t][0] = (sv != 0u) ? sv : (t > 0u ? out->SramMv[0][0] : 0u);
                    continue;
                }
                if (sv == 0u && t > 0u)
                    sv = out->SramMv[0][i];
                if (sv < 400u || sv > 1500u) {
                    sramOk = 0u;
                    break;
                }
                out->SramMv[t][i] = sv;
            }
        }
        if (sramOk)
            out->HasSramTable = 1u;
    }

    out->Count = count;
    out->TableCount = tables;
    return 1;
}

static __inline int
AppleAdtParsePmgrVolt9Fallback(
    const APPLE_ADT_GPU_OPP_WALK_CTX *w,
    APPLE_ADT_GPU_OPPS *out)
{
    uint32_t rawCount;
    uint32_t prependOff;
    uint32_t outCount;

    if (!w->PmgrVolt9 || w->PmgrVolt9Len < 16u || (w->PmgrVolt9Len % 8u) != 0u)
        return 0;
    rawCount = w->PmgrVolt9Len / 8u;
    if (rawCount < 2u || rawCount > APPLE_ADT_GPU_MAX_OPPS)
        return 0;

    prependOff = (AppleAdtRd32(w->PmgrVolt9 + 0u) != 0u) ? 1u : 0u;
    outCount = rawCount + prependOff;
    if (outCount < 2u || outCount > APPLE_ADT_GPU_MAX_OPPS)
        return 0;

    if (prependOff) {
        out->FreqMhz[0] = 0u;
        out->CoreMv[0][0] = 0u;
    }
    for (uint32_t i = 0u; i < rawCount; ++i) {
        uint32_t dst = i + prependOff;
        uint32_t f_hz = AppleAdtRd32(w->PmgrVolt9 + (size_t)i * 8u);
        uint32_t v_mv = AppleAdtRd32(w->PmgrVolt9 + (size_t)i * 8u + 4u);
        uint32_t f_mhz = (f_hz + 500000u) / 1000000u;

        if (dst == 0u) {
            if (f_mhz != 0u || v_mv > 1500u)
                return 0;
            out->FreqMhz[0] = 0u;
            out->CoreMv[0][0] = v_mv;
            continue;
        }
        if (f_mhz < 100u || f_mhz > 3000u || v_mv < 400u || v_mv > 1500u)
            return 0;
        if (dst > 1u && f_mhz < out->FreqMhz[dst - 1u])
            return 0;
        out->FreqMhz[dst] = f_mhz;
        out->CoreMv[0][dst] = v_mv;
    }
    if (out->FreqMhz[outCount - 1u] <= out->FreqMhz[1u])
        return 0;

    if (w->PmgrVolt9Sram != NULL && w->PmgrVolt9SramLen == w->PmgrVolt9Len) {
        uint32_t sramOk = 1u;
        if (prependOff)
            out->SramMv[0][0] = 0u;
        for (uint32_t i = 0u; i < rawCount; ++i) {
            uint32_t dst = i + prependOff;
            uint32_t sv = AppleAdtRd32(w->PmgrVolt9Sram + (size_t)i * 8u + 4u);
            if (dst == 0u) {
                if (sv > 1500u) {
                    sramOk = 0u;
                    break;
                }
                out->SramMv[0][0] = sv;
                continue;
            }
            if (sv < 400u || sv > 1500u) {
                sramOk = 0u;
                break;
            }
            out->SramMv[0][dst] = sv;
        }
        if (sramOk)
            out->HasSramTable = 1u;
    }

    out->Count = outCount;
    out->TableCount = 1u;
    return 1;
}

static __inline int
AppleAdtQueryGpuOpps(
    const uint8_t *buf,
    uint32_t size,
    APPLE_ADT_GPU_OPPS *out)
{
    APPLE_ADT_GPU_OPP_WALK_CTX w;
    const uint32_t *gates;
    uint32_t gateCount;
    uint8_t *p;

    if (!out)
        return 0;
    p = (uint8_t *)out;
    for (size_t i = 0u; i < sizeof(*out); ++i)
        p[i] = 0u;
    if (!buf || size < 64u)
        return 0;
    p = (uint8_t *)&w;
    for (size_t i = 0u; i < sizeof(w); ++i)
        p[i] = 0u;

    if (!AppleAdtWalkProps(buf, size, AppleAdtGpuOppCallback, &w))
        return 0;

    /* Resolve PMGR PS chain from sgx power-gates (preferred) or clock-gates. */
    gates = (w.PowerGateCount != 0u) ? w.PowerGates : w.ClockGates;
    gateCount = (w.PowerGateCount != 0u) ? w.PowerGateCount : w.ClockGateCount;
    for (uint32_t g = 0u; g < gateCount; ++g) {
        uint64_t chain[APPLE_ADT_PMGR_MAX_CHAIN];
        uint32_t n = AppleAdtResolvePmgrPsChain(buf, size, gates[g], chain,
                                                APPLE_ADT_PMGR_MAX_CHAIN);
        for (uint32_t c = 0u; c < n && out->PmgrPsCount < APPLE_ADT_GPU_MAX_PMGR_PAS; ++c) {
            uint32_t dup = 0u;
            for (uint32_t k = 0u; k < out->PmgrPsCount; ++k) {
                if (out->PmgrPsPas[k] == chain[c]) {
                    dup = 1u;
                    break;
                }
            }
            if (!dup)
                out->PmgrPsPas[out->PmgrPsCount++] = chain[c];
        }
    }

    if (!AppleAdtParseSgxPerfStates(&w, out)) {
        if (!AppleAdtParsePmgrVolt9Fallback(&w, out))
            return 0;
    }

    if (w.CsPerfStates != NULL)
        (void)AppleAdtParseAuxPerfStates(w.CsPerfStates, w.CsPerfStatesLen, &out->Cs);
    if (w.AfrPerfStates != NULL)
        (void)AppleAdtParseAuxPerfStates(w.AfrPerfStates, w.AfrPerfStatesLen, &out->Afr);

    out->BasePstate = (w.BasePstate >= 1u && w.BasePstate < out->Count) ? w.BasePstate : 1u;
    out->PowerSampleMs = w.PowerSampleMs;
    out->PowerSampleAicClks = w.PowerSampleAicClks;
    if (w.HasPowerZone0 == 7u && w.PowerZoneTarget0 != 0u && w.PowerZoneFilterTc0 != 0u) {
        out->HasPowerZone0 = 1u;
        out->PowerZoneTarget0 = w.PowerZoneTarget0;
        out->PowerZoneTargetOffset0 = w.PowerZoneTargetOffset0;
        out->PowerZoneFilterTc0 = w.PowerZoneFilterTc0;
    }
    out->Valid = 1u;
    return 1;
}

#endif /* APPLE_ADT_CORE_H_ */
