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
