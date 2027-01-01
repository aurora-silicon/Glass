/* SPDX-License-Identifier: MIT */
/*
 * Portable multi-SoC Apple Silicon CPU DVFS & thermal throttling core.
 * Pure C11, host-testable under ASan/UBSan; SoC geometry and OPP tables
 * live declaratively in APPLE_CPUFREQ_SOC_PROFILE descriptors.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleMemoryFloorCore.h"

#define APPLE_CPUFREQ_CORE_MAX_DOMAINS   8u
#define APPLE_CPUFREQ_CORE_MAX_CPUS      32u
#define APPLE_CPUFREQ_CORE_MAX_STATES    32u
#define APPLE_CPUFREQ_PAGE_SIZE          0x1000u
#define APPLE_CPUFREQ_PSTATE_OFFSET      0x20u
#define APPLE_CPUFREQ_STATUS_OFFSET      0x50u
#define APPLE_CPUFREQ_PLL_FACTOR_OFFSET  0xC8u

#define APPLE_CPUFREQ_PSTATE_STATE_MASK         UINT64_C(0x1F)
#define APPLE_CPUFREQ_PSTATE_APSC_BUSY_BIT      (UINT64_C(1) << 7)
#define APPLE_CPUFREQ_PSTATE_DESIRED2_SHIFT     12u
#define APPLE_CPUFREQ_PSTATE_DESIRED2_MASK      (UINT64_C(0xF) << 12)
#define APPLE_CPUFREQ_PSTATE_SET_BIT            (UINT64_C(1) << 25)
#define APPLE_CPUFREQ_PSTATE_BUSY_BIT           (UINT64_C(1) << 31)
#define APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US 400u
#define APPLE_CPUFREQ_PSTATE_TIMEOUT_T8142_US   2000u
#define APPLE_CPUFREQ_PSTATE_TIMEOUT_US         APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US
#define APPLE_CPUFREQ_STATUS_CUR_SHIFT          5u
#define APPLE_CPUFREQ_STATUS_CUR_MASK           UINT64_C(0x1F)

#define APPLE_CPUFREQ_IPC_WEIGHT_BASE           1000u

#define APPLE_CPUFREQ_THERMAL_DIE_MIN_DC        150   /* 15.0 C: filters 0 C / 9.2 C GPU-off placeholders */
#define APPLE_CPUFREQ_THERMAL_DIE_MAX_DC        1500  /* 150.0 C: filters corrupt spikes */
#define APPLE_CPUFREQ_THERMAL_SKIN_MIN_DC       100   /* 10.0 C */
#define APPLE_CPUFREQ_THERMAL_SKIN_MAX_DC       1000  /* 100.0 C */
#define APPLE_CPUFREQ_THERMAL_MAX_KEYS          32u
#define APPLE_CPUFREQ_THERMAL_MISS_LIMIT        3u

typedef enum _APPLE_CPUFREQ_THERMAL_LEVEL {
    AppleCpuFreqThermalNormal   = 0,
    AppleCpuFreqThermalWarm     = 1,
    AppleCpuFreqThermalHot      = 2,
    AppleCpuFreqThermalCritical = 3,
} APPLE_CPUFREQ_THERMAL_LEVEL;

typedef enum _APPLE_CPUFREQ_ACPI_PATH_KIND {
    /* \_SB.[SOC.]CLU<d>.CPU<u> (e.g. T8142) */
    AppleCpuFreqAcpiPathCluCpu = 0,
    /* \_SB.DIE0.CL0<d>.C0<uu> (e.g. T6031) */
    AppleCpuFreqAcpiPathDieCl0C0 = 1,
    /* \_SB.[SOC.]CLU<0|1|2>.(CPU<u>|CP<uu>) where CLU1+CLU2 share PCPU0 (T8152) */
    AppleCpuFreqAcpiPathT8152 = 2,
    /* Accepts \_SB.[SOC.|DIE0.]CLU<d>.(CPU<hex>|CP<dd>), \_SB.DIE0.CL0<d>.C0<dd>,
     * and on dual-die Ultra profiles \_SB.DIE1.CL1<d>.C1<dd> or \_SB.DIE1.CL<08..10>.C0<dd> */
    AppleCpuFreqAcpiPathFlexible = 3,
} APPLE_CPUFREQ_ACPI_PATH_KIND;

