/* SPDX-License-Identifier: MIT */
/*
 * The memory and fabric speed floor in the kernel: the PMC's voter registers, the CPUs' busy times,
 * the timer, and the interface for the GPU's and the ANE's drivers. The policy and the rules MF-1 to
 * MF-11 are in AppleMemoryFloorCore.h.
 *
 * Services\AppleCpuFreqPep:
 *  MemFloorMode  0 off (default), 1 voters, 2 follow (AppleCpuFreqPepIoctl.h).
 *  MemFloorOnce  the same for one boot only. It is deleted, and the deletion written to the disk,
 *                before anything new is done to the registers, so a boot that hangs is not repeated.
 *  MemFloorRest  the lowest floor word while the display is on (MF-5).
 *
 * The drivers' reports and the CPUs' idle times also serve the power budgets (ApplePowerBudget.c), so
 * both work in every mode and on every SoC.
 */
#include "AppleMemoryFloor.h"
#include "AppleMemoryFloorInterface.h"
#include "AppleMemoryFloorCore.h"
#include "AppleCpuFreqCore.h"

#define MEMORY_FLOOR_WATCH_MS 64u       /* while nothing asks; never wakes a CPU for it */
#define MEMORY_FLOOR_CPU_WINDOW_MS 3u   /* a shorter look at busy times says nothing */

/* Written by its own CPU only, at any IRQL. Counted in every mode, the power budgets use it too. */
typedef struct DECLSPEC_CACHEALIGN _MEMORY_FLOOR_CPU {
    volatile LONG64 IdleTicks;
    volatile LONG64 IdleSince;
} MEMORY_FLOOR_CPU;

static MEMORY_FLOOR_CPU gCpu[APPLE_CPUFREQ_CORE_MAX_CPUS];
static const APPLE_MEMORY_FLOOR_DESC *gDesc = NULL;
static MEMORY_FLOOR_CPUS gCpus;
static HANDLE gKey = NULL;
static ULONG gMode = APPLE_MEMORY_FLOOR_MODE_OFF;
static BOOLEAN gOnce = FALSE;
static ULONG64 gTicksPerMs = 0;
static PEX_TIMER gTimer = NULL;
static PCALLBACK_OBJECT gCallback = NULL;
static ULONG gRestFloor = 0;
static volatile LONG gGpuPowerCapMw = 0;
static volatile LONG gGpuAskedForCap = 0;

/* Everything below is under the lock. */
static KSPIN_LOCK gLock;
static volatile PUCHAR gVoters = NULL;
static volatile PUCHAR gRails = NULL;
static APPLE_MEMORY_FLOOR_STATE gState;
static BOOLEAN gArmed = FALSE;          /* the new votes may be made */
static BOOLEAN gSuspended = FALSE;
static BOOLEAN gDisplayOff = FALSE;
static ULONG gVotersSet = 0;            /* the agents' bits as the last look left them */
static BOOLEAN gFresh = TRUE;           /* the word may have changed under us, and that is fine */
static ULONG gGaveUp = 0;
static ULONG gErrorsInRow = 0;
static ULONG gWord = 0;
static struct {
    BOOLEAN Attached;
    BOOLEAN Working;
    ULONG64 Since;
    ULONG64 Ticks;                      /* of all ended stretches */
} gUnit[AppleMemoryFloorUnits];
static ULONG64 gCpuSampled = 0;
static LONG64 gCpuIdleBase[APPLE_CPUFREQ_CORE_MAX_CPUS];
static ULONG gBusyPct[APPLE_MEMORY_FLOOR_CLUSTERS];
static ULONG64 gAccounted = 0;
static APPLE_CPUFREQ_MEMORY_FLOOR_STATUS gStatus;

#if !defined(MEMORY_FLOOR_HOST_TEST)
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

static ULONG
ReadVoter(ULONG Agent)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(gVoters + Agent * gDesc->AgentStride));
}

