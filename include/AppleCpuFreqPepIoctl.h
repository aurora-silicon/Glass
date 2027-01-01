/* SPDX-License-Identifier: MIT */
/*
 * Public IOCTL interface for \\.\AuroraCpuFreq (unified AppleCpuFreqPep.sys).
 */
#pragma once

#define APPLE_CPUFREQ_DEVICE_TYPE          0x8a31u
#define IOCTL_APPLE_CPUFREQ_PEP_STATUS \
    CTL_CODE(APPLE_CPUFREQ_DEVICE_TYPE, 0x800u, METHOD_BUFFERED, FILE_READ_ACCESS)

#define APPLE_CPUFREQ_PEP_STATUS_VERSION   4u
#define APPLE_CPUFREQ_MAX_DOMAINS          8u

typedef struct _APPLE_CPUFREQ_DOMAIN_STATUS {
    ULONG MinimumState;
    ULONG MaximumState;
    ULONG ThermalMaxState;
    ULONG Members;
    ULONG CurrentState;      /* Hardware-granted CUR_PS or CLUSTER_PSTATE */
    ULONG DesiredState;      /* Last commanded P-state in CLUSTER_PSTATE +0x20 */
    ULONG CurrentMhz;
    ULONG MaxMhz;
    ULONG LastStatus;
    ULONGLONG Requests;
    ULONGLONG Failures;
} APPLE_CPUFREQ_DOMAIN_STATUS;

/* FastDieState: the PMP's limit. The SMC steps are in force in every state. */
#define APPLE_CPUFREQ_FAST_DIE_NONE     0u /* turned off, or not usable in the ADT */
#define APPLE_CPUFREQ_FAST_DIE_WAITING  1u /* not asked (the die is cool), or no answer */
#define APPLE_CPUFREQ_FAST_DIE_NO_LIMIT 2u /* the PMP answers and asks for no limit */
#define APPLE_CPUFREQ_FAST_DIE_LIMITING 3u /* the PMP holds a ceiling, or one is on its way up */

typedef struct _APPLE_CPUFREQ_PEP_STATUS {
    ULONG Version;               /* APPLE_CPUFREQ_PEP_STATUS_VERSION (4) */
    ULONG ChipId;                /* e.g. 0x6031 (M3 Max), 0x8142 (M5) */
    ULONG Domains;               /* Active cluster count (<= APPLE_CPUFREQ_MAX_DOMAINS) */
    ULONG RegisteredProcessors;  /* Logical processors registered with PoFx */
    ULONG RegistrationStatus;
    ULONG ThermalLevel;          /* 0=Normal, 1=Warm, 2=Hot, 3=Critical */
    LONG DieDeciC;               /* e.g. 562 = 56.2 C */
    LONG SkinDeciC;              /* 0 when chassis does not use skin sensors */
    ULONG SmcPolls;
    ULONG SmcConnected;
    ULONG ThermalThrottleEvents;
    ULONG IdleStatesAdvertised;  /* 1 (C1 WFI) or 2 (C1 WFI + C2 Deep WFI) */
    ULONGLONG IdleExecutes;      /* Total PEP_NOTIFY_PPM_IDLE_EXECUTE calls */
    ULONGLONG DeepIdleExecutes;  /* Total C2 Deep WFI executions */
    ULONGLONG Notifications[64];
    APPLE_CPUFREQ_DOMAIN_STATUS Domain[APPLE_CPUFREQ_MAX_DOMAINS];
    /* Version 4. A caller with the version 3 size gets the fields above only. */
    ULONG FastDieState;          /* APPLE_CPUFREQ_FAST_DIE_* */
    ULONG FastDieEffort;         /* One byte per domain, domain 0 lowest: 0 no limit .. 255 lowest */
    ULONG FastDieSamples;        /* Answers from a running PMP */
    ULONG FastDiePublications;   /* New efforts among them, by their stamp */
    ULONG FastDieLosses;         /* Efforts dropped because the PMP stopped or got stuck */
    ULONG FastDieFailures;       /* Requests that failed or were not answered in time */
} APPLE_CPUFREQ_PEP_STATUS;

/* The memory and fabric speed floor (AppleMemoryFloorCore.h). Mode 0: this part is off. */
#define IOCTL_APPLE_CPUFREQ_MEMORY_FLOOR_STATUS \
    CTL_CODE(APPLE_CPUFREQ_DEVICE_TYPE, 0x801u, METHOD_BUFFERED, FILE_READ_ACCESS)
#define APPLE_CPUFREQ_MEMORY_FLOOR_STATUS_VERSION 1u

/* MemFloorMode in Services\AppleCpuFreqPep. */
#define APPLE_MEMORY_FLOOR_MODE_OFF    0u
#define APPLE_MEMORY_FLOOR_MODE_VOTERS 1u    /* let the PMP's, CLPC's and AP's votes count */
#define APPLE_MEMORY_FLOOR_MODE_FOLLOW 2u    /* and hold the floor by demand */

