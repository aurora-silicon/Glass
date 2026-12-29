/* SPDX-License-Identifier: MIT */

#include "ApplePowerBudgetCore.h"

static uint32_t
Max32(uint32_t A, uint32_t B)
{
    return A > B ? A : B;
}

static bool
Skipped(const APPLE_CPUFREQ_DOMAIN_DESC *Desc, uint32_t State)
{
    return State < 32u && (Desc->SkipStateMask & (1u << State)) != 0u;
}

/* PB-5 */
static uint32_t
LowestCap(const APPLE_CPUFREQ_DOMAIN_DESC *Desc)
{
    const uint32_t low = Max32(Desc->MinState, 2u);

    return low < Desc->MaxState ? low : Desc->MaxState;
}

/* The next usable state above or below From, or From at the end of the range Lowest..Highest. */
static uint32_t
NextState(const APPLE_CPUFREQ_DOMAIN_DESC *Desc, uint32_t From, uint32_t Lowest, uint32_t Highest,
          bool Up)
{
    uint32_t s = From;

    while (Up ? s < Highest : s > Lowest) {
        s = Up ? s + 1u : s - 1u;
        if (!Skipped(Desc, s))
            return s;
    }
    return From;
}

/*
 * Which domain takes the step, and to which state. Caps come down together from the highest clock and
 * go back up from the lowest (PB-3). NONE: nobody.
 */
static int32_t
PickDomain(const APPLE_POWER_BUDGET_STATE *State, const uint32_t *Caps, const uint32_t *Highest,
           const APPLE_POWER_BUDGET_LOAD *Load, bool Up, uint32_t *Next)
{
    int32_t pick = APPLE_POWER_BUDGET_NONE;
    uint32_t pickMhz = 0u;
    uint32_t pickTop = 0u;
    uint32_t i;

    for (i = 0u; i < State->Profile->DomainCount && i < APPLE_CPUFREQ_CORE_MAX_DOMAINS; i++) {
        const APPLE_CPUFREQ_DOMAIN_DESC *d = &State->Profile->Domains[i];
        const uint32_t next = NextState(d, Caps[i], LowestCap(d), Highest[i], Up);
        const uint32_t mhz = AppleCpuFreqStateMhz(State->Profile, i, Caps[i]);
        const uint32_t top = AppleCpuFreqStateMhz(State->Profile, i, d->MaxState);

        if (next == Caps[i])
            continue;
        if (!Up && Load->BusyPct[i] < APPLE_POWER_BUDGET_BUSY_PCT)
            continue;
        if (pick != APPLE_POWER_BUDGET_NONE) {
            const bool first = mhz != pickMhz ? (Up ? mhz < pickMhz : mhz > pickMhz)
                                              : (Up ? top < pickTop : top > pickTop);

            if (!first)
                continue;
        }
        pick = (int32_t)i;
        pickMhz = mhz;
        pickTop = top;
        *Next = next;
    }
    return pick;
}

static int32_t
Direction(int32_t Mw, uint32_t TargetMw)
{
    if ((uint32_t)Mw > TargetMw)
        return -1;
    if ((uint64_t)(uint32_t)Mw * 100u < (uint64_t)TargetMw * APPLE_POWER_BUDGET_UP_PCT)
        return 1;
    return 0;
}

/* -- Low Power Mode ------------------------------------------------------- */

bool
ApplePowerBudgetLimits(const APPLE_POWER_BUDGET_STATE *State)
{
    return State->LowPower && State->TargetMw != 0u;
}

static void
StartLowPower(APPLE_POWER_BUDGET_STATE *State)
{
    uint32_t i;

    State->SmcMw = APPLE_POWER_BUDGET_NONE;
    State->PowerMw = APPLE_POWER_BUDGET_NONE;
    State->GpuCapMw = 0u;
    for (i = 0u; i < APPLE_CPUFREQ_CORE_MAX_DOMAINS; i++)
        State->Cap[i] = State->Ceiling[i];
}

static void
ReleaseAdapterCaps(APPLE_POWER_BUDGET_STATE *State)
{
    uint32_t i;

    State->AdapterGpuCapMw = 0u;
    for (i = 0u; i < APPLE_CPUFREQ_CORE_MAX_DOMAINS; i++)
        State->AdapterCap[i] = 0u;
}