static ULONG
ReadEnable(ULONG Rail)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(gRails + gDesc->RailEnableOffset + 4u * Rail));
}

static VOID
WriteEnable(ULONG Rail, ULONG Value)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(gRails + gDesc->RailEnableOffset + 4u * Rail), Value);
}

/* MF-9. TRUE: no more tries. */
static BOOLEAN
FailedLocked(VOID)
{
    gStatus.Errors++;
    if (++gErrorsInRow < APPLE_MEMORY_FLOOR_MAX_ERRORS)
        return FALSE;
    gGaveUp = 2u;
    WRITE_REGISTER_ULONG((volatile ULONG *)(gVoters + gDesc->OwnAgent * gDesc->AgentStride),
                         AppleMemoryFloorTop(gDesc));
    return TRUE;
}

static ULONG
DescRailsCount(VOID)
{
    if (gDesc != NULL && gDesc->Rails != 0u && gDesc->Rails <= APPLE_MEMORY_FLOOR_MAX_RAILS)
        return gDesc->Rails;
    return APPLE_MEMORY_FLOOR_RAILS;
}

static ULONG
DescAgentsCount(VOID)
{
    if (gDesc != NULL && gDesc->Agents != 0u && gDesc->Agents <= APPLE_MEMORY_FLOOR_MAX_AGENTS)
        return gDesc->Agents;
    return APPLE_MEMORY_FLOOR_AGENTS;
}

static BOOLEAN
WaitVoterReadyLocked(volatile ULONG *Reg)
{
    const ULONG bit = 1u << gDesc->OwnAgent;
    const ULONG64 deadline = Now() + gTicksPerMs; /* 1000 us, matching Linux pmc.c */

    if (!gDesc->HasPending)
        return TRUE;
    while ((READ_REGISTER_ULONG(Reg + 1) & bit) != 0u) {
        if (Now() >= deadline)
            return FALSE;
#if !defined(MEMORY_FLOOR_HOST_TEST)
        __asm__ __volatile__("yield" ::: "memory");
#endif
    }
    return TRUE;
}

/*
 * MF-1, MF-2. Before Arm only what the GPU driver did by itself until now: our own agent, on the two
 * rails it votes for. After Arm honor gDesc->AgentRails (or all rails when 0) for gDesc->StaticAgents.
 */
static VOID
CheckVotersLocked(VOID)
{
    const ULONG want = gArmed ? gDesc->StaticAgents : (1u << gDesc->OwnAgent);
    const ULONG totalRails = DescRailsCount();
    const ULONG railMask = gArmed
                               ? (gDesc->AgentRails != 0u ? gDesc->AgentRails
                                                          : ((1u << totalRails) - 1u))
                               : ((1u << (ULONG)AppleMemoryFloorRails) - 1u);
    BOOLEAN lost = FALSE;
    ULONG rail;

    for (rail = 0; rail < totalRails; rail++) {
        ULONG have;

        if ((railMask & (1u << rail)) == 0u)
            continue;
        have = ReadEnable(rail);
        if ((have & want) == want)
            continue;
        lost = TRUE;
        WriteEnable(rail, have | want);
        if ((ReadEnable(rail) & want) != want && FailedLocked())
            return;
    }
    if (lost) {
        if (gVotersSet == want)
            gStatus.EnableLost++;
        gFresh = TRUE;      /* what cleared the bits may have cleared the word */
    }
    gVotersSet = want;
}

static VOID
AccountLocked(ULONG64 Ticks)
{
    ULONG rail;

    if (gAccounted != 0) {
        for (rail = 0; rail < (ULONG)AppleMemoryFloorRails; rail++)
            gStatus.StateMs[rail][(gWord >> (4u * rail)) & 7u] += Ticks - gAccounted;
    }
    gAccounted = Ticks;
}