typedef struct _APPLE_CPUFREQ_DOMAIN_DESC {
    const char *Name;
    const char *AdtOppPropName;     /* /arm-io/pmgr voltage-states*-sram property */
    uint32_t AdtState0Default;      /* Default first P-state index if PMGR omits cpu-perf-state0-index */
    uint64_t BasePa;
    uint32_t FirstCpuUid;
    uint32_t Members;
    uint32_t MinState;
    uint32_t LowestNonlinearState;
    uint32_t MaxState;
    uint32_t TurboMaxState;         /* 0 if none; thermal-gated turbo ceiling (e.g. T8103 P15) */
    uint32_t UnmanagedMaxState;     /* 0 if none; safe ceiling while SMC thermal monitor is inactive */
    uint32_t SkipStateMask;         /* Bitmask of dominated OPP states to skip */
    uint32_t IpcWeightPermille;     /* Relative per-MHz IPC vs P-core (1000=P, 775=M, 525-550=E) */
    uint32_t StateTableLen;         /* Valid indices: 1..max(MaxState,TurboMaxState) (< StateTableLen) */
    const uint32_t *StateMhz;
    uint32_t ThermalMaxState[4];    /* Indexed by APPLE_CPUFREQ_THERMAL_LEVEL */
} APPLE_CPUFREQ_DOMAIN_DESC;

typedef struct _APPLE_CPUFREQ_THERMAL_CFG {
    int32_t DieWarmUpDc;
    int32_t DieWarmDnDc;
    int32_t DieHotUpDc;
    int32_t DieHotDnDc;
    int32_t DieCritUpDc;
    int32_t DieCritDnDc;

    bool UseSkinTemp;
    int32_t SkinWarmUpDc;
    int32_t SkinWarmDnDc;
    int32_t SkinHotUpDc;
    int32_t SkinHotDnDc;
    int32_t SkinCritUpDc;
    int32_t SkinCritDnDc;

    uint32_t DieSmcKeyCount;
    const char (*DieSmcKeys)[4];
    uint32_t SkinSmcKeyCount;
    const char (*SkinSmcKeys)[4];
} APPLE_CPUFREQ_THERMAL_CFG;

/* The CPUs' energy counters: two 64-bit ones at the start of each window, counting up. */
#define APPLE_CPUFREQ_ENERGY_WINDOWS 64u
typedef struct _APPLE_CPUFREQ_ENERGY_DESC {
    uint32_t PjPerTick;
    uint64_t Pa[APPLE_CPUFREQ_ENERGY_WINDOWS];  /* 0: no more */
} APPLE_CPUFREQ_ENERGY_DESC;

/* While the ANE works the CPUs that feed it keep at least this clock. */
typedef struct _APPLE_CPUFREQ_ANE_FLOOR {
    uint32_t Mhz;                   /* 0: none */
    uint32_t Domain;
} APPLE_CPUFREQ_ANE_FLOOR;
#define APPLE_CPUFREQ_ANE_HOLD_MS 32u   /* and this long after its last work */

typedef struct _APPLE_CPUFREQ_SOC_PROFILE {
    uint32_t ChipId;
    const char *Name;
    uint32_t DomainCount;
    uint32_t MaxCpus;
    uint32_t TransitionTimeoutUs;   /* Per-step BUSY poll bound in microseconds */
    bool HasStatusCurPs;
    bool HasDesired2;               /* M1-gen dual DESIRED1[4:0] + DESIRED2[15:12] */
    bool StepUpOnly;                /* Ramp upward one state at a time (cur + 1); jump directly down */
    APPLE_CPUFREQ_ACPI_PATH_KIND AcpiPathKind;
    APPLE_CPUFREQ_DOMAIN_DESC Domains[APPLE_CPUFREQ_CORE_MAX_DOMAINS];
    APPLE_CPUFREQ_THERMAL_CFG Thermal;
    const struct _APPLE_MEMORY_FLOOR_DESC *MemoryFloor; /* AppleMemoryFloorCore.h; NULL: unknown here */
    const APPLE_CPUFREQ_ENERGY_DESC *Energy;            /* Resolved from live ADT; NULL: unknown here */
    uint32_t EnergyPjPerTick;                           /* Calibrated pJ/tick; 0: use SMC PPSM/PHPC */
    APPLE_CPUFREQ_ANE_FLOOR AneFloor;
} APPLE_CPUFREQ_SOC_PROFILE;

