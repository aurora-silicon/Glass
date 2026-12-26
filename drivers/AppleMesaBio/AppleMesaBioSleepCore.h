/* SPDX-License-Identifier: MIT */

#pragma once

/*
 * Touch ID's side of a SoC sleep in Modern Standby: the owner of the "sep" role
 * of the gate (include/AppleSocSleepGate.h). Aura puts the SEP to sleep and
 * wakes it, and for that it needs the SEP's mailbox to itself. This driver is
 * the mailbox's only user in Windows, so it goes quiet first: the capture in
 * progress is put aside, the sensor is switched off, what the SEP still sends is
 * answered, and only then comes the vote.
 *
 * Failure modes, each answered below, in the wiring (AppleMesaBioSleep.c) or in
 * the backend (AppleMesaBioJ804.c, "SoC sleep"):
 *
 * B1.  A vote while a request to the SEP waits for its answer. Every request is
 *      synchronous and made under the driver's lock, and so is every step.
 * B2.  A message waits in the mailbox when the vote is given, or arrives later:
 *      Aura does not sleep then, and nobody would read it. Vote only after
 *      Drain found the mailbox quiet; look again right after the vote, and at
 *      every step while down. The vote is taken back before the answer goes out.
 * B3.  A request for the SEP or the sensor while down. Use() takes the vote back
 *      and unparks before the request goes on. Windows' pended match capture and
 *      its presence request are not such requests: they are put aside and given
 *      back (otherwise Windows Hello would keep the SEP up all night).
 * B4.  An enrolment is open, or a template is not saved yet: parking would lose
 *      it. Busy: not parked, and looked at again later.
 * B5.  Down too early: the sensor is switched off under a user who just touched
 *      it, or between two requests of one unlock. Quiet for
 *      APPLE_MESA_SLEEP_QUIET_100NS first, counted from the last request, from
 *      the start of the epoch and from the last unpark.
 * B6.  The epoch ends and starts again while the display stays off. Getting the
 *      sensor back takes seconds and nobody can use it in the dark, so only the
 *      display, a request or the loss of the gate ends the park. The gate asks
 *      again at each epoch and the wiring repeats the vote (it answers a query
 *      with what it last said).
 * B7.  The display goes on and off between two steps. Nothing to do, and the
 *      park goes on: no request came in.
 * B8.  The sensor has lost its patch, session and calibration, as after every
 *      sleep in Linux. Unpark always starts from a switched off sensor and
 *      calibrates it again (backend).
 * B9.  The sensor does not come back. The capture that was put aside is
 *      answered "try again", the next request tries once more, and after a few
 *      failures the sensor is reported as failed. Never a bugcheck (backend).
 * B10. Park is refused (no SEP attached, a stub backend). Never a vote, and no
 *      new try in this epoch.
 * B11. Steps on a timer keep the CPUs from their idle state, and then there is
 *      no sleep to be had. Parked, down and busy use the timer that never wakes
 *      a CPU; only the quiet wait uses the other one, for seconds.
 * B12. The driver stops while down. Leave() takes the vote back and leaves the
 *      sensor off; it comes back with the first step or request after the
 *      restart.
 * B13. The clock of a late or an early step. Differences are signed and only
 *      compared with "at least", so a step can be as late as it likes.
 * B14. The capture that was put aside is cancelled while parked. The backend
 *      forgets it and nothing is started at unpark (backend).
 * B15. The SEP was lost in the sleep. Aura reports an empty and full mailbox;
 *      every send times out, and B9 bounds how often that is tried.
 *
 * Every function is called under the driver's lock at PASSIVE_LEVEL.
 */

#include <stdint.h>

/* From the last request to the park. An unlock's requests come within a second. */
#define APPLE_MESA_SLEEP_QUIET_100NS (5ll * 10000000ll)

typedef enum {
    AppleMesaSleepAwake = 0,
    AppleMesaSleepParked, /* the sensor is off; no vote */
    AppleMesaSleepDown,   /* parked, and the vote is given */
} APPLE_MESA_SLEEP_STATE;

/* When the next step is due, if no event comes first. */
typedef enum {
    AppleMesaSleepNextEvent = 0, /* only on an event */
    AppleMesaSleepNextSlow,      /* in half a second */
    AppleMesaSleepNextLazy,      /* in half a second, but without waking a CPU */
} APPLE_MESA_SLEEP_NEXT;

typedef struct {
    int (*Park)(void *Ctx);           /* 0: refused, nothing changed */
    int (*Drain)(void *Ctx);          /* answer what the SEP sends; 1: quiet now */
    int (*MailWaiting)(void *Ctx);    /* 1: the SEP has sent something */
    void (*Vote)(void *Ctx, int Down);
    void (*Unpark)(void *Ctx);
} APPLE_MESA_SLEEP_OPS;

typedef struct {
    int64_t Now;         /* 100 ns, interrupt time */
    int64_t Epoch;       /* counts the gate's queries */
    uint64_t Generation; /* the gate's count of SoC sleeps */
    int Enabled;         /* the gate is there */
    int EpochActive;
    int DisplayOn;
    int Busy;            /* B4 */
    int Stopping;
} APPLE_MESA_SLEEP_INPUTS;

typedef struct {
    APPLE_MESA_SLEEP_STATE State;
    int64_t Epoch;
    int64_t QuietSince;
    uint64_t Generation;
    int InEpoch;
    int GaveUp;
    /* For the diagnostics value only. */
    uint32_t Parks;
    uint32_t ParksRefused;
    uint32_t Votes;
    uint32_t Mails; /* messages from the SEP that took a vote back */
    uint32_t Slept; /* SoC sleeps seen while down */
    uint32_t Unparks;
    uint32_t UnparksForUse;
} APPLE_MESA_SLEEP;

/* One step. Returns when the next one is due. */
APPLE_MESA_SLEEP_NEXT AppleMesaSleepStep(APPLE_MESA_SLEEP *Sleep, const APPLE_MESA_SLEEP_INPUTS *In,
                                         const APPLE_MESA_SLEEP_OPS *Ops, void *Ctx);

/*
 * A request came in. NeedsHardware: it must find the SEP and the sensor up, and
 * after this call they are (or have failed, B9). Returns 1 if it unparked; a
 * step is due then.
 */
int AppleMesaSleepUse(APPLE_MESA_SLEEP *Sleep, int64_t Now, int NeedsHardware,
                      const APPLE_MESA_SLEEP_OPS *Ops, void *Ctx);

/* The driver stops (B12). */
void AppleMesaSleepLeave(APPLE_MESA_SLEEP *Sleep, const APPLE_MESA_SLEEP_OPS *Ops, void *Ctx);