static VOID
VoteLocked(ULONG Word)
{
    volatile ULONG *reg = (volatile ULONG *)(gVoters + gDesc->OwnAgent * gDesc->AgentStride);
    ULONG have;

    if (!WaitVoterReadyLocked(reg)) {
        (VOID)FailedLocked();
        return;
    }
    have = READ_REGISTER_ULONG(reg);

    /* MF-3 */
    if (have != gWord && !gFresh) {
        gGaveUp = 1u;
        gWord = have;
        return;
    }
    gFresh = FALSE;
    gWord = have;
    if (have == Word)
        return;
    WRITE_REGISTER_ULONG(reg, Word);
    gWord = READ_REGISTER_ULONG(reg);
    gStatus.Writes++;
    if (gWord != Word || !WaitVoterReadyLocked(reg))
        (VOID)FailedLocked();
    else
        gErrorsInRow = 0;
}

ULONG64
MemoryFloorIdleTicks(ULONG Cpu, ULONG64 Ticks)
{
    LONG64 idle;
    LONG64 since;

    if (Cpu >= APPLE_CPUFREQ_CORE_MAX_CPUS)
        return 0;
    idle = ReadNoFence64(&gCpu[Cpu].IdleTicks);
    since = ReadNoFence64(&gCpu[Cpu].IdleSince);
    if (since != 0 && (LONG64)Ticks > since)
        idle += (LONG64)Ticks - since;
    return (ULONG64)idle;
}

VOID
MemoryFloorGpu(PBOOLEAN TakesCap, PBOOLEAN Works)
{
    KIRQL irql;

    KeAcquireSpinLock(&gLock, &irql);
    *Works = gUnit[AppleMemoryFloorGpu].Working;
    KeReleaseSpinLock(&gLock, irql);
    *TakesCap = ReadNoFence(&gGpuAskedForCap) != 0;
}

VOID
MemoryFloorSetGpuPowerCap(ULONG Mw)
{
    InterlockedExchange(&gGpuPowerCapMw, (LONG)Mw);
}

static VOID
SampleCpusLocked(ULONG64 Ticks)
{
    const ULONG64 span = Ticks - gCpuSampled;
    ULONG busy[APPLE_MEMORY_FLOOR_CLUSTERS] = { 0 };
    ULONG i;

    if (gCpuSampled != 0 && span < MEMORY_FLOOR_CPU_WINDOW_MS * gTicksPerMs)
        return;
    for (i = 0; i < gCpus.Cpus; i++) {
        const ULONG cluster = gCpus.ClusterOfCpu(i);
        const LONG64 idle = (LONG64)MemoryFloorIdleTicks(i, Ticks);
        LONG64 delta;

        delta = idle - gCpuIdleBase[i];
        gCpuIdleBase[i] = idle;
        if (gCpuSampled == 0 || cluster >= APPLE_MEMORY_FLOOR_CLUSTERS)
            continue;
        if (delta < 0)
            delta = 0;
        if ((ULONG64)delta < span) {
            const ULONG pct = (ULONG)((span - (ULONG64)delta) * 100u / span);

            if (pct > busy[cluster])
                busy[cluster] = pct;
        }
    }
    gCpuSampled = Ticks;
    RtlCopyMemory(gBusyPct, busy, sizeof(gBusyPct));
}

