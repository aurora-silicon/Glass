/* SPDX-License-Identifier: MIT */
#pragma once
/* Decides when the N1's firmware may save power on the Wi-Fi link (command 7).
 *
 * In the saving mode the radio dozes between beacons and frames for this
 * machine wait at the access point, so replies arrive late and bulk transfers
 * slow down. This keeps the radio awake
 *  - for 400 ms after each exchange: frames to one receiver in both directions
 *    within 250 ms, or two such frames sent within 250 ms (so that the first
 *    reply already finds the radio awake). A keepalive that nobody answers does
 *    not count;
 *  - for 2 s after a burst: 48 frames in one direction within 250 ms. While both
 *    directions together keep up 128 frames a second the 2 s start again.
 * Otherwise the firmware saves power. If saving is not allowed (the state after
 * CenPsInit) the radio stays awake, with or without a link.
 *
 * No Windows calls and no locks. The driver calls all of these under one lock
 * that the data path may take, and sends the command without that lock:
 *
 *   start     CenPsInit, also after every firmware load
 *   policy    CenPsAllow
 *   link      CenPsLink(TRUE) when the port opens, CenPsLink(FALSE) on link loss
 *   data path CenPsFrames for every batch of accepted or delivered frames
 *   worker    repeat { Mode = CenPsAsk(.., &Next); if NONE stop;
 *             send command 7 with the byte Mode; CenPsDone(.., succeeded) }
 *             then ask again after Next ms, or not at all for CEN_PS_WAIT
 *
 * CenPsAllow, CenPsLink and CenPsFrames return 1 when the worker has to run now.
 * A worker that is just finishing must not overwrite that with its own Next.
 * With CEN_PS_WAIT there is nothing to time: no timer has to run until one of the
 * three returns 1. Run one worker at a time, none during a join, and one after
 * its timer was stopped (standby). Now is a clock in ms that does not run
 * backwards. */
#include <stdint.h>

#define CEN_PS_WINDOW_MS 250u
#define CEN_PS_EXCHANGE_MS 400u
#define CEN_PS_BURST_MS 2000u
#define CEN_PS_BURST_FRAMES 48u
#define CEN_PS_KEEP_FRAMES_PER_S 128u
#define CEN_PS_SAMPLE_MS 500u
#define CEN_PS_RETRY_MS 500u

/* The byte of command 7. */
#define CEN_PS_MODE_SAVE 0u
#define CEN_PS_MODE_AWAKE 3u
#define CEN_PS_MODE_NONE 0xffu /* nothing to send; as Applied: not known */

#define CEN_PS_WAIT 0xffffffffu

#define CEN_PS_SENT 0u
#define CEN_PS_RECEIVED 1u

typedef struct _CEN_PS_SIDE {
    uint64_t WindowStart, LastUnicast;
    uint32_t WindowFrames;
    uint8_t HaveUnicast;
} CEN_PS_SIDE;

typedef struct _CEN_POWER_SAVE {
    CEN_PS_SIDE Side[2];
    uint64_t ExchangeEnd, BurstEnd; /* 0: none */
    uint64_t SampleStart;           /* of the frame rate, while BurstEnd is set */
    uint64_t RetryAt, CalledAt;     /* 0: none */
    uint64_t AwakeSince, AwakeMs;
    uint32_t SampleFrames;
    uint8_t Allowed, Link;
    uint8_t Applied, InFlight; /* CEN_PS_MODE_* */
    uint8_t Stale;             /* the command in flight was for the link before */
    /* For the driver's records. */
    uint32_t Exchanges, Bursts, Commands, Failures;
} CEN_POWER_SAVE;

#ifdef __cplusplus
extern "C" {
#endif
void CenPsInit(CEN_POWER_SAVE *Ps);
int CenPsAllow(CEN_POWER_SAVE *Ps, uint64_t Now, int Allowed);
/* A new link gets the mode again even if it did not change. */
int CenPsLink(CEN_POWER_SAVE *Ps, uint64_t Now, int Up);
/* Unicast: how many of the Frames have one receiver (not broadcast or multicast). */
int CenPsFrames(CEN_POWER_SAVE *Ps, uint64_t Now, unsigned Side, uint32_t Frames, uint32_t Unicast);
/* The mode to send now, or CEN_PS_MODE_NONE with the ms until the next question. */
uint8_t CenPsAsk(CEN_POWER_SAVE *Ps, uint64_t Now, uint32_t *Next);
void CenPsDone(CEN_POWER_SAVE *Ps, uint64_t Now, int Succeeded);
/* How long the radio was kept awake since CenPsInit, to judge the saving. */
uint64_t CenPsAwakeMs(const CEN_POWER_SAVE *Ps, uint64_t Now);
#ifdef __cplusplus
}
#endif
