/* SPDX-License-Identifier: MIT */
/*
 * Host tests for the SoC sleep gate (include/AppleSocSleepGate.h, AppleSocSleepGateCore.c), one or
 * more per failure mode of the header. Aura is a model: op 4 sets "allowed" inside a standby epoch
 * when it can commit, op 5 clears it, op 6 counts the sleeps. A hook inside op 4 plays a driver on
 * another CPU that votes between the PEP's decision and Aura's answer.
 *
 * The property every test checks at the end: Aura never holds an allowance while a required role
 * is up.
 */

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
    int can_commit;
    int allowed;
    int has_generation;
    uint64_t sleeps;
    unsigned op4, op5, op6;
    unsigned hook_runs;
    unsigned hook_limit;
    void (*in_op4)(struct aura *a);
};

static struct aura aura;
static APPLE_SOC_SLEEP_GATE gate;

static uint64_t
model_hvc(void *ctx, uint64_t op)
{
    struct aura *a = ctx;

    if (op == APPLE_SOC_GATE_OP_SOC_ALLOW) {
        a->op4++;
        if (a->in_op4 != NULL && a->hook_runs < a->hook_limit) {
            a->hook_runs++;
            a->in_op4(a);
        }
        if (!a->epoch || !a->can_commit)
            return 0;
        a->allowed = 1;
        return 1;
    }
    if (op == APPLE_SOC_GATE_OP_SOC_REVOKE) {
        a->op5++;
        a->allowed = 0;
        return 1;
    }
    if (op == APPLE_SOC_GATE_OP_SOC_GENERATION) {
        a->op6++;
        return a->has_generation ? (APPLE_SOC_SLEEP_GEN_VALID | a->sleeps) : 0;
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

/* A J815-like ADT: every role there. */
static void
setup(uint64_t adt_present)
{
    memset(&aura, 0, sizeof(aura));
    aura.can_commit = 1;
    aura.has_generation = 1;
    AppleSocSleepGateInit(&gate, adt_present);
    gate.Evaluate = gate_evaluate;
    gate.Revoke = gate_revoke;
    gate.Generation = gate_generation;
}

static void
enter(void)
{
    aura.epoch = 1;
    AppleSocSleepGateEpochEnter(&gate, model_hvc, &aura);
    gate.Evaluate(&gate);
}

static void
exit_epoch(void)
{
    /* Aura's EXIT drops the allowance first. */
    aura.allowed = 0;
    aura.epoch = 0;
    AppleSocSleepGateEpochExit(&gate);
}

static uint64_t gens[APPLE_SOC_ROLE_COUNT];

static void
all_down(void)
{
    unsigned r;

    for (r = 0; r < APPLE_SOC_ROLE_COUNT; r++)
        gens[r] = AppleSocSleepGateDown(&gate, (enum apple_soc_sleep_role)r);
}

/* The property. */
static int
unsafe(void)
{
    return aura.allowed && (gate.Down & gate.Required) != gate.Required;
}

/* Every combination of the decision's inputs. */
static void
test_decide_table(void)
{
    uint64_t req = APPLE_SOC_ROLE_ALL;
    int epoch, genv, sent, full;

    for (epoch = 0; epoch < 2; epoch++)
        for (genv = 0; genv < 2; genv++)
            for (sent = 0; sent < 2; sent++)
                for (full = 0; full < 2; full++) {
                    uint64_t down = full ? req : (req & ~APPLE_SOC_ROLE_BIT(APPLE_SOC_ROLE_ANS));
                    int ok = epoch && genv && full;
                    enum apple_soc_sleep_action want =
                        ok == sent ? APPLE_SOC_SLEEP_KEEP
                                   : (ok ? APPLE_SOC_SLEEP_ALLOW : APPLE_SOC_SLEEP_REVOKE);

                    CHECK(AppleSocSleepGateDecide(req, down, epoch, genv, sent) == want);
                }
    /* 3: an empty required set never allows, whatever is down. */
    CHECK(AppleSocSleepGateDecide(0, ~0ull, 1, 1, 0) == APPLE_SOC_SLEEP_KEEP);
    CHECK(AppleSocSleepGateDecide(0, ~0ull, 1, 1, 1) == APPLE_SOC_SLEEP_REVOKE);
}

/* 3: the required set is the ADT's roles, and nothing without ANS. */
static void
test_required_from_adt(void)
{
    static const char *const names[] = APPLE_SOC_ROLE_ADT_NAMES;
    uint64_t ans = APPLE_SOC_ROLE_BIT(APPLE_SOC_ROLE_ANS);

    /* FM-SG-3: v3 ABI ordinals preserved, dcpext2/dcpext3 appended cleanly. */
    CHECK(APPLE_SOC_ROLE_GPU == 8);
    CHECK(APPLE_SOC_ROLE_DCPEXT2 == 9);
    CHECK(APPLE_SOC_ROLE_DCPEXT3 == 10);
    CHECK(APPLE_SOC_ROLE_COUNT == 11);
    CHECK(sizeof(names) / sizeof(names[0]) == APPLE_SOC_ROLE_COUNT);
    CHECK(strcmp(names[APPLE_SOC_ROLE_GPU], "gfx-asc") == 0);
    CHECK(strcmp(names[APPLE_SOC_ROLE_DCPEXT2], "dcpext2") == 0);
    CHECK(strcmp(names[APPLE_SOC_ROLE_DCPEXT3], "dcpext3") == 0);
    CHECK(AppleSocSleepRoleForDcpExt(0u) == APPLE_SOC_ROLE_DCPEXT0);
    CHECK(AppleSocSleepRoleForDcpExt(1u) == APPLE_SOC_ROLE_DCPEXT1);
    CHECK(AppleSocSleepRoleForDcpExt(2u) == APPLE_SOC_ROLE_DCPEXT2);
    CHECK(AppleSocSleepRoleForDcpExt(3u) == APPLE_SOC_ROLE_DCPEXT3);
    CHECK(AppleSocSleepRoleForDcpExt(4u) == APPLE_SOC_ROLE_COUNT);

    CHECK(AppleSocSleepGateRequired(0) == 0);
    CHECK(AppleSocSleepGateRequired(APPLE_SOC_ROLE_ALL & ~ans) == 0);
    CHECK(AppleSocSleepGateRequired(ans) == ans);
    CHECK(AppleSocSleepGateRequired(~0ull) == APPLE_SOC_ROLE_ALL);
    setup(~0ull);
    CHECK(gate.Required == APPLE_SOC_ROLE_ALL);
    CHECK(gate.Version == APPLE_SOC_SLEEP_GATE_VERSION && APPLE_SOC_SLEEP_GATE_VERSION == 3u);
    CHECK(gate.SmcBuffer == NULL); /* 22: the PEP sets it, as the other functions */
    CHECK(gate.MtpApPower == NULL); /* 23 */
    CHECK(gate.Size == sizeof(APPLE_SOC_SLEEP_GATE));
}

/* FM-SG-1 & FM-SG-2: HV_AURA_CAP_STANDBY_SLEEP (BIT(5)) query & SocSleep override policy. */
static void
test_standby_sleep_capability_policy(void)
{
    const uint64_t valid_no_sleep = APPLE_SOC_SLEEP_AURA_CAP_VALID | 0x3ull;
    const uint64_t valid_sleep = APPLE_SOC_SLEEP_AURA_CAP_VALID | HV_AURA_CAP_STANDBY_SLEEP;

    /* Invalid / legacy / SMCCC error return values never falsely enable. */
    CHECK(!AppleSocSleepAuraCapsValid(0ull));
    CHECK(!AppleSocSleepAuraCapsValid(UINT64_MAX));      /* SMCCC NOT_SUPPORTED (-1) */
    CHECK(!AppleSocSleepAuraCapsValid(UINT64_MAX - 1ull));
    CHECK(!AppleSocSleepAuraCapsValid(HV_AURA_CAP_STANDBY_SLEEP)); /* VALID bit clear */
    CHECK(!AppleSocSleepAuraCapsHaveStandbySleep(0ull));
    CHECK(!AppleSocSleepAuraCapsHaveStandbySleep(UINT64_MAX));
    CHECK(!AppleSocSleepAuraCapsHaveStandbySleep(HV_AURA_CAP_STANDBY_SLEEP));
    CHECK(!AppleSocSleepAuraCapsHaveStandbySleep(valid_no_sleep));

    /* Valid Aura caps with BIT(5) set enable standby sleep. */
    CHECK(AppleSocSleepAuraCapsValid(valid_no_sleep));
    CHECK(AppleSocSleepAuraCapsValid(valid_sleep));
    CHECK(AppleSocSleepAuraCapsHaveStandbySleep(valid_sleep));

    /* Registry override precedence (30, 31):
     * - Absent registry key follows Aura HV_AURA_CAP_STANDBY_SLEEP (ignoring value).
     * - Explicit SocSleep=1 (or any nonzero DWORD) still works on older Aura without BIT(5).
     * - Explicit SocSleep=0 acts as kill-switch even when Aura sets BIT(5).
     * - Older Aura with lower bits 0..4 only stays off; extra lower bits alongside BIT(5) stay on. */
    CHECK(AppleSocSleepShouldEnable(0, 0u, valid_sleep) == 1);
    CHECK(AppleSocSleepShouldEnable(0, 1u, valid_sleep) == 1);
    CHECK(AppleSocSleepShouldEnable(0, 0u, valid_no_sleep) == 0);
    CHECK(AppleSocSleepShouldEnable(0, 1u, valid_no_sleep) == 0);
    CHECK(AppleSocSleepShouldEnable(0, 0u, UINT64_MAX) == 0);
    CHECK(AppleSocSleepShouldEnable(1, 1u, valid_no_sleep) == 1);
    CHECK(AppleSocSleepShouldEnable(1, 1u, 0ull) == 1);
    CHECK(AppleSocSleepShouldEnable(1, 2u, 0ull) == 1);
    CHECK(AppleSocSleepShouldEnable(1, 0u, valid_sleep) == 0);
    CHECK(!AppleSocSleepAuraCapsHaveStandbySleep(APPLE_SOC_SLEEP_AURA_CAP_VALID | 0x1full));
    CHECK(AppleSocSleepAuraCapsHaveStandbySleep(valid_sleep | 0xffffull));
    CHECK(AppleSocSleepQueryAuraCaps() == 0ull);
}

/* 1: one op 4 once the last role is down, none before, none twice. */
static void
test_allow_after_last_vote_only(void)
{
    unsigned r;

    setup(APPLE_SOC_ROLE_ALL);
    enter();
    for (r = 0; r + 1 < APPLE_SOC_ROLE_COUNT; r++) {
        (void)AppleSocSleepGateDown(&gate, (enum apple_soc_sleep_role)r);
        CHECK(aura.op4 == 0);
    }
    (void)AppleSocSleepGateDown(&gate, (enum apple_soc_sleep_role)(APPLE_SOC_ROLE_COUNT - 1));
    CHECK(aura.op4 == 1);
    CHECK(aura.allowed);
    CHECK(gate.Sent == 1 && gate.Allows == 1);
    gate.Evaluate(&gate);
    CHECK(aura.op4 == 1);
    CHECK(!unsafe());
}

/* 2, 3: a role with no driver keeps the gate shut, even if the others are all down. */
static void
test_silent_role_keeps_gate_shut(void)
{
    unsigned r;

    setup(APPLE_SOC_ROLE_ALL);
    enter();
    for (r = 0; r < APPLE_SOC_ROLE_COUNT; r++)
        if (r != APPLE_SOC_ROLE_GPU)
            (void)AppleSocSleepGateDown(&gate, (enum apple_soc_sleep_role)r);
    CHECK(aura.op4 == 0 && !aura.allowed);
    /* A role the ADT does not have is not waited for. */
    setup(APPLE_SOC_ROLE_ALL & ~APPLE_SOC_ROLE_BIT(APPLE_SOC_ROLE_DCPEXT1));
    enter();
    for (r = 0; r < APPLE_SOC_ROLE_COUNT; r++)
        if (r != APPLE_SOC_ROLE_DCPEXT1)
            (void)AppleSocSleepGateDown(&gate, (enum apple_soc_sleep_role)r);
    CHECK(aura.op4 == 1 && aura.allowed);
    /* 3: no ANS in the ADT, nothing is allowed. */
    setup(APPLE_SOC_ROLE_ALL & ~APPLE_SOC_ROLE_BIT(APPLE_SOC_ROLE_ANS));
    enter();
    all_down();
    CHECK(aura.op4 == 0 && !aura.allowed);
}

/* 4: votes from before the epoch do not count until said again. */
static void
test_epoch_start_clears_votes(void)
{
    setup(APPLE_SOC_ROLE_ALL);
    all_down();
    CHECK(aura.op4 == 0); /* no epoch yet */
    enter();
    CHECK(gate.Down == 0);
    CHECK(aura.op4 == 0 && !aura.allowed);
    all_down(); /* the QUERY answers */
    CHECK(aura.allowed);
}

/* 5: a role comes back up: its own op 5 ends the allowance and the PEP forgets it sent one. */
static void
test_up_revokes_and_regrants(void)
{
    setup(APPLE_SOC_ROLE_ALL);
    enter();
    all_down();
    CHECK(aura.allowed);
    (void)AppleSocSleepGateUp(&gate, APPLE_SOC_ROLE_ANS, gens[APPLE_SOC_ROLE_ANS]);
    CHECK(!aura.allowed);
    CHECK(gate.Sent == 0);
    CHECK(gate.DriverRevokes == 1);
    CHECK(!unsafe());
    gens[APPLE_SOC_ROLE_ANS] = AppleSocSleepGateDown(&gate, APPLE_SOC_ROLE_ANS);
    CHECK(aura.allowed);
    CHECK(aura.op4 == 2);
}

/* 5: the driver's vote, op 5 and evaluate all land between the PEP's op 4 and Aura's answer. */
static void
hook_ans_up(struct aura *a)
{
    (void)a;
    (void)AppleSocSleepGateUp(&gate, APPLE_SOC_ROLE_ANS, gens[APPLE_SOC_ROLE_ANS]);
}

static void
test_up_during_allow(void)
{
    unsigned r;

    setup(APPLE_SOC_ROLE_ALL);
    enter();
    for (r = 0; r + 1 < APPLE_SOC_ROLE_COUNT; r++)
        gens[r] = AppleSocSleepGateDown(&gate, (enum apple_soc_sleep_role)r);
    aura.in_op4 = hook_ans_up;
    aura.hook_limit = 1;
    (void)AppleSocSleepGateDown(&gate, (enum apple_soc_sleep_role)(APPLE_SOC_ROLE_COUNT - 1));
    CHECK(aura.hook_runs == 1);
    CHECK(!aura.allowed);
    CHECK(!unsafe());
    CHECK(gate.Rechecks >= 1);
    /* And it can still be allowed later. */
    (void)AppleSocSleepGateDown(&gate, APPLE_SOC_ROLE_ANS);
    CHECK(aura.allowed);
    CHECK(!unsafe());
}

/* 5: only the bit clears (the driver's op 5 has not been sent yet when op 4 lands). */
static void
hook_bit_only(struct aura *a)
{
    (void)a;
    APPLE_SOC_GATE_AND64(&gate.Down, ~APPLE_SOC_ROLE_BIT(APPLE_SOC_ROLE_SMC));
    APPLE_SOC_GATE_INC64(&gate.Seq);
}

static void
test_bit_clears_during_allow(void)
{
    setup(APPLE_SOC_ROLE_ALL);
    enter();
    aura.in_op4 = hook_bit_only;
    aura.hook_limit = 1;
    all_down();
    CHECK(!unsafe());
    CHECK(!aura.allowed);
    CHECK(gate.Sent == 0);
}

/* 5: Seq moved but every role is still down: the allowance stays, after one recheck. */
static void
hook_seq_only(struct aura *a)
{
    (void)a;
    APPLE_SOC_GATE_INC64(&gate.Seq);
}

static void
test_seq_moves_with_votes_unchanged(void)
{
    setup(APPLE_SOC_ROLE_ALL);
    enter();
    aura.in_op4 = hook_seq_only;
    aura.hook_limit = 1;
    all_down();
    CHECK(aura.allowed && gate.Sent == 1);
    CHECK(aura.op4 == 1 && aura.op5 == 0);
    CHECK(gate.Rechecks == 1);
}

/* 7: an Aura without op 6: never op 4. */
static void
test_no_generation_no_allow(void)
{
    setup(APPLE_SOC_ROLE_ALL);
    aura.has_generation = 0;
    enter();
    all_down();
    CHECK(gate.GenerationValid == 0);
    CHECK(aura.op4 == 0 && !aura.allowed);
}

/* 8: a refused op 4 is not "sent", and the next vote tries again. */
static void
test_refused_allow_is_retried(void)
{
    setup(APPLE_SOC_ROLE_ALL);
    aura.can_commit = 0;
    enter();
    all_down();
    CHECK(aura.op4 == 1 && !aura.allowed);
    CHECK(gate.Sent == 0 && gate.Refusals == 1);
    CHECK(gate.LastAllowRet == 0);
    aura.can_commit = 1;
    (void)AppleSocSleepGateUp(&gate, APPLE_SOC_ROLE_AOP, gens[APPLE_SOC_ROLE_AOP]);
    (void)AppleSocSleepGateDown(&gate, APPLE_SOC_ROLE_AOP);
    CHECK(aura.allowed && gate.Sent == 1);
}

/* 9: a driver with no gate makes no HVC and restarts cold. */
static void
test_no_gate(void)
{
    setup(APPLE_SOC_ROLE_ALL);
    CHECK(AppleSocSleepGateDown(NULL, APPLE_SOC_ROLE_ANS) == 0);
    CHECK(AppleSocSleepGateUp(NULL, APPLE_SOC_ROLE_ANS, 0) == 1);
    CHECK(AppleSocSleepGateDown(&gate, APPLE_SOC_ROLE_COUNT) == 0);
    CHECK(aura.op4 + aura.op5 + aura.op6 == 0);
}

/* 10: cold when the SoC slept or the count cannot be read; warm otherwise. */
static void
test_up_tells_cold_from_warm(void)
{
    uint64_t g;

    setup(APPLE_SOC_ROLE_ALL);
    enter();
    g = AppleSocSleepGateDown(&gate, APPLE_SOC_ROLE_MTP);
    CHECK(g == APPLE_SOC_SLEEP_GEN_VALID);
    CHECK(AppleSocSleepGateUp(&gate, APPLE_SOC_ROLE_MTP, g) == 0);
    g = AppleSocSleepGateDown(&gate, APPLE_SOC_ROLE_MTP);
    aura.sleeps++;
    CHECK(AppleSocSleepGateUp(&gate, APPLE_SOC_ROLE_MTP, g) == 1);
    g = AppleSocSleepGateDown(&gate, APPLE_SOC_ROLE_MTP);
    aura.has_generation = 0;
    CHECK(AppleSocSleepGateUp(&gate, APPLE_SOC_ROLE_MTP, g) == 1);
    CHECK(AppleSocSleepGateUp(&gate, APPLE_SOC_ROLE_MTP, 0) == 1);
}

/* 11: after EXIT nothing is sent until the next epoch, and the PEP holds nothing. */
static void
test_exit_forgets(void)
{
    setup(APPLE_SOC_ROLE_ALL);
    enter();
    all_down();
    CHECK(aura.allowed);
    exit_epoch();
    CHECK(gate.Sent == 0 && gate.EpochActive == 0);
    gate.Evaluate(&gate);
    CHECK(aura.op4 == 1 && !aura.allowed);
    enter();
    CHECK(!aura.allowed); /* 4: the old votes went with the old epoch */
    all_down();
    CHECK(aura.allowed && aura.op4 == 2);
}

/* 24: "told last" is every other role down, in an epoch that could allow, and nothing less. */
static void
test_others_down(void)
{
    const enum apple_soc_sleep_role mtp = APPLE_SOC_ROLE_MTP;
    uint64_t bit = APPLE_SOC_ROLE_BIT(APPLE_SOC_ROLE_MTP);
    unsigned r;

    setup(APPLE_SOC_ROLE_ALL);
    CHECK(!AppleSocSleepGateOthersDown(NULL, mtp));
    gate.Down = APPLE_SOC_ROLE_ALL & ~bit;
    CHECK(!AppleSocSleepGateOthersDown(&gate, mtp)); /* no epoch */
    enter();
    CHECK(gate.Down == 0);
    CHECK(!AppleSocSleepGateOthersDown(&gate, mtp));
    for (r = 0; r < APPLE_SOC_ROLE_COUNT; r++) {
        if (r == (unsigned)mtp)
            continue;
        CHECK(!AppleSocSleepGateOthersDown(&gate, mtp));
        gens[r] = AppleSocSleepGateDown(&gate, (enum apple_soc_sleep_role)r);
    }
    CHECK(AppleSocSleepGateOthersDown(&gate, mtp));
    CHECK(aura.op4 == 0); /* asking allows nothing */
    CHECK(!AppleSocSleepGateOthersDown(&gate, APPLE_SOC_ROLE_ANS)); /* the MTP is up */
    CHECK(!AppleSocSleepGateOthersDown(&gate, APPLE_SOC_ROLE_COUNT));
    (void)AppleSocSleepGateDown(&gate, mtp);
    CHECK(AppleSocSleepGateOthersDown(&gate, mtp)); /* its own vote changes nothing */
    (void)AppleSocSleepGateUp(&gate, APPLE_SOC_ROLE_SMC, gens[APPLE_SOC_ROLE_SMC]);
    CHECK(!AppleSocSleepGateOthersDown(&gate, mtp));
    (void)AppleSocSleepGateDown(&gate, APPLE_SOC_ROLE_SMC);
    CHECK(AppleSocSleepGateOthersDown(&gate, mtp));
    exit_epoch();
    CHECK(!AppleSocSleepGateOthersDown(&gate, mtp));

    /* An Aura without op 6 never allows, so nobody is told to stop for it. */
    setup(APPLE_SOC_ROLE_ALL);
    aura.has_generation = 0;
    enter();
    all_down();
    CHECK(!AppleSocSleepGateOthersDown(&gate, mtp));

    /* A broken probe requires nothing: that is not "all down". */
    setup(0);
    enter();
    CHECK(!AppleSocSleepGateOthersDown(&gate, mtp));
    /* An MTP the ADT does not have waits for nothing and is asked for by nobody. */
    setup(APPLE_SOC_ROLE_ALL & ~bit);
    enter();
    all_down();
    CHECK(!AppleSocSleepGateOthersDown(&gate, mtp));
}

static uint64_t wake_word;
static unsigned op12;

static uint64_t
model_wake(void *ctx, uint64_t *raw)
{
    (void)ctx;
    op12++;
    *raw = 0x101u;
    return wake_word;
}

/* 25 to 29: when LOOK is due, and what it carries. */
static void
test_look(void)
{
    APPLE_SOC_GATE_LOOK look;
    APPLE_SOC_SLEEP_GATE old;
    uint64_t raw, seen = 0;

    memset(&look, 0, sizeof(look));
    look.Interval = 250;
    op12 = 0;
    wake_word = APPLE_SOC_SLEEP_WAKE_VALID | APPLE_SOC_SLEEP_WAKE_BUTTON;
    setup(APPLE_SOC_ROLE_ALL);

    /* 26: nothing before the epoch, whatever the clock says. */
    CHECK(!AppleSocSleepGateLooks(NULL) && !AppleSocSleepGateLooks(&gate));
    CHECK(!AppleSocSleepGateLookDue(&gate, &look, 100000, model_hvc, &aura));

    aura.sleeps = 3; /* sleeps of an earlier epoch */
    AppleSocSleepGateLookStart(&gate, &look, 1000, model_hvc, &aura);
    enter();
    CHECK(AppleSocSleepGateLooks(&gate));
    /* 27: by time, whatever is voted meanwhile, and once for each interval. */
    CHECK(!AppleSocSleepGateLookDue(&gate, &look, 1249, model_hvc, &aura));
    all_down();
    CHECK(aura.allowed);
    CHECK(!AppleSocSleepGateLookDue(&gate, &look, 1249, model_hvc, &aura));
    CHECK(AppleSocSleepGateLookDue(&gate, &look, 1250, model_hvc, &aura));
    CHECK(!AppleSocSleepGateLookDue(&gate, &look, 1250, model_hvc, &aura));
    /* A CPU that read the clock before the last LOOK is not a wrapped interval. */
    CHECK(!AppleSocSleepGateLookDue(&gate, &look, 1240, model_hvc, &aura));
    CHECK(!AppleSocSleepGateLookRun(&gate, &look, model_hvc, model_wake, &aura, &raw));
    CHECK(op12 == 0 && raw == 0 && AppleSocSleepGateWake(&gate, &seen) == 0);

    /* 28: at once after a sleep, on every CPU until the LOOK ran; its record once. */
    aura.sleeps++;
    CHECK(AppleSocSleepGateLookDue(&gate, &look, 1251, model_hvc, &aura));
    CHECK(AppleSocSleepGateLookDue(&gate, &look, 1252, model_hvc, &aura));
    CHECK(AppleSocSleepGateWake(&gate, &seen) == 0);
    CHECK(AppleSocSleepGateLookRun(&gate, &look, model_hvc, model_wake, &aura, &raw));
    CHECK(raw == 0x101u && op12 == 1);
    CHECK(!AppleSocSleepGateLookRun(&gate, &look, model_hvc, model_wake, &aura, &raw)); /* 29 */
    CHECK(op12 == 1 && look.Sleeps == 1 && look.Looks == 3);
    CHECK(!AppleSocSleepGateLookDue(&gate, &look, 1253, model_hvc, &aura));
    CHECK(AppleSocSleepGateWake(&gate, &seen) == wake_word);
    CHECK(AppleSocSleepGateWake(&gate, &seen) == 0);

    /* 28: the next sleep's record is its own; one nobody could read is no record. */
    aura.sleeps++;
    wake_word = APPLE_SOC_SLEEP_WAKE_BUTTON;
    CHECK(AppleSocSleepGateLookRun(&gate, &look, model_hvc, model_wake, &aura, &raw));
    CHECK(AppleSocSleepGateWake(&gate, &seen) == 0);

    /* 25: a device is up again (the SMC, while a driver looks): LOOK goes on by time. */
    AppleSocSleepGateUp(&gate, APPLE_SOC_ROLE_SMC, gens[APPLE_SOC_ROLE_SMC]);
    CHECK(!aura.allowed && AppleSocSleepGateLooks(&gate));
    CHECK(AppleSocSleepGateLookDue(&gate, &look, 1502, model_hvc, &aura));

    /* 26: the epoch is over. */
    exit_epoch();
    CHECK(!AppleSocSleepGateLooks(&gate));
    CHECK(!AppleSocSleepGateLookDue(&gate, &look, 100000, model_hvc, &aura));

    /* 26: an Aura that cannot sleep the SoC promises no end to an idle wait. */
    setup(APPLE_SOC_ROLE_ALL);
    aura.has_generation = 0;
    AppleSocSleepGateLookStart(&gate, &look, 1000, model_hvc, &aura);
    enter();
    CHECK(!AppleSocSleepGateLooks(&gate));
    CHECK(!AppleSocSleepGateLookDue(&gate, &look, 100000, model_hvc, &aura));

    /* 26, 28: a PEP from before LOOK. */
    old = gate;
    old.Size = APPLE_SOC_SLEEP_GATE_BASE_SIZE;
    old.GenerationValid = 1;
    old.WakeGeneration = 77;
    CHECK(old.EpochActive && !AppleSocSleepGateLooks(&old));
    CHECK(AppleSocSleepGateWake(&old, &seen) == 0 && AppleSocSleepGateWake(NULL, &seen) == 0);
}

int
main(void)
{
    test_look();
    test_others_down();
    test_decide_table();
    test_required_from_adt();
    test_standby_sleep_capability_policy();
    test_allow_after_last_vote_only();
    test_silent_role_keeps_gate_shut();
    test_epoch_start_clears_votes();
    test_up_revokes_and_regrants();
    test_up_during_allow();
    test_bit_clears_during_allow();
    test_seq_moves_with_votes_unchanged();
    test_no_generation_no_allow();
    test_refused_allow_is_retried();
    test_no_gate();
    test_up_tells_cold_from_warm();
    test_exit_forgets();
    if (failures != 0) {
        printf("AppleSocSleepGateCore: %d failure(s)\n", failures);
        return 1;
    }
    printf("AppleSocSleepGateCore: all tests passed\n");
    return 0;
}