/* One look at everything, the vote, and the next look. Rising: bits of clusters, see the core. */
static VOID
EvaluateLocked(ULONG Rising)
{
    const ULONG64 ticks = Now();
    APPLE_MEMORY_FLOOR_INPUT in;
    EXT_SET_PARAMETERS params;
    bool again = false;
    ULONG word;
    ULONG i;

    if (gVoters == NULL || gSuspended || gGaveUp != 0)
        return;
    if (!gArmed && !gUnit[AppleMemoryFloorGpu].Attached)
        return;
    CheckVotersLocked();
    if (gGaveUp != 0)
        return;
    if (gMode != APPLE_MEMORY_FLOOR_MODE_FOLLOW || !gUnit[AppleMemoryFloorGpu].Attached)
        return;     /* MF-3 */

    AccountLocked(ticks);
    if (!gArmed) {
        VoteLocked(AppleMemoryFloorTop(gDesc));
        return;
    }

    RtlZeroMemory(&in, sizeof(in));
    in.NowMs = ticks / gTicksPerMs;
    if (!gDisplayOff) {
        SampleCpusLocked(ticks);
        in.Clusters = gCpus.Clusters;
        for (i = 0; i < in.Clusters && i < APPLE_MEMORY_FLOOR_CLUSTERS; i++) {
            in.Cluster[i].Rising = (Rising & (1u << i)) != 0;
            in.Cluster[i].BusyPct = in.Cluster[i].Rising ? 100u : gBusyPct[i];
            in.Cluster[i].LevelPct = gCpus.LevelPct(i);
        }
    }
    in.LowPower = gCpus.LowPower() != FALSE;
    in.GpuActive = gUnit[AppleMemoryFloorGpu].Working != FALSE;
    in.AneActive = gUnit[AppleMemoryFloorAne].Working != FALSE;
    in.GpuStretchMs = in.GpuActive ? (ticks - gUnit[AppleMemoryFloorGpu].Since) / gTicksPerMs : 0;
    in.GpuActiveMs = (gUnit[AppleMemoryFloorGpu].Ticks +
                      (in.GpuActive ? ticks - gUnit[AppleMemoryFloorGpu].Since : 0)) / gTicksPerMs;

    gState.RestFloor = gDisplayOff ? 0u : gRestFloor;
    word = AppleMemoryFloorStep(&gState, &in, &again);
    gStatus.Samples++;
    VoteLocked(word);
    if (gGaveUp != 0)
        return;

    /* MF-6 */
    if (!again && gDisplayOff)
        return;
    ExInitializeSetTimerParameters(&params);
    params.NoWakeTolerance = again ? 10000LL * 16LL : EX_TIMER_UNLIMITED_TOLERANCE;
    (VOID)ExSetTimer(gTimer, -10000LL * (LONGLONG)(again ? APPLE_MEMORY_FLOOR_SAMPLE_MS
                                                         : MEMORY_FLOOR_WATCH_MS), 0, &params);
}

static VOID
Evaluate(ULONG Rising)
{
    KIRQL irql;

    KeAcquireSpinLock(&gLock, &irql);
    EvaluateLocked(Rising);
    KeReleaseSpinLock(&gLock, irql);
}

_Function_class_(EXT_CALLBACK)
static VOID
TimerCallback(PEX_TIMER Timer, PVOID Context)
{
    UNREFERENCED_PARAMETER(Timer);
    UNREFERENCED_PARAMETER(Context);
    Evaluate(0);
}

/* -- The interface ------------------------------------------------------- */

static bool
InterfaceAttach(APPLE_MEMORY_FLOOR_UNIT Unit)
{
    KIRQL irql;
    bool holds;

    if ((ULONG)Unit >= (ULONG)AppleMemoryFloorUnits)
        return false;
    KeAcquireSpinLock(&gLock, &irql);
    gUnit[Unit].Attached = TRUE;
    gUnit[Unit].Working = FALSE;
    gFresh = TRUE;
    EvaluateLocked(0);
    holds = gVoters != NULL && gMode == APPLE_MEMORY_FLOOR_MODE_FOLLOW && gGaveUp == 0;
    KeReleaseSpinLock(&gLock, irql);
    return holds;
}

