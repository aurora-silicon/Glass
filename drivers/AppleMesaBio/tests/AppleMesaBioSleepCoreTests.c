/* SPDX-License-Identifier: MIT */
/*
 * Host tests for AppleMesaBioSleepCore.c, for the failure modes B1.. of its
 * header that the core answers. The world is a model of the sensor, the mailbox
 * and the vote; every call is logged in order.
 *
 * Checked at every call: nothing but the vote itself touches the SEP while the
 * vote stands, and a vote is given only with the sensor parked and the mailbox
 * quiet.
 */

#include "../AppleMesaBioSleepCore.h"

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

static struct world {
    int parked, voted;
    int mail;        /* a message waits */
    int noisy;       /* the SEP goes on sending: never quiet */
    int mail_at_vote; /* a message arrives between the drain and the vote */
    int refuse_park;
    char log[256];
} w;

static APPLE_MESA_SLEEP s;
static APPLE_MESA_SLEEP_INPUTS in;
static APPLE_MESA_SLEEP_NEXT next;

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
park(void *c)
{
    (void)c;
    CHECK(!w.parked && !w.voted);
    CHECK(!in.Busy);
    if (w.refuse_park) {
        note("refused");
        return 0;
    }
    w.parked = 1;
    note("park");
    return 1;
}

static int
drain(void *c)
{
    (void)c;
    CHECK(w.parked && !w.voted);
    if (w.noisy) {
        note("noisy");
        return 0;
    }
    w.mail = 0;
    note("drain");
    return 1;
}

static int
mail_waiting(void *c)
{
    (void)c;
    return w.mail;
}

static void
vote(void *c, int down)
{
    (void)c;
    CHECK(w.voted != down);
    if (down) {
        CHECK(w.parked && !w.mail);
        w.mail = w.mail_at_vote;
        w.mail_at_vote = 0;
    }
    w.voted = down;
    note(down ? "vote" : "back");
}

static void
unpark(void *c)
{
    (void)c;
    CHECK(w.parked && !w.voted);
    w.parked = 0;
    note("unpark");
}

static const APPLE_MESA_SLEEP_OPS ops = {park, drain, mail_waiting, vote, unpark};

static void
consistent(void)
{
    CHECK(w.voted == (s.State == AppleMesaSleepDown));
    CHECK(w.parked == (s.State != AppleMesaSleepAwake));
}

static void
step(int ms)
{
    in.Now += (int64_t)ms * 10000;
    next = AppleMesaSleepStep(&s, &in, &ops, NULL);
    consistent();
}

static void
setup(void)
{
    memset(&w, 0, sizeof(w));
    memset(&s, 0, sizeof(s));
    memset(&in, 0, sizeof(in));
    in.Now = 1000;
    in.Enabled = 1;
    in.DisplayOn = 1;
    in.Generation = 7;
    step(0);
    CHECK(next == AppleMesaSleepNextEvent);
}

static void
dark_epoch(void)
{
    in.DisplayOn = 0;
    in.EpochActive = 1;
    in.Epoch++;
    step(1);
}

static void
down(void)
{
    setup();
    dark_epoch();
    step(5000);
    CHECK(s.State == AppleMesaSleepDown);
    CHECK(strcmp(w.log, "park drain vote") == 0);
    w.log[0] = 0;
}

/* B5, B11: quiet first, then down, and no timer that wakes a CPU after that. */
static void
test_down_after_quiet(void)
{
    setup();
    step(60000);
    in.DisplayOn = 0;
    step(1);
    step(60000);
    CHECK(s.State == AppleMesaSleepAwake); /* dark, but no epoch */
    in.DisplayOn = 1;
    in.EpochActive = 1;
    in.Epoch++;
    step(1);
    step(60000);
    CHECK(next == AppleMesaSleepNextEvent && w.log[0] == 0); /* the display is on */

    in.DisplayOn = 0; /* the quiet time starts here, not at the epoch */
    step(1);
    CHECK(next == AppleMesaSleepNextSlow);
    step(4999);
    CHECK(next == AppleMesaSleepNextSlow && s.State == AppleMesaSleepAwake);
    step(1);
    CHECK(s.State == AppleMesaSleepDown && next == AppleMesaSleepNextLazy);
    CHECK(strcmp(w.log, "park drain vote") == 0);
    step(500);
    CHECK(next == AppleMesaSleepNextLazy);
    CHECK(strcmp(w.log, "park drain vote") == 0);

    /* A request in between starts the quiet time again, also one for no hardware. */
    setup();
    dark_epoch();
    step(4000);
    CHECK(AppleMesaSleepUse(&s, in.Now, 0, &ops, NULL) == 0);
    step(4999);
    CHECK(s.State == AppleMesaSleepAwake);
    step(1);
    CHECK(s.State == AppleMesaSleepDown);

    /* So does a new epoch while awake. */
    setup();
    dark_epoch();
    step(4000);
    dark_epoch();
    step(4000);
    CHECK(s.State == AppleMesaSleepAwake);
}

/* B2 */
static void
test_mail(void)
{
    /* Before the vote: never quiet, so never a vote. */
    setup();
    dark_epoch();
    w.noisy = 1;
    step(5000);
    step(500);
    CHECK(s.State == AppleMesaSleepParked && next == AppleMesaSleepNextLazy);
    CHECK(strcmp(w.log, "park noisy noisy") == 0);
    w.noisy = 0;
    step(500);
    CHECK(s.State == AppleMesaSleepDown);

    /* Between the drain and the vote. */
    setup();
    dark_epoch();
    w.mail_at_vote = 1;
    step(5000);
    CHECK(s.State == AppleMesaSleepParked && next == AppleMesaSleepNextLazy);
    step(500);
    CHECK(strcmp(w.log, "park drain vote back drain vote") == 0);
    CHECK(s.State == AppleMesaSleepDown && s.Mails == 1);

    /* While down: answered without getting the sensor back. */
    down();
    w.mail = 1;
    step(500);
    CHECK(strcmp(w.log, "back drain vote") == 0);
    CHECK(s.State == AppleMesaSleepDown && !w.mail);
}

