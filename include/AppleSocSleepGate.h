/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * The SoC sleep gate: how Glass drivers tell AppleCpuFreqPep that their hardware is stopped, so the
 * PEP may tell Aura (AURASTBY op 4, SOC_ALLOW) that the SoC may sleep during Modern Standby.
 *
 * Aura sleeps the SoC only from a whole freeze (every vCPU idle) inside a standby epoch, and only
 * while the guest allows it. A SoC sleep cuts power to every coprocessor and controller; a driver
 * that still runs its hardware then loses it under its feet (ANS: lost writes).
 *
 * Failure modes, each answered below by the number:
 *
 *  1. ALLOW while a device runs. The PEP sends op 4 only when every required role voted "down",
 *     and a driver votes down only after its hardware stopped.
 *  2. A driver that never votes (not converted yet, not loaded, failed to start). Its role stays
 *     "up", so the gate stays shut. Nothing is inferred from silence.
 *  3. The required set shrinks with who showed up. It does not: it is every role whose node the
 *     ADT has (AppleSocSleepGateRequired), whether a driver attached or not. No ANS in the ADT means
 *     the probe is broken, so nothing is required and nothing is allowed.
 *  4. A stale "down" from a driver that went away (update, rollback, removal). Detach clears the
 *     bit; the PEP also clears every vote at the start of each standby epoch and asks the attached
 *     drivers to say again what is stopped (APPLE_SOC_SLEEP_GATE_QUERY).
 *  5. A driver restarts while the PEP is sending op 4. The driver clears its bit, then sends op 5
 *     itself (Revoke), then asks the PEP to look again. The PEP reads Seq before it decides and
 *     again after op 4; if a vote moved, it decides again, which sends op 5. Until then the PEP's
 *     own thread runs, so no whole freeze and no sleep can happen in between.
 *  6. Votes from any IRQL (StorPort stop/restart may run at DIRQL). Votes are atomic operations on
 *     one nonpaged word; Evaluate, Revoke and Generation take no lock, touch no pageable memory,
 *     registry or file, and end in at most two HVCs.
 *  7. An Aura without the SoC sleep (no op 6 answer, bit 63 clear). The PEP never sends op 4.
 *  8. Aura refuses op 4 (no standby epoch, cannot commit). The PEP counts it as not sent and tries
 *     again on the next vote or epoch.
 *  9. No PEP, or no Aura. No gate is published, so drivers have nobody to vote to, and a vote
 *     makes no HVC: Revoke and Generation are the PEP's functions, published only when Aura
 *     answered. A driver's only own HVC is the question in 30, once as it starts.
 * 10. A driver cannot tell whether its device lost power. It keeps the Generation word from its
 *     down vote; AppleSocSleepGateUp compares it with the one after the revoke and says "cold"
 *     when they differ or either is not valid.
 * 11. The standby epoch ends (EXIT). Aura drops the allowance itself; the PEP forgets it sent one.
 * 12. Evaluate runs while the boot disk is stopped. See 6: counters only, written out later at
 *     PASSIVE_LEVEL by the PEP.
 * 20. Hibernation. The image keeps every driver's kept generation, and the PEP's Down, Sent and
 *     EpochActive, while Aura starts again from nothing. Aura's word carries a tag of its boot, so
 *     a kept generation from before the image never equals one after it: cold. The image may also
 *     hold an epoch, if the display went off after the PEP ended the last one for the hibernation.
 *     Aura has none then and nothing would send LOOK (26), so the PEP ends it as it resumes.
 * 21. A driver and a PEP built for different gates (version 1 had no SmcBuffer, version 2 no
 *     MtpApPower). A member binds
 *     only a gate of its own version and at least its size; otherwise it has no gate (9) and the
 *     driver runs as before. Its role then never votes, so the SoC never sleeps (2).
 * 22. The SMC owner's buffer (AURASTBY op 7). Aura sends the SMC's stop and wake on the owner's
 *     session itself, so it needs the buffer the SMC gave that session. SmcBuffer registers it
 *     (0 takes it back) and returns Aura's word; 0, or bit 63 clear, means Aura holds no buffer
 *     and refuses the SoC sleep. AppleSmcGpioCore.h has the owner's side.
 * 23. The MTP's AP power notice (AURASTBY op 8). Aura holds the MTP's mailbox, AppleMtpHid its
 *     DockChannel, so the driver asks Aura for the notice through MtpApPower and reads the answer
 *     from the word it returns, in later calls: Aura never waits in it. 0 is a refusal (no MTP of
 *     Aura's, no standby epoch, no SoC sleep in this boot), and the driver then does not vote.
 * 24. A role that must stop last. An idle MTP may not report a key, so it is told only when every
 *     other role is down: AppleSocSleepGateOthersDown. That is a look, not a lock: another role
 *     may start right after it. Nothing rests on it; op 4 still needs every vote (1), and the MTP's
 *     driver looks again while it is idle (AppleMtpSleepCore.h).
 * 25. A driver that looks at its hardware on a timer while the display is off (a button, a lid).
 *     Aura sleeps the SoC only when every guest timer is seconds away, so one short timer keeps the
 *     SoC awake for the whole standby. The PEP gives such a driver a clock that is no timer:
 *     APPLE_SOC_SLEEP_GATE_LOOK, from its own idle exits. In a standby epoch Aura ends every idle
 *     wait 25 times a second while the SoC is awake, once after a SoC sleep, and never during one.
 * 26. A driver rests on LOOK and none comes: its key or lid is never seen. It may rest only while
 *     AppleSocSleepGateLooks says so:
 *       - a PEP from before LOOK: its Size is smaller, so the driver keeps its timer;
 *       - no epoch, or an Aura that does not answer op 6: nothing bounds an idle wait there. One
 *         that answers it bounds the wait whether or not this boot may sleep the SoC;
 *       - the epoch ends while the driver rests: the PEP sends one LOOK after EpochActive is clear,
 *         and the driver looks at AppleSocSleepGateLooks again before every wait.
 *     A LOOK comes only when some CPU goes through idle. In standby one always does; if none did,
 *     the driver would be late, not deaf.
 * 27. LOOK sent when a vote or the allowance changes would feed itself: a driver that looks sends
 *     an SMC command, and every SMC command takes the SMC's vote back and gives it again. So LOOK
 *     follows time and SoC sleeps only.
 * 28. The key press that woke the SoC. Aura took the SMC's notice of it while it woke the SMC, and
 *     the key may be up again before a driver looks, so the driver would never hear of it and the
 *     Mac would go back to sleep. Aura keeps what woke the SoC (AURASTBY op 12); the PEP copies it
 *     into WakeRecord, then WakeGeneration, before the LOOK that follows a sleep. A second sleep
 *     cannot overwrite a record nobody read: the LOOK's DPC runs before its CPU idles again, and a
 *     sleep needs every CPU idle. No answer, or an Aura without the op, is a record of 0: nothing
 *     is known, and the driver goes by what its hardware says.
 * 29. LOOK callbacks may run on two CPUs at once, at DISPATCH_LEVEL: they only set events and
 *     flags.
 * 30. Whether a driver takes its role at all (AppleSocSleepShouldEnable). Its registry switch decides
 *     when it is there: 0 is off, anything else is on. Without one the driver follows Aura, which
 *     says for this boot whether it is set up to sleep the SoC in Modern Standby. So a Mac whose
 *     Aura sleeps the SoC needs no setting, and on every other one the driver runs as before.
 * 31. An Aura from before that bit, or something else that answers the HVC. Bit 5 of the
 *     capabilities is new, and "not supported" (all ones) is no capability word: off.
 *
 * The protocol, all at PASSIVE_LEVEL except the vote helpers:
 *  - The PEP creates \Callback\AppleSocSleepGate, registers on it, and notifies
 *    (APPLE_SOC_SLEEP_GATE_ANNOUNCE, gate) once it is ready.
 *  - A driver opens the same object (Create = TRUE, as it may come first), registers on it, then
 *    notifies (APPLE_SOC_SLEEP_GATE_HELLO, &gatePointer); the PEP fills the pointer in.
 *  - At each epoch start the PEP notifies (APPLE_SOC_SLEEP_GATE_QUERY, gate); a driver whose
 *    hardware is stopped votes down again from its callback.
 *  - During an epoch it notifies (APPLE_SOC_SLEEP_GATE_LOOK, gate) a few times a second while the
 *    SoC is awake, at once after a SoC sleep, and once after the epoch (25 to 29). DISPATCH_LEVEL.
 *  - The gate is a static of the PEP, which never unloads, so the pointer stays valid.
 *  - A driver that unloads votes up (if down) and unregisters.
 */

#include <stddef.h>
#include <stdint.h>

#define APPLE_SOC_SLEEP_GATE_CALLBACK_NAME L"\\Callback\\AppleSocSleepGate"
#define APPLE_SOC_SLEEP_GATE_VERSION       3u

/*
 * Aura HV capability query (AURAFBCT op 3, matching aura/src/hv/windows/hv.h).
 * Drivers can query HV_AURA_CAP_STANDBY_SLEEP (BIT(5)) via the helpers below
 * instead of requiring per-driver SocSleep=1 registry keys, while preserving
 * explicit SocSleep registry overrides (1 = force on, 0 = kill-switch).
 */
#define APPLE_SOC_SLEEP_AURAFBCT_MAGIC      UINT64_C(0x4155524146424354) /* "AURAFBCT" */
#define APPLE_SOC_SLEEP_AURAFBCT_QUERY_CAPS UINT64_C(3)
#define APPLE_SOC_SLEEP_AURA_CAP_VALID      (UINT64_C(1) << 63)
#define APPLE_SOC_SLEEP_AURA_CAP_RESERVED   UINT64_C(0x7FFFFFFF00000000)
#define APPLE_SOC_SLEEP_AURA_CAP_STANDBY_SLEEP (UINT64_C(1) << 5)
#ifndef HV_AURA_CAP_STANDBY_SLEEP
#define HV_AURA_CAP_STANDBY_SLEEP           (1ULL << 5)
#endif

/* Argument1 of ExNotifyCallback; Argument2 is the gate (ANNOUNCE, QUERY, LOOK) or APPLE_SOC_SLEEP_GATE ** (HELLO). */
#define APPLE_SOC_SLEEP_GATE_ANNOUNCE ((void *)(uintptr_t)0x47415445u) /* "GATE" */
#define APPLE_SOC_SLEEP_GATE_HELLO    ((void *)(uintptr_t)0x48454c4fu) /* "HELO" */
#define APPLE_SOC_SLEEP_GATE_QUERY    ((void *)(uintptr_t)0x51554552u) /* "QUER" */
#define APPLE_SOC_SLEEP_GATE_LOOK     ((void *)(uintptr_t)0x4c4f4f4bu) /* "LOOK" */

/*
 * Roles: the coprocessors Aura's SoC sleep needs stopped or handed over by their owner, by the
 * ADT node name under /arm-io* (/arm-io, /arm-io0, /arm-io1) that Aura's hv_soc_sleep.c resolves
 * too. PMP is Aura's own, so it has no role here.
 *
 * Ordinals 0..8 (ANS..GPU) are frozen for v3 ABI compatibility with already-built drivers;
 * dcpext2 and dcpext3 (Pro/Max/Ultra external display ports) append at 9 and 10.
 */
enum apple_soc_sleep_role {
    APPLE_SOC_ROLE_ANS = 0,  /* "ans":     AppleNvme */
    APPLE_SOC_ROLE_MTP,      /* "mtp":     AppleMtpHid */
    APPLE_SOC_ROLE_AOP,      /* "aop":     AppleAopAudio */
    APPLE_SOC_ROLE_SMC,      /* "smc":     AppleSmcGpio */
    APPLE_SOC_ROLE_SEP,      /* "sep":     the SEP owner */
    APPLE_SOC_ROLE_DCP,      /* "dcp":     AppleDcp */
    APPLE_SOC_ROLE_DCPEXT0,  /* "dcpext0": external display owner (port 0) */
    APPLE_SOC_ROLE_DCPEXT1,  /* "dcpext1": external display owner (port 1) */
    APPLE_SOC_ROLE_GPU,      /* "gfx-asc": AppleAgxWddm (ordinal 8 frozen for v3 ABI) */
    APPLE_SOC_ROLE_DCPEXT2,  /* "dcpext2": external display owner (port 2, Pro/Max/Ultra) */
    APPLE_SOC_ROLE_DCPEXT3,  /* "dcpext3": external display owner (port 3, Max/Ultra) */
    APPLE_SOC_ROLE_COUNT,
};

#if defined(__cplusplus)
static_assert(APPLE_SOC_ROLE_COUNT <= 32, "role bitmask must fit in 32-bit telemetry and 64-bit gate words");
static_assert(APPLE_SOC_ROLE_GPU == 8, "APPLE_SOC_ROLE_GPU ordinal must stay 8 for v3 ABI");
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(APPLE_SOC_ROLE_COUNT <= 32, "role bitmask must fit in 32-bit telemetry and 64-bit gate words");
_Static_assert(APPLE_SOC_ROLE_GPU == 8, "APPLE_SOC_ROLE_GPU ordinal must stay 8 for v3 ABI");
#else
typedef char apple_soc_role_count_fits_check[(APPLE_SOC_ROLE_COUNT <= 32) ? 1 : -1];
typedef char apple_soc_role_gpu_abi_check[(APPLE_SOC_ROLE_GPU == 8) ? 1 : -1];
#endif

#define APPLE_SOC_ROLE_BIT(r) (1ull << (unsigned)(r))
#define APPLE_SOC_ROLE_ALL    (APPLE_SOC_ROLE_BIT(APPLE_SOC_ROLE_COUNT) - 1ull)

/* The ADT node of each role, under /arm-io*; same order as the enum. */
#define APPLE_SOC_ROLE_ADT_NAMES                                                   \
    { "ans", "mtp", "aop", "smc", "sep", "dcp", "dcpext0", "dcpext1", "gfx-asc",   \
      "dcpext2", "dcpext3" }

/* Map external display port index 0..3 to its sleep-gate role (or APPLE_SOC_ROLE_COUNT). */
static inline enum apple_soc_sleep_role
AppleSocSleepRoleForDcpExt(uint32_t PortIndex)
{
    switch (PortIndex) {
    case 0u:
        return APPLE_SOC_ROLE_DCPEXT0;
    case 1u:
        return APPLE_SOC_ROLE_DCPEXT1;
    case 2u:
        return APPLE_SOC_ROLE_DCPEXT2;
    case 3u:
        return APPLE_SOC_ROLE_DCPEXT3;
    default:
        return APPLE_SOC_ROLE_COUNT;
    }
}

/*
 * Validate an AURAFBCT op 3 capability word. Rejects 0 (no Aura) and negative
 * SMCCC error codes such as UINT64_MAX (-1) where bit 63 and reserved bits
 * [62:32] are set.
 */
static inline int
AppleSocSleepAuraCapsValid(uint64_t AuraCaps)
{
    return (AuraCaps & APPLE_SOC_SLEEP_AURA_CAP_VALID) != 0ull &&
           (AuraCaps & APPLE_SOC_SLEEP_AURA_CAP_RESERVED) == 0ull;
}

/* Nonzero when AuraCaps advertises HV_AURA_CAP_STANDBY_SLEEP (BIT(5)). */
static inline int
AppleSocSleepAuraCapsHaveStandbySleep(uint64_t AuraCaps)
{
    return AppleSocSleepAuraCapsValid(AuraCaps) &&
           (AuraCaps & APPLE_SOC_SLEEP_AURA_CAP_STANDBY_SLEEP) != 0ull;
}

/*
 * Resolve whether a driver should join the SoC sleep gate:
 *  - If an explicit registry override (e.g. SocSleep / GpuSocSleep / DcpSocSleep)
 *    is present, its value wins (nonzero forces enable; 0 forces disable).
 *  - Otherwise, follow Aura's HV_AURA_CAP_STANDBY_SLEEP (BIT(5)) capability.
 */
static inline int
AppleSocSleepShouldEnable(int RegOverridePresent, uint32_t RegOverrideValue, uint64_t AuraCaps)
{
    if (RegOverridePresent != 0)
        return RegOverrideValue != 0u ? 1 : 0;
    return AppleSocSleepAuraCapsHaveStandbySleep(AuraCaps);
}

/* Query Aura's capability bitmask directly via AURAFBCT op 3 (0 on non-ARM64 host builds). */
static inline uint64_t
AppleSocSleepQueryAuraCaps(void)
{
#if defined(_M_ARM64) && defined(__clang__)
    register uint64_t x0 __asm__("x0") = APPLE_SOC_SLEEP_AURAFBCT_MAGIC;
    register uint64_t x1 __asm__("x1") = APPLE_SOC_SLEEP_AURAFBCT_QUERY_CAPS;
    __asm__ __volatile__("hvc #0" : "+r"(x0), "+r"(x1) : : "x2", "x3", "memory");
    return x0;
#else
    return 0ull;
#endif
}

/* Convenience wrapper for kernel drivers: query Aura directly for HV_AURA_CAP_STANDBY_SLEEP. */
static inline int
AppleSocSleepAuraStandbySleepSupported(void)
{
    return AppleSocSleepAuraCapsHaveStandbySleep(AppleSocSleepQueryAuraCaps());
}

/*
 * AURASTBY op 6 (SOC_GENERATION): bit 63 valid; the rest changes with every SoC sleep and with
 * every boot (Aura tags the word with the boot, 20). Compare it for equality only.
 */
#define APPLE_SOC_SLEEP_GEN_VALID (1ull << 63)

/*
 * 28: AURASTBY op 12, what woke the SoC from its last sleep, as Aura read it from the SMC. Without
 * VALID the rest means nothing; with UNREAD the SMC gave no answer.
 */
#define APPLE_SOC_SLEEP_WAKE_VALID  (1ull << 63)
#define APPLE_SOC_SLEEP_WAKE_BUTTON (1ull << 32) /* the power button */
#define APPLE_SOC_SLEEP_WAKE_LID    (1ull << 33)
#define APPLE_SOC_SLEEP_WAKE_OTHER  (1ull << 34) /* something else the SMC watches */
#define APPLE_SOC_SLEEP_WAKE_UNREAD (1ull << 35)

typedef struct apple_soc_sleep_gate APPLE_SOC_SLEEP_GATE;

struct apple_soc_sleep_gate {
    uint32_t Version;            /* APPLE_SOC_SLEEP_GATE_VERSION */
    uint32_t Size;               /* sizeof(APPLE_SOC_SLEEP_GATE) */
    volatile uint64_t Down;      /* 1, 4: a bit per role whose hardware is stopped */
    volatile uint64_t Seq;       /* 5: grows on every vote */
    /* 5, 6: the PEP looks again; any IRQL. */
    void (*Evaluate)(APPLE_SOC_SLEEP_GATE *Gate);
    /* 5, 9: op 5, no SoC sleep from now on until the PEP allows again; any IRQL. */
    void (*Revoke)(APPLE_SOC_SLEEP_GATE *Gate);
    /* 10: the op 6 word; any IRQL. */
    uint64_t (*Generation)(APPLE_SOC_SLEEP_GATE *Gate);
    /* 22: op 7, the SMC owner's buffer (0: none); returns Aura's word. Any IRQL. */
    uint64_t (*SmcBuffer)(APPLE_SOC_SLEEP_GATE *Gate, uint64_t Pa);
    /* 23: op 8, the MTP's AP power notice (0 status, 1 idle, 2 on); returns Aura's word. Any IRQL. */
    uint64_t (*MtpApPower)(APPLE_SOC_SLEEP_GATE *Gate, uint64_t Want);
    /* The PEP's own state below; drivers do not touch it. */
    uint64_t Required;           /* 3 */
    volatile uint32_t EpochActive;
    volatile uint32_t GenerationValid;
    volatile uint32_t Sent;      /* the PEP believes Aura holds its op 4 */
    volatile uint32_t Allows;    /* op 4 accepted */
    volatile uint32_t Refusals;  /* 8 */
    volatile uint32_t Revokes;   /* op 5 by the PEP */
    volatile uint32_t DriverRevokes;
    volatile uint32_t Rechecks;  /* 5 */
    volatile uint64_t LastAllowRet;
    /* 25 to 29, at the end: a PEP without them has a smaller Size, and drivers built with them still
     * bind its gate (APPLE_SOC_SLEEP_GATE_BASE_SIZE). */
    volatile uint64_t WakeRecord;     /* op 12 after the last SoC sleep; 0: nothing is known */
    volatile uint64_t WakeGeneration; /* the op 6 word WakeRecord belongs to; written after it */
};

#define APPLE_SOC_SLEEP_GATE_BASE_SIZE ((uint32_t)offsetof(APPLE_SOC_SLEEP_GATE, WakeRecord))

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#define APPLE_SOC_GATE_OR64(p, v)  ((uint64_t)_InterlockedOr64((volatile __int64 *)(p), (__int64)(v)))
#define APPLE_SOC_GATE_AND64(p, v) ((uint64_t)_InterlockedAnd64((volatile __int64 *)(p), (__int64)(v)))
#define APPLE_SOC_GATE_INC64(p)    ((uint64_t)_InterlockedIncrement64((volatile __int64 *)(p)))
#define APPLE_SOC_GATE_LOAD64(p)   ((uint64_t)_InterlockedOr64((volatile __int64 *)(p), 0))
#define APPLE_SOC_GATE_STORE64(p, v) ((void)_InterlockedExchange64((volatile __int64 *)(p), (__int64)(v)))
/* Sets *p to v if it is null; returns what *p was. */
#define APPLE_SOC_GATE_CASPTR(p, v) \
    _InterlockedCompareExchangePointer((void *volatile *)(p), (void *)(v), (void *)0)
#else
#define APPLE_SOC_GATE_OR64(p, v)  __atomic_fetch_or((p), (uint64_t)(v), __ATOMIC_SEQ_CST)
#define APPLE_SOC_GATE_AND64(p, v) __atomic_fetch_and((p), (uint64_t)(v), __ATOMIC_SEQ_CST)
#define APPLE_SOC_GATE_INC64(p)    __atomic_add_fetch((p), 1ull, __ATOMIC_SEQ_CST)
#define APPLE_SOC_GATE_LOAD64(p)   __atomic_load_n((p), __ATOMIC_SEQ_CST)
#define APPLE_SOC_GATE_STORE64(p, v) __atomic_store_n((p), (uint64_t)(v), __ATOMIC_SEQ_CST)
static inline void *
AppleSocGateCasPtr(void *volatile *p, void *v)
{
    void *expected = 0;

    __atomic_compare_exchange_n(p, &expected, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}
#define APPLE_SOC_GATE_CASPTR(p, v) AppleSocGateCasPtr((void *volatile *)(p), (void *)(v))
#endif

/* 3: every role the ADT has; nothing when it has no ANS (the probe is broken). */
static inline uint64_t
AppleSocSleepGateRequired(uint64_t AdtPresent)
{
    if ((AdtPresent & APPLE_SOC_ROLE_BIT(APPLE_SOC_ROLE_ANS)) == 0)
        return 0;
    return AdtPresent & APPLE_SOC_ROLE_ALL;
}

/* 1, 7, 11: the PEP's decision. */
enum apple_soc_sleep_action {
    APPLE_SOC_SLEEP_KEEP = 0,
    APPLE_SOC_SLEEP_ALLOW,
    APPLE_SOC_SLEEP_REVOKE,
};

static inline enum apple_soc_sleep_action
AppleSocSleepGateDecide(uint64_t Required, uint64_t Down, int EpochActive, int GenerationValid, int Sent)
{
    int ok = EpochActive && GenerationValid && Required != 0 && (Down & Required) == Required;

    if (ok && !Sent)
        return APPLE_SOC_SLEEP_ALLOW;
    if (!ok && Sent)
        return APPLE_SOC_SLEEP_REVOKE;
    return APPLE_SOC_SLEEP_KEEP;
}

/*
 * 24: whether every required role but this one is down, in an epoch whose Aura can sleep the SoC:
 * this role's vote is the only one missing. Any IRQL.
 */
static inline int
AppleSocSleepGateOthersDown(APPLE_SOC_SLEEP_GATE *Gate, enum apple_soc_sleep_role Role)
{
    uint64_t bit;

    if (Gate == 0 || (unsigned)Role >= APPLE_SOC_ROLE_COUNT)
        return 0;
    bit = APPLE_SOC_ROLE_BIT(Role);
    if ((Gate->Required & bit) == 0 || !Gate->EpochActive || !Gate->GenerationValid)
        return 0;
    return ((APPLE_SOC_GATE_LOAD64(&Gate->Down) | bit) & Gate->Required) == Gate->Required;
}

/*
 * 26: whether LOOK comes from now on, so a driver may wait for it without a timer. Look again
 * before every wait. Any IRQL.
 */
static inline int
AppleSocSleepGateLooks(const APPLE_SOC_SLEEP_GATE *Gate)
{
    return Gate != 0 && Gate->Size >= sizeof(APPLE_SOC_SLEEP_GATE) && Gate->EpochActive != 0 &&
           Gate->GenerationValid != 0;
}

/*
 * 28: what woke the SoC, once for each sleep: the record if its generation is not *Seen, else 0.
 * Any IRQL; one reader at a time.
 */
static inline uint64_t
AppleSocSleepGateWake(APPLE_SOC_SLEEP_GATE *Gate, uint64_t *Seen)
{
    uint64_t gen, record;

    if (Gate == 0 || Gate->Size < sizeof(APPLE_SOC_SLEEP_GATE))
        return 0;
    gen = APPLE_SOC_GATE_LOAD64(&Gate->WakeGeneration);
    if (gen == *Seen)
        return 0;
    *Seen = gen;
    record = APPLE_SOC_GATE_LOAD64(&Gate->WakeRecord);
    return (record & APPLE_SOC_SLEEP_WAKE_VALID) != 0 ? record : 0;
}

/*
 * 1, 10: call after the role's hardware stopped (no DMA, no interrupt, coprocessor halted or handed
 * over). Returns the generation to keep for AppleSocSleepGateUp. Any IRQL.
 */
static inline uint64_t
AppleSocSleepGateDown(APPLE_SOC_SLEEP_GATE *Gate, enum apple_soc_sleep_role Role)
{
    uint64_t gen;

    if (Gate == 0 || (unsigned)Role >= APPLE_SOC_ROLE_COUNT)
        return 0;
    gen = Gate->Generation(Gate);
    APPLE_SOC_GATE_OR64(&Gate->Down, APPLE_SOC_ROLE_BIT(Role));
    APPLE_SOC_GATE_INC64(&Gate->Seq);
    Gate->Evaluate(Gate);
    return gen;
}

/*
 * 5, 10: call first on the way back, before anything touches the role's hardware. Returns nonzero
 * when the SoC slept since the down vote (or that cannot be told): restart the device cold.
 * Any IRQL.
 */
static inline int
AppleSocSleepGateUp(APPLE_SOC_SLEEP_GATE *Gate, enum apple_soc_sleep_role Role, uint64_t DownGeneration)
{
    uint64_t now;

    if (Gate == 0 || (unsigned)Role >= APPLE_SOC_ROLE_COUNT)
        return 1;
    APPLE_SOC_GATE_AND64(&Gate->Down, ~APPLE_SOC_ROLE_BIT(Role));
    APPLE_SOC_GATE_INC64(&Gate->Seq);
    Gate->Revoke(Gate);
    Gate->Evaluate(Gate);
    now = Gate->Generation(Gate);
    if ((now & APPLE_SOC_SLEEP_GEN_VALID) == 0 || (DownGeneration & APPLE_SOC_SLEEP_GEN_VALID) == 0)
        return 1;
    return now != DownGeneration;
}

/*
 * A member: one driver's role, as that driver keeps it. The owner (the driver's own stop and start
 * paths) and the gate's QUERY or ANNOUNCE callback both vote for it, on different cores, so every
 * driver needs the same care; this is it, once.
 *
 * Failure modes, continuing the numbers above:
 *
 * 13. The callback re-votes down while the owner starts the device on another core, so a down vote
 *     outlives the stop. State grows by one on every owner transition (odd: stopped). A callback
 *     vote is checked against State afterwards; a changed State means look again, and the last
 *     word after too many rounds is a clear. Until the clear lands, the callback's own thread
 *     runs, so no whole freeze and no sleep can happen in between (as in 5).
 * 14. The generation kept is not the one from before this stop's first vote: a sleep in between
 *     would then read as warm. Only the owner writes Gen, read once in Stopped, before State says
 *     stopped; a callback never refreshes it. (A vote that landed while Stopped still ran would
 *     be harmless too: the owner's own thread runs, so no sleep then.)
 * 15. No gate yet when the device stops (the PEP published later) or an Aura without op 6: there
 *     is no generation to keep. Then this stop never votes, even once the gate comes; the gate
 *     stays shut until the device's next stop.
 * 16. "Cold" without a sleep. A device that never voted in this stop cannot have slept: Starting
 *     says warm then, without asking. A driver's cold path may harm a device that kept running.
 * 17. Two owners for one role, or a stop and a start at once: undefined. One member per role and
 *     driver instance; Stopped and Starting are called one at a time by the owner.
 * 18. A callback spinning on a State that keeps moving: at most APPLE_SOC_MEMBER_ROUNDS rounds.
 * 19. A driver that goes away while stopped: Leave clears its vote as Starting would.
 *
 * Stopped, Starting and Leave run at any IRQL (atomics and the gate's functions only); Bind and
 * Query at PASSIVE_LEVEL from the gate's callback, or wherever the driver keeps its gate pointer.
 */
#define APPLE_SOC_MEMBER_ROUNDS 8u

typedef struct apple_soc_sleep_member {
    APPLE_SOC_SLEEP_GATE *volatile Gate; /* set once, never cleared: the PEP never unloads */
    uint32_t Role;
    uint32_t Reserved;
    volatile uint64_t State; /* 13: odd while the hardware is stopped */
    volatile uint64_t Gen;   /* 14, 15: op 6 word read before this stop's votes; 0 = no vote */
} APPLE_SOC_SLEEP_MEMBER;

/* The test seam: runs between a callback's look at State and its vote. */
#ifndef APPLE_SOC_MEMBER_RACE
#define APPLE_SOC_MEMBER_RACE(m) ((void)0)
#endif

static inline void
AppleSocSleepMemberInit(APPLE_SOC_SLEEP_MEMBER *Member, enum apple_soc_sleep_role Role)
{
    Member->Gate = 0;
    Member->Role = (uint32_t)Role;
    Member->Reserved = 0;
    Member->State = 0;
    Member->Gen = 0;
}

/* Clears the vote; only a vote that was there costs an op 5. 13, 19. */
static inline void
AppleSocSleepMemberClear(APPLE_SOC_SLEEP_GATE *Gate, uint64_t Bit)
{
    if ((APPLE_SOC_GATE_AND64(&Gate->Down, ~Bit) & Bit) == 0)
        return;
    APPLE_SOC_GATE_INC64(&Gate->Seq);
    Gate->Revoke(Gate);
    Gate->Evaluate(Gate);
}

/*
 * 13, 18: say again what the owner's State says. The QUERY and ANNOUNCE callbacks, and the owner's
 * Stopped. Votes only for a stop that kept a generation (15).
 */
static inline void
AppleSocSleepMemberSync(APPLE_SOC_SLEEP_MEMBER *Member)
{
    APPLE_SOC_SLEEP_GATE *gate = Member->Gate;
    uint64_t bit, s;
    unsigned round;

    if (gate == 0 || Member->Role >= APPLE_SOC_ROLE_COUNT)
        return;
    bit = APPLE_SOC_ROLE_BIT(Member->Role);
    for (round = 0; round < APPLE_SOC_MEMBER_ROUNDS; round++) {
        s = APPLE_SOC_GATE_LOAD64(&Member->State);
        APPLE_SOC_MEMBER_RACE(Member);
        if ((s & 1u) != 0 && APPLE_SOC_GATE_LOAD64(&Member->Gen) != 0) {
            APPLE_SOC_GATE_OR64(&gate->Down, bit);
            APPLE_SOC_GATE_INC64(&gate->Seq);
            gate->Evaluate(gate);
        } else {
            AppleSocSleepMemberClear(gate, bit);
        }
        if (APPLE_SOC_GATE_LOAD64(&Member->State) == s)
            return;
    }
    AppleSocSleepMemberClear(gate, bit);
}

/*
 * The gate's callback (ANNOUNCE, QUERY), or the driver once HELLO filled its pointer in: binds the
 * gate the first time (a gate of another version never), then votes as the owner's State says.
 * PASSIVE_LEVEL.
 */
static inline void
AppleSocSleepMemberQuery(APPLE_SOC_SLEEP_MEMBER *Member, APPLE_SOC_SLEEP_GATE *Gate)
{
    if (Gate != 0 && Gate->Version == APPLE_SOC_SLEEP_GATE_VERSION &&
        Gate->Size >= APPLE_SOC_SLEEP_GATE_BASE_SIZE)
        (void)APPLE_SOC_GATE_CASPTR(&Member->Gate, Gate);
    AppleSocSleepMemberSync(Member);
}

/*
 * 1, 14, 15: the owner, after its hardware stopped (no DMA, no interrupt, coprocessor halted or
 * handed over). Keeps the generation, then says stopped, then votes. Any IRQL.
 */
static inline void
AppleSocSleepMemberStopped(APPLE_SOC_SLEEP_MEMBER *Member)
{
    APPLE_SOC_SLEEP_GATE *gate = Member->Gate;
    uint64_t gen = 0;

    if ((APPLE_SOC_GATE_LOAD64(&Member->State) & 1u) != 0)
        return; /* 17 */
    if (gate != 0 && Member->Role < APPLE_SOC_ROLE_COUNT) {
        gen = gate->Generation(gate);
        if ((gen & APPLE_SOC_SLEEP_GEN_VALID) == 0)
            gen = 0;
    }
    APPLE_SOC_GATE_STORE64(&Member->Gen, gen);
    APPLE_SOC_GATE_INC64(&Member->State);
    AppleSocSleepMemberSync(Member);
}

/*
 * 5, 10, 13, 16: the owner, first on the way back, before anything touches the hardware. Returns
 * nonzero when the SoC slept since the stop: restart the device cold. Any IRQL.
 */
static inline int
AppleSocSleepMemberStarting(APPLE_SOC_SLEEP_MEMBER *Member)
{
    APPLE_SOC_SLEEP_GATE *gate = Member->Gate;
    uint64_t gen;

    if ((APPLE_SOC_GATE_LOAD64(&Member->State) & 1u) == 0)
        return 0; /* 17 */
    gen = APPLE_SOC_GATE_LOAD64(&Member->Gen);
    APPLE_SOC_GATE_INC64(&Member->State);
    if (gen == 0 || gate == 0 || Member->Role >= APPLE_SOC_ROLE_COUNT)
        return 0; /* 15, 16: this stop never voted */
    return AppleSocSleepGateUp(gate, (enum apple_soc_sleep_role)Member->Role, gen);
}

/* 19: the driver goes away. Any IRQL. */
static inline void
AppleSocSleepMemberLeave(APPLE_SOC_SLEEP_MEMBER *Member)
{
    (void)AppleSocSleepMemberStarting(Member);
}
