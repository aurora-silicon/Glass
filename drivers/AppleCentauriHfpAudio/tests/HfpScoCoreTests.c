/* SPDX-License-Identifier: MIT */
#include "../HfpScoCore.h"

#include <stdio.h>
#include <string.h>

static int g_failures;
static int g_checks;

#define CHECK(cond)                                                          \
    do {                                                                     \
        g_checks++;                                                          \
        if (!(cond)) {                                                       \
            g_failures++;                                                    \
            fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, \
                    #cond);                                                  \
        }                                                                    \
    } while (0)

static HFP_FIFO g_fifo;
static HFP_FIFO g_render;
static HFP_FIFO g_capture;

static void fill_ramp(uint8_t *buf, uint32_t n, uint8_t start)
{
    uint32_t i;

    for (i = 0; i < n; i++)
        buf[i] = (uint8_t)(start + i);
}

static int all_zero(const uint8_t *buf, uint32_t n)
{
    uint32_t i;

    for (i = 0; i < n; i++)
        if (buf[i] != 0u)
            return 0;
    return 1;
}

static void test_fifo_priming_and_underrun(void)
{
    uint8_t in[64];
    uint8_t out[64];

    hfp_fifo_reset(&g_fifo, 8, 32);
    fill_ramp(in, sizeof(in), 1);

    hfp_fifo_push(&g_fifo, in, 6);
    memset(out, 0xaa, sizeof(out));
    CHECK(hfp_fifo_pop(&g_fifo, out, 4) == 0u);
    CHECK(all_zero(out, 4));
    CHECK(g_fifo.Fill == 6u);   /* below target: nothing taken */
    CHECK(!g_fifo.Primed);

    hfp_fifo_push(&g_fifo, in + 6, 4);
    CHECK(hfp_fifo_pop(&g_fifo, out, 4) == 4u);
    CHECK(g_fifo.Primed);
    CHECK(out[0] == 1u && out[3] == 4u);

    /* 6 left; asking for 8 gives 6 of audio, 2 of silence, and an underrun */
    memset(out, 0xaa, sizeof(out));
    CHECK(hfp_fifo_pop(&g_fifo, out, 8) == 6u);
    CHECK(out[0] == 5u && out[5] == 10u);
    CHECK(out[6] == 0u && out[7] == 0u);
    CHECK(!g_fifo.Primed);
    CHECK(g_fifo.Underruns == 1u);

    /* after an underrun it waits for the target again */
    hfp_fifo_push(&g_fifo, in, 2);
    CHECK(hfp_fifo_pop(&g_fifo, out, 2) == 0u);
    CHECK(g_fifo.Fill == 2u);

    /* an odd request never splits a sample */
    hfp_fifo_push(&g_fifo, in, 10);
    CHECK(hfp_fifo_pop(&g_fifo, out, 7) == 6u);
    CHECK(g_fifo.Fill == 6u);
}

static void test_fifo_limit_trims_to_target(void)
{
    uint8_t in[64];
    uint8_t out[64];

    hfp_fifo_reset(&g_fifo, 8, 16);
    fill_ramp(in, sizeof(in), 0);

    hfp_fifo_push(&g_fifo, in, 14);
    CHECK(g_fifo.Fill == 14u);
    CHECK(g_fifo.Dropped == 0u);

    /* 14 + 4 > 16: back to target-4 held, then the 4 new ones */
    hfp_fifo_push(&g_fifo, in + 14, 4);
    CHECK(g_fifo.Fill == 8u);
    CHECK(g_fifo.Dropped == 10u);
    CHECK(hfp_fifo_pop(&g_fifo, out, 8) == 8u);
    /* the oldest went: what is left is the newest 8 bytes, in order */
    CHECK(out[0] == 10u && out[7] == 17u);

    /* a push longer than the limit keeps only its newest bytes */
    hfp_fifo_reset(&g_fifo, 8, 16);
    hfp_fifo_push(&g_fifo, in, 40);
    CHECK(g_fifo.Fill == 16u);
    CHECK(hfp_fifo_pop(&g_fifo, out, 16) == 16u);
    CHECK(out[0] == 24u && out[15] == 39u);

    /* the limit never exceeds the storage */
    hfp_fifo_reset(&g_fifo, 1u << 20, 1u << 20);
    CHECK(g_fifo.Limit == HFP_FIFO_CAPACITY);
    CHECK(g_fifo.Target == HFP_FIFO_CAPACITY);

    /* odd sizes are rounded down to whole frames */
    hfp_fifo_reset(&g_fifo, 7, 33);
    CHECK(g_fifo.Target == 6u && g_fifo.Limit == 32u);
    hfp_fifo_push(&g_fifo, in, 5);
    CHECK(g_fifo.Fill == 4u);
}