/*
 * Fast die-temperature limit.
 *
 * The PMP runs a control loop on its own die sensors, every few milliseconds, and publishes one
 * effort byte per CPU cluster (ptd-range FAST-DIE-CE): 0 asks for no limit, 255 for the lowest
 * state. The OS has to apply it. It sees a hot core long before the SMC's temperatures move. The
 * SMC steps stay in force next to it: the lower of both limits counts.
 *
 * What can go wrong, and the rule against it:
 *  FD-1  The PMP does not do its part: it is stopped, or it runs and its effort stays 0 while the
 *        die burns. So an effort only ever lowers a ceiling below the SMC steps. Nothing the PMP
 *        says, or does not say, allows more than these steps do on their own.
 *  FD-2  The clock stays low for no reason: the PMP or ApplePmp got stuck while it limited. An
 *        effort is dropped at once when the PMP stops or nobody asks any more, after
 *        APPLE_CPUFREQ_FAST_DIE_STALE_MS without an answer, and when it no longer changes although
 *        the die is cool. The first stamp is only a reference, its effort may be from before a
 *        sleep.
 *  FD-3  The lanes are in another order than the domains, so the wrong cluster is limited. The
 *        names in fast-die-ctrl-ce-map must match the domains one by one, else no fast limit.
 *  FD-4  A part of the ADT is missing or nonsense. The fast limit is all or nothing per SoC, and no
 *        number in this source stands in for the missing part.
 *  FD-5  The limit falls below MinState, or on a dominated state. It never does either.
 *  FD-6  A steady effort is taken for silence. The PMP publishes only when the effort changes, so
 *        an old stamp from a running PMP leaves the effort in force while the die is hot.
 *  FD-7  The clock jumps up when the effort drops, and the die overshoots. The PMP's ceiling falls
 *        at once and rises one usable state per answer.
 *  FD-8  A stamp reads 0 although the PMP did publish. That sample is no answer, not a loss.
 */
#define APPLE_CPUFREQ_FAST_DIE_EFFORT_MAX 255u
#define APPLE_CPUFREQ_FAST_DIE_MAX_LANES  8u    /* matches APPLE_CPUFREQ_CORE_MAX_DOMAINS */
#define APPLE_CPUFREQ_FAST_DIE_STALE_MS   100u
#define APPLE_CPUFREQ_FAST_DIE_WATCH_DECIC 700  /* below it the PMP is asked only while it limits */
#define APPLE_CPUFREQ_DIE_WATCH_DECIC     800   /* below it the SMC steps do not act: poll slowly */

typedef enum _APPLE_CPUFREQ_FAST_DIE_ANSWER {
    AppleCpuFreqFastDieNotAsked = 0,    /* the caller pauses */
    AppleCpuFreqFastDieNotRunning,      /* the PMP is stopped, asleep or gone */
    AppleCpuFreqFastDieNoAnswer,        /* busy, or not in time: the last effort may still count */
    AppleCpuFreqFastDieAnswer           /* Effort and Stamp are from a running PMP */
} APPLE_CPUFREQ_FAST_DIE_ANSWER;

typedef struct _APPLE_CPUFREQ_FAST_DIE_SAMPLE {
    APPLE_CPUFREQ_FAST_DIE_ANSWER Answer;
    uint32_t Effort;                /* one byte per domain, domain 0 lowest */
    uint64_t Stamp;                 /* differs for every publication; 0: none, or not known */
} APPLE_CPUFREQ_FAST_DIE_SAMPLE;

typedef struct _APPLE_CPUFREQ_FAST_DIE {
    bool Present;
    /* Relative power of each state: MHz * mV^2 from the ADT's own OPP and voltage tables. */
    uint64_t StatePower[APPLE_CPUFREQ_FAST_DIE_MAX_LANES][APPLE_CPUFREQ_CORE_MAX_STATES];
} APPLE_CPUFREQ_FAST_DIE;

typedef struct _APPLE_CPUFREQ_RESOLVED_PROFILE {
    APPLE_CPUFREQ_SOC_PROFILE Profile;
    uint32_t StateMhzStorage[APPLE_CPUFREQ_CORE_MAX_DOMAINS][APPLE_CPUFREQ_CORE_MAX_STATES];
    uint32_t AdtOppDomainMask;      /* Bit i set when domain i OPP ladder came from live ADT */
    uint32_t LiveDomainMembers[APPLE_CPUFREQ_CORE_MAX_DOMAINS];
    APPLE_CPUFREQ_FAST_DIE FastDie;
    APPLE_MEMORY_FLOOR_DESC MemoryFloor;
    bool MemoryFloorPresent;
    APPLE_CPUFREQ_ENERGY_DESC Energy;
    bool EnergyPresent;
} APPLE_CPUFREQ_RESOLVED_PROFILE;

