/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

#pragma once

/*
 * The MTP's side of a SoC sleep in Modern Standby: the owner of the "mtp" role
 * of the gate (include/AppleSocSleepGate.h). The MTP runs on through the sleep;
 * it only has to be told that the AP goes away. Aura holds its mailbox and
 * sends the AP power notice (AURASTBY op 8); this driver holds its DockChannel
 * and sends HOST_STATE. The order is Linux's for a firmware sleep on T8142
 * (the RTKit helper's AP idle notice, then dockchannel-hid's HOST_STATE SLEEP;
 * back: AP on, then HOST_STATE AWAKE).
 *
 * In Linux the sleep follows at once. Here it comes when every CPU is idle,
 * which may be much later or never, and an MTP told that the host sleeps may
 * not report a key. So the keyboard is at stake the whole time the MTP is down,
 * and most of what follows is about getting it back.
 *
 * Failure modes, each answered below or in the wiring (AppleMtpHidDriver.c):
 *
 * M1.  Idle while another role still runs: no sleep can follow, and the
 *      keyboard is deaf for nothing. The MTP goes last: only when its vote is
 *      the only one missing (OthersDown).
 * M2.  Aura refuses the notice (word 0: no MTP of Aura's, no epoch, no SoC
 *      sleep this boot). Nothing was sent. No vote, and no new try in this
 *      epoch.
 * M3.  The idle notice is not answered (PENDING, or no IDLE within
 *      APPLE_MTP_SLEEP_IDLE_100NS). A second one would assert the firmware;
 *      Aura never sends one. No vote, AP on asked for, no new try in this epoch.
 * M4.  HOST_STATE SLEEP is not sent, refused, or not answered in a second.
 *      Counted, and the vote goes on, as in Linux. The AWAKE is left out only
 *      if SLEEP was never sent or was refused; after no answer it is sent, as
 *      the firmware may have taken it (Linux leaves it out there).
 * M5.  A key, a touch or a request for the MTP on the way down or while down.
 *      Every step compares Activity; a change turns back at once. The frame's
 *      DPC queues the step, so a CPU runs until then and no sleep comes between.
 * M6.  Idle again right after a key: the next one is lost. The MTP stays up
 *      APPLE_MTP_SLEEP_QUIET_100NS after the last activity, after a wake and
 *      after the start of the epoch.
 * M7.  Another role comes up while the MTP is down. Some do for a moment (the
 *      SMC's owner reads its sensors); turning back each time would undo every
 *      sleep. Up to APPLE_MTP_SLEEP_OTHERS_100NS is let pass. The gate is shut
 *      meanwhile, so nothing but time is lost. Two short visits, each seen by
 *      one late step, are not one long one: once a step sees a role up, the
 *      next ones come on time until it is down again.
 * M8.  The SoC slept (the generation changed). A key may have ended it, and the
 *      MTP may hold its report until the host is awake: turn back at once, and
 *      M6 gives the key time to arrive.
 * M9.  Down and voted, but no sleep comes (a busy Windows, an Aura that does
 *      not commit). After APPLE_MTP_SLEEP_COMMIT_100NS the MTP comes back. This
 *      is nobody's fault, so it tries again, each time after twice the wait, up
 *      to APPLE_MTP_SLEEP_BACKOFF_MAX_100NS; a sleep or a new epoch resets it.
 * M10. The epoch ends, or ends and starts again between two steps. Epoch is
 *      compared, not only EpochActive: Aura took the idle wish back at the end,
 *      so an MTP that was down for the old epoch is not down for the new one.
 * M11. The driver stops while the MTP is down. Stopping turns back from any
 *      state; the wiring steps until awake, bounded by M13, before it closes
 *      the DockChannel.
 * M12. The vote outlives the idle. The vote is taken back first on the way
 *      back, before AP on is asked for, and given last on the way down.
 * M13. AP on is not answered. After APPLE_MTP_SLEEP_WAKE_100NS the host is
 *      called awake anyway and HOST_STATE AWAKE goes out; nothing else could
 *      bring the keyboard back, and Aura keeps trying.
 * M14. A command of this driver's crosses the sleep: an outstanding bootstrap
 *      or HID request when it starts, or a new one while down. Hold takes the
 *      channel and fails while anything is outstanding; while it is held,
 *      requests are refused busy (Linux: -EBUSY) and count as activity (M5).
 * M15. A timer keeps the CPUs waking while down, so no sleep can come. The step
 *      says when it wants to run next; while down that is only when a CPU runs
 *      anyway (but M7: the gate is shut then), and the 100 ms watchdog is
 *      stopped. Its record goes to the registry at the epoch's end only: a write
 *      brings the disk up, whose role then stays up for seconds.
 * M16. A clock that goes back, or a step that comes late: times are compared as
 *      differences, so a late step acts late, and never early.
 * M17. A Mac whose Aura never sleeps the SoC, or a user who does not want it. On
 *      only where Aura is set up for it, or as the driver-key value SocSleep
 *      says (gate failure mode 30). Off: nothing here runs, the role never votes.
 *
 * Pure: no allocation, no locks, no waiting. The caller runs one step at a time
 * at PASSIVE_LEVEL.
 */

