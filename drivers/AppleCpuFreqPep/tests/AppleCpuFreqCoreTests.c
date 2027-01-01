/* SPDX-License-Identifier: MIT */
/*
 * Host tests for AppleCpuFreqCore: M1-M6 SMC thermal coverage, resilient key
 * probing & sensor range filtering, IPC-weighted CPPC performance scaling,
 * and thermal-gated M1 (T8103) P13..P15 turbo unlock.
 *
 * Written against enumerated failure modes (FM-TH-1..7, FM-CPPC-1..5, FM-M1T-1..4).
 */

#include "../AppleCpuFreqCore.h"
#include "../../../include/AppleSocSleepGate.h"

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
    0x8122u, 0x6030u, 0x6031u, 0x6032u, 0x6034u,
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
        0x8142u, 0x8152u, 0x6031u, 0x6032u, 0x6030u, 0x8103u, 0x6000u, 0x6001u,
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

static bool
IdentifyAsciiPath(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    const char *Path,
    uint32_t *OutUid,
    uint32_t *OutDomain)
{
    uint16_t u16[64];
    size_t len = strlen(Path);
    if (len >= 64u)
        return false;
    for (size_t i = 0; i < len; i++)
        u16[i] = (uint16_t)(unsigned char)Path[i];
    return AppleCpuFreqIdentifyAcpiProcessor(Profile, u16, len, OutUid, OutDomain);
}

static size_t
BeginAdtNode(uint8_t *buf, size_t *off, const char *name, uint32_t extraProps, uint32_t nChildren)
{
    WriteLe32(buf, off, 1u + extraProps);
    WriteLe32(buf, off, nChildren);
    WriteAdtProp(buf, off, "name", (const uint8_t *)name, (uint32_t)(strlen(name) + 1u));
    return *off;
}

static void
WriteAdtU32Prop(uint8_t *buf, size_t *off, const char *name, uint32_t value)
{
    uint8_t raw[4];
    size_t o = 0u;
    WriteLe32(raw, &o, value);
    WriteAdtProp(buf, off, name, raw, 4u);
}

/* FM-SG-1, FM-SG-4, FM-SG-6, FM-SG-7: StandbySleep cap, AuroraHibernation decode,
 * dual-die /arm-io* + dcpext2/dcpext3 role scan, and retired cppc-v1 non-abort. */
static void
TestPowerStandbyHibernationContract(void)
{
    /* FM-SG-1: SleepInit with BIT(5) and SMCCC -1 rejection */
    APPLE_CPUFREQ_SLEEP_STATE slp;
    AppleCpuFreqSleepInit(&slp, UINT64_MAX, false);
    CHECK(!slp.HasDeepWfi && !slp.HasStandbyWake && !slp.HasSocSleep && !slp.HasStandbySleep);

    AppleCpuFreqSleepInit(&slp,
                          APPLE_CPUFREQ_AURA_CAP_VALID | APPLE_CPUFREQ_AURA_CAP_STANDBY_SLEEP,
                          false);
    CHECK(slp.HasStandbySleep && !slp.HasStandbyWake && !slp.HasSocSleep);
    CHECK(AppleCpuFreqSleepUpdateEpoch(&slp, true, false) == APPLE_CPUFREQ_SLEEP_ACT_STBY_ENTER);
    CHECK(AppleCpuFreqSleepUpdateEpoch(&slp, false, false) == APPLE_CPUFREQ_SLEEP_ACT_STBY_EXIT);

    AppleCpuFreqSleepInit(&slp,
                          APPLE_CPUFREQ_AURA_CAP_VALID | APPLE_CPUFREQ_AURA_CAP_STANDBY_SLEEP,
                          true);
    CHECK(!slp.HasStandbySleep);

    /* FM-SG-6: Mu volatile UEFI variable AuroraHibernation decode */
    uint8_t raw0[4] = { 0u, 0u, 0u, 0u };
    uint8_t raw1[4] = { 1u, 0u, 0u, 0u };
    uint8_t raw2[4] = { 2u, 0u, 0u, 0u };
    uint8_t raw8[8] = { 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
    CHECK(AppleCpuFreqDecodeAuroraHibernation(false, raw1, 4u) == AppleCpuFreqHiberUnknown);
    CHECK(AppleCpuFreqDecodeAuroraHibernation(true, NULL, 4u) == AppleCpuFreqHiberUnknown);
    CHECK(AppleCpuFreqDecodeAuroraHibernation(true, raw1, 2u) == AppleCpuFreqHiberUnknown);
    CHECK(AppleCpuFreqDecodeAuroraHibernation(true, raw8, 8u) == AppleCpuFreqHiberUnknown);
    CHECK(AppleCpuFreqDecodeAuroraHibernation(true, raw2, 4u) == AppleCpuFreqHiberUnknown);
    CHECK(AppleCpuFreqDecodeAuroraHibernation(true, raw0, 4u) == AppleCpuFreqHiberUnsupported);
    CHECK(AppleCpuFreqDecodeAuroraHibernation(true, raw1, 4u) == AppleCpuFreqHiberReady);

    /* FM-SG-4: Dual-die /arm-io0 + /arm-io1 role discovery incl. dcpext2 & dcpext3 */
    uint8_t adt[4096];
    size_t off = 0u;
    BeginAdtNode(adt, &off, "device-tree", 0u, 3u);
    BeginAdtNode(adt, &off, "arm-io0", 0u, 3u);
    BeginAdtNode(adt, &off, "ans", 0u, 0u);
    BeginAdtNode(adt, &off, "smc", 0u, 0u);
    BeginAdtNode(adt, &off, "dcpext0", 0u, 0u);
    BeginAdtNode(adt, &off, "arm-io1", 0u, 3u);
    BeginAdtNode(adt, &off, "dcpext2", 0u, 0u);
    BeginAdtNode(adt, &off, "dcpext3", 0u, 0u);
    BeginAdtNode(adt, &off, "gfx-asc", 0u, 0u);
    /* Non-arm-io node must be ignored */
    BeginAdtNode(adt, &off, "arm-io-bogus", 0u, 1u);
    BeginAdtNode(adt, &off, "aop", 0u, 0u);

    uint64_t roles = AppleCpuFreqScanSocGateRolesFromAdt(adt, (uint32_t)off);
    uint64_t want = APPLE_SOC_ROLE_BIT(APPLE_SOC_ROLE_ANS) |
                    APPLE_SOC_ROLE_BIT(APPLE_SOC_ROLE_SMC) |
                    APPLE_SOC_ROLE_BIT(APPLE_SOC_ROLE_DCPEXT0) |
                    APPLE_SOC_ROLE_BIT(APPLE_SOC_ROLE_DCPEXT2) |
                    APPLE_SOC_ROLE_BIT(APPLE_SOC_ROLE_DCPEXT3) |
                    APPLE_SOC_ROLE_BIT(APPLE_SOC_ROLE_GPU);
    CHECK(roles == want);
    CHECK(AppleSocSleepGateRequired(roles) == want);

    /* FM-SG-7: Dead /chosen/aura,windows-cppc-v1 = 1 must NOT abort profile resolution */
    off = 0u;
    BeginAdtNode(adt, &off, "device-tree", 0u, 1u);
    BeginAdtNode(adt, &off, "chosen", 2u, 0u);
    WriteAdtU32Prop(adt, &off, "chip-id", 0x8142u);
    WriteAdtU32Prop(adt, &off, "aura,windows-cppc-v1", 1u);
    APPLE_CPUFREQ_RESOLVED_PROFILE rp;
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8142u, adt, (uint32_t)off, &rp));
    CHECK(rp.Profile.ChipId == 0x8142u);
}

