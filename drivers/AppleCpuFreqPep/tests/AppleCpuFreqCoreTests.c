/* SPDX-License-Identifier: MIT */
/*
 * Host tests for AppleCpuFreqCore: M1-M6 SMC thermal coverage, resilient key
 * probing & sensor range filtering, IPC-weighted CPPC performance scaling,
 * and thermal-gated M1 (T8103) P13..P15 turbo unlock.
 *
 * Written against enumerated failure modes (FM-TH-1..7, FM-CPPC-1..5, FM-M1T-1..4).
 */

#include "../AppleCpuFreqCore.h"

#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(cond)                                                                \
    do {                                                                           \
        if (!(cond)) {                                                             \
            printf("FAIL %s:%d: %s\n", __func__, __LINE__, #cond);                 \
            failures++;                                                            \
        }                                                                          \
    } while (0)

static const uint32_t kAllM1ToM6Chips[] = {
    0x8103u, 0x6000u, 0x6001u, 0x6002u,
    0x8112u, 0x6020u, 0x6021u, 0x6022u,
    0x8122u, 0x6030u, 0x6031u, 0x6034u,
    0x8132u, 0x6040u, 0x6041u,
    0x8142u, 0x6050u, 0x6051u,
    0x8152u,
};

static bool
KeyEq(const char a[4], const char *b)
{
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2] && a[3] == b[3];
}

/* FM-TH-1 & FM-TH-7: every M1-M6 profile has verified SMC die keys, no peak-hold
 * Tf*6 or burst-spiky TCMz/Tp3P keys, valid thresholds, and T8132 enables skin. */
static void
TestAllSocThermalTables(void)
{
    for (size_t i = 0; i < sizeof(kAllM1ToM6Chips) / sizeof(kAllM1ToM6Chips[0]); i++) {
        const APPLE_CPUFREQ_SOC_PROFILE *p = AppleCpuFreqProfileForChipId(kAllM1ToM6Chips[i]);
        CHECK(p != NULL);
        if (p == NULL)
            continue;

        const APPLE_CPUFREQ_THERMAL_CFG *t = &p->Thermal;
        CHECK(t->DieSmcKeyCount > 0u);
        CHECK(t->DieSmcKeyCount <= APPLE_CPUFREQ_THERMAL_MAX_KEYS);
        CHECK(t->DieSmcKeys != NULL);
        CHECK(t->DieWarmDnDc < t->DieWarmUpDc);
        CHECK(t->DieWarmUpDc < t->DieHotUpDc);
        CHECK(t->DieHotDnDc < t->DieHotUpDc);
        CHECK(t->DieHotUpDc < t->DieCritUpDc);
        CHECK(t->DieCritDnDc < t->DieCritUpDc);

        if (t->UseSkinTemp) {
            CHECK(t->SkinSmcKeyCount > 0u);
            CHECK(t->SkinSmcKeys != NULL);
            CHECK(t->SkinWarmDnDc < t->SkinWarmUpDc);
            CHECK(t->SkinWarmUpDc < t->SkinHotUpDc);
            CHECK(t->SkinHotUpDc < t->SkinCritUpDc);
        }

        for (uint32_t k = 0; k < t->DieSmcKeyCount; k++) {
            const char *key = t->DieSmcKeys[k];
            CHECK(key[0] == 'T');
            for (int c = 0; c < 4; c++)
                CHECK(key[c] >= 0x20 && key[c] <= 0x7E);
            /* FM-TH-7: forbid boot-latched peak-hold Tf*6 and burst-spiky TCMz/Tp3P */
            CHECK(!(key[0] == 'T' && key[1] == 'f' && key[3] == '6'));
            CHECK(!KeyEq(key, "TCMz"));
            CHECK(!KeyEq(key, "Tp3P"));
            /* No duplicates within a profile */
            for (uint32_t j = k + 1u; j < t->DieSmcKeyCount; j++)
                CHECK(memcmp(key, t->DieSmcKeys[j], 4u) != 0);
        }
        for (uint32_t k = 0; k < t->SkinSmcKeyCount; k++) {
            const char *key = t->SkinSmcKeys[k];
            CHECK(key[0] == 'T');
            for (int c = 0; c < 4; c++)
                CHECK(key[c] >= 0x20 && key[c] <= 0x7E);
            for (uint32_t j = k + 1u; j < t->SkinSmcKeyCount; j++)
                CHECK(memcmp(key, t->SkinSmcKeys[j], 4u) != 0);
        }
    }

    /* Fanless MacBook Air M4 (T8132) must have skin temperature protection enabled. */
    const APPLE_CPUFREQ_SOC_PROFILE *t8132 = AppleCpuFreqProfileForChipId(0x8132u);
    CHECK(t8132 != NULL && t8132->Thermal.UseSkinTemp == true);
    CHECK(t8132 != NULL && t8132->Thermal.SkinSmcKeyCount >= 2u);
}

