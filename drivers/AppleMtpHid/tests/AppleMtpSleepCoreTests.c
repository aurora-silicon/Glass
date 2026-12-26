/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Host tests for AppleMtpSleepCore.c, one or more per failure mode M1..M17 of
 * its header. The world is a model: Aura's op 8 word moves on a "tick" between
 * two steps, the MTP answers or does not, and every call is logged in order.
 *
 * Checked after every step: a vote stands only in the Down state, with the AP
 * idle and the channel held; an awake MTP has no hold, no vote, the AP on
 * asked for, and is owed no HOST_STATE AWAKE.
 */

#include "../AppleMtpProtocol.h"
#include "../AppleMtpSleepCore.h"

#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(cond)                                                \
    do {                                                           \
        if (!(cond)) {                                             \
            printf("FAIL %s:%d: %s\n", __func__, __LINE__, #cond); \
            failures++;                                            \
        }                                                          \
    } while (0)

enum { ANSWER, SILENT, REFUSE };

static struct world {
    /* Aura */
    uint64_t wish, want;
    int idle, waiting, pending;
    int refuse_op8;
    int mtp;       /* ANSWER or SILENT to the notices */
    int wake_dead; /* AP on is never answered */
    /* this driver's side */
    int busy; /* a command outstanding */
    int held, voted;
    int host_tx_full, host;
    char log[256];
    unsigned idles;
} w;

static APPLE_MTP_SLEEP s;
static APPLE_MTP_SLEEP_INPUTS in;
static APPLE_MTP_SLEEP_NEXT next;

static void
note(const char *what)
{
    if (strlen(w.log) + strlen(what) + 2u < sizeof(w.log)) {
        if (w.log[0] != 0)
            strcat(w.log, " ");
        strcat(w.log, what);
    }
}

static int
hold(void *c, int take)
{
    (void)c;
    if (take) {
        if (w.busy)
            return 0;
        CHECK(!w.held);
        w.held = 1;
        note("hold");
        return 1;
    }
    CHECK(w.held);
    w.held = 0;
    note("free");
    return 1;
}

static uint64_t
word(void)
{
    return APPLE_MTP_AP_WORD_ACCEPTED | (w.idle ? APPLE_MTP_AP_WORD_IDLE : 0u) |
           (w.waiting ? APPLE_MTP_AP_WORD_WAITING : 0u) |
           (w.pending ? APPLE_MTP_AP_WORD_PENDING : 0u) | (w.want << 4);
}

static uint64_t
ap_power(void *c, uint64_t want)
{
    (void)c;
    if (want == APPLE_MTP_AP_POWER_IDLE) {
        if (w.refuse_op8)
            return 0;
        if (w.wish != want) {
            note("idle");
            w.idles++;
        }
        w.wish = want;
    } else if (want == APPLE_MTP_AP_POWER_ON) {
        CHECK(!w.voted); /* M12 */
        if (w.wish != want)
            note("on");
        w.wish = want;
    }
    return word();
}

/* Aura's poller between two steps. */
static void
tick(void)
{
    if (w.wake_dead && w.wish == APPLE_MTP_AP_POWER_ON && w.idle)
        return;
    w.want = w.wish;
    if (w.waiting) {
        w.waiting = 0;
        if (w.mtp == SILENT)
            w.pending = 1;
        else
            w.idle = w.want == APPLE_MTP_AP_POWER_IDLE;
        return;
    }
    if (w.pending)
        return;
    if ((w.want == APPLE_MTP_AP_POWER_IDLE) != (w.idle != 0))
        w.waiting = 1;
}

static int
host_state(void *c, uint8_t state)
{
    (void)c;
    CHECK(w.held);
    if (w.host_tx_full) {
        note("full");
        return 0;
    }
    note(state == APPLE_MTP_HOST_STATE_SLEEP ? "sleep" : "awake");
    in.Host = AppleMtpHostNone;
    return 1;
}

static void
vote(void *c, int down)
{
    (void)c;
    CHECK(w.voted != down);
    w.voted = down;
    note(down ? "vote" : "unvote");
}

static const APPLE_MTP_SLEEP_OPS ops = { hold, ap_power, host_state, vote };

static void
step(unsigned ms)
{
    in.Now += APPLE_MTP_SLEEP_MS(ms);
    next = AppleMtpSleepStep(&s, &in, &ops, &w);
    CHECK(w.voted == (s.State == AppleMtpSleepDown));
    if (w.voted)
        CHECK(w.idle && w.held);
    if (s.State == AppleMtpSleepAwake) {
        CHECK(!w.held && !w.voted && !s.HostAsleep);
        CHECK(w.wish != APPLE_MTP_AP_POWER_IDLE);
    } else {
        CHECK(w.held);
    }
    if (s.State == AppleMtpSleepWaking)
        CHECK(w.wish == APPLE_MTP_AP_POWER_ON); /* asked for at once */
    CHECK(s.State != AppleMtpSleepDown || /* M15, M7 */
          next == (in.OthersDown ? AppleMtpSleepNextLazy : AppleMtpSleepNextSlow));
    if (w.mtp == ANSWER || w.want == w.wish || !w.waiting)
        tick();
    if (w.host == ANSWER)
        in.Host = AppleMtpHostTaken;
    else if (w.host == REFUSE)
        in.Host = AppleMtpHostRefused;
}

static void
setup(void)
{
    memset(&w, 0, sizeof(w));
    memset(&s, 0, sizeof(s));
    memset(&in, 0, sizeof(in));
    in.Now = APPLE_MTP_SLEEP_MS(1000000);
    in.Enabled = 1;
    in.Generation = (1ull << 63) | 7u;
}

static void
epoch(void)
{
    in.EpochActive = 1;
    in.Epoch++;
    in.OthersDown = 1;
}

/* Steps as the caller would until the state is reached; 0 if it is not. */
static int
run_to(APPLE_MTP_SLEEP_STATE state, unsigned limit)
{
    while (limit-- != 0u) {
        step(next == AppleMtpSleepNextPoll ? 20u : 500u);
        if (s.State == state)
            return 1;
    }
    return 0;
}

static void
go_down(void)
{
    setup();
    epoch();
    CHECK(run_to(AppleMtpSleepDown, 40));
    CHECK(strcmp(w.log, "hold idle sleep vote") == 0);
    w.log[0] = 0;
}

static void
back(APPLE_MTP_SLEEP_REASON reason)
{
    CHECK(s.LastReason == reason);
    CHECK(run_to(AppleMtpSleepAwake, 20));
    CHECK(strcmp(w.log, "unvote on awake free") == 0);
    CHECK(w.want == APPLE_MTP_AP_POWER_ON && !w.idle);
    w.log[0] = 0;
}

/* M1, M6, M10, M12: the whole way down and back, in Linux's order. */
static void
test_order(void)
{
    go_down();
    CHECK(s.Idles == 1 && s.Downs == 1);
    in.EpochActive = 0;
    in.OthersDown = 0;
    step(500);
    CHECK(s.State == AppleMtpSleepWaking && next == AppleMtpSleepNextPoll);
    back(AppleMtpSleepReasonEpoch);
    CHECK(s.HostFailures == 0 && s.WakeTimeouts == 0);
    step(500);
    CHECK(next == AppleMtpSleepNextEvent); /* M15: no epoch, no timer */
    CHECK(w.log[0] == 0);
}

/* M17, M1: off, no epoch, another role up, stopping: nothing at all is done. */
static void
test_not_wanted(void)
{
    unsigned i;

    setup();
    epoch();
    in.Enabled = 0;
    for (i = 0; i < 40; i++)
        step(500);
    CHECK(next == AppleMtpSleepNextEvent);
    setup();
    in.OthersDown = 1;
    for (i = 0; i < 40; i++)
        step(500);
    CHECK(next == AppleMtpSleepNextEvent && w.log[0] == 0);
    setup();
    epoch();
    in.OthersDown = 0;
    for (i = 0; i < 40; i++)
        step(500);
    CHECK(next == AppleMtpSleepNextSlow && w.log[0] == 0);
    in.OthersDown = 1;
    in.Stopping = 1;
    for (i = 0; i < 40; i++)
        step(500);
    CHECK(w.log[0] == 0 && next == AppleMtpSleepNextEvent);
}

/* M6: five quiet seconds from the epoch, from a key, and from the way back. */
static void
test_quiet(void)
{
    setup();
    epoch();
    step(60000); /* the first look at the epoch, however late */
    CHECK(s.State == AppleMtpSleepAwake);
    step(4999);
    CHECK(s.State == AppleMtpSleepAwake);
    in.Activity++;
    step(0);
    step(4999);
    CHECK(s.State == AppleMtpSleepAwake);
    step(1);
    CHECK(s.State == AppleMtpSleepIdling);

    go_down();
    in.Activity++;
    step(0);
    back(AppleMtpSleepReasonActivity);
    step(4999);
    CHECK(s.State == AppleMtpSleepAwake && w.log[0] == 0);
    step(1);
    CHECK(s.State == AppleMtpSleepIdling);
    CHECK(s.ActivityBacks == 1);
    in.Activity++; /* M12: the vote of the last time is not taken back twice */
    step(0);
    CHECK(s.State == AppleMtpSleepWaking);

    /* The display on and off again in one epoch: quiet from the second time. */
    setup();
    epoch();
    step(500);
    in.EpochActive = 0;
    step(60000);
    in.EpochActive = 1;
    step(0);
    step(4999);
    CHECK(s.State == AppleMtpSleepAwake);
    step(1);
    CHECK(s.State == AppleMtpSleepIdling);
}

/* M2: a refusal leaves nothing behind and is not repeated in this epoch. */
static void
test_refused(void)
{
    unsigned i;

    setup();
    epoch();
    w.refuse_op8 = 1;
    for (i = 0; i < 100; i++)
        step(500);
    CHECK(s.State == AppleMtpSleepAwake && s.Refused == 1 && s.Idles == 1);
    CHECK(strcmp(w.log, "hold free") == 0);
    CHECK(s.LastReason == AppleMtpSleepReasonRefused);
    CHECK(next == AppleMtpSleepNextEvent); /* nothing left to do in this epoch */
    w.refuse_op8 = 0;
    epoch();
    CHECK(run_to(AppleMtpSleepDown, 40));
}

/* M3: no answer. One idle only, never a vote, AP on asked for, over for this epoch. */
static void
test_idle_unanswered(void)
{
    unsigned i;

    setup();
    epoch();
    w.mtp = SILENT;
    CHECK(run_to(AppleMtpSleepIdling, 40));
    CHECK(run_to(AppleMtpSleepWaking, 5)); /* PENDING says so; no need for the bound */
    CHECK(s.LastReason == AppleMtpSleepReasonNoAnswer);
    for (i = 0; i < 400; i++)
        step(500);
    CHECK(s.State == AppleMtpSleepAwake);
    CHECK(strcmp(w.log, "hold idle on free") == 0);
    CHECK(s.NoAnswer == 1 && w.idles == 1 && s.Downs == 0);
    CHECK(s.WakeTimeouts == 1); /* M13: still PENDING in Aura */

    /* An Aura whose poller does not run: the bound, not for ever. */
    setup();
    epoch();
    CHECK(run_to(AppleMtpSleepIdling, 40));
    w.waiting = 0;
    w.want = 0;
    in.Now += APPLE_MTP_SLEEP_MS(1990);
    next = AppleMtpSleepStep(&s, &in, &ops, &w);
    CHECK(s.State == AppleMtpSleepIdling && next == AppleMtpSleepNextPoll);
    in.Now += APPLE_MTP_SLEEP_MS(10);
    next = AppleMtpSleepStep(&s, &in, &ops, &w);
    CHECK(s.State == AppleMtpSleepWaking && s.NoAnswer == 1);

    /* Aura's epoch ended under the wish: word 0, at once. */
    setup();
    epoch();
    CHECK(run_to(AppleMtpSleepIdling, 40));
    w.refuse_op8 = 1;
    step(20);
    CHECK(s.State == AppleMtpSleepWaking && s.NoAnswer == 1);

    /* A step that comes a minute late finds the answer, not a missed sleep (M9). */
    setup();
    epoch();
    CHECK(run_to(AppleMtpSleepIdling, 40));
    step(20);
    step(60000);
    CHECK(s.State == AppleMtpSleepHost && s.NoCommits == 0);
}

/* M3: IDLE counts only as the answer to this wish, with nothing on its way. */
static void
test_idle_word(void)
{
    setup();
    epoch();
    CHECK(run_to(AppleMtpSleepIdling, 40));
    w.idle = 1;
    w.waiting = 1;
    w.want = APPLE_MTP_AP_POWER_IDLE;
    next = AppleMtpSleepStep(&s, &in, &ops, &w);
    CHECK(s.State == AppleMtpSleepIdling);
    w.waiting = 0;
    w.want = APPLE_MTP_AP_POWER_ON;
    next = AppleMtpSleepStep(&s, &in, &ops, &w);
    CHECK(s.State == AppleMtpSleepIdling);
    w.want = APPLE_MTP_AP_POWER_IDLE;
    w.idle = 0; /* Aura could not send it yet */
    next = AppleMtpSleepStep(&s, &in, &ops, &w);
    CHECK(s.State == AppleMtpSleepIdling);
    w.idle = 1;
    next = AppleMtpSleepStep(&s, &in, &ops, &w);
    CHECK(s.State == AppleMtpSleepHost);
}

/* M4: each way HOST_STATE SLEEP fails still votes; AWAKE only where it may have been taken. */
static void
test_host_failures(void)
{
    setup();
    epoch();
    w.host_tx_full = 1;
    CHECK(run_to(AppleMtpSleepDown, 40));
    w.host_tx_full = 0;
    CHECK(s.HostFailures == 1);
    in.Activity++;
    CHECK(run_to(AppleMtpSleepAwake, 20));
    CHECK(strcmp(w.log, "hold idle full vote unvote on free") == 0);

    setup();
    epoch();
    w.host = REFUSE;
    CHECK(run_to(AppleMtpSleepDown, 40));
    CHECK(s.HostFailures == 1);
    in.Activity++;
    CHECK(run_to(AppleMtpSleepAwake, 20));
    CHECK(strcmp(w.log, "hold idle sleep vote unvote on free") == 0);

    setup();
    epoch();
    w.host = SILENT;
    CHECK(run_to(AppleMtpSleepHost, 40));
    step(999);
    CHECK(s.State == AppleMtpSleepHost && next == AppleMtpSleepNextPoll);
    step(1);
    CHECK(s.State == AppleMtpSleepDown && s.HostFailures == 1);
    in.Activity++;
    CHECK(run_to(AppleMtpSleepAwake, 20));
    CHECK(strcmp(w.log, "hold idle sleep vote unvote on awake free") == 0);

    /* AWAKE itself not sent: counted, and the keyboard's channel is given back. */
    go_down();
    w.host_tx_full = 1;
    in.Activity++;
    CHECK(run_to(AppleMtpSleepAwake, 20));
    CHECK(s.HostFailures == 1);
}

/* M5, M10, M11, M17: every reason to turn back, from every state on the way down. */
static void
test_turn_back_everywhere(void)
{
    static const APPLE_MTP_SLEEP_STATE at[] = { AppleMtpSleepIdling, AppleMtpSleepHost,
                                                AppleMtpSleepDown };
    static const char *const log[] = { "hold idle on free", "hold idle sleep on awake free",
                                       "hold idle sleep vote unvote on awake free" };
    unsigned i, why;

    for (i = 0; i < 3; i++)
        for (why = 0; why < 5; why++) {
            APPLE_MTP_SLEEP_REASON want = AppleMtpSleepReasonNone;

            setup();
            epoch();
            w.host = i == 1 ? SILENT : ANSWER;
            CHECK(run_to(at[i], 40));
            switch (why) {
            case 0: in.Activity++; want = AppleMtpSleepReasonActivity; break;
            case 1: in.EpochActive = 0; want = AppleMtpSleepReasonEpoch; break;
            case 2: in.Epoch++; want = AppleMtpSleepReasonEpoch; break; /* M10: over and back */
            case 3: in.Stopping = 1; want = AppleMtpSleepReasonStop; break;
            default: in.Enabled = 0; want = AppleMtpSleepReasonStop; break;
            }
            step(0);
            CHECK(s.State == AppleMtpSleepWaking || s.State == AppleMtpSleepAwake);
            CHECK(s.LastReason == want);
            CHECK(run_to(AppleMtpSleepAwake, 20) || s.State == AppleMtpSleepAwake);
            CHECK(strcmp(w.log, log[i]) == 0);
        }
}

/* M7: a role that comes up for a moment is let pass; one that stays up is not. */
static void
test_others(void)
{
    go_down();
    in.OthersDown = 0;
    step(500);
    step(1499);
    CHECK(s.State == AppleMtpSleepDown);
    in.OthersDown = 1;
    step(500);
    in.OthersDown = 0; /* counts from here, not from the first time */
    step(500);
    step(1999);
    CHECK(s.State == AppleMtpSleepDown);
    step(1);
    CHECK(s.State == AppleMtpSleepWaking && s.OthersBacks == 1);
    back(AppleMtpSleepReasonOthers);
    /* Not a failure of the MTP's: it goes down again once they do. */
    in.OthersDown = 1;
    CHECK(run_to(AppleMtpSleepIdling, 60));
    in.OthersDown = 0; /* and what was up then does not count now */
    step(20);
    CHECK(s.State != AppleMtpSleepWaking);
    in.OthersDown = 1;
    CHECK(run_to(AppleMtpSleepDown, 60));
}

/* M8: a SoC sleep brings the MTP back at once, and it may go down again later. */
static void
test_slept(void)
{
    go_down();
    in.Generation++;
    step(3600000u);
    CHECK(s.Slept == 1);
    CHECK(s.NoCommits == 0);
    back(AppleMtpSleepReasonSlept);
    CHECK(run_to(AppleMtpSleepDown, 40));
    CHECK(s.Downs == 2);
    step(500);
    CHECK(s.State == AppleMtpSleepDown); /* the new generation is this vote's */
}

/* M9: no sleep for 30 s; again after 30 s, 60 s ... 480 s, and a sleep resets it. */
static void
test_no_commit(void)
{
    static const unsigned waits[] = { 30, 60, 120, 240, 480, 480 };
    unsigned i;

    go_down();
    for (i = 0; i < sizeof(waits) / sizeof(waits[0]); i++) {
        step(29999);
        CHECK(s.State == AppleMtpSleepDown);
        step(1);
        CHECK(s.State == AppleMtpSleepWaking);
        back(AppleMtpSleepReasonNoCommit);
        CHECK(s.NoCommits == i + 1u);
        /* the wait counts from the way back's start, a few polls ago */
        step(waits[i] * 1000u - 500u);
        CHECK(s.State == AppleMtpSleepAwake && next == AppleMtpSleepNextSlow);
        CHECK(run_to(AppleMtpSleepDown, 8));
        w.log[0] = 0;
    }
    in.Generation++;
    step(10);
    back(AppleMtpSleepReasonSlept);
    CHECK(run_to(AppleMtpSleepDown, 40));
    w.log[0] = 0;
    step(30000);
    back(AppleMtpSleepReasonNoCommit);
    step(29000);
    CHECK(s.State == AppleMtpSleepAwake);
    CHECK(run_to(AppleMtpSleepDown, 8)); /* 30 s again, not 480 */
    w.log[0] = 0;

    /* A new epoch resets it too: only the quiet time is left. */
    step(30000);
    back(AppleMtpSleepReasonNoCommit);
    in.Epoch++;
    CHECK(run_to(AppleMtpSleepDown, 40));
    CHECK(s.Backoff == 0);
}

/* M13: AP on never answered: awake after 2 s all the same, and told so. */
static void
test_wake_bound(void)
{
    go_down();
    w.wake_dead = 1;
    in.Activity++;
    step(0);
    CHECK(s.State == AppleMtpSleepWaking);
    step(1999);
    CHECK(s.State == AppleMtpSleepWaking && next == AppleMtpSleepNextPoll);
    step(1);
    CHECK(s.State == AppleMtpSleepAwake && s.WakeTimeouts == 1);
    CHECK(strcmp(w.log, "unvote on awake free") == 0);
}

/* M13: each of Aura's bits alone keeps the wake waiting. */
static void
test_wake_word(void)
{
    unsigned i;

    for (i = 0; i < 5; i++) {
        go_down();
        w.wake_dead = 1;
        in.Activity++;
        step(0);
        w.idle = i == 0;
        w.waiting = i == 1;
        w.pending = i == 2;
        w.want = i == 3 ? APPLE_MTP_AP_POWER_IDLE : APPLE_MTP_AP_POWER_ON;
        in.Now += APPLE_MTP_SLEEP_MS(20);
        next = AppleMtpSleepStep(&s, &in, &ops, &w);
        CHECK((s.State == AppleMtpSleepAwake) == (i == 4));
    }
}

/* M14: an outstanding command keeps the MTP up, without a try counted. */
static void
test_hold(void)
{
    unsigned i;

    setup();
    epoch();
    w.busy = 1;
    for (i = 0; i < 40; i++)
        step(500);
    CHECK(s.State == AppleMtpSleepAwake && s.Idles == 0 && w.log[0] == 0);
    CHECK(next == AppleMtpSleepNextSlow);
    w.busy = 0;
    CHECK(run_to(AppleMtpSleepDown, 10));
}

/* M5: a frame during the way back does not send it round again. */
static void
test_activity_while_waking(void)
{
    go_down();
    in.Activity++;
    step(0);
    in.Activity++;
    back(AppleMtpSleepReasonActivity);
    CHECK(s.ActivityBacks == 1);
    step(4999);
    CHECK(s.State == AppleMtpSleepAwake);
}

int
main(void)
{
    test_order();
    test_not_wanted();
    test_quiet();
    test_refused();
    test_idle_unanswered();
    test_idle_word();
    test_host_failures();
    test_turn_back_everywhere();
    test_others();
    test_slept();
    test_no_commit();
    test_wake_bound();
    test_wake_word();
    test_hold();
    test_activity_while_waking();
    if (failures != 0) {
        printf("AppleMtpSleepCore: %d failure(s)\n", failures);
        return 1;
    }
    printf("AppleMtpSleepCore: all tests passed\n");
    return 0;
}