static void
ClearAdapter(APPLE_POWER_BUDGET_STATE *State)
{
    State->AdapterActive = false;
    State->AdapterTargetMw = 0u;
    State->AdapterMw = APPLE_POWER_BUDGET_NONE;
    State->AdapterErrors = 0u;
    ReleaseAdapterCaps(State);
}

void
ApplePowerBudgetInit(APPLE_POWER_BUDGET_STATE *State, const APPLE_CPUFREQ_SOC_PROFILE *Profile,
                     const uint32_t *Ceiling, uint32_t TargetMw)
{
    static const APPLE_POWER_BUDGET_STATE empty;
    uint32_t i;

    *State = empty;
    State->Profile = Profile;
    State->TargetMw = TargetMw;
    for (i = 0u; i < Profile->DomainCount && i < APPLE_CPUFREQ_CORE_MAX_DOMAINS; i++) {
        const uint32_t top = Profile->Domains[i].MaxState;

        State->Ceiling[i] = Ceiling[i] != 0u && Ceiling[i] < top ? Ceiling[i] : top;
    }
    State->AdapterBatteryPct = 255u;
    State->AdapterEngagePct = APPLE_POWER_BUDGET_ADAPTER_ENGAGE_PCT;
    StartLowPower(State);
    ClearAdapter(State);
}

void
ApplePowerBudgetReset(APPLE_POWER_BUDGET_STATE *State)
{
    StartLowPower(State);
    ClearAdapter(State);
}

void
ApplePowerBudgetSetLowPower(APPLE_POWER_BUDGET_STATE *State, bool On)
{
    if (State->LowPower == On)
        return;
    State->LowPower = On;
    StartLowPower(State);
}

/* PB-1. *New: this look saw a new reading. */
static int32_t
PowerDirection(APPLE_POWER_BUDGET_STATE *State, int32_t SmcMw, int32_t EnergyMw, bool *New)
{
    const bool smcNew = SmcMw >= 0 && SmcMw != State->SmcMw;
    const int32_t mw = SmcMw > EnergyMw ? SmcMw : EnergyMw;

    State->SmcMw = SmcMw;
    *New = false;
    if (mw < 0)
        return 0;
    State->PowerMw = mw;
    if (smcNew || (SmcMw < 0 && EnergyMw >= 0)) {
        *New = true;
        return Direction(mw, State->TargetMw);
    }
    if (EnergyMw >= 0 && (uint32_t)EnergyMw > State->TargetMw) {
        *New = true;
        return -1;
    }
    return 0;
}

bool
ApplePowerBudgetStep(APPLE_POWER_BUDGET_STATE *State, int32_t SmcMw, int32_t EnergyMw,
                     const APPLE_POWER_BUDGET_LOAD *Load)
{
    const uint32_t gpuMin = Max32(State->TargetMw / APPLE_POWER_BUDGET_GPU_MIN_DIV, 1u);
    const uint32_t gpuStep = Max32(State->TargetMw / APPLE_POWER_BUDGET_GPU_STEPS, 1u);
    uint32_t next = 0u;
    int32_t domain;
    int32_t step;
    bool isNew;

    if (!ApplePowerBudgetLimits(State))
        return false;
    step = PowerDirection(State, SmcMw, EnergyMw, &isNew);
    if (isNew)
        State->Updates++;

    /* PB-8 */
    if (!Load->GpuTakesCap)
        State->GpuCapMw = 0u;
    else if (State->GpuCapMw == 0u)
        State->GpuCapMw = State->TargetMw;
    if (step == 0)
        return isNew;

    if (step < 0 && Load->GpuActive && State->GpuCapMw > gpuMin) {
        State->GpuCapMw = Max32(State->GpuCapMw > gpuStep ? State->GpuCapMw - gpuStep : 0u, gpuMin);
        State->StepsDown++;
        return isNew;
    }
    domain = PickDomain(State, State->Cap, State->Ceiling, Load, step > 0, &next);
    if (domain != APPLE_POWER_BUDGET_NONE) {
        State->Cap[domain] = next;
    } else if (step > 0 && State->GpuCapMw != 0u && State->GpuCapMw < State->TargetMw) {
        State->GpuCapMw += gpuStep;
        if (State->GpuCapMw > State->TargetMw)
            State->GpuCapMw = State->TargetMw;
    } else {
        return isNew;
    }
    if (step > 0)
        State->StepsUp++;
    else
        State->StepsDown++;
    return isNew;
}

