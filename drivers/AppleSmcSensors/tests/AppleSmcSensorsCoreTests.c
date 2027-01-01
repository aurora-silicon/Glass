/* SPDX-License-Identifier: MIT */
/*
 * Host tests for AppleSmcSensorsCore.h (P1-7):
 *   FM-SENS-1: Boot-latched peak-hold keys (Tf06, Tf16, Tf36, Tf46) are purged
 *              from kSmcsTempSpecs[].
 *   FM-SENS-2: Genuinely absent keys cache as SMCS_KEY_ABSENT once the SMC
 *              session is confirmed up, eliminating 1 Hz failing RTT storms.
 *   FM-SENS-3: Transient transport errors never poison a slot as ABSENT.
 *   FM-SENS-4: Session drop, crash, shmem change, or link reopen invalidates
 *              the entire cache and advances Epoch.
 *   FM-SENS-5: mTPL BE/LE decoding matches AppleSmcGpio.
 */

#include "../AppleSmcSensorsCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("AppleSmcSensorsCore: FAIL: %s\n", what);
        exit(1);
    }
}

static int key_eq4(const char key[4], const char *lit)
{
    return memcmp(key, lit, 4u) == 0;
}

static void test_peak_hold_keys_purged(void)
{
    static const char *const kForbidden[] = { "Tf06", "Tf16", "Tf36", "Tf46" };
    size_t i, c, f;

    for (i = 0; i < SMCS_TEMP_SENSOR_COUNT; i++) {
        for (f = 0; f < sizeof(kForbidden) / sizeof(kForbidden[0]); f++) {
            check(!key_eq4(kSmcsTempSpecs[i].Key, kForbidden[f]),
                  "primary temp key must not be a boot-latched peak-hold key");
        }
        for (c = 0; c < SMCS_MAX_FALLBACKS && kSmcsTempSpecs[i].Fallbacks[c] != NULL; c++) {
            for (f = 0; f < sizeof(kForbidden) / sizeof(kForbidden[0]); f++) {
                check(strcmp(kSmcsTempSpecs[i].Fallbacks[c], kForbidden[f]) != 0,
                      "fallback temp key must not be a boot-latched peak-hold key");
            }
        }
    }

    /* Live Tf*4 replacements remain intact for M3 Max / T6031 coverage. */
    check(strcmp(kSmcsTempSpecs[0].Fallbacks[0], "Tf04") == 0,
          "SoC Die falls back to live Tf04 first after TVD0");
}

