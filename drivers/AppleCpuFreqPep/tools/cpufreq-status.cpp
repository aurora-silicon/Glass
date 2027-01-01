/* SPDX-License-Identifier: MIT */
/* Query \\.\AuroraCpuFreq live cluster clocks, idle states, and SMC thermal telemetry. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <stdio.h>
#include "AppleCpuFreqPepIoctl.h"

static void MemoryFloor(HANDLE h)
{
    static const char *const kMode[] = { "off", "voters", "follow" };
    static const char *const kGaveUp[] = { "no", "someone else wrote the word", "writes did not stick" };
    static const char *const kAgent[] = { "PMP", "CLPC", "GFX", "AP" };
    static const char *const kRail[] = { "DCS", "fabric" };
    APPLE_CPUFREQ_MEMORY_FLOOR_STATUS m = {};
    DWORD br = 0;

    /* An older driver does not know the request. */
    if (!DeviceIoControl(h, IOCTL_APPLE_CPUFREQ_MEMORY_FLOOR_STATUS, NULL, 0, &m, sizeof(m), &br, NULL) ||
        br < sizeof(m))
        return;
    printf("  Memory floor: %s, following=%lu attached=0x%lx gaveUp=%s rest=0x%02lx word=0x%02lx reasons=0x%lx\n",
           m.Mode < 3 ? kMode[m.Mode] : "?", m.Following, m.Attached, m.GaveUp < 3 ? kGaveUp[m.GaveUp] : "?",
           m.RestFloor, m.Word, m.Reasons);
    if (m.Mode == APPLE_MEMORY_FLOOR_MODE_OFF)
        return;
    printf("    votes/counted:");
    for (int i = 0; i < 4; i++)
        printf(" %s 0x%03lx/0x%03lx", kAgent[i], m.Floor[i], m.Counted[i]);
    printf("; enables %lx %lx %lx (at start %lx %lx %lx) lost=%lu\n", m.Enable[0], m.Enable[1], m.Enable[2],
           m.EnableAtBoot[0], m.EnableAtBoot[1], m.EnableAtBoot[2], m.EnableLost);
    printf("    samples=%lu writes=%lu errors=%lu gpuReports=%lu gpuBusy=%lu/1000\n", m.Samples, m.Writes,
           m.Errors, m.GpuReports, m.GpuPermille);
    for (int r = 0; r < 2; r++) {
        printf("    %s ms per state:", kRail[r]);
        for (int i = 0; i < 8; i++)
            printf(" %llu", (unsigned long long)m.StateMs[r][i]);
        printf("\n");
    }
}

static void PowerBudget(HANDLE h, ULONG domains)
{
    static const char *const kKeys[] = { "not known yet", "there", "missing" };
    static const char *const kModes[] = {
        "battery saver", "best power efficiency or energy saver", "balanced", "better performance", "best performance",
    };
    APPLE_CPUFREQ_POWER_BUDGET_STATUS b = {};
    DWORD br = 0;

    /* An older driver does not know the request. */
    if (!DeviceIoControl(h, IOCTL_APPLE_CPUFREQ_POWER_BUDGET_STATUS, NULL, 0, &b, sizeof(b), &br, NULL) ||
        br < sizeof(b))
        return;
    printf("  Low Power: %s target=%lu mW key=%.4s smc=%ld energy=%ld used=%ld mW counters=%lu looks=%lu readings=%lu "
           "down=%lu up=%lu\n",
           b.LowPower ? "on" : "off", b.TargetMw, b.PackageKey[0] ? (const char *)b.PackageKey : "none", (long)b.SmcMw,
           (long)b.EnergyMw, (long)b.PowerMw, b.Counters, b.Looks, b.Updates, b.StepsDown, b.StepsUp);
    printf("    switches on:%s%s%s%s%s; power mode: %s\n", b.Switches ? "" : " none",
           b.Switches & APPLE_LOW_POWER_SWITCH_BATTERY_SAVER ? " battery-saver" : "",
           b.Switches & APPLE_LOW_POWER_SWITCH_ENERGY_SAVER ? " energy-saver" : "",
           b.Switches & APPLE_LOW_POWER_SWITCH_PLAN ? " power-plan" : "",
           b.Switches & APPLE_LOW_POWER_SWITCH_MODE ? " power-mode" : "",
           b.PowerMode < 5 ? kModes[b.PowerMode] : "not reported");
    printf("    limits:");
    for (ULONG i = 0; i < domains && i < 8; i++)
        printf(" domain%lu=P%lu(%lu MHz, busy %lu%%)", i, b.CapState[i], b.CapMhz[i], b.BusyPct[i]);
    printf(" gpu=%lu mW (follows=%lu works=%lu)\n", b.GpuCapMw, b.GpuTakesCap, b.GpuWorks);
    printf("    SMC notice: %s sent=%lu last=0x%08lx\n", b.NoticeOn ? "low power" : "automatic", b.Notices,
           (unsigned long)b.NoticeStatus);
    printf("    charger: keys %s online=%lu battery=%lu%% limiting=%lu target=%lu mW machine=%ld mW\n",
           b.AdapterKeys < 3 ? kKeys[b.AdapterKeys] : "?", b.AdapterOnline, b.BatteryPct, b.AdapterActive,
           b.AdapterTargetMw, (long)b.SystemMw);
    printf("    Neural Engine floor: %lu MHz active=%lu reports=%lu\n", b.AneFloorMhz, b.AneFloorActive, b.AneReports);
}

