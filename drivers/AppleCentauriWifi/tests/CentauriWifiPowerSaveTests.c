/* SPDX-License-Identifier: MIT */
#include "../CentauriWifiPowerSave.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned Checks, Failed;
#define CHECK(c) do { ++Checks; if (!(c)) { if (++Failed <= 20) \
    printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define SAVE CEN_PS_MODE_SAVE
#define AWAKE CEN_PS_MODE_AWAKE
#define NONE CEN_PS_MODE_NONE
#define TX CEN_PS_SENT
#define RX CEN_PS_RECEIVED

static uint32_t Next;

/* What the driver's worker does, with commands that work: returns the last mode sent. */
static uint8_t Work(CEN_POWER_SAVE *p, uint64_t now) {
    uint8_t mode, last = NONE;
    unsigned n = 0;
    while ((mode = CenPsAsk(p, now, &Next)) != NONE) {
        last = mode;
        CenPsDone(p, now, 1);
        CHECK(++n <= 3); /* it comes to an end */
        if (n > 3) break;
    }
    return last;
}

/* A link that saves power since time t. */
static void Dozing(CEN_POWER_SAVE *p, uint64_t t) {
    CenPsInit(p);
    CHECK(CenPsAllow(p, t, 1) == 1);
    CHECK(CenPsLink(p, t, 1) == 1);
    CHECK(Work(p, t) == SAVE && Next == CEN_PS_WAIT);
}

static void TestNotAllowed(void) {
    CEN_POWER_SAVE p;
    unsigned i;
    CenPsInit(&p);
    CHECK(Work(&p, 0) == AWAKE && Next == CEN_PS_WAIT);
    CHECK(CenPsLink(&p, 10, 1) == 1); /* once more for the new link */
    CHECK(Work(&p, 10) == AWAKE && Next == CEN_PS_WAIT);
    for (i = 0; i < 200; ++i) CHECK(!CenPsFrames(&p, 11 + i, i & 1, 4, 4));
    CHECK(Work(&p, 5000) == NONE && Next == CEN_PS_WAIT);
    CHECK(!CenPsLink(&p, 5001, 0));
    CHECK(Work(&p, 5001) == NONE && Next == CEN_PS_WAIT);
    CHECK(p.Commands == 2 && p.Bursts == 0 && p.Exchanges == 0);
    CHECK(CenPsAwakeMs(&p, 5001) == 5001);
}