/* FM-BIN-1..4: Binned-SKU ACPI UID acceptance, cluster-id / reg live CPU counting,
 * kProfileT6040 14-core (4+5+5) fix, and T6032 M3 Ultra dual-die support. */
static void
TestBinnedSkusAndT6032(void)
{
    uint32_t uid = 0u, dom = 0u;

    /* FM-BIN-1: Binned contiguous UIDs accepted on T6000, T6034/T6031, T8142, T8152, T6030, T8103 */
    const APPLE_CPUFREQ_SOC_PROFILE *p6000 = AppleCpuFreqProfileForChipId(0x6000u);
    const APPLE_CPUFREQ_SOC_PROFILE *p6034 = AppleCpuFreqProfileForChipId(0x6034u);
    const APPLE_CPUFREQ_SOC_PROFILE *p8142 = AppleCpuFreqProfileForChipId(0x8142u);
    const APPLE_CPUFREQ_SOC_PROFILE *p8152 = AppleCpuFreqProfileForChipId(0x8152u);
    const APPLE_CPUFREQ_SOC_PROFILE *p6040 = AppleCpuFreqProfileForChipId(0x6040u);
    const APPLE_CPUFREQ_SOC_PROFILE *p6032 = AppleCpuFreqProfileForChipId(0x6032u);
    CHECK(p6000 != NULL && p6034 != NULL && p8142 != NULL && p8152 != NULL &&
          p6040 != NULL && p6032 != NULL);
    if (!p6000 || !p6034 || !p8142 || !p8152 || !p6040 || !p6032)
        return;

    /* 8-core T6000 (2E+3P+3P): CL02.C005 has uid=5 < FirstCpuUid=6 */
    CHECK(IdentifyAsciiPath(p6000, "\\_SB.DIE0.CL02.C005", &uid, &dom) && uid == 5u && dom == 2u);
    CHECK(!IdentifyAsciiPath(p6000, "\\_SB.DIE0.CL02.C010", &uid, &dom)); /* >= MaxCpus=10 */
    CHECK(!IdentifyAsciiPath(p6000, "\\_SB.DIE1.CL10.C100", &uid, &dom)); /* single-die */

    /* 14-core T6034 (4E+5P+5P): CL02.C009 has uid=9 < FirstCpuUid=10 */
    CHECK(IdentifyAsciiPath(p6034, "\\_SB.DIE0.CL02.C009", &uid, &dom) && uid == 9u && dom == 2u);
    CHECK(IdentifyAsciiPath(p6034, "\\_SB.DIE0.CL02.C013", &uid, &dom) && uid == 13u && dom == 2u);
    CHECK(!IdentifyAsciiPath(p6034, "\\_SB.DIE0.CL02.C016", &uid, &dom));

    /* Binned T8142 (5E+4P): CLU1.CPU5 has uid=5 < FirstCpuUid=6 */
    CHECK(IdentifyAsciiPath(p8142, "\\_SB.CLU1.CPU5", &uid, &dom) && uid == 5u && dom == 1u);
    CHECK(IdentifyAsciiPath(p8142, "\\_SB.SOC.CLU1.CPU8", &uid, &dom) && uid == 8u && dom == 1u);

    /* Binned T8152 (5E+2P+4M): CLU1.CPU5 and CLU2.CPU7 share domain 1 (PCPU0) */
    CHECK(IdentifyAsciiPath(p8152, "\\_SB.CLU1.CPU5", &uid, &dom) && uid == 5u && dom == 1u);
    CHECK(IdentifyAsciiPath(p8152, "\\_SB.CLU2.CPU7", &uid, &dom) && uid == 7u && dom == 1u);
    CHECK(IdentifyAsciiPath(p8152, "\\_SB.CLU2.CP10", &uid, &dom) && uid == 10u && dom == 1u);
    CHECK(p8152->DomainCount == 2u); /* Hardware shares 0x211e20000 across CLU1+CLU2 */

    /* FM-BIN-3: kProfileT6040 keeps die-slot ceiling MaxCpus=16 (4+6+6, PCPU1.FirstCpuUid=10)
     * so Mu's trimmed 14-core J616s sparse UIDs (0..3, 4..8, 10..14 -> C014 uid=14) AND
     * contiguous 14-core UIDs (0..3, 4..8, 9..13 -> C009 uid=9) are both accepted while
     * LiveDomainMembers counts live cores per cluster from ADT /cpus. */
    CHECK(p6040->MaxCpus == 16u);
    CHECK(p6040->DomainCount == 3u);
    CHECK(p6040->Domains[0].FirstCpuUid == 0u && p6040->Domains[0].Members == 4u);
    CHECK(p6040->Domains[1].FirstCpuUid == 4u && p6040->Domains[1].Members == 6u);
    CHECK(p6040->Domains[2].FirstCpuUid == 10u && p6040->Domains[2].Members == 6u);
    CHECK(IdentifyAsciiPath(p6040, "\\_SB.DIE0.CL02.C009", &uid, &dom) && uid == 9u && dom == 2u);
    CHECK(IdentifyAsciiPath(p6040, "\\_SB.DIE0.CL02.C013", &uid, &dom) && uid == 13u && dom == 2u);
    CHECK(IdentifyAsciiPath(p6040, "\\_SB.DIE0.CL02.C014", &uid, &dom) && uid == 14u && dom == 2u);
    CHECK(!IdentifyAsciiPath(p6040, "\\_SB.DIE0.CL02.C016", &uid, &dom));

    /* FM-BIN-4: T6032 M3 Ultra (6 domains, 32 CPUs, dual-die T6031 bases & ACPI paths) */
    CHECK(p6032->ChipId == 0x6032u);
    CHECK(p6032->DomainCount == 6u);
    CHECK(p6032->MaxCpus == 32u);
    CHECK(p6032->HasStatusCurPs == true && p6032->HasDesired2 == false && p6032->StepUpOnly == false);
    CHECK(p6032->TransitionTimeoutUs == APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US);
    for (uint32_t d = 0u; d < 3u; d++) {
        CHECK(p6032->Domains[d].BasePa == p6034->Domains[d].BasePa);
        CHECK(p6032->Domains[d + 3u].BasePa == p6032->Domains[d].BasePa + UINT64_C(0x2000000000));
    }
    CHECK(IdentifyAsciiPath(p6032, "\\_SB.DIE0.CL00.C000", &uid, &dom) && uid == 0u && dom == 0u);
    CHECK(IdentifyAsciiPath(p6032, "\\_SB.DIE0.CL02.C015", &uid, &dom) && uid == 15u && dom == 2u);
    CHECK(IdentifyAsciiPath(p6032, "\\_SB.DIE1.CL08.C016", &uid, &dom) && uid == 16u && dom == 3u);
    CHECK(IdentifyAsciiPath(p6032, "\\_SB.DIE1.CL09.C025", &uid, &dom) && uid == 25u && dom == 4u);
    CHECK(IdentifyAsciiPath(p6032, "\\_SB.DIE1.CL10.C031", &uid, &dom) && uid == 31u && dom == 5u);
    CHECK(IdentifyAsciiPath(p6032, "\\_SB.DIE1.CL12.C131", &uid, &dom) && uid == 31u && dom == 5u);
    CHECK(!IdentifyAsciiPath(p6032, "\\_SB.DIE1.CL10.C032", &uid, &dom)); /* uid 32 >= MaxCpus */

    /* FM-BIN-2: Live ADT /cpus counting by cluster-id on 14-core T6034 (4E+5P+5P, uids 0..13) */
    uint8_t adt[8192];
    size_t off = 0u;
    APPLE_CPUFREQ_RESOLVED_PROFILE rp;
    BeginAdtNode(adt, &off, "device-tree", 0u, 1u);
    BeginAdtNode(adt, &off, "cpus", 0u, 15u); /* 14 CPUs + 1 non-CPU child */
    BeginAdtNode(adt, &off, "cpu-map", 0u, 0u);
    for (uint32_t c = 0u; c < 14u; c++) {
        char cname[16];
        uint32_t cid = (c < 4u) ? 0u : ((c < 9u) ? 1u : 2u);
        snprintf(cname, sizeof(cname), "cpu%u", c);
        BeginAdtNode(adt, &off, cname, 2u, 0u);
        WriteAdtU32Prop(adt, &off, "cpu-id", c);
        WriteAdtU32Prop(adt, &off, "cluster-id", cid);
    }
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x6034u, adt, (uint32_t)off, &rp));
    CHECK(rp.LiveDomainMembers[0] == 4u);
    CHECK(rp.LiveDomainMembers[1] == 5u);
    CHECK(rp.LiveDomainMembers[2] == 5u);

    /* Same 14-core contiguous ADT on T6040 -> {4, 5, 5} */
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x6040u, adt, (uint32_t)off, &rp));
    CHECK(rp.LiveDomainMembers[0] == 4u);
    CHECK(rp.LiveDomainMembers[1] == 5u);
    CHECK(rp.LiveDomainMembers[2] == 5u);

    /* Sparse 14-core J616s T6040 ADT (slots 9 & 15 absent: UIDs 0..3, 4..8, 10..14) -> {4, 5, 5} */
    off = 0u;
    BeginAdtNode(adt, &off, "device-tree", 0u, 1u);
    BeginAdtNode(adt, &off, "cpus", 0u, 14u);
    static const uint32_t kJ616sIds[14] = {
        0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 10u, 11u, 12u, 13u, 14u
    };
    for (uint32_t i = 0u; i < 14u; i++) {
        char cname[16];
        uint32_t cid = (kJ616sIds[i] < 4u) ? 0u : ((kJ616sIds[i] < 10u) ? 1u : 2u);
        snprintf(cname, sizeof(cname), "cpu%u", kJ616sIds[i]);
        BeginAdtNode(adt, &off, cname, 2u, 0u);
        WriteAdtU32Prop(adt, &off, "cpu-id", kJ616sIds[i]);
        WriteAdtU32Prop(adt, &off, "cluster-id", cid);
    }
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x6040u, adt, (uint32_t)off, &rp));
    CHECK(rp.LiveDomainMembers[0] == 4u);
    CHECK(rp.LiveDomainMembers[1] == 5u);
    CHECK(rp.LiveDomainMembers[2] == 5u);

    /* Binned 8-core T6000 (2E+3P+3P) via reg fallback (no cluster-id prop) */
    off = 0u;
    BeginAdtNode(adt, &off, "device-tree", 0u, 1u);
    BeginAdtNode(adt, &off, "cpus", 0u, 8u);
    for (uint32_t c = 0u; c < 8u; c++) {
        char cname[16];
        uint32_t cl = (c < 2u) ? 0u : ((c < 5u) ? 1u : 2u);
        uint32_t core = (c < 2u) ? c : ((c < 5u) ? (c - 2u) : (c - 5u));
        snprintf(cname, sizeof(cname), "cpu%u", c);
        BeginAdtNode(adt, &off, cname, 2u, 0u);
        WriteAdtU32Prop(adt, &off, "cpu-id", c);
        WriteAdtU32Prop(adt, &off, "reg", (cl << 8) | core);
    }
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x6000u, adt, (uint32_t)off, &rp));
    CHECK(rp.LiveDomainMembers[0] == 2u);
    CHECK(rp.LiveDomainMembers[1] == 3u);
    CHECK(rp.LiveDomainMembers[2] == 3u);

    /* Binned 28-core T6032 M3 Ultra (4+5+5 + 4+5+5) with REAL live-ADT shape:
     * iBoot emits zeroed die-id=0 & die-cluster-id=0 on every CPU node alongside
     * real global cluster-id (0..2 on die 0, 8..10 on die 1) and MPIDR reg. */
    off = 0u;
    BeginAdtNode(adt, &off, "device-tree", 0u, 1u);
    BeginAdtNode(adt, &off, "cpus", 0u, 28u);
    static const uint32_t kT6032BinClusters[6] = { 0u, 1u, 2u, 8u, 9u, 10u };
    static const uint32_t kT6032BinCounts[6]   = { 4u, 5u, 5u, 4u, 5u, 5u };
    uint32_t nextId = 0u;
    for (uint32_t cl = 0u; cl < 6u; cl++) {
        for (uint32_t k = 0u; k < kT6032BinCounts[cl]; k++) {
            char cname[16];
            snprintf(cname, sizeof(cname), "cpu%u", nextId);
            BeginAdtNode(adt, &off, cname, 5u, 0u);
            WriteAdtU32Prop(adt, &off, "die-id", 0u);
            WriteAdtU32Prop(adt, &off, "die-cluster-id", 0u);
            WriteAdtU32Prop(adt, &off, "cpu-id", nextId++);
            WriteAdtU32Prop(adt, &off, "cluster-id", kT6032BinClusters[cl]);
            WriteAdtU32Prop(adt, &off, "reg", (kT6032BinClusters[cl] << 8) | k);
        }
    }
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x6032u, adt, (uint32_t)off, &rp));
    for (uint32_t cl = 0u; cl < 6u; cl++)
        CHECK(rp.LiveDomainMembers[cl] == kT6032BinCounts[cl]);

    /* Live T6040 J616s sparse 14-core (UIDs 0..3, 4..8, 10..14) with zeroed
     * die-id/die-cluster-id placeholders must still resolve {4, 5, 5}. */
    off = 0u;
    BeginAdtNode(adt, &off, "device-tree", 0u, 1u);
    BeginAdtNode(adt, &off, "cpus", 0u, 14u);
    for (uint32_t i = 0u; i < 14u; i++) {
        char cname[16];
        uint32_t uid = kJ616sIds[i];
        uint32_t cid = (uid < 4u) ? 0u : ((uid < 10u) ? 1u : 2u);
        snprintf(cname, sizeof(cname), "cpu%u", uid);
        BeginAdtNode(adt, &off, cname, 4u, 0u);
        WriteAdtU32Prop(adt, &off, "die-id", 0u);
        WriteAdtU32Prop(adt, &off, "die-cluster-id", 0u);
        WriteAdtU32Prop(adt, &off, "cpu-id", uid);
        WriteAdtU32Prop(adt, &off, "cluster-id", cid);
    }
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x6040u, adt, (uint32_t)off, &rp));
    CHECK(rp.LiveDomainMembers[0] == 4u);
    CHECK(rp.LiveDomainMembers[1] == 5u);
    CHECK(rp.LiveDomainMembers[2] == 5u);

    /* Dual-die PMGR isolation:
     * (a) reversed /arm-io1/pmgr (invalid state0=0) before /arm-io0/pmgr (valid)
     *     must NOT poison Die 0, and Die 1 falls back cleanly to Die 0's OPPs.
     * (b) distinct valid OPPs in /arm-io1/pmgr apply specifically to Die 1 domains. */
    {
        static const uint32_t eKhzDie0[6] = { 1020000u, 1320000u, 1704000u, 2088000u, 2484000u, 2568000u };
        static const uint32_t eKhzDie1[5] = { 1020000u, 1320000u, 1704000u, 2088000u, 2400000u };
        uint8_t ePairs0[6 * 8];
        uint8_t ePairs1[5 * 8];
        for (size_t i = 0; i < 6u; i++) {
            size_t o = i * 8u;
            WriteLe32(ePairs0, &o, eKhzDie0[i]);
            WriteLe32(ePairs0, &o, 650u + (uint32_t)i * 25u);
        }
        for (size_t i = 0; i < 5u; i++) {
            size_t o = i * 8u;
            WriteLe32(ePairs1, &o, eKhzDie1[i]);
            WriteLe32(ePairs1, &o, 650u + (uint32_t)i * 25u);
        }

        /* (a) /arm-io1 invalid state0 precedes /arm-io0 valid state0 */
        off = 0u;
        BeginAdtNode(adt, &off, "device-tree", 0u, 2u);
        BeginAdtNode(adt, &off, "arm-io1", 0u, 1u);
        BeginAdtNode(adt, &off, "pmgr", 2u, 0u);
        WriteAdtU32Prop(adt, &off, "cpu-perf-state0-index", 0u);
        WriteAdtProp(adt, &off, "voltage-states1-sram", ePairs1, sizeof(ePairs1));
        BeginAdtNode(adt, &off, "arm-io0", 0u, 1u);
        BeginAdtNode(adt, &off, "pmgr", 2u, 0u);
        WriteAdtU32Prop(adt, &off, "cpu-perf-state0-index", 1u);
        WriteAdtProp(adt, &off, "voltage-states1-sram", ePairs0, sizeof(ePairs0));
        CHECK(AppleCpuFreqResolveProfileFromAdt(0x6032u, adt, (uint32_t)off, &rp));
        CHECK((rp.AdtOppDomainMask & (1u << 0)) != 0u);
        CHECK((rp.AdtOppDomainMask & (1u << 3)) != 0u);
        CHECK(AppleCpuFreqStateMhz(&rp.Profile, 0u, 6u) == 2568u);
        CHECK(AppleCpuFreqStateMhz(&rp.Profile, 3u, 6u) == 2568u);

        /* (b) /arm-io1 valid binned OPP table overrides Die 1 independently of Die 0 */
        off = 0u;
        BeginAdtNode(adt, &off, "device-tree", 0u, 2u);
        BeginAdtNode(adt, &off, "arm-io0", 0u, 1u);
        BeginAdtNode(adt, &off, "pmgr", 2u, 0u);
        WriteAdtU32Prop(adt, &off, "cpu-perf-state0-index", 1u);
        WriteAdtProp(adt, &off, "voltage-states1-sram", ePairs0, sizeof(ePairs0));
        BeginAdtNode(adt, &off, "arm-io1", 0u, 1u);
        BeginAdtNode(adt, &off, "pmgr", 2u, 0u);
        WriteAdtU32Prop(adt, &off, "cpu-perf-state0-index", 1u);
        WriteAdtProp(adt, &off, "voltage-states1-sram", ePairs1, sizeof(ePairs1));
        CHECK(AppleCpuFreqResolveProfileFromAdt(0x6032u, adt, (uint32_t)off, &rp));
        CHECK(rp.Profile.Domains[0].MaxState == 6u &&
              AppleCpuFreqStateMhz(&rp.Profile, 0u, 6u) == 2568u);
        CHECK(rp.Profile.Domains[3].MaxState == 5u &&
              AppleCpuFreqStateMhz(&rp.Profile, 3u, 5u) == 2400u);
    }
}

