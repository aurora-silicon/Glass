/* SPDX-License-Identifier: MIT */
/*
 * Host tests for ApplePowerBudgetCore: one test per rule PB-1 to PB-8, and closed loops against a
 * model of a T8142 whose SMC refreshes its power keys once a second.
 */

#include "../ApplePowerBudgetCore.h"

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

#define NONE APPLE_POWER_BUDGET_NONE
#define E 0u
#define P 1u

static const APPLE_CPUFREQ_SOC_PROFILE *soc;
static const uint32_t kCeiling[2] = { 9u, 6u };     /* the P cluster's Low Power Mode state */
static const APPLE_POWER_BUDGET_LOAD kCpus = { .BusyPct = { 100u, 100u } };
static const APPLE_POWER_BUDGET_LOAD kIdle = { .BusyPct = { 5u, 5u } };
static const APPLE_POWER_BUDGET_LOAD kGpu = { .BusyPct = { 10u, 10u }, .GpuTakesCap = true,
                                              .GpuActive = true };
static const APPLE_POWER_BUDGET_LOAD kBoth = { .BusyPct = { 100u, 100u }, .GpuTakesCap = true,
                                               .GpuActive = true };

static APPLE_POWER_BUDGET_STATE
LowPower(void)
{
    APPLE_POWER_BUDGET_STATE s;

    ApplePowerBudgetInit(&s, soc, kCeiling, 5000u);
    ApplePowerBudgetSetLowPower(&s, true);
    return s;
}

static void
TestFloat(void)
{
    static const struct { float Watts; int32_t Mw; } k[] = {
        { 0.0f, 0 }, { 0.0004f, 0 }, { 0.25f, 250 }, { 1.33f, 1330 }, { 4.9f, 4900 },
        { 5.0f, 5000 }, { 9.49f, 9489 }, { 65.0f, 65000 }, { 150.5f, 150500 }, { 400.0f, 400000 },
    };
    uint32_t bits;
    int32_t mw = 7;
    size_t i;

    for (i = 0u; i < sizeof(k) / sizeof(k[0]); i++) {
        memcpy(&bits, &k[i].Watts, sizeof(bits));
        CHECK(ApplePowerBudgetFloatToMw(bits, &mw));
        CHECK(mw >= k[i].Mw - 1 && mw <= k[i].Mw + 1);
    }
    mw = 7;
    CHECK(!ApplePowerBudgetFloatToMw(0xbf800000u, &mw));    /* -1 */
    CHECK(!ApplePowerBudgetFloatToMw(0x7f800000u, &mw));    /* infinite */
    CHECK(!ApplePowerBudgetFloatToMw(0x7fc00000u, &mw));    /* NaN */
    CHECK(mw == 7);
    CHECK(ApplePowerBudgetFloatToMw(0x7f7fffffu, &mw) && mw == INT32_MAX);
    CHECK(ApplePowerBudgetFloatToMw(0x00000001u, &mw) && mw == 0);
}

static void
TestEnergy(void)
{
    CHECK(ApplePowerBudgetEnergyToMw(1000u, 1000u + 20000000000u, 100000000u, 25u) == 5000);
    CHECK(ApplePowerBudgetEnergyToMw(1000u, 1000u, 100000000u, 25u) == 0);
    CHECK(ApplePowerBudgetEnergyToMw(1000u, 999u, 100000000u, 25u) == NONE);    /* reset */
    CHECK(ApplePowerBudgetEnergyToMw(0u, 1000u, 0u, 25u) == NONE);
    CHECK(ApplePowerBudgetEnergyToMw(0u, 1000u, 1000u, 0u) == NONE);
    CHECK(ApplePowerBudgetEnergyToMw(0u, UINT64_MAX, 1u, 25u) == INT32_MAX);
}