static void TestExchange(void) {
    CEN_POWER_SAVE p;
    unsigned first, i;
    for (first = 0; first < 2; ++first) { /* both orders, both sides of the limit */
        Dozing(&p, 1000);
        CHECK(!CenPsFrames(&p, 2000, first, 1, 1));
        CHECK(CenPsFrames(&p, 2250, !first, 1, 1) == 1);
        CHECK(Work(&p, 2250) == AWAKE && Next == 400);
        CHECK(Work(&p, 2649) == NONE && Next == 1);
        CHECK(Work(&p, 2650) == SAVE && Next == CEN_PS_WAIT);
        CHECK(p.Exchanges == 1 && p.Bursts == 0);
        CHECK(CenPsAwakeMs(&p, 9000) == 400);
        Dozing(&p, 1000);
        CHECK(!CenPsFrames(&p, 2000, first, 1, 1));
        CHECK(!CenPsFrames(&p, 2251, !first, 1, 1));
    }
    /* Two sent frames, apart or in one batch; two received ones are no exchange. */
    Dozing(&p, 0);
    CHECK(!CenPsFrames(&p, 100, TX, 1, 1) && CenPsFrames(&p, 350, TX, 1, 1));
    Dozing(&p, 0);
    CHECK(!CenPsFrames(&p, 100, TX, 1, 1) && !CenPsFrames(&p, 351, TX, 1, 1));
    Dozing(&p, 0);
    CHECK(CenPsFrames(&p, 100, TX, 2, 2));
    Dozing(&p, 0);
    CHECK(!CenPsFrames(&p, 100, RX, 2, 2) && !CenPsFrames(&p, 101, RX, 2, 2));
    /* The very first frame at time 0 is remembered. */
    Dozing(&p, 0);
    CHECK(!CenPsFrames(&p, 0, RX, 1, 1) && CenPsFrames(&p, 0, TX, 1, 1) && !CenPsFrames(&p, 0, TX, 1, 1));
    CHECK(Work(&p, 0) == AWAKE && Next == 400);
    /* Broadcast and multicast frames do not count. */
    Dozing(&p, 0);
    for (i = 0; i < 20; ++i) CHECK(!CenPsFrames(&p, 100 + i * 100, i & 1, 2, 0));
    CHECK(!CenPsFrames(&p, 2100, TX, 2, 1));
    CHECK(!CenPsFrames(&p, 2101, RX, 1, 0));
    CHECK(CenPsFrames(&p, 2102, RX, 2, 1));
    /* A batch without frames is nothing. */
    Dozing(&p, 0);
    CHECK(!CenPsFrames(&p, 100, TX, 0, 5) && !CenPsFrames(&p, 101, TX, 1, 1));
    /* Keepalive once a second, not answered. */
    Dozing(&p, 0);
    for (i = 1; i < 600; ++i) CHECK(!CenPsFrames(&p, i * 1000u, TX, 1, 1));
    CHECK(p.Commands == 1);
    /* Each further frame of the exchange starts the 400 ms again, without a new call. */
    Dozing(&p, 0);
    CHECK(!CenPsFrames(&p, 100, TX, 1, 1) && CenPsFrames(&p, 110, RX, 1, 1));
    CHECK(Work(&p, 110) == AWAKE && Next == 400);
    for (i = 0; i < 10; ++i) CHECK(!CenPsFrames(&p, 300 + i * 200, i & 1, 1, 1));
    CHECK(Work(&p, 2100) == NONE && Next == 400);
    CHECK(Work(&p, 2500) == SAVE);
    CHECK(p.Exchanges == 1 && p.Bursts == 0 && p.Commands == 3);
}