static void test_absent_key_caching_and_epoch_invalidation(void)
{
    SMCS_KEY_CACHE cache;

    SmcsKeyCacheInit(&cache);
    check(cache.Epoch == 0u && cache.SessionConfirmedUp == 0u,
          "initial cache is empty and unconfirmed");

    /* FM-SENS-3: Before session is confirmed up, not-found must NOT cache ABSENT. */
    SmcsKeyCacheFinalizeProbe(&cache, &cache.MsldState, 0, 0);
    check(cache.MsldState == SMCS_KEY_UNKNOWN,
          "unconfirmed session does not poison MSLD as ABSENT");

    /* Session comes up with shmem A. */
    check(SmcsKeyCacheObserveSession(&cache, 1u, 0u, 0x30DE70000ULL) == 0,
          "initial session-up does not count as bounce");
    check(cache.SessionConfirmedUp == 1u, "session confirmed up");

    /* FM-SENS-3: Transient transport error leaves slot UNKNOWN even when session was up. */
    SmcsKeyCacheFinalizeProbe(&cache, &cache.TempState[5], 0, 1);
    check(cache.TempState[5] == SMCS_KEY_UNKNOWN,
          "transient transport error never caches ABSENT");

    /* FM-SENS-2: Genuine key-not-found with zero transport errors caches ABSENT. */
    SmcsKeyCacheFinalizeProbe(&cache, &cache.TempState[5], 0, 0);
    SmcsKeyCacheFinalizeProbe(&cache, &cache.MsldState, 0, 0);
    SmcsKeyCacheFinalizeProbe(&cache, &cache.Te04State, 0, 0);
    SmcsKeyCacheFinalizeProbe(&cache, &cache.TempState[1], 1, 0);
    check(cache.TempState[5] == SMCS_KEY_ABSENT, "desktop battery temp cached ABSENT");
    check(cache.MsldState == SMCS_KEY_ABSENT, "desktop MSLD cached ABSENT");
    check(cache.Te04State == SMCS_KEY_ABSENT, "missing Te04 cached ABSENT");
    check(cache.TempState[1] == SMCS_KEY_RESOLVED, "live CPU sensor cached RESOLVED");

    /* Same session shmem keeps cache intact. */
    check(SmcsKeyCacheObserveSession(&cache, 1u, 0u, 0x30DE70000ULL) == 0,
          "steady session preserves cache");
    check(cache.TempState[5] == SMCS_KEY_ABSENT && cache.MsldState == SMCS_KEY_ABSENT,
          "cached absent keys stay absent within epoch");

    /* FM-SENS-4: Shmem address change (SMC restart) invalidates entire cache. */
    check(SmcsKeyCacheObserveSession(&cache, 1u, 0u, 0x30DE74000ULL) == 1,
          "shmem change invalidates cache");
    check(cache.Epoch == 1u, "epoch bumped on shmem change");
    check(cache.TempState[5] == SMCS_KEY_UNKNOWN &&
          cache.TempState[1] == SMCS_KEY_UNKNOWN &&
          cache.MsldState == SMCS_KEY_UNKNOWN &&
          cache.Te04State == SMCS_KEY_UNKNOWN,
          "all slots reset to UNKNOWN after shmem change");
    check(cache.SessionConfirmedUp == 1u, "new session stays confirmed up");

    /* Re-cache ABSENT, then session drops (SessionUp == 0) -> invalidates. */
    SmcsKeyCacheFinalizeProbe(&cache, &cache.BhldState, 0, 0);
    check(cache.BhldState == SMCS_KEY_ABSENT, "bHLD cached ABSENT");
    check(SmcsKeyCacheObserveSession(&cache, 0u, 0u, 0ULL) == 1,
          "session drop invalidates cache");
    check(cache.Epoch == 2u && cache.BhldState == SMCS_KEY_UNKNOWN &&
          cache.SessionConfirmedUp == 0u,
          "session drop clears BhldState and SessionConfirmedUp");

    /* Crashed == 1 invalidates as well. */
    (void)SmcsKeyCacheObserveSession(&cache, 1u, 0u, 0x30DE78000ULL);
    SmcsKeyCacheFinalizeProbe(&cache, &cache.ElecState[5], 0, 0);
    check(cache.ElecState[5] == SMCS_KEY_ABSENT, "SBAV cached ABSENT");
    check(SmcsKeyCacheObserveSession(&cache, 1u, 1u, 0x30DE78000ULL) == 1,
          "session crash invalidates cache");
    check(cache.Epoch == 3u && cache.ElecState[5] == SMCS_KEY_UNKNOWN,
          "crash resets ElecState");

    /* Transport error counter triggers reopen at threshold and resets on success. */
    check(SmcsKeyCacheRecordTransportError(&cache) == 0, "error 1 below threshold");
    check(SmcsKeyCacheRecordTransportError(&cache) == 0, "error 2 below threshold");
    check(SmcsKeyCacheRecordTransportError(&cache) == 1, "error 3 reaches reopen threshold");
    SmcsKeyCacheInvalidate(&cache);
    check(cache.ConsecutiveTransportErrors == 0u && cache.Epoch == 4u,
          "invalidate resets transport errors and bumps epoch");
}

static void test_status_classification_and_mtpl(void)
{
    static const uint8_t be2[4] = { 0u, 0u, 0u, 2u };
    static const uint8_t le2[4] = { 2u, 0u, 0u, 0u };
    static const uint8_t zero[4] = { 0u, 0u, 0u, 0u };

    check(SmcsStatusIsKeyNotFound(SMCS_STATUS_UNSUCCESSFUL) == 1,
          "STATUS_UNSUCCESSFUL classified as key-not-found");
    check(SmcsStatusIsKeyNotFound(SMCS_STATUS_OBJECT_NAME_NOT_FOUND) == 1,
          "STATUS_OBJECT_NAME_NOT_FOUND classified as key-not-found");
    check(SmcsStatusIsKeyNotFound(SMCS_STATUS_NOT_FOUND) == 1,
          "STATUS_NOT_FOUND classified as key-not-found");
    check(SmcsStatusIsKeyNotFound((int32_t)0xC00000A3) == 0,
          "STATUS_DEVICE_NOT_READY is transient, not key-not-found");
    check(SmcsStatusIsKeyNotFound((int32_t)0xC00000B5) == 0,
          "STATUS_IO_TIMEOUT is transient, not key-not-found");

    check(SmcsDecodeThermalPressure(NULL) == 0u, "mTPL NULL -> 0");
    check(SmcsDecodeThermalPressure(zero) == 0u, "mTPL zero -> 0");
    check(SmcsDecodeThermalPressure(be2) == 2u, "mTPL BE 2 -> 2");
    check(SmcsDecodeThermalPressure(le2) == 2u, "mTPL LE 2 -> 2");
}

int main(void)
{
    test_peak_hold_keys_purged();
    test_absent_key_caching_and_epoch_invalidation();
    test_status_classification_and_mtpl();
    printf("AppleSmcSensorsCore: sensor table & absent-key cache contract passed\n");
    return 0;
}