static void
InterfaceReport(APPLE_MEMORY_FLOOR_UNIT Unit, bool Working)
{
    BOOLEAN changed = FALSE;
    KIRQL irql;

    if ((ULONG)Unit >= (ULONG)AppleMemoryFloorUnits)
        return;
    KeAcquireSpinLock(&gLock, &irql);
    if ((gUnit[Unit].Working != FALSE) != Working) {
        const ULONG64 ticks = Now();

        changed = TRUE;
        if (Working)
            gUnit[Unit].Since = ticks;
        else
            gUnit[Unit].Ticks += ticks - gUnit[Unit].Since;
        gUnit[Unit].Working = Working ? TRUE : FALSE;
        if (Unit == AppleMemoryFloorGpu)
            gStatus.GpuReports++;
        /* MF-4: up now. Down is the timer's, which runs while anything is held. */
        if (Working)
            EvaluateLocked(0);
    }
    KeReleaseSpinLock(&gLock, irql);
    if (changed && Unit == AppleMemoryFloorAne && gCpus.AneWorks != NULL)
        gCpus.AneWorks(Working ? TRUE : FALSE);
}

static uint32_t
InterfaceGpuPowerCapMw(void)
{
    if (ReadNoFence(&gGpuAskedForCap) == 0)
        InterlockedExchange(&gGpuAskedForCap, 1);
    return (uint32_t)ReadNoFence(&gGpuPowerCapMw);
}

static APPLE_MEMORY_FLOOR_INTERFACE gInterface = {
    APPLE_MEMORY_FLOOR_VERSION, sizeof(APPLE_MEMORY_FLOOR_INTERFACE), InterfaceAttach, InterfaceReport,
    InterfaceGpuPowerCapMw
};

static VOID
HelloCallback(PVOID Context, PVOID Argument1, PVOID Argument2)
{
    UNREFERENCED_PARAMETER(Context);
    if (Argument1 == APPLE_MEMORY_FLOOR_HELLO && Argument2 != NULL)
        *(APPLE_MEMORY_FLOOR_INTERFACE **)Argument2 = &gInterface;
}

static BOOLEAN
Publish(VOID)
{
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING name;

    RtlInitUnicodeString(&name, APPLE_MEMORY_FLOOR_CALLBACK_NAME);
    InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_PERMANENT | OBJ_KERNEL_HANDLE,
                               NULL, NULL);
    return NT_SUCCESS(ExCreateCallback(&gCallback, &oa, TRUE, TRUE)) &&
           ExRegisterCallback(gCallback, HelloCallback, NULL) != NULL;
}

/* -- The PEP's side ------------------------------------------------------ */

static BOOLEAN
ReadSetting(PCWSTR Name, PULONG Value)
{
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    PKEY_VALUE_PARTIAL_INFORMATION kv = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
    UNICODE_STRING name;
    ULONG got = 0;

    RtlInitUnicodeString(&name, Name);
    if (gKey == NULL ||
        !NT_SUCCESS(ZwQueryValueKey(gKey, &name, KeyValuePartialInformation, kv, sizeof(buf), &got)) ||
        kv->Type != REG_DWORD || kv->DataLength != sizeof(ULONG))
        return FALSE;
    *Value = *(const ULONG UNALIGNED *)kv->Data;
    return TRUE;
}

