/* SPDX-License-Identifier: MIT */
#include "../HfpScoCore.h"

#include <math.h>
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

/* The same sample `v` throughout. */
static size_t make_rx_level(uint16_t handle, uint8_t status, uint8_t payload,
                            int16_t v)
{
    size_t n = make_rx(handle, status, payload, 0);
    uint32_t i;

    for (i = 0; i + 1u < payload; i += 2u)
        memcpy(g_pkt + 3u + i, &v, sizeof(v));
    return n;
}

static int all_level(const uint8_t *buf, uint32_t n, int16_t v)
{
    uint32_t i;

    for (i = 0; i + 1u < n; i += 2u)
        if (memcmp(buf + i, &v, sizeof(v)) != 0)
            return 0;
    return 1;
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
    CHECK(s.Up && s.Wide && !s.Pcm);
    CHECK(hfp_sco_session_sync(&s, true, 0x47, HFP_SCO_AIR_MODE_ULAW, 3));
    CHECK(s.Up && !s.Wide && !s.Pcm);
    CHECK(hfp_sco_session_sync(&s, false, 0x47, HFP_SCO_AIR_MODE_TRANSPARENT, 4));
    CHECK(!s.Up && !s.Wide && !s.Pcm);
}

static void test_rx(void)
{
    HFP_SCO_SESSION s;
    uint8_t out[512];
    size_t n;

    hfp_sco_session_init(&s);
    hfp_fifo_reset(&g_capture, 0, 1024);

    /* no link: nothing taken, nothing answered */
    n = make_rx_level(0x47, 0, 60, 1000);
    CHECK(hfp_sco_rx(&s, g_pkt, n, &g_capture) == 0u);
    CHECK(g_capture.Fill == 0u);

    (void)hfp_sco_session_sync(&s, true, 0x47, HFP_SCO_AIR_MODE_CVSD, 5);

    /* two samples to the host for each one of the link, at the same level once
     * the filter holds nothing else */
    CHECK(hfp_sco_rx(&s, g_pkt, n, &g_capture) == 60u);
    CHECK(g_capture.Fill == 120u);
    CHECK(hfp_sco_rx(&s, g_pkt, n, &g_capture) == 60u);
    CHECK(hfp_fifo_pop(&g_capture, out, 240) == 240u);
    CHECK(all_level(out + 120, 120, 1000));

    /* a truncated packet is refused */
    CHECK(hfp_sco_rx(&s, g_pkt, n - 1u, &g_capture) == 0u);

    /* another handle: ignored and counted */
    n = make_rx(0x48, 0, 8, 1);
    CHECK(hfp_sco_rx(&s, g_pkt, n, &g_capture) == 0u);
    CHECK(s.RxForeign == 1u);
    CHECK(g_capture.Fill == 0u);

    /* damaged: the same length of silence, and still answered */
    n = make_rx_level(0x47, HFP_SCO_STATUS_NO_DATA, 60, 1000);
    CHECK(hfp_sco_rx(&s, g_pkt, n, &g_capture) == 60u);
    CHECK(s.RxDamaged == 1u);
    memset(out, 0xff, sizeof(out));
    CHECK(hfp_fifo_pop(&g_capture, out, 120) == 120u);
    CHECK(all_zero(out + 64, 56));   /* after what the filter still held */

    /* odd PCM payload: silence, whole samples of it */
    n = make_rx(0x47, 0, 5, 1);
    CHECK(hfp_sco_rx(&s, g_pkt, n, &g_capture) == 5u);
    CHECK(s.RxOdd == 1u);
    CHECK(g_capture.Fill == 8u);
    CHECK(hfp_fifo_pop(&g_capture, out, 8) == 8u);
    CHECK(all_zero(out, 8));

    /* the largest payload there is */
    n = make_rx_level(0x47, 0, 254, -32768);
    CHECK(hfp_sco_rx(&s, g_pkt, n, &g_capture) == 254u);
    CHECK(g_capture.Fill == 508u);
    CHECK(hfp_fifo_pop(&g_capture, out, 508) == 508u);
    CHECK(all_level(out + 64, 444, -32768));

    /* empty payload: nothing to answer */
    n = make_rx(0x47, 0, 0, 1);
    CHECK(hfp_sco_rx(&s, g_pkt, n, &g_capture) == 0u);

    /* companded: not decoded, nothing to the host, still answered */
    (void)hfp_sco_session_sync(&s, true, 0x47, HFP_SCO_AIR_MODE_ULAW, 6);
    n = make_rx(0x47, 0, 60, 1);
    CHECK(hfp_sco_rx(&s, g_pkt, n, &g_capture) == 60u);
    CHECK(s.RxNotPcm == 1u);
    CHECK(g_capture.Fill == 0u);
}

