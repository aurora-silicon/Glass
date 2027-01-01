/* SPDX-License-Identifier: MIT */
#include "CentauriWifiPowerSave.h"

/* Two processors may read the clock in one order and take the lock in the
 * other, so a time can be slightly older than the one stored last. */
static uint64_t PsElapsed(uint64_t Since, uint64_t Now) { return Now > Since ? Now - Since : 0; }

static void PsExtend(uint64_t *End, uint64_t To) {
    if (*End < To) *End = To;
}

static uint8_t PsWanted(const CEN_POWER_SAVE *Ps, uint64_t Now) {
    if (!Ps->Allowed) return CEN_PS_MODE_AWAKE;
    return Now < Ps->ExchangeEnd || Now < Ps->BurstEnd ? CEN_PS_MODE_AWAKE : CEN_PS_MODE_SAVE;
}

static void PsApplied(CEN_POWER_SAVE *Ps, uint64_t Now, uint8_t Mode) {
    if (Ps->Applied == CEN_PS_MODE_AWAKE) Ps->AwakeMs += PsElapsed(Ps->AwakeSince, Now);
    Ps->Applied = Mode;
    Ps->AwakeSince = Now;
}

/* Traffic of another link or from before a policy change does not count. */
static void PsForget(CEN_POWER_SAVE *Ps) {
    unsigned i;
    for (i = 0; i < 2; ++i) {
        Ps->Side[i].WindowFrames = 0;
        Ps->Side[i].HaveUnicast = 0;
    }
    Ps->ExchangeEnd = Ps->BurstEnd = 0;
    Ps->CalledAt = 0;
}

/* 1 if the worker is needed and was not called already. A call that got lost,
 * for example with a stopped timer, is repeated after a while. */
static int PsCall(CEN_POWER_SAVE *Ps, uint64_t Now) {
    if (Ps->InFlight != CEN_PS_MODE_NONE || PsWanted(Ps, Now) == Ps->Applied || Now < Ps->RetryAt) return 0;
    if (Ps->CalledAt && PsElapsed(Ps->CalledAt, Now) < CEN_PS_RETRY_MS) return 0;
    Ps->CalledAt = Now ? Now : 1;
    return 1;
}

void CenPsInit(CEN_POWER_SAVE *Ps) {
    static const CEN_POWER_SAVE zero;
    *Ps = zero;
    Ps->Applied = Ps->InFlight = CEN_PS_MODE_NONE;
}

int CenPsAllow(CEN_POWER_SAVE *Ps, uint64_t Now, int Allowed) {
    if (!Allowed != !Ps->Allowed) {
        PsForget(Ps);
        Ps->Allowed = Allowed ? 1 : 0;
    }
    return PsCall(Ps, Now);
}

int CenPsLink(CEN_POWER_SAVE *Ps, uint64_t Now, int Up) {
    PsForget(Ps);
    Ps->Link = Up ? 1 : 0;
    if (Up) {
        PsApplied(Ps, Now, CEN_PS_MODE_NONE);
        Ps->Stale = Ps->InFlight != CEN_PS_MODE_NONE;
        Ps->RetryAt = 0;
    }
    return PsCall(Ps, Now);
}

