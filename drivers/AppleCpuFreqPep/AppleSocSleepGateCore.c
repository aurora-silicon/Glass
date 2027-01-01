/* SPDX-License-Identifier: MIT */
/*
 * The PEP's half of the SoC sleep gate. Failure-mode numbers are include/AppleSocSleepGate.h's.
 * No lock and no pageable state (6): everything is an atomic on the gate, plus AURASTBY calls.
 */

#include "AppleSocSleepGateCore.h"

#include <string.h>

static uint32_t
Load32(volatile uint32_t *p)
{
    return __atomic_load_n(p, __ATOMIC_SEQ_CST);
}

static void
Store32(volatile uint32_t *p, uint32_t v)
{
    __atomic_store_n(p, v, __ATOMIC_SEQ_CST);
}

static void
Inc32(volatile uint32_t *p)
{
    (void)__atomic_add_fetch(p, 1u, __ATOMIC_RELAXED);
}

static int
Cas32(volatile uint32_t *p, uint32_t expected, uint32_t desired)
{
    return __atomic_compare_exchange_n(p, &expected, desired, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

void
AppleSocSleepGateInit(APPLE_SOC_SLEEP_GATE *Gate, uint64_t AdtPresent)
{
    memset(Gate, 0, sizeof(*Gate));
    Gate->Version = APPLE_SOC_SLEEP_GATE_VERSION;
    Gate->Size = (uint32_t)sizeof(*Gate);
    Gate->Required = AppleSocSleepGateRequired(AdtPresent);
}

static int
GateOk(APPLE_SOC_SLEEP_GATE *Gate)
{
    return AppleSocSleepGateDecide(Gate->Required, APPLE_SOC_GATE_LOAD64(&Gate->Down),
                                   (int)Load32(&Gate->EpochActive), (int)Load32(&Gate->GenerationValid),
                                   0) == APPLE_SOC_SLEEP_ALLOW;
}

/*
 * 5: Seq is read before the votes, and a vote changes the votes before Seq, so a vote this round did
 * not see shows as a different Seq after op 4. Then the votes are read again: if a role is up now,
 * op 5 follows before this returns, while this CPU still runs (no whole freeze).
 */
void
AppleSocSleepGateEvaluateWith(APPLE_SOC_SLEEP_GATE *Gate, APPLE_SOC_GATE_HVC Hvc, void *Context)
{
    unsigned round;

    for (round = 0; round < APPLE_SOC_GATE_EVALUATE_ROUNDS; round++) {
        uint64_t seq = APPLE_SOC_GATE_LOAD64(&Gate->Seq);
        enum apple_soc_sleep_action act = AppleSocSleepGateDecide(
            Gate->Required, APPLE_SOC_GATE_LOAD64(&Gate->Down), (int)Load32(&Gate->EpochActive),
            (int)Load32(&Gate->GenerationValid), (int)Load32(&Gate->Sent));
        uint64_t ret;
        int revoked = 0;

        if (act == APPLE_SOC_SLEEP_KEEP)
            return;
        if (act == APPLE_SOC_SLEEP_REVOKE) {
            if (Cas32(&Gate->Sent, 1u, 0u)) {
                (void)Hvc(Context, APPLE_SOC_GATE_OP_SOC_REVOKE);
                Inc32(&Gate->Revokes);
            }
            continue;
        }
        if (!Cas32(&Gate->Sent, 0u, 1u))
            continue;
        ret = Hvc(Context, APPLE_SOC_GATE_OP_SOC_ALLOW);
        __atomic_store_n(&Gate->LastAllowRet, ret, __ATOMIC_RELAXED);
        if (ret != 1u) {
            /* 8 */
            Store32(&Gate->Sent, 0u);
            Inc32(&Gate->Refusals);
            return;
        }
        Inc32(&Gate->Allows);
        for (;;) {
            uint64_t now = APPLE_SOC_GATE_LOAD64(&Gate->Seq);

            if (now == seq)
                return;
            Inc32(&Gate->Rechecks);
            seq = now;
            if (!GateOk(Gate)) {
                /* Ours went out after the vote: take it back ourselves, whatever Sent says now. */
                (void)Hvc(Context, APPLE_SOC_GATE_OP_SOC_REVOKE);
                Store32(&Gate->Sent, 0u);
                Inc32(&Gate->Revokes);
                revoked = 1;
                break;
            }
            /* Still every role down: ours stands, even if another round cleared Sent meanwhile. */
            Store32(&Gate->Sent, 1u);
        }
        if (!revoked)
            return;
    }
    /* Out of rounds: leave nothing allowed. */
    (void)Hvc(Context, APPLE_SOC_GATE_OP_SOC_REVOKE);
    Store32(&Gate->Sent, 0u);
    Inc32(&Gate->Revokes);
}

void
AppleSocSleepGateRevokeWith(APPLE_SOC_SLEEP_GATE *Gate, APPLE_SOC_GATE_HVC Hvc, void *Context)
{
    (void)Hvc(Context, APPLE_SOC_GATE_OP_SOC_REVOKE);
    Inc32(&Gate->DriverRevokes);
}

uint64_t
AppleSocSleepGateGenerationWith(APPLE_SOC_SLEEP_GATE *Gate, APPLE_SOC_GATE_HVC Hvc, void *Context)
{
    uint64_t gen = Hvc(Context, APPLE_SOC_GATE_OP_SOC_GENERATION);

    Store32(&Gate->GenerationValid, (gen & APPLE_SOC_SLEEP_GEN_VALID) != 0 ? 1u : 0u);
    return gen;
}

void
AppleSocSleepGateEpochEnter(APPLE_SOC_SLEEP_GATE *Gate, APPLE_SOC_GATE_HVC Hvc, void *Context)
{
    (void)AppleSocSleepGateGenerationWith(Gate, Hvc, Context);
    (void)APPLE_SOC_GATE_AND64(&Gate->Down, 0ull);
    Store32(&Gate->EpochActive, 1u);
    (void)APPLE_SOC_GATE_INC64(&Gate->Seq);
}

void
AppleSocSleepGateEpochExit(APPLE_SOC_SLEEP_GATE *Gate)
{
    Store32(&Gate->EpochActive, 0u);
    Store32(&Gate->Sent, 0u);
    (void)APPLE_SOC_GATE_INC64(&Gate->Seq);
}

void
AppleSocSleepGateLookStart(APPLE_SOC_SLEEP_GATE *Gate, APPLE_SOC_GATE_LOOK *Look, uint64_t Now,
                           APPLE_SOC_GATE_HVC Hvc, void *Context)
{
    APPLE_SOC_GATE_STORE64(&Look->Generation, AppleSocSleepGateGenerationWith(Gate, Hvc, Context));
    APPLE_SOC_GATE_STORE64(&Look->Last, Now);
}

int
AppleSocSleepGateLookDue(APPLE_SOC_SLEEP_GATE *Gate, APPLE_SOC_GATE_LOOK *Look, uint64_t Now,
                         APPLE_SOC_GATE_HVC Hvc, void *Context)
{
    uint64_t last;

    if (!Load32(&Gate->EpochActive) || !Load32(&Gate->GenerationValid))
        return 0;
    /* 28: at once after a sleep, which only an allowance can bring. */
    if (Load32(&Gate->Sent) && AppleSocSleepGateGenerationWith(Gate, Hvc, Context) !=
                                   APPLE_SOC_GATE_LOAD64(&Look->Generation)) {
        APPLE_SOC_GATE_STORE64(&Look->Last, Now);
        return 1;
    }
    /* 27: time only. One CPU of those that see it due takes it. */
    last = APPLE_SOC_GATE_LOAD64(&Look->Last);
    if ((int64_t)(Now - last) < (int64_t)Look->Interval)
        return 0;
    return __atomic_compare_exchange_n(&Look->Last, &last, Now, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

int
AppleSocSleepGateLookRun(APPLE_SOC_SLEEP_GATE *Gate, APPLE_SOC_GATE_LOOK *Look,
                         APPLE_SOC_GATE_HVC Hvc, APPLE_SOC_GATE_WAKE_HVC Wake, void *Context,
                         uint64_t *Raw)
{
    uint64_t gen = AppleSocSleepGateGenerationWith(Gate, Hvc, Context);

    *Raw = 0;
    Inc32(&Look->Looks);
    if ((gen & APPLE_SOC_SLEEP_GEN_VALID) == 0 ||
        __atomic_exchange_n(&Look->Generation, gen, __ATOMIC_SEQ_CST) == gen)
        return 0;
    Inc32(&Look->Sleeps);
    APPLE_SOC_GATE_STORE64(&Gate->WakeRecord, Wake(Context, Raw));
    APPLE_SOC_GATE_STORE64(&Gate->WakeGeneration, gen);
    return 1;
}