/* B3 */
static void
test_use(void)
{
    down();
    CHECK(AppleMesaSleepUse(&s, in.Now, 0, &ops, NULL) == 0);
    consistent();
    CHECK(s.State == AppleMesaSleepDown && w.log[0] == 0);

    CHECK(AppleMesaSleepUse(&s, in.Now, 1, &ops, NULL) == 1);
    consistent();
    CHECK(strcmp(w.log, "back unpark") == 0 && s.State == AppleMesaSleepAwake);
    step(4999); /* B5 */
    CHECK(s.State == AppleMesaSleepAwake && next == AppleMesaSleepNextSlow);
    step(1);
    CHECK(s.State == AppleMesaSleepDown);

    /* Parked without a vote: no vote to take back. */
    setup();
    dark_epoch();
    w.noisy = 1;
    step(5000);
    CHECK(AppleMesaSleepUse(&s, in.Now, 1, &ops, NULL) == 1);
    CHECK(strcmp(w.log, "park noisy unpark") == 0);
}

/* B4 */
static void
test_busy(void)
{
    setup();
    in.Busy = 1;
    dark_epoch();
    step(60000);
    CHECK(s.State == AppleMesaSleepAwake && next == AppleMesaSleepNextLazy);
    in.Busy = 0;
    step(4999);
    CHECK(s.State == AppleMesaSleepAwake);
    step(1);
    CHECK(s.State == AppleMesaSleepDown);
}

/* B6, B7 */
static void
test_what_ends_the_park(void)
{
    down();
    in.EpochActive = 0;
    step(1);
    CHECK(s.State == AppleMesaSleepDown && next == AppleMesaSleepNextLazy);
    dark_epoch();
    CHECK(s.State == AppleMesaSleepDown && w.log[0] == 0);
    in.Epoch += 2; /* ended and started again, unseen */
    step(1);
    CHECK(s.State == AppleMesaSleepDown && w.log[0] == 0);

    in.DisplayOn = 1; /* with the epoch still active */
    step(1);
    CHECK(strcmp(w.log, "back unpark") == 0 && next == AppleMesaSleepNextEvent);

    down();
    in.Enabled = 0; /* the gate went away */
    step(1);
    CHECK(strcmp(w.log, "back unpark") == 0 && next == AppleMesaSleepNextEvent);
    step(60000);
    CHECK(s.State == AppleMesaSleepAwake);
}

/* The SoC slept: nothing changes here, it is counted once. */
static void
test_slept(void)
{
    down();
    in.Generation++;
    step(500);
    step(500);
    CHECK(s.State == AppleMesaSleepDown && s.Slept == 1 && w.log[0] == 0);
}

/* B10 */
static void
test_park_refused(void)
{
    setup();
    dark_epoch();
    w.refuse_park = 1;
    step(5000);
    CHECK(next == AppleMesaSleepNextEvent && s.State == AppleMesaSleepAwake);
    step(60000);
    CHECK(strcmp(w.log, "refused") == 0); /* once in this epoch */
    w.refuse_park = 0;
    dark_epoch();
    step(5000);
    CHECK(s.State == AppleMesaSleepDown);
}

/* B12 */
static void
test_stop(void)
{
    down();
    AppleMesaSleepLeave(&s, &ops, NULL);
    consistent();
    CHECK(strcmp(w.log, "back") == 0 && s.State == AppleMesaSleepParked);
    in.Stopping = 1;
    step(500);
    in.DisplayOn = 1;
    step(500);
    CHECK(strcmp(w.log, "back") == 0 && next == AppleMesaSleepNextEvent);
    in.Stopping = 0; /* started again, in the light */
    step(1);
    CHECK(strcmp(w.log, "back unpark") == 0);

    /* A step that sees Stopping before Leave does the same; Leave then has nothing to do. */
    down();
    in.Stopping = 1;
    step(1);
    CHECK(s.State == AppleMesaSleepParked);
    AppleMesaSleepLeave(&s, &ops, NULL);
    CHECK(strcmp(w.log, "back") == 0);

    /* Stopping while awake, quiet for long: no park. */
    setup();
    dark_epoch();
    in.Stopping = 1;
    step(60000);
    CHECK(s.State == AppleMesaSleepAwake && next == AppleMesaSleepNextEvent);
}

/* B13: the first request may carry a later time than the next step's. */
static void
test_clock(void)
{
    setup();
    dark_epoch();
    (void)AppleMesaSleepUse(&s, in.Now + 20000000, 0, &ops, NULL);
    step(1);
    CHECK(s.State == AppleMesaSleepAwake && next == AppleMesaSleepNextSlow);
    step(3600000);
    CHECK(s.State == AppleMesaSleepDown);
}

int
main(void)
{
    test_down_after_quiet();
    test_mail();
    test_use();
    test_busy();
    test_what_ends_the_park();
    test_slept();
    test_park_refused();
    test_stop();
    test_clock();
    if (failures != 0) {
        printf("AppleMesaBioSleepCoreTests: %d failed\n", failures);
        return 1;
    }
    printf("AppleMesaBioSleepCoreTests: all tests passed\n");
    return 0;
}