static void TestBurst(void) {
    CEN_POWER_SAVE p;
    uint64_t at;
    unsigned side, i, k;
    for (side = 0; side < 2; ++side) {
        Dozing(&p, 0);
        for (i = 0; i < 47; ++i) CHECK(!CenPsFrames(&p, 1000 + i, side, 1, 0));
        CHECK(CenPsFrames(&p, 1250, side, 1, 0));
        CHECK(Work(&p, 1250) == AWAKE && Next == 500);
        CHECK(Work(&p, 1750) == NONE && Next == 500);
        CHECK(Work(&p, 2300) == NONE && Next == 500); /* late: 550 ms */
        CHECK(Work(&p, 2800) == NONE && Next == 450);
        CHECK(Work(&p, 3249) == NONE && Next == 1);
        CHECK(Work(&p, 3250) == SAVE && Next == CEN_PS_WAIT);
        CHECK(p.Bursts == 1 && p.Exchanges == 0 && CenPsAwakeMs(&p, 5000) == 2000);
        /* One ms too late, and frames split over both directions. */
        Dozing(&p, 0);
        for (i = 0; i < 47; ++i) CHECK(!CenPsFrames(&p, 1000 + i, side, 1, 0));
        CHECK(!CenPsFrames(&p, 1251, side, 1, 0));
        Dozing(&p, 0);
        CHECK(!CenPsFrames(&p, 1000, side, 47, 0) && !CenPsFrames(&p, 1000, !side, 47, 0));
        CHECK(CenPsFrames(&p, 1001, side, 1, 0));
        /* One batch is enough. */
        Dozing(&p, 0);
        CHECK(CenPsFrames(&p, 1000, side, 48, 0));
    }
    /* 128 frames a second in both directions together renew it, 126 do not. */
    for (k = 0; k < 2; ++k) {
        Dozing(&p, 0);
        CHECK(CenPsFrames(&p, 1000, RX, 48, 0) && Work(&p, 1000) == AWAKE);
        for (i = 1; i <= 20; ++i) {
            CHECK(!CenPsFrames(&p, 1000 + i * 500 - 100, TX, 32, 0));
            CHECK(!CenPsFrames(&p, 1000 + i * 500 - 50, RX, 32 - k, 0));
            if (k && i >= 4) break;
            CHECK(Work(&p, 1000 + i * 500) == NONE && Next == 500);
        }
        if (k) {
            CHECK(Work(&p, 3000) == SAVE && Next == CEN_PS_WAIT);
            continue;
        }
        CHECK(Work(&p, 11500) == NONE && Next == 500);
        CHECK(Work(&p, 12000) == NONE && Next == 500);
        CHECK(Work(&p, 12500) == NONE && Next == 500);
        CHECK(Work(&p, 13000) == SAVE && Next == CEN_PS_WAIT);
        CHECK(p.Bursts == 1);
    }
    /* The rate is measured over the time that really passed. */
    Dozing(&p, 0);
    CHECK(CenPsFrames(&p, 1000, RX, 48, 0) && Work(&p, 1000) == AWAKE);
    CHECK(!CenPsFrames(&p, 1100, TX, 40, 0) && !CenPsFrames(&p, 1100, RX, 40, 0));
    CHECK(Work(&p, 2000) == NONE);     /* 80 frames in 1000 ms */
    CHECK(Work(&p, 3000) == SAVE);
    /* A steady exchange never counts as a burst, however fast its rate. */
    Dozing(&p, 0);
    for (i = 0; i < 400; ++i) { /* 160 frames a second, 40 in 250 ms in each direction at most */
        (void)CenPsFrames(&p, 1000 + i * 25, TX, 2, 2);
        (void)CenPsFrames(&p, 1000 + i * 25, RX, 2, 2);
        if (!i) CHECK(Work(&p, 1000) == AWAKE);
    }
    CHECK(p.Bursts == 0 && Work(&p, 10975) == NONE && Next == 400);
    CHECK(Work(&p, 11375) == SAVE);
    /* An exchange that lasts longer than the burst is kept. */
    Dozing(&p, 0);
    CHECK(CenPsFrames(&p, 1000, RX, 48, 1) && Work(&p, 1000) == AWAKE);
    CHECK(!CenPsFrames(&p, 2850, TX, 1, 1) && !CenPsFrames(&p, 2900, RX, 1, 1));
    CHECK(Work(&p, 2950) == NONE && Next == 50); /* the end of the burst */
    CHECK(Work(&p, 3000) == NONE && Next == 300);
    CHECK(Work(&p, 3299) == NONE && Next == 1);
    CHECK(Work(&p, 3300) == SAVE);
    /* A burst that is over is not renewed, though the exchange goes on at a high rate. */
    Dozing(&p, 0);
    CHECK(CenPsFrames(&p, 1000, RX, 48, 0) && Work(&p, 1000) == AWAKE);
    CHECK(!CenPsFrames(&p, 1100, RX, 48, 0)); /* until 3100, between two samples */
    CHECK(Work(&p, 1500) == NONE && Work(&p, 2000) == NONE && Work(&p, 2500) == NONE);
    CHECK(!CenPsFrames(&p, 2990, RX, 1, 1) && !CenPsFrames(&p, 2990, TX, 1, 1));
    CHECK(Work(&p, 3000) == NONE && Next == 100);
    for (at = 3000 + Next, i = 0; Next != CEN_PS_WAIT && i < 20; at += Next, ++i) { /* only when it says so */
        CHECK(!CenPsFrames(&p, at - 1, RX, 46, i < 2) && !CenPsFrames(&p, at - 1, TX, 46, i < 2));
        (void)Work(&p, at);
    }
    CHECK(i == 3 && at - CEN_PS_WAIT == 3000 + 100 + 399 + 399 && p.Applied == SAVE && p.Bursts == 1);
}

