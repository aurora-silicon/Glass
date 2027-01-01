/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_AOP_SLEEP_CORE_H
#define NTASI_APPLE_AOP_SLEEP_CORE_H

/*
 * The AOP's side of a SoC sleep in Modern Standby: the owner of the "aop" role of the gate
 * (include/AppleSocSleepGate.h) stops the AOP's endpoints and tells it the AP goes idle, then
 * votes; on the way back it tells it the AP is on and restarts the endpoints. This is Linux's
 * aop.rs sleep_enter / sleep_undo / aop_resume, which T8142 runs for s2idle too
 * (HW_CFG_T8142.sleep_in_s2idle): the AOP keeps running through the sleep, so the wake is warm,
 * and a stopped endpoint keeps its rings, so nothing is set up again.
 *
 * Failure modes, each answered below or in the wiring (AppleAopT8152Hw.c) by the number:
 *
 * S1.  Sleeping while audio runs. Display-off playback is still a standby epoch. The stop wants
 *      every stream stopped (no service running, LEAP down, no render) and the amps idle (no
 *      output, no sense); otherwise the role stays up and the SoC does not sleep.
 * S2.  A stream ends inside an epoch. No second QUERY comes, so the decision is level-triggered:
 *      a stream stop asks for it again, as the epoch start does.
 * S3.  The stop runs inside the gate's callback. That callback is the PEP's display-off path; up
 *      to a second per endpoint there would hold the PEP and every other member. The callback
 *      only binds the gate and asks a worker.
 * S4.  An endpoint does not answer its stop (timeout, send refused). The stop goes no further,
 *      the endpoints that stopped are started again, and the role stays up (Linux sleep_enter).
 * S5.  The AP-idle notice gets no answer, or the wrong one. The idle flag is set before the
 *      notice, as it may have been taken anyway, so the undo sends the AP-on notice too.
 * S6.  The AOP was never booted, or no endpoint was started. Nothing is stopped and nothing is
 *      voted: an AOP in an unknown state is not called stopped.
 * S7.  A crashed firmware. This driver has no crash report; a firmware that answers nothing is
 *      S4 on the first endpoint and keeps the role up.
 * S8.  The wake order. AP on first, then START to each endpoint that stopped, in endpoint order
 *      (T8142 has no other order in Linux). One that does not restart is counted; the others are
 *      still started (Linux sleep_undo).
 * S9.  The AOP lost power in the sleep (run bit clear on the way back). Every notice would time
 *      out on a dead firmware, and T8152 must never have CPU_RUN cleared and set again, so no
 *      restart is tried: nothing is sent, the AOP is marked lost, and from then on no stream
 *      starts, the broker refuses, the amps stay off and the role never votes, until a reboot.
 * S10. Something needs the AOP while it sleeps: a stream starts, the display comes on, the
 *      epoch is over, the driver stops. Each wakes it first, after the member's Starting and
 *      before any mailbox access. The sensor broker is refused instead: its 50 ms poll would undo
 *      every sleep at once.
 * S11. The amps. The tripwire stops with the timers, so the amps are shut and SDZ dropped before
 *      the stop, as at release; this is no emergency cutoff and latches none. On the way back they
 *      come up only through their boot init (DVC locked, read back), never from a state a SoC
 *      sleep may have lost, and only if they were up with no cutoff or trip latched: a sleep never
 *      clears a fault.
 * S12. The timers (the 2 ms DMA poll, the 50 ms watchdog) would keep a CPU waking. They are
 *      stopped before the stop, outside the control lock (the watchdog takes it), under a
 *      transition lock that a stream start also holds, so no stream starts in between; a failed
 *      stop and the wake start them again.
 * S13. The acks. A SLEEP or START answer is taken for any endpoint, in any state, as Linux's
 *      sleep_answered does; it never fails the endpoint's handshake.
 * S14. A Mac whose Aura never sleeps the SoC, or a user who does not want it. On only where Aura
 *      is set up for it, or as the driver-key value SocSleep says (gate failure mode 30), and only
 *      on a board Linux sleeps the AOP on for s2idle (T8142). Off: the AOP is never stopped and
 *      the role never votes, so the SoC never sleeps: as before.
 * S15. Twice in a row. A stop while asleep, or a wake while awake, does nothing.
 * S16. The gate says "cold" (the SoC slept). That is the point of the sleep, not a loss: the run
 *      bit decides whether the AOP is warm or lost (S9); "cold" decides only whether the AP-side
 *      parts (the jack codec) are set up again.
 * S17. The device is in D3 (Suspended, from the S0ix/S4 D0 exit) when a stop or a wake runs. The
 *      D0 exit stopped the streams and the timers, and nothing may touch the codec or the amps
 *      until the D0 entry has seen whether the AOP kept running. The AOP itself still runs in D3,
 *      so its endpoints may be stopped and woken, but the timers, the amps (S11) and the jack
 *      codec (S16) are left to the D0 entry: it brings them back only if it finds the AOP live,
 *      and it starts no timer while the AOP sleeps (the wake does that).
 * S18. The SoC sleep takes the power of the two I2C blocks the codec and the amps hang on. Their
 *      control word is then back at its reset value, every transfer times out, the amps' boot init
 *      of S11 fails, and that latches the cutoff: no speaker until a reboot (J815, 2026-12-25). The
 *      word the loader set is kept at the first use of a boot and put back whenever the block comes
 *      up without it (AppleI2cCore.h K1-K6).
 *
 * Pure: no allocation, no locks, no I/O. The transport is behind ops; the caller holds the
 * control lock around every call.
 */