static void test_fifo_wraps(void)
{
    static uint8_t in[HFP_FIFO_CAPACITY];
    static uint8_t out[HFP_FIFO_CAPACITY];
    uint32_t i;
    int ok = 1;

    for (i = 0; i < HFP_FIFO_CAPACITY; i++)
        in[i] = (uint8_t)(i * 7u + 3u);

    hfp_fifo_reset(&g_fifo, 0, HFP_FIFO_CAPACITY);
    /* walk the read index around the end of the storage several times */
    for (i = 0; i < 9u; i++) {
        uint32_t n = 1000u + 2u * i;

        hfp_fifo_push(&g_fifo, in, n);
        memset(out, 0, n);
        if (hfp_fifo_pop(&g_fifo, out, n) != n || memcmp(in, out, n) != 0)
            ok = 0;
    }
    CHECK(ok);
    CHECK(g_fifo.Read != 0u);
    CHECK(g_fifo.Dropped == 0u);

    hfp_fifo_push_silence(&g_fifo, 10);
    memset(out, 0xff, 10);
    CHECK(hfp_fifo_pop(&g_fifo, out, 10) == 10u);
    CHECK(all_zero(out, 10));
}

static void test_parse_and_header(void)
{
    uint8_t pkt[8] = {0x2b, 0x30, 4, 1, 2, 3, 4, 9};
    uint16_t handle = 0;
    uint8_t status = 0;
    uint8_t len = 0;

    CHECK(hfp_sco_parse(pkt, 2, &handle, &status, &len) == 0u);
    CHECK(hfp_sco_parse(pkt, 6, &handle, &status, &len) == 0u);
    CHECK(hfp_sco_parse(pkt, 8, &handle, &status, &len) == 7u);
    CHECK(handle == 0x02bu);
    CHECK(status == HFP_SCO_STATUS_PARTIAL);
    CHECK(len == 4u);

    CHECK(hfp_sco_header(pkt, 0xf123, 60) == 3u);
    CHECK(pkt[0] == 0x23u && pkt[1] == 0x01u && pkt[2] == 60u);
}

static uint8_t g_pkt[HFP_SCO_PACKET_MAX];

static size_t make_rx(uint16_t handle, uint8_t status, uint8_t payload,
                      uint8_t first)
{
    uint16_t word = (uint16_t)(handle | ((uint16_t)status << 12));

    g_pkt[0] = (uint8_t)(word & 0xffu);
    g_pkt[1] = (uint8_t)(word >> 8);
    g_pkt[2] = payload;
    fill_ramp(g_pkt + 3, payload, first);
    return (size_t)payload + 3u;
}

static void test_pick_headset(void)
{
    /* nobody connected: nobody has the endpoints */
    CHECK(hfp_pick_headset(0, HFP_NO_HEADSET, false) == HFP_NO_HEADSET);
    /* the first paired headset is off, the second one is in use */
    CHECK(hfp_pick_headset(0x2u, HFP_NO_HEADSET, false) == 1u);
    /* another one connecting takes nothing away, streaming or not */
    CHECK(hfp_pick_headset(0x3u, 1, false) == 1u);
    CHECK(hfp_pick_headset(0x3u, 1, true) == 1u);
    /* the one in use goes: the other gets them once its stream is gone */
    CHECK(hfp_pick_headset(0x1u, 1, true) == HFP_NO_HEADSET);
    CHECK(hfp_pick_headset(0x1u, HFP_NO_HEADSET, true) == HFP_NO_HEADSET);
    CHECK(hfp_pick_headset(0x1u, HFP_NO_HEADSET, false) == 0u);
    CHECK(hfp_pick_headset(0x1u, 1, false) == 0u);
    /* the last one goes */
    CHECK(hfp_pick_headset(0, 0, false) == HFP_NO_HEADSET);
    CHECK(hfp_pick_headset(0, 0, true) == HFP_NO_HEADSET);
    /* the highest bit there is */
    CHECK(hfp_pick_headset(0x80000000u, HFP_NO_HEADSET, false) == 31u);
    CHECK(hfp_pick_headset(0x80000001u, 31, true) == 31u);
}

