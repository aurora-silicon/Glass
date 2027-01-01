/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/* The MTP's side of a SoC sleep; see AppleMtpSleepCore.h for M1..M17. */

#include "AppleMtpSleepCore.h"

#include "AppleMtpProtocol.h"

/* M16 */
static int
Elapsed(
    uint64_t Now,
    uint64_t Since,
    uint64_t Bound
    )
{
    return (int64_t)(Now - Since) >= (int64_t)Bound;
}

static void
Enter(
    APPLE_MTP_SLEEP *Sleep,
    APPLE_MTP_SLEEP_STATE State,
    uint64_t Now
    )
{
    Sleep->State = State;
    Sleep->StateSince = Now;
}

/* M3: the answer to this idle wish, and nothing else on its way. */
static int
IsIdle(
    uint64_t Word
    )
{
    return (Word & APPLE_MTP_AP_WORD_IDLE) != 0U &&
           (Word & (APPLE_MTP_AP_WORD_WAITING | APPLE_MTP_AP_WORD_PENDING)) == 0U &&
           APPLE_MTP_AP_WORD_WANT(Word) == APPLE_MTP_AP_POWER_IDLE;
}

/* M13 */
static int
IsOn(
    uint64_t Word
    )
{
    return (Word & (APPLE_MTP_AP_WORD_IDLE | APPLE_MTP_AP_WORD_WAITING |
                    APPLE_MTP_AP_WORD_PENDING)) == 0U &&
           APPLE_MTP_AP_WORD_WANT(Word) == APPLE_MTP_AP_POWER_ON;
}

/* M5, M7..M11: why the MTP must not go or stay down; None to go on. */
static APPLE_MTP_SLEEP_REASON
TurnBack(
    APPLE_MTP_SLEEP *Sleep,
    const APPLE_MTP_SLEEP_INPUTS *Inputs
    )
{
    if (Inputs->Stopping || !Inputs->Enabled)
        return AppleMtpSleepReasonStop;
    if (!Inputs->EpochActive || Inputs->Epoch != Sleep->Epoch)
        return AppleMtpSleepReasonEpoch;
    if (Sleep->State == AppleMtpSleepDown &&
        Inputs->Generation != Sleep->Generation) {
        Sleep->Slept++;
        Sleep->Backoff = 0U;
        return AppleMtpSleepReasonSlept;
    }
    if (Inputs->Activity != Sleep->Activity) {
        Sleep->ActivityBacks++;
        return AppleMtpSleepReasonActivity;
    }
    if (Inputs->OthersDown) {
        Sleep->OthersUp = 0;
    } else if (!Sleep->OthersUp) {
        Sleep->OthersUp = 1;
        Sleep->OthersUpSince = Inputs->Now;
    } else if (Elapsed(Inputs->Now, Sleep->OthersUpSince,
                       APPLE_MTP_SLEEP_OTHERS_100NS)) {
        Sleep->OthersBacks++;
        return AppleMtpSleepReasonOthers;
    }
    if (Sleep->State == AppleMtpSleepDown &&
        Elapsed(Inputs->Now, Sleep->StateSince, APPLE_MTP_SLEEP_COMMIT_100NS)) {
        Sleep->NoCommits++;
        Sleep->Backoff = Sleep->Backoff == 0U ? APPLE_MTP_SLEEP_BACKOFF_100NS :
                         Sleep->Backoff * 2U;
        if (Sleep->Backoff > APPLE_MTP_SLEEP_BACKOFF_MAX_100NS)
            Sleep->Backoff = APPLE_MTP_SLEEP_BACKOFF_MAX_100NS;
        Sleep->BackoffSince = Inputs->Now;
        return AppleMtpSleepReasonNoCommit;
    }
    return AppleMtpSleepReasonNone;
}

/* M12: the vote first, then AP on. */
static APPLE_MTP_SLEEP_NEXT
StartWake(
    APPLE_MTP_SLEEP *Sleep,
    APPLE_MTP_SLEEP_REASON Reason,
    const APPLE_MTP_SLEEP_INPUTS *Inputs,
    const APPLE_MTP_SLEEP_OPS *Ops,
    void *Context
    )
{
    if (Sleep->Voted) {
        Sleep->Voted = 0;
        Ops->Vote(Context, 0);
    }
    Sleep->LastReason = Reason;
    Sleep->LastWord = Ops->ApPower(Context, APPLE_MTP_AP_POWER_ON);
    Enter(Sleep, AppleMtpSleepWaking, Inputs->Now);
    return AppleMtpSleepNextPoll;
}

static APPLE_MTP_SLEEP_NEXT
GoDown(
    APPLE_MTP_SLEEP *Sleep,
    const APPLE_MTP_SLEEP_INPUTS *Inputs,
    const APPLE_MTP_SLEEP_OPS *Ops,
    void *Context
    )
{
    Sleep->Generation = Inputs->Generation; /* M8 */
    Sleep->Downs++;
    Sleep->Voted = 1;
    Enter(Sleep, AppleMtpSleepDown, Inputs->Now);
    Ops->Vote(Context, 1);
    return AppleMtpSleepNextLazy;
}

