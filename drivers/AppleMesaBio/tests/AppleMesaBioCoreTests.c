/* SPDX-License-Identifier: MIT */
/*
 * Host tests for the portable half of AppleMesaBio: the capture-result codec,
 * the {SID,finger} -> {faction,slot} index, the enrollment state machine, and
 * the stub backend that stands in for the SEP.
 *
 * These run on the build host (see run-host-tests.sh) because none of that code
 * touches NT, WDF or WinBio — which is the point of keeping it separate.
 */

#include "../AppleMesaBioCore.h"
#include "../AppleMesaBioBackend.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-mesa-bio: FAIL: %s\n", what);
        exit(1);
    }
}

static void checki(int got, int want, const char *what)
{
    if (got != want) {
        printf("apple-mesa-bio: FAIL: %s: got %d want %d\n", what, got, want);
        exit(1);
    }
}

static void checku(uint32_t got, uint32_t want, const char *what)
{
    if (got != want) {
        printf("apple-mesa-bio: FAIL: %s: got %" PRIu32 " want %" PRIu32 "\n",
               what, got, want);
        exit(1);
    }
}

/* Two plausible SIDs; only the bytes matter to the index. */
static const uint8_t SID_A[] = {
    1, 5, 0, 0, 0, 0, 0, 5, 21, 0, 0, 0, 0xAA, 0xBB, 0xCC, 0xDD, 0xF4, 0x01, 0, 0
};
static const uint8_t SID_B[] = {
    1, 5, 0, 0, 0, 0, 0, 5, 21, 0, 0, 0, 0xAA, 0xBB, 0xCC, 0xDD, 0xF5, 0x01, 0, 0
};

/* ANSI 381 finger positions, as WinBio's WINBIO_ANSI_381_POS_* would supply. */
#define FINGER_RH_INDEX 7u
#define FINGER_RH_THUMB 6u

/* ------------------------------------------------------------------ */
/* 1. capture-result codec                                             */
/* ------------------------------------------------------------------ */

static void test_result_codec(void)
{
    mesa_bio_result_t in, out;
    uint8_t           buf[MESA_BIO_RESULT_SIZE];
    uint8_t           small[MESA_BIO_RESULT_SIZE - 1];

    memset(&in, 0, sizeof(in));
    in.verdict       = MESA_BIO_VERDICT_MATCH;
    in.reject_detail = MESA_BIO_REJECT_NONE;
    in.slot          = 3;
    in.faction       = 0;
    in.sequence      = 0x11223344u;
    in.lockout_ms    = 0;
    in.captures_left = MESA_BIO_CAPTURES_UNKNOWN;

    checki(mesa_bio_result_encode(&in, buf, sizeof(buf)), (int)MESA_BIO_RESULT_SIZE,
           "encode returns the blob size");
    checki(mesa_bio_result_encode(&in, small, sizeof(small)), MESA_BIO_EINVAL,
           "encode refuses a short buffer");

    checki(mesa_bio_result_decode(buf, sizeof(buf), &out), MESA_BIO_OK, "decode ok");
    checki((int)out.verdict, (int)MESA_BIO_VERDICT_MATCH, "verdict survives");
    checku(out.slot, 3, "slot survives");
    checku(out.sequence, 0x11223344u, "sequence survives");
    checku(out.captures_left, MESA_BIO_CAPTURES_UNKNOWN, "captures_left survives");

    /* Little-endian on the wire regardless of host order. */
    checku(buf[0], 0x4Du, "magic byte 0");
    checku(buf[3], 0x4Fu, "magic byte 3");
    checku(buf[12], 0x44u, "sequence is little-endian");

    checki(mesa_bio_result_decode(buf, sizeof(buf) - 1, &out), MESA_BIO_EBADMSG,
           "decode refuses a truncated blob");

    buf[0] ^= 0xFFu;
    checki(mesa_bio_result_decode(buf, sizeof(buf), &out), MESA_BIO_EBADMSG,
           "decode refuses a bad magic");
    buf[0] ^= 0xFFu;

    buf[4] = 0x7F;
    checki(mesa_bio_result_decode(buf, sizeof(buf), &out), MESA_BIO_EBADMSG,
           "decode refuses a future version");

    /*
     * The two that matter for safety: a MATCH the engine adapter could not
     * attribute to any slot must never decode, or it would land on whatever
     * record happens to sit at slot 0.
     */
    (void)mesa_bio_result_encode(&in, buf, sizeof(buf));
    buf[8] = MESA_BIO_SLOT_NONE;
    checki(mesa_bio_result_decode(buf, sizeof(buf), &out), MESA_BIO_EBADMSG,
           "MATCH with no slot is rejected");
    buf[8] = MESA_BIO_MAX_SLOTS;
    checki(mesa_bio_result_decode(buf, sizeof(buf), &out), MESA_BIO_EBADMSG,
           "MATCH with an out-of-range slot is rejected");

    /* But a NO_MATCH legitimately carries no slot. */
    in.verdict = MESA_BIO_VERDICT_NO_MATCH;
    in.slot    = MESA_BIO_SLOT_NONE;
    (void)mesa_bio_result_encode(&in, buf, sizeof(buf));
    checki(mesa_bio_result_decode(buf, sizeof(buf), &out), MESA_BIO_OK,
           "NO_MATCH with no slot decodes");

    (void)mesa_bio_result_encode(&in, buf, sizeof(buf));
    buf[6] = 0x40;
    checki(mesa_bio_result_decode(buf, sizeof(buf), &out), MESA_BIO_EBADMSG,
           "unknown verdict is rejected");
}