static void test_tx_and_prime(void)
{
    HFP_SCO_SESSION s;
    APPLE_BCM_BT_MSBC_DECODER dec;
    int16_t pcm[APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME];
    uint8_t in[256];
    uint8_t out[HFP_SCO_PACKET_MAX];
    int16_t level = 1234;
    uint32_t i;

    hfp_sco_session_init(&s);
    hfp_fifo_reset(&g_render, 0, 1024);
    for (i = 0; i < sizeof(in); i += 2u)
        memcpy(in + i, &level, sizeof(level));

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

    /* one sample to the link for two of the host */
    hfp_fifo_push(&g_render, in, 200);
    CHECK(hfp_sco_tx(&s, 40, &g_render, out, sizeof(out)) == 43u);
    CHECK(out[0] == 0x47u && out[2] == 40u);
    CHECK(all_level(out + 3 + 32, 8, 1234));
    CHECK(g_render.Fill == 120u);

    /* 120 bytes left for 240: audio, then silence */
    CHECK(hfp_sco_tx(&s, 120, &g_render, out, sizeof(out)) == 123u);
    CHECK(all_level(out + 3, 40, 1234));
    CHECK(all_zero(out + 3 + 92, 28));   /* after what the filter still held */
    CHECK(g_render.Underruns == 1u);

    CHECK(hfp_sco_tx(&s, 8, &g_render, out, 10) == 0u);
    CHECK(hfp_sco_tx(&s, 0, &g_render, out, sizeof(out)) == 0u);

    /* an odd length is not whole samples: zeros, the FIFO left alone */
    hfp_fifo_push(&g_render, in, 16);
    memset(out, 0xff, sizeof(out));
    CHECK(hfp_sco_tx(&s, 7, &g_render, out, sizeof(out)) == 10u);
    CHECK(all_zero(out + 3, 7));
    CHECK(g_render.Fill == 16u);

    /* companded: zeros, and the render FIFO is left alone */
    (void)hfp_sco_session_sync(&s, true, 0x47, HFP_SCO_AIR_MODE_ALAW, 3);
    memset(out, 0xff, sizeof(out));
    CHECK(hfp_sco_tx(&s, 60, &g_render, out, sizeof(out)) == 63u);
    CHECK(all_zero(out + 3, 60));
    CHECK(g_render.Fill == 16u);

    /* wideband: the primes are whole frames of silence, in sequence, and take
     * nothing from the FIFO */
    (void)hfp_sco_session_sync(&s, true, 0x47, HFP_SCO_AIR_MODE_TRANSPARENT, 4);
    AppleBcmBtMsbcDecoderInit(&dec);
    for (i = 0; i < HFP_SCO_PRIME_PACKETS; i++) {
        CHECK(hfp_sco_prime(&s, out, sizeof(out)) == 63u);
        CHECK(out[0] == 0x47u && out[2] == 60u);
        CHECK(out[3] == APPLE_BCM_BT_MSBC_H2_SYNC0);
        CHECK(out[4] == AppleBcmBtMsbcH2SeqByte((uint8_t)i));
        CHECK(AppleBcmBtMsbcDecodeFrame(&dec, out + 5, pcm) == 1);
    }
    CHECK(hfp_sco_prime(&s, out, sizeof(out)) == 0u);
    CHECK(g_render.Fill == 16u);
}

/* -------------------------------------------------- how it sounds after it -- */

#define TONE_SAMPLES 16000u
static int16_t g_tone[TONE_SAMPLES];
static int16_t g_heard[TONE_SAMPLES + 4096u];