/* PB-1 */
static void
TestOneStepPerReading(void)
{
    APPLE_POWER_BUDGET_STATE s = LowPower();
    int i;

    CHECK(ApplePowerBudgetStep(&s, 7000, NONE, &kCpus));
    CHECK(s.Cap[E] == 8u && s.Cap[P] == 6u);        /* E runs faster than the capped P cluster */
    for (i = 0; i < 9; i++)
        CHECK(!ApplePowerBudgetStep(&s, 7000, NONE, &kCpus));
    CHECK(s.StepsDown == 1u && s.Updates == 1u);
    CHECK(ApplePowerBudgetStep(&s, 7001, NONE, &kCpus));
    CHECK(s.StepsDown == 2u);

    /* Between two SMC values the energy counters may only step down. */
    CHECK(ApplePowerBudgetStep(&s, 7001, 5500, &kCpus) && s.StepsDown == 3u);
    CHECK(!ApplePowerBudgetStep(&s, 7001, 1000, &kCpus) && s.StepsUp == 0u);
    CHECK(ApplePowerBudgetStep(&s, 2000, 1000, &kCpus) && s.StepsUp == 1u);
    /* A new SMC value below the target does not hide a burst. */
    CHECK(ApplePowerBudgetStep(&s, 2100, 5500, &kCpus) && s.StepsDown == 4u);
    /* Without the SMC the counters go both ways. */
    s = LowPower();
    CHECK(ApplePowerBudgetStep(&s, NONE, 6000, &kCpus) && s.StepsDown == 1u);
    CHECK(ApplePowerBudgetStep(&s, NONE, 1000, &kCpus) && s.StepsUp == 1u);
}

/* PB-2 */
static void
TestNoReading(void)
{
    APPLE_POWER_BUDGET_STATE s = LowPower();

    CHECK(!ApplePowerBudgetStep(&s, NONE, NONE, &kBoth));
    CHECK(s.Cap[E] == 9u && s.Cap[P] == 6u && s.StepsDown == 0u);
    CHECK(ApplePowerBudgetStep(&s, 0, NONE, &kBoth));       /* a zero is a reading */
    CHECK(s.StepsDown == 0u);
}

/* The 90 to 100 % band holds. */
static void
TestBand(void)
{
    APPLE_POWER_BUDGET_STATE s = LowPower();

    (void)ApplePowerBudgetStep(&s, 7000, NONE, &kCpus);
    CHECK(ApplePowerBudgetStep(&s, 5000, NONE, &kCpus));
    CHECK(ApplePowerBudgetStep(&s, 4500, NONE, &kCpus));
    CHECK(s.StepsDown == 1u && s.StepsUp == 0u);
    CHECK(ApplePowerBudgetStep(&s, 4499, NONE, &kCpus) && s.StepsUp == 1u);
    CHECK(ApplePowerBudgetStep(&s, 5001, NONE, &kCpus) && s.StepsDown == 2u);
}

/* PB-3 */
static void
TestBusyClusters(void)
{
    APPLE_POWER_BUDGET_STATE s = LowPower();
    const APPLE_POWER_BUDGET_LOAD p = { .BusyPct = { 49u, 50u } };

    CHECK(ApplePowerBudgetStep(&s, 7000, NONE, &p));
    CHECK(s.Cap[E] == 9u && s.Cap[P] == 5u);
    CHECK(ApplePowerBudgetStep(&s, 7001, NONE, &kIdle));
    CHECK(s.Cap[E] == 9u && s.Cap[P] == 5u && s.StepsDown == 1u);
    CHECK(ApplePowerBudgetStep(&s, 1000, NONE, &kIdle));    /* up needs no load */
    CHECK(s.Cap[P] == 6u);
}

