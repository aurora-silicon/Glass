/* SPDX-License-Identifier: MIT */
#pragma once

/* AppleCpuFreqPep's side of the memory speed floor (AppleMemoryFloorCore.h has the rules). */

#include <ntddk.h>
#include "AppleCpuFreqPepIoctl.h"

/* How the PEP answers for its clusters. Busy times are generic timer ticks. */
typedef struct _MEMORY_FLOOR_CPUS {
    ULONG Clusters;
    ULONG Cpus;
    ULONG (*ClusterOfCpu)(ULONG Cpu);           /* MAXULONG: not registered */
    ULONG (*LevelPct)(ULONG Cluster);
    BOOLEAN (*LowPower)(VOID);
    VOID (*AneWorks)(BOOLEAN Working);          /* <= DISPATCH_LEVEL */
} MEMORY_FLOOR_CPUS;

struct _APPLE_MEMORY_FLOOR_DESC;

/* PASSIVE_LEVEL, once. Key: the service key, kept open. */
VOID MemoryFloorStart(const struct _APPLE_MEMORY_FLOOR_DESC *Desc, const MEMORY_FLOOR_CPUS *Cpus,
                      HANDLE Key);
/* PASSIVE_LEVEL, from the PEP's thread. FALSE: the registry cannot be written to the disk yet, call again. */
BOOLEAN MemoryFloorArm(VOID);

/* Any IRQL, from the CPU that goes idle and comes back. */
VOID MemoryFloorIdleEnter(ULONG Cpu);
VOID MemoryFloorIdleExit(ULONG Cpu);
/* Generic timer ticks this CPU was idle since the boot, up to Now. */
ULONG64 MemoryFloorIdleTicks(ULONG Cpu, ULONG64 Now);

/* The GPU's side of the power budgets: does its driver follow a cap, does it work now. */
VOID MemoryFloorGpu(PBOOLEAN TakesCap, PBOOLEAN Works);
VOID MemoryFloorSetGpuPowerCap(ULONG Mw);       /* 0: none */

/* <= DISPATCH_LEVEL. */
VOID MemoryFloorRising(ULONG Cluster);          /* Windows raised this cluster's clock */
VOID MemoryFloorDisplay(BOOLEAN Off);
VOID MemoryFloorSuspend(BOOLEAN Suspend);       /* S4: no register access in between */
VOID MemoryFloorWake(VOID);                     /* deep SoC sleep wake: re-apply enables & vote */
VOID MemoryFloorStatus(APPLE_CPUFREQ_MEMORY_FLOOR_STATUS *Status);