typedef struct _APPLE_CPUFREQ_THERMAL_STATE {
    const APPLE_CPUFREQ_SOC_PROFILE *Profile;
    APPLE_CPUFREQ_THERMAL_LEVEL Level;
    int32_t LastDieDeciC;
    int32_t LastSkinDeciC;
    uint32_t MaxState[APPLE_CPUFREQ_CORE_MAX_DOMAINS];
    const APPLE_CPUFREQ_FAST_DIE *FastDie;  /* NULL: SMC steps only */
    uint32_t FastDieMax[APPLE_CPUFREQ_FAST_DIE_MAX_LANES];  /* The PMP's own ceilings */
    bool FastDieRising;             /* One of them is still on its way up */
    uint32_t FastDieEffort;         /* Effort word in force, 0 without one */
    uint64_t FastDieStamp;          /* Stamp of the last answer, 0 without one */
    uint64_t FastDieAnswerMs;       /* When that answer came */
    uint64_t FastDieNewsMs;         /* When the stamp last changed */
    uint32_t FastDiePublications;   /* New stamps so far */
    uint32_t FastDieLosses;         /* Times an effort above 0 was dropped, not withdrawn */
} APPLE_CPUFREQ_THERMAL_STATE;

typedef struct _APPLE_CPUFREQ_PERF_CAPS {
    uint32_t HighestPerformance;
    uint32_t NominalPerformance;
    uint32_t LowestNonlinearPerformance;
    uint32_t LowestPerformance;
} APPLE_CPUFREQ_PERF_CAPS;

typedef bool (*APPLE_CPUFREQ_SMC_KEY_EXISTS_FN)(const char Key[4], void *Ctx);
typedef bool (*APPLE_CPUFREQ_SMC_KEY_READ_FN)(
    const char Key[4],
    int32_t *OutDeciC,
    void *Ctx);

typedef struct _APPLE_CPUFREQ_THERMAL_SENSOR_SET {
    uint32_t DieKeyCount;
    char DieKeys[APPLE_CPUFREQ_THERMAL_MAX_KEYS][4];
    uint32_t DieKeyMask;
    uint32_t SkinKeyCount;
    char SkinKeys[APPLE_CPUFREQ_THERMAL_MAX_KEYS][4];
    uint32_t SkinKeyMask;
    bool UsedFallbackDieKeys;
    uint32_t ConsecutiveMisses;
} APPLE_CPUFREQ_THERMAL_SENSOR_SET;

typedef struct _APPLE_CPUFREQ_THERMAL_SAMPLE {
    uint32_t DieValidCount;
    uint32_t SkinValidCount;
    int32_t MaxDieDeciC;
    int32_t MaxSkinDeciC;
    bool ShouldReconnect;
} APPLE_CPUFREQ_THERMAL_SAMPLE;

const APPLE_CPUFREQ_SOC_PROFILE *AppleCpuFreqProfileForChipId(uint32_t ChipId);

/* Resolve a runtime profile for ChipId, applying live ADT /arm-io* /pmgr*
 * voltage-states*-sram OPP tables (capping MaxState to the ADT length,
 * adopting silicon frequencies, marking dominated states in SkipStateMask,
 * clamping thermal/nonlinear limits, and counting live /cpus per cluster).
 * Returns false only if ChipId is unknown or Out is NULL. */
bool AppleCpuFreqResolveProfileFromAdt(
    uint32_t ChipId,
    const uint8_t *AdtBuf,
    uint32_t AdtSize,
    APPLE_CPUFREQ_RESOLVED_PROFILE *Out);

/* Resolve PMC voter/rail physical addresses, agent indices, rail counts, and
 * per-SoC CLPC memory/fabric floor policy from live ADT:
 *   - /arm-io* /disp0 (or dispext0 fallback on headless/Ultra) last reg[] -> (VotersPa, WindowSize)
 *   - RailsPa = VotersPa + (WindowSize == 0xbc000 ? 0xaa000 : WindowSize - 0xe000)
 *   - /arm-io* /pmgr* (incl. pmgr-child on T8152) -> voter-agent, voter-rail-data,
 *     clpc/pmp/ap-voter-agent-idx.
 * Returns false (cleanly disabled) on M1-M3 or malformed ADTs. */