static void TestCalls(void) {
    CEN_POWER_SAVE p;
    /* One call, then silence; a lost call is repeated. */
    Dozing(&p, 0);
    CHECK(CenPsFrames(&p, 1000, TX, 2, 2));
    CHECK(!CenPsFrames(&p, 1001, TX, 2, 2) && !CenPsFrames(&p, 1400, TX, 2, 2) && !CenPsFrames(&p, 1499, TX, 2, 2));
    CHECK(CenPsFrames(&p, 1500, TX, 2, 2) && !CenPsFrames(&p, 1501, TX, 2, 2));
    CHECK(Work(&p, 1502) == AWAKE);
    CHECK(!CenPsFrames(&p, 1503, TX, 2, 2));
    /* Traffic while the command to save is on its way. */
    CHECK(CenPsAsk(&p, 1903, &Next) == SAVE);
    CHECK(!CenPsFrames(&p, 1904, TX, 2, 2)); /* the worker asks again by itself */
    CHECK(CenPsAsk(&p, 1904, &Next) == NONE && Next == CEN_PS_WAIT);
    CenPsDone(&p, 1905, 1);
    CHECK(CenPsAsk(&p, 1905, &Next) == AWAKE);
    CenPsDone(&p, 1906, 1);
    CHECK(CenPsAsk(&p, 1906, &Next) == NONE && Next == 398);
    /* The answer comes after the time to stay awake is over. */
    Dozing(&p, 0);
    CHECK(CenPsFrames(&p, 1000, TX, 2, 2) && CenPsAsk(&p, 1000, &Next) == AWAKE);
    CenPsDone(&p, 2000, 1);
    CHECK(CenPsAsk(&p, 2000, &Next) == SAVE);
    CenPsDone(&p, 2001, 1);
    CHECK(CenPsAwakeMs(&p, 3000) == 1);
    /* An answer that nobody waits for changes nothing. */
    CenPsDone(&p, 3000, 0);
    CHECK(p.Failures == 0 && CenPsAsk(&p, 3000, &Next) == NONE && Next == CEN_PS_WAIT);
}

static void TestFailure(void) {
    CEN_POWER_SAVE p;
    Dozing(&p, 0);
    CHECK(CenPsFrames(&p, 1000, RX, 48, 0) && CenPsAsk(&p, 1000, &Next) == AWAKE);
    CenPsDone(&p, 1100, 0);
    CHECK(CenPsAsk(&p, 1100, &Next) == NONE && Next == 500);
    CHECK(!CenPsFrames(&p, 1200, TX, 2, 2));
    CHECK(CenPsAsk(&p, 1599, &Next) == NONE && Next == 1);
    CHECK(CenPsAsk(&p, 1600, &Next) == AWAKE);
    CenPsDone(&p, 1601, 1);
    CHECK(CenPsAsk(&p, 1601, &Next) == NONE && Next <= 500);
    CHECK(p.Failures == 1);
    /* The mode is not known after a failure: the wish that is already old is sent too. */
    Dozing(&p, 0);
    CHECK(CenPsFrames(&p, 1000, TX, 2, 2) && CenPsAsk(&p, 1000, &Next) == AWAKE);
    CenPsDone(&p, 1000, 0);
    CHECK(CenPsAsk(&p, 1499, &Next) == NONE && Next == 1);
    CHECK(Work(&p, 1500) == SAVE && Next == CEN_PS_WAIT);
    /* A new link does not wait for the retry. */
    Dozing(&p, 0);
    CHECK(CenPsFrames(&p, 1000, TX, 2, 2) && CenPsAsk(&p, 1000, &Next) == AWAKE);
    CenPsDone(&p, 1000, 0);
    CHECK(CenPsLink(&p, 1001, 0) == 0 && CenPsLink(&p, 1002, 1) == 1);
    CHECK(Work(&p, 1002) == SAVE);
}

