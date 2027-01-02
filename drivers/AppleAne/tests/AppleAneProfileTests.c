/* SPDX-License-Identifier: MIT */
/*
 * Host E2E tests for AppleAne ADT-first profile selection and _CRS de-pinning.
 * Covers failure modes A1..A7 in FAILURE-MODES-wave5c-multisoc.md:
 *   - Exercises the real AneHwConfigureFromResourcesEx cut directly from AppleAne.c
 *   - Exercises AppleAneAdtResolveProfileSoc + AppleAneAdtLegacySocFromEngineBase
 *   - Verifies live ADT chip-id + MMIO discovery beats _CRS engine-base pinning
 *   - Verifies unknown M1..M6 silicon fails closed (0 -> STATUS_NOT_SUPPORTED)
 *     even when _CRS supplies T8142's physical engine base 0x420000000
 *   - Verifies legacy _CRS fallback works ONLY when live ADT is unavailable
 *     and still fails closed on unknown physical bases
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "AppleAdtCore.h"
#include "AppleAneAdt.h"

#define TRUE 1
#define FALSE 0
#define VOID void
#define _In_
#define _In_reads_(n)
typedef unsigned char BOOLEAN;
typedef int FAST_MUTEX;

#define ANE_T8152_POSTMBOX_MIN_SIZE 0x80u

typedef struct _ANE_HW_MEM_WINDOW {
    uint64_t Base;
    uint32_t Length;
} ANE_HW_MEM_WINDOW;

typedef struct _ANE_SOC_PROFILE {
    uint32_t SocId;
} ANE_SOC_PROFILE;

typedef struct _ANE_DEVICE_STATE {
    FAST_MUTEX Lock;
    const ANE_SOC_PROFILE *Profile;
    uint64_t EnginePhys;
    uint32_t EngineMapSize;
    uint64_t PostMboxPhys;
    uint32_t PostMboxMapSize;
} ANE_DEVICE_STATE;

typedef ANE_DEVICE_STATE *ANE_HW_HANDLE;

static int g_lock_depth;
static void ExAcquireFastMutex(FAST_MUTEX *m) { (void)m; g_lock_depth++; }
static void ExReleaseFastMutex(FAST_MUTEX *m) { (void)m; g_lock_depth--; }

static const ANE_SOC_PROFILE g_ProfileT8142 = { 0x8142u };
static const ANE_SOC_PROFILE g_ProfileT6030 = { 0x6030u };
static const ANE_SOC_PROFILE g_ProfileT6031 = { 0x6031u };
static const ANE_SOC_PROFILE g_ProfileT6034 = { 0x6034u };
static const ANE_SOC_PROFILE g_ProfileT6050 = { 0x6050u };
static const ANE_SOC_PROFILE g_ProfileT8152 = { 0x8152u };

/* Real functions cut from drivers/AppleAne/AppleAne.c by run-host-tests.sh */
#include "profile.inc"

static int g_checks;
#define CHECK(cond, msg)                                                \
    do {                                                                \
        g_checks++;                                                     \
        if (!(cond)) {                                                  \
            fprintf(stderr, "FAIL (%s:%d): %s\n", __FILE__, __LINE__,   \
                    (msg));                                             \
            exit(1);                                                    \
        }                                                               \
    } while (0)

static void test_crs_does_not_pin_profile(void)
{
    static const uint64_t kBases[] = {
        APPLE_ANE_ADT_LEGACY_T8142_ENGINE_PA,
        APPLE_ANE_ADT_LEGACY_T6030_ENGINE_PA,
        APPLE_ANE_ADT_LEGACY_T6031_ENGINE_PA,
        APPLE_ANE_ADT_LEGACY_T6050_ENGINE_PA,
        APPLE_ANE_ADT_LEGACY_T8152_ENGINE_PA,
        0x500000000ULL,
    };

    for (size_t i = 0; i < sizeof(kBases) / sizeof(kBases[0]); ++i) {
        ANE_DEVICE_STATE dev;
        ANE_HW_MEM_WINDOW wins[2];

        memset(&dev, 0, sizeof(dev));
        wins[0].Base = kBases[i];
        wins[0].Length = 0x2000000u;
        wins[1].Base = 0x316020C00ULL;
        wins[1].Length = 0x80u;

        AneHwConfigureFromResourcesEx(&dev, wins, 2u);
        CHECK(g_lock_depth == 0, "A1: mutex balanced");
        CHECK(dev.EnginePhys == kBases[i] && dev.EngineMapSize == 0x2000000u,
              "A1: _CRS records engine window");
        CHECK(dev.PostMboxPhys == 0x316020C00ULL && dev.PostMboxMapSize == 0x80u,
              "A1: _CRS records post-office mailbox window");
        CHECK(dev.Profile == NULL,
              "A1: _CRS MUST NOT pin dev->Profile before live ADT discovery");
    }
}

