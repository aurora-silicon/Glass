/* SPDX-License-Identifier: MIT */
/*
 * HfpScoCore -- the portable half of AppleCentauriHfpAudio.
 *
 * Everything here is plain C with no WDK, so the host tests in tests/ can run
 * it.  It is the arithmetic between three clocks that do not agree:
 *
 *   - the Bluetooth voice link, which delivers one HCI SCO packet every few
 *     milliseconds at the controller's pace;
 *   - the audio engine's packet ring, which this driver advances against the
 *     system clock so that a stream always moves, link or no link;
 *   - the pump thread's ticks, which batch both of the above.
 *
 * A jitter FIFO sits between the link and each ring.  It is filled to a target
 * before anything is taken from it, refills after an underrun, and drops the
 * oldest audio when it grows past its limit, so drift between the two clocks
 * costs a short glitch rather than unbounded latency.
 *
 * The host side is always 16 kHz mono 16-bit little-endian PCM.  The link is one
 * of two:
 *
 *   - wideband: transparent air mode.  The payloads are a byte stream of mSBC
 *     frames, coded and decoded here with the codec of AppleBcmBluetooth.  A
 *     packet does not have to hold whole frames;
 *   - narrowband: CVSD on the air with the controller converting, voice setting
 *     0x0060.  The payloads are 8 kHz PCM, which is brought to and from 16 kHz
 *     here, so that the endpoints keep one format whichever headset is there.
 *
 * Any other air mode is not decoded; the session counts it, delivers nothing to
 * the host and sends zeros.
 */
#ifndef HFP_SCO_CORE_H
#define HFP_SCO_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleBcmBtHfpCore.h"

#define HFP_SCO_HEADER_BYTES   3u
#define HFP_SCO_PAYLOAD_MAX    255u
#define HFP_SCO_PACKET_MAX     (HFP_SCO_HEADER_BYTES + HFP_SCO_PAYLOAD_MAX)
#define HFP_SCO_HANDLE_MASK    0x0fffu

/* Packet_Status_Flag, bits 12-13 of the handle word on received packets. */
#define HFP_SCO_STATUS_OK      0u
#define HFP_SCO_STATUS_INVALID 1u
#define HFP_SCO_STATUS_NO_DATA 2u
#define HFP_SCO_STATUS_PARTIAL 3u

/* Air_Mode in Synchronous Connection Complete. */
#define HFP_SCO_AIR_MODE_ULAW        0u
#define HFP_SCO_AIR_MODE_ALAW        1u
#define HFP_SCO_AIR_MODE_CVSD        2u
#define HFP_SCO_AIR_MODE_TRANSPARENT 3u

/* The host side: what the endpoints and both FIFOs hold. */
#define HFP_PCM_RATE           16000u
#define HFP_PCM_FRAME_BYTES    2u
#define HFP_PCM_BYTES_PER_SEC  (HFP_PCM_RATE * HFP_PCM_FRAME_BYTES)

/*
 * Silence sent when a link comes up, before anything has been received.  It is
 * not documented which side of an HFP voice link starts sending, so this side
 * does not wait to find out.  60 bytes is 3.75 ms, the usual CVSD packet, and
 * one whole mSBC frame with its header, 7.5 ms.
 */
#define HFP_SCO_PRIME_PACKETS  2u
#define HFP_SCO_PRIME_PAYLOAD  60u

/* Jitter FIFO geometry, in bytes of PCM.  All of it is whole frames. */
#define HFP_FIFO_CAPACITY      8192u   /* 256 ms */
#define HFP_FIFO_TARGET        960u    /*  30 ms: filled to this before use */
#define HFP_FIFO_LIMIT         3200u   /* 100 ms: trimmed back to target */

typedef struct _HFP_FIFO {
    uint8_t  Data[HFP_FIFO_CAPACITY];
    uint32_t Read;      /* index of the oldest byte */
    uint32_t Fill;      /* bytes held */
    uint32_t Target;
    uint32_t Limit;
    bool     Primed;    /* reached Target since the last reset or underrun */
    uint32_t Underruns; /* pops that ran dry after priming */
    uint64_t Dropped;   /* bytes discarded to stay under Limit */
} HFP_FIFO;

void     hfp_fifo_reset(HFP_FIFO *f, uint32_t target, uint32_t limit);
void     hfp_fifo_push(HFP_FIFO *f, const uint8_t *src, uint32_t n);
void     hfp_fifo_push_silence(HFP_FIFO *f, uint32_t n);
uint32_t hfp_fifo_pop(HFP_FIFO *f, uint8_t *dst, uint32_t n);

