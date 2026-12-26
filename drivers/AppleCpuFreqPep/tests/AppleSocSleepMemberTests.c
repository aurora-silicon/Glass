/* SPDX-License-Identifier: MIT */
/*
 * Host tests for the gate member (include/AppleSocSleepGate.h, failure modes 13-19), written before
 * the member code. Aura is the same model as in AppleSocSleepGateCoreTests.c. The owner (a driver's
 * stop and start paths) and the gate's QUERY callback run on different CPUs in the real system;
 * here the second one runs inside hooks: APPLE_SOC_MEMBER_RACE (between the callback's look at
 * State and its vote) and Aura's op 4 (inside the PEP's decision).
 *
 * Aura sleeps only from a whole freeze: here, only in freeze(), called where no code runs. The
 * property checked at every freeze: Aura never holds an allowance while a member's hardware runs.
 * The second one: a member whose SoC slept while it was stopped is told "cold" on its start.
 */

struct apple_soc_sleep_member;
static void race(struct apple_soc_sleep_member *m);
#define APPLE_SOC_MEMBER_RACE(m) race(m)

#include "../AppleSocSleepGateCore.h"

#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(cond)                                                                \
    do {                                                                           \
        if (!(cond)) {                                                             \
            printf("FAIL %s:%d: %s\n", __func__, __LINE__, #cond);                 \
            failures++;                                                            \
        }                                                                          \
    } while (0)

struct aura {
    int epoch;
    int allowed;
    int has_generation;
    uint64_t sleeps;
    unsigned op4, op5, op6;
};

static struct aura aura;
static APPLE_SOC_SLEEP_GATE gate;
static APPLE_SOC_SLEEP_MEMBER members[APPLE_SOC_ROLE_COUNT];
/* The hardware as the owner left it: 1 while stopped. */
static int stopped[APPLE_SOC_ROLE_COUNT];
static int slept_while_stopped[APPLE_SOC_ROLE_COUNT];

/* The other CPU. */
static void (*race_fn)(APPLE_SOC_SLEEP_MEMBER *m);
static void (*op4_fn)(void);
static void (*op5_fn)(void);
static unsigned race_runs, race_limit, op4_runs, op4_limit, op5_runs, op5_limit;
static int in_race;

/* The other CPU runs between the callback's look and its vote; not again inside itself. */
static void
race(struct apple_soc_sleep_member *m)
{
    if (race_fn != NULL && !in_race && race_runs < race_limit) {
        race_runs++;
        in_race = 1;
        race_fn(m);
        in_race = 0;
    }
}

static uint64_t
model_hvc(void *ctx, uint64_t op)
{
    struct aura *a = ctx;

    if (op == APPLE_SOC_GATE_OP_SOC_ALLOW) {
        a->op4++;
        if (op4_fn != NULL && op4_runs < op4_limit) {
            op4_runs++;
            op4_fn();
        }
        if (!a->epoch)
            return 0;
        a->allowed = 1;
        return 1;
    }
    if (op == APPLE_SOC_GATE_OP_SOC_REVOKE) {
        a->op5++;
        a->allowed = 0;
        if (op5_fn != NULL && op5_runs < op5_limit) {
            op5_runs++;
            op5_fn();
        }
        return 1;
    }
    if (op == APPLE_SOC_GATE_OP_SOC_GENERATION) {
        a->op6++;
        /* Without op 6 Aura answers 0; a stricter model: a count without the valid bit. */
        return a->has_generation ? (APPLE_SOC_SLEEP_GEN_VALID | a->sleeps) : (a->sleeps | 1u);
    }
    return 0;
}

static void
gate_evaluate(APPLE_SOC_SLEEP_GATE *g)
{
    AppleSocSleepGateEvaluateWith(g, model_hvc, &aura);
}

static void
gate_revoke(APPLE_SOC_SLEEP_GATE *g)
{
    AppleSocSleepGateRevokeWith(g, model_hvc, &aura);
}

static uint64_t
gate_generation(APPLE_SOC_SLEEP_GATE *g)
{
    return AppleSocSleepGateGenerationWith(g, model_hvc, &aura);
}

/* Every role in the ADT, every driver bound, an epoch open. */
static void
setup(int bind)
{
    unsigned r;

    memset(&aura, 0, sizeof(aura));
    memset(members, 0, sizeof(members));
    memset(stopped, 0, sizeof(stopped));
    memset(slept_while_stopped, 0, sizeof(slept_while_stopped));
    race_fn = NULL;
    op4_fn = NULL;
    op5_fn = NULL;
    race_runs = race_limit = op4_runs = op4_limit = op5_runs = op5_limit = 0;
    aura.has_generation = 1;
    AppleSocSleepGateInit(&gate, APPLE_SOC_ROLE_ALL);
    gate.Evaluate = gate_evaluate;
    gate.Revoke = gate_revoke;
    gate.Generation = gate_generation;
    aura.epoch = 1;
    AppleSocSleepGateEpochEnter(&gate, model_hvc, &aura);
    for (r = 0; r < APPLE_SOC_ROLE_COUNT; r++) {
        AppleSocSleepMemberInit(&members[r], (enum apple_soc_sleep_role)r);
        if (bind)
            AppleSocSleepMemberQuery(&members[r], &gate);
    }
}

static void
stop(unsigned r)
{
    stopped[r] = 1;
    AppleSocSleepMemberStopped(&members[r]);
}

/* Returns what the member said: nonzero for cold. */
static int
start(unsigned r)
{
    int cold = AppleSocSleepMemberStarting(&members[r]);

    stopped[r] = 0;
    slept_while_stopped[r] = 0;
    return cold;
}

/* The property. */
static int
unsafe(void)
{
    unsigned r;

    if (!aura.allowed)
        return 0;
    for (r = 0; r < APPLE_SOC_ROLE_COUNT; r++)
        if (!stopped[r])
            return 1;
    return 0;
}

/* A whole freeze: no code runs. Aura sleeps if it may. */
static void
freeze(void)
{
    unsigned r;

    CHECK(!unsafe());
    if (aura.allowed && !unsafe()) {
        aura.sleeps++;
        for (r = 0; r < APPLE_SOC_ROLE_COUNT; r++)
            slept_while_stopped[r] = 1;
    }
}

static void
all_stop(void)
{
    unsigned r;

    for (r = 0; r < APPLE_SOC_ROLE_COUNT; r++)
        stop(r);
}

static uint64_t
bit(unsigned r)
{
    return APPLE_SOC_ROLE_BIT(r);
}

/* 1, 10: the plain cycle. Every member stops, Aura sleeps, everyone is told cold. */
static void
test_cycle_sleep_is_cold(void)
{
    unsigned r;

    setup(1);
    all_stop();
    CHECK(aura.allowed);
    freeze();
    CHECK(aura.sleeps == 1);
    for (r = 0; r < APPLE_SOC_ROLE_COUNT; r++) {
        CHECK(start(r) == 1);
        freeze();
    }
    CHECK(gate.Down == 0 && !aura.allowed);
}

/* 10, 16: stopped and started again without a sleep: warm, every member. */
static void
test_cycle_no_sleep_is_warm(void)
{
    unsigned r;

    setup(1);
    all_stop();
    CHECK(aura.allowed);
    for (r = 0; r < APPLE_SOC_ROLE_COUNT; r++) {
        CHECK(start(r) == 0);
        freeze();
    }
    CHECK(aura.sleeps == 0 && gate.Down == 0);
}

/* 2: one member stops, the rest run. Nothing is allowed; a freeze sleeps nothing. */
static void
test_one_member_is_not_enough(void)
{
    setup(1);
    stop(APPLE_SOC_ROLE_ANS);
    CHECK(gate.Down == bit(APPLE_SOC_ROLE_ANS));
    CHECK(aura.op4 == 0 && !aura.allowed);
    freeze();
    CHECK(start(APPLE_SOC_ROLE_ANS) == 0);
}

/* 4: the epoch start clears the votes; QUERY brings back exactly the stopped ones. */
static void
test_query_revotes_after_epoch_start(void)
{
    unsigned r;

    setup(1);
    all_stop();
    CHECK(start(APPLE_SOC_ROLE_GPU) == 0);
    stop(APPLE_SOC_ROLE_GPU);
    AppleSocSleepGateEpochExit(&gate);
    aura.allowed = 0;
    AppleSocSleepGateEpochEnter(&gate, model_hvc, &aura);
    CHECK(gate.Down == 0);
    CHECK(start(APPLE_SOC_ROLE_DCP) == 0);
    for (r = 0; r < APPLE_SOC_ROLE_COUNT; r++)
        AppleSocSleepMemberQuery(&members[r], &gate);
    CHECK(gate.Down == (APPLE_SOC_ROLE_ALL & ~bit(APPLE_SOC_ROLE_DCP)));
    CHECK(!aura.allowed);
    freeze();
    stop(APPLE_SOC_ROLE_DCP);
    CHECK(aura.allowed);
    freeze();
    CHECK(start(APPLE_SOC_ROLE_ANS) == 1);
}

/* Not a failure mode of safety but of noise: QUERY of a running member makes no HVC. */
static void
test_query_of_running_member_is_quiet(void)
{
    unsigned op4, op5, op6;

    setup(1);
    op4 = aura.op4;
    op5 = aura.op5;
    op6 = aura.op6;
    AppleSocSleepMemberQuery(&members[APPLE_SOC_ROLE_ANS], &gate);
    AppleSocSleepMemberQuery(&members[APPLE_SOC_ROLE_ANS], &gate);
    CHECK(aura.op4 == op4 && aura.op5 == op5 && aura.op6 == op6);
    CHECK(gate.Down == 0);
}

/* 13: the callback saw "stopped", the owner starts before the callback votes. */
static void
race_start_ans(APPLE_SOC_SLEEP_MEMBER *m)
{
    (void)m;
    (void)start(APPLE_SOC_ROLE_ANS);
}

static void
test_query_vote_after_owner_start(void)
{
    unsigned r;

    setup(1);
    all_stop();
    CHECK(aura.allowed);
    race_fn = race_start_ans;
    race_limit = 1;
    AppleSocSleepMemberQuery(&members[APPLE_SOC_ROLE_ANS], &gate);
    CHECK(race_runs == 1);
    CHECK((gate.Down & bit(APPLE_SOC_ROLE_ANS)) == 0);
    CHECK(!aura.allowed);
    freeze();
    CHECK(aura.sleeps == 0);
    for (r = 1; r < APPLE_SOC_ROLE_COUNT; r++)
        CHECK(start(r) == 0);
}

/* 13: as above, but the owner starts inside the PEP's op 4, after the stray vote landed. */
static void
op4_start_ans(void)
{
    (void)start(APPLE_SOC_ROLE_ANS);
}

static void
test_owner_start_during_query_allow(void)
{
    unsigned r;

    setup(1);
    all_stop();
    /* A new epoch: the votes are gone, the callbacks bring them back, ANS last. */
    AppleSocSleepGateEpochExit(&gate);
    aura.allowed = 0;
    AppleSocSleepGateEpochEnter(&gate, model_hvc, &aura);
    for (r = 1; r < APPLE_SOC_ROLE_COUNT; r++)
        AppleSocSleepMemberQuery(&members[r], &gate);
    op4_fn = op4_start_ans;
    op4_limit = 1;
    AppleSocSleepMemberQuery(&members[APPLE_SOC_ROLE_ANS], &gate);
    CHECK(op4_runs == 1);
    CHECK((gate.Down & bit(APPLE_SOC_ROLE_ANS)) == 0);
    CHECK(!aura.allowed);
    freeze();
    CHECK(aura.sleeps == 0);
}

/* 13: the callback runs while the owner's start is revoking: State already says running. */
static void
op5_query_ans(void)
{
    AppleSocSleepMemberQuery(&members[APPLE_SOC_ROLE_ANS], &gate);
}

static void
test_query_during_owner_revoke(void)
{
    setup(1);
    all_stop();
    CHECK(aura.allowed);
    op5_fn = op5_query_ans;
    op5_limit = 1;
    stopped[APPLE_SOC_ROLE_ANS] = 0; /* the owner is about to touch it */
    CHECK(AppleSocSleepMemberStarting(&members[APPLE_SOC_ROLE_ANS]) == 0);
    CHECK(op5_runs == 1);
    CHECK((gate.Down & bit(APPLE_SOC_ROLE_ANS)) == 0);
    CHECK(!aura.allowed);
    freeze();
    CHECK(aura.sleeps == 0);
}

/* 13: start and stop again on the owner's side while the callback looks; no ABA. */
static void
race_restart_ans_without_generation(APPLE_SOC_SLEEP_MEMBER *m)
{
    (void)m;
    (void)start(APPLE_SOC_ROLE_ANS);
    aura.has_generation = 0;
    stop(APPLE_SOC_ROLE_ANS);
}

static void
test_query_across_restart_without_generation(void)
{
    setup(1);
    all_stop();
    race_fn = race_restart_ans_without_generation;
    race_limit = 1;
    AppleSocSleepMemberQuery(&members[APPLE_SOC_ROLE_ANS], &gate);
    CHECK(race_runs == 1);
    /* 15: this stop had no generation, so it may not vote, stray or not. */
    CHECK((gate.Down & bit(APPLE_SOC_ROLE_ANS)) == 0);
    CHECK(!aura.allowed);
    freeze();
    aura.has_generation = 1;
    CHECK(start(APPLE_SOC_ROLE_ANS) == 0);
}

static void
race_restart_ans(APPLE_SOC_SLEEP_MEMBER *m)
{
    (void)m;
    (void)start(APPLE_SOC_ROLE_ANS);
    stop(APPLE_SOC_ROLE_ANS);
}

static void
test_query_across_restart(void)
{
    setup(1);
    all_stop();
    race_fn = race_restart_ans;
    race_limit = 1;
    AppleSocSleepMemberQuery(&members[APPLE_SOC_ROLE_ANS], &gate);
    CHECK(race_runs == 1);
    /* The hardware is stopped again: the vote stands, and the sleep is reported. */
    CHECK((gate.Down & bit(APPLE_SOC_ROLE_ANS)) != 0);
    CHECK(aura.allowed);
    freeze();
    CHECK(aura.sleeps == 1);
    CHECK(start(APPLE_SOC_ROLE_ANS) == 1);
}

/*
 * 14: the generation kept is the stop's, not a later look's. A sleep in one epoch, then a QUERY in
 * the next one and no sleep there: still cold.
 */
static void
test_sleep_then_query_is_cold(void)
{
    unsigned r;

    setup(1);
    all_stop();
    freeze();
    CHECK(aura.sleeps == 1);
    AppleSocSleepGateEpochExit(&gate);
    aura.allowed = 0;
    AppleSocSleepGateEpochEnter(&gate, model_hvc, &aura);
    for (r = 0; r < APPLE_SOC_ROLE_COUNT; r++)
        AppleSocSleepMemberQuery(&members[r], &gate);
    CHECK(aura.allowed);
    for (r = 0; r < APPLE_SOC_ROLE_COUNT; r++)
        CHECK(start(r) == 1);
    CHECK(aura.sleeps == 1);
}

/* 15: the device stopped before the gate came. No vote in this stop, even once the gate is bound. */
static void
test_stop_before_gate(void)
{
    unsigned r, op5, op6;

    setup(0);
    op6 = aura.op6;
    all_stop();
    CHECK(gate.Down == 0 && aura.op6 == op6);
    for (r = 0; r < APPLE_SOC_ROLE_COUNT; r++)
        AppleSocSleepMemberQuery(&members[r], &gate);
    CHECK(gate.Down == 0 && !aura.allowed);
    freeze();
    op5 = aura.op5;
    /* 16: never voted, so warm and no HVC. */
    for (r = 0; r < APPLE_SOC_ROLE_COUNT; r++)
        CHECK(start(r) == 0);
    CHECK(aura.op5 == op5);
    /* The next stop votes. */
    all_stop();
    CHECK(aura.allowed);
}

/* 15: an Aura without op 6: nothing votes, nothing is cold. */
static void
test_no_generation_no_vote(void)
{
    unsigned r;

    setup(1);
    aura.has_generation = 0;
    all_stop();
    CHECK(gate.Down == 0 && !aura.allowed);
    for (r = 0; r < APPLE_SOC_ROLE_COUNT; r++)
        CHECK(start(r) == 0);
}

/* 17: a start of a running member, or a stop of a stopped one, changes nothing. */
static void
test_misuse_is_inert(void)
{
    setup(1);
    CHECK(start(APPLE_SOC_ROLE_ANS) == 0);
    CHECK(members[APPLE_SOC_ROLE_ANS].State == 0);
    stop(APPLE_SOC_ROLE_ANS);
    stop(APPLE_SOC_ROLE_ANS);
    CHECK(members[APPLE_SOC_ROLE_ANS].State == 1);
    CHECK(start(APPLE_SOC_ROLE_ANS) == 0);
    CHECK(members[APPLE_SOC_ROLE_ANS].State == 2);
    CHECK(gate.Down == 0);
    /* An out-of-range role never votes. */
    AppleSocSleepMemberInit(&members[0], APPLE_SOC_ROLE_COUNT);
    AppleSocSleepMemberQuery(&members[0], &gate);
    AppleSocSleepMemberStopped(&members[0]);
    CHECK(gate.Down == 0);
    CHECK(AppleSocSleepMemberStarting(&members[0]) == 0);
}

/* 18: an owner that flips on every look; the callback gives up after the rounds and clears. */
static void
race_flip_ans(APPLE_SOC_SLEEP_MEMBER *m)
{
    (void)m;
    if (stopped[APPLE_SOC_ROLE_ANS])
        (void)start(APPLE_SOC_ROLE_ANS);
    else
        stop(APPLE_SOC_ROLE_ANS);
}

static void
test_query_rounds_are_bounded(void)
{
    setup(1);
    all_stop();
    race_fn = race_flip_ans;
    race_limit = 1000;
    AppleSocSleepMemberQuery(&members[APPLE_SOC_ROLE_ANS], &gate);
    CHECK(race_runs == APPLE_SOC_MEMBER_ROUNDS);
    race_fn = NULL;
    /* The last word is a clear, whatever the owner did. */
    CHECK((gate.Down & bit(APPLE_SOC_ROLE_ANS)) == 0);
    CHECK(!aura.allowed);
    freeze();
    /* Even rounds: the owner ended stopped; its own vote set the bit and the clear took it back. */
    CHECK(stopped[APPLE_SOC_ROLE_ANS]);
    /* The next QUERY puts it back. */
    AppleSocSleepMemberQuery(&members[APPLE_SOC_ROLE_ANS], &gate);
    CHECK(aura.allowed);
    freeze();
    CHECK(start(APPLE_SOC_ROLE_ANS) == 1);

    /* The other parity: the owner starts on the last look, after the callback saw it stopped. */
    stop(APPLE_SOC_ROLE_ANS);
    CHECK(start(APPLE_SOC_ROLE_ANS) == 0);
    race_runs = 0;
    race_fn = race_flip_ans;
    AppleSocSleepMemberQuery(&members[APPLE_SOC_ROLE_ANS], &gate);
    CHECK(race_runs == APPLE_SOC_MEMBER_ROUNDS);
    race_fn = NULL;
    CHECK(!stopped[APPLE_SOC_ROLE_ANS]);
    CHECK((gate.Down & bit(APPLE_SOC_ROLE_ANS)) == 0);
    CHECK(!aura.allowed);
    freeze();
}

/* 19: a driver that unloads while stopped takes its vote with it. */
static void
test_leave_clears(void)
{
    setup(1);
    all_stop();
    CHECK(aura.allowed);
    AppleSocSleepMemberLeave(&members[APPLE_SOC_ROLE_SMC]);
    stopped[APPLE_SOC_ROLE_SMC] = 0; /* gone: as good as running */
    CHECK((gate.Down & bit(APPLE_SOC_ROLE_SMC)) == 0);
    CHECK(!aura.allowed);
    freeze();
    /* A running member's leave makes no HVC. */
    {
        unsigned op5 = aura.op5;
        AppleSocSleepMemberLeave(&members[APPLE_SOC_ROLE_SMC]);
        CHECK(aura.op5 == op5);
    }
}

/* Bind: the gate pointer is taken once; a second, different gate is ignored. */
static void
test_bind_once(void)
{
    APPLE_SOC_SLEEP_GATE other;

    setup(1);
    AppleSocSleepGateInit(&other, APPLE_SOC_ROLE_ALL);
    other.Evaluate = gate_evaluate;
    other.Revoke = gate_revoke;
    other.Generation = gate_generation;
    AppleSocSleepMemberQuery(&members[APPLE_SOC_ROLE_ANS], &other);
    CHECK(members[APPLE_SOC_ROLE_ANS].Gate == &gate);
    memset(&other, 0, sizeof(other));
    /* A gate of another version is never bound. */
    AppleSocSleepMemberInit(&members[APPLE_SOC_ROLE_ANS], APPLE_SOC_ROLE_ANS);
    AppleSocSleepMemberQuery(&members[APPLE_SOC_ROLE_ANS], &other);
    CHECK(members[APPLE_SOC_ROLE_ANS].Gate == NULL);
    /* 21: a version 1 PEP (no SmcBuffer), even one whose size happened to fit. */
    AppleSocSleepGateInit(&other, APPLE_SOC_ROLE_ALL);
    other.Evaluate = gate_evaluate;
    other.Revoke = gate_revoke;
    other.Generation = gate_generation;
    other.Version = 1u;
    AppleSocSleepMemberQuery(&members[APPLE_SOC_ROLE_ANS], &other);
    CHECK(members[APPLE_SOC_ROLE_ANS].Gate == NULL);
    /* 21: a version 2 PEP (no MtpApPower). */
    other.Version = 2u;
    AppleSocSleepMemberQuery(&members[APPLE_SOC_ROLE_ANS], &other);
    CHECK(members[APPLE_SOC_ROLE_ANS].Gate == NULL);
    /* 21: this version, but smaller than the member knows it. */
    other.Version = APPLE_SOC_SLEEP_GATE_VERSION;
    other.Size = APPLE_SOC_SLEEP_GATE_BASE_SIZE - 8u;
    AppleSocSleepMemberQuery(&members[APPLE_SOC_ROLE_ANS], &other);
    CHECK(members[APPLE_SOC_ROLE_ANS].Gate == NULL);
    /* 26: a PEP from before LOOK is as good as ever for a vote. */
    other.Size = APPLE_SOC_SLEEP_GATE_BASE_SIZE;
    AppleSocSleepMemberQuery(&members[APPLE_SOC_ROLE_ANS], &other);
    CHECK(members[APPLE_SOC_ROLE_ANS].Gate == &other);
}

int
main(void)
{
    test_cycle_sleep_is_cold();
    test_cycle_no_sleep_is_warm();
    test_one_member_is_not_enough();
    test_query_revotes_after_epoch_start();
    test_query_of_running_member_is_quiet();
    test_query_vote_after_owner_start();
    test_owner_start_during_query_allow();
    test_query_during_owner_revoke();
    test_query_across_restart_without_generation();
    test_query_across_restart();
    test_sleep_then_query_is_cold();
    test_stop_before_gate();
    test_no_generation_no_vote();
    test_misuse_is_inert();
    test_query_rounds_are_bounded();
    test_leave_clears();
    test_bind_once();
    if (failures != 0) {
        printf("AppleSocSleepMember: %d failure(s)\n", failures);
        return 1;
    }
    printf("AppleSocSleepMember: all tests passed\n");
    return 0;
}