#include <stdbool.h>
#include <stdint.h>

#define NTASI_AOP_SLEEP_EP_FIRST   0x20u
#define NTASI_AOP_SLEEP_EP_COUNT   17u    /* 0x20..0x30, one bit each (aop.rs AFK_ENDPOINT_COUNT) */
#define NTASI_AOP_SLEEP_TIMEOUT_MS 1000u  /* Linux AFK_SLEEP_TIMEOUT_MS */

/* RTKit management: SET_AP_PWR_STATE, answered with the same type and the state taken. */
#define NTASI_AOP_MGMT_TYPE_AP_PWR  0xbu
#define NTASI_AOP_AP_PWR_ON         0x20u
#define NTASI_AOP_AP_PWR_IDLE       0x201u

enum ntasi_aop_sleep_result {
    NTASI_AOP_SLEEP_OK = 0,
    NTASI_AOP_SLEEP_NOTHING,      /* S6, S15: nothing was stopped */
    NTASI_AOP_SLEEP_EP_FAILED,    /* S4 */
    NTASI_AOP_SLEEP_AP_FAILED,    /* S5 */
};

enum ntasi_aop_wake_result {
    NTASI_AOP_WAKE_NONE = 0,      /* S15: was not asleep */
    NTASI_AOP_WAKE_WARM,          /* S8 */
    NTASI_AOP_WAKE_LOST,          /* S9 */
};

/* What the stop needs; the caller reads it under the control lock. S1, S6, S9, S14. */
struct ntasi_aop_sleep_inputs {
    bool enabled;      /* S14 */
    bool gate_bound;
    bool epoch;        /* the gate's EpochActive */
    bool booted;       /* S6 */
    bool streams_idle; /* S1 */
    bool amps_idle;    /* S1 */
};

struct ntasi_aop_sleep_ops {
    /* Send msg to endpoint ep and wait up to NTASI_AOP_SLEEP_TIMEOUT_MS for its SLEEP or START
     * answer. false: not sent or not answered. */
    bool (*sw)(void *ctx, uint8_t ep, uint64_t msg);
    /* Send SET_AP_PWR_STATE(state) and wait for the answer; *taken is the state it carries.
     * false: not sent or not answered. */
    bool (*ap_power)(void *ctx, uint32_t state, uint32_t *taken);
};

struct ntasi_aop_sleep {
    bool     asleep;
    bool     ap_idle;  /* S5: set before the idle notice */
    bool     lost;     /* S9: until a reboot */
    uint32_t stopped;  /* bit (ep - 0x20): the endpoints the stop reached */

    uint32_t sleeps;         /* stops that completed */
    uint32_t wakes;          /* warm wakes */
    uint32_t stop_failures;  /* S4, S5 */
    uint32_t wake_failures;  /* S8: notices not answered on the way back */
    uint32_t losses;         /* S9 */
    uint8_t  last_failed_ep; /* 0: the AP notice; 0x20..: that endpoint */
};

/* S1, S6, S9, S14: whether the AOP should be stopped now. */
bool ntasi_aop_sleep_want(const struct ntasi_aop_sleep *s, const struct ntasi_aop_sleep_inputs *in);

/*
 * S4, S5, S6, S15: stop every started endpoint (bit (ep - 0x20) of started) in order, then the
 * AP-idle notice. Anything short of all of it is undone, and the result says what failed. OK
 * means asleep: the caller stops its timers and votes.
 */
enum ntasi_aop_sleep_result ntasi_aop_sleep_enter(struct ntasi_aop_sleep *s, uint32_t started,
                                                  const struct ntasi_aop_sleep_ops *ops,
                                                  void *ctx);

/* S8, S9, S15, S16: the way back. run is the ASC's CPU_RUN bit, read before anything is sent. */
enum ntasi_aop_wake_result ntasi_aop_sleep_wake(struct ntasi_aop_sleep *s, bool run,
                                                const struct ntasi_aop_sleep_ops *ops, void *ctx);

/* S10: whether the sensor broker may reach the AOP now. */
bool ntasi_aop_sleep_broker_allowed(const struct ntasi_aop_sleep *s);

/* The AFK message that stops one endpoint for a sleep; START (0xa3) restarts it. */
uint64_t ntasi_aop_afk_msg_sleep(void);

/* The management message for SET_AP_PWR_STATE(state). */
uint64_t ntasi_aop_mgmt_ap_power(uint32_t state);

/* S13: whether msg (on an AFK endpoint) is a SLEEP or START answer. */
bool ntasi_aop_afk_is_sleep_answer(uint64_t msg);

/* Whether msg (on endpoint 0) is an AP power answer; *state is the state it carries. */
bool ntasi_aop_mgmt_ap_power_answer(uint64_t msg, uint32_t *state);

#endif /* NTASI_APPLE_AOP_SLEEP_CORE_H */