/*
 * One HCI SCO packet at the start of a buffer.  Returns the whole packet's
 * length, or 0 if the buffer does not hold a complete one.
 */
size_t hfp_sco_parse(const uint8_t *buf, size_t avail, uint16_t *handle,
                     uint8_t *status, uint8_t *payload_len);

/* Writes the header of a host-to-controller SCO packet; returns 3. */
size_t hfp_sco_header(uint8_t *out, uint16_t handle, uint8_t payload_len);

/*
 * Which paired headset the endpoints belong to.  `connected` has one bit per
 * headset.  The one that has them keeps them while it is connected; then the
 * first other connected one gets them.  Not while `busy`: a stream prepared
 * for one headset does not reopen on the next, so the endpoints stay
 * unplugged until Windows has let go of it.
 */
#define HFP_NO_HEADSET 0xffffffffu
uint32_t hfp_pick_headset(uint32_t connected, uint32_t current, bool busy);

/*
 * 8 kHz <-> 16 kHz: one half-band low pass for both ways, 31 taps, within
 * 0.2 dB up to 3.4 kHz and 37 dB down from 4.6 kHz.  Half its taps are zero and
 * the centre one is a half, which leaves HFP_RATE_TAPS products a sample.  The
 * state is what the next packet still needs of the last one.
 */
#define HFP_RATE_TAPS          8u
#define HFP_RATE_DOWN_KEEP     (4u * HFP_RATE_TAPS - 2u)
#define HFP_RATE_UP_KEEP       (2u * HFP_RATE_TAPS - 1u)
/* The most 8 kHz samples a call may carry: a packet's. */
#define HFP_RATE_MAX           (HFP_SCO_PAYLOAD_MAX / HFP_PCM_FRAME_BYTES)

typedef struct _HFP_RATE {
    int16_t Down[HFP_RATE_DOWN_KEEP];
    int16_t Up[HFP_RATE_UP_KEEP];
} HFP_RATE;

/* `n` samples at 8 kHz from or to 2n at 16 kHz; n <= HFP_RATE_MAX. */
void hfp_rate_down(HFP_RATE *r, const int16_t *in, int16_t *out, uint32_t n);
void hfp_rate_up(HFP_RATE *r, const int16_t *in, int16_t *out, uint32_t n);

typedef struct _HFP_SCO_SESSION {
    bool     Valid;       /* Generation below has been seen */
    uint32_t Generation;
    bool     Up;
    uint16_t Handle;
    uint8_t  AirMode;
    bool     Pcm;         /* Up and AirMode is CVSD */
    bool     Wide;        /* Up and AirMode is transparent: mSBC */
    uint32_t PrimeLeft;

    HFP_RATE Rate;        /* narrowband links */

    APPLE_BCM_BT_MSBC_ENCODER Encoder;   /* wideband links */
    APPLE_BCM_BT_MSBC_DECODER Decoder;
    uint8_t  TxFrame[APPLE_BCM_BT_MSBC_H2_PACKET_BYTES];
    uint32_t TxLeft;      /* bytes at the end of TxFrame not sent yet */
    uint32_t RxLost;      /* bytes lost and not yet made up for with a frame */

    /* The decoder's counts for the links before this one. */
    uint32_t Frames;
    uint32_t CrcErrors;
    uint32_t Concealed;

    uint32_t Coding;      /* HFP_CODING_* of the last link that was up */
    uint32_t Links;
    uint32_t Resets;
    uint32_t RxPackets;
    uint32_t RxDamaged;   /* status other than OK: silence or a stand-in frame */
    uint32_t RxForeign;   /* not for the current handle: ignored */
    uint32_t RxOdd;       /* odd PCM payload: silence delivered */
    uint32_t RxNotPcm;    /* air mode not decoded here */
    uint32_t TxPackets;
    uint32_t TxRefused;   /* the transport had no room */
} HFP_SCO_SESSION;

void hfp_sco_session_init(HFP_SCO_SESSION *s);

#define HFP_CODING_NONE        0u
#define HFP_CODING_CVSD        1u
#define HFP_CODING_MSBC        2u
#define HFP_CODING_OTHER       3u

/*
 * What a session carried, for the driver's record of the last one: a magic
 * ("CHV1"), the coding of the last link, links, packets received, damaged ones,
 * mSBC frames decoded, frames that failed their check, frames stood in for,
 * packets sent, packets the transport refused, packets for another link,
 * packets in a form this driver does not play.
 */