/* ------------------------------------------------------------------ */
/* 2. index                                                            */
/* ------------------------------------------------------------------ */

static void test_index_basics(void)
{
    mesa_bio_index_t         ix;
    const mesa_bio_record_t *rec;
    uint32_t                 gen;

    mesa_bio_index_init(&ix);
    check(mesa_bio_index_count(&ix) == 0, "fresh index is empty");
    checku(mesa_bio_index_free_slot(&ix, 0), 0, "first free slot is 0");

    gen = ix.generation;
    checki(mesa_bio_index_add(&ix, SID_A, sizeof(SID_A), FINGER_RH_INDEX, 0, 0),
           MESA_BIO_OK, "add first record");
    check(ix.generation != gen, "generation advances on mutation");
    check(mesa_bio_index_count(&ix) == 1, "count is 1");
    checku(mesa_bio_index_free_slot(&ix, 0), 1, "slot 0 is now taken");

    rec = mesa_bio_index_find(&ix, SID_A, sizeof(SID_A), FINGER_RH_INDEX);
    check(rec != NULL, "find by subject");
    checku(rec->slot, 0, "found record points at slot 0");

    check(mesa_bio_index_find(&ix, SID_A, sizeof(SID_A), FINGER_RH_THUMB) == NULL,
          "a different finger of the same user is a different record");
    check(mesa_bio_index_find(&ix, SID_B, sizeof(SID_B), FINGER_RH_INDEX) == NULL,
          "a different user is a different record");

    rec = mesa_bio_index_find_slot(&ix, 0, 0);
    check(rec != NULL && rec->sid_len == sizeof(SID_A), "reverse lookup by slot");
    check(mesa_bio_index_find_slot(&ix, 0, 4) == NULL, "empty slot resolves to nobody");
    check(mesa_bio_index_find_slot(&ix, 1, 0) == NULL,
          "the same slot in another faction is a different template");

    /* Same identity, same finger, twice. */
    checki(mesa_bio_index_add(&ix, SID_A, sizeof(SID_A), FINGER_RH_INDEX, 0, 1),
           MESA_BIO_EEXIST, "duplicate {sid,finger} refused");
    /* Two identities cannot share one enclave slot. */
    checki(mesa_bio_index_add(&ix, SID_B, sizeof(SID_B), FINGER_RH_INDEX, 0, 0),
           MESA_BIO_EEXIST, "slot collision refused");

    checki(mesa_bio_index_add(&ix, SID_B, sizeof(SID_B), FINGER_RH_INDEX, 0,
                              MESA_BIO_MAX_SLOTS),
           MESA_BIO_EINVAL, "out-of-range slot refused");
    checki(mesa_bio_index_add(&ix, SID_B, 0, FINGER_RH_INDEX, 0, 1),
           MESA_BIO_EINVAL, "empty SID refused");
}

static void test_index_removal(void)
{
    mesa_bio_index_t ix;

    mesa_bio_index_init(&ix);
    checki(mesa_bio_index_add(&ix, SID_A, sizeof(SID_A), FINGER_RH_INDEX, 0, 0),
           MESA_BIO_OK, "add A/index");
    checki(mesa_bio_index_add(&ix, SID_A, sizeof(SID_A), FINGER_RH_THUMB, 0, 1),
           MESA_BIO_OK, "add A/thumb");
    checki(mesa_bio_index_add(&ix, SID_B, sizeof(SID_B), FINGER_RH_INDEX, 0, 2),
           MESA_BIO_OK, "add B/index");

    checki(mesa_bio_index_remove(&ix, SID_A, sizeof(SID_A), FINGER_RH_INDEX),
           MESA_BIO_OK, "remove one record");
    checki(mesa_bio_index_remove(&ix, SID_A, sizeof(SID_A), FINGER_RH_INDEX),
           MESA_BIO_ENOENT, "removing it twice is ENOENT");
    check(mesa_bio_index_count(&ix) == 2, "count after removal");
    checku(mesa_bio_index_free_slot(&ix, 0), 0, "freed slot is reusable");

    check(mesa_bio_index_remove_sid(&ix, SID_A, sizeof(SID_A)) == 1,
          "remove_sid drops the user's remaining finger");
    check(mesa_bio_index_count(&ix) == 1, "B's record survives");
    check(mesa_bio_index_remove_sid(&ix, SID_A, sizeof(SID_A)) == 0,
          "remove_sid on an absent user removes nothing");
}