static void TestLinkAndPolicy(void) {
    CEN_POWER_SAVE p;
    /* Link loss ends the time to stay awake, and frames without a link do not count. */
    Dozing(&p, 0);
    CHECK(CenPsFrames(&p, 1000, RX, 48, 0) && Work(&p, 1000) == AWAKE);
    CHECK(CenPsLink(&p, 1100, 0) == 1 && Work(&p, 1100) == SAVE && Next == CEN_PS_WAIT);
    CHECK(!CenPsFrames(&p, 1101, TX, 99, 99) && CenPsAsk(&p, 1101, &Next) == NONE && Next == CEN_PS_WAIT);
    CHECK(CenPsLink(&p, 1200, 1) == 1 && Work(&p, 1200) == SAVE);
    CHECK(!CenPsFrames(&p, 1201, TX, 1, 1)); /* nothing left from before */
    /* Nothing of the old link counts for the new one: windows and frames. */
    Dozing(&p, 0);
    CHECK(!CenPsFrames(&p, 1000, TX, 47, 1));
    CHECK(CenPsLink(&p, 1001, 1) == 1 && Work(&p, 1001) == SAVE);
    CHECK(!CenPsFrames(&p, 1002, TX, 1, 1));
    /* A command for the old link that ends on the new one is not taken for it. */
    Dozing(&p, 0);
    CHECK(CenPsFrames(&p, 1000, TX, 2, 2) && CenPsAsk(&p, 1000, &Next) == AWAKE);
    CHECK(!CenPsLink(&p, 1001, 0) && !CenPsLink(&p, 1002, 1));
    CenPsDone(&p, 1003, 0);
    CHECK(CenPsAsk(&p, 1003, &Next) == SAVE);
    CenPsDone(&p, 1004, 1);
    CHECK(CenPsAsk(&p, 1004, &Next) == NONE && Next == CEN_PS_WAIT && p.Failures == 0);
    /* Not allowed any more: awake at once and for good. The same answer again is nothing new. */
    Dozing(&p, 0);
    CHECK(!CenPsAllow(&p, 900, 2));
    CHECK(CenPsAllow(&p, 1000, 0) == 1 && Work(&p, 1000) == AWAKE && Next == CEN_PS_WAIT);
    CHECK(!CenPsFrames(&p, 1100, TX, 99, 99) && !CenPsAllow(&p, 1200, 0));
    CHECK(CenPsAllow(&p, 2000, 1) == 1 && Work(&p, 2000) == SAVE && Next == CEN_PS_WAIT);
    CHECK(CenPsAwakeMs(&p, 3000) == 1000);
    /* Allowed again during an exchange keeps what was seen. */
    CHECK(CenPsFrames(&p, 3000, TX, 2, 2) && Work(&p, 3000) == AWAKE);
    CHECK(!CenPsAllow(&p, 3001, 2) && CenPsAsk(&p, 3001, &Next) == NONE && Next == 399);
}

static void TestClock(void) {
    CEN_POWER_SAVE p;
    /* The two directions read the clock before they wait for the lock. */
    Dozing(&p, 1000);
    CHECK(!CenPsFrames(&p, 2003, RX, 1, 1) && CenPsFrames(&p, 2000, TX, 1, 1));
    CHECK(Work(&p, 1999) == AWAKE && Next == 401);
    CHECK(Work(&p, 1998) == NONE && Next == 402);
    CHECK(!CenPsFrames(&p, 2003, RX, 1, 1) && !CenPsFrames(&p, 2000, TX, 1, 1));
    CHECK(Work(&p, 2402) == NONE && Next == 1); /* the later end stays */
    CHECK(Work(&p, 2403) == SAVE);
    CHECK(CenPsFrames(&p, 5000, RX, 48, 0) && Work(&p, 4990) == AWAKE && Next == 500);
    CHECK(CenPsAwakeMs(&p, 4000) == 404);
    /* Far from 32 bits. */
    Dozing(&p, 0x1fffffff0u);
    CHECK(CenPsFrames(&p, 0x200000000u, RX, 48, 0) && Work(&p, 0x200000000u) == AWAKE && Next == 500);
    CHECK(Work(&p, 0x200000000u + 2000) == SAVE);
}