VOID
MemoryFloorStart(const struct _APPLE_MEMORY_FLOOR_DESC *Desc, const MEMORY_FLOOR_CPUS *Cpus, HANDLE Key)
{
    PHYSICAL_ADDRESS voters;
    PHYSICAL_ADDRESS rails;
    ULONG rest = 0;
    ULONG rail;
    BOOLEAN published;

    KeInitializeSpinLock(&gLock);
    gStatus.Version = APPLE_CPUFREQ_MEMORY_FLOOR_STATUS_VERSION;
    gKey = Key;
    gCpus = *Cpus;
    if (gCpus.Cpus > APPLE_CPUFREQ_CORE_MAX_CPUS)
        gCpus.Cpus = APPLE_CPUFREQ_CORE_MAX_CPUS;
    published = Publish();      /* in every mode: the power budgets need the reports */
    if (Desc == NULL || Desc->VotersPa == 0u || Desc->RailsPa == 0u ||
        Desc->VotersBytes == 0u || Desc->RailsBytes == 0u || Desc->AgentStride == 0u)
        return;
    if (ReadSetting(L"MemFloorOnce", &gMode))
        gOnce = TRUE;
    else
        (VOID)ReadSetting(L"MemFloorMode", &gMode);
    if (gMode != APPLE_MEMORY_FLOOR_MODE_VOTERS && gMode != APPLE_MEMORY_FLOOR_MODE_FOLLOW) {
        gMode = APPLE_MEMORY_FLOOR_MODE_OFF;
        return;
    }
    (VOID)ReadSetting(L"MemFloorRest", &rest);

    gDesc = Desc;
    gTicksPerMs = TicksPerSecond() / 1000u;
    gRestFloor = AppleMemoryFloorClamp(Desc, rest);
    AppleMemoryFloorInit(&gState, Desc, gRestFloor);
    gTimer = ExAllocateTimer(TimerCallback, NULL, EX_TIMER_NO_WAKE);
    voters.QuadPart = (LONGLONG)Desc->VotersPa;
    rails.QuadPart = (LONGLONG)Desc->RailsPa;
    gRails = (volatile PUCHAR)MmMapIoSpaceEx(rails, Desc->RailsBytes, PAGE_READWRITE | PAGE_NOCACHE);
    gVoters = (volatile PUCHAR)MmMapIoSpaceEx(voters, Desc->VotersBytes, PAGE_READWRITE | PAGE_NOCACHE);
    if (gTicksPerMs == 0 || gTimer == NULL || gRails == NULL || gVoters == NULL) {
        gVoters = NULL;
        gMode = APPLE_MEMORY_FLOOR_MODE_OFF;
        return;
    }
    for (rail = 0; rail < APPLE_MEMORY_FLOOR_RAILS && rail < DescRailsCount(); rail++)
        gStatus.EnableAtBoot[rail] = ReadEnable(rail);
    if (gMode == APPLE_MEMORY_FLOOR_MODE_FOLLOW && !published)
        gMode = APPLE_MEMORY_FLOOR_MODE_VOTERS;
}

BOOLEAN
MemoryFloorArm(VOID)
{
    KIRQL irql;

    if (gVoters == NULL)
        return TRUE;
    if (gOnce) {
        UNICODE_STRING name;
        NTSTATUS status;

        RtlInitUnicodeString(&name, L"MemFloorOnce");
        status = ZwDeleteValueKey(gKey, &name);
        if (!NT_SUCCESS(status) && status != STATUS_OBJECT_NAME_NOT_FOUND)
            return FALSE;
        if (!NT_SUCCESS(ZwFlushKey(gKey)))
            return FALSE;
    }
    KeAcquireSpinLock(&gLock, &irql);
    gArmed = TRUE;
    EvaluateLocked(0);
    KeReleaseSpinLock(&gLock, irql);
    return TRUE;
}

VOID
MemoryFloorIdleEnter(ULONG Cpu)
{
    if (Cpu < APPLE_CPUFREQ_CORE_MAX_CPUS)
        WriteNoFence64(&gCpu[Cpu].IdleSince, (LONG64)Now());
}

VOID
MemoryFloorIdleExit(ULONG Cpu)
{
    if (Cpu < APPLE_CPUFREQ_CORE_MAX_CPUS) {
        const LONG64 since = ReadNoFence64(&gCpu[Cpu].IdleSince);

        WriteNoFence64(&gCpu[Cpu].IdleSince, 0);
        if (since != 0)
            WriteNoFence64(&gCpu[Cpu].IdleTicks,
                           ReadNoFence64(&gCpu[Cpu].IdleTicks) + (LONG64)Now() - since);
    }
}

VOID
MemoryFloorRising(ULONG Cluster)
{
    if (gVoters != NULL && gMode == APPLE_MEMORY_FLOOR_MODE_FOLLOW && Cluster < 32u)
        Evaluate(1u << Cluster);
}

