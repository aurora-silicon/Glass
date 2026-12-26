/* SPDX-License-Identifier: MIT */
/*
 * Touch ID's side of a SoC sleep in Modern Standby. The numbers B1.. are the
 * failure modes of AppleMesaBioSleepCore.h. Plain C11, so the host tests build it.
 */

#include "AppleMesaBioSleepCore.h"

static void
TakeVoteBack(APPLE_MESA_SLEEP *Sleep, const APPLE_MESA_SLEEP_OPS *Ops, void *Ctx)
{
    if (Sleep->State != AppleMesaSleepDown)
        return;
    Ops->Vote(Ctx, 0);
    Sleep->State = AppleMesaSleepParked;
}

static void
Rise(APPLE_MESA_SLEEP *Sleep, int64_t Now, const APPLE_MESA_SLEEP_OPS *Ops, void *Ctx)
{
    TakeVoteBack(Sleep, Ops, Ctx);
    Ops->Unpark(Ctx);
    Sleep->State = AppleMesaSleepAwake;
    Sleep->QuietSince = Now; /* B5 */
    Sleep->Unparks++;
}

/* Parked: vote once the mailbox is quiet (B2). */
static APPLE_MESA_SLEEP_NEXT
TryVote(APPLE_MESA_SLEEP *Sleep, const APPLE_MESA_SLEEP_OPS *Ops, void *Ctx)
{
    if (!Ops->Drain(Ctx))
        return AppleMesaSleepNextLazy;
    Ops->Vote(Ctx, 1);
    Sleep->State = AppleMesaSleepDown;
    Sleep->Votes++;
    if (Ops->MailWaiting(Ctx)) {
        Sleep->Mails++;
        TakeVoteBack(Sleep, Ops, Ctx);
    }
    return AppleMesaSleepNextLazy; /* B11 */
}

APPLE_MESA_SLEEP_NEXT
AppleMesaSleepStep(APPLE_MESA_SLEEP *Sleep, const APPLE_MESA_SLEEP_INPUTS *In,
                   const APPLE_MESA_SLEEP_OPS *Ops, void *Ctx)
{
    int inEpoch = In->EpochActive && !In->DisplayOn;

    if (Sleep->Generation != In->Generation) {
        Sleep->Generation = In->Generation;
        if (Sleep->State == AppleMesaSleepDown)
            Sleep->Slept++;
    }
    if (Sleep->Epoch != In->Epoch || Sleep->InEpoch != inEpoch) {
        Sleep->Epoch = In->Epoch;
        Sleep->InEpoch = inEpoch;
        Sleep->GaveUp = 0;
        Sleep->QuietSince = In->Now; /* B5 */
    }

    if (In->Stopping) {
        TakeVoteBack(Sleep, Ops, Ctx); /* B12 */
        return AppleMesaSleepNextEvent;
    }

    switch (Sleep->State) {
    case AppleMesaSleepAwake:
        if (!In->Enabled || !inEpoch || Sleep->GaveUp)
            return AppleMesaSleepNextEvent;
        if (In->Busy) { /* B4 */
            Sleep->QuietSince = In->Now;
            return AppleMesaSleepNextLazy;
        }
        if (In->Now - Sleep->QuietSince < APPLE_MESA_SLEEP_QUIET_100NS)
            return AppleMesaSleepNextSlow;
        if (!Ops->Park(Ctx)) { /* B10 */
            Sleep->ParksRefused++;
            Sleep->GaveUp = 1;
            return AppleMesaSleepNextEvent;
        }
        Sleep->Parks++;
        Sleep->State = AppleMesaSleepParked;
        return TryVote(Sleep, Ops, Ctx);

    case AppleMesaSleepParked:
    case AppleMesaSleepDown:
    default:
        if (!In->Enabled || In->DisplayOn) { /* B6 */
            Rise(Sleep, In->Now, Ops, Ctx);
            return AppleMesaSleepNextEvent;
        }
        if (Sleep->State == AppleMesaSleepDown) {
            if (!Ops->MailWaiting(Ctx))
                return AppleMesaSleepNextLazy;
            Sleep->Mails++;
            TakeVoteBack(Sleep, Ops, Ctx);
        }
        return TryVote(Sleep, Ops, Ctx);
    }
}

int
AppleMesaSleepUse(APPLE_MESA_SLEEP *Sleep, int64_t Now, int NeedsHardware,
                  const APPLE_MESA_SLEEP_OPS *Ops, void *Ctx)
{
    if (Sleep->State == AppleMesaSleepAwake) {
        Sleep->QuietSince = Now;
        return 0;
    }
    if (!NeedsHardware)
        return 0;
    Rise(Sleep, Now, Ops, Ctx); /* B3 */
    Sleep->UnparksForUse++;
    return 1;
}

void
AppleMesaSleepLeave(APPLE_MESA_SLEEP *Sleep, const APPLE_MESA_SLEEP_OPS *Ops, void *Ctx)
{
    TakeVoteBack(Sleep, Ops, Ctx);
}