static void test_session_sync(void)
{
    HFP_SCO_SESSION s;

    hfp_sco_session_init(&s);
    CHECK(hfp_sco_session_sync(&s, false, 0, 0, 0));
    CHECK(!s.Up && !s.Pcm && s.PrimeLeft == 0u);
    CHECK(!hfp_sco_session_sync(&s, false, 0, 0, 0));

    CHECK(hfp_sco_session_sync(&s, true, 0x1047, HFP_SCO_AIR_MODE_CVSD, 1));
    CHECK(s.Up && s.Pcm);
    CHECK(s.Handle == 0x047u);
    CHECK(s.PrimeLeft == HFP_SCO_PRIME_PACKETS);
    CHECK(s.Resets == 2u);

    /* the same link again changes nothing, whatever else is passed */
    CHECK(!hfp_sco_session_sync(&s, true, 0, 0, 1));
    CHECK(s.Up && s.Handle == 0x047u && s.Resets == 2u);

    /* the radio stops and comes back without another link in between */
    CHECK(hfp_sco_session_sync(&s, false, 0x1047, HFP_SCO_AIR_MODE_CVSD, 1));
    CHECK(!s.Up && !s.Pcm && s.PrimeLeft == 0u);
    CHECK(!hfp_sco_session_sync(&s, false, 0x1047, HFP_SCO_AIR_MODE_CVSD, 1));
    CHECK(hfp_sco_session_sync(&s, true, 0x1047, HFP_SCO_AIR_MODE_CVSD, 1));
    CHECK(s.Up && s.Pcm && s.Handle == 0x047u);
    CHECK(s.PrimeLeft == HFP_SCO_PRIME_PACKETS);

    /* a link whose first look found the radio not ready */
    hfp_sco_session_init(&s);
    CHECK(hfp_sco_session_sync(&s, false, 0x46, HFP_SCO_AIR_MODE_CVSD, 9));
    CHECK(hfp_sco_session_sync(&s, true, 0x46, HFP_SCO_AIR_MODE_CVSD, 9));
    CHECK(s.Up && s.Pcm && s.Handle == 0x46u);

    CHECK(hfp_sco_session_sync(&s, true, 0x47, HFP_SCO_AIR_MODE_TRANSPARENT, 2));
    CHECK(s.Up && !s.Pcm);
}