/* FM-TH-4: float decoding & physical temperature bounds (0 C, -4 C, 9.2 C GPU-off,
 * >150 C, NaN, Inf rejected cleanly). */
static void
TestSmcFloatAndSampleValidation(void)
{
    int32_t dc = -1;

    /* 0.0 C, -4.0 C, NaN, +Inf, 150.1 C, 200.0 C -> rejected by float decoder */
    CHECK(!AppleCpuFreqSmcFloatBitsToDeciC(0x00000000u, &dc));
    CHECK(!AppleCpuFreqSmcFloatBitsToDeciC(0xC0800000u, &dc)); /* -4.0 */
    CHECK(!AppleCpuFreqSmcFloatBitsToDeciC(0x7FC00000u, &dc)); /* NaN */
    CHECK(!AppleCpuFreqSmcFloatBitsToDeciC(0x7F800000u, &dc)); /* +Inf */
    CHECK(!AppleCpuFreqSmcFloatBitsToDeciC(0x4316199Au, &dc)); /* 150.1 */
    CHECK(!AppleCpuFreqSmcFloatBitsToDeciC(0x43480000u, &dc)); /* 200.0 */

    /* 9.2 C (M1 Pro/Max GPU-off Tg05/Tg0D placeholder): decodes for power (9.2 W),
     * but rejected as a die temperature sample (< 15.0 C). */
    CHECK(AppleCpuFreqSmcFloatBitsToDeciC(0x41133333u, &dc) && dc == 92);
    CHECK(!AppleCpuFreqThermalSampleValid(92, false));
    CHECK(!AppleCpuFreqThermalSampleValid(92, true));

    /* 12.0 C: valid cold chassis skin, rejected as die */
    CHECK(AppleCpuFreqThermalSampleValid(120, true));
    CHECK(!AppleCpuFreqThermalSampleValid(120, false));

    /* 15.0 C .. 150.0 C valid for die; > 150.0 C rejected */
    CHECK(AppleCpuFreqSmcFloatBitsToDeciC(0x41700000u, &dc) && dc == 150);
    CHECK(AppleCpuFreqThermalSampleValid(150, false));
    CHECK(AppleCpuFreqSmcFloatBitsToDeciC(0x42B90000u, &dc) && dc == 925);
    CHECK(AppleCpuFreqThermalSampleValid(925, false));
    CHECK(AppleCpuFreqSmcFloatBitsToDeciC(0x43160000u, &dc) && dc == 1500);
    CHECK(AppleCpuFreqThermalSampleValid(1500, false));
    CHECK(!AppleCpuFreqThermalSampleValid(1501, false));
    CHECK(!AppleCpuFreqThermalSampleValid(0, false));
    CHECK(!AppleCpuFreqThermalSampleValid(-40, false));

    /* Skin upper bound 100.0 C */
    CHECK(AppleCpuFreqThermalSampleValid(1000, true));
    CHECK(!AppleCpuFreqThermalSampleValid(1001, true));
}

typedef struct {
    const char *Key;
    bool Exists;
    bool ReadOk;
    int32_t DeciC;
    uint32_t Reads;
} MockSensor;

typedef struct {
    MockSensor Sensors[32];
    size_t Count;
    uint32_t UnknownReads;
} MockSmc;

static bool
MockExists(const char Key[4], void *Ctx)
{
    MockSmc *m = (MockSmc *)Ctx;
    for (size_t i = 0; i < m->Count; i++) {
        if (KeyEq(Key, m->Sensors[i].Key))
            return m->Sensors[i].Exists;
    }
    return false;
}

