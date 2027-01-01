/* SPDX-License-Identifier: MIT */
#ifndef AURORA_APPLE_SMC_SENSORS_CORE_H
#define AURORA_APPLE_SMC_SENSORS_CORE_H

/*
 * Portable, zero-WDK core for AppleSmcSensors:
 *   1. Canonical temperature & electrical SMC key tables with boot-latched
 *      peak-hold keys (Tf06, Tf16, Tf36, Tf46) purged.
 *   2. Per-SMC-session-epoch 3-state key cache (UNKNOWN / RESOLVED / ABSENT)
 *      that caches genuinely absent keys (desktops/iMacs without battery/lid,
 *      T8142 without composite SoC Die key) without poisoning keys on transient
 *      transport errors, and invalidates on link reopen or session bounce.
 *   3. Endian-safe mTPL thermal pressure decoding.
 */

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#if defined(_MSC_VER)
#define SMCS_CORE_INLINE static __inline
#else
#define SMCS_CORE_INLINE static inline
#endif

#define SMCS_TEMP_SENSOR_COUNT 8u
#define SMCS_ELEC_SENSOR_COUNT 8u
#define SMCS_MAX_FALLBACKS     8u

#define SMCS_TRANSPORT_REOPEN_THRESHOLD 3u

/* NTSTATUS constants mirrored as int32_t for WDK-free host compilation.
 * AppleSmcSensors.c C_ASSERTs these against <ntstatus.h>. */
#define SMCS_STATUS_UNSUCCESSFUL         ((int32_t)0xC0000001)
#define SMCS_STATUS_OBJECT_NAME_NOT_FOUND ((int32_t)0xC0000034)
#define SMCS_STATUS_NOT_FOUND            ((int32_t)0xC0000225)

typedef struct _SMCS_KEY_SPEC {
    char        Key[4];
    const char *Fallbacks[SMCS_MAX_FALLBACKS];
    const char *Name;
    const char *FriendlyName;
    uint32_t    UnitKind; /* 0=temp(mC), 1=mW, 2=mV, 3=mA, 4=level */
} SMCS_KEY_SPEC;

/*
 * Deliberately excludes boot-latched peak-hold keys (Tf06, Tf16, Tf36, Tf46 on
 * M3 Max T6031 never decay after a peak; see AppleSmcGpio.c).
 */
static const SMCS_KEY_SPEC kSmcsTempSpecs[SMCS_TEMP_SENSOR_COUNT] = {
    { {'T','V','D','0'}, { "Tf04", "Tp0b", "Tp01", NULL },                 "SoC Die",       "Apple Silicon SoC Die",     0 },
    { {'T','p','0','0'}, { "Tp0b", "Tp05", "Tp04", "Tf14", "Tp09", NULL }, "CPU P-Cluster", "Apple Silicon CPU P-Core",  0 },
    { {'T','g','0','4'}, { "Tf34", "Tf24", "Tg0U", "Tg0X", "Tg0f", NULL }, "GPU Die",       "Apple Silicon GPU",         0 },
    { {'T','s','0','P'}, { "Ts0S", "Ts1S", "Tf44", "TAOL", NULL },         "Chassis Skin",  "Apple Chassis Skin",        0 },
    { {'T','H','0','T'}, { "TH0x", "TH0a", "TH0b", NULL },                 "NVMe SSD",      "Apple NVMe SSD",            0 },
    { {'T','B','0','T'}, { "TB1T", "TB2T", NULL },                         "Battery Pack",  "Apple Battery Temp",        0 },
    { {'T','W','0','P'}, { "TW0p", NULL },                                 "Wi-Fi/BT",      "Apple Wi-Fi/BT Temp",       0 },
    { {'T','C','H','P'}, { "TaLP", "TaRF", NULL },                         "Charger IC",    "Apple Charger Temp",        0 },
};

static const SMCS_KEY_SPEC kSmcsElecSpecs[SMCS_ELEC_SENSOR_COUNT] = {
    { {'P','S','T','R'}, { NULL,   NULL, NULL, NULL }, "System Power",     "System Power (mW)",     1 },
    { {'P','D','T','R'}, { NULL,   NULL, NULL, NULL }, "AC Input Power",   "AC Input Power (mW)",   1 },
    { {'P','P','0','b'}, { "PMVR", "PCPC", NULL, NULL }, "CPU P-Core Power", "CPU / Rail Power (mW)", 1 },
    { {'P','P','1','b'}, { "PHPC", "PCPG", NULL, NULL }, "GPU Power",        "GPU / Aux Power (mW)",  1 },
    { {'V','D','0','R'}, { NULL,   NULL, NULL, NULL }, "AC Input Voltage", "AC Input Voltage (mV)", 2 },
    { {'S','B','A','V'}, { NULL,   NULL, NULL, NULL }, "Battery Voltage",  "Battery Voltage (mV)",  2 },
    { {'I','D','0','R'}, { NULL,   NULL, NULL, NULL }, "AC Input Current", "AC Input Current (mA)", 3 },
    { {'m','T','P','L'}, { NULL,   NULL, NULL, NULL }, "Thermal Pressure", "Thermal Pressure",      4 },
};

typedef enum _SMCS_KEY_STATE {
    SMCS_KEY_UNKNOWN  = 0,
    SMCS_KEY_RESOLVED = 1,
    SMCS_KEY_ABSENT   = 2
} SMCS_KEY_STATE;