static void test_rx(void)
{
    HFP_SCO_SESSION s;
    uint8_t out[64];
    size_t n;

    hfp_sco_session_init(&s);
    hfp_fifo_reset(&g_capture, 0, 256);

    /* no link: nothing taken, nothing answered */
    n = make_rx(0x47, 0, 8, 1);
    CHECK(hfp_sco_rx(&s, g_pkt, n, &g_capture) == 0u);
    CHECK(g_capture.Fill == 0u);

    (void)hfp_sco_session_sync(&s, true, 0x47, HFP_SCO_AIR_MODE_CVSD, 5);

    CHECK(hfp_sco_rx(&s, g_pkt, n, &g_capture) == 8u);
    CHECK(g_capture.Fill == 8u);
    CHECK(hfp_fifo_pop(&g_capture, out, 8) == 8u);
    CHECK(out[0] == 1u && out[7] == 8u);

    /* a truncated packet is refused */
    CHECK(hfp_sco_rx(&s, g_pkt, n - 1u, &g_capture) == 0u);

    /* another handle: ignored and counted */
    n = make_rx(0x48, 0, 8, 1);
    CHECK(hfp_sco_rx(&s, g_pkt, n, &g_capture) == 0u);
    CHECK(s.RxForeign == 1u);
    CHECK(g_capture.Fill == 0u);

    /* damaged: the same length of silence, and still answered */
    n = make_rx(0x47, HFP_SCO_STATUS_NO_DATA, 6, 1);
    CHECK(hfp_sco_rx(&s, g_pkt, n, &g_capture) == 6u);
    CHECK(s.RxDamaged == 1u);
    memset(out, 0xff, sizeof(out));
    CHECK(hfp_fifo_pop(&g_capture, out, 6) == 6u);
    CHECK(all_zero(out, 6));

    /* odd PCM payload: silence */
    n = make_rx(0x47, 0, 5, 1);
    CHECK(hfp_sco_rx(&s, g_pkt, n, &g_capture) == 5u);
    CHECK(s.RxOdd == 1u);
    CHECK(g_capture.Fill == 4u);
    (void)hfp_fifo_pop(&g_capture, out, 4);

    /* empty payload: nothing to answer */
    n = make_rx(0x47, 0, 0, 1);
    CHECK(hfp_sco_rx(&s, g_pkt, n, &g_capture) == 0u);

    /* transparent: not decoded, nothing to the host, still answered */
    (void)hfp_sco_session_sync(&s, true, 0x47, HFP_SCO_AIR_MODE_TRANSPARENT, 6);
    n = make_rx(0x47, 0, 60, 1);
    CHECK(hfp_sco_rx(&s, g_pkt, n, &g_capture) == 60u);
    CHECK(s.RxNotPcm == 1u);
    CHECK(g_capture.Fill == 0u);
}

static void test_tx_and_prime(void)
{
    HFP_SCO_SESSION s;
    uint8_t in[64];
    uint8_t out[HFP_SCO_PACKET_MAX];

    hfp_sco_session_init(&s);
    hfp_fifo_reset(&g_render, 0, 256);
    fill_ramp(in, sizeof(in), 1);

    CHECK(hfp_sco_prime(&s, out, sizeof(out)) == 0u);
    CHECK(hfp_sco_tx(&s, 8, &g_render, out, sizeof(out)) == 0u);

    (void)hfp_sco_session_sync(&s, true, 0x47, HFP_SCO_AIR_MODE_CVSD, 1);
    memset(out, 0xff, sizeof(out));
    CHECK(hfp_sco_prime(&s, out, sizeof(out)) == 63u);
    CHECK(out[0] == 0x47u && out[1] == 0u && out[2] == 60u);
    CHECK(all_zero(out + 3, 60));
    CHECK(hfp_sco_prime(&s, out, 62) == 0u);   /* no room: not consumed */
    CHECK(hfp_sco_prime(&s, out, sizeof(out)) == 63u);
    CHECK(hfp_sco_prime(&s, out, sizeof(out)) == 0u);

    /* a new link primes again */
    (void)hfp_sco_session_sync(&s, true, 0x47, HFP_SCO_AIR_MODE_CVSD, 2);
    CHECK(s.PrimeLeft == HFP_SCO_PRIME_PACKETS);

    hfp_fifo_push(&g_render, in, 10);
    CHECK(hfp_sco_tx(&s, 8, &g_render, out, sizeof(out)) == 11u);
    CHECK(out[0] == 0x47u && out[2] == 8u);
    CHECK(out[3] == 1u && out[10] == 8u);
    CHECK(g_render.Fill == 2u);

    /* only 2 bytes left: 2 of audio then silence */
    CHECK(hfp_sco_tx(&s, 8, &g_render, out, sizeof(out)) == 11u);
    CHECK(out[3] == 9u && out[4] == 10u);
    CHECK(all_zero(out + 5, 6));

    CHECK(hfp_sco_tx(&s, 8, &g_render, out, 10) == 0u);
    CHECK(hfp_sco_tx(&s, 0, &g_render, out, sizeof(out)) == 0u);

    /* an odd length is not whole samples: zeros, the FIFO left alone */
    hfp_fifo_push(&g_render, in, 16);
    memset(out, 0xff, sizeof(out));
    CHECK(hfp_sco_tx(&s, 7, &g_render, out, sizeof(out)) == 10u);
    CHECK(all_zero(out + 3, 7));
    CHECK(g_render.Fill == 16u);
    hfp_fifo_reset(&g_render, 0, 256);

    /* not PCM: zeros, and the render FIFO is left alone */
    (void)hfp_sco_session_sync(&s, true, 0x47, HFP_SCO_AIR_MODE_TRANSPARENT, 3);
    hfp_fifo_push(&g_render, in, 8);
    memset(out, 0xff, sizeof(out));
    CHECK(hfp_sco_tx(&s, 60, &g_render, out, sizeof(out)) == 63u);
    CHECK(all_zero(out + 3, 60));
    CHECK(g_render.Fill == 8u);
}