/* The rules once more, the slow way: everything since the link came up is kept
 * and gone through again for each question. */
typedef struct { uint64_t t; unsigned side; uint32_t frames, unicast; } EVENT;
#define EVENTS 400000 /* two a ms for the 200 s of a run */
static EVENT Log[EVENTS];
static unsigned Logged;
typedef struct { uint64_t start; uint32_t frames; } WINDOW;
typedef struct {
    uint64_t exchange, burst, sample;
    uint32_t sampleframes;
    unsigned next, late; /* late: samples are taken when the worker comes, not every 500 ms */
    WINDOW w[2];
} MODEL;

static void ModelSample(MODEL *m, uint64_t now) {
    uint64_t ms = now - m->sample;
    if (!m->burst || ms < 500) return;
    if (m->sampleframes * 1000.0 / (double)ms >= 128.0 && now + 2000 > m->burst) m->burst = now + 2000;
    m->sample = now;
    m->sampleframes = 0;
}

static void ModelSamples(MODEL *m, uint64_t now) {
    while (!m->late && m->burst) {
        uint64_t t = m->sample + 500 < m->burst ? m->sample + 500 : m->burst;
        if (now < t) return;
        ModelSample(m, t);
        if (t >= m->burst) m->burst = 0;
    }
}

static int ModelAwake(MODEL *m, uint64_t now) {
    for (; m->next < Logged; ++m->next) {
        const EVENT *e = &Log[m->next];
        unsigned j = m->next;
        if (e->t) ModelSamples(m, e->t - 1); /* a frame comes before a sample of the same ms */
        if (e->unicast) {
            int hit = e->side == TX && e->unicast > 1;
            while (!hit && j-- && Log[j].t + 250 >= e->t) hit = Log[j].unicast && (e->side == TX || Log[j].side == TX);
            if (hit) m->exchange = e->t + 400;
        }
        if (m->burst) m->sampleframes += e->frames;
        if (!m->w[e->side].frames || e->t > m->w[e->side].start + 250) {
            m->w[e->side].start = e->t;
            m->w[e->side].frames = 0;
        }
        m->w[e->side].frames += e->frames;
        if (m->w[e->side].frames >= 48) {
            m->w[e->side].frames = 0;
            if (!m->burst) { m->sample = e->t; m->sampleframes = 0; }
            m->burst = e->t + 2000;
        }
    }
    ModelSamples(m, now);
    return now < m->exchange || now < m->burst;
}

static uint32_t Seed;
static uint32_t Random(uint32_t n) {
    Seed ^= Seed << 13; Seed ^= Seed >> 17; Seed ^= Seed << 5;
    return Seed % n;
}

