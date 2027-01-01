/* SPDX-License-Identifier: MIT */
#include "HfpScoCore.h"

#include <string.h>

/* ------------------------------------------------------------ the FIFO -- */

static uint32_t hfp_even(uint32_t n)
{
    return n & ~(uint32_t)(HFP_PCM_FRAME_BYTES - 1u);
}

void hfp_fifo_reset(HFP_FIFO *f, uint32_t target, uint32_t limit)
{
    target = hfp_even(target);
    limit = hfp_even(limit);
    if (limit > HFP_FIFO_CAPACITY)
        limit = HFP_FIFO_CAPACITY;
    if (target > limit)
        target = limit;

    f->Read = 0;
    f->Fill = 0;
    f->Target = target;
    f->Limit = limit;
    f->Primed = false;
    f->Underruns = 0;
    f->Dropped = 0;
}

static void hfp_fifo_drop(HFP_FIFO *f, uint32_t n)
{
    if (n > f->Fill)
        n = f->Fill;
    f->Read = (f->Read + n) % HFP_FIFO_CAPACITY;
    f->Fill -= n;
    f->Dropped += n;
}

/* Makes room for `n` more bytes.  Past the limit the FIFO goes back to its
 * target, not just under the limit: trimming a frame at a time would glitch
 * on every push for as long as the clocks keep drifting the same way. */
static uint32_t hfp_fifo_room(HFP_FIFO *f, uint32_t n)
{
    if (n > f->Limit)
        n = f->Limit;
    if (f->Fill + n > f->Limit) {
        uint32_t keep = (f->Target > n) ? f->Target - n : 0u;

        hfp_fifo_drop(f, f->Fill - keep);
    }
    return n;
}

void hfp_fifo_push(HFP_FIFO *f, const uint8_t *src, uint32_t n)
{
    uint32_t write;
    uint32_t first;
    uint32_t skip;

    n = hfp_even(n);
    /* More than the FIFO may hold at once: only the newest part matters. */
    skip = (n > f->Limit) ? n - f->Limit : 0u;
    src += skip;
    n = hfp_fifo_room(f, n - skip);

    write = (f->Read + f->Fill) % HFP_FIFO_CAPACITY;
    first = HFP_FIFO_CAPACITY - write;
    if (first > n)
        first = n;
    memcpy(&f->Data[write], src, first);
    memcpy(&f->Data[0], src + first, n - first);
    f->Fill += n;
}

void hfp_fifo_push_silence(HFP_FIFO *f, uint32_t n)
{
    uint32_t write;
    uint32_t first;

    n = hfp_fifo_room(f, hfp_even(n));
    write = (f->Read + f->Fill) % HFP_FIFO_CAPACITY;
    first = HFP_FIFO_CAPACITY - write;
    if (first > n)
        first = n;
    memset(&f->Data[write], 0, first);
    memset(&f->Data[0], 0, n - first);
    f->Fill += n;
}

/*
 * Always fills all `n` bytes of `dst`, with silence where there is no audio.
 * Returns how many were audio.
 */
uint32_t hfp_fifo_pop(HFP_FIFO *f, uint8_t *dst, uint32_t n)
{
    uint32_t take;
    uint32_t first;

    if (!f->Primed) {
        if (f->Fill < f->Target || f->Fill == 0u) {
            memset(dst, 0, n);
            return 0;
        }
        f->Primed = true;
    }

    take = (n < f->Fill) ? hfp_even(n) : f->Fill;
    first = HFP_FIFO_CAPACITY - f->Read;
    if (first > take)
        first = take;
    memcpy(dst, &f->Data[f->Read], first);
    memcpy(dst + first, &f->Data[0], take - first);
    f->Read = (f->Read + take) % HFP_FIFO_CAPACITY;
    f->Fill -= take;

    if (take < n) {
        memset(dst + take, 0, n - take);
        /* Ran dry: wait for the target again rather than playing the next
         * packet the moment it lands and running dry straight after. */
        f->Primed = false;
        f->Underruns++;
    }
    return take;
}

/* ---------------------------------------------------------- the packets -- */

size_t hfp_sco_parse(const uint8_t *buf, size_t avail, uint16_t *handle,
                     uint8_t *status, uint8_t *payload_len)
{
    uint16_t word;
    size_t total;

    if (avail < HFP_SCO_HEADER_BYTES)
        return 0;
    word = (uint16_t)(buf[0] | ((uint16_t)buf[1] << 8));
    total = HFP_SCO_HEADER_BYTES + (size_t)buf[2];
    if (total > avail)
        return 0;

    *handle = (uint16_t)(word & HFP_SCO_HANDLE_MASK);
    *status = (uint8_t)((word >> 12) & 3u);
    *payload_len = buf[2];
    return total;
}