static void test_clock(void)
{
    HFP_CLOCK c;
    uint64_t now = 1000;
    uint32_t total = 0;
    uint32_t i;

    memset(&c, 0, sizeof(c));
    CHECK(hfp_clock_due(&c, now, 10000000u, 100) == 0u);   /* starts it */

    /* uneven steps, 999 of them averaging 10000 ticks: 0.999 s at 10 MHz,
     * 7992 frames, with nothing lost to rounding along the way */
    for (i = 0; i < 999u; i++) {
        uint64_t step = (i % 3u == 0u) ? 7001u : (i % 3u == 1u) ? 13999u : 9000u;

        now += step;
        total += hfp_clock_due(&c, now, 10000000u, 100);
    }
    CHECK(total == 7992u * HFP_PCM_FRAME_BYTES);
    CHECK((total % HFP_PCM_FRAME_BYTES) == 0u);

    /* a stall restarts the clock instead of producing a burst */
    now += 10000000u;
    CHECK(hfp_clock_due(&c, now, 10000000u, 100) == 0u);
    now += 10000u;   /* 1 ms */
    CHECK(hfp_clock_due(&c, now, 10000000u, 100) == 16u);

    /* so does a counter going backwards */
    CHECK(hfp_clock_due(&c, now - 5u, 10000000u, 100) == 0u);
    CHECK(hfp_clock_due(&c, now - 5u + 10000u, 10000000u, 100) == 16u);
}

static void test_rt_ring(void)
{
    uint8_t a[6], b[6], c[6];
    uint8_t *packets[3] = {a, b, c};
    uint8_t in[32];
    uint8_t out[32];
    HFP_RENDER_GATE g;
    uint64_t pos;

    memset(&g, 0, sizeof(g));
    g.Count = 3;

    /* capture: FIFO into the ring across packet boundaries */
    fill_ramp(in, sizeof(in), 1);
    memset(a, 0xee, 6);
    memset(b, 0xee, 6);
    memset(c, 0xee, 6);
    hfp_fifo_reset(&g_fifo, 4, 64);
    hfp_fifo_push(&g_fifo, in, 10);
    pos = hfp_rt_capture(packets, 3, 6, 4, 10, &g_fifo);
    CHECK(pos == 14u);
    CHECK(a[3] == 0xeeu && a[4] == 1u && a[5] == 2u);
    CHECK(b[0] == 3u && b[5] == 8u);
    CHECK(c[0] == 9u && c[1] == 10u && c[2] == 0xeeu);
    CHECK(pos / 6u == 2u);   /* packets 0 and 1 complete */

    /* an empty FIFO writes silence; past the end of the ring wraps to packet
     * 0 while the position keeps counting */
    pos = hfp_rt_capture(packets, 3, 6, 16, 4, &g_fifo);
    CHECK(pos == 20u);
    CHECK(c[4] == 0u && c[5] == 0u && a[0] == 0u && a[1] == 0u);

    /* render: ring into the FIFO, every packet audio before any release */
    fill_ramp(a, 6, 10);
    fill_ramp(b, 6, 20);
    fill_ramp(c, 6, 30);
    hfp_fifo_reset(&g_fifo, 2, 64);
    pos = hfp_rt_render(&g, packets, 3, 6, 16, 6, &g_fifo);
    CHECK(pos == 22u);
    CHECK(g_fifo.Fill == 6u);
    CHECK(hfp_fifo_pop(&g_fifo, out, 6) == 6u);
    CHECK(out[0] == 34u && out[1] == 35u && out[2] == 10u && out[5] == 13u);

    /* once the OS has released packet 3 (ring slot 0), packet 4 is silence */
    hfp_render_packet_accept(&g, 3, 0, 0, 6);
    pos = hfp_rt_render(&g, packets, 3, 6, 22, 6, &g_fifo);
    CHECK(pos == 28u);
    CHECK(g_fifo.Fill == 6u);
    CHECK(hfp_fifo_pop(&g_fifo, out, 6) == 6u);
    CHECK(out[0] == 14u && out[1] == 15u);
    CHECK(all_zero(out + 2, 4));

    /* a ring that is not there moves nothing */
    CHECK(hfp_rt_capture(packets, 0, 6, 8, 4, &g_fifo) == 8u);
    CHECK(hfp_rt_render(&g, packets, 3, 0, 8, 4, &g_fifo) == 8u);
}