static bool
MockRead(const char Key[4], int32_t *OutDeciC, void *Ctx)
{
    MockSmc *m = (MockSmc *)Ctx;
    for (size_t i = 0; i < m->Count; i++) {
        if (KeyEq(Key, m->Sensors[i].Key)) {
            m->Sensors[i].Reads++;
            if (!m->Sensors[i].ReadOk)
                return false;
            *OutDeciC = m->Sensors[i].DeciC;
            return true;
        }
    }
    m->UnknownReads++;
    return false;
}

/* FM-TH-2, FM-TH-3, FM-TH-4, FM-TH-5: resilient probing, absent sibling keys,
 * sleeping GPU waking later, universal fallback, and miss-counter reconnect. */
static void
TestResilientThermalProbingAndPolling(void)
{
    const APPLE_CPUFREQ_SOC_PROFILE *t6040 = AppleCpuFreqProfileForChipId(0x6040u);
    CHECK(t6040 != NULL);
    if (t6040 == NULL)
        return;

    /* 1. Sibling SKU exposing only 2 of T6040's die keys (Tpx0 live, Tg05 GPU-off 0 C)
     *    and 0 skin keys (Mac mini J773s desktop). */
    MockSmc smc;
    memset(&smc, 0, sizeof(smc));
    smc.Sensors[0] = (MockSensor){ "Tpx0", true, true, 640, 0u };
    smc.Sensors[1] = (MockSensor){ "Tg05", true, true, 0,   0u }; /* GPU asleep at boot */
    smc.Count = 2u;

    APPLE_CPUFREQ_THERMAL_SENSOR_SET set;
    CHECK(AppleCpuFreqThermalProbeKeys(t6040, MockExists, &smc, &set));
    CHECK(!set.UsedFallbackDieKeys);
    CHECK(set.DieKeyCount == 2u);
    CHECK(set.SkinKeyCount == 0u);
    CHECK(set.DieKeyMask != 0u);

    APPLE_CPUFREQ_THERMAL_SAMPLE sample;
    CHECK(AppleCpuFreqThermalPollSensors(&set, MockRead, &smc, &sample));
    CHECK(smc.UnknownReads == 0u); /* Absent profile keys were never polled! */
    CHECK(sample.DieValidCount == 1u); /* Only Tpx0 valid; 0 C Tg05 skipped cleanly */
    CHECK(sample.MaxDieDeciC == 640);
    CHECK(sample.SkinValidCount == 0u);
    CHECK(!sample.ShouldReconnect);

    /* GPU wakes up during gaming -> Tg05 jumps to 99.0 C and drives MaxDieDeciC! */
    smc.Sensors[1].DeciC = 990;
    CHECK(AppleCpuFreqThermalPollSensors(&set, MockRead, &smc, &sample));
    CHECK(sample.DieValidCount == 2u);
    CHECK(sample.MaxDieDeciC == 990);

    /* Corrupt spike (>150 C) on Tg05 ignored while Tpx0 keeps monitoring cleanly. */
    smc.Sensors[1].DeciC = 2200;
    CHECK(AppleCpuFreqThermalPollSensors(&set, MockRead, &smc, &sample));
    CHECK(sample.DieValidCount == 1u);
    CHECK(sample.MaxDieDeciC == 640);

    /* Transient total misses: 1st & 2nd miss do NOT reconnect; 3rd triggers reconnect. */
    smc.Sensors[0].ReadOk = false;
    smc.Sensors[1].ReadOk = false;
    CHECK(!AppleCpuFreqThermalPollSensors(&set, MockRead, &smc, &sample));
    CHECK(!sample.ShouldReconnect && set.ConsecutiveMisses == 1u);
    CHECK(!AppleCpuFreqThermalPollSensors(&set, MockRead, &smc, &sample));
    CHECK(!sample.ShouldReconnect && set.ConsecutiveMisses == 2u);
    CHECK(!AppleCpuFreqThermalPollSensors(&set, MockRead, &smc, &sample));
    CHECK(sample.ShouldReconnect && set.ConsecutiveMisses == APPLE_CPUFREQ_THERMAL_MISS_LIMIT);

    /* Recovery resets ConsecutiveMisses */
    smc.Sensors[0].ReadOk = true;
    CHECK(AppleCpuFreqThermalPollSensors(&set, MockRead, &smc, &sample));
    CHECK(!sample.ShouldReconnect && set.ConsecutiveMisses == 0u);

    /* FM-TH-9: Live skin sensor must NOT mask permanently failing die sensors. */
    const APPLE_CPUFREQ_SOC_PROFILE *t8103 = AppleCpuFreqProfileForChipId(0x8103u);
    CHECK(t8103 != NULL);
    memset(&smc, 0, sizeof(smc));
    smc.Sensors[0] = (MockSensor){ "Tp01", true, false, 0,   0u }; /* Die failing */
    smc.Sensors[1] = (MockSensor){ "Ts0P", true, true,  350, 0u }; /* Skin alive */
    smc.Count = 2u;
    CHECK(AppleCpuFreqThermalProbeKeys(t8103, MockExists, &smc, &set));
    CHECK(set.DieKeyCount == 1u && set.SkinKeyCount == 1u);
    CHECK(AppleCpuFreqThermalPollSensors(&set, MockRead, &smc, &sample));
    CHECK(sample.DieValidCount == 0u && sample.SkinValidCount == 1u && !sample.ShouldReconnect);
    CHECK(AppleCpuFreqThermalPollSensors(&set, MockRead, &smc, &sample));
    CHECK(!sample.ShouldReconnect && set.ConsecutiveMisses == 2u);
    CHECK(AppleCpuFreqThermalPollSensors(&set, MockRead, &smc, &sample));
    CHECK(sample.ShouldReconnect && set.ConsecutiveMisses == APPLE_CPUFREQ_THERMAL_MISS_LIMIT);

    /* 2. Zero profile keys present -> universal fallback probe finds Tp00 cleanly. */
    const APPLE_CPUFREQ_SOC_PROFILE *t6031 = AppleCpuFreqProfileForChipId(0x6031u);
    CHECK(t6031 != NULL);
    memset(&smc, 0, sizeof(smc));
    smc.Sensors[0] = (MockSensor){ "Tp00", true, true, 780, 0u };
    smc.Count = 1u;
    CHECK(AppleCpuFreqThermalProbeKeys(t6031, MockExists, &smc, &set));
    CHECK(set.UsedFallbackDieKeys);
    CHECK(set.DieKeyCount == 1u);
    CHECK(AppleCpuFreqThermalPollSensors(&set, MockRead, &smc, &sample));
    CHECK(sample.DieValidCount == 1u && sample.MaxDieDeciC == 780);

    /* 3. Zero profile AND zero fallback keys -> probe returns false cleanly. */
    memset(&smc, 0, sizeof(smc));
    CHECK(!AppleCpuFreqThermalProbeKeys(t6031, MockExists, &smc, &set));
    CHECK(set.DieKeyCount == 0u && set.SkinKeyCount == 0u);
}