static void make_tone(double hz, double rate, double level)
{
    uint32_t i;

    for (i = 0; i < TONE_SAMPLES; i++)
        g_tone[i] = (int16_t)lrint(level * sin(2.0 * 3.14159265358979323846 *
                                               hz * (double)i / rate));
}

static double level_db(const int16_t *x, uint32_t n)
{
    double sum = 0;
    uint32_t i;

    for (i = 0; i < n; i++)
        sum += (double)x[i] * (double)x[i];
    return 10.0 * log10(sum / (double)n + 1e-9);
}

/* The best ratio of g_tone to what g_heard adds to it, over the first `most`
 * samples of delay, looking at `n` samples from the 2000th on. */
static double tone_snr(uint32_t n, uint32_t most)
{
    double best = -99;
    uint32_t delay;

    for (delay = 0; delay < most; delay++) {
        double signal = 0;
        double noise = 1e-9;
        uint32_t i;

        for (i = 2000; i < 2000u + n; i++) {
            double a = g_tone[i];
            double b = g_heard[i + delay];

            signal += a * a;
            noise += (a - b) * (a - b);
        }
        if (10.0 * log10(signal / noise) > best)
            best = 10.0 * log10(signal / noise);
    }
    return best;
}

/* In pieces of `piece`, which must not be heard. */
static void run_rate(bool up, uint32_t piece)
{
    HFP_RATE rate;
    uint32_t i;

    memset(&rate, 0, sizeof(rate));
    memset(g_heard, 0, sizeof(g_heard));
    for (i = 0; (i + piece) * 2u <= TONE_SAMPLES; i += piece) {
        if (up)
            hfp_rate_up(&rate, g_tone + i, g_heard + 2u * i, piece);
        else
            hfp_rate_down(&rate, g_tone + 2u * i, g_heard + i, piece);
    }
}

static void test_rate(void)
{
    static int16_t whole[TONE_SAMPLES];
    double in;

    /* passed: 300 Hz to 3.4 kHz within 0.3 dB */
    make_tone(300, 16000, 12000);
    in = level_db(g_tone + 2000, 8000);
    run_rate(false, 30);
    CHECK(fabs(level_db(g_heard + 1000, 4000) - in) < 0.3);
    make_tone(3400, 16000, 12000);
    in = level_db(g_tone + 2000, 8000);
    run_rate(false, 30);
    CHECK(fabs(level_db(g_heard + 1000, 4000) - in) < 0.3);
    /* what 8 kHz cannot hold does not come back as another tone */
    make_tone(4600, 16000, 12000);
    run_rate(false, 30);
    CHECK(level_db(g_heard + 1000, 4000) - in < -36.0);
    make_tone(7000, 16000, 12000);
    run_rate(false, 30);
    CHECK(level_db(g_heard + 1000, 4000) - in < -45.0);

    /* up: the tone is there, and no mirror image of it */
    make_tone(1000, 8000, 12000);
    run_rate(true, 30);
    memcpy(whole, g_heard, sizeof(whole));
    make_tone(1000, 16000, 12000);
    CHECK(tone_snr(8000, 64) > 45.0);

    /* the size of the packets makes no difference */
    make_tone(1000, 8000, 12000);
    run_rate(true, 1);
    CHECK(memcmp(whole, g_heard, 8000u * sizeof(whole[0])) == 0);
    run_rate(true, HFP_RATE_MAX);
    CHECK(memcmp(whole, g_heard, 8000u * sizeof(whole[0])) == 0);

    /* full scale stays in range */
    make_tone(3000, 8000, 32767);
    run_rate(true, 60);
    CHECK(level_db(g_heard + 2000, 8000) > level_db(g_tone + 2000, 4000) - 0.5);
}

static const uint8_t g_sizes[] = {24, 48, 60, 120, 240, 255};

/* A headset on a wideband link: its frames in packets of `size` into the
 * capture stream.  Every `lose`th packet is lost.  Returns the samples. */