static void test_render_gate(void)
{
    HFP_RENDER_GATE g;

    memset(&g, 0, sizeof(g));
    g.Count = 4;

    CHECK(hfp_render_packet_verdict(&g, 0, false, 0, 0) == HFP_RENDER_PACKET_OK);
    CHECK(hfp_render_packet_verdict(&g, 0, true, 0, 0) == HFP_RENDER_PACKET_LATE);
    CHECK(hfp_render_packet_verdict(&g, 5, true, 8, 0) == HFP_RENDER_PACKET_OK);
    CHECK(hfp_render_packet_verdict(&g, 5, true, 9, 0) == HFP_RENDER_PACKET_OVERRUN);
    CHECK(hfp_render_packet_verdict(&g, 5, true, 4, 0) == HFP_RENDER_PACKET_LATE);
    CHECK(hfp_render_packet_verdict(&g, 0xfffffffeu, true, 1, 0) ==
          HFP_RENDER_PACKET_OK);
    /* more than half the counter behind is late, less than half ahead is an
     * overrun */
    CHECK(hfp_render_packet_verdict(&g, 0x70000000u, true, 0, 0) ==
          HFP_RENDER_PACKET_LATE);
    CHECK(hfp_render_packet_verdict(&g, 0, true, 0x7fffffffu, 0) ==
          HFP_RENDER_PACKET_OVERRUN);
    CHECK(hfp_render_packet_verdict(&g, 5, true, 6, 1) ==
          HFP_RENDER_PACKET_BAD_FLAGS);

    /* before any release every packet plays */
    CHECK(hfp_render_playable(&g, 7, 0, 10) == 10u);

    hfp_render_packet_accept(&g, 6, 0, 0, 10);
    CHECK(hfp_render_playable(&g, 6, 0, 10) == 10u);
    CHECK(hfp_render_playable(&g, 3, 0, 10) == 10u);
    CHECK(hfp_render_playable(&g, 2, 0, 10) == 0u);   /* outside the ring */
    CHECK(hfp_render_playable(&g, 7, 0, 10) == 0u);   /* not released yet */

    hfp_render_packet_accept(&g, 7, HFP_RENDER_FLAG_EOS, 5, 10);
    CHECK(g.Eos && g.EosLength == 4u);
    CHECK(hfp_render_packet_verdict(&g, 6, true, 8, 0) ==
          HFP_RENDER_PACKET_AFTER_EOS);
    CHECK(hfp_render_playable(&g, 7, 0, 10) == 4u);
    CHECK(hfp_render_playable(&g, 7, 2, 10) == 2u);
    CHECK(hfp_render_playable(&g, 7, 4, 6) == 0u);
    CHECK(hfp_render_playable(&g, 8, 0, 10) == 0u);
    CHECK(hfp_render_playable(&g, 6, 0, 10) == 10u);

    hfp_render_packet_accept(&g, 9, HFP_RENDER_FLAG_EOS, 99, 10);
    CHECK(g.EosLength == 10u);
}

/*
 * The whole path for ten seconds: a render clock running off the system
 * counter, a link whose clock is 1% off it in either direction, and a pump
 * that wakes every 4 ms give or take a millisecond.  The render samples are a
 * counter, so what reaches the link shows every gap and every drop.
 */