static void test_index_enumeration(void)
{
    mesa_bio_index_t         ix;
    const mesa_bio_record_t *rec;
    size_t                   cursor = 0;
    size_t                   seen = 0;

    mesa_bio_index_init(&ix);
    (void)mesa_bio_index_add(&ix, SID_A, sizeof(SID_A), FINGER_RH_INDEX, 0, 0);
    (void)mesa_bio_index_add(&ix, SID_A, sizeof(SID_A), FINGER_RH_THUMB, 0, 1);
    (void)mesa_bio_index_add(&ix, SID_B, sizeof(SID_B), FINGER_RH_INDEX, 0, 2);

    /* Remove the middle one: enumeration must skip the hole, not stop at it. */
    (void)mesa_bio_index_remove(&ix, SID_A, sizeof(SID_A), FINGER_RH_THUMB);

    while ((rec = mesa_bio_index_next(&ix, &cursor)) != NULL) {
        check(rec->in_use != 0, "enumeration yields only live records");
        seen++;
    }
    check(seen == 2, "enumeration skips holes and ends");

    cursor = 0;
    check(mesa_bio_index_next(NULL, &cursor) == NULL, "NULL index enumerates to nothing");
}

static void test_index_capacity(void)
{
    mesa_bio_index_t ix;
    uint8_t          sid[sizeof(SID_A)];
    uint8_t          i;

    mesa_bio_index_init(&ix);
    memcpy(sid, SID_A, sizeof(sid));

    /* Five distinct users, one finger each, exhausts the enclave's slots. */
    for (i = 0; i < MESA_BIO_MAX_SLOTS; i++) {
        sid[sizeof(sid) - 4] = i;
        checki(mesa_bio_index_add(&ix, sid, sizeof(sid), FINGER_RH_INDEX, 0, i),
               MESA_BIO_OK, "fill a slot");
    }
    checku(mesa_bio_index_free_slot(&ix, 0), MESA_BIO_SLOT_NONE,
           "no free slot once all five are used");
    checku(mesa_bio_index_free_slot(&ix, 1), 0,
          "a second faction has its own five slots");
}

/* ------------------------------------------------------------------ */
/* 3. enrollment state machine                                         */
/* ------------------------------------------------------------------ */

static mesa_bio_result_t make_result(mesa_bio_verdict_t v, uint32_t left, uint8_t reject)
{
    mesa_bio_result_t r;

    memset(&r, 0, sizeof(r));
    r.verdict       = v;
    r.captures_left = left;
    r.reject_detail = reject;
    r.slot          = MESA_BIO_SLOT_NONE;
    return r;
}

static void test_enroll_flow(void)
{
    mesa_bio_index_t  ix;
    mesa_bio_enroll_t e;
    mesa_bio_result_t r;
    uint32_t          i;

    mesa_bio_index_init(&ix);
    memset(&e, 0, sizeof(e));

    checki(mesa_bio_enroll_begin(&e, &ix, 0, 0), MESA_BIO_EINVAL,
           "a zero capture target is invalid");
    checki(mesa_bio_enroll_begin(&e, &ix, 0, 4), MESA_BIO_OK, "begin reserves a slot");
    checku(e.slot, 0, "first session reserves slot 0");
    checki((int)e.state, (int)MESA_BIO_ENROLL_NEED_MORE, "session is open");
    checki(mesa_bio_enroll_begin(&e, &ix, 0, 4), MESA_BIO_EBUSY,
           "a second session is refused");

    /* A bad touch records the reject detail and does not count. */
    r = make_result(MESA_BIO_VERDICT_RETRY, MESA_BIO_CAPTURES_UNKNOWN,
                    MESA_BIO_REJECT_TOO_FAST);
    checki(mesa_bio_enroll_accept(&e, &r), MESA_BIO_OK, "retry accepted");
    checku(e.accepted, 0, "retry does not advance progress");
    checku(e.last_reject, MESA_BIO_REJECT_TOO_FAST, "reject detail is kept for the UI");

    /* A rejection with no detail still tells the user something. */
    r = make_result(MESA_BIO_VERDICT_NO_MATCH, MESA_BIO_CAPTURES_UNKNOWN,
                    MESA_BIO_REJECT_NONE);
    (void)mesa_bio_enroll_accept(&e, &r);
    checku(e.last_reject, MESA_BIO_REJECT_POOR_QUALITY,
           "a detail-less rejection becomes POOR_QUALITY");

    for (i = 0; i < 4; i++) {
        r = make_result(MESA_BIO_VERDICT_MATCH, MESA_BIO_CAPTURES_UNKNOWN, 0);
        checki(mesa_bio_enroll_accept(&e, &r), MESA_BIO_OK, "good touch accepted");
    }
    checki((int)e.state, (int)MESA_BIO_ENROLL_READY, "four good touches complete it");
    checku(e.last_reject, MESA_BIO_REJECT_NONE, "a good touch clears the reject");

    checki(mesa_bio_enroll_commit(&e, &ix, SID_A, sizeof(SID_A), FINGER_RH_INDEX),
           MESA_BIO_OK, "commit binds the identity");
    checki((int)e.state, (int)MESA_BIO_ENROLL_IDLE, "session closes on commit");
    check(mesa_bio_index_find(&ix, SID_A, sizeof(SID_A), FINGER_RH_INDEX) != NULL,
          "the record is in the index");
}