int CenPsFrames(CEN_POWER_SAVE *Ps, uint64_t Now, unsigned Side, uint32_t Frames, uint32_t Unicast) {
    CEN_PS_SIDE *side = &Ps->Side[Side == CEN_PS_SENT ? 0 : 1], *other = &Ps->Side[Side == CEN_PS_SENT ? 1 : 0];
    if (!Ps->Allowed || !Ps->Link || !Frames) return 0;
    if (Unicast) {
        int exchange = other->HaveUnicast && PsElapsed(other->LastUnicast, Now) <= CEN_PS_WINDOW_MS;
        if (Side == CEN_PS_SENT && (Unicast > 1 || (side->HaveUnicast &&
                                                    PsElapsed(side->LastUnicast, Now) <= CEN_PS_WINDOW_MS)))
            exchange = 1;
        side->LastUnicast = Now;
        side->HaveUnicast = 1;
        if (exchange) {
            if (Now >= Ps->ExchangeEnd) ++Ps->Exchanges;
            PsExtend(&Ps->ExchangeEnd, Now + CEN_PS_EXCHANGE_MS);
        }
    }
    if (Ps->BurstEnd) Ps->SampleFrames += Frames;
    if (!side->WindowFrames || PsElapsed(side->WindowStart, Now) > CEN_PS_WINDOW_MS) {
        side->WindowStart = Now;
        side->WindowFrames = 0;
    }
    side->WindowFrames += Frames;
    if (side->WindowFrames >= CEN_PS_BURST_FRAMES) {
        side->WindowFrames = 0;
        if (!Ps->BurstEnd) {
            ++Ps->Bursts;
            Ps->SampleStart = Now;
            Ps->SampleFrames = 0;
        }
        PsExtend(&Ps->BurstEnd, Now + CEN_PS_BURST_MS);
    }
    return PsCall(Ps, Now);
}

uint8_t CenPsAsk(CEN_POWER_SAVE *Ps, uint64_t Now, uint32_t *Next) {
    uint64_t wait;
    uint8_t wanted;
    *Next = CEN_PS_WAIT;
    Ps->CalledAt = 0;
    if (Ps->InFlight != CEN_PS_MODE_NONE) return CEN_PS_MODE_NONE;
    if (Ps->BurstEnd) {
        uint64_t sample = PsElapsed(Ps->SampleStart, Now);
        if (sample >= CEN_PS_SAMPLE_MS) {
            if ((uint64_t)Ps->SampleFrames * 1000u >= CEN_PS_KEEP_FRAMES_PER_S * sample)
                PsExtend(&Ps->BurstEnd, Now + CEN_PS_BURST_MS);
            Ps->SampleStart = Now;
            Ps->SampleFrames = 0;
        }
        if (Now >= Ps->BurstEnd) Ps->BurstEnd = 0;
    }
    wanted = PsWanted(Ps, Now);
    if (wanted != Ps->Applied) {
        if (Now < Ps->RetryAt) {
            *Next = (uint32_t)(Ps->RetryAt - Now);
            return CEN_PS_MODE_NONE;
        }
        Ps->InFlight = wanted;
        ++Ps->Commands;
        return wanted;
    }
    if (!Ps->Allowed || wanted == CEN_PS_MODE_SAVE) return CEN_PS_MODE_NONE;
    if (Ps->BurstEnd) {
        /* Its end counts during a longer exchange too: a later sample would
         * renew a burst that is already over. */
        uint64_t sample = CEN_PS_SAMPLE_MS - PsElapsed(Ps->SampleStart, Now);
        wait = Ps->BurstEnd - Now;
        if (sample < wait) wait = sample;
    } else {
        wait = Ps->ExchangeEnd - Now;
    }
    *Next = (uint32_t)wait;
    return CEN_PS_MODE_NONE;
}

void CenPsDone(CEN_POWER_SAVE *Ps, uint64_t Now, int Succeeded) {
    uint8_t mode = Ps->InFlight;
    if (mode == CEN_PS_MODE_NONE) return;
    Ps->InFlight = CEN_PS_MODE_NONE;
    if (Ps->Stale) {
        Ps->Stale = 0;
        return;
    }
    /* After a failure either mode may be in force. */
    PsApplied(Ps, Now, Succeeded ? mode : CEN_PS_MODE_NONE);
    Ps->RetryAt = Succeeded ? 0 : Now + CEN_PS_RETRY_MS;
    if (!Succeeded) ++Ps->Failures;
}

uint64_t CenPsAwakeMs(const CEN_POWER_SAVE *Ps, uint64_t Now) {
    return Ps->AwakeMs + (Ps->Applied == CEN_PS_MODE_AWAKE ? PsElapsed(Ps->AwakeSince, Now) : 0);
}