/* PB-4 */
static void
TestReset(void)
{
    APPLE_POWER_BUDGET_STATE s = LowPower();
    int i;

    for (i = 0; i < 40; i++)
        (void)ApplePowerBudgetStep(&s, 9000 + i, NONE, &kBoth);
    CHECK(ApplePowerBudgetGpuCap(&s) == 1250u);
    ApplePowerBudgetSetLowPower(&s, true);                  /* no change: nothing lost */
    CHECK(ApplePowerBudgetGpuCap(&s) == 1250u);
    ApplePowerBudgetReset(&s);
    CHECK(s.LowPower && ApplePowerBudgetCpuCap(&s, E) == 9u && ApplePowerBudgetCpuCap(&s, P) == 6u);
    CHECK(ApplePowerBudgetStep(&s, 9039, NONE, &kCpus));    /* the value from before counts again */
    for (i = 0; i < 40; i++)
        (void)ApplePowerBudgetStep(&s, 9000 + i, NONE, &kBoth);
    ApplePowerBudgetSetLowPower(&s, false);
    CHECK(ApplePowerBudgetGpuCap(&s) == 0u);
    CHECK(ApplePowerBudgetCpuCap(&s, E) == 9u && ApplePowerBudgetCpuCap(&s, P) == 20u);
    CHECK(!ApplePowerBudgetStep(&s, 9000, 9000, &kBoth));
    ApplePowerBudgetSetLowPower(&s, true);
    CHECK(ApplePowerBudgetCpuCap(&s, P) == 6u);
}

/* PB-5, and the dominated P19. */
static void
TestLowestRow(void)
{
    static const uint32_t open[2] = { 9u, 20u };
    APPLE_POWER_BUDGET_STATE s;
    bool saw18 = false;
    int i;

    ApplePowerBudgetInit(&s, soc, open, 5000u);
    ApplePowerBudgetSetLowPower(&s, true);
    for (i = 0; i < 100; i++) {
        (void)ApplePowerBudgetStep(&s, 9000 + i, NONE, &kCpus);
        CHECK(s.Cap[P] != 19u);
        saw18 = saw18 || s.Cap[P] == 18u;
    }
    CHECK(saw18 && s.Cap[E] == 2u && s.Cap[P] == 2u);
    for (i = 0; i < 100; i++) {
        (void)ApplePowerBudgetStep(&s, 1000 + i, NONE, &kIdle);
        CHECK(s.Cap[P] != 19u);
    }
    CHECK(s.Cap[E] == 9u && s.Cap[P] == 20u);
}

/* The GPU gives first and gets back last. PB-8. */
static void
TestGpu(void)
{
    APPLE_POWER_BUDGET_STATE s = LowPower();
    int i;

    CHECK(ApplePowerBudgetGpuCap(&s) == 0u);
    CHECK(ApplePowerBudgetStep(&s, 4800, NONE, &kGpu) && ApplePowerBudgetGpuCap(&s) == 5000u);
    CHECK(ApplePowerBudgetStep(&s, 8000, NONE, &kBoth) && ApplePowerBudgetGpuCap(&s) == 4375u);
    CHECK(s.Cap[E] == 9u && s.Cap[P] == 6u);
    for (i = 0; i < 5; i++)
        (void)ApplePowerBudgetStep(&s, 8001 + i, NONE, &kBoth);
    CHECK(ApplePowerBudgetGpuCap(&s) == 1250u && s.Cap[E] == 9u);
    (void)ApplePowerBudgetStep(&s, 8010, NONE, &kBoth);
    CHECK(ApplePowerBudgetGpuCap(&s) == 1250u && s.Cap[E] == 8u);
    (void)ApplePowerBudgetStep(&s, 1000, NONE, &kBoth);
    CHECK(ApplePowerBudgetGpuCap(&s) == 1250u && s.Cap[E] == 9u);
    (void)ApplePowerBudgetStep(&s, 1001, NONE, &kBoth);
    CHECK(ApplePowerBudgetGpuCap(&s) == 1875u);
    for (i = 0; i < 20; i++)
        (void)ApplePowerBudgetStep(&s, 1002 + i, NONE, &kBoth);
    CHECK(ApplePowerBudgetGpuCap(&s) == 5000u);
    /* Without a driver that follows it there is no cap. */
    (void)ApplePowerBudgetStep(&s, 8000, NONE, &kCpus);
    CHECK(ApplePowerBudgetGpuCap(&s) == 0u && s.Cap[E] == 8u);
}