bool AppleCpuFreqResolvePmcFromAdt(
    uint32_t ChipId,
    const uint8_t *AdtBuf,
    uint32_t AdtSize,
    APPLE_MEMORY_FLOOR_DESC *Out);

/* Scan /arm-io* (/arm-io, /arm-io0, /arm-io1) at depth 2 for all SoC sleep-gate
 * role nodes (APPLE_SOC_ROLE_ADT_NAMES, including dcpext2/dcpext3). */
uint64_t AppleCpuFreqScanSocGateRolesFromAdt(const uint8_t *AdtBuf, uint32_t AdtSize);

/* Decode ADT /arm-io* /pmgr* /clpc pkg-lpm-power-target (8.24 fixed-point
 * watts, e.g. 5u << 24 = 5000 mW, 0xFFu << 24 = none) into milliwatts.
 * Returns 0 when absent or outside [1000, 100000] mW (1..100 W). */
uint32_t AppleCpuFreqDecodeLpmPowerTargetMw(uint32_t Raw);

/* Read CLPC Energy Saver ceiling (MHz) and package power target (mW) from
 * /arm-io* /pmgr* /clpc in the live ADT. */
void AppleCpuFreqReadClpcLpmFromAdt(
    const uint8_t *AdtBuf,
    uint32_t AdtSize,
    uint32_t *OutMhz,
    uint32_t *OutTargetMw);

/* Apply Energy Saver CeilingMhz to EVERY domain whose top frequency exceeds
 * CeilingMhz (skipping dominated SkipStateMask states, flooring at MinState). */
void AppleCpuFreqComputeLpmMaxStates(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t CeilingMhz,
    uint32_t OutLpmMaxState[APPLE_CPUFREQ_CORE_MAX_DOMAINS]);

/* Promote thermal-gated turbo states (TurboMaxState > MaxState, e.g. T8103
 * P13..P15 3096..3204 MHz) into active MaxState / ThermalMaxState[Normal].
 * Refuses unless the profile has configured SMC die keys; preserves
 * UnmanagedMaxState so callers clamp turbo until live SMC thermal monitoring
 * is active. Returns true if any domain was unlocked. */
bool AppleCpuFreqEnableTurboStates(APPLE_CPUFREQ_RESOLVED_PROFILE *Resolved);

/* Safe P-state ceiling while SMC thermal monitoring is not yet active
 * (UnmanagedMaxState if set and within [MinState, MaxState], else MaxState). */
uint32_t AppleCpuFreqDomainUnmanagedCap(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain);

/* The ceiling while the SMC's request to cool down holds: state 2, the
 * second-lowest entry of every chip's table, as in Linux.  On chips that never
 * go below it that is MinState.  Steps over SkipStateMask. */
uint32_t AppleCpuFreqDomainCooldownCap(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain);

uint32_t AppleCpuFreqDomainIpcWeightPermille(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain);

/* IPC-weighted CPPC performance value for State in Domain (abstract units
 * normalized to P-core = 1000 permille MHz). Returns 0 for invalid inputs. */
uint32_t AppleCpuFreqStatePerf(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain,
    uint32_t State);

/* Populate Windows PEP_PPM_QUERY_PERF_CAPABILITIES on the unified IPC-weighted
 * CPPC scale, guaranteeing 0 < Lowest <= LowestNonlinear <= Nominal <= Highest. */
bool AppleCpuFreqQueryPerfCaps(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain,
    APPLE_CPUFREQ_PERF_CAPS *OutCaps);

/* Map a Windows requested CPPC performance target back to the nearest usable
 * P-state index in [MinState, MaxState], skipping dominated states. */
uint32_t AppleCpuFreqPerfToNearestState(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain,
    uint32_t Perf);

uint32_t AppleCpuFreqTransitionTimeoutUs(const APPLE_CPUFREQ_SOC_PROFILE *Profile);

bool AppleCpuFreqPlanNextStep(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain,
    uint32_t CurrentState,
    uint32_t TargetState,
    uint32_t *OutNextState);

/* Verify CLUSTER_PSTATE readback after a transition completed: BUSY must be
 * clear, decoded state must equal ExpectedState, and no unrelated control
 * bits outside DESIRED1/SET/BUSY/APSC_BUSY (plus DESIRED2 when HasDesired2)
 * may have changed relative to BeforeReg. */