typedef struct _APPLE_CPUFREQ_MEMORY_FLOOR_STATUS {
    ULONG Version;
    ULONG Mode;
    ULONG Attached;              /* One bit per unit: 1 GPU, 2 ANE */
    ULONG Following;             /* The floor moves with demand */
    ULONG GaveUp;                /* 0, or 1: someone else wrote the word, 2: writes did not stick */
    ULONG RestFloor;
    ULONG Word;                  /* Last voted: 4 bits per rail (DCS, fabric) */
    ULONG Reasons;               /* 1 CPU, 2 GPU, 4 ANE, 8 held after the last demand */
    ULONG Floor[4];              /* Live, per agent: PMP, CLPC, GFX, AP */
    ULONG Counted[4];            /* What the PMC counts of it */
    ULONG Enable[3];             /* Live, per rail: one bit per agent */
    ULONG EnableAtBoot[3];
    ULONG EnableLost;            /* Times the bits were gone */
    ULONG Errors;
    ULONG Samples;
    ULONG Writes;
    ULONG GpuReports;
    ULONG GpuPermille;
    ULONGLONG StateMs[2][8];     /* Time per rail and state */
} APPLE_CPUFREQ_MEMORY_FLOOR_STATUS;

/* The power budgets (ApplePowerBudgetCore.h): Low Power Mode and a charger that is too weak. */
#define IOCTL_APPLE_CPUFREQ_POWER_BUDGET_STATUS \
    CTL_CODE(APPLE_CPUFREQ_DEVICE_TYPE, 0x802u, METHOD_BUFFERED, FILE_READ_ACCESS)
#define APPLE_CPUFREQ_POWER_BUDGET_STATUS_VERSION 2u

/* AdapterKeys */
#define APPLE_POWER_BUDGET_KEYS_UNKNOWN 0u   /* the SMC was not asked yet, or did not answer */
#define APPLE_POWER_BUDGET_KEYS_THERE   1u
#define APPLE_POWER_BUDGET_KEYS_MISSING 2u

/* Switches: what asks for Low Power Mode now. */
#define APPLE_LOW_POWER_SWITCH_BATTERY_SAVER 1  /* the energy saver as Windows before 11 24H2 reports it */
#define APPLE_LOW_POWER_SWITCH_ENERGY_SAVER  2
#define APPLE_LOW_POWER_SWITCH_PLAN          4  /* a power plan of the power saver kind */
#define APPLE_LOW_POWER_SWITCH_MODE          8  /* the effective power mode */
#define APPLE_LOW_POWER_MODE_UNKNOWN 0xffffffffu

typedef struct _APPLE_CPUFREQ_POWER_BUDGET_STATUS {
    ULONG Version;
    ULONG LowPower;
    ULONG TargetMw;              /* 0: this machine has no package target */
    UCHAR PackageKey[4];         /* the SMC key of the SoC's power, 0: none */
    LONG SmcMw;                  /* -1 in these three: no reading */
    LONG EnergyMw;               /* the CPUs' energy counters over the last look */
    LONG PowerMw;                /* what the last step was decided on */
    ULONG Counters;              /* energy counter windows in use */
    ULONG Looks;
    ULONG Updates;               /* looks with a new reading */
    ULONG StepsDown;
    ULONG StepsUp;
    ULONG BusyPct[APPLE_CPUFREQ_MAX_DOMAINS];
    ULONG CapState[APPLE_CPUFREQ_MAX_DOMAINS];
    ULONG CapMhz[APPLE_CPUFREQ_MAX_DOMAINS];
    ULONG GpuTakesCap;
    ULONG GpuWorks;
    ULONG GpuCapMw;              /* 0: none */
    ULONG Notices;               /* times the SMC took the mode */
    ULONG NoticeOn;              /* what it was told last */
    LONG NoticeStatus;           /* NTSTATUS of the last try */
    ULONG AdapterKeys;           /* APPLE_POWER_BUDGET_KEYS_* */
    ULONG AdapterOnline;
    ULONG BatteryPct;            /* 255: not known */
    ULONG AdapterActive;
    ULONG AdapterTargetMw;
    LONG SystemMw;               /* the whole machine, -1: no reading */
    ULONG AneFloorMhz;           /* the CPU clock floor while the ANE works, 0: none on this SoC */
    ULONG AneFloorActive;
    ULONG AneReports;
    ULONG Switches;              /* APPLE_LOW_POWER_SWITCH_* */
    ULONG PowerMode;             /* PO_EFFECTIVE_POWER_MODE, or APPLE_LOW_POWER_MODE_UNKNOWN */
} APPLE_CPUFREQ_POWER_BUDGET_STATUS;