/* FM-CPPC-1..5: IPC-weighted CPPC scaling across ALL 18 M1-M6 SoC profiles. */
static void
TestIpcWeightedCppcScaling(void)
{
    for (size_t i = 0; i < sizeof(kAllM1ToM6Chips) / sizeof(kAllM1ToM6Chips[0]); i++) {
        const APPLE_CPUFREQ_SOC_PROFILE *p = AppleCpuFreqProfileForChipId(kAllM1ToM6Chips[i]);
        CHECK(p != NULL);
        if (p == NULL)
            continue;

        uint32_t maxPPerf = 0u;
        for (uint32_t d = 0; d < p->DomainCount; d++) {
            const APPLE_CPUFREQ_DOMAIN_DESC *dom = &p->Domains[d];
            uint32_t w = AppleCpuFreqDomainIpcWeightPermille(p, d);
            CHECK(w >= 500u && w <= 1000u);

            APPLE_CPUFREQ_PERF_CAPS caps;
            CHECK(AppleCpuFreqQueryPerfCaps(p, d, &caps));
            /* Windows PoFx/PPM invariant: 0 < Lowest <= LowestNonlinear <= Nominal <= Highest */
            CHECK(caps.LowestPerformance > 0u);
            CHECK(caps.LowestPerformance <= caps.LowestNonlinearPerformance);
            CHECK(caps.LowestNonlinearPerformance <= caps.NominalPerformance);
            CHECK(caps.NominalPerformance <= caps.HighestPerformance);

            if (dom->Name[0] == 'P') {
                CHECK(w == 1000u);
                CHECK(caps.HighestPerformance == AppleCpuFreqStateMhz(p, d, dom->MaxState));
                if (caps.HighestPerformance > maxPPerf)
                    maxPPerf = caps.HighestPerformance;
            } else if (dom->Name[0] == 'E') {
                CHECK(w >= 500u && w <= 550u);
            } else if (dom->Name[0] == 'M') {
                CHECK(w >= 750u && w <= 800u);
            }

            /* Strict monotonicity and exact round-trip for every usable P-state */
            uint32_t prevPerf = 0u;
            for (uint32_t s = dom->MinState; s <= dom->MaxState; s++) {
                if (s < 32u && (dom->SkipStateMask & (1u << s)) != 0u)
                    continue;
                uint32_t perf = AppleCpuFreqStatePerf(p, d, s);
                CHECK(perf > prevPerf);
                prevPerf = perf;
                CHECK(AppleCpuFreqPerfToNearestState(p, d, perf) == s);
            }

            /* Boundary clamping */
            CHECK(AppleCpuFreqPerfToNearestState(p, d, 0u) == dom->MinState);
            CHECK(AppleCpuFreqPerfToNearestState(p, d, UINT32_MAX) == dom->MaxState);
        }

        /* Verify heterogeneous ratio vs P-core */
        CHECK(maxPPerf > 0u);
        for (uint32_t d = 0; d < p->DomainCount; d++) {
            const APPLE_CPUFREQ_DOMAIN_DESC *dom = &p->Domains[d];
            APPLE_CPUFREQ_PERF_CAPS caps;
            CHECK(AppleCpuFreqQueryPerfCaps(p, d, &caps));
            uint32_t pct = (caps.HighestPerformance * 100u) / maxPPerf;
            if (dom->Name[0] == 'E') {
                /* True IPC-weighted E-core throughput: ~30-45% of P-core (not 63-69%!) */
                CHECK(pct >= 28u && pct <= 45u);
            } else if (dom->Name[0] == 'M') {
                /* M5 Pro/Max M-core throughput: ~70-78% of P-core (not 95%!) */
                CHECK(pct >= 70u && pct <= 78u);
            }
        }
    }

    /* T8142 dominated P19 (4416 <= P18 4428) must never be selected by PerfToNearest */
    const APPLE_CPUFREQ_SOC_PROFILE *t8142 = AppleCpuFreqProfileForChipId(0x8142u);
    CHECK(t8142 != NULL);
    if (t8142 != NULL) {
        CHECK(AppleCpuFreqPerfToNearestState(t8142, 1u, 4416u) != 19u);
    }

    /* FM-CPPC-4: defensive fallback if IpcWeightPermille == 0 or > 1000 */
    APPLE_CPUFREQ_RESOLVED_PROFILE synth;
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8142u, NULL, 0u, &synth));
    synth.Profile.Domains[0].IpcWeightPermille = 0u;
    CHECK(AppleCpuFreqDomainIpcWeightPermille(&synth.Profile, 0u) == 1000u);
    CHECK(AppleCpuFreqStatePerf(&synth.Profile, 0u, 9u) == 3048u);
    synth.Profile.Domains[0].IpcWeightPermille = 9999u;
    CHECK(AppleCpuFreqDomainIpcWeightPermille(&synth.Profile, 0u) == 1000u);
}