static void test_enroll_enclave_drives_the_count(void)
{
    mesa_bio_index_t  ix;
    mesa_bio_enroll_t e;
    mesa_bio_result_t r;

    mesa_bio_index_init(&ix);
    memset(&e, 0, sizeof(e));
    checki(mesa_bio_enroll_begin(&e, &ix, 0, 8), MESA_BIO_OK, "begin with a local target of 8");

    /* The enclave says it only wants two more; that replaces our guess. */
    r = make_result(MESA_BIO_VERDICT_MATCH, 2, 0);
    (void)mesa_bio_enroll_accept(&e, &r);
    checku(e.required, 3, "required = accepted + captures_left");
    checki((int)e.state, (int)MESA_BIO_ENROLL_NEED_MORE, "still not done");

    r = make_result(MESA_BIO_VERDICT_MATCH, 1, 0);
    (void)mesa_bio_enroll_accept(&e, &r);
    checki((int)e.state, (int)MESA_BIO_ENROLL_NEED_MORE, "one to go");

    r = make_result(MESA_BIO_VERDICT_MATCH, 0, 0);
    (void)mesa_bio_enroll_accept(&e, &r);
    checki((int)e.state, (int)MESA_BIO_ENROLL_READY, "zero remaining ends it");
    checku(e.accepted, 3, "three good touches, not eight");
}

static void test_enroll_failures(void)
{
    mesa_bio_index_t  ix;
    mesa_bio_enroll_t e;
    mesa_bio_result_t r;
    uint8_t           sid[sizeof(SID_A)];
    uint8_t           i;

    /* Lockout aborts the session. */
    mesa_bio_index_init(&ix);
    memset(&e, 0, sizeof(e));
    (void)mesa_bio_enroll_begin(&e, &ix, 0, 2);
    r = make_result(MESA_BIO_VERDICT_LOCKOUT, MESA_BIO_CAPTURES_UNKNOWN, 0);
    checki(mesa_bio_enroll_accept(&e, &r), MESA_BIO_EINVAL, "lockout fails the session");
    checki((int)e.state, (int)MESA_BIO_ENROLL_FAILED, "session is failed");
    checki(mesa_bio_enroll_commit(&e, &ix, SID_A, sizeof(SID_A), FINGER_RH_INDEX),
           MESA_BIO_EINVAL, "a failed session cannot commit");
    mesa_bio_enroll_discard(&e);

    /* Committing a finger the identity already has. */
    mesa_bio_index_init(&ix);
    (void)mesa_bio_index_add(&ix, SID_A, sizeof(SID_A), FINGER_RH_INDEX, 0, 0);
    memset(&e, 0, sizeof(e));
    (void)mesa_bio_enroll_begin(&e, &ix, 0, 1);
    checku(e.slot, 1, "the reserved slot avoids the one in use");
    r = make_result(MESA_BIO_VERDICT_MATCH, 0, 0);
    (void)mesa_bio_enroll_accept(&e, &r);
    checki(mesa_bio_enroll_commit(&e, &ix, SID_A, sizeof(SID_A), FINGER_RH_INDEX),
           MESA_BIO_EEXIST, "duplicate commit refused");
    checki((int)e.state, (int)MESA_BIO_ENROLL_READY,
           "the session survives a refused commit so its slot can be released");

    /* All five slots taken: no session can start. */
    mesa_bio_index_init(&ix);
    memcpy(sid, SID_A, sizeof(sid));
    for (i = 0; i < MESA_BIO_MAX_SLOTS; i++) {
        sid[sizeof(sid) - 4] = i;
        (void)mesa_bio_index_add(&ix, sid, sizeof(sid), FINGER_RH_INDEX, 0, i);
    }
    memset(&e, 0, sizeof(e));
    checki(mesa_bio_enroll_begin(&e, &ix, 0, 4), MESA_BIO_ENOSPC,
           "a full sensor refuses a new enrollment");
}

/* ------------------------------------------------------------------ */
/* 4. stub backend                                                     */
/* ------------------------------------------------------------------ */

typedef struct {
    mesa_bio_result_t last;
    int               completions;
    uint32_t          armed_ms;
    int               timer_armed;
    int               timer_cancels;
    int               presence_events;
    int               presence_last;
} fake_host_t;