typedef struct _SMCS_KEY_CACHE {
    uint32_t Epoch;
    uint32_t PrevSessionUp;
    uint64_t CachedShmemAddress;
    uint32_t SessionConfirmedUp;
    uint32_t ConsecutiveTransportErrors;

    uint8_t  TempState[SMCS_TEMP_SENSOR_COUNT];
    char     TempKeys[SMCS_TEMP_SENSOR_COUNT][4];

    uint8_t  ElecState[SMCS_ELEC_SENSOR_COUNT];
    char     ElecKeys[SMCS_ELEC_SENSOR_COUNT][4];

    uint8_t  Te04State;
    uint8_t  MsldState;
    uint8_t  BhldState;
} SMCS_KEY_CACHE;

SMCS_CORE_INLINE void
SmcsKeyCacheInit(SMCS_KEY_CACHE *cache)
{
    if (cache == NULL)
        return;
    memset(cache, 0, sizeof(*cache));
}

SMCS_CORE_INLINE void
SmcsKeyCacheInvalidate(SMCS_KEY_CACHE *cache)
{
    uint32_t nextEpoch;

    if (cache == NULL)
        return;
    nextEpoch = cache->Epoch + 1u;
    memset(cache, 0, sizeof(*cache));
    cache->Epoch = nextEpoch;
}

/*
 * AppleSmcGpio maps NTASI_SMC_SESSION_ERR_COMMAND (SMC rejected a key as
 * missing / invalid) exclusively to STATUS_UNSUCCESSFUL, while every transport,
 * timeout, crash, not-ready, or protocol failure returns a distinct NTSTATUS.
 */
SMCS_CORE_INLINE int
SmcsStatusIsKeyNotFound(int32_t status)
{
    return (status == SMCS_STATUS_UNSUCCESSFUL ||
            status == SMCS_STATUS_OBJECT_NAME_NOT_FOUND ||
            status == SMCS_STATUS_NOT_FOUND) ? 1 : 0;
}

/*
 * Observe SMC session metadata from GET_STATUS or READ_KEY. Invalidates the
 * cache whenever the SMC session drops, crashes, restarts with a new shmem
 * address, or comes back up after being down. Returns 1 if invalidated.
 */
SMCS_CORE_INLINE int
SmcsKeyCacheObserveSession(
    SMCS_KEY_CACHE *cache,
    uint32_t sessionUp,
    uint32_t crashed,
    uint64_t shmemAddress)
{
    if (cache == NULL)
        return 0;

    if (crashed != 0u || sessionUp == 0u) {
        if (cache->PrevSessionUp != 0u || cache->SessionConfirmedUp != 0u) {
            SmcsKeyCacheInvalidate(cache);
            return 1;
        }
        return 0;
    }

    if ((cache->PrevSessionUp == 0u && cache->CachedShmemAddress != 0ULL) ||
        (cache->CachedShmemAddress != 0ULL && shmemAddress != 0ULL &&
         shmemAddress != cache->CachedShmemAddress)) {
        SmcsKeyCacheInvalidate(cache);
        cache->PrevSessionUp = 1u;
        cache->SessionConfirmedUp = 1u;
        cache->CachedShmemAddress = shmemAddress;
        return 1;
    }

    cache->PrevSessionUp = 1u;
    cache->SessionConfirmedUp = 1u;
    if (shmemAddress != 0ULL)
        cache->CachedShmemAddress = shmemAddress;
    cache->ConsecutiveTransportErrors = 0u;
    return 0;
}

/* Record a non-key-not-found transport error. Returns 1 once reopen is warranted. */
SMCS_CORE_INLINE int
SmcsKeyCacheRecordTransportError(SMCS_KEY_CACHE *cache)
{
    if (cache == NULL)
        return 0;
    if (cache->ConsecutiveTransportErrors < UINT32_MAX)
        cache->ConsecutiveTransportErrors++;
    return (cache->ConsecutiveTransportErrors >= SMCS_TRANSPORT_REOPEN_THRESHOLD) ? 1 : 0;
}

/*
 * Finalize a slot's probe outcome:
 *  - found != 0 -> RESOLVED
 *  - found == 0 && !anyTransportError && SessionConfirmedUp -> ABSENT
 *  - otherwise -> UNKNOWN (retry on next poll once transport/session recovers)
 */
SMCS_CORE_INLINE void
SmcsKeyCacheFinalizeProbe(
    const SMCS_KEY_CACHE *cache,
    uint8_t *slotState,
    int found,
    int anyTransportError)
{
    if (slotState == NULL)
        return;
    if (found) {
        *slotState = (uint8_t)SMCS_KEY_RESOLVED;
    } else if (!anyTransportError && cache != NULL && cache->SessionConfirmedUp != 0u) {
        *slotState = (uint8_t)SMCS_KEY_ABSENT;
    } else {
        *slotState = (uint8_t)SMCS_KEY_UNKNOWN;
    }
}

/* Decode 4-byte mTPL (big-endian or little-endian small 0..16 integer). */
SMCS_CORE_INLINE uint32_t
SmcsDecodeThermalPressure(const uint8_t raw[4])
{
    uint32_t be;
    uint32_t le;

    if (raw == NULL)
        return 0u;
    be = ((uint32_t)raw[0] << 24) | ((uint32_t)raw[1] << 16) |
         ((uint32_t)raw[2] << 8)  | (uint32_t)raw[3];
    le = (uint32_t)raw[0] | ((uint32_t)raw[1] << 8) |
         ((uint32_t)raw[2] << 16) | ((uint32_t)raw[3] << 24);
    return (be <= 16u) ? be : le;
}

#endif /* AURORA_APPLE_SMC_SENSORS_CORE_H */
