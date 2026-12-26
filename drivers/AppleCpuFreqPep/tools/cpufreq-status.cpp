/* SPDX-License-Identifier: MIT */
/* Query \\.\AuroraCpuFreq live cluster clocks, idle states, and SMC thermal telemetry. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <stdio.h>
#include "AppleCpuFreqPepIoctl.h"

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
    CloseHandle(h);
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
        static const char *const kWho[] = {
            "SMC steps (PMP limit not switched on, or not usable in the ADT)",
            "SMC steps (die cool, or no fresh effort from the PMP)",
            "PMP", "PMP, and the SMC steps at the target",
        };
        printf("  Die held by: %s; effort", st.FastDieState < 4 ? kWho[st.FastDieState] : "?");
        for (ULONG i = 0; i < st.Domains && i < 4; i++)
            printf(" %lu", (st.FastDieEffort >> (i * 8)) & 0xFF);
        printf(" of 255, target=%.1fC samples=%lu published=%lu lost=%lu failed=%lu backups=%lu\n",
               st.FastDieTargetDeciC / 10.0, st.FastDieSamples, st.FastDiePublications,
               st.FastDieLosses, st.FastDieFailures, st.FastDieBackups);
    }
    return 0;
}
