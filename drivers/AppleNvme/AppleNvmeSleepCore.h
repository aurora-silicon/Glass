/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_NVME_SLEEP_CORE_H
#define NTASI_APPLE_NVME_SLEEP_CORE_H

/*
 * The ANS side of a SoC sleep: AppleNvme's half of the SoC sleep gate's ANS role
 * (include/AppleSocSleepGate.h). It follows the Linux T8142 driver (apple.c, the generic
 * needs_ioq_registers path): the device suspend flushes, quiesces and sends the shutdown
 * notification with SHN = 3 and CC.EN kept, and leaves RTKit running and SART open. Aura then
 * checks the controller at the commit (CSTS.SHST complete), idles the firmware and clears the
 * run bit (its hv_s2r_ans.c). The way back starts from what Aura left: a run bit still set
 * means nothing touched ANS and a controller reset is enough; a clear one means the firmware
 * was idled and maybe powered off, so SART goes back in, then the run bit, then RTKit's warm
 * restart, then the controller.
 *
 * The restarted firmware is not a cold one. It says HELLO unprompted, sends the endpoint map of
 * the session it had before the sleep, asks for no buffer and expects no endpoint start, and
 * reports on about 70 ms later (Linux apple_nvme_resume_early(), apple_rtkit_sleep_return_start(),
 * the same on every Mac measured).
 *
 * Failure modes, each answered below by the number:
 *
 * Park (the device suspend):
 *  P1. I/O still in flight at the shutdown notification: lost writes. The caller drains its
 *      queues and flushes before it parks; the park refuses a controller that is not started.
 *  P2. A controller that is not up (never started, or CC.EN clear): NOT_ENABLED, nothing written.
 *  P3. The controller reports a fatal status (CSTS.CFS) before or during the shutdown: FATAL.
 *  P4. The shutdown never completes: TIMEOUT after the poll budget. The I/O queues are gone
 *      either way once SHN is written, so the controller says so (io_queues_created false): a
 *      full stop after a failed park must not send admin commands to a shut-down controller.
 *  P5. The wrong shutdown: Aura's check wants SHN = 3 (both bits) with CC.EN set, as Linux's
 *      sleep_shn on T8132/T8140/T8142. The park writes exactly that and keeps every other CC bit.
 *  P6. Firmware messages during the wait (syslog, ioreport) go unanswered and the firmware
 *      stalls. The park services RTKit on every poll.
 *  P7. The firmware is not running (crashed, or stopped by someone): NOT_RUNNING; Aura's check
 *      would refuse it as NOT_RUNNING too.
 *  P8. A message waits in the mailbox when the vote goes: Aura refuses BUSY at every try. The
 *      park services RTKit once more after SHST and refuses BUSY itself.
 *  P9. A second park while parked: nothing written, the first park's report stays.
 *  P10. A refusal after the shutdown notification (P3, P4, P7, P8): the firmware may be fine but
 *      the controller has no queues left, and I/O sent to it never ends. The caller asks
 *      ntasi_ans_sleep_needs_restart and starts the controller again before it takes I/O.
 *  Any refusal leaves the role up: the caller votes only on PARK_OK.
 *
 * Return (the device resume), after AppleSocSleepMemberStarting has revoked the allowance:
 *  R1. A return without a park: NOT_PARKED; the caller's ordinary start runs.
 *  R2. The run bit still set: Aura never stopped ANS (no SoC sleep, or a refusal before its
 *      stop). CONTROLLER: the controller start's own disable/enable resets it; RTKit, SART and
 *      PMGR are not touched.
 *  R3. The run bit clear: Aura idled the firmware and the SoC may have powered it off. RTKIT:
 *      never a PMGR reset (ps_ans2 resets SError on T8142); SART first, then the run bit, then
 *      the RTKit warm restart (R10), then the controller.
 *  R4. A saved SART slot reads armed with another entry after the sleep. The power left that in it:
 *      nobody else has the SART while the firmware is halted. A return that took it for another
 *      owner's entry and refused lost the disk (measured on J815). Every saved entry is written
 *      back whatever its slot reads, as Linux does.
 *  R5. SART kept its entries (no power loss): the same entries go in again, nothing else changes.
 *  R6. The driver's own SART grants lost: they cover the buffers the firmware got at its boot,
 *      and the restarted firmware writes its logs there again without asking. They are saved
 *      with the firmware's entries, come back with them, and stay the driver's (a replayed grant
 *      taken for a protected one would leak a slot per sleep).
 *  R7. An owned grant that the park did not save: no buffer of the parked session, so the replay
 *      revokes it (after its conflict check, before its writes), while the firmware is halted.
 *  R8. A full stop (shutdown, hibernation, adapter stop, bus reset) while parked: the caller
 *      revokes first (Starting) and drops the park (ntasi_ans_sleep_forget), then stops in full.
 *  R9. The adapter stop StorPort sends right after the power-down that parked: it belongs to that
 *      power-down, and a full stop there ends the park and its vote at once, so no SoC sleep is
 *      ever allowed and every idle period costs a full stop and a cold start of the firmware.
 *      Linux keeps the RTKit session for every sleep that is not a power-off. The first stop
 *      after a runtime power-down keeps what that power-down left (the park, or a role that
 *      stayed up after a refusal); the next one is a real stop (R8). Any other power request, a
 *      return and a dropped park end the expectation, so it cannot swallow a later stop.
 *  R10. The restarted firmware is answered as at a cold boot (buffers taken away, endpoints
 *      started, a map reply without the map): it goes on with a session the driver has dropped
 *      and never reports on. The disk is gone, and Windows with it minutes later (bug check
 *      0xEF, measured on J815). RTKIT runs the warm restart: buffers and endpoints kept, the map
 *      echoed, nothing started.
 *  R11. The last part of the map must be answered with endpoint 0x20 only, whatever the driver
 *      started itself. A session adopted from the UEFI driver has started nothing here, so the
 *      answer cannot come from the driver's own list.
 *  R12. An adopted session must stay one. After the restart the runtime says "booted", and the
 *      next full stop would run the RTKit shutdown handshake, which post-M4 ANS firmware answers
 *      with a crash. The flag goes back to what it was before the sleep.
 *  R13. The firmware's OSLog counter must be echoed: with one outstanding it takes no AP power
 *      notice. Taken for a protocol error, it even marked a healthy disk dead. The restart turns
 *      the echo on and, as Linux, only counts system messages it does not know.
 *  R14. The firmware never reports on: the wait ends at the caller's deadline with the status and
 *      step kept, nothing is reset, and the caller answers no I/O with a success.
 *  R15. A log message between HELLO and the endpoint map fails the restart: it is answered, and
 *      the wait for the map goes on.
 *  R16. The mailbox's receive enable went with ANS's power: the firmware's HELLO never arrives.
 *      It is set again before the run bit, as Linux's warm restart does. Aura sets it at the wake,
 *      but only if ANS has its power back by then.
 *  R17. A slot does not take its entry. The firmware is started all the same, as on Linux: refusing
 *      loses the disk for certain. The slots and what the first one read are kept for the log and
 *      the trial's stop, because nothing else would explain a firmware that then stays silent.
 *
 * No function here blocks beyond its poll budget, allocates, or touches pageable memory.
 */