int main(void) {
    HANDLE h = CreateFileA("\\\\.\\AuroraCpuFreq", GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        printf("AuroraCpuFreq open failed: err=%lu\n", GetLastError());
        return 1;
    }
    APPLE_CPUFREQ_PEP_STATUS st = {};
    DWORD br = 0;
    if (!DeviceIoControl(h, IOCTL_APPLE_CPUFREQ_PEP_STATUS, NULL, 0, &st, sizeof(st), &br, NULL)) {
        printf("AuroraCpuFreq ioctl failed: err=%lu\n", GetLastError());
        CloseHandle(h);
        return 2;
    }
    printf("PEP v%lu chip=0x%04lx domains=%lu regCpus=%lu regSt=0x%08lx smc=%lu(polls=%lu) "
           "thermalLvl=%lu throttles=%lu die=%.1fC skin=%.1fC idleStates=%lu idleExec=%llu deepExec=%llu\n",
           st.Version, st.ChipId, st.Domains, st.RegisteredProcessors, st.RegistrationStatus,
           st.SmcConnected, st.SmcPolls, st.ThermalLevel, st.ThermalThrottleEvents,
           st.DieDeciC / 10.0, st.SkinDeciC / 10.0,
           st.IdleStatesAdvertised,
           (unsigned long long)st.IdleExecutes,
           (unsigned long long)st.DeepIdleExecutes);
    for (ULONG i = 0; i < st.Domains && i < APPLE_CPUFREQ_MAX_DOMAINS; i++) {
        const auto &d = st.Domain[i];
        printf("  Domain %lu (%lu cores): cur=P%lu (%lu MHz) des=P%lu max=P%lu (%lu MHz) "
               "thermCap=P%lu req=%llu fail=%llu\n",
               i, d.Members, d.CurrentState, d.CurrentMhz, d.DesiredState,
               d.MaximumState, d.MaxMhz, d.ThermalMaxState,
               (unsigned long long)d.Requests, (unsigned long long)d.Failures);
    }
    if (br >= sizeof(st)) {
        static const char *const kState[] = {
            "off, or not usable in the ADT", "not asked, or no answer", "no limit asked for", "limiting",
        };
        printf("  PMP die limit: %s; effort", st.FastDieState < 4 ? kState[st.FastDieState] : "?");
        for (ULONG i = 0; i < st.Domains && i < 4; i++)
            printf(" %lu", (st.FastDieEffort >> (i * 8)) & 0xFF);
        printf(" of 255, samples=%lu published=%lu lost=%lu failed=%lu\n",
               st.FastDieSamples, st.FastDiePublications, st.FastDieLosses, st.FastDieFailures);
    }
    MemoryFloor(h);
    PowerBudget(h, st.Domains);
    CloseHandle(h);
    return 0;
}