static void simulate_drift(int64_t ppm, uint32_t *gaps, uint32_t *max_fill)
{
    HFP_SCO_SESSION s;
    HFP_CLOCK clock;
    const uint64_t freq = 1000000u;  /* microseconds */
    const uint64_t link_period = (uint64_t)((3750 * (1000000 - ppm)) / 1000000);
    uint64_t now = 0;
    uint64_t next_link = 1000;
    uint16_t produced = 0;
    uint16_t expected = 0;
    bool synced = false;
    uint32_t tick = 0;
    uint8_t buf[512];
    uint8_t out[HFP_SCO_PACKET_MAX];

    *gaps = 0;
    *max_fill = 0;
    hfp_sco_session_init(&s);
    hfp_fifo_reset(&g_render, HFP_FIFO_TARGET, HFP_FIFO_LIMIT);
    hfp_fifo_reset(&g_capture, HFP_FIFO_TARGET, HFP_FIFO_LIMIT);
    (void)hfp_sco_session_sync(&s, true, 0x47, HFP_SCO_AIR_MODE_CVSD, 1);
    hfp_clock_start(&clock, now);

    while (now < 10u * freq) {
        uint32_t due;
        uint32_t i;

        now += 3000u + (tick++ % 3u) * 1000u;
        due = hfp_clock_due(&clock, now, freq, 100);
        for (i = 0; i + 1u < due && i < sizeof(buf); i += 2u) {
            buf[i] = (uint8_t)(produced & 0xffu);
            buf[i + 1u] = (uint8_t)(produced >> 8);
            produced++;
        }
        hfp_fifo_push(&g_render, buf, due);
        if (g_render.Fill > *max_fill)
            *max_fill = g_render.Fill;

        while (next_link <= now) {
            size_t n = make_rx(0x47, 0, 60, 0);
            uint8_t reply = hfp_sco_rx(&s, g_pkt, n, &g_capture);
            size_t len = hfp_sco_tx(&s, reply, &g_render, out, sizeof(out));

            for (i = 3; i + 1u < len; i += 2u) {
                uint16_t v = (uint16_t)(out[i] | ((uint16_t)out[i + 1u] << 8));

                if (v == 0u && !synced)
                    continue;          /* silence before the FIFO filled */
                if (synced && v != expected && v != 0u)
                    (*gaps)++;
                if (v != 0u || synced) {
                    synced = true;
                    expected = (uint16_t)(v + 1u);
                }
            }
            next_link += link_period;
        }
    }
}

static void test_drift(void)
{
    uint32_t gaps;
    uint32_t max_fill;

    /* link 1% slow: the render FIFO grows and is trimmed back */
    simulate_drift(-10000, &gaps, &max_fill);
    CHECK(max_fill <= HFP_FIFO_LIMIT);
    CHECK(g_render.Dropped > 0u);
    CHECK(gaps >= 1u && gaps <= 4u);

    /* link 1% fast: the render FIFO runs dry now and then and refills */
    simulate_drift(10000, &gaps, &max_fill);
    CHECK(max_fill <= HFP_FIFO_LIMIT);
    CHECK(g_render.Underruns >= 1u);
    CHECK(g_render.Dropped == 0u);
    CHECK(gaps <= 8u);

    /* same clocks: once primed nothing is lost */
    simulate_drift(0, &gaps, &max_fill);
    CHECK(gaps == 0u);
    CHECK(g_render.Dropped == 0u);
    CHECK(max_fill <= HFP_FIFO_TARGET + 128u);
}

int main(void)
{
    test_fifo_priming_and_underrun();
    test_fifo_limit_trims_to_target();
    test_fifo_wraps();
    test_parse_and_header();
    test_pick_headset();
    test_session_sync();
    test_rx();
    test_tx_and_prime();
    test_clock();
    test_rt_ring();
    test_render_gate();
    test_drift();

    if (g_failures != 0) {
        fprintf(stderr, "HfpScoCore: %d of %d checks failed\n", g_failures,
                g_checks);
        return 1;
    }
    printf("HfpScoCore: %d checks passed\n", g_checks);
    return 0;
}