#include <stdint.h>

/* AURASTBY op 8 (Aura's HV_STANDBY_CTL_SOC_MTP_AP_POWER): the argument and the word. */
#define APPLE_MTP_AP_POWER_STATUS 0ULL
#define APPLE_MTP_AP_POWER_IDLE   1ULL
#define APPLE_MTP_AP_POWER_ON     2ULL

#define APPLE_MTP_AP_WORD_IDLE       (1ULL << 0)
#define APPLE_MTP_AP_WORD_WAITING    (1ULL << 1)
#define APPLE_MTP_AP_WORD_PENDING    (1ULL << 2)
#define APPLE_MTP_AP_WORD_WANT(w)    (((w) >> 4) & 3ULL) /* the wish Aura last acted on */
#define APPLE_MTP_AP_WORD_ACCEPTED   (1ULL << 63)

#define APPLE_MTP_SLEEP_MS(ms) ((uint64_t)(ms) * 10000ULL)

#define APPLE_MTP_SLEEP_QUIET_100NS       APPLE_MTP_SLEEP_MS(5000)   /* M6 */
#define APPLE_MTP_SLEEP_IDLE_100NS        APPLE_MTP_SLEEP_MS(2000)   /* M3: Aura's own bound is 1 s */
#define APPLE_MTP_SLEEP_HOST_100NS        APPLE_MTP_SLEEP_MS(1000)   /* M4 */
#define APPLE_MTP_SLEEP_OTHERS_100NS      APPLE_MTP_SLEEP_MS(2000)   /* M7 */
#define APPLE_MTP_SLEEP_COMMIT_100NS      APPLE_MTP_SLEEP_MS(30000)  /* M9 */
#define APPLE_MTP_SLEEP_BACKOFF_100NS     APPLE_MTP_SLEEP_MS(30000)  /* M9: the first wait */
#define APPLE_MTP_SLEEP_BACKOFF_MAX_100NS APPLE_MTP_SLEEP_MS(480000) /* M9 */
#define APPLE_MTP_SLEEP_WAKE_100NS        APPLE_MTP_SLEEP_MS(2000)   /* M13 */

typedef enum _APPLE_MTP_SLEEP_STATE {
    AppleMtpSleepAwake = 0,
    AppleMtpSleepIdling, /* AP idle asked for */
    AppleMtpSleepHost,   /* HOST_STATE SLEEP sent */
    AppleMtpSleepDown,   /* voted */
    AppleMtpSleepWaking  /* AP on asked for */
} APPLE_MTP_SLEEP_STATE;

typedef enum _APPLE_MTP_HOST_ANSWER {
    AppleMtpHostNone = 0, /* M4: nothing yet */
    AppleMtpHostTaken,
    AppleMtpHostRefused
} APPLE_MTP_HOST_ANSWER;

