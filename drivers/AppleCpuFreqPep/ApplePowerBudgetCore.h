/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * The power budgets: Low Power Mode holds the SoC at the machine's own target, and a charger that is
 * too weak for a nearly empty battery holds the whole machine at what the charger delivers. Both
 * lower the GPU's power target first and the CPU clusters' ceilings after it.
 *
 * Portable C11 without any register or SMC access. The policy is that of the Linux driver
 * (drivers/soc/apple/clpc.c): the same steps, the same thresholds.
 *
 * What can go wrong, and the rule against it:
 *  PB-1  A reading is acted on more than once. The SMC refreshes its power keys about once a second;
 *        a step per poll would run far past the target before the first step shows. A step needs a
 *        new SMC value. Between two of them only a new energy reading above the target steps down.
 *  PB-2  The wrong power is regulated. The target is for the SoC. Without the SoC's own reading
 *        there is no step at all; the machine's total (display, Wi-Fi, charging losses) never stands
 *        in for it.
 *  PB-3  Clusters that do nothing are walked down because of someone else's power. Only a cluster
 *        that was busy since the last new reading gives up a step, the highest clock first.
 *  PB-4  The ceilings stay low for no reason: after a sleep, after the mode ended, with a charger
 *        that went away. Reset, a change of mode and the end of the adapter limit take them all back.
 *  PB-5  The lowest row of the table (a 300 MHz floor on T8142) becomes the ceiling, and the machine
 *        crawls. It never does.
 *  PB-6  The two budgets overwrite each other. Each has its own caps; the lower one counts.
 *  PB-7  The adapter's readings fail while it limits. After APPLE_POWER_BUDGET_ADAPTER_ERRORS in a
 *        row its caps go.
 *  PB-8  A driver without a power target is asked to save. Without a GPU that takes a cap every step
 *        goes to the CPU clusters.
 *  PB-9  The target is read in the wrong unit and thrown away as nonsense: the limiter stays off and
 *        nobody notices. The device tree has watts with 24 fraction bits, not milliwatts.
 */

#include "AppleCpuFreqCore.h"

#define APPLE_POWER_BUDGET_STEP_MS          100u  /* between two looks while Low Power Mode limits */
#define APPLE_POWER_BUDGET_BUSY_PCT         50u
#define APPLE_POWER_BUDGET_UP_PCT           90u   /* below this share of the target a step goes back */
#define APPLE_POWER_BUDGET_GPU_STEPS        8u
#define APPLE_POWER_BUDGET_GPU_MIN_DIV      4u

#define APPLE_POWER_BUDGET_ADAPTER_ENGAGE_PCT   25u
#define APPLE_POWER_BUDGET_ADAPTER_RELEASE_PCT  30u
#define APPLE_POWER_BUDGET_ADAPTER_EFF_PCT      92u
#define APPLE_POWER_BUDGET_ADAPTER_IDLE_MS      30000u
#define APPLE_POWER_BUDGET_ADAPTER_CHECK_MS     2000u
#define APPLE_POWER_BUDGET_ADAPTER_STEP_MS      1000u
#define APPLE_POWER_BUDGET_ADAPTER_MIN_MW       5000u
#define APPLE_POWER_BUDGET_ADAPTER_MAX_MW       500000u
#define APPLE_POWER_BUDGET_ADAPTER_GPU_STEPS    16u
#define APPLE_POWER_BUDGET_ADAPTER_GPU_MIN_DIV  8u
#define APPLE_POWER_BUDGET_ADAPTER_FAST_PCT     50u
#define APPLE_POWER_BUDGET_ADAPTER_ERRORS       3u

#define APPLE_POWER_BUDGET_NONE  (-1)       /* no reading */

/* What both budgets know about the machine at one look. */
typedef struct _APPLE_POWER_BUDGET_LOAD {
    uint32_t BusyPct[APPLE_CPUFREQ_CORE_MAX_DOMAINS];   /* busiest CPU since the last TakeBusy */
    bool GpuTakesCap;               /* a GPU driver is there and follows GpuCapMw */
    bool GpuActive;
} APPLE_POWER_BUDGET_LOAD;