/* FM-M1T-1..4: M1 T8103 turbo unlock (P13..P15 3096..3204 MHz) gated by active
 * SMC thermal monitoring, 4-bit DESIRED2 safety, and thermal hysteresis. */
static void
TestT8103ThermalGatedTurboUnlock(void)
{
    APPLE_CPUFREQ_RESOLVED_PROFILE rp;
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8103u, NULL, 0u, &rp));

    /* Before explicit thermal-gated unlock: safe P12 (2988 MHz) ceiling preserved. */
    CHECK(rp.Profile.Domains[1].MaxState == 12u);
    CHECK(rp.Profile.Domains[1].TurboMaxState == 15u);
    CHECK(AppleCpuFreqStateMhz(&rp.Profile, 1u, 12u) == 2988u);
    CHECK(AppleCpuFreqStateMhz(&rp.Profile, 1u, 15u) == 0u);
    uint64_t reg = 0u;
    CHECK(!AppleCpuFreqEncodePState(&rp.Profile, 1u, 0x00001001u, 15u, &reg));

    /* Refusal to unlock if SMC die keys are stripped/missing (FM-M1T-1). */
    APPLE_CPUFREQ_RESOLVED_PROFILE noTherm = rp;
    noTherm.Profile.Thermal.DieSmcKeyCount = 0u;
    noTherm.Profile.Thermal.DieSmcKeys = NULL;
    CHECK(!AppleCpuFreqEnableTurboStates(&noTherm));
    CHECK(noTherm.Profile.Domains[1].MaxState == 12u);

    /* With T8103 SMC die keys present: turbo P13..P15 (3096/3144/3204 MHz) unlocks! */
    CHECK(AppleCpuFreqEnableTurboStates(&rp));
    CHECK(rp.Profile.Domains[1].MaxState == 15u);
    CHECK(AppleCpuFreqDomainUnmanagedCap(&rp.Profile, 1u) == 12u);
    CHECK(AppleCpuFreqDomainUnmanagedCap(&rp.Profile, 0u) == 5u);
    CHECK(AppleCpuFreqStateMhz(&rp.Profile, 1u, 13u) == 3096u);
    CHECK(AppleCpuFreqStateMhz(&rp.Profile, 1u, 14u) == 3144u);
    CHECK(AppleCpuFreqStateMhz(&rp.Profile, 1u, 15u) == 3204u);

    /* CPPC caps reflect 3204 MHz on P-core and ~35% on E-core */
    APPLE_CPUFREQ_PERF_CAPS eCaps, pCaps;
    CHECK(AppleCpuFreqQueryPerfCaps(&rp.Profile, 0u, &eCaps));
    CHECK(AppleCpuFreqQueryPerfCaps(&rp.Profile, 1u, &pCaps));
    CHECK(pCaps.HighestPerformance == 3204u);
    CHECK(eCaps.HighestPerformance == 1135u); /* 2064 * 550 / 1000 */
    CHECK(AppleCpuFreqPerfToNearestState(&rp.Profile, 1u, 3204u) == 15u);

    /* FM-M1T-2: DESIRED1[4:0] and DESIRED2[15:12] encode P13..P15 cleanly (<= 0xF) */
    for (uint32_t s = 13u; s <= 15u; s++) {
        uint64_t before = 0x0000C00Cu;
        uint64_t encoded = 0u;
        CHECK(AppleCpuFreqEncodePState(&rp.Profile, 1u, before, s, &encoded));
        CHECK((encoded & APPLE_CPUFREQ_PSTATE_STATE_MASK) == s);
        CHECK(((encoded >> APPLE_CPUFREQ_PSTATE_DESIRED2_SHIFT) & 0xFu) == s);
        CHECK(AppleCpuFreqVerifyPStateReadback(&rp.Profile, before, encoded, s));
    }

    /* Thermal hysteresis: Normal=15, Warm=10, Hot=8, Critical=6 */
    APPLE_CPUFREQ_THERMAL_STATE ts;
    AppleCpuFreqThermalInit(&ts, &rp.Profile);
    CHECK(ts.MaxState[1] == 15u);
    CHECK(AppleCpuFreqThermalUpdate(&ts, 880, 400)); /* Die >= 88.0 C -> Warm */
    CHECK(ts.Level == AppleCpuFreqThermalWarm && ts.MaxState[1] == 10u);
    CHECK(AppleCpuFreqThermalUpdate(&ts, 930, 400)); /* Die >= 93.0 C -> Hot */
    CHECK(ts.Level == AppleCpuFreqThermalHot && ts.MaxState[1] == 8u);
    CHECK(AppleCpuFreqThermalUpdate(&ts, 970, 400)); /* Die >= 97.0 C -> Critical */
    CHECK(ts.Level == AppleCpuFreqThermalCritical && ts.MaxState[1] == 6u);
    CHECK(AppleCpuFreqThermalUpdate(&ts, 840, 450)); /* Cooled -> Normal */
    CHECK(ts.Level == AppleCpuFreqThermalNormal && ts.MaxState[1] == 15u);
    CHECK(AppleCpuFreqThermalUpdate(&ts, 700, 480)); /* Skin >= 48.0 C -> Warm */
    CHECK(ts.Level == AppleCpuFreqThermalWarm && ts.MaxState[1] == 10u);
}