static void fake_complete(void *host, const mesa_bio_result_t *r)
{
    fake_host_t *h = (fake_host_t *)host;

    h->last = *r;
    h->completions++;
}

static int fake_arm(void *host, uint32_t ms)
{
    fake_host_t *h = (fake_host_t *)host;

    h->armed_ms    = ms;
    h->timer_armed = 1;
    return MESA_BIO_OK;
}

static void fake_cancel(void *host)
{
    fake_host_t *h = (fake_host_t *)host;

    h->timer_armed = 0;
    h->timer_cancels++;
}

static void fake_presence(void *host, int finger_on)
{
    fake_host_t *h = (fake_host_t *)host;

    h->presence_events++;
    h->presence_last = finger_on;
}

static void fake_log(void *host, const char *msg)
{
    (void)host;
    (void)msg;
}

static const mesa_bio_host_ops_t g_fake_host = {
    fake_complete, fake_arm, fake_cancel, fake_presence, fake_log
};

static void stub_setup(mesa_bio_stub_t *s, fake_host_t *h)
{
    memset(h, 0, sizeof(*h));
    mesa_bio_stub_construct(s);
    checki(s->base.ops->init(s, &g_fake_host, h), MESA_BIO_OK, "stub init");
}

static void test_stub_verify(void)
{
    mesa_bio_stub_t         s;
    fake_host_t             h;
    mesa_bio_sensor_state_t state;

    stub_setup(&s, &h);
    (void)s.base.ops->status(&s, &state);
    checki((int)state, (int)MESA_BIO_SENSOR_READY, "stub is ready after init");

    /* Nothing is enrolled yet, so even a "matching" finger must not match. */
    checki(s.base.ops->begin_capture(&s, MESA_BIO_PURPOSE_VERIFY, 0, 0),
           MESA_BIO_OK, "arm a verify");
    check(h.timer_armed, "arming starts the host timer");
    checku(h.armed_ms, 250, "default simulated latency");
    (void)s.base.ops->status(&s, &state);
    checki((int)state, (int)MESA_BIO_SENSOR_BUSY, "armed sensor reports busy");

    s.base.ops->tick(&s);
    checki(h.completions, 1, "tick completes the capture");
    checki((int)h.last.verdict, (int)MESA_BIO_VERDICT_NO_MATCH,
           "an uncommitted slot cannot match");

    /* Commit slot 0 and try again. */
    checki(s.base.ops->commit_slot(&s, 0, 0), MESA_BIO_OK, "commit slot 0");
    (void)s.base.ops->begin_capture(&s, MESA_BIO_PURPOSE_VERIFY, 0, 0);
    s.base.ops->tick(&s);
    checki(h.completions, 2, "second completion");
    checki((int)h.last.verdict, (int)MESA_BIO_VERDICT_MATCH, "now it matches");
    checku(h.last.slot, 0, "and names the slot");
    check(h.last.sequence != 0, "sequence is stamped");

    /* A stranger's finger. */
    mesa_bio_stub_set_finger(&s, MESA_BIO_VERDICT_MATCH, 0, MESA_BIO_SLOT_NONE, 0);
    (void)s.base.ops->begin_capture(&s, MESA_BIO_PURPOSE_VERIFY, 0, 0);
    s.base.ops->tick(&s);
    checki((int)h.last.verdict, (int)MESA_BIO_VERDICT_NO_MATCH, "stranger is refused");
}

static void test_stub_cancel_and_busy(void)
{
    mesa_bio_stub_t s;
    fake_host_t     h;

    stub_setup(&s, &h);
    (void)s.base.ops->begin_capture(&s, MESA_BIO_PURPOSE_VERIFY, 0, 0);
    checki(s.base.ops->begin_capture(&s, MESA_BIO_PURPOSE_VERIFY, 0, 0),
           MESA_BIO_EBUSY, "one capture at a time");

    checki(s.base.ops->cancel(&s), MESA_BIO_OK, "cancel an armed capture");
    checki(h.timer_cancels, 1, "cancel stops the host timer");

    /* A tick that arrives after the cancel must not complete anything: that is
     * the race that would unlock a session the user already walked away from. */
    s.base.ops->tick(&s);
    checki(h.completions, 0, "a late tick after cancel completes nothing");

    checki(s.base.ops->cancel(&s), MESA_BIO_OK, "cancelling an idle sensor is fine");
}

static void test_stub_enroll(void)
{
    mesa_bio_stub_t s;
    fake_host_t     h;
    uint32_t        i;

    stub_setup(&s, &h);
    s.sim_enroll_touches = 3;

    checki(s.base.ops->begin_capture(&s, MESA_BIO_PURPOSE_ENROLL, 0,
                                     MESA_BIO_MAX_SLOTS),
           MESA_BIO_EINVAL, "enroll into an out-of-range slot is refused");

    for (i = 0; i < 3; i++) {
        checki(s.base.ops->begin_capture(&s, MESA_BIO_PURPOSE_ENROLL, 0, 2),
               MESA_BIO_OK, "arm an enrollment touch");
        s.base.ops->tick(&s);
        checku(h.last.slot, 2, "the verdict names the slot being built");
        if (i < 2)
            checku(h.last.captures_left, 3 - (i + 1), "remaining count counts down");
        else
            checku(h.last.captures_left, 0, "the last touch reports zero remaining");
    }
    checki(h.completions, 3, "three touches");
}

