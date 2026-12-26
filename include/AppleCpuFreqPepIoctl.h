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

/* FastDieState: who holds the die temperature. */
#define APPLE_CPUFREQ_FAST_DIE_NONE    0u  /* SMC steps: not switched on, or no usable PMP limit in the ADT */
#define APPLE_CPUFREQ_FAST_DIE_WAITING 1u  /* SMC steps: the die is cool, or no fresh effort from the PMP */
#define APPLE_CPUFREQ_FAST_DIE_ACTIVE  2u  /* the PMP's effort */
#define APPLE_CPUFREQ_FAST_DIE_BACKUP  3u  /* the PMP's effort and, at the target, the SMC steps */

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
    LONG FastDieTargetDeciC;     /* From the ADT, 0 when NONE */
    ULONG FastDieSamples;        /* Answers from a running PMP */
    ULONG FastDiePublications;   /* New efforts among them, by their stamp */
    ULONG FastDieLosses;         /* Times the effort became stale or the PMP stopped */
    ULONG FastDieFailures;       /* Requests that failed or were not answered in time */
    ULONG FastDieBackups;        /* Times the die reached the target */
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