static void
WriteLe32(uint8_t *buf, size_t *off, uint32_t v)
{
    buf[(*off)++] = (uint8_t)(v & 0xFFu);
    buf[(*off)++] = (uint8_t)((v >> 8) & 0xFFu);
    buf[(*off)++] = (uint8_t)((v >> 16) & 0xFFu);
    buf[(*off)++] = (uint8_t)((v >> 24) & 0xFFu);
}

static void
WriteAdtProp(uint8_t *buf, size_t *off, const char *name, const uint8_t *val, uint32_t sz)
{
    char nbuf[32];
    memset(nbuf, 0, sizeof(nbuf));
    size_t nlen = strlen(name);
    if (nlen >= sizeof(nbuf))
        nlen = sizeof(nbuf) - 1u;
    memcpy(nbuf, name, nlen);
    memcpy(buf + *off, nbuf, 32u);
    *off += 32u;
    WriteLe32(buf, off, sz);
    memcpy(buf + *off, val, sz);
    *off += sz;
    while ((*off & 3u) != 0u)
        buf[(*off)++] = 0u;
}

static size_t
BuildT8103OppAdt(uint8_t *buf, const uint32_t *pHz, size_t pCount)
{
    static const uint32_t eHz[5] = {
        600000000u, 972000000u, 1332000000u, 1704000000u, 2064000000u
    };
    uint8_t ePairs[5 * 8];
    uint8_t pPairs[16 * 8];
    size_t off = 0u;

    for (size_t i = 0; i < 5u; i++) {
        size_t o = i * 8u;
        WriteLe32(ePairs, &o, eHz[i]);
        WriteLe32(ePairs, &o, 650u + (uint32_t)i * 25u);
    }
    for (size_t i = 0; i < pCount; i++) {
        size_t o = i * 8u;
        WriteLe32(pPairs, &o, pHz[i]);
        WriteLe32(pPairs, &o, 650u + (uint32_t)i * 25u);
    }

    /* Root: device-tree (1 prop: name, 1 child: arm-io) */
    WriteLe32(buf, &off, 1u);
    WriteLe32(buf, &off, 1u);
    WriteAdtProp(buf, &off, "name", (const uint8_t *)"device-tree", 12u);

    /* arm-io (1 prop: name, 1 child: pmgr) */
    WriteLe32(buf, &off, 1u);
    WriteLe32(buf, &off, 1u);
    WriteAdtProp(buf, &off, "name", (const uint8_t *)"arm-io", 7u);

    /* pmgr (3 props: name, voltage-states1-sram, voltage-states5-sram; 0 children) */
    WriteLe32(buf, &off, 3u);
    WriteLe32(buf, &off, 0u);
    WriteAdtProp(buf, &off, "name", (const uint8_t *)"pmgr", 5u);
    WriteAdtProp(buf, &off, "voltage-states1-sram", ePairs, sizeof(ePairs));
    WriteAdtProp(buf, &off, "voltage-states5-sram", pPairs, (uint32_t)(pCount * 8u));
    return off;
}