size_t hfp_sco_header(uint8_t *out, uint16_t handle, uint8_t payload_len)
{
    /* Packet_Status_Flag is reserved (0) from the host. */
    handle &= HFP_SCO_HANDLE_MASK;
    out[0] = (uint8_t)(handle & 0xffu);
    out[1] = (uint8_t)(handle >> 8);
    out[2] = payload_len;
    return HFP_SCO_HEADER_BYTES;
}

/* --------------------------------------------------------- the headsets -- */

uint32_t hfp_pick_headset(uint32_t connected, uint32_t current, bool busy)
{
    uint32_t i;

    if (current < 32u && (connected & (1u << current)) != 0u)
        return current;
    if (busy)
        return HFP_NO_HEADSET;
    for (i = 0; i < 32u; i++) {
        if ((connected & (1u << i)) != 0u)
            return i;
    }
    return HFP_NO_HEADSET;
}

/* ---------------------------------------------------------- the session -- */

void hfp_sco_session_init(HFP_SCO_SESSION *s)
{
    memset(s, 0, sizeof(*s));
}

bool hfp_sco_session_sync(HFP_SCO_SESSION *s, bool up, uint32_t handle,
                          uint32_t air_mode, uint32_t generation)
{
    if (s->Valid && s->Generation == generation && s->Up == up)
        return false;

    s->Valid = true;
    s->Generation = generation;
    s->Up = up;
    s->Handle = (uint16_t)(handle & HFP_SCO_HANDLE_MASK);
    s->AirMode = (uint8_t)air_mode;
    s->Pcm = up && air_mode == HFP_SCO_AIR_MODE_CVSD;
    s->PrimeLeft = up ? HFP_SCO_PRIME_PACKETS : 0u;
    s->Resets++;
    return true;
}

uint8_t hfp_sco_rx(HFP_SCO_SESSION *s, const uint8_t *pkt, size_t len,
                   HFP_FIFO *capture)
{
    uint16_t handle;
    uint8_t status;
    uint8_t payload;

    if (!s->Up || hfp_sco_parse(pkt, len, &handle, &status, &payload) != len)
        return 0;
    if (handle != s->Handle) {
        s->RxForeign++;
        return 0;
    }
    s->RxPackets++;
    if (payload == 0u)
        return 0;

    if (!s->Pcm) {
        /* Frames this driver does not decode.  Nothing goes to the host for
         * them, but the link is still answered so the far end keeps time. */
        s->RxNotPcm++;
    } else if ((payload & 1u) != 0u) {
        s->RxOdd++;
        hfp_fifo_push_silence(capture, payload);
    } else if (status != HFP_SCO_STATUS_OK) {
        /* Lost or damaged on the air.  The same length of silence keeps the
         * capture stream's timing; playing damaged samples would be noise. */
        s->RxDamaged++;
        hfp_fifo_push_silence(capture, payload);
    } else {
        hfp_fifo_push(capture, pkt + HFP_SCO_HEADER_BYTES, payload);
    }
    return payload;
}

size_t hfp_sco_tx(HFP_SCO_SESSION *s, uint8_t payload, HFP_FIFO *render,
                  uint8_t *out, size_t cap)
{
    uint8_t *data;

    if (!s->Up || payload == 0u ||
        cap < (size_t)HFP_SCO_HEADER_BYTES + payload)
        return 0;

    data = out + hfp_sco_header(out, s->Handle, payload);
    if (s->Pcm && (payload & 1u) == 0u)
        (void)hfp_fifo_pop(render, data, payload);
    else
        memset(data, 0, payload);
    return (size_t)HFP_SCO_HEADER_BYTES + payload;
}

size_t hfp_sco_prime(HFP_SCO_SESSION *s, uint8_t *out, size_t cap)
{
    size_t n;

    if (!s->Up || s->PrimeLeft == 0u ||
        cap < (size_t)HFP_SCO_HEADER_BYTES + HFP_SCO_PRIME_PAYLOAD)
        return 0;
    n = hfp_sco_header(out, s->Handle, (uint8_t)HFP_SCO_PRIME_PAYLOAD);
    memset(out + n, 0, HFP_SCO_PRIME_PAYLOAD);
    s->PrimeLeft--;
    return n + HFP_SCO_PRIME_PAYLOAD;
}

/* ------------------------------------------------------------ the clock -- */

void hfp_clock_start(HFP_CLOCK *c, uint64_t now)
{
    c->Last = now;
    c->Remainder = 0;
    c->Started = true;
}