static uint32_t wide_capture(HFP_SCO_SESSION *s, uint8_t size, uint32_t lose)
{
    static uint8_t stream[(TONE_SAMPLES / 120u) * 60u];
    APPLE_BCM_BT_MSBC_ENCODER enc;
    uint32_t packets = 0;
    uint32_t heard = 0;
    uint32_t i;

    AppleBcmBtMsbcEncoderInit(&enc);
    for (i = 0; i < sizeof(stream) / 60u; i++)
        CHECK(AppleBcmBtMsbcEncodeH2Packet(&enc, g_tone + i * 120u,
                                           stream + i * 60u) == 1);

    hfp_sco_session_init(s);
    (void)hfp_sco_session_sync(s, true, 0x47, HFP_SCO_AIR_MODE_TRANSPARENT, 1);
    hfp_fifo_reset(&g_capture, 0, HFP_FIFO_CAPACITY);
    memset(g_heard, 0, sizeof(g_heard));
    for (i = 0; i + size <= sizeof(stream); i += size) {
        bool lost = lose != 0u && ++packets % lose == 0u;
        size_t n = make_rx(0x47, lost ? HFP_SCO_STATUS_NO_DATA : 0, size, 0);
        uint32_t fill;

        memcpy(g_pkt + 3, stream + i, size);
        if (lost)
            memset(g_pkt + 3, 0xa5, size);
        CHECK(hfp_sco_rx(s, g_pkt, n, &g_capture) == size);
        fill = g_capture.Fill;
        CHECK(heard + fill / 2u <= sizeof(g_heard) / sizeof(g_heard[0]));
        (void)hfp_fifo_pop(&g_capture, (uint8_t *)(g_heard + heard), fill);
        heard += fill / 2u;
    }
    CHECK(s->RxPackets == i / size);
    return heard;
}

static void test_wide_rx(void)
{
    HFP_SCO_SESSION s;
    uint32_t k;

    make_tone(5000, 16000, 12000);   /* more than narrowband can carry */
    for (k = 0; k < sizeof(g_sizes); k++) {
        uint32_t heard = wide_capture(&s, g_sizes[k], 0);

        /* a packet may end inside a frame, and that is all that is missing */
        CHECK(heard + 360u >= TONE_SAMPLES - 40u && heard <= TONE_SAMPLES);
        CHECK(s.RxDamaged == 0u && s.Decoder.CrcErrors == 0u &&
              s.Decoder.PlcFrames == 0u);
        CHECK(tone_snr(8000, 240) > 40.0);
    }

    /* one packet in 20 lost: the stream keeps its length to about a frame, the
     * rest of it is still the tone, and where a repeated frame meets the next
     * one nothing is louder than the two of them together */
    for (k = 0; k < sizeof(g_sizes); k++) {
        uint32_t heard = wide_capture(&s, g_sizes[k], 20);
        uint32_t i;
        int loud = 0;

        CHECK(s.RxDamaged >= 1u);
        CHECK(heard + 600u >= TONE_SAMPLES && heard <= TONE_SAMPLES + 240u);
        for (i = 0; i < heard; i++)
            if (g_heard[i] > 24000 || g_heard[i] < -24000)
                loud = 1;
        CHECK(!loud);
        CHECK(level_db(g_heard + 2000, 12000) > level_db(g_tone, 12000) - 3.0);
    }

    /* a link that is lost altogether ends in silence */
    make_tone(1000, 16000, 12000);
    (void)wide_capture(&s, 60, 0);
    for (k = 0; k < 20u; k++) {
        size_t n = make_rx(0x47, HFP_SCO_STATUS_NO_DATA, 60, 0);

        hfp_fifo_reset(&g_capture, 0, HFP_FIFO_CAPACITY);
        CHECK(hfp_sco_rx(&s, g_pkt, n, &g_capture) == 60u);
        CHECK(g_capture.Fill == 240u);
    }
    (void)hfp_fifo_pop(&g_capture, (uint8_t *)g_heard, 240);
    CHECK(all_zero((const uint8_t *)g_heard, 240));

    /* bytes that are no frames give nothing, and do no harm */
    hfp_fifo_reset(&g_capture, 0, HFP_FIFO_CAPACITY);
    for (k = 0; k < 2000u; k++) {
        size_t n = make_rx(0x47, 0, (uint8_t)(1u + k % 255u), (uint8_t)(k * 37u));

        CHECK(hfp_sco_rx(&s, g_pkt, n, &g_capture) == 1u + k % 255u);
    }
}