/* FM-M1T-3: live ADT binning on T8103 (15-state full, 13-state binned, 12-state non-turbo). */
static void
TestT8103AdtBinnedTurbo(void)
{
    static const uint32_t fullPHz[15] = {
        600000000u,  828000000u, 1056000000u, 1284000000u, 1500000000u,
        1728000000u, 1956000000u, 2184000000u, 2388000000u, 2592000000u,
        2772000000u, 2988000000u, 3096000000u, 3144000000u, 3204000000u,
    };
    uint8_t adt[2048];
    APPLE_CPUFREQ_RESOLVED_PROFILE rp;

    /* 15-state live Hz ADT: resolves to safe P12, unlocks to live P15 (3204 MHz). */
    size_t sz15 = BuildT8103OppAdt(adt, fullPHz, 15u);
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8103u, adt, (uint32_t)sz15, &rp));
    CHECK(rp.AdtOppDomainMask == 0x3u);
    CHECK(rp.Profile.Domains[1].MaxState == 12u);
    CHECK(rp.Profile.Domains[1].TurboMaxState == 15u);
    CHECK(AppleCpuFreqEnableTurboStates(&rp));
    CHECK(rp.Profile.Domains[1].MaxState == 15u);
    CHECK(AppleCpuFreqStateMhz(&rp.Profile, 1u, 15u) == 3204u);

    /* 13-state binned ADT: unlocks only to P13 (3096 MHz), never P14/P15. */
    size_t sz13 = BuildT8103OppAdt(adt, fullPHz, 13u);
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8103u, adt, (uint32_t)sz13, &rp));
    CHECK(rp.Profile.Domains[1].MaxState == 12u);
    CHECK(rp.Profile.Domains[1].TurboMaxState == 13u);
    CHECK(AppleCpuFreqEnableTurboStates(&rp));
    CHECK(rp.Profile.Domains[1].MaxState == 13u);
    CHECK(AppleCpuFreqStateMhz(&rp.Profile, 1u, 13u) == 3096u);
    CHECK(AppleCpuFreqStateMhz(&rp.Profile, 1u, 14u) == 0u);

    /* 12-state ADT: no turbo states available to unlock. */
    size_t sz12 = BuildT8103OppAdt(adt, fullPHz, 12u);
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8103u, adt, (uint32_t)sz12, &rp));
    CHECK(rp.Profile.Domains[1].MaxState == 12u);
    CHECK(rp.Profile.Domains[1].TurboMaxState == 0u);
    CHECK(!AppleCpuFreqEnableTurboStates(&rp));
    CHECK(rp.Profile.Domains[1].MaxState == 12u);
}