#define HFP_RECORD_MAGIC       0x31564843u
#define HFP_RECORD_WORDS       12u
void hfp_sco_session_record(const HFP_SCO_SESSION *s,
                            uint32_t record[HFP_RECORD_WORDS]);

/*
 * Feeds the transport's view of the link.  Returns true when the link changed
 * (another generation, or the same link seen up after a look at which the
 * radio was not ready, or the other way round), in which case the caller
 * resets both FIFOs: audio queued for one link must not be played on the next.
 */
bool hfp_sco_session_sync(HFP_SCO_SESSION *s, bool up, uint32_t handle,
                          uint32_t air_mode, uint32_t generation);

/*
 * One received packet.  Audio, or what stands in for damaged audio (silence on a
 * narrowband link, the last frame fading out on a wideband one), goes into
 * `capture`.  Returns the payload size to answer with, 0 for none.
 */
uint8_t hfp_sco_rx(HFP_SCO_SESSION *s, const uint8_t *pkt, size_t len,
                   HFP_FIFO *capture);

/*
 * Builds the packet that answers a received one of `payload` bytes, from
 * `render`.  Returns its length, 0 if there is nothing to send.
 */
size_t hfp_sco_tx(HFP_SCO_SESSION *s, uint8_t payload, HFP_FIFO *render,
                  uint8_t *out, size_t cap);

/* The next priming packet, if one is still owed; returns 0 when none is. */
size_t hfp_sco_prime(HFP_SCO_SESSION *s, uint8_t *out, size_t cap);

/*
 * Bytes of PCM due since the last call, from a counter of `freq` ticks per
 * second.  A gap longer than `max_gap_ms` (a stall, or a counter that went
 * backwards) restarts the clock and reports nothing, so a hiccup never turns
 * into a burst.
 */
typedef struct _HFP_CLOCK {
    uint64_t Last;
    uint64_t Remainder;  /* in tick-frames, carried so nothing is lost */
    bool     Started;
} HFP_CLOCK;

void     hfp_clock_start(HFP_CLOCK *c, uint64_t now);
uint32_t hfp_clock_due(HFP_CLOCK *c, uint64_t now, uint64_t freq,
                       uint32_t max_gap_ms);

/*
 * Render flow control.  The OS releases packets with SetRenderPacket; a packet
 * it has not released, or one past the end of the stream, plays as silence.
 */
#define HFP_RENDER_PACKET_OK        0
#define HFP_RENDER_PACKET_LATE      1
#define HFP_RENDER_PACKET_OVERRUN   2
#define HFP_RENDER_PACKET_AFTER_EOS 3
#define HFP_RENDER_PACKET_BAD_FLAGS 4
#define HFP_RENDER_FLAG_EOS         0x200u  /* KSSTREAM_HEADER_OPTIONSF_ENDOFSTREAM */

typedef struct _HFP_RENDER_GATE {
    uint32_t Count;
    bool     Released;    /* the OS has released at least one packet */
    uint32_t LastReleased;
    bool     Eos;
    uint32_t EosPacket;
    uint32_t EosLength;
} HFP_RENDER_GATE;

int hfp_render_packet_verdict(const HFP_RENDER_GATE *g, uint32_t current,
                              bool started, uint32_t packet, uint32_t flags);
void hfp_render_packet_accept(HFP_RENDER_GATE *g, uint32_t packet,
                              uint32_t flags, uint32_t eos_length,
                              uint32_t size);
/* How many of the `n` bytes at `offset` in packet `packet` are real audio. */
uint32_t hfp_render_playable(const HFP_RENDER_GATE *g, uint32_t packet,
                             uint32_t offset, uint32_t n);

/*
 * The audio engine's packet ring: `count` packets of `size` bytes, addressed
 * by a monotonic byte position whose packet number is position / size.  Both
 * move `n` bytes and return the new position; the packets completed are the
 * ones the position crossed.
 *
 * hfp_rt_render takes audio out of the ring into `render`, as silence where
 * the gate says the packet is not the OS's audio.  hfp_rt_capture puts
 * audio from `capture` into the ring, silence when it has none.
 */
uint64_t hfp_rt_render(const HFP_RENDER_GATE *g, uint8_t *const *packets,
                       uint32_t count, uint32_t size, uint64_t pos, uint32_t n,
                       HFP_FIFO *render);
uint64_t hfp_rt_capture(uint8_t *const *packets, uint32_t count, uint32_t size,
                        uint64_t pos, uint32_t n, HFP_FIFO *capture);

#endif