static void test_stub_slot_lifecycle(void)
{
    mesa_bio_stub_t s;
    fake_host_t     h;
    uint8_t         slots[MESA_BIO_MAX_SLOTS];
    size_t          n;

    stub_setup(&s, &h);

    n = sizeof(slots);
    checki(s.base.ops->list_slots(&s, 0, slots, &n), MESA_BIO_OK, "list empty");
    check(n == 0, "nothing enrolled yet");

    (void)s.base.ops->commit_slot(&s, 0, 0);
    (void)s.base.ops->commit_slot(&s, 0, 3);

    n = sizeof(slots);
    checki(s.base.ops->list_slots(&s, 0, slots, &n), MESA_BIO_OK, "list two");
    check(n == 2, "two slots in use");
    checku(slots[0], 0, "slot 0 listed");
    checku(slots[1], 3, "slot 3 listed");

    n = 1;
    checki(s.base.ops->list_slots(&s, 0, slots, &n), MESA_BIO_ENOSPC,
           "a short list buffer is reported, not truncated silently");

    checki(s.base.ops->delete_slot(&s, 0, 3), MESA_BIO_OK, "delete slot 3");
    checki(s.base.ops->delete_slot(&s, 0, 3), MESA_BIO_ENOENT, "deleting it twice");
    checki(s.base.ops->delete_slot(&s, 0, MESA_BIO_MAX_SLOTS), MESA_BIO_EINVAL,
           "out-of-range delete refused");
}

static void test_stub_lockout(void)
{
    mesa_bio_stub_t         s;
    fake_host_t             h;
    mesa_bio_sensor_state_t state;

    stub_setup(&s, &h);
    mesa_bio_stub_set_finger(&s, MESA_BIO_VERDICT_LOCKOUT, 0, 0, 0);

    (void)s.base.ops->begin_capture(&s, MESA_BIO_PURPOSE_VERIFY, 0, 0);
    s.base.ops->tick(&s);
    checki((int)h.last.verdict, (int)MESA_BIO_VERDICT_LOCKOUT, "lockout reported");
    check(h.last.lockout_ms > 0, "with a duration");

    (void)s.base.ops->status(&s, &state);
    checki((int)state, (int)MESA_BIO_SENSOR_LOCKED_OUT, "sensor stays locked out");
    checki(s.base.ops->begin_capture(&s, MESA_BIO_PURPOSE_VERIFY, 0, 0),
           MESA_BIO_EBUSY, "no verify while locked out");

    checki(s.base.ops->reset(&s), MESA_BIO_OK, "reset clears lockout");
    (void)s.base.ops->status(&s, &state);
    checki((int)state, (int)MESA_BIO_SENSOR_READY, "ready again");
}

/*
 * The end-to-end shape the driver implements: stub verdict -> encode -> decode
 * -> index lookup -> identity. This is the path a Hello unlock takes.
 */
static void test_end_to_end_attribution(void)
{
    mesa_bio_stub_t          s;
    fake_host_t              h;
    mesa_bio_index_t         ix;
    mesa_bio_result_t        decoded;
    const mesa_bio_record_t *owner;
    uint8_t                  blob[MESA_BIO_RESULT_SIZE];

    stub_setup(&s, &h);
    mesa_bio_index_init(&ix);

    /* SID_B owns enclave slot 1. */
    (void)mesa_bio_index_add(&ix, SID_A, sizeof(SID_A), FINGER_RH_INDEX, 0, 0);
    (void)mesa_bio_index_add(&ix, SID_B, sizeof(SID_B), FINGER_RH_THUMB, 0, 1);
    (void)s.base.ops->commit_slot(&s, 0, 1);

    mesa_bio_stub_set_finger(&s, MESA_BIO_VERDICT_MATCH, 0, 1, 0);
    (void)s.base.ops->begin_capture(&s, MESA_BIO_PURPOSE_IDENTIFY, 0, 0);
    s.base.ops->tick(&s);

    checki(mesa_bio_result_encode(&h.last, blob, sizeof(blob)),
           (int)MESA_BIO_RESULT_SIZE, "driver encodes the verdict");
    checki(mesa_bio_result_decode(blob, sizeof(blob), &decoded), MESA_BIO_OK,
           "engine adapter decodes it");

    owner = mesa_bio_index_find_slot(&ix, decoded.faction, decoded.slot);
    check(owner != NULL, "the matched slot resolves to a record");
    check(owner->sid_len == sizeof(SID_B) &&
          memcmp(owner->sid, SID_B, sizeof(SID_B)) == 0,
          "and to the right user");
    checku(owner->subfactor, FINGER_RH_THUMB, "and the right finger");

    /* The failure that matters: a template the index does not know about must
     * resolve to nobody rather than to whoever is nearest. */
    mesa_bio_stub_set_finger(&s, MESA_BIO_VERDICT_MATCH, 0, 4, 0);
    (void)s.base.ops->commit_slot(&s, 0, 4);
    (void)s.base.ops->begin_capture(&s, MESA_BIO_PURPOSE_IDENTIFY, 0, 0);
    s.base.ops->tick(&s);
    checki((int)h.last.verdict, (int)MESA_BIO_VERDICT_MATCH, "enclave matched slot 4");
    check(mesa_bio_index_find_slot(&ix, h.last.faction, h.last.slot) == NULL,
          "an unindexed slot belongs to nobody");
}