static void test_record(void)
{
    HFP_SCO_SESSION s;
    uint32_t r[HFP_RECORD_WORDS];
    size_t n;

    hfp_sco_session_init(&s);
    hfp_sco_session_record(&s, r);
    CHECK(r[0] == HFP_RECORD_MAGIC && r[1] == HFP_CODING_NONE && r[2] == 0u);

    make_tone(1000, 16000, 12000);
    (void)wide_capture(&s, 60, 0);
    n = make_rx(0x47, HFP_SCO_STATUS_NO_DATA, 60, 0);
    hfp_fifo_reset(&g_capture, 0, HFP_FIFO_CAPACITY);
    (void)hfp_sco_rx(&s, g_pkt, n, &g_capture);

    /* the link going down does not lose what it carried */
    (void)hfp_sco_session_sync(&s, false, 0, 0, 2);
    hfp_sco_session_record(&s, r);
    CHECK(r[1] == HFP_CODING_MSBC && r[2] == 1u);
    CHECK(r[3] == TONE_SAMPLES / 120u + 1u && r[4] == 1u);
    CHECK(r[5] == TONE_SAMPLES / 120u && r[6] == 0u && r[7] == 1u);

    (void)hfp_sco_session_sync(&s, true, 0x48, HFP_SCO_AIR_MODE_CVSD, 3);
    hfp_sco_session_record(&s, r);
    CHECK(r[1] == HFP_CODING_CVSD && r[2] == 2u);
    CHECK(r[5] == TONE_SAMPLES / 120u && r[7] == 1u);
}