/* No package target in the ADT: only the static ceiling. */
static void
TestNoTarget(void)
{
    APPLE_POWER_BUDGET_STATE s;

    ApplePowerBudgetInit(&s, soc, kCeiling, 0u);
    ApplePowerBudgetSetLowPower(&s, true);
    CHECK(!ApplePowerBudgetLimits(&s));
    CHECK(!ApplePowerBudgetStep(&s, 9000, 9000, &kBoth));
    CHECK(ApplePowerBudgetCpuCap(&s, P) == 6u && ApplePowerBudgetGpuCap(&s) == 0u);
}

static void
TestAdapter(void)
{
    APPLE_POWER_BUDGET_STATE s;
    int i;

    ApplePowerBudgetInit(&s, soc, kCeiling, 5000u);
    CHECK(ApplePowerBudgetAdapterIntervalMs(&s) == 2000u);          /* battery not known yet */
    CHECK(!ApplePowerBudgetAdapterCheck(&s, true, true, 80u, 0u));
    CHECK(ApplePowerBudgetAdapterIntervalMs(&s) == 30000u);
    CHECK(!ApplePowerBudgetAdapterCheck(&s, true, false, 20u, 0u)); /* on battery */
    CHECK(ApplePowerBudgetAdapterIntervalMs(&s) == 2000u);
    CHECK(!ApplePowerBudgetAdapterCheck(&s, true, true, 26u, 20000u));
    CHECK(ApplePowerBudgetAdapterCheck(&s, true, true, 25u, 20000u));
    CHECK(s.AdapterTargetMw == 18400u && ApplePowerBudgetAdapterIntervalMs(&s) == 1000u);
    CHECK(ApplePowerBudgetAdapterStep(&s, 18000, &kBoth));          /* in the band */
    CHECK(ApplePowerBudgetGpuCap(&s) == 0u && ApplePowerBudgetCpuCap(&s, P) == 20u);
    CHECK(ApplePowerBudgetAdapterStep(&s, 25000, &kBoth));
    CHECK(ApplePowerBudgetGpuCap(&s) == 18400u - 1150u && ApplePowerBudgetCpuCap(&s, P) == 20u);
    for (i = 0; i < 20; i++)
        (void)ApplePowerBudgetAdapterStep(&s, 25000, &kBoth);
    CHECK(ApplePowerBudgetGpuCap(&s) == 2300u && ApplePowerBudgetCpuCap(&s, P) < 18u);
    CHECK(ApplePowerBudgetAdapterCheck(&s, true, true, 29u, 20000u));   /* hysteresis */
    (void)ApplePowerBudgetAdapterStep(&s, 9200, &kBoth);            /* far below: all back at once */
    CHECK(ApplePowerBudgetGpuCap(&s) == 0u && ApplePowerBudgetCpuCap(&s, P) == 20u);

    /* Step by step back up. */
    for (i = 0; i < 25; i++)
        (void)ApplePowerBudgetAdapterStep(&s, 25000, &kBoth);
    for (i = 0; i < 60; i++)
        (void)ApplePowerBudgetAdapterStep(&s, 12000, &kIdle);
    CHECK(ApplePowerBudgetCpuCap(&s, E) == 9u && ApplePowerBudgetCpuCap(&s, P) == 20u);

    /* PB-4: unplugged, or charged. */
    (void)ApplePowerBudgetAdapterStep(&s, 25000, &kBoth);
    CHECK(!ApplePowerBudgetAdapterCheck(&s, true, false, 20u, 0u));
    CHECK(!s.AdapterActive && ApplePowerBudgetGpuCap(&s) == 0u);
    CHECK(ApplePowerBudgetAdapterCheck(&s, true, true, 20u, 20000u));
    (void)ApplePowerBudgetAdapterStep(&s, 25000, &kBoth);
    CHECK(!ApplePowerBudgetAdapterCheck(&s, true, true, 30u, 20000u));
    CHECK(ApplePowerBudgetGpuCap(&s) == 0u);
}