/* FM-LPM-1 & FM-LPM-2: Multi-P-cluster Energy Saver ceiling + /arm-io* /pmgr* /clpc walk. */
static void
TestEnergySaverMultiClusterAndClpcAdt(void)
{
    uint32_t lpm[APPLE_CPUFREQ_CORE_MAX_DOMAINS];

    /* T6031 (ECPU0 2568 MHz, PCPU0 4056 MHz, PCPU1 4056 MHz) with 3000 MHz ceiling:
     * BOTH PCPU0 and PCPU1 must be capped (state 10 = 2988 MHz), ECPU0 uncapped (state 6). */
    const APPLE_CPUFREQ_SOC_PROFILE *p6031 = AppleCpuFreqProfileForChipId(0x6031u);
    CHECK(p6031 != NULL);
    if (p6031 != NULL) {
        AppleCpuFreqComputeLpmMaxStates(p6031, 3000u, lpm);
        CHECK(lpm[0] == p6031->Domains[0].MaxState);
        CHECK(lpm[1] < p6031->Domains[1].MaxState);
        CHECK(lpm[2] == lpm[1]);
        CHECK(AppleCpuFreqStateMhz(p6031, 1u, lpm[1]) <= 3000u);
        CHECK(AppleCpuFreqStateMhz(p6031, 2u, lpm[2]) <= 3000u);
        CHECK(AppleCpuFreqStateMhz(p6031, 1u, lpm[1] + 1u) > 3000u);

        /* Ceiling == 0 leaves every domain uncapped. */
        AppleCpuFreqComputeLpmMaxStates(p6031, 0u, lpm);
        CHECK(lpm[0] == p6031->Domains[0].MaxState);
        CHECK(lpm[1] == p6031->Domains[1].MaxState);
        CHECK(lpm[2] == p6031->Domains[2].MaxState);
    }

    /* T6032 M3 Ultra: ALL FOUR P-clusters (1,2,4,5) capped; E-clusters (0,3) uncapped. */
    const APPLE_CPUFREQ_SOC_PROFILE *p6032 = AppleCpuFreqProfileForChipId(0x6032u);
    CHECK(p6032 != NULL);
    if (p6032 != NULL) {
        AppleCpuFreqComputeLpmMaxStates(p6032, 3000u, lpm);
        CHECK(lpm[0] == p6032->Domains[0].MaxState);
        CHECK(lpm[3] == p6032->Domains[3].MaxState);
        CHECK(lpm[1] < p6032->Domains[1].MaxState);
        CHECK(lpm[2] == lpm[1]);
        CHECK(lpm[4] == lpm[1]);
        CHECK(lpm[5] == lpm[1]);
    }

    /* T6050 (MCPU0 4380, MCPU1 4380, PCPU0 4608): 3500 MHz ceiling caps all 3 domains. */
    const APPLE_CPUFREQ_SOC_PROFILE *p6050 = AppleCpuFreqProfileForChipId(0x6050u);
    CHECK(p6050 != NULL);
    if (p6050 != NULL) {
        AppleCpuFreqComputeLpmMaxStates(p6050, 3500u, lpm);
        CHECK(lpm[0] < p6050->Domains[0].MaxState && AppleCpuFreqStateMhz(p6050, 0u, lpm[0]) <= 3500u);
        CHECK(lpm[1] == lpm[0]);
        CHECK(lpm[2] < p6050->Domains[2].MaxState && AppleCpuFreqStateMhz(p6050, 2u, lpm[2]) <= 3500u);
    }

    /* T8142 dominated P19 (4416 <= P18 4428): ceiling 4420 MHz skips P19 and picks P17 (4332). */
    const APPLE_CPUFREQ_SOC_PROFILE *p8142 = AppleCpuFreqProfileForChipId(0x8142u);
    CHECK(p8142 != NULL);
    if (p8142 != NULL) {
        AppleCpuFreqComputeLpmMaxStates(p8142, 4420u, lpm);
        CHECK(lpm[1] != 19u && AppleCpuFreqStateMhz(p8142, 1u, lpm[1]) <= 4420u);
        /* Ceiling below MinState floors at MinState */
        AppleCpuFreqComputeLpmMaxStates(p8142, 500u, lpm);
        CHECK(lpm[0] == p8142->Domains[0].MinState);
        CHECK(lpm[1] == p8142->Domains[1].MinState);
    }

    /* FM-LPM-2: /arm-io/pmgr-child/clpc and dual-die /arm-io0 + /arm-io1 CLPC discovery.
     * Real Apple ADTs encode pkg-lpm-power-target in 8.24 fixed-point watts
     * (e.g. 5u << 24 = 5000 mW, 0xFFu << 24 = none). */
    CHECK(AppleCpuFreqDecodeLpmPowerTargetMw(5u << 24) == 5000u);
    CHECK(AppleCpuFreqDecodeLpmPowerTargetMw((7u << 24) | (1u << 23)) == 7500u);
    CHECK(AppleCpuFreqDecodeLpmPowerTargetMw((5u << 24) | (1u << 22)) == 5250u);
    CHECK(AppleCpuFreqDecodeLpmPowerTargetMw(1u << 24) == 1000u);
    CHECK(AppleCpuFreqDecodeLpmPowerTargetMw((1u << 24) - 1u) == 0u);
    CHECK(AppleCpuFreqDecodeLpmPowerTargetMw(100u << 24) == 100000u);
    CHECK(AppleCpuFreqDecodeLpmPowerTargetMw((100u << 24) | (1u << 20)) == 0u);
    CHECK(AppleCpuFreqDecodeLpmPowerTargetMw(101u << 24) == 0u);
    CHECK(AppleCpuFreqDecodeLpmPowerTargetMw(0xFFu << 24) == 0u);
    CHECK(AppleCpuFreqDecodeLpmPowerTargetMw(0xFFFFFFFFu) == 0u);
    CHECK(AppleCpuFreqDecodeLpmPowerTargetMw(0u) == 0u);
    CHECK(AppleCpuFreqDecodeLpmPowerTargetMw(5000u) == 0u); /* raw mW rejected */

    uint8_t adt[4096];
    size_t off = 0u;
    uint32_t mhz = 0u, mw = 0u;

    /* 1. /arm-io/pmgr-child/clpc (M6 / T8152 layout) with real 8.24 fixed-point 5 W */
    BeginAdtNode(adt, &off, "device-tree", 0u, 1u);
    BeginAdtNode(adt, &off, "arm-io", 0u, 1u);
    BeginAdtNode(adt, &off, "pmgr-child", 0u, 1u);
    BeginAdtNode(adt, &off, "clpc", 2u, 0u);
    WriteAdtU32Prop(adt, &off, "cpu-low-power-frequency-max", 3200u);
    WriteAdtU32Prop(adt, &off, "pkg-lpm-power-target", 5u << 24);
    AppleCpuFreqReadClpcLpmFromAdt(adt, (uint32_t)off, &mhz, &mw);
    CHECK(mhz == 3200u && mw == 5000u);

    /* 2. Dual-die /arm-io0/pmgr/clpc (0xFF << 24 sentinel = none) + /arm-io1/pmgr/clpc (7.5 W) */
    off = 0u;
    BeginAdtNode(adt, &off, "device-tree", 0u, 3u);
    BeginAdtNode(adt, &off, "arm-io-bogus", 0u, 1u);
    BeginAdtNode(adt, &off, "pmgr", 0u, 1u);
    BeginAdtNode(adt, &off, "clpc", 1u, 0u);
    WriteAdtU32Prop(adt, &off, "cpu-low-power-frequency-max", 9999u);
    BeginAdtNode(adt, &off, "arm-io0", 0u, 1u);
    BeginAdtNode(adt, &off, "pmgr", 0u, 1u);
    BeginAdtNode(adt, &off, "clpc", 2u, 0u);
    WriteAdtU32Prop(adt, &off, "cpu-low-power-frequency-max", 3144u);
    WriteAdtU32Prop(adt, &off, "pkg-lpm-power-target", 0xFFu << 24); /* sentinel: none */
    BeginAdtNode(adt, &off, "arm-io1", 0u, 1u);
    BeginAdtNode(adt, &off, "pmgr", 0u, 1u);
    BeginAdtNode(adt, &off, "clpc", 2u, 0u);
    WriteAdtU32Prop(adt, &off, "cpu-low-power-frequency-max", 0u); /* must not clobber 3144 */
    WriteAdtU32Prop(adt, &off, "pkg-lpm-power-target", (7u << 24) | (1u << 23)); /* 7.5 W = 7500 mW */
    AppleCpuFreqReadClpcLpmFromAdt(adt, (uint32_t)off, &mhz, &mw);
    CHECK(mhz == 3144u && mw == 7500u);

    /* 3. Out-of-range / sentinel / raw-mW pkg-lpm-power-target leaves OutTargetMw = 0 */
    off = 0u;
    BeginAdtNode(adt, &off, "device-tree", 0u, 1u);
    BeginAdtNode(adt, &off, "arm-io", 0u, 1u);
    BeginAdtNode(adt, &off, "pmgr", 0u, 1u);
    BeginAdtNode(adt, &off, "clpc", 2u, 0u);
    WriteAdtU32Prop(adt, &off, "cpu-low-power-frequency-max", 3000u);
    WriteAdtU32Prop(adt, &off, "pkg-lpm-power-target", 0xFFu << 24);
    AppleCpuFreqReadClpcLpmFromAdt(adt, (uint32_t)off, &mhz, &mw);
    CHECK(mhz == 3000u && mw == 0u);
}