static void test_adt_first_and_fail_closed(void)
{
    /* A5: J813 (T8142) live ADT stays 100% identical. */
    CHECK(AppleAneAdtResolveProfileSoc(
              1, 0x8142u, 0x210u, APPLE_ANE_ADT_LEGACY_T8142_ENGINE_PA) == 0x8142u,
          "A5: J813 T8142 live ADT resolves to 0x8142");
    CHECK(AneLookupProfileBySoc(0x8142u) == &g_ProfileT8142,
          "A5: 0x8142 maps to g_ProfileT8142");

    /* A3: Live ADT wins over shifted or conflicting _CRS engine bases for all supported SoCs. */
    CHECK(AppleAneAdtResolveProfileSoc(1, 0x6030u, 0x0c0u, 0x328000000ULL) == 0x6030u &&
              AneLookupProfileBySoc(0x6030u) == &g_ProfileT6030,
          "A3: T6030 resolves from live ADT even with shifted _CRS base");
    CHECK(AppleAneAdtResolveProfileSoc(1, 0x6031u, 0x0e0u, 0ULL) == 0x6031u &&
              AneLookupProfileBySoc(0x6031u) == &g_ProfileT6031,
          "A3: T6031 resolves from live ADT with no _CRS base");
    CHECK(AppleAneAdtResolveProfileSoc(
              1, 0x6034u, 0x0e0u, APPLE_ANE_ADT_LEGACY_T6031_ENGINE_PA) == 0x6034u &&
              AneLookupProfileBySoc(0x6034u) == &g_ProfileT6034,
          "A3: T6034 resolves directly from live ADT despite sharing T6031 base");
    CHECK(AppleAneAdtResolveProfileSoc(
              1, 0x6050u, 0x220u, APPLE_ANE_ADT_LEGACY_T8142_ENGINE_PA) == 0x6050u &&
              AneLookupProfileBySoc(0x6050u) == &g_ProfileT6050,
          "A3: T6050 resolves from live ADT even with conflicting _CRS base");
    CHECK(AppleAneAdtResolveProfileSoc(1, 0x6051u, 0x220u, 0ULL) == 0x6050u &&
              AneLookupProfileBySoc(0x6051u) == &g_ProfileT6050,
          "A3: T6051 resolves from live ADT to g_ProfileT6050");
    CHECK(AppleAneAdtResolveProfileSoc(1, 0x8152u, 0x310u, 0x428000000ULL) == 0x8152u &&
              AneLookupProfileBySoc(0x8152u) == &g_ProfileT8152,
          "A3: T8152 resolves from live ADT even with shifted _CRS base");
    CHECK(AppleAneAdtResolveProfileSoc(
              1, 0x8152u, 0x310u, APPLE_ANE_ADT_LEGACY_T8142_ENGINE_PA) == 0x8152u,
          "A3: live ADT chip-id beats conflicting legacy _CRS engine base");

    /* A2: Unsupported M1..M6 SoCs MUST fail closed even when _CRS matches T8142
     * or ane-type is spoofed as 0x210/0x310. */
    {
        static const uint32_t kUnsupported[] = {
            0x8103u, 0x8112u, 0x8122u, 0x8132u, 0x8140u,
            0x6000u, 0x6001u, 0x6002u, 0x6020u, 0x6021u, 0x6022u,
            0x6032u, 0x6040u, 0x6041u, 0x6052u,
            0x6060u, 0x6061u, 0x9999u,
        };
        for (size_t i = 0; i < sizeof(kUnsupported) / sizeof(kUnsupported[0]); ++i) {
            uint32_t chip = kUnsupported[i];
            CHECK(AppleAneAdtResolveProfileSoc(
                      1, chip, 0x210u, APPLE_ANE_ADT_LEGACY_T8142_ENGINE_PA) == 0u,
                  "A2: unsupported chip-id fails closed even with T8142 _CRS base & ane-type");
            CHECK(AppleAneAdtResolveProfileSoc(
                      1, chip, 0x310u, APPLE_ANE_ADT_LEGACY_T8152_ENGINE_PA) == 0u,
                  "A2: unsupported chip-id fails closed even with T8152 _CRS base & ane-type");
            CHECK(AneLookupProfileBySoc(chip) == NULL,
                  "A2: AneLookupProfileBySoc returns NULL for unsupported silicon");
        }
    }

    /* A6: Live ADT available with chip-id == 0 and explicit unknown ane-type fails closed. */
    CHECK(AppleAneAdtResolveProfileSoc(
              1, 0u, 0x999u, APPLE_ANE_ADT_LEGACY_T8142_ENGINE_PA) == 0u,
          "A6: unknown ADT ane-type fails closed rather than falling back to _CRS");
    CHECK(AppleAneAdtResolveProfileSoc(1, 0u, 0x210u, 0ULL) == 0x8142u,
          "A6: known ADT ane-type works when ADT chip-id is absent");
    CHECK(AppleAneAdtResolveProfileSoc(1, 0u, 0x220u, 0ULL) == 0x6050u,
          "A6: T6050 ADT ane-type 0x220 resolves when ADT chip-id is absent");

    /* A4: Legacy _CRS engine-base fallback ONLY when live ADT is unavailable
     * (or carries neither chip-id nor ane-type), and unknown bases fail closed. */
    CHECK(AppleAneAdtResolveProfileSoc(0, 0u, 0u, APPLE_ANE_ADT_LEGACY_T6030_ENGINE_PA) == 0x6030u,
          "A4: legacy fallback resolves T6030 when ADT unavailable");
    CHECK(AppleAneAdtResolveProfileSoc(0, 0u, 0u, APPLE_ANE_ADT_LEGACY_T6031_ENGINE_PA) == 0x6031u,
          "A4: legacy fallback resolves T6031 when ADT unavailable");
    CHECK(AppleAneAdtResolveProfileSoc(0, 0u, 0u, APPLE_ANE_ADT_LEGACY_T6050_ENGINE_PA) == 0x6050u,
          "A4: legacy fallback resolves T6050 when ADT unavailable");
    CHECK(AppleAneAdtResolveProfileSoc(0, 0u, 0u, APPLE_ANE_ADT_LEGACY_T8142_ENGINE_PA) == 0x8142u,
          "A4: legacy fallback resolves T8142 when ADT unavailable");
    CHECK(AppleAneAdtResolveProfileSoc(0, 0u, 0u, APPLE_ANE_ADT_LEGACY_T8152_ENGINE_PA) == 0x8152u,
          "A4: legacy fallback resolves T8152 when ADT unavailable");
    CHECK(AppleAneAdtResolveProfileSoc(0, 0u, 0u, 0ULL) == 0u &&
              AppleAneAdtResolveProfileSoc(0, 0u, 0u, 0x500000000ULL) == 0u &&
              AppleAneAdtResolveProfileSoc(0, 0u, 0u, 0x200000000ULL) == 0u,
          "A4: unknown _CRS base fails closed when ADT unavailable");
    CHECK(AppleAneAdtResolveProfileSoc(1, 0u, 0u, APPLE_ANE_ADT_LEGACY_T8142_ENGINE_PA) == 0x8142u,
          "A4: missing both chip-id and ane-type falls back to legacy _CRS");
    CHECK(AppleAneAdtResolveProfileSoc(1, 0u, 0u, 0x500000000ULL) == 0u,
          "A4: missing both chip-id and ane-type with unknown _CRS fails closed");
}

int main(void)
{
    test_crs_does_not_pin_profile();
    test_adt_first_and_fail_closed();
    printf("AppleAne profile/ADT de-pinning: OK (%d checks)\n", g_checks);
    return 0;
}