typedef struct _APPLE_POWER_BUDGET_STATE {
    const APPLE_CPUFREQ_SOC_PROFILE *Profile;

    /* Low Power Mode. */
    uint32_t TargetMw;              /* 0: only the static ceiling */
    uint32_t Ceiling[APPLE_CPUFREQ_CORE_MAX_DOMAINS];
    bool LowPower;
    int32_t SmcMw;                  /* the last SMC reading */
    int32_t PowerMw;                /* what the last step was decided on */
    uint32_t Cap[APPLE_CPUFREQ_CORE_MAX_DOMAINS];
    uint32_t GpuCapMw;              /* 0: none */
    uint32_t Updates;               /* new readings */
    uint32_t StepsDown;
    uint32_t StepsUp;

    /* The adapter. */
    bool AdapterActive;
    uint32_t AdapterTargetMw;
    int32_t AdapterMw;              /* the machine's total, last reading */
    uint32_t AdapterErrors;
    uint32_t AdapterBatteryPct;     /* 255: not known yet */
    uint32_t AdapterCap[APPLE_CPUFREQ_CORE_MAX_DOMAINS];    /* 0: none */
    uint32_t AdapterGpuCapMw;       /* 0: none */
    uint32_t AdapterEngagePct;      /* APPLE_POWER_BUDGET_ADAPTER_ENGAGE_PCT */
} APPLE_POWER_BUDGET_STATE;

/* Ceiling: Low Power Mode's highest state per domain. TargetMw 0: no package limiter. */
void ApplePowerBudgetInit(APPLE_POWER_BUDGET_STATE *State, const APPLE_CPUFREQ_SOC_PROFILE *Profile,
                          const uint32_t *Ceiling, uint32_t TargetMw);

/* PB-4: after a sleep or any other gap in the readings. */
void ApplePowerBudgetReset(APPLE_POWER_BUDGET_STATE *State);
void ApplePowerBudgetSetLowPower(APPLE_POWER_BUDGET_STATE *State, bool On);
bool ApplePowerBudgetLimits(const APPLE_POWER_BUDGET_STATE *State);

/*
 * One look at the SoC's power, every APPLE_POWER_BUDGET_STEP_MS while ApplePowerBudgetLimits. SmcMw is
 * the SMC's reading, EnergyMw the CPUs' energy counters over the time since the last look; each may be
 * APPLE_POWER_BUDGET_NONE. true: this was a new reading, so take a new baseline for Load.BusyPct.
 */
bool ApplePowerBudgetStep(APPLE_POWER_BUDGET_STATE *State, int32_t SmcMw, int32_t EnergyMw,
                          const APPLE_POWER_BUDGET_LOAD *Load);

/*
 * The adapter, every ApplePowerBudgetAdapterIntervalMs. First what the SMC says about it (Ok false: a
 * read failed); if that returns true the machine's total power is wanted: read it, and step.
 */
uint32_t ApplePowerBudgetAdapterIntervalMs(const APPLE_POWER_BUDGET_STATE *State);
bool ApplePowerBudgetAdapterCheck(APPLE_POWER_BUDGET_STATE *State, bool Ok, bool Online,
                                  uint32_t BatteryPct, uint32_t AdapterMw);
bool ApplePowerBudgetAdapterStep(APPLE_POWER_BUDGET_STATE *State, int32_t SystemMw,
                                 const APPLE_POWER_BUDGET_LOAD *Load);

/* In force now: the lower of both budgets. */
uint32_t ApplePowerBudgetCpuCap(const APPLE_POWER_BUDGET_STATE *State, uint32_t Domain);
uint32_t ApplePowerBudgetGpuCap(const APPLE_POWER_BUDGET_STATE *State);     /* mW, 0: none */

/* PB-9: pkg-lpm-power-target of the device tree to milliwatts. 0: none, or none between 1 and 100 W. */
uint32_t ApplePowerBudgetTargetMw(uint32_t Raw);

/* An IEEE-754 float in watts to milliwatts, without the FPU. Not for negative, infinite or NaN. */
bool ApplePowerBudgetFloatToMw(uint32_t Bits, int32_t *Mw);

/* Counter ticks of PjPerTick picojoules over DeltaNs. APPLE_POWER_BUDGET_NONE: no usable window. */
int32_t ApplePowerBudgetEnergyToMw(uint64_t Before, uint64_t Now, uint64_t DeltaNs,
                                   uint32_t PjPerTick);