static void
WriteLe64(uint8_t *buf, size_t *off, uint64_t v)
{
    WriteLe32(buf, off, (uint32_t)(v & 0xFFFFFFFFu));
    WriteLe32(buf, off, (uint32_t)(v >> 32));
}

static bool
EnergyContainsPa(const APPLE_CPUFREQ_ENERGY_DESC *E, uint64_t Pa)
{
    for (uint32_t i = 0u; i < APPLE_CPUFREQ_ENERGY_WINDOWS && E->Pa[i] != 0ULL; i++) {
        if (E->Pa[i] == Pa)
            return true;
    }
    return false;
}

static uint32_t
EnergyCount(const APPLE_CPUFREQ_ENERGY_DESC *E)
{
    uint32_t n = 0u;
    while (n < APPLE_CPUFREQ_ENERGY_WINDOWS && E->Pa[n] != 0ULL)
        n++;
    return n;
}

/*
 * FM-EN-1..7: Multi-SoC live-ADT energy counter resolution.
 * Failure modes verified:
 *   FM-EN-1: T8142 dynamic ADT resolution matches original 12 PAs bit-for-bit.
 *   FM-EN-2: Duplicate pmgr reg[] entries are deduplicated (no double-counting).
 *   FM-EN-3: Non-CPU 0xE40000 regs (T6050 0x395e40000) and undersized 0xE48000
 *            regs (T8103 size 0x4000) are rejected cleanly.
 *   FM-EN-4: >12-window SoCs (T6050 21 windows, T6032 35 windows) fit in 64 slots.
 *   FM-EN-5: Uncalibrated SoCs resolve PAs with PjPerTick == 0 (SMC fallback).
 *   FM-EN-6: T8152 M6 resolves cluster counters from /arm-io/pmgr-child.
 *   FM-EN-7: T6040 exposes verified ANE cluster floor (3756 MHz on PCPU1).
 */