static APPLE_MTP_SLEEP_NEXT
StepAwake(
    APPLE_MTP_SLEEP *Sleep,
    const APPLE_MTP_SLEEP_INPUTS *Inputs,
    const APPLE_MTP_SLEEP_OPS *Ops,
    void *Context
    )
{
    if (!Inputs->Enabled || Inputs->Stopping || !Inputs->EpochActive) {
        Sleep->Seen = 0;
        return AppleMtpSleepNextEvent;
    }
    if (!Sleep->Seen || Inputs->Epoch != Sleep->Epoch) {
        Sleep->Seen = 1;
        Sleep->Epoch = Inputs->Epoch;
        Sleep->GaveUp = 0;
        Sleep->Backoff = 0U;
        Sleep->Activity = Inputs->Activity;
        Sleep->QuietSince = Inputs->Now; /* M6 */
    }
    if (Inputs->Activity != Sleep->Activity) {
        Sleep->Activity = Inputs->Activity;
        Sleep->QuietSince = Inputs->Now;
    }
    if (Sleep->GaveUp)
        return AppleMtpSleepNextEvent; /* M2, M3 */
    if (!Inputs->OthersDown ||
        !Elapsed(Inputs->Now, Sleep->QuietSince, APPLE_MTP_SLEEP_QUIET_100NS) ||
        (Sleep->Backoff != 0U &&
         !Elapsed(Inputs->Now, Sleep->BackoffSince, Sleep->Backoff)) ||
        !Ops->Hold(Context, 1))
        return AppleMtpSleepNextSlow; /* M1, M6, M9, M14 */

    Sleep->Idles++;
    Sleep->OthersUp = 0;
    Sleep->LastWord = Ops->ApPower(Context, APPLE_MTP_AP_POWER_IDLE);
    if ((Sleep->LastWord & APPLE_MTP_AP_WORD_ACCEPTED) == 0U) {
        (void)Ops->Hold(Context, 0);
        Sleep->GaveUp = 1;
        Sleep->Refused++;
        Sleep->LastReason = AppleMtpSleepReasonRefused;
        return AppleMtpSleepNextEvent;
    }
    Enter(Sleep, AppleMtpSleepIdling, Inputs->Now);
    return AppleMtpSleepNextPoll;
}

APPLE_MTP_SLEEP_NEXT
AppleMtpSleepStep(
    APPLE_MTP_SLEEP *Sleep,
    const APPLE_MTP_SLEEP_INPUTS *Inputs,
    const APPLE_MTP_SLEEP_OPS *Ops,
    void *Context
    )
{
    APPLE_MTP_SLEEP_REASON reason;

    if (Sleep->State == AppleMtpSleepAwake)
        return StepAwake(Sleep, Inputs, Ops, Context);

    if (Sleep->State == AppleMtpSleepWaking) {
        Sleep->LastWord = Ops->ApPower(Context, APPLE_MTP_AP_POWER_ON);
        if (!IsOn(Sleep->LastWord)) {
            if (!Elapsed(Inputs->Now, Sleep->StateSince,
                         APPLE_MTP_SLEEP_WAKE_100NS))
                return AppleMtpSleepNextPoll;
            Sleep->WakeTimeouts++; /* M13 */
        }
        if (Sleep->HostAsleep) {
            Sleep->HostAsleep = 0;
            if (!Ops->HostState(Context, APPLE_MTP_HOST_STATE_AWAKE))
                Sleep->HostFailures++;
        }
        (void)Ops->Hold(Context, 0);
        Enter(Sleep, AppleMtpSleepAwake, Inputs->Now);
        Sleep->Activity = Inputs->Activity;
        Sleep->QuietSince = Inputs->Now; /* M6 */
        return AppleMtpSleepNextSlow;
    }

    reason = TurnBack(Sleep, Inputs);
    if (reason != AppleMtpSleepReasonNone)
        return StartWake(Sleep, reason, Inputs, Ops, Context);

    switch (Sleep->State) {
    case AppleMtpSleepIdling:
        Sleep->LastWord = Ops->ApPower(Context, APPLE_MTP_AP_POWER_IDLE);
        if (!IsIdle(Sleep->LastWord)) {
            if ((Sleep->LastWord & APPLE_MTP_AP_WORD_ACCEPTED) != 0U &&
                (Sleep->LastWord & APPLE_MTP_AP_WORD_PENDING) == 0U &&
                !Elapsed(Inputs->Now, Sleep->StateSince,
                         APPLE_MTP_SLEEP_IDLE_100NS))
                return AppleMtpSleepNextPoll;
            Sleep->GaveUp = 1; /* M3 */
            Sleep->NoAnswer++;
            return StartWake(Sleep, AppleMtpSleepReasonNoAnswer, Inputs, Ops,
                             Context);
        }
        if (!Ops->HostState(Context, APPLE_MTP_HOST_STATE_SLEEP)) {
            Sleep->HostFailures++; /* M4 */
            return GoDown(Sleep, Inputs, Ops, Context);
        }
        Sleep->HostAsleep = 1;
        Enter(Sleep, AppleMtpSleepHost, Inputs->Now);
        return AppleMtpSleepNextPoll;
    case AppleMtpSleepHost:
        if (Inputs->Host == AppleMtpHostRefused) {
            Sleep->HostAsleep = 0;
            Sleep->HostFailures++;
        } else if (Inputs->Host == AppleMtpHostNone) {
            if (!Elapsed(Inputs->Now, Sleep->StateSince,
                         APPLE_MTP_SLEEP_HOST_100NS))
                return AppleMtpSleepNextPoll;
            Sleep->HostFailures++;
        }
        return GoDown(Sleep, Inputs, Ops, Context);
    default:
        return Sleep->OthersUp ? AppleMtpSleepNextSlow : AppleMtpSleepNextLazy; /* M7, M15 */
    }
}