/* Why the MTP last came back. */
typedef enum _APPLE_MTP_SLEEP_REASON {
    AppleMtpSleepReasonNone = 0,
    AppleMtpSleepReasonEpoch,    /* M10 */
    AppleMtpSleepReasonStop,     /* M11, M17 */
    AppleMtpSleepReasonActivity, /* M5 */
    AppleMtpSleepReasonSlept,    /* M8 */
    AppleMtpSleepReasonOthers,   /* M7 */
    AppleMtpSleepReasonNoCommit, /* M9 */
    AppleMtpSleepReasonRefused,  /* M2 */
    AppleMtpSleepReasonNoAnswer  /* M3 */
} APPLE_MTP_SLEEP_REASON;

/* M15: when the next step should come. Any event (epoch, activity, stop) brings one sooner. */
typedef enum _APPLE_MTP_SLEEP_NEXT {
    AppleMtpSleepNextEvent = 0, /* not before an event */
    AppleMtpSleepNextPoll,      /* in about 20 ms */
    AppleMtpSleepNextSlow,      /* in about 500 ms */
    AppleMtpSleepNextLazy       /* in about 500 ms, but never wake a CPU for it */
} APPLE_MTP_SLEEP_NEXT;

/* Read afresh for each step. */
typedef struct _APPLE_MTP_SLEEP_INPUTS {
    uint64_t Now;        /* 100 ns, running on through a sleep */
    uint64_t Activity;   /* M5: grows on every input frame, comm event and HID request */
    uint64_t Epoch;      /* M10: grows on every epoch start */
    uint64_t Generation; /* M8: op 6 word */
    int Enabled;         /* M17, and the gate is bound */
    int Stopping;        /* M11 */
    int EpochActive;
    int OthersDown;      /* M1 */
    APPLE_MTP_HOST_ANSWER Host; /* the answer to the last HOST_STATE sent */
} APPLE_MTP_SLEEP_INPUTS;

typedef struct _APPLE_MTP_SLEEP_OPS {
    /* M14: take the channel (1; returns 0 while anything is outstanding) or give it back (0). */
    int (*Hold)(void *Context, int Take);
    /* Op 8; returns Aura's word, at once. */
    uint64_t (*ApPower)(void *Context, uint64_t Want);
    /* HOST_STATE, APPLE_MTP_HOST_STATE_*; 0: not sent. Does not wait for the answer. */
    int (*HostState)(void *Context, uint8_t State);
    /* M12: the gate member's Stopped (1) and Starting (0). */
    void (*Vote)(void *Context, int Down);
} APPLE_MTP_SLEEP_OPS;

typedef struct _APPLE_MTP_SLEEP {
    APPLE_MTP_SLEEP_STATE State;
    APPLE_MTP_SLEEP_REASON LastReason;
    int HostAsleep;    /* M4: AWAKE is owed */
    int Voted;
    int Seen;          /* an epoch was seen since the last one ended */
    int GaveUp;        /* M2, M3: not again in this epoch */
    int OthersUp;      /* M7: OthersUpSince counts */
    uint64_t Epoch;
    uint64_t Activity;
    uint64_t Generation;
    uint64_t QuietSince;
    uint64_t StateSince;
    uint64_t OthersUpSince;
    uint64_t Backoff;      /* M9: the last wait; 0: none yet */
    uint64_t BackoffSince;
    uint64_t LastWord;

    uint32_t Idles;        /* tries */
    uint32_t Downs;        /* votes */
    uint32_t Slept;        /* M8 */
    uint32_t Refused;      /* M2 */
    uint32_t NoAnswer;     /* M3 */
    uint32_t HostFailures; /* M4 */
    uint32_t ActivityBacks;/* M5 */
    uint32_t OthersBacks;  /* M7 */
    uint32_t NoCommits;    /* M9 */
    uint32_t WakeTimeouts; /* M13 */
} APPLE_MTP_SLEEP;

/* One step; may change the state more than once when nothing has to be waited for. */
APPLE_MTP_SLEEP_NEXT
AppleMtpSleepStep(
    APPLE_MTP_SLEEP *Sleep,
    const APPLE_MTP_SLEEP_INPUTS *Inputs,
    const APPLE_MTP_SLEEP_OPS *Ops,
    void *Context
    );