/* PB-7 */
static void
TestAdapterErrors(void)
{
    APPLE_POWER_BUDGET_STATE s;

    ApplePowerBudgetInit(&s, soc, kCeiling, 5000u);
    CHECK(ApplePowerBudgetAdapterCheck(&s, true, true, 20u, 20000u));
    (void)ApplePowerBudgetAdapterStep(&s, 25000, &kBoth);
    CHECK(!ApplePowerBudgetAdapterCheck(&s, false, false, 0u, 0u));
    CHECK(!ApplePowerBudgetAdapterStep(&s, NONE, &kBoth));
    CHECK(s.AdapterActive && ApplePowerBudgetGpuCap(&s) != 0u);
    CHECK(ApplePowerBudgetAdapterCheck(&s, true, true, 20u, 20000u));
    CHECK(!ApplePowerBudgetAdapterStep(&s, NONE, &kBoth));
    CHECK(!s.AdapterActive && ApplePowerBudgetGpuCap(&s) == 0u);
    CHECK(!ApplePowerBudgetAdapterCheck(&s, true, true, 20u, 100u));    /* no such charger */
    CHECK(!s.AdapterActive);
}

/* PB-6 */
static void
TestBothBudgets(void)
{
    APPLE_POWER_BUDGET_STATE s = LowPower();
    int i;

    (void)ApplePowerBudgetStep(&s, 8000, NONE, &kBoth);
    CHECK(ApplePowerBudgetAdapterCheck(&s, true, true, 20u, 20000u));
    (void)ApplePowerBudgetAdapterStep(&s, 25000, &kBoth);           /* starts below the other cap */
    CHECK(s.GpuCapMw == 4375u && ApplePowerBudgetGpuCap(&s) == 4375u - 1150u);
    for (i = 0; i < 30; i++)
        (void)ApplePowerBudgetAdapterStep(&s, 25000, &kBoth);
    CHECK(ApplePowerBudgetGpuCap(&s) == 2300u && ApplePowerBudgetCpuCap(&s, P) <= 6u);
    ApplePowerBudgetSetLowPower(&s, false);
    CHECK(ApplePowerBudgetGpuCap(&s) == 2300u);
    CHECK(!ApplePowerBudgetAdapterCheck(&s, true, false, 20u, 0u));
    CHECK(ApplePowerBudgetGpuCap(&s) == 0u && ApplePowerBudgetCpuCap(&s, P) == 20u);
}

/*
 * The model: power goes with the cube of the clock, the SMC shows the mean of the last second, once a
 * second. Peak is what the whole SoC takes at full speed.
 */
typedef struct _MODEL {
    double IdleW, EW, PW, GpuW;     /* at the highest clock, or uncapped */
    bool Energy;
    double SettledMaxW;             /* over the last 20 s */
    double SettledMeanW;
    double LowestMhz;               /* of the P cluster, over the last 20 s */
} MODEL;

static double
Share(uint32_t Domain, uint32_t State)
{
    const double x = (double)AppleCpuFreqStateMhz(soc, Domain, State) /
                     (double)AppleCpuFreqStateMhz(soc, Domain, soc->Domains[Domain].MaxState);

    return x * x * x;
}