bool AppleCpuFreqVerifyPStateReadback(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint64_t BeforeReg,
    uint64_t AfterReg,
    uint32_t ExpectedState);

uint32_t AppleCpuFreqStateMhz(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain,
    uint32_t State);

uint32_t AppleCpuFreqMhzToNearestState(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain,
    uint32_t Mhz);

bool AppleCpuFreqDecodePState(uint64_t RegValue, uint32_t *OutState);
bool AppleCpuFreqDecodeStatusCurPs(uint64_t StatusReg, uint32_t *OutState);
bool AppleCpuFreqEncodePState(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain,
    uint64_t CurrentReg,
    uint32_t DesiredState,
    uint64_t *OutReg);

bool AppleCpuFreqIdentifyAcpiProcessor(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    const uint16_t *Name,
    size_t CharCount,
    uint32_t *OutUid,
    uint32_t *OutDomain);

void AppleCpuFreqThermalInit(
    APPLE_CPUFREQ_THERMAL_STATE *State,
    const APPLE_CPUFREQ_SOC_PROFILE *Profile);

bool AppleCpuFreqThermalUpdate(
    APPLE_CPUFREQ_THERMAL_STATE *State,
    int32_t DieDeciC,
    int32_t SkinDeciC);

/* Validate a decoded temperature reading against physical die/skin bounds. */
bool AppleCpuFreqThermalSampleValid(int32_t DeciC, bool IsSkin);

/* Probe which profile SMC die & skin keys are present on the running firmware.
 * Falls back to a curated universal live die-key set (excluding boot-latched
 * peak-hold Tf*6 and burst-spiky TCMz/Tp3P) if zero profile die keys exist. */
bool AppleCpuFreqThermalProbeKeys(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    APPLE_CPUFREQ_SMC_KEY_EXISTS_FN ExistsFn,
    void *Ctx,
    APPLE_CPUFREQ_THERMAL_SENSOR_SET *OutSet);

/* Poll all active probed keys, skipping invalid/powered-off/out-of-range
 * readouts cleanly without aborting the loop. Sets ShouldReconnect after
 * APPLE_CPUFREQ_THERMAL_MISS_LIMIT consecutive total-miss polls. */
bool AppleCpuFreqThermalPollSensors(
    APPLE_CPUFREQ_THERMAL_SENSOR_SET *Set,
    APPLE_CPUFREQ_SMC_KEY_READ_FN ReadFn,
    void *Ctx,
    APPLE_CPUFREQ_THERMAL_SAMPLE *OutSample);

/* Let the PMP's effort lower the ceilings in State further. No effect unless FastDie->Present. */
void AppleCpuFreqThermalUseFastDie(
    APPLE_CPUFREQ_THERMAL_STATE *State,
    const APPLE_CPUFREQ_FAST_DIE *FastDie);

/* Take over one sample at NowMs (any steady clock) and update MaxState. Returns true when any
 * MaxState changed. */
bool AppleCpuFreqFastDieUpdate(
    APPLE_CPUFREQ_THERMAL_STATE *State,
    const APPLE_CPUFREQ_FAST_DIE_SAMPLE *Sample,
    uint64_t NowMs);

/* False while the die is cool and the PMP holds no ceiling. */
bool AppleCpuFreqFastDieWanted(const APPLE_CPUFREQ_THERMAL_STATE *State);

/* Does the PMP hold a ceiling, or is one on its way up? Then its next word matters within
 * milliseconds. */
bool AppleCpuFreqFastDieBusy(const APPLE_CPUFREQ_THERMAL_STATE *State);

/* The highest usable state whose power fits (255 - Effort) / 255 of the top state's power. */
uint32_t AppleCpuFreqFastDieState(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    const APPLE_CPUFREQ_FAST_DIE *FastDie,
    uint32_t Domain,
    uint32_t Effort);

/* The lowest usable state of Domain with at least Mhz; MaxState when none reaches it. */
uint32_t AppleCpuFreqStateAtLeast(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain,
    uint32_t Mhz);

/* Pure-integer IEEE-754 binary32 -> deci-Celsius conversion (no kernel FPU). */
bool AppleCpuFreqSmcFloatBitsToDeciC(uint32_t Bits, int32_t *OutDeciC);

/* Generic-timer ticks at FrequencyHz -> 100 ns units, without overflow for any tick count
 * (saturates at UINT64_MAX). A zero frequency yields 0. */