/* -- The adapter ---------------------------------------------------------- */

static uint32_t
AdapterTarget(uint32_t AdapterMw)
{
    if (AdapterMw < APPLE_POWER_BUDGET_ADAPTER_MIN_MW || AdapterMw > APPLE_POWER_BUDGET_ADAPTER_MAX_MW)
        return 0u;
    return (uint32_t)((uint64_t)AdapterMw * APPLE_POWER_BUDGET_ADAPTER_EFF_PCT / 100u);
}

static bool
AdapterLimits(const APPLE_POWER_BUDGET_STATE *State)
{
    uint32_t i;

    if (State->AdapterGpuCapMw != 0u)
        return true;
    for (i = 0u; i < APPLE_CPUFREQ_CORE_MAX_DOMAINS; i++) {
        if (State->AdapterCap[i] != 0u)
            return true;
    }
    return false;
}

uint32_t
ApplePowerBudgetAdapterIntervalMs(const APPLE_POWER_BUDGET_STATE *State)
{
    if (State->AdapterActive)
        return APPLE_POWER_BUDGET_ADAPTER_STEP_MS;
    if (State->AdapterBatteryPct < APPLE_POWER_BUDGET_ADAPTER_RELEASE_PCT ||
        State->AdapterBatteryPct > 100u)
        return APPLE_POWER_BUDGET_ADAPTER_CHECK_MS;
    return APPLE_POWER_BUDGET_ADAPTER_IDLE_MS;
}

/* PB-7 */
static void
AdapterFailed(APPLE_POWER_BUDGET_STATE *State)
{
    if ((State->AdapterActive || AdapterLimits(State)) &&
        ++State->AdapterErrors >= APPLE_POWER_BUDGET_ADAPTER_ERRORS)
        ClearAdapter(State);
}

bool
ApplePowerBudgetAdapterCheck(APPLE_POWER_BUDGET_STATE *State, bool Ok, bool Online,
                             uint32_t BatteryPct, uint32_t AdapterMw)
{
    const uint32_t target = AdapterTarget(AdapterMw);
    bool wanted;

    if (Ok && BatteryPct <= 100u)
        State->AdapterBatteryPct = BatteryPct;
    wanted = Online && (State->AdapterActive ? BatteryPct < APPLE_POWER_BUDGET_ADAPTER_RELEASE_PCT
                                             : BatteryPct <= State->AdapterEngagePct);
    if (!Ok || BatteryPct > 100u || (wanted && target == 0u)) {
        AdapterFailed(State);
        return false;
    }
    if (!wanted) {
        if (State->AdapterActive || AdapterLimits(State))
            ClearAdapter(State);
        State->AdapterErrors = 0u;
        return false;
    }
    State->AdapterActive = true;
    State->AdapterTargetMw = target;
    return true;
}

bool
ApplePowerBudgetAdapterStep(APPLE_POWER_BUDGET_STATE *State, int32_t SystemMw,
                            const APPLE_POWER_BUDGET_LOAD *Load)
{
    const uint32_t target = State->AdapterTargetMw;
    const uint32_t gpuMin = Max32(target / APPLE_POWER_BUDGET_ADAPTER_GPU_MIN_DIV, 1u);
    const uint32_t gpuStep = Max32(target / APPLE_POWER_BUDGET_ADAPTER_GPU_STEPS, 1u);
    uint32_t caps[APPLE_CPUFREQ_CORE_MAX_DOMAINS] = { 0u };
    uint32_t tops[APPLE_CPUFREQ_CORE_MAX_DOMAINS] = { 0u };
    uint32_t next = 0u;
    int32_t domain;
    int32_t step;
    uint32_t i;

    if (!State->AdapterActive)
        return false;
    State->AdapterMw = SystemMw;
    if (SystemMw < 0) {
        AdapterFailed(State);
        return false;
    }
    State->AdapterErrors = 0u;
    if (AdapterLimits(State) &&
        (uint64_t)(uint32_t)SystemMw * 100u <= (uint64_t)target * APPLE_POWER_BUDGET_ADAPTER_FAST_PCT) {
        ReleaseAdapterCaps(State);
        return true;
    }
    step = Direction(SystemMw, target);

    if (!Load->GpuTakesCap)
        State->AdapterGpuCapMw = 0u;
    else if (State->AdapterGpuCapMw > target)
        State->AdapterGpuCapMw = target;    /* another charger */
    if (step == 0)
        return true;

    if (step < 0 && Load->GpuTakesCap && Load->GpuActive) {
        uint32_t cap = State->AdapterGpuCapMw != 0u ? State->AdapterGpuCapMw : target;

        if (State->GpuCapMw != 0u && State->GpuCapMw < cap)
            cap = Max32(State->GpuCapMw, gpuMin);
        if (cap > gpuMin) {
            State->AdapterGpuCapMw = Max32(cap > gpuStep ? cap - gpuStep : 0u, gpuMin);
            return true;
        }
    }
    for (i = 0u; i < State->Profile->DomainCount && i < APPLE_CPUFREQ_CORE_MAX_DOMAINS; i++) {
        tops[i] = State->Profile->Domains[i].MaxState;
        caps[i] = State->AdapterCap[i] != 0u ? State->AdapterCap[i] : tops[i];
    }
    domain = PickDomain(State, caps, tops, Load, step > 0, &next);
    if (domain != APPLE_POWER_BUDGET_NONE) {
        State->AdapterCap[domain] = next == tops[domain] ? 0u : next;
    } else if (step > 0 && State->AdapterGpuCapMw != 0u) {
        State->AdapterGpuCapMw += gpuStep;
        if (State->AdapterGpuCapMw >= target)
            State->AdapterGpuCapMw = 0u;
    }
    return true;
}