static void
Run(APPLE_POWER_BUDGET_STATE *S, MODEL *M, int Seconds)
{
    APPLE_POWER_BUDGET_LOAD load = { .GpuTakesCap = true, .GpuActive = M->GpuW > 0.0 };
    double window = 0.0;
    int32_t smc = NONE;
    int n = 0;
    int i;

    load.BusyPct[E] = M->EW > 0.0 ? 100u : 3u;
    load.BusyPct[P] = M->PW > 0.0 ? 100u : 3u;
    M->SettledMaxW = 0.0;
    M->SettledMeanW = 0.0;
    M->LowestMhz = 1e9;
    for (i = 0; i < Seconds * 10; i++) {
        const uint32_t gpuCap = ApplePowerBudgetGpuCap(S);
        const uint32_t pState = ApplePowerBudgetCpuCap(S, P);
        const double cpu = M->EW * Share(E, ApplePowerBudgetCpuCap(S, E)) + M->PW * Share(P, pState);
        const double gpu = gpuCap != 0u && (double)gpuCap / 1000.0 < M->GpuW
                               ? (double)gpuCap / 1000.0 : M->GpuW;
        const double w = M->IdleW + cpu + gpu;

        window += w;
        if (i % 10 == 9) {
            smc = (int32_t)(window * 100.0) + (i / 10) % 2;     /* never twice the same */
            window = 0.0;
        }
        if (i >= (Seconds - 20) * 10) {
            const double mhz = (double)AppleCpuFreqStateMhz(soc, P, pState);

            M->SettledMaxW = w > M->SettledMaxW ? w : M->SettledMaxW;
            M->SettledMeanW += w;
            M->LowestMhz = mhz < M->LowestMhz ? mhz : M->LowestMhz;
            n++;
        }
        (void)ApplePowerBudgetStep(S, smc, M->Energy ? (int32_t)(cpu * 1000.0) : NONE, &load);
    }
    M->SettledMeanW /= n;
}

static void
TestClosedLoop(void)
{
    static const MODEL loads[] = {
        { .IdleW = 1.3, .EW = 7.0, .PW = 22.0 },                /* all cores */
        { .IdleW = 1.3, .EW = 0.0, .PW = 22.0 },
        { .IdleW = 1.3, .EW = 7.0, .PW = 0.0 },
        { .IdleW = 1.3, .GpuW = 14.0 },                         /* a game */
        { .IdleW = 1.3, .EW = 7.0, .PW = 22.0, .GpuW = 14.0 },
        { .IdleW = 1.3 },                                       /* nothing: no ceiling moves */
    };
    size_t i;
    int energy;

    for (i = 0u; i < sizeof(loads) / sizeof(loads[0]); i++) {
        for (energy = 0; energy < 2; energy++) {
            APPLE_POWER_BUDGET_STATE s = LowPower();
            MODEL m = loads[i];
            MODEL idle = { .IdleW = 1.3, .Energy = energy != 0 };

            m.Energy = energy != 0;
            Run(&s, &m, 90);
            printf("  load %u%s: mean %.2f W, max %.2f W, P %.0f MHz, E state %u, GPU %u mW\n",
                   (unsigned)i, energy != 0 ? " with counters" : "", m.SettledMeanW, m.SettledMaxW,
                   m.LowestMhz, ApplePowerBudgetCpuCap(&s, E), ApplePowerBudgetGpuCap(&s));
            CHECK(m.SettledMeanW <= 5.0);
            CHECK(m.SettledMaxW <= 5.75);
            /* It does not fall to the bottom either, which is what the machine's total did. */
            if (m.EW + m.PW + m.GpuW > 0.0)
                CHECK(m.SettledMeanW >= 3.5);
            else
                CHECK(s.StepsDown == 0u);
            /* And it is all back after the load. */
            Run(&s, &idle, 30);
            CHECK(ApplePowerBudgetCpuCap(&s, E) == 9u && ApplePowerBudgetCpuCap(&s, P) == 6u);
            CHECK(ApplePowerBudgetGpuCap(&s) == 5000u);
        }
    }
}

int
main(void)
{
    soc = AppleCpuFreqProfileForChipId(0x8142u);
    TestFloat();
    TestEnergy();
    TestOneStepPerReading();
    TestNoReading();
    TestBand();
    TestBusyClusters();
    TestReset();
    TestLowestRow();
    TestGpu();
    TestNoTarget();
    TestAdapter();
    TestAdapterErrors();
    TestBothBudgets();
    TestClosedLoop();
    if (failures != 0) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("ApplePowerBudgetCore tests passed\n");
    return 0;
}