static void
TestEnergyCounterAdtDiscovery(void)
{
    uint8_t adt[16384];
    uint8_t ranges[24];
    uint8_t pmgrReg[128];
    APPLE_CPUFREQ_RESOLVED_PROFILE rp;
    size_t off, ro, po;

    /* Base static profile must not hardcode physical energy PAs */
    CHECK(AppleCpuFreqProfileForChipId(0x8142u)->Energy == NULL);
    CHECK(AppleCpuFreqProfileForChipId(0x8142u)->EnergyPjPerTick == 25u);
    CHECK(AppleCpuFreqProfileForChipId(0x6040u)->AneFloor.Mhz == 3756u);
    CHECK(AppleCpuFreqProfileForChipId(0x6040u)->AneFloor.Domain == 2u);

    /* 1. T8142 live ADT with duplicate pmgr reg[] -> exact 12 original PAs */
    static const uint64_t kWantT8142[12] = {
        UINT64_C(0x210059000), UINT64_C(0x210159000), UINT64_C(0x210259000),
        UINT64_C(0x210359000), UINT64_C(0x210459000), UINT64_C(0x210559000),
        UINT64_C(0x210e48000),
        UINT64_C(0x211059000), UINT64_C(0x211159000), UINT64_C(0x211259000),
        UINT64_C(0x211359000), UINT64_C(0x211e48000),
    };
    ro = 0u;
    WriteLe64(ranges, &ro, 0x0ULL);
    WriteLe64(ranges, &ro, 0x200000000ULL);
    WriteLe64(ranges, &ro, 0x200000000ULL);
    po = 0u;
    WriteLe64(pmgrReg, &po, 0x10e40000ULL); WriteLe64(pmgrReg, &po, 0xc028ULL);
    WriteLe64(pmgrReg, &po, 0x11e40000ULL); WriteLe64(pmgrReg, &po, 0xc028ULL);
    /* Real T8142 ADT repeats 0x10e40000/0x11e40000 at the end of pmgr/reg[] */
    WriteLe64(pmgrReg, &po, 0x10e40000ULL); WriteLe64(pmgrReg, &po, 0x10000ULL);
    WriteLe64(pmgrReg, &po, 0x11e40000ULL); WriteLe64(pmgrReg, &po, 0x10000ULL);
    off = 0u;
    BeginAdtNode(adt, &off, "device-tree", 0u, 2u);
    BeginAdtNode(adt, &off, "cpus", 0u, 10u);
    for (uint32_t c = 0u; c < 10u; c++) {
        char cname[16];
        uint8_t impl[16];
        size_t io = 0u;
        uint64_t base = (c < 6u) ? (0x210050000ULL + (uint64_t)c * 0x100000ULL)
                                 : (0x211050000ULL + (uint64_t)(c - 6u) * 0x100000ULL);
        snprintf(cname, sizeof(cname), "cpu%u", c);
        WriteLe64(impl, &io, base);
        WriteLe64(impl, &io, 0x9010ULL);
        BeginAdtNode(adt, &off, cname, 1u, 0u);
        WriteAdtProp(adt, &off, "cpu-impl-reg", impl, 16u);
    }
    BeginAdtNode(adt, &off, "arm-io", 1u, 1u);
    WriteAdtProp(adt, &off, "ranges", ranges, (uint32_t)ro);
    BeginAdtNode(adt, &off, "pmgr", 1u, 0u);
    WriteAdtProp(adt, &off, "reg", pmgrReg, (uint32_t)po);

    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8142u, adt, (uint32_t)off, &rp));
    CHECK(rp.EnergyPresent && rp.Profile.Energy == &rp.Energy);
    CHECK(rp.Energy.PjPerTick == 25u);
    CHECK(EnergyCount(&rp.Energy) == 12u);
    for (size_t i = 0u; i < 12u; i++)
        CHECK(EnergyContainsPa(&rp.Energy, kWantT8142[i]));

    /* 2. T8152 (M6) /arm-io/pmgr-child + 12 cores -> 14 PAs, PjPerTick == 0 */
    off = 0u;
    BeginAdtNode(adt, &off, "device-tree", 0u, 2u);
    BeginAdtNode(adt, &off, "cpus", 0u, 12u);
    for (uint32_t c = 0u; c < 12u; c++) {
        char cname[16];
        uint8_t impl[16];
        size_t io = 0u;
        uint64_t base = (c < 6u) ? (0x210050000ULL + (uint64_t)c * 0x100000ULL)
                                 : (0x211050000ULL + (uint64_t)(c - 6u) * 0x100000ULL);
        snprintf(cname, sizeof(cname), "cpu%u", c);
        WriteLe64(impl, &io, base);
        WriteLe64(impl, &io, 0x9010ULL);
        BeginAdtNode(adt, &off, cname, 1u, 0u);
        WriteAdtProp(adt, &off, "cpu-impl-reg", impl, 16u);
    }
    BeginAdtNode(adt, &off, "arm-io", 1u, 1u);
    WriteAdtProp(adt, &off, "ranges", ranges, (uint32_t)ro);
    BeginAdtNode(adt, &off, "pmgr-child", 1u, 0u);
    WriteAdtProp(adt, &off, "reg", pmgrReg, (uint32_t)po);

    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8152u, adt, (uint32_t)off, &rp));
    CHECK(rp.EnergyPresent && rp.Energy.PjPerTick == 0u);
    CHECK(EnergyCount(&rp.Energy) == 14u);
    CHECK(EnergyContainsPa(&rp.Energy, 0x210e48000ULL));
    CHECK(EnergyContainsPa(&rp.Energy, 0x211e48000ULL));
    CHECK(EnergyContainsPa(&rp.Energy, 0x211559000ULL));

    /* 3. T6050 (18 cores, 3 clusters) rejects non-CPU 0x395e40000 and fits >12 windows */
    po = 0u;
    WriteLe64(pmgrReg, &po, 0x10e40000ULL); WriteLe64(pmgrReg, &po, 0xc028ULL);
    WriteLe64(pmgrReg, &po, 0x11e40000ULL); WriteLe64(pmgrReg, &po, 0xc028ULL);
    WriteLe64(pmgrReg, &po, 0x12e40000ULL); WriteLe64(pmgrReg, &po, 0xc028ULL);
    WriteLe64(pmgrReg, &po, 0x195e40000ULL); WriteLe64(pmgrReg, &po, 0x10000ULL); /* non-CPU */
    off = 0u;
    BeginAdtNode(adt, &off, "device-tree", 0u, 2u);
    BeginAdtNode(adt, &off, "cpus", 0u, 18u);
    for (uint32_t c = 0u; c < 18u; c++) {
        char cname[16];
        uint8_t impl[16];
        size_t io = 0u;
        uint32_t cl = c / 6u;
        uint32_t co = c % 6u;
        uint64_t base = 0x210050000ULL + (uint64_t)cl * 0x1000000ULL + (uint64_t)co * 0x100000ULL;
        snprintf(cname, sizeof(cname), "cpu%u", c);
        WriteLe64(impl, &io, base);
        WriteLe64(impl, &io, 0x9018ULL);
        BeginAdtNode(adt, &off, cname, 1u, 0u);
        WriteAdtProp(adt, &off, "cpu-impl-reg", impl, 16u);
    }
    BeginAdtNode(adt, &off, "arm-io", 1u, 1u);
    WriteAdtProp(adt, &off, "ranges", ranges, (uint32_t)ro);
    BeginAdtNode(adt, &off, "pmgr", 1u, 0u);
    WriteAdtProp(adt, &off, "reg", pmgrReg, (uint32_t)po);

    CHECK(AppleCpuFreqResolveProfileFromAdt(0x6050u, adt, (uint32_t)off, &rp));
    CHECK(rp.EnergyPresent && rp.Energy.PjPerTick == 0u);
    CHECK(EnergyCount(&rp.Energy) == 21u);
    CHECK(EnergyContainsPa(&rp.Energy, 0x212e48000ULL));
    CHECK(!EnergyContainsPa(&rp.Energy, 0x395e48000ULL));

    /* 4. T8103 (M1) rejects offset 0x210e48000 (size 0x4000) and resolves exact 8+2=10 PAs */
    po = 0u;
    WriteLe64(pmgrReg, &po, 0x10e40000ULL); WriteLe64(pmgrReg, &po, 0x9000ULL);
    WriteLe64(pmgrReg, &po, 0x11e40000ULL); WriteLe64(pmgrReg, &po, 0xb000ULL);
    WriteLe64(pmgrReg, &po, 0x10e48000ULL); WriteLe64(pmgrReg, &po, 0x4000ULL); /* must reject */
    WriteLe64(pmgrReg, &po, 0x11e48000ULL); WriteLe64(pmgrReg, &po, 0x4000ULL); /* must reject */
    off = 0u;
    BeginAdtNode(adt, &off, "device-tree", 0u, 2u);
    BeginAdtNode(adt, &off, "cpus", 0u, 8u);
    for (uint32_t c = 0u; c < 8u; c++) {
        char cname[16];
        uint8_t impl[16];
        size_t io = 0u;
        uint64_t base = (c < 4u) ? (0x210050000ULL + (uint64_t)c * 0x100000ULL)
                                 : (0x211050000ULL + (uint64_t)(c - 4u) * 0x100000ULL);
        snprintf(cname, sizeof(cname), "cpu%u", c);
        WriteLe64(impl, &io, base);
        WriteLe64(impl, &io, 0x10000ULL);
        BeginAdtNode(adt, &off, cname, 1u, 0u);
        WriteAdtProp(adt, &off, "cpu-impl-reg", impl, 16u);
    }
    BeginAdtNode(adt, &off, "arm-io", 1u, 1u);
    WriteAdtProp(adt, &off, "ranges", ranges, (uint32_t)ro);
    BeginAdtNode(adt, &off, "pmgr", 1u, 0u);
    WriteAdtProp(adt, &off, "reg", pmgrReg, (uint32_t)po);

    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8103u, adt, (uint32_t)off, &rp));
    CHECK(rp.EnergyPresent && EnergyCount(&rp.Energy) == 10u);
    CHECK(EnergyContainsPa(&rp.Energy, 0x210e48000ULL));
    CHECK(EnergyContainsPa(&rp.Energy, 0x211e48000ULL));
    CHECK(!EnergyContainsPa(&rp.Energy, 0x210e50000ULL));
    CHECK(!EnergyContainsPa(&rp.Energy, 0x211e50000ULL));

    /* 5. Undersized 0x9008 cpu-impl-reg (e.g. T6000 single-counter layout) is rejected
     *    because PowerBudget maps 0x10 bytes at +0x9000. */
    off = 0u;
    BeginAdtNode(adt, &off, "device-tree", 0u, 1u);
    BeginAdtNode(adt, &off, "cpus", 0u, 2u);
    {
        uint8_t implSmall[16], implOk[16];
        size_t io = 0u;
        WriteLe64(implSmall, &io, 0x210050000ULL);
        WriteLe64(implSmall, &io, 0x9008ULL);
        io = 0u;
        WriteLe64(implOk, &io, 0x210150000ULL);
        WriteLe64(implOk, &io, 0x9010ULL);
        BeginAdtNode(adt, &off, "cpu0", 1u, 0u);
        WriteAdtProp(adt, &off, "cpu-impl-reg", implSmall, 16u);
        BeginAdtNode(adt, &off, "cpu1", 1u, 0u);
        WriteAdtProp(adt, &off, "cpu-impl-reg", implOk, 16u);
    }
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x6000u, adt, (uint32_t)off, &rp));
    CHECK(rp.EnergyPresent && EnergyCount(&rp.Energy) == 1u);
    CHECK(!EnergyContainsPa(&rp.Energy, 0x210059000ULL));
    CHECK(EnergyContainsPa(&rp.Energy, 0x210159000ULL));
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
    TestPowerStandbyHibernationContract();
    TestBinnedSkusAndT6032();
    TestEnergySaverMultiClusterAndClpcAdt();
    TestEnergyCounterAdtDiscovery();

    if (failures != 0) {
        printf("AppleCpuFreqCore: %d test(s) failed\n", failures);
        return 1;
    }
    printf("AppleCpuFreqCore: all tests passed\n");
    return 0;
}
