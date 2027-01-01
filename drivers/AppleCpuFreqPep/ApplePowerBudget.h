/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * AppleCpuFreqPep's side of the power budgets (ApplePowerBudgetCore.h has the rules): the SMC's power
 * keys, the CPUs' energy counters, the load, and the SMC's notice of the mode. Everything runs on the
 * PEP's thermal thread at PASSIVE_LEVEL, so nothing here needs a lock.
 */

#include <ntddk.h>
#include "AppleCpuFreqPepIoctl.h"
#include "ApplePowerBudgetCore.h"

typedef struct _POWER_BUDGET_CPUS {
    ULONG Cpus;
    ULONG (*ClusterOfCpu)(ULONG Cpu);           /* MAXULONG: not registered */
    VOID (*SetCap)(ULONG Cluster, ULONG State); /* the highest state the budgets allow */
    BOOLEAN (*Paused)(VOID);                    /* TRUE: leave the SMC alone from now on */
} POWER_BUDGET_CPUS;

/* Once. Ceiling: Low Power Mode's highest state per cluster. TargetMw 0: no package limiter. */
VOID PowerBudgetStart(const APPLE_CPUFREQ_SOC_PROFILE *Profile, const uint32_t *Ceiling, ULONG TargetMw,
                      const POWER_BUDGET_CPUS *Cpus);

struct _APPLE_SMC_CLIENT;

/*
 * One round. Smc NULL or closed: the SMC is not open. Returns the milliseconds until the next one is due.
 * New keys are looked up when the SMC client opens a fresh session epoch.
 */
ULONG PowerBudgetRun(struct _APPLE_SMC_CLIENT *Smc, BOOLEAN LowPower);

/* The readings stop for a while (display off, sleep): the next round starts afresh. */
VOID PowerBudgetPause(VOID);

/* The SMC may have forgotten the notice: tell it again if the mode is on. Any IRQL. */
VOID PowerBudgetSmcRestarted(VOID);

/* PASSIVE_LEVEL, any thread, for a tool: may be a round old. */
VOID PowerBudgetStatus(APPLE_CPUFREQ_POWER_BUDGET_STATUS *Status);