VOID
MemoryFloorDisplay(BOOLEAN Off)
{
    KIRQL irql;

    if (gVoters == NULL)
        return;
    KeAcquireSpinLock(&gLock, &irql);
    if (gDisplayOff != Off) {
        gDisplayOff = Off;
        gCpuSampled = 0;
        RtlZeroMemory(gBusyPct, sizeof(gBusyPct));
        EvaluateLocked(0);
    }
    KeReleaseSpinLock(&gLock, irql);
}

VOID
MemoryFloorSuspend(BOOLEAN Suspend)
{
    KIRQL irql;

    if (gVoters == NULL)
        return;
    KeAcquireSpinLock(&gLock, &irql);
    if (Suspend) {
        /* Writing the image is work nobody reports: at full speed. */
        if (gMode == APPLE_MEMORY_FLOOR_MODE_FOLLOW && gGaveUp == 0 && !gSuspended &&
            gUnit[AppleMemoryFloorGpu].Attached) {
            AccountLocked(Now());
            VoteLocked(AppleMemoryFloorTop(gDesc));
        }
        gSuspended = TRUE;
        (VOID)ExCancelTimer(gTimer, NULL);
    } else {
        /* MF-1: the registers are those of a new boot, or nothing slept at all. */
        gSuspended = FALSE;
        gDisplayOff = FALSE;
        gFresh = TRUE;
        gCpuSampled = 0;
        gAccounted = 0;
        EvaluateLocked(0);
    }
    KeReleaseSpinLock(&gLock, irql);
}

VOID
MemoryFloorWake(VOID)
{
    KIRQL irql;

    if (gVoters == NULL)
        return;
    KeAcquireSpinLock(&gLock, &irql);
    if (!gSuspended && gGaveUp == 0) {
        /* A deep SoC sleep may have cleared static voter enables and floor words. */
        gFresh = TRUE;
        gCpuSampled = 0;
        gAccounted = 0;
        EvaluateLocked(0);
    }
    KeReleaseSpinLock(&gLock, irql);
}

VOID
MemoryFloorStatus(APPLE_CPUFREQ_MEMORY_FLOOR_STATUS *Status)
{
    KIRQL irql;
    ULONG i;

    KeAcquireSpinLock(&gLock, &irql);
    if (gVoters != NULL && !gSuspended) {
        const ULONG agents = DescAgentsCount();
        const ULONG rails = DescRailsCount();

        gStatus.Mode = gMode;
        gStatus.Attached = (gUnit[0].Attached ? 1u : 0u) | (gUnit[1].Attached ? 2u : 0u);
        gStatus.GaveUp = gGaveUp;
        gStatus.Following = gMode == APPLE_MEMORY_FLOOR_MODE_FOLLOW && gArmed && gGaveUp == 0 &&
                            gUnit[AppleMemoryFloorGpu].Attached;
        gStatus.RestFloor = gRestFloor;
        gStatus.Reasons = gState.Reasons;
        gStatus.GpuPermille = gState.GpuPermille;
        for (i = 0; i < APPLE_MEMORY_FLOOR_AGENTS && i < agents; i++) {
            gStatus.Floor[i] = ReadVoter(i);
            gStatus.Counted[i] = READ_REGISTER_ULONG((volatile ULONG *)(gRails + 4u * i));
        }
        for (i = 0; i < APPLE_MEMORY_FLOOR_RAILS && i < rails; i++)
            gStatus.Enable[i] = ReadEnable(i);
        if (gStatus.Following)
            AccountLocked(Now());
    }
    gStatus.Word = gWord;
    *Status = gStatus;
    if (gTicksPerMs != 0) {
        for (i = 0; i < 2u * 8u; i++)
            Status->StateMs[i / 8u][i % 8u] /= gTicksPerMs;
    }
    KeReleaseSpinLock(&gLock, irql);
}