/* ------------------------------------------------------------------ */
/* 5. presence / finger-detect                                         */
/* ------------------------------------------------------------------ */

static void test_stub_presence(void)
{
    mesa_bio_stub_t s;
    fake_host_t     h;

    stub_setup(&s, &h);

    /* Nothing is reported until finger-detect is armed: an unarmed sensor that
     * still woke the machine would be a battery bug on real hardware. */
    mesa_bio_stub_set_finger_on(&s, 1);
    checki(h.presence_events, 0, "no presence before arming");

    checki(s.base.ops->set_presence(&s, 1), MESA_BIO_OK, "arm finger-detect");
    mesa_bio_stub_set_finger_on(&s, 1);
    checki(h.presence_events, 1, "finger-on reported");
    checki(h.presence_last, 1, "and it is an on-edge");

    /* Edge-triggered: a finger resting on the sensor is one event, not many. */
    mesa_bio_stub_set_finger_on(&s, 1);
    checki(h.presence_events, 1, "a held finger does not re-report");

    mesa_bio_stub_set_finger_on(&s, 0);
    checki(h.presence_events, 2, "finger-off reported");
    checki(h.presence_last, 0, "and it is an off-edge");

    /* Disarming clears the state, so re-arming does not replay an old touch. */
    checki(s.base.ops->set_presence(&s, 0), MESA_BIO_OK, "disarm");
    mesa_bio_stub_set_finger_on(&s, 1);
    checki(h.presence_events, 2, "no presence after disarming");

    /*
     * Presence must never complete a capture. This is the property that keeps
     * "a finger is on the sensor" from being mistaken for "the enclave said
     * yes" anywhere upstream.
     */
    (void)s.base.ops->set_presence(&s, 1);
    (void)s.base.ops->begin_capture(&s, MESA_BIO_PURPOSE_VERIFY, 0, 0);
    mesa_bio_stub_set_finger_on(&s, 0);
    mesa_bio_stub_set_finger_on(&s, 1);
    checki(h.completions, 0, "presence completes no capture");
    s.base.ops->tick(&s);
    checki(h.completions, 1, "only the tick does");
}

static void test_stub_delete_all(void)
{
    mesa_bio_stub_t s;
    fake_host_t     h;
    uint8_t         slots[MESA_BIO_MAX_SLOTS];
    size_t          n;

    stub_setup(&s, &h);
    (void)s.base.ops->commit_slot(&s, 0, 0);
    (void)s.base.ops->commit_slot(&s, 0, 2);
    (void)s.base.ops->commit_slot(&s, 0, 4);

    n = sizeof(slots);
    (void)s.base.ops->list_slots(&s, 0, slots, &n);
    check(n == 3, "three enrolled before the wipe");

    checki(s.base.ops->delete_all(&s, 0), MESA_BIO_OK, "delete every template");

    n = sizeof(slots);
    checki(s.base.ops->list_slots(&s, 0, slots, &n), MESA_BIO_OK, "list after wipe");
    check(n == 0, "nothing left");

    /* And the enclave really is empty: a previously-matching finger no longer
     * matches, rather than matching a slot that only the index still believes
     * in. */
    mesa_bio_stub_set_finger(&s, MESA_BIO_VERDICT_MATCH, 0, 0, 0);
    (void)s.base.ops->begin_capture(&s, MESA_BIO_PURPOSE_VERIFY, 0, 0);
    s.base.ops->tick(&s);
    checki((int)h.last.verdict, (int)MESA_BIO_VERDICT_NO_MATCH,
           "a wiped slot cannot match");
}

/* The index side of the same operation. */
static void test_index_remove_sid_all_fingers(void)
{
    mesa_bio_index_t ix;

    mesa_bio_index_init(&ix);
    (void)mesa_bio_index_add(&ix, SID_A, sizeof(SID_A), FINGER_RH_INDEX, 0, 0);
    (void)mesa_bio_index_add(&ix, SID_A, sizeof(SID_A), FINGER_RH_THUMB, 0, 1);
    (void)mesa_bio_index_add(&ix, SID_B, sizeof(SID_B), FINGER_RH_INDEX, 0, 2);

    check(mesa_bio_index_remove_sid(&ix, SID_A, sizeof(SID_A)) == 2,
          "both of A's fingers go");
    check(mesa_bio_index_count(&ix) == 1, "B is untouched");
    check(mesa_bio_index_find(&ix, SID_B, sizeof(SID_B), FINGER_RH_INDEX) != NULL,
          "and still resolves");
    checku(mesa_bio_index_free_slot(&ix, 0), 0, "A's slots are reusable");
}