/* A machine that runs the worker only when it was told to, ms by ms. */
static void TestAgainstModel(unsigned seed, unsigned ms) { /* ms: at most EVENTS / 2 */
    CEN_POWER_SAVE p;
    MODEL m;
    uint64_t now, due = 0, busy = 0, idle = 0;
    unsigned kind = 0, allowed = 1, link = 1, wrong = 0, waits = 0, awake = 0, failing, failures = 0;
    uint64_t phase = 0;
    uint8_t firmware = 0xee;
    Seed = seed * 2654435761u | 1u;
    failing = seed % 4 == 3;
    memset(&m, 0, sizeof m);
    m.late = seed & 1;
    Logged = 0;
    CenPsInit(&p);
    (void)CenPsAllow(&p, 0, 1);
    (void)CenPsLink(&p, 0, 1);
    for (now = 0; now < ms; ++now) {
        int call = 0;
        if (now >= phase) { /* quiet, keepalive, chat, voice, trickle around the limits, bulk */
            kind = Random(7);
            phase = now + 200 + Random(6000);
        }
        if (!Random(20000)) {
            allowed = !allowed;
            call |= CenPsAllow(&p, now, (int)allowed);
            memset(&m, 0, sizeof m);
            m.late = seed & 1;
            Logged = 0;
        }
        if (!Random(link ? 20000 : 1500)) {
            link = !link;
            if (link) firmware = 0xee; /* a new link starts with an unknown mode */
            call |= CenPsLink(&p, now, (int)link);
            memset(&m, 0, sizeof m);
            m.late = seed & 1;
            Logged = 0;
        }
        {
            static const uint32_t rate[7] = {0, 1, 12, 50, 130, 190, 900}; /* batches a second */
            unsigned side;
            for (side = 0; side < 2; ++side) {
                uint32_t frames, unicast;
                if (Random(1000) >= rate[kind] || (kind == 1 && side)) continue;
                frames = 1 + (kind == 6 ? Random(32) : 0);
                unicast = Random(8) ? frames : 0;
                if (allowed && link) {
                    EVENT e = {now, side, frames, unicast};
                    Log[Logged++] = e;
                }
                call |= CenPsFrames(&p, now, side, frames, unicast);
            }
        }
        if (call || seed % 4 == 2) due = now; /* some workers come every ms, called or not */
        if (busy && now >= busy) {
            int good = !failing || Random(4);
            if (good) firmware = p.InFlight;
            else firmware = 0xee;
            if (p.Stale) firmware = 0xee;
            else if (!good) ++failures;
            CenPsDone(&p, now, good);
            busy = 0;
            due = now;
        }
        if (!busy && now >= due) {
            uint8_t mode = CenPsAsk(&p, now, &Next);
            if (m.late) {
                (void)ModelAwake(&m, now);
                ModelSample(&m, now);
                if (now >= m.burst) m.burst = 0;
            }
            if (mode == NONE) {
                due = Next == CEN_PS_WAIT ? UINT64_MAX : now + Next;
                waits += Next == CEN_PS_WAIT;
                wrong += !Next;
            } else if (seed & 1) {
                busy = now + 1 + Random(30);
            } else {
                firmware = mode;
                CenPsDone(&p, now, 1);
                mode = CenPsAsk(&p, now, &Next);
                wrong += mode != NONE || !Next;
                due = Next == CEN_PS_WAIT ? UINT64_MAX : now + Next;
                waits += Next == CEN_PS_WAIT;
            }
        }
        if (!busy && !(failing && p.RetryAt > now)) {
            int want = !allowed || ModelAwake(&m, now);
            if (firmware != (want ? AWAKE : SAVE)) ++wrong;
            awake += want ? 1 : 0;
            if (!want && due != UINT64_MAX) ++idle;
        }
    }
    if (wrong || idle) printf("seed %u: %u ms in the wrong mode, %u ms with a timer for nothing\n",
                              seed, wrong, (unsigned)idle);
    CHECK(!wrong && !idle);
    CHECK(waits && awake && awake < ms);
    CHECK(p.Commands && p.Failures == failures);
}

int main(int argc, char **argv) {
    unsigned i, runs = argc > 1 ? (unsigned)atoi(argv[1]) : 200, first = argc > 2 ? (unsigned)atoi(argv[2]) : 1;
    TestNotAllowed();
    TestExchange();
    TestBurst();
    TestCalls();
    TestFailure();
    TestLinkAndPolicy();
    TestClock();
    for (i = first; i < first + runs; ++i) TestAgainstModel(i, 200000);
    printf("Centauri Wi-Fi power save tests: %u checks, %u failed\n", Checks, Failed);
    return Failed != 0;
}