#include "AppleNvmeControllerCore.h"
#include "../AppleDart/AppleSartRuntimeCore.h"
#include "../AppleRtkit/AppleRtkitRuntimeCore.h"

enum ntasi_ans_sleep_result {
    NTASI_ANS_SLEEP_OK = 0,
    NTASI_ANS_SLEEP_ERR_ARGUMENT = -1,
    NTASI_ANS_SLEEP_ERR_NOT_ENABLED = -2,  /* P2 */
    NTASI_ANS_SLEEP_ERR_FATAL = -3,        /* P3 */
    NTASI_ANS_SLEEP_ERR_TIMEOUT = -4,      /* P4 */
    NTASI_ANS_SLEEP_ERR_NOT_RUNNING = -5,  /* P7 */
    NTASI_ANS_SLEEP_ERR_BUSY = -6,         /* P8 */
    NTASI_ANS_SLEEP_ERR_NOT_PARKED = -7,   /* R1 */
};

enum ntasi_ans_sleep_path {
    NTASI_ANS_SLEEP_PATH_NONE = 0,
    NTASI_ANS_SLEEP_PATH_CONTROLLER, /* R2 */
    NTASI_ANS_SLEEP_PATH_RTKIT,      /* R3 */
};

/* What the park needs besides the controller's registers. */
struct ntasi_ans_sleep_ops {
    bool (*cpu_running)(void *opaque);   /* the ASC run bit and status (P7, R2/R3) */
    bool (*mailbox_empty)(void *opaque); /* nothing waits in I2A (P8) */
    void (*service)(void *opaque);       /* answers RTKit (P6, P8) */
    void (*receive_enable)(void *opaque); /* I2A takes the firmware's messages (R16) */
};