/* -- In force ------------------------------------------------------------- */

/* PB-6 */
uint32_t
ApplePowerBudgetCpuCap(const APPLE_POWER_BUDGET_STATE *State, uint32_t Domain)
{
    uint32_t cap;

    if (Domain >= State->Profile->DomainCount || Domain >= APPLE_CPUFREQ_CORE_MAX_DOMAINS)
        return 0u;
    cap = State->Profile->Domains[Domain].MaxState;
    if (State->LowPower && State->Cap[Domain] < cap)
        cap = State->Cap[Domain];
    if (State->AdapterCap[Domain] != 0u && State->AdapterCap[Domain] < cap)
        cap = State->AdapterCap[Domain];
    return cap;
}

uint32_t
ApplePowerBudgetGpuCap(const APPLE_POWER_BUDGET_STATE *State)
{
    const uint32_t low = ApplePowerBudgetLimits(State) ? State->GpuCapMw : 0u;
    const uint32_t adapter = State->AdapterGpuCapMw;

    if (low == 0u || adapter == 0u)
        return low != 0u ? low : adapter;
    return low < adapter ? low : adapter;
}

/* -- Readings ------------------------------------------------------------- */

/* PB-9 */
uint32_t
ApplePowerBudgetTargetMw(uint32_t Raw)
{
    const uint32_t mw = (uint32_t)(((uint64_t)Raw * 1000u) >> 24);

    return mw >= 1000u && mw <= 100000u ? mw : 0u;
}

bool
ApplePowerBudgetFloatToMw(uint32_t Bits, int32_t *Mw)
{
    const uint32_t exponent = (Bits >> 23) & 0xffu;
    const uint64_t mantissa = (Bits & 0x7fffffu) | 0x800000u;
    uint64_t mw;

    if ((Bits >> 31) != 0u || exponent == 0xffu)
        return false;
    if (exponent < 150u - 63u) {            /* below any milliwatt, zero included */
        *Mw = 0;
        return true;
    }
    if (exponent >= 150u) {
        *Mw = INT32_MAX;
        return true;
    }
    mw = (mantissa * 1000u) >> (150u - exponent);
    *Mw = mw > (uint64_t)INT32_MAX ? INT32_MAX : (int32_t)mw;
    return true;
}

int32_t
ApplePowerBudgetEnergyToMw(uint64_t Before, uint64_t Now, uint64_t DeltaNs, uint32_t PjPerTick)
{
    uint64_t delta;
    uint64_t mw;

    if (DeltaNs == 0u || PjPerTick == 0u || Now < Before)
        return APPLE_POWER_BUDGET_NONE;
    delta = Now - Before;
    if (delta > UINT64_MAX / PjPerTick)
        return INT32_MAX;
    mw = delta * PjPerTick / DeltaNs;       /* 1 pJ in 1 ns is 1 mW */
    return mw > (uint64_t)INT32_MAX ? INT32_MAX : (int32_t)mw;
}