static void test_wide_tx(void)
{
    uint32_t k;

    make_tone(5000, 16000, 12000);
    for (k = 0; k < sizeof(g_sizes); k++) {
        APPLE_BCM_BT_MSBC_DECODER dec;
        HFP_SCO_SESSION s;
        uint8_t out[HFP_SCO_PACKET_MAX];
        uint32_t given = 0;
        uint32_t heard = 0;

        AppleBcmBtMsbcDecoderInit(&dec);
        hfp_sco_session_init(&s);
        (void)hfp_sco_session_sync(&s, true, 0x47, HFP_SCO_AIR_MODE_TRANSPARENT, 1);
        hfp_fifo_reset(&g_render, 0, HFP_FIFO_CAPACITY);
        memset(g_heard, 0, sizeof(g_heard));
        while (given + 1000u <= TONE_SAMPLES || g_render.Fill >= 2400u) {
            uint32_t i;

            if (g_render.Fill < 2400u) {
                hfp_fifo_push(&g_render, (const uint8_t *)(g_tone + given), 2000);
                given += 1000u;
            }
            CHECK(hfp_sco_tx(&s, g_sizes[k], &g_render, out, sizeof(out)) ==
                  3u + (size_t)g_sizes[k]);
            for (i = 0; i < g_sizes[k]; i += 24u) {
                uint32_t n = g_sizes[k] - i < 24u ? g_sizes[k] - i : 24u;

                heard += (uint32_t)AppleBcmBtMsbcDecoderFeed(
                    &dec, out + 3u + i, n, APPLE_BCM_BT_SCO_PSF_OK,
                    g_heard + heard, 240);
            }
        }
        CHECK(g_render.Underruns == 0u && g_render.Dropped == 0u);
        CHECK(dec.CrcErrors == 0u && dec.PlcFrames == 0u);
        CHECK(heard > 12000u);
        CHECK(tone_snr(8000, 240) > 40.0);
    }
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
     * 15984 frames, with nothing lost to rounding along the way */
    for (i = 0; i < 999u; i++) {
        uint64_t step = (i % 3u == 0u) ? 7001u : (i % 3u == 1u) ? 13999u : 9000u;

        now += step;
        total += hfp_clock_due(&c, now, 10000000u, 100);
    }
    CHECK(total == 15984u * HFP_PCM_FRAME_BYTES);
    CHECK((total % HFP_PCM_FRAME_BYTES) == 0u);

    /* a stall restarts the clock instead of producing a burst */
    now += 10000000u;
    CHECK(hfp_clock_due(&c, now, 10000000u, 100) == 0u);
    now += 10000u;   /* 1 ms */
    CHECK(hfp_clock_due(&c, now, 10000000u, 100) == 32u);

    /* so does a counter going backwards */
    CHECK(hfp_clock_due(&c, now - 5u, 10000000u, 100) == 0u);
    CHECK(hfp_clock_due(&c, now - 5u + 10000u, 10000000u, 100) == 32u);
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
 * The whole narrowband path for four seconds: a render clock running off the
 * system counter, a link whose clock is 2.5% off it in either direction, and a
 * pump that wakes every 4 ms give or take a millisecond.  The render samples
 * climb by one, which the filter leaves as it is, so what reaches the link
 * climbs by two and shows every gap and every drop.
 */
static void simulate_drift(int64_t ppm, uint32_t *gaps, uint32_t *max_fill)
{
    HFP_SCO_SESSION s;
    HFP_CLOCK clock;
    const uint64_t freq = 1000000u;  /* microseconds */
    const uint64_t link_period = (uint64_t)((3750 * (1000000 - ppm)) / 1000000);
    uint64_t now = 0;
    uint64_t next_link = 1000;
    int16_t produced = -32000;
    int32_t last = 0;
    uint32_t settling = 0;
    bool synced = false;
    uint32_t tick = 0;
    uint8_t buf[1024];
    uint8_t out[HFP_SCO_PACKET_MAX];

    *gaps = 0;
    *max_fill = 0;
    hfp_sco_session_init(&s);
    hfp_fifo_reset(&g_render, HFP_FIFO_TARGET, HFP_FIFO_LIMIT);
    hfp_fifo_reset(&g_capture, HFP_FIFO_TARGET, HFP_FIFO_LIMIT);
    (void)hfp_sco_session_sync(&s, true, 0x47, HFP_SCO_AIR_MODE_CVSD, 1);
    hfp_clock_start(&clock, now);

    while (now < 4u * freq) {
        uint32_t due;
        uint32_t i;

        now += 3000u + (tick++ % 3u) * 1000u;
        due = hfp_clock_due(&clock, now, freq, 100);
        for (i = 0; i + 1u < due && i < sizeof(buf); i += 2u) {
            memcpy(buf + i, &produced, sizeof(produced));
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
                int16_t v;

                memcpy(&v, out + i, sizeof(v));
                if (!synced && v == 0)
                    continue;          /* silence before the FIFO filled */
                if (!synced) {
                    synced = true;
                    settling = 16;
                } else if (settling != 0u) {
                    settling--;        /* a step takes the filter's length */
                } else if (v != last + 2 && (v != 0 || last != 0)) {
                    (*gaps)++;
                    settling = 16;
                }
                last = v;
            }
            next_link += link_period;
        }
    }
}

static void test_drift(void)
{
    uint32_t gaps;
    uint32_t max_fill;

    /* link slow: the render FIFO grows and is trimmed back */
    simulate_drift(-25000, &gaps, &max_fill);
    CHECK(max_fill <= HFP_FIFO_LIMIT);
    CHECK(g_render.Dropped > 0u);
    CHECK(gaps >= 1u && gaps <= 2u);

    /* link fast: the render FIFO runs dry now and then and refills */
    simulate_drift(25000, &gaps, &max_fill);
    CHECK(max_fill <= HFP_FIFO_LIMIT);
    CHECK(g_render.Underruns >= 1u && g_render.Underruns <= 4u);
    CHECK(g_render.Dropped == 0u);
    CHECK(gaps <= 8u);

    /* same clocks: once primed nothing is lost */
    simulate_drift(0, &gaps, &max_fill);
    CHECK(gaps == 0u);
    CHECK(g_render.Dropped == 0u);
    CHECK(max_fill <= HFP_FIFO_TARGET + 256u);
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
    test_rate();
    test_wide_rx();
    test_wide_tx();
    test_record();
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