static void test_enumerator_is_root(void)
{
    static const uint16_t kRootUpper[]   = { 'R', 'O', 'O', 'T', 0 };
    static const uint16_t kRootLower[]   = { 'r', 'o', 'o', 't', 0 };
    static const uint16_t kRootMixed[]   = { 'R', 'o', 'o', 't', 0 };
    static const uint16_t kRootNoNul[]   = { 'R', 'O', 'O', 'T' };
    static const uint16_t kRootPadded[]  = { 'R', 'O', 'O', 'T', 0, 0 };
    static const uint16_t kAcpi[]        = { 'A', 'C', 'P', 'I', 0 };
    static const uint16_t kRootPrefix[]  = { 'R', 'O', 'O', 'T', 'F', 'S', 0 };
    static const uint16_t kRootSlash[]   = { 'R', 'O', 'O', 'T', '\\', 0 };
    static const uint16_t kShort[]       = { 'R', 'O', 'O', 0 };
    static const uint16_t kEmpty[]       = { 0 };
    static const uint16_t kEmbeddedNul[] = { 'R', 'O', 0, 'T', 0 };
    static const uint16_t kTrailingNonNul[] = { 'R', 'O', 'O', 'T', 'X' };

    checki(mesa_bio_enumerator_is_root_utf16(kRootUpper, sizeof(kRootUpper)), 1,
           "ROOT matches");
    checki(mesa_bio_enumerator_is_root_utf16(kRootLower, sizeof(kRootLower)), 1,
           "root matches case-insensitively");
    checki(mesa_bio_enumerator_is_root_utf16(kRootMixed, sizeof(kRootMixed)), 1,
           "Root matches case-insensitively");
    checki(mesa_bio_enumerator_is_root_utf16(kRootNoNul, sizeof(kRootNoNul)), 1,
           "exact 4-char ROOT without NUL matches");
    checki(mesa_bio_enumerator_is_root_utf16(kRootPadded, sizeof(kRootPadded)), 1,
           "NUL-terminated ROOT with trailing NUL padding matches");

    /* Real hardware enumerators and malformed/prefix inputs fail closed (0). */
    checki(mesa_bio_enumerator_is_root_utf16(kAcpi, sizeof(kAcpi)), 0,
           "ACPI enumerator rejected");
    checki(mesa_bio_enumerator_is_root_utf16(kRootPrefix, sizeof(kRootPrefix)), 0,
           "ROOTFS prefix collision rejected");
    checki(mesa_bio_enumerator_is_root_utf16(kRootSlash, sizeof(kRootSlash)), 0,
           "ROOT\\ with trailing backslash rejected");
    checki(mesa_bio_enumerator_is_root_utf16(kShort, sizeof(kShort)), 0,
           "ROO rejected");
    checki(mesa_bio_enumerator_is_root_utf16(kEmpty, sizeof(kEmpty)), 0,
           "empty string rejected");
    checki(mesa_bio_enumerator_is_root_utf16(kEmbeddedNul, sizeof(kEmbeddedNul)), 0,
           "embedded NUL rejected");
    checki(mesa_bio_enumerator_is_root_utf16(kTrailingNonNul, sizeof(kTrailingNonNul)), 0,
           "non-NUL 5th char rejected");
    checki(mesa_bio_enumerator_is_root_utf16(NULL, sizeof(kRootUpper)), 0,
           "NULL pointer rejected");
    checki(mesa_bio_enumerator_is_root_utf16(kRootUpper, 0), 0,
           "zero length rejected");
    checki(mesa_bio_enumerator_is_root_utf16(kRootUpper, 6), 0,
           "too-short byte length rejected");
    checki(mesa_bio_enumerator_is_root_utf16(kRootUpper, 9), 0,
           "odd byte length rejected");
}

int main(void)
{
    test_result_codec();
    test_index_basics();
    test_index_removal();
    test_index_enumeration();
    test_index_capacity();
    test_enroll_flow();
    test_enroll_enclave_drives_the_count();
    test_enroll_failures();
    test_stub_verify();
    test_stub_cancel_and_busy();
    test_stub_enroll();
    test_stub_slot_lifecycle();
    test_stub_lockout();
    test_stub_presence();
    test_stub_delete_all();
    test_index_remove_sid_all_fingers();
    test_end_to_end_attribution();
    test_enumerator_is_root();
    printf("apple-mesa-bio: advanced-mode core contract passed\n");
    return 0;
}