uint32_t hfp_clock_due(HFP_CLOCK *c, uint64_t now, uint64_t freq,
                       uint32_t max_gap_ms)
{
    uint64_t elapsed;
    uint64_t scaled;
    uint64_t frames;

    if (!c->Started || freq == 0u || now < c->Last) {
        hfp_clock_start(c, now);
        return 0;
    }
    elapsed = now - c->Last;
    if (elapsed > (freq / 1000u) * max_gap_ms) {
        hfp_clock_start(c, now);
        return 0;
    }

    /* elapsed is bounded by max_gap_ms, so this cannot overflow for any
     * counter slower than a few hundred GHz. */
    scaled = elapsed * HFP_PCM_RATE + c->Remainder;
    frames = scaled / freq;
    c->Remainder = scaled % freq;
    c->Last = now;
    return (uint32_t)frames * HFP_PCM_FRAME_BYTES;
}

/* ------------------------------------------------------------- the ring -- */

uint64_t hfp_rt_render(const HFP_RENDER_GATE *g, uint8_t *const *packets,
                       uint32_t count, uint32_t size, uint64_t pos, uint32_t n,
                       HFP_FIFO *render)
{
    while (n != 0u && count != 0u && size != 0u) {
        uint32_t packet = (uint32_t)(pos / size);
        uint32_t offset = (uint32_t)(pos % size);
        uint32_t chunk = size - offset;
        uint32_t audio;

        if (chunk > n)
            chunk = n;
        audio = hfp_render_playable(g, packet, offset, chunk);
        hfp_fifo_push(render, packets[packet % count] + offset, audio);
        hfp_fifo_push_silence(render, chunk - audio);
        n -= chunk;
        pos += chunk;
    }
    return pos;
}

uint64_t hfp_rt_capture(uint8_t *const *packets, uint32_t count, uint32_t size,
                        uint64_t pos, uint32_t n, HFP_FIFO *capture)
{
    while (n != 0u && count != 0u && size != 0u) {
        uint32_t packet = (uint32_t)(pos / size);
        uint32_t offset = (uint32_t)(pos % size);
        uint32_t chunk = size - offset;

        if (chunk > n)
            chunk = n;
        (void)hfp_fifo_pop(capture, packets[packet % count] + offset, chunk);
        n -= chunk;
        pos += chunk;
    }
    return pos;
}

/* ------------------------------------------------------- render control -- */

int hfp_render_packet_verdict(const HFP_RENDER_GATE *g, uint32_t current,
                              bool started, uint32_t packet, uint32_t flags)
{
    uint32_t ahead;

    if (g->Count == 0u)
        return HFP_RENDER_PACKET_OVERRUN;
    if ((flags & ~HFP_RENDER_FLAG_EOS) != 0u)
        return HFP_RENDER_PACKET_BAD_FLAGS;
    if (g->Eos)
        return HFP_RENDER_PACKET_AFTER_EOS;

    /* Modulo 2^32, so this stays right across the counter's wrap. */
    ahead = packet - current;
    if (ahead == 0u)
        /* The packet playing now: late once playing has started, a pre-roll
         * before that. */
        return started ? HFP_RENDER_PACKET_LATE : HFP_RENDER_PACKET_OK;
    if (ahead >= g->Count)
        return (ahead > 0x80000000u) ? HFP_RENDER_PACKET_LATE
                                     : HFP_RENDER_PACKET_OVERRUN;
    return HFP_RENDER_PACKET_OK;
}

void hfp_render_packet_accept(HFP_RENDER_GATE *g, uint32_t packet,
                              uint32_t flags, uint32_t eos_length,
                              uint32_t size)
{
    g->Released = true;
    g->LastReleased = packet;
    if ((flags & HFP_RENDER_FLAG_EOS) != 0u) {
        g->Eos = true;
        g->EosPacket = packet;
        g->EosLength = hfp_even(eos_length < size ? eos_length : size);
    }
}

uint32_t hfp_render_playable(const HFP_RENDER_GATE *g, uint32_t packet,
                             uint32_t offset, uint32_t n)
{
    /*
     * With no SetRenderPacket at all the OS is writing straight into the ring
     * in step with the packet-complete notifications, and every packet is
     * audio.  Once it has used SetRenderPacket, only what it released is.
     * The end-of-stream packet is the last one released, so this also
     * silences everything after it.
     */
    if (g->Released && (g->LastReleased - packet) >= g->Count)
        return 0;
    if (g->Eos && packet == g->EosPacket)
        return (offset >= g->EosLength) ? 0u
               : (n < g->EosLength - offset ? n : g->EosLength - offset);
    return n;
}