/* The SMC's request to cool down: state 2 everywhere, as in Linux. */
static void
TestCooldownCap(void)
{
    static const uint32_t chips[] = {
        0x8142u, 0x8152u, 0x6031u, 0x6030u, 0x8103u, 0x6000u, 0x6001u,
        0x6002u, 0x8112u, 0x6020u, 0x6021u, 0x6022u, 0x8122u, 0x8132u,
        0x6040u, 0x6041u, 0x6050u, 0x6051u,
    };
    const APPLE_CPUFREQ_SOC_PROFILE *t8142 = AppleCpuFreqProfileForChipId(0x8142u);
    APPLE_CPUFREQ_SOC_PROFILE made;
    uint32_t c, i;

    for (c = 0u; c < sizeof(chips) / sizeof(chips[0]); c++) {
        const APPLE_CPUFREQ_SOC_PROFILE *p = AppleCpuFreqProfileForChipId(chips[c]);
        CHECK(p != NULL);
        for (i = 0u; p != NULL && i < p->DomainCount; i++) {
            const APPLE_CPUFREQ_DOMAIN_DESC *d = &p->Domains[i];
            uint32_t cap = AppleCpuFreqDomainCooldownCap(p, i);

            CHECK(cap == 2u);
            CHECK(cap >= d->MinState && cap <= d->MaxState);
            CHECK(AppleCpuFreqStateMhz(p, i, cap) != 0u);
            /* never above what the hottest thermal level already allows */
            CHECK(cap <= d->ThermalMaxState[AppleCpuFreqThermalCritical]);
        }
    }

    /* M5: the same clocks Linux holds, 972 and 1308 MHz. */
    CHECK(AppleCpuFreqStateMhz(t8142, 0u, AppleCpuFreqDomainCooldownCap(t8142, 0u)) == 972u);
    CHECK(AppleCpuFreqStateMhz(t8142, 1u, AppleCpuFreqDomainCooldownCap(t8142, 1u)) == 1308u);

    /* A skipped state is stepped over; a higher MinState wins; a table with nothing in
     * between gives MaxState; no profile and no domain give 0. */
    made = *t8142;
    made.Domains[1].SkipStateMask = (1u << 2) | (1u << 3);
    CHECK(AppleCpuFreqDomainCooldownCap(&made, 1u) == 4u);
    made.Domains[1].MinState = 5u;
    CHECK(AppleCpuFreqDomainCooldownCap(&made, 1u) == 5u);
    made.Domains[0].MinState = 1u;
    made.Domains[0].MaxState = 1u;
    CHECK(AppleCpuFreqDomainCooldownCap(&made, 0u) == 1u);
    CHECK(AppleCpuFreqDomainCooldownCap(NULL, 0u) == 0u);
    CHECK(AppleCpuFreqDomainCooldownCap(t8142, t8142->DomainCount) == 0u);
}

int
main(void)
{
    TestAllSocThermalTables();
    TestSmcFloatAndSampleValidation();
    TestResilientThermalProbingAndPolling();
    TestIpcWeightedCppcScaling();
    TestT8103ThermalGatedTurboUnlock();
    TestT8103AdtBinnedTurbo();
    TestCooldownCap();

    if (failures != 0) {
        printf("AppleCpuFreqCore: %d test(s) failed\n", failures);
        return 1;
    }
    printf("AppleCpuFreqCore: all tests passed\n");
    return 0;
}