uint64_t AppleCpuFreqTicksTo100ns(uint64_t Ticks, uint64_t FrequencyHz);

/* Unified M1-M6 Deep Sleep / Modern Standby coordination state machine. */
#define APPLE_CPUFREQ_AURA_CAP_VALID         (UINT64_C(1) << 63)
#define APPLE_CPUFREQ_AURA_CAP_RESERVED      UINT64_C(0x7FFFFFFF00000000)
#define APPLE_CPUFREQ_AURA_CAP_DEEP_WFI      (UINT64_C(1) << 0)
#define APPLE_CPUFREQ_AURA_CAP_STANDBY_WAKE  (UINT64_C(1) << 1)
#define APPLE_CPUFREQ_AURA_CAP_SOC_SLEEP     (UINT64_C(1) << 2)
#define APPLE_CPUFREQ_AURA_CAP_USB_PROXY_CTL (UINT64_C(1) << 3)
#define APPLE_CPUFREQ_AURA_CAP_STANDBY_SLEEP (UINT64_C(1) << 5)

/* Mu volatile UEFI variable AuroraHibernation readiness state
 * (gAuroraPlatformStateGuid = {2517050c-308e-4e4f-9496-c46ca1871510}). */
typedef enum _APPLE_CPUFREQ_HIBER_STATE {
    AppleCpuFreqHiberUnknown     = 0, /* Variable absent, unreadable, or malformed */
    AppleCpuFreqHiberUnsupported = 1, /* AuroraHibernation == 0 (firmware cannot resume S4) */
    AppleCpuFreqHiberReady       = 2, /* AuroraHibernation == 1 (firmware can resume S4) */
} APPLE_CPUFREQ_HIBER_STATE;

APPLE_CPUFREQ_HIBER_STATE AppleCpuFreqDecodeAuroraHibernation(
    bool Found,
    const uint8_t *Data,
    uint32_t Size);

typedef enum _APPLE_CPUFREQ_SLEEP_ACTION {
    APPLE_CPUFREQ_SLEEP_ACT_NONE = 0,
    APPLE_CPUFREQ_SLEEP_ACT_STBY_ENTER = 1,
    APPLE_CPUFREQ_SLEEP_ACT_STBY_EXIT = 2,
    APPLE_CPUFREQ_SLEEP_ACT_SOC_PREPARE = 3,
    APPLE_CPUFREQ_SLEEP_ACT_SOC_RESUME = 4
} APPLE_CPUFREQ_SLEEP_ACTION;

typedef struct _APPLE_CPUFREQ_SLEEP_STATE {
    bool HasDeepWfi;
    bool HasStandbyWake;
    bool HasSocSleep;
    bool HasStandbySleep;
    bool DisplayOff;
    bool LowPowerEpoch;
    bool StandbyActive;
    bool Prepared;
    uint64_t DeepSleepEntries;
    uint64_t DeepSleepTicks;
} APPLE_CPUFREQ_SLEEP_STATE;

void AppleCpuFreqSleepInit(
    APPLE_CPUFREQ_SLEEP_STATE *State,
    uint64_t AuraCaps,
    bool StandbyWakeDisable);

uint32_t AppleCpuFreqSleepPlatformStateCount(
    const APPLE_CPUFREQ_SLEEP_STATE *State);

APPLE_CPUFREQ_SLEEP_ACTION AppleCpuFreqSleepUpdateEpoch(
    APPLE_CPUFREQ_SLEEP_STATE *State,
    bool DisplayOff,
    bool LowPowerEpoch);

void AppleCpuFreqSleepSetPrepared(
    APPLE_CPUFREQ_SLEEP_STATE *State,
    bool Prepared);

bool AppleCpuFreqSleepShouldPausePoll(
    const APPLE_CPUFREQ_SLEEP_STATE *State);

bool AppleCpuFreqSleepShouldClampMinOpp(
    const APPLE_CPUFREQ_SLEEP_STATE *State);

bool AppleCpuFreqSleepTestIdle(
    const APPLE_CPUFREQ_SLEEP_STATE *State,
    uint32_t ProcessorState,
    uint32_t PlatformState,
    uint32_t *OutVetoReason);

void AppleCpuFreqSleepRecordDeepEntry(
    APPLE_CPUFREQ_SLEEP_STATE *State,
    uint64_t StartTick,
    uint64_t EndTick);