struct ntasi_ans_sleep {
    bool parked;
    bool stop_due;      /* R9: the stop of a runtime power-down has not come yet */
    int last_park;      /* the last park's result */
    uint32_t cc;        /* CC and CSTS after the park */
    uint32_t csts;
    uint32_t polls;     /* SHST polls the park took */
    struct ntasi_sart_replay replay; /* R4, R17: what the last return found and wrote */
    enum ntasi_ans_sleep_path last_path;
    int restart_status;    /* R14: the last warm restart's result and the step it got to */
    uint32_t restart_step; /* enum ntasi_rtkit_boot_step */
    struct ntasi_sart_saved sart;
};

/*
 * The park (P1-P9). The caller has drained and flushed. On OK the controller is shut down with
 * CC.EN kept, the firmware runs with an empty mailbox, and the SART entries of the firmware and
 * of the driver are saved. Anything else: the role stays up, and the caller stops in full.
 */
int ntasi_ans_sleep_park(struct ntasi_ans_sleep *sleep,
                         struct ntasi_ans_controller *controller,
                         struct ntasi_sart_runtime *sart,
                         const struct ntasi_ans_sleep_ops *ops, void *opaque,
                         uint32_t poll_limit);

/*
 * The start of the return (R1-R7, R16): picks the path from the run bit and, on the RTKIT path,
 * puts the saved SART entries back and opens the mailbox. The caller then runs the path: CONTROLLER, the controller start;
 * RTKIT, ntasi_ans_sleep_restart() and the controller start, with no PMGR reset.
 */
int ntasi_ans_sleep_return(struct ntasi_ans_sleep *sleep,
                           struct ntasi_sart_runtime *sart,
                           const struct ntasi_ans_sleep_ops *ops, void *opaque,
                           enum ntasi_ans_sleep_path *path);

/*
 * R10-R15: sets the run bit and takes the firmware through its warm restart. `rtkit` is the
 * session from before the sleep, booted or adopted. `now_us` and `deadline_us` bound the whole
 * restart (R14). Returns an enum ntasi_rtkit_runtime_result.
 */
int ntasi_ans_sleep_restart(struct ntasi_ans_sleep *sleep,
                            struct ntasi_rtkit_runtime *rtkit,
                            uint64_t (*now_us)(void *opaque), void *now_opaque,
                            uint64_t deadline_us);

/* R8: drops a park without a return. */
void ntasi_ans_sleep_forget(struct ntasi_ans_sleep *sleep);

/* P10: after a refused park, whether the controller must be started again before any I/O. */
bool ntasi_ans_sleep_needs_restart(const struct ntasi_ans_sleep *sleep,
                                   const struct ntasi_ans_controller *controller);

/*
 * R9: every adapter power request says whether it was a runtime power-down whose result the
 * adapter stop after it must keep.
 */
void ntasi_ans_sleep_expect_stop(struct ntasi_ans_sleep *sleep, bool expected);

/* R9: an adapter stop. True once per expected stop: keep the state. False: stop in full. */
bool ntasi_ans_sleep_take_stop(struct ntasi_ans_sleep *sleep);

#endif
