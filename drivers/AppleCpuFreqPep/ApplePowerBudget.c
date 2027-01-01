/* SPDX-License-Identifier: MIT */
/*
 * The power budgets in the kernel: what ApplePowerBudgetCore.c decides on, and where its answers go.
 * The policy and the rules PB-1 to PB-9 are in ApplePowerBudgetCore.h.
 */
#include "ApplePowerBudget.h"
#include "AppleMemoryFloor.h"
#include "AppleSmcClient.h"

#define POWER_BUDGET_MAX_CPUS APPLE_CPUFREQ_CORE_MAX_CPUS
#define POWER_BUDGET_MIN_WINDOW_MS 5u   /* a shorter look at busy times says nothing */
#define POWER_BUDGET_KEY_RETRY_MS 1000u /* the SMC did not answer: ask again */
#define POWER_BUDGET_KEY_READABLE 0x80u

typedef enum _POWER_BUDGET_KEY {
    PowerBudgetKeyUnknown = APPLE_POWER_BUDGET_KEYS_UNKNOWN,
    PowerBudgetKeyThere = APPLE_POWER_BUDGET_KEYS_THERE,
    PowerBudgetKeyMissing = APPLE_POWER_BUDGET_KEYS_MISSING
} POWER_BUDGET_KEY;

/* The SoC's own power, the first one that is there. The machine's total (PSTR) is not one: PB-2. */
static const char kPackageKeys[][4] = { { 'P', 'P', 'S', 'M' }, { 'P', 'H', 'P', 'C' } };
static const char kOnlineKey[4] = { 'C', 'H', 'I', 'S' };
static const char kAdapterKey[4] = { 'A', 'C', 'P', 'W' };
static const char kBatteryKey[4] = { 'B', 'U', 'I', 'C' };
static const char kSystemKey[4] = { 'P', 'S', 'T', 'R' };

static APPLE_POWER_BUDGET_STATE gBudget;
static POWER_BUDGET_CPUS gCpus;
static ULONG64 gTicksPerSecond = 0;

static PAPPLE_SMC_CLIENT gSmc = NULL;       /* the SMC as of this round, and whose keys these are */
static ULONG gSmcEpoch = 0u;
static const char *gPackageKey = NULL;
static POWER_BUDGET_KEY gPackageKnown = PowerBudgetKeyUnknown;
static POWER_BUDGET_KEY gAdapterKnown = PowerBudgetKeyUnknown;

/* When things are due, in units of the interrupt time (100 ns). */
static ULONGLONG gStepDue = 0;
static ULONGLONG gAdapterDue = 0;
static ULONGLONG gKeysDue = 0;

static struct {
    volatile PUCHAR Window[APPLE_CPUFREQ_ENERGY_WINDOWS];
    ULONG Count;
    ULONG PjPerTick;
    ULONG64 Ticks;
    ULONG64 At;                             /* generic timer; 0: no look yet */
} gEnergy;

static struct {
    ULONG64 At;                             /* generic timer; 0: no baseline */
    ULONG64 Idle[POWER_BUDGET_MAX_CPUS];
} gBusy;

static BOOLEAN gStartOver = FALSE;
static volatile LONG gNoticeLost = 0;
static BOOLEAN gNoticeWanted = FALSE;       /* the mode the last try was for */
static APPLE_CPUFREQ_POWER_BUDGET_STATUS gStatus;

#if !defined(POWER_BUDGET_HOST_TEST)
static ULONG64
Now(VOID)
{
    ULONG64 v;
    __asm__ __volatile__("isb\n\tmrs %0, cntvct_el0" : "=r"(v) : : "memory");
    return v;
}

static ULONG64
TicksPerSecond(VOID)
{
    ULONG64 v;
    __asm__ __volatile__("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
}
#endif

/* -- The SMC -------------------------------------------------------------- */

static NTSTATUS
SmcCall(ULONG Function, const char Key[4], ULONG Size, APPLE_SMCGPIO_DIAG_OUT *Out)
{
    APPLE_SMCGPIO_DIAG_IN in;
    NTSTATUS status;

    if (gSmc == NULL || gCpus.Paused())
        return STATUS_DEVICE_NOT_READY;
    RtlZeroMemory(&in, sizeof(in));
    in.Version = APPLE_SMCGPIO_DIAG_VERSION;
    in.Function = Function;
    if (Key != NULL)
        RtlCopyMemory(in.Key, Key, 4u);
    in.Size = Size;
    status = AppleSmcClientCall(gSmc, &in, Out, APPLE_SMC_CLIENT_IOCTL_TIMEOUT_MS);
    if (status == STATUS_DEVICE_NOT_READY || status == STATUS_CANCELLED ||
        AppleSmcClientEpoch(gSmc) == 0u)
        gSmc = NULL;
    return status;
}

/* Is Key there, readable, Size bytes wide, and a float if it has to be? */
static POWER_BUDGET_KEY
FindKey(const char Key[4], ULONG Size, BOOLEAN Float)
{
    APPLE_SMCGPIO_DIAG_OUT out;
    const NTSTATUS status = SmcCall(APPLE_SMCGPIO_DIAG_GET_KEY_INFO, Key, 0u, &out);

    if (status == STATUS_UNSUCCESSFUL)      /* the SMC's own no; anything else is no answer */
        return PowerBudgetKeyMissing;
    if (!NT_SUCCESS(status))
        return PowerBudgetKeyUnknown;
    if (out.KeySize != Size || (out.KeyFlags != 0u && (out.KeyFlags & POWER_BUDGET_KEY_READABLE) == 0u))
        return PowerBudgetKeyMissing;
    if (Float && RtlCompareMemory(out.KeyTypeCode, "flt ", 4u) != 4u)
        return PowerBudgetKeyMissing;
    return PowerBudgetKeyThere;
}

static BOOLEAN
ReadKey(const char Key[4], ULONG Size, PULONG Value)
{
    APPLE_SMCGPIO_DIAG_OUT out;
    ULONG v = 0u;
    ULONG i;

    if (!NT_SUCCESS(SmcCall(APPLE_SMCGPIO_DIAG_READ_KEY, Key, Size, &out)) || out.Size < Size)
        return FALSE;
    for (i = 0u; i < Size && i < 4u; i++)
        v |= (ULONG)out.Data[i] << (8u * i);
    *Value = v;
    return TRUE;
}

static int32_t
ReadMw(const char Key[4])
{
    ULONG bits;
    int32_t mw;

    return ReadKey(Key, 4u, &bits) && ApplePowerBudgetFloatToMw(bits, &mw) ? mw
                                                                           : APPLE_POWER_BUDGET_NONE;
}

static VOID
FindKeys(VOID)
{
    ULONG i;

    if (gPackageKnown == PowerBudgetKeyUnknown && gBudget.TargetMw != 0u) {
        gPackageKnown = PowerBudgetKeyMissing;
        for (i = 0u; i < RTL_NUMBER_OF(kPackageKeys); i++) {
            gPackageKnown = FindKey(kPackageKeys[i], 4u, TRUE);
            if (gPackageKnown != PowerBudgetKeyMissing)
                break;
        }
        if (gPackageKnown == PowerBudgetKeyThere) {
            gPackageKey = kPackageKeys[i];
            RtlCopyMemory(gStatus.PackageKey, gPackageKey, 4u);
        }
    }
    if (gAdapterKnown == PowerBudgetKeyUnknown) {
        const struct { const char *Key; ULONG Size; BOOLEAN Float; } want[] = {
            { kOnlineKey, 4u, FALSE }, { kAdapterKey, 4u, FALSE },
            { kBatteryKey, 1u, FALSE }, { kSystemKey, 4u, TRUE },
        };

        for (i = 0u; i < RTL_NUMBER_OF(want); i++) {
            gAdapterKnown = FindKey(want[i].Key, want[i].Size, want[i].Float);
            if (gAdapterKnown != PowerBudgetKeyThere)
                break;
        }
        gStatus.AdapterKeys = (ULONG)gAdapterKnown;
    }
}

/*
 * Tell the SMC the mode, once per change. It is a notice only: the budgets hold without it, so a refusal
 * is counted and left at that. The one exception is an SMC that is not there yet.
 */
static VOID
Notice(BOOLEAN LowPower)
{
    APPLE_SMCGPIO_DIAG_OUT out;

    if (InterlockedExchange(&gNoticeLost, 0) != 0)
        gNoticeWanted = FALSE;
    if (gSmc == NULL || gNoticeWanted == LowPower || gCpus.Paused())
        return;
    gStatus.NoticeStatus = SmcCall(APPLE_SMCGPIO_DIAG_SET_POWER_MODE, NULL,
                                   LowPower ? APPLE_SMC_POWER_MODE_LOW : APPLE_SMC_POWER_MODE_AUTOMATIC,
                                   &out);
    if (gSmc == NULL || gStatus.NoticeStatus == STATUS_DEVICE_NOT_READY)
        return; /* AppleSmcGpio left or timed out mid-round: retry once it returns */
    gNoticeWanted = LowPower;
    if (NT_SUCCESS(gStatus.NoticeStatus)) {
        gStatus.Notices++;
        gStatus.NoticeOn = LowPower;
    }
}

/* -- The CPUs ------------------------------------------------------------- */

static ULONG64
ReadCounter(volatile PUCHAR Reg)
{
    ULONG high;
    ULONG low;
    ULONG again;

    do {
        high = READ_REGISTER_ULONG((volatile ULONG *)(Reg + 4u));
        low = READ_REGISTER_ULONG((volatile ULONG *)Reg);
        again = READ_REGISTER_ULONG((volatile ULONG *)(Reg + 4u));
    } while (high != again);
    return ((ULONG64)high << 32) | low;
}

/* The CPUs' mean power since the last call. */
static int32_t
ReadEnergyMw(VOID)
{
    const ULONG64 beforeTicks = gEnergy.Ticks;
    const ULONG64 beforeAt = gEnergy.At;
    ULONG64 ticks = 0u;
    ULONG64 ns;
    ULONG i;

    if (gEnergy.Count == 0u)
        return APPLE_POWER_BUDGET_NONE;
    for (i = 0u; i < gEnergy.Count; i++)
        ticks += ReadCounter(gEnergy.Window[i]) + ReadCounter(gEnergy.Window[i] + 8u);
    gEnergy.Ticks = ticks;
    gEnergy.At = Now();
    if (beforeAt == 0u || gEnergy.At <= beforeAt)
        return APPLE_POWER_BUDGET_NONE;
    ns = AppleCpuFreqTicksTo100ns(gEnergy.At - beforeAt, gTicksPerSecond) * 100u;
    return ApplePowerBudgetEnergyToMw(beforeTicks, ticks, ns, gEnergy.PjPerTick);
}

static VOID
TakeBusy(VOID)
{
    const ULONG64 at = Now();
    ULONG i;

    for (i = 0u; i < gCpus.Cpus; i++)
        gBusy.Idle[i] = MemoryFloorIdleTicks(i, at);
    gBusy.At = at;
}

/* Who worked since TakeBusy. A window that is too short does not tell, so everybody did. */
static VOID
ReadLoad(APPLE_POWER_BUDGET_LOAD *Load)
{
    const ULONG64 at = Now();
    const ULONG64 span = at - gBusy.At;
    const BOOLEAN known = gBusy.At != 0u && at > gBusy.At &&
                          span >= gTicksPerSecond * POWER_BUDGET_MIN_WINDOW_MS / 1000u;
    BOOLEAN takes;
    BOOLEAN works;
    ULONG i;

    RtlZeroMemory(Load, sizeof(*Load));
    for (i = 0u; i < gCpus.Cpus; i++) {
        const ULONG cluster = gCpus.ClusterOfCpu(i);
        ULONG pct = 100u;

        if (cluster >= APPLE_CPUFREQ_CORE_MAX_DOMAINS)
            continue;
        if (known) {
            const ULONG64 idle = MemoryFloorIdleTicks(i, at) - gBusy.Idle[i];

            pct = idle < span ? (ULONG)((span - idle) * 100u / span) : 0u;
        }
        if (pct > Load->BusyPct[cluster])
            Load->BusyPct[cluster] = pct;
    }
    MemoryFloorGpu(&takes, &works);
    Load->GpuTakesCap = takes != FALSE;
    Load->GpuActive = works != FALSE;
}

/* -- One round ------------------------------------------------------------ */

static VOID
Publish(const APPLE_POWER_BUDGET_LOAD *Load)
{
    ULONG i;

    for (i = 0u; i < gBudget.Profile->DomainCount && i < APPLE_CPUFREQ_CORE_MAX_DOMAINS; i++) {
        const ULONG cap = ApplePowerBudgetCpuCap(&gBudget, i);

        if (gStatus.CapState[i] != cap) {
            gCpus.SetCap(i, cap);
            gStatus.CapState[i] = cap;
            gStatus.CapMhz[i] = AppleCpuFreqStateMhz(gBudget.Profile, i, cap);
        }
        if (Load != NULL)
            gStatus.BusyPct[i] = Load->BusyPct[i];
    }
    if (Load != NULL) {
        gStatus.GpuTakesCap = Load->GpuTakesCap;
        gStatus.GpuWorks = Load->GpuActive;
    }
    gStatus.GpuCapMw = ApplePowerBudgetGpuCap(&gBudget);
    MemoryFloorSetGpuPowerCap(gStatus.GpuCapMw);
    gStatus.LowPower = gBudget.LowPower;
    gStatus.SmcMw = gBudget.SmcMw;
    gStatus.PowerMw = gBudget.PowerMw;
    gStatus.Updates = gBudget.Updates;
    gStatus.StepsDown = gBudget.StepsDown;
    gStatus.StepsUp = gBudget.StepsUp;
    gStatus.BatteryPct = gBudget.AdapterBatteryPct;
    gStatus.AdapterActive = gBudget.AdapterActive;
    gStatus.AdapterTargetMw = gBudget.AdapterTargetMw;
    gStatus.SystemMw = gBudget.AdapterMw;
}

/* What the SMC says about the charger; the power is asked for only where it matters. */
static BOOLEAN
CheckAdapter(VOID)
{
    ULONG online = 0u;
    ULONG battery = 0u;
    ULONG adapterMw = 0u;
    BOOLEAN ok = ReadKey(kOnlineKey, 4u, &online) && ReadKey(kBatteryKey, 1u, &battery);

    if (ok && online != 0u && (gBudget.AdapterActive || battery <= gBudget.AdapterEngagePct))
        ok = ReadKey(kAdapterKey, 4u, &adapterMw);
    if (ok)
        gStatus.AdapterOnline = online != 0u;
    return ApplePowerBudgetAdapterCheck(&gBudget, ok != FALSE, online != 0u, battery, adapterMw);
}

static ULONG
MsUntil(ULONGLONG Due, ULONGLONG At)
{
    return Due > At ? (ULONG)((Due - At + 9999u) / 10000u) : 0u;
}

ULONG
PowerBudgetRun(PAPPLE_SMC_CLIENT Smc, BOOLEAN LowPower)
{
    const ULONGLONG at = KeQueryInterruptTime();
    const ULONG smcEpoch = Smc != NULL ? AppleSmcClientEpoch(Smc) : 0u;
    APPLE_POWER_BUDGET_LOAD load;
    BOOLEAN loaded = FALSE;
    BOOLEAN taken = FALSE;
    ULONG wait = MAXULONG;
    ULONG ms;

    if (gBudget.Profile == NULL)
        return MAXULONG;
    if (smcEpoch != gSmcEpoch) {
        gPackageKnown = PowerBudgetKeyUnknown;
        gAdapterKnown = PowerBudgetKeyUnknown;
        gPackageKey = NULL;
        gKeysDue = 0u;
        gSmcEpoch = smcEpoch;
    }
    gSmc = smcEpoch != 0u ? Smc : NULL;

    if (gStartOver || (gBudget.LowPower != false) != (LowPower != FALSE)) {
        if (gStartOver)
            ApplePowerBudgetReset(&gBudget);
        ApplePowerBudgetSetLowPower(&gBudget, LowPower != FALSE);
        gStartOver = FALSE;
        gEnergy.At = 0u;
        gBusy.At = 0u;
        gStepDue = 0u;
        gAdapterDue = 0u;
    }
    Notice(LowPower);
    if (gSmc != NULL && at >= gKeysDue &&
        (gAdapterKnown == PowerBudgetKeyUnknown ||
         (gPackageKnown == PowerBudgetKeyUnknown && gBudget.TargetMw != 0u))) {
        FindKeys();
        gKeysDue = at + POWER_BUDGET_KEY_RETRY_MS * 10000u;
    }

    if (ApplePowerBudgetLimits(&gBudget)) {
        if (at >= gStepDue) {
            const int32_t smc = gPackageKnown == PowerBudgetKeyThere ? ReadMw(gPackageKey)
                                                                     : APPLE_POWER_BUDGET_NONE;
            const int32_t energy = ReadEnergyMw();

            ReadLoad(&load);
            loaded = TRUE;
            taken = ApplePowerBudgetStep(&gBudget, smc, energy, &load) || gBusy.At == 0u;
            gStatus.EnergyMw = energy;
            gStatus.Looks++;
            gStepDue = at + APPLE_POWER_BUDGET_STEP_MS * 10000u;
        }
        wait = MsUntil(gStepDue, at);
    } else {
        gStatus.EnergyMw = APPLE_POWER_BUDGET_NONE;
    }

    if (gAdapterKnown == PowerBudgetKeyThere) {
        if (at >= gAdapterDue) {
            if (CheckAdapter()) {
                const int32_t system = ReadMw(kSystemKey);

                if (!loaded)
                    ReadLoad(&load);
                loaded = TRUE;
                taken = ApplePowerBudgetAdapterStep(&gBudget, system, &load) || taken ||
                        gBusy.At == 0u;
            }
            gAdapterDue = at + (ULONGLONG)ApplePowerBudgetAdapterIntervalMs(&gBudget) * 10000u;
        }
        ms = MsUntil(gAdapterDue, at);
        wait = ms < wait ? ms : wait;
    } else if (gAdapterKnown == PowerBudgetKeyUnknown && gSmc != NULL) {
        ms = MsUntil(gKeysDue, at);
        wait = ms < wait ? ms : wait;
    }
    if (taken)
        TakeBusy();
    Publish(loaded ? &load : NULL);
    return wait;
}

VOID
PowerBudgetPause(VOID)
{
    /* No cap goes up here: whoever pauses the readings holds the clocks down (PB-4 comes after it). */
    gStartOver = TRUE;
}

VOID
PowerBudgetSmcRestarted(VOID)
{
    InterlockedExchange(&gNoticeLost, 1);
}

VOID
PowerBudgetStatus(APPLE_CPUFREQ_POWER_BUDGET_STATUS *Status)
{
    *Status = gStatus;
}

VOID
PowerBudgetStart(const APPLE_CPUFREQ_SOC_PROFILE *Profile, const uint32_t *Ceiling, ULONG TargetMw,
                 const POWER_BUDGET_CPUS *Cpus)
{
    const APPLE_CPUFREQ_ENERGY_DESC *energy = Profile->Energy;
    ULONG i;

    gCpus = *Cpus;
    if (gCpus.Cpus > POWER_BUDGET_MAX_CPUS)
        gCpus.Cpus = POWER_BUDGET_MAX_CPUS;
    gTicksPerSecond = TicksPerSecond();
    ApplePowerBudgetInit(&gBudget, Profile, Ceiling, TargetMw);
    gStatus.Version = APPLE_CPUFREQ_POWER_BUDGET_STATUS_VERSION;
    gStatus.TargetMw = TargetMw;
    gStatus.EnergyMw = APPLE_POWER_BUDGET_NONE;
    for (i = 0u; i < Profile->DomainCount && i < APPLE_CPUFREQ_CORE_MAX_DOMAINS; i++) {
        gStatus.CapState[i] = Profile->Domains[i].MaxState;
        gStatus.CapMhz[i] = AppleCpuFreqStateMhz(Profile, i, Profile->Domains[i].MaxState);
    }
    if (energy == NULL || energy->PjPerTick == 0u || energy->Pa[0] == 0u || TargetMw == 0u)
        return;
    /* All of them or none: a part of the CPUs would read as a low power. */
    for (i = 0u; i < APPLE_CPUFREQ_ENERGY_WINDOWS && energy->Pa[i] != 0u; i++) {
        PHYSICAL_ADDRESS pa;

        pa.QuadPart = (LONGLONG)energy->Pa[i];
        gEnergy.Window[i] = (volatile PUCHAR)MmMapIoSpaceEx(pa, 0x10u, PAGE_READONLY | PAGE_NOCACHE);
        if (gEnergy.Window[i] == NULL) {
            while (i-- > 0u) {
                MmUnmapIoSpace((PVOID)gEnergy.Window[i], 0x10u);
                gEnergy.Window[i] = NULL;
            }
            return;
        }
    }
    gEnergy.Count = i;
    gEnergy.PjPerTick = energy->PjPerTick;
    gStatus.Counters = i;
}
