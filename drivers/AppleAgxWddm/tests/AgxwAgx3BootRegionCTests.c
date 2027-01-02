/* SPDX-License-Identifier: MIT */
/*
 * Host tests for G17 Region C per-profile offsets in agxw_agx3_boot.c:
 * - effort / effort_override write locations and strict write/barrier order
 *   on both 25G76 (0xe4/0xe8) and common26/26B123 (0xe8/0xec),
 * - clamping, idempotency, and state guards,
 * - TVB-grow reply power_assert_tally increment on both 25G76 (0xe71) and
 *   common26/26B123 (0xe75),
 * - the vertex progress limit, in the built graph of every profile.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_agx3_boot.h"
#include "agxw_boot_common.h"
#include "agxw_g14_v27_2_boot.h"
#include "agxw_g15_boot.h"
#include "agxw_g16x_boot.h"
#include "agxw_g18_boot.h"

static void fail_check(const char *msg, int line)
{
    fprintf(stderr, "FAIL (%s:%d): %s\n", __FILE__, line, msg);
    exit(1);
}

#define CHECK(cond)                  \
    do                               \
    {                                \
        if (!(cond))                 \
            fail_check(#cond, __LINE__); \
    } while (0)

struct barrier_snap
{
    uint32_t w_e4;
    uint32_t w_e8;
    uint32_t w_ec;
};

struct harness
{
    uint8_t *region_c;
    struct barrier_snap snaps[8];
    uint32_t barrier_count;
    uint32_t control_sends;
};

static uint32_t rd32_le(const uint8_t *buf, size_t off)
{
    return (uint32_t)buf[off] | ((uint32_t)buf[off + 1u] << 8) |
           ((uint32_t)buf[off + 2u] << 16) | ((uint32_t)buf[off + 3u] << 24);
}

static void wr32_le(uint8_t *buf, size_t off, uint32_t v)
{
    buf[off] = (uint8_t)v;
    buf[off + 1u] = (uint8_t)(v >> 8);
    buf[off + 2u] = (uint8_t)(v >> 16);
    buf[off + 3u] = (uint8_t)(v >> 24);
}

static void mock_barrier(void *ctx)
{
    struct harness *h = (struct harness *)ctx;
    if (h->region_c != NULL && h->barrier_count < 8u)
    {
        h->snaps[h->barrier_count].w_e4 = rd32_le(h->region_c, 0xe4u);
        h->snaps[h->barrier_count].w_e8 = rd32_le(h->region_c, 0xe8u);
        h->snaps[h->barrier_count].w_ec = rd32_le(h->region_c, 0xecu);
    }
    h->barrier_count++;
}

static uint32_t mock_read32(void *ctx, uint32_t window, uint32_t off)
{
    (void)ctx;
    (void)window;
    if (off == 0x8114u) /* I2A_CONTROL: EMPTY */
        return 1u << 17;
    if (off == 0x8110u) /* A2I_CONTROL: not FULL */
        return 0u;
    return 0u;
}

static void mock_write32(void *ctx, uint32_t window, uint32_t off, uint32_t v)
{
    (void)ctx;
    (void)window;
    (void)off;
    (void)v;
}

static uint64_t mock_read64(void *ctx, uint32_t window, uint32_t off)
{
    (void)ctx;
    (void)window;
    (void)off;
    return 0u;
}

static void mock_write64(void *ctx, uint32_t window, uint32_t off, uint64_t v)
{
    struct harness *h = (struct harness *)ctx;
    (void)window;
    if (off == 0x8808u && (v & 0xffu) == 0x21u)
        h->control_sends++;
}

static void test_effort_profile(uint32_t profile)
{
    static uint8_t region_c[0x4000];
    struct agxw_g17_boot *b = (struct agxw_g17_boot *)calloc(1u, sizeof(*b));
    struct harness h;
    int rc;

    CHECK(b != NULL);
    memset(region_c, 0, sizeof(region_c));
    memset(&h, 0, sizeof(h));
    h.region_c = region_c;

    b->profile = profile;
    b->running = 1;
    b->current_effort = 0u;
    b->ops.context = &h;
    b->ops.barrier = mock_barrier;
    b->graph.buffers[AGXW_G17_REGION_C].cpu = region_c;

    if (profile == AGXW_G17_PROFILE_25G76)
    {
        wr32_le(region_c, 0xe4u, 0x11111111u);
        wr32_le(region_c, 0xe8u, 0x22222222u);
        wr32_le(region_c, 0xecu, 0xdeadbeefu);

        rc = agxw_g17_boot_set_effort(b, 85u);
        CHECK(rc == AGXW_G17_BOOT_OK);
        CHECK(h.barrier_count == 2u);
        /* First barrier: override at 0xe8 zeroed, effort at 0xe4 still old, 0xec untouched. */
        CHECK(h.snaps[0].w_e8 == 0u);
        CHECK(h.snaps[0].w_e4 == 0x11111111u);
        CHECK(h.snaps[0].w_ec == 0xdeadbeefu);
        /* Second barrier: effort written at 0xe4, override stays 0, 0xec untouched. */
        CHECK(h.snaps[1].w_e8 == 0u);
        CHECK(h.snaps[1].w_e4 == 85u);
        CHECK(h.snaps[1].w_ec == 0xdeadbeefu);
        CHECK(b->current_effort == 85u);
    }
    else
    {
        wr32_le(region_c, 0xe4u, 0xdeadbeefu);
        wr32_le(region_c, 0xe8u, 0x11111111u);
        wr32_le(region_c, 0xecu, 0x22222222u);

        rc = agxw_g17_boot_set_effort(b, 85u);
        CHECK(rc == AGXW_G17_BOOT_OK);
        CHECK(h.barrier_count == 2u);
        /* First barrier: override at 0xec zeroed, effort at 0xe8 still old, 0xe4 untouched. */
        CHECK(h.snaps[0].w_ec == 0u);
        CHECK(h.snaps[0].w_e8 == 0x11111111u);
        CHECK(h.snaps[0].w_e4 == 0xdeadbeefu);
        /* Second barrier: effort written at 0xe8, override stays 0, 0xe4 untouched. */
        CHECK(h.snaps[1].w_ec == 0u);
        CHECK(h.snaps[1].w_e8 == 85u);
        CHECK(h.snaps[1].w_e4 == 0xdeadbeefu);
        CHECK(b->current_effort == 85u);
    }

    /* Idempotency: same effort does zero barriers. */
    h.barrier_count = 0u;
    CHECK(agxw_g17_boot_set_effort(b, 85u) == AGXW_G17_BOOT_OK);
    CHECK(h.barrier_count == 0u);

    /* Clamping above AGXW_G17_EFFORT_MAX. */
    CHECK(agxw_g17_boot_set_effort(b, AGXW_G17_EFFORT_MAX + 50u) == AGXW_G17_BOOT_OK);
    CHECK(b->current_effort == AGXW_G17_EFFORT_MAX);
    CHECK(rd32_le(region_c, profile == AGXW_G17_PROFILE_26B123 ? 0xe8u : 0xe4u) ==
          AGXW_G17_EFFORT_MAX);

    /* State guards. */
    b->running = 0;
    CHECK(agxw_g17_boot_set_effort(b, 10u) == AGXW_G17_BOOT_ERR_STATE);
    b->running = 1;
    b->faulted = 1;
    CHECK(agxw_g17_boot_set_effort(b, 10u) == AGXW_G17_BOOT_ERR_STATE);
    b->faulted = 0;
    b->powered_off = 1;
    CHECK(agxw_g17_boot_set_effort(b, 10u) == AGXW_G17_BOOT_ERR_STATE);
    b->powered_off = 0;
    b->graph.buffers[AGXW_G17_REGION_C].cpu = NULL;
    CHECK(agxw_g17_boot_set_effort(b, 10u) == AGXW_G17_BOOT_ERR_STATE);

    free(b);
}

static void test_tvb_grow_tally_profile(uint32_t profile)
{
    uint8_t *region_c = (uint8_t *)calloc(1u, 0x4000u);
    uint8_t *shared = (uint8_t *)calloc(1u, 0x30000u);
    uint8_t *priv = (uint8_t *)calloc(1u, 0x180000u);
    struct agxw_g17_boot *b = (struct agxw_g17_boot *)calloc(1u, sizeof(*b));
    struct harness h;
    const size_t status_base = (profile == AGXW_G17_PROFILE_26B123) ? 0xf180u : 0xee40u;
    const size_t cursor = status_base + 0x40u;
    const size_t records = status_base + 0x2c0u;

    CHECK(region_c != NULL && shared != NULL && priv != NULL && b != NULL);
    memset(&h, 0, sizeof(h));

    b->profile = profile;
    b->running = 1;
    b->ops.context = &h;
    b->ops.read32 = mock_read32;
    b->ops.write32 = mock_write32;
    b->ops.read64 = mock_read64;
    b->ops.write64 = mock_write64;
    b->ops.barrier = mock_barrier;
    b->graph.buffers[AGXW_G17_REGION_C].cpu = region_c;
    b->graph.buffers[AGXW_G17_SHARED_CLUSTER].cpu = shared;
    b->graph.buffers[AGXW_G17_PRIVATE_CLUSTER].cpu = priv;

    /* Seed distinct sentinels at 0xe71 (25G76 tally) and 0xe75 (26B123 tally). */
    wr32_le(region_c, 0xe71u, 0x10u);
    wr32_le(region_c, 0xe75u, 0x20u);

    /* Enqueue one Event::TvbGrow (type 6) on primary report channel 0. */
    wr32_le(priv, cursor, 0u);
    wr32_le(priv, cursor + 0x20u, 1u);
    wr32_le(priv, records + 0x00u, 6u);
    wr32_le(priv, records + 0x04u, 3u); /* vm_slot */
    wr32_le(priv, records + 0x08u, 7u); /* buffer_slot */

    CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_OK);
    CHECK(b->tvb_grow_replies == 1u);
    CHECK(h.control_sends == 1u);
    if (profile == AGXW_G17_PROFILE_25G76)
    {
        CHECK(rd32_le(region_c, 0xe71u) == 0x11u);
        CHECK(rd32_le(region_c, 0xe75u) == 0x20u);
    }
    else
    {
        CHECK(rd32_le(region_c, 0xe71u) == 0x10u);
        CHECK(rd32_le(region_c, 0xe75u) == 0x21u);
    }

    free(b);
    free(priv);
    free(shared);
    free(region_c);
}

static int graph_allocate(void *ctx, uint32_t object, uint32_t page_count,
                          struct agxw_g17_buffer *b)
{
    (void)ctx;
    b->cpu = malloc((size_t)page_count * 0x4000u);
    b->pages = (uint64_t *)malloc((size_t)page_count * sizeof(uint64_t));
    CHECK(b->cpu != NULL && b->pages != NULL);
    for (uint32_t i = 0; i < page_count; i++)
        b->pages[i] = UINT64_C(0x10020000000) + (uint64_t)object * 0x200000u + i * 0x4000u;
    b->cookie = object + 1u;
    b->page_count = page_count;
    return 0;
}

static int graph_release(void *ctx, struct agxw_g17_buffer *b)
{
    (void)ctx;
    free(b->cpu);
    free(b->pages);
    memset(b, 0, sizeof(*b));
    return 0;
}

static int graph_sync(void *ctx, const struct agxw_g17_buffer *b)
{
    (void)ctx;
    (void)b;
    return 0;
}

/* The limit is the middle word of 40 (fragment), 10 (vertex), 250 (compute).
 * A wrong offset for one profile would hit a neighbour or an unrelated word. */
static void test_ta_progress_profile(uint32_t profile, size_t offset)
{
    struct agxw_g17_boot *b = (struct agxw_g17_boot *)calloc(1u, sizeof(*b));
    struct agxw_g17_ops ops = {b, graph_allocate, graph_release, graph_sync};
    const struct agxw_g17_object_info *info =
        agxw_g17_profile_object(profile, AGXW_G17_REGION_C);
    uint8_t *before, *rc;

    CHECK(b != NULL && info != NULL);
    b->profile = profile;
    CHECK(agxw_g17_graph_build(&b->graph, &ops, profile, 0u) == AGXW_G17_OK);
    rc = (uint8_t *)b->graph.buffers[AGXW_G17_REGION_C].cpu;
    before = (uint8_t *)malloc(info->bytes);
    CHECK(before != NULL);
    memcpy(before, rc, info->bytes);
    CHECK(rd32_le(before, offset - 4u) == 40u);
    CHECK(rd32_le(before, offset) == 10u);
    CHECK(rd32_le(before, offset + 4u) == 250u);

    agxw_g17_boot_set_ta_progress(b);
    CHECK(rd32_le(rc, offset) == 100u);
    wr32_le(before, offset, 100u);
    CHECK(memcmp(before, rc, info->bytes) == 0);

    free(before);
    CHECK(agxw_g17_graph_release(&b->graph, NULL, 0u) == 0);
    free(b);
}

/*
 * Failure modes for G15C (T6031 / J516c) power-loss detection & cold restart:
 *  FM-AGX-1: Warm S0ix (handoff AP/FW magic == PPL_MAGIC_27_2, TTBAT[0] intact,
 *            PMGR_GFX actual == 0xf, ASC CPU_CONTROL RUN bit set) MUST return
 *            AGXW_G17_POWER_KEPT and refuse agxw_g17_boot_run_cold().
 *  FM-AGX-2: Cold S4 loss of handoff magic, TTBAT[0] root, PMGR_GFX domain, or
 *            ASC CPU_CONTROL RUN bit MUST return the matching AGXW_G17_POWER_LOST_*
 *            without reading MMIO when memory checks already detected loss.
 *  FM-AGX-3: Power-loss detection MUST NOT dereference b->g15 (which is freed by
 *            AgxwG17HeldRelease before agxw_g17_boot_run_cold calls power_lost
 *            a second time) — derive PMGR_GFX solely from config.chip_id.
 */
struct g15_power_mock {
    uint32_t pmgr_gfx;
    uint32_t asc_ctrl;
    uint32_t mmio_reads;
};

static uint32_t g15_mock_read32(void *ctx, uint32_t win, uint32_t off)
{
    struct g15_power_mock *m = (struct g15_power_mock *)ctx;
    m->mmio_reads++;
    if (win == AGXW_G17_WINDOW_SGX && off == 0xe80110u)
        return m->pmgr_gfx;
    if (win == AGXW_G17_WINDOW_GFX && off == 0x0044u)
        return m->asc_ctrl;
    return 0u;
}

static void wr64_le(uint8_t *buf, size_t off, uint64_t v)
{
    wr32_le(buf, off, (uint32_t)v);
    wr32_le(buf, off + 4u, (uint32_t)(v >> 32));
}

static void test_g15c_power_lost(void)
{
    uint8_t *handoff = (uint8_t *)calloc(1u, 0x4000u);
    uint8_t *ttbs = (uint8_t *)calloc(1u, 0x4000u);
    struct agxw_g17_boot *b = (struct agxw_g17_boot *)calloc(1u, sizeof(*b));
    struct g15_power_mock m;
    const uint64_t magic = UINT64_C(0x4b1d000000000003);
    const uint64_t lo_pa = UINT64_C(0x1002000000);
    const uint64_t up_pa = UINT64_C(0x1002004000);
    const uint64_t pa_mask = UINT64_C(0x3ffffffc000);

    CHECK(handoff != NULL && ttbs != NULL && b != NULL);
    memset(&m, 0, sizeof(m));
    m.pmgr_gfx = 0x000000ffu; /* PS_ACTUAL == 0xf */
    m.asc_ctrl = 0x00000010u; /* ASC_RUN_BIT */

    b->attempted = 1u;
    b->running = 1u;
    b->config.is_g15c = 1u;
    b->config.chip_id = 0x6031u;
    b->config.regions[AGXW_G17_REGION_HANDOFF].cpu = handoff;
    b->config.regions[AGXW_G17_REGION_HANDOFF].size = 0x4000u;
    b->config.regions[AGXW_G17_REGION_TTBS].cpu = ttbs;
    b->config.regions[AGXW_G17_REGION_TTBS].size = 0x4000u;
    b->trace.lower_root = lo_pa;
    b->trace.upper_root = up_pa;
    b->g15 = NULL; /* FM-AGX-3: must work with b->g15 == NULL! */
    b->ops.context = &m;
    b->ops.read32 = g15_mock_read32;

    /* Seed live warm-S0ix state */
    wr64_le(handoff, 0x00u, magic);
    wr64_le(handoff, 0x08u, magic);
    wr64_le(ttbs, 0x00u, (lo_pa & pa_mask) | 1u);
    wr64_le(ttbs, 0x08u, (up_pa & pa_mask) | 1u);

    /* FM-AGX-1: warm S0ix -> POWER_KEPT */
    CHECK(agxw_g17_boot_power_lost(b) == AGXW_G17_POWER_KEPT);

    /* FM-AGX-2a: handoff cleared -> POWER_LOST_HANDOFF with zero MMIO reads */
    m.mmio_reads = 0u;
    wr64_le(handoff, 0x00u, 0u);
    CHECK(agxw_g17_boot_power_lost(b) == AGXW_G17_POWER_LOST_HANDOFF);
    CHECK(m.mmio_reads == 0u);
    wr64_le(handoff, 0x00u, magic);

    /* FM-AGX-2b: TTBAT[0] cleared -> POWER_LOST_ROOT with zero MMIO reads */
    m.mmio_reads = 0u;
    wr64_le(ttbs, 0x08u, 0u);
    CHECK(agxw_g17_boot_power_lost(b) == AGXW_G17_POWER_LOST_ROOT);
    CHECK(m.mmio_reads == 0u);
    wr64_le(ttbs, 0x08u, (up_pa & pa_mask) | 1u);

    /* FM-AGX-2c: PMGR_GFX domain off -> POWER_LOST_DOMAIN without touching ASC */
    m.mmio_reads = 0u;
    m.pmgr_gfx = 0x00000000u;
    CHECK(agxw_g17_boot_power_lost(b) == AGXW_G17_POWER_LOST_DOMAIN);
    CHECK(m.mmio_reads == 1u);
    m.pmgr_gfx = 0x000000ffu;

    /* FM-AGX-2d: ASC CPU_CONTROL RUN == 0 -> POWER_LOST_CPU */
    m.mmio_reads = 0u;
    m.asc_ctrl = 0x00000000u;
    CHECK(agxw_g17_boot_power_lost(b) == AGXW_G17_POWER_LOST_CPU);
    CHECK(m.mmio_reads == 2u);

    free(b);
    free(ttbs);
    free(handoff);
}

/* ---- The firmware halts the GPU itself (agxw_g17_boot_recover) ---- */

#define RECOVERY_AT 0x340u
#define PHASE_AT (RECOVERY_AT + 0x4ae0u)

enum recovery_mode
{
    RECOVERY_WORKS,
    RECOVERY_LATE_PHASE, /* the report comes before the phase word */
    RECOVERY_NO_PHASE,   /* the report comes, the phase word never does */
    RECOVERY_NO_ANSWER,  /* the firmware never answers the go-ahead */
    RECOVERY_WRONG_ANSWER,
    RECOVERY_AGAIN,      /* a new halt right behind the reset */
};

struct recovery_harness
{
    uint8_t *priv;
    enum recovery_mode mode;
    size_t report_channel;
    uint32_t sleeps;
    uint64_t ticks;
    uint32_t callbacks;
    uint32_t phase_at_callback;
    int go_ahead_before_callback;
    uint32_t pstate; /* of the GPU: its fault registers answer while it is not 0 */
    uint32_t fault_reads;
};

#define FAULT_INFO UINT64_C(0x00000000000ba313)
#define FAULT_ADDRESS UINT64_C(0x0000000400010000)
#define BLAMED_QUEUE 12u

static uint32_t recovery_read32(void *ctx, uint32_t window, uint32_t off)
{
    if (window == AGXW_G17_WINDOW_SGX && off == 0xe01000u)
        return ((struct recovery_harness *)ctx)->pstate;
    return mock_read32(ctx, window, off);
}

static uint64_t recovery_read64(void *ctx, uint32_t window, uint32_t off)
{
    if (window == AGXW_G17_WINDOW_SGX && (off == 0xd8c0u || off == 0xd8c8u))
    {
        ((struct recovery_harness *)ctx)->fault_reads++;
        return off == 0xd8c0u ? FAULT_INFO : FAULT_ADDRESS;
    }
    return mock_read64(ctx, window, off);
}

/* One type 4 report on the first report channel. */
static void recovery_report(struct recovery_harness *h)
{
    const uint32_t producer = rd32_le(h->priv, h->report_channel + 0x60u);
    wr32_le(h->priv, h->report_channel + 0x2c0u + (size_t)producer * 0x48u, 4u);
    wr32_le(h->priv, h->report_channel + 0x2c0u + (size_t)producer * 0x48u + 12u, BLAMED_QUEUE);
    wr32_le(h->priv, h->report_channel + 0x60u, producer + 1u);
}

static uint64_t recovery_counter(void *ctx)
{
    return ((struct recovery_harness *)ctx)->ticks;
}

static void recovery_barrier(void *ctx)
{
    (void)ctx;
}

/* The firmware runs while the host sleeps. */
static void recovery_sleep(void *ctx, uint32_t us)
{
    struct recovery_harness *h = (struct recovery_harness *)ctx;
    const uint32_t phase = rd32_le(h->priv, PHASE_AT);
    h->sleeps++;
    h->ticks += (uint64_t)us * 24u;
    if (h->mode == RECOVERY_LATE_PHASE && phase == 0u && h->callbacks == 0u && h->sleeps == 3u)
        wr32_le(h->priv, PHASE_AT, 1u);
    if (phase != 2u)
        return;
    if (h->callbacks != 1u)
        h->go_ahead_before_callback = 1;
    if (h->mode == RECOVERY_NO_ANSWER)
        return;
    wr32_le(h->priv, PHASE_AT, h->mode == RECOVERY_WRONG_ANSWER ? 1u : 3u);
    if (h->mode == RECOVERY_AGAIN)
        recovery_report(h);
}

static void recovery_halted(void *ctx)
{
    struct recovery_harness *h = (struct recovery_harness *)ctx;
    h->callbacks++;
    h->phase_at_callback = rd32_le(h->priv, PHASE_AT);
}

static struct agxw_g17_boot *recovery_boot(struct recovery_harness *h, uint32_t profile,
                                           enum recovery_mode mode)
{
    struct agxw_g17_boot *b = (struct agxw_g17_boot *)calloc(1u, sizeof(*b));
    memset(h, 0, sizeof(*h));
    h->priv = (uint8_t *)calloc(1u, 0x180000u);
    h->mode = mode;
    CHECK(b != NULL && h->priv != NULL);
    h->report_channel = profile == AGXW_G17_PROFILE_25G76 ? 0xee40u : 0xf180u;
    b->profile = profile;
    b->running = 1;
    b->ticks_per_us = 24u;
    b->ops.context = h;
    b->ops.read32 = recovery_read32;
    b->ops.write32 = mock_write32;
    b->ops.read64 = recovery_read64;
    b->ops.barrier = recovery_barrier;
    b->ops.counter = recovery_counter;
    b->ops.sleep_us = recovery_sleep;
    b->graph.buffers[AGXW_G17_PRIVATE_CLUSTER].cpu = h->priv;
    wr32_le(h->priv, RECOVERY_AT + 0x4aa0u, 2u);
    wr32_le(h->priv, RECOVERY_AT + 0x4aa8u, 5u);
    wr32_le(h->priv, RECOVERY_AT + 0x4aacu, 0u);
    wr64_le(h->priv, RECOVERY_AT + 0x4ab0u, UINT64_C(0x1122334455667788));
    wr64_le(h->priv, RECOVERY_AT + 0x4ab8u, 2u);
    wr64_le(h->priv, RECOVERY_AT + 0x4ad0u, 7u);
    return b;
}

static void recovery_free(struct agxw_g17_boot *b, struct recovery_harness *h)
{
    free(h->priv);
    free(b);
}

/* What the log keeps of each halt. */
static void test_recovery_log(uint32_t profile)
{
    struct recovery_harness h;
    struct agxw_g17_boot *b;
    const struct agxw_g17_recovery_event *e;

    /* A wait without a halt, with the GPU on and off. */
    b = recovery_boot(&h, profile, RECOVERY_WORKS);
    CHECK(agxw_g17_boot_recovery_event(b) == NULL);
    agxw_g17_boot_recovery_no_halt(b);
    e = agxw_g17_boot_recovery_event(b);
    CHECK(e == &b->recovery_log.events[0] && e->ordinal == 1u &&
          e->kind == AGXW_G17_RECOVERY_EVENT_NO_HALT && e->blamed == AGXW_G17_RECOVERY_UNKNOWN);
    CHECK(h.fault_reads == 0u && e->pstate == 0u && e->fault_info == 0u);
    h.pstate = 0x40000004u;
    agxw_g17_boot_recovery_no_halt(b);
    e = agxw_g17_boot_recovery_event(b);
    CHECK(e->ordinal == 2u && e->pstate == h.pstate && e->fault_info == FAULT_INFO &&
          e->fault_address == FAULT_ADDRESS && h.fault_reads == 2u);
    b->powered_off = 1; /* nothing is read, and there is no recovery to describe */
    agxw_g17_boot_recovery_no_halt(b);
    CHECK(b->recovery_log.count == 2u && h.fault_reads == 2u);
    recovery_free(b, &h);

    /* The report may come before the halt is answered or after it. */
    for (uint32_t late = 0; late < 2u; late++)
    {
        b = recovery_boot(&h, profile, RECOVERY_WORKS);
        h.pstate = 4u;
        wr32_le(h.priv, PHASE_AT, 1u);
        if (late == 0u)
        {
            recovery_report(&h);
            CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_ERR_REPORT);
        }
        CHECK(agxw_g17_boot_recover(b, recovery_halted, &h) == 0);
        e = agxw_g17_boot_recovery_event(b);
        CHECK(e != NULL && e->kind == AGXW_G17_RECOVERY_EVENT_HALT && e->status == 0 &&
              e->generation == 7u && e->halt.slots_walked == 2u && e->halt.slot_word == 5u &&
              e->fault_info == FAULT_INFO && e->reset_us == b->recovery.reset_us);
        CHECK(e->blamed == (late == 0u ? BLAMED_QUEUE : AGXW_G17_RECOVERY_UNKNOWN));
        if (late != 0u)
        {
            recovery_report(&h);
            CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_OK && e->blamed == BLAMED_QUEUE);
        }
        CHECK(b->recovery_log.count == 1u && b->recovery_log.magic == AGXW_G17_RECOVERY_LOG_MAGIC &&
              b->recovery_log.size == sizeof(b->recovery_log));
        recovery_free(b, &h);
    }

    /* A handshake that does not finish says so. */
    b = recovery_boot(&h, profile, RECOVERY_NO_ANSWER);
    wr32_le(h.priv, PHASE_AT, 1u);
    CHECK(agxw_g17_boot_recover(b, recovery_halted, &h) == AGXW_G17_BOOT_ERR_TIMEOUT);
    e = agxw_g17_boot_recovery_event(b);
    CHECK(e != NULL && e->status == AGXW_G17_BOOT_ERR_TIMEOUT);
    recovery_free(b, &h);

    /* The first events stay, the others make room for the newest. */
    b = recovery_boot(&h, profile, RECOVERY_WORKS);
    for (uint32_t n = 1u; n <= 40u; n++)
    {
        uint32_t newest = 0u;
        agxw_g17_boot_recovery_no_halt(b);
        CHECK(agxw_g17_boot_recovery_event(b)->ordinal == n);
        for (uint32_t i = 0; i < AGXW_G17_RECOVERY_LOG_EVENTS; i++)
        {
            const uint32_t ordinal = b->recovery_log.events[i].ordinal;
            CHECK(i >= AGXW_G17_RECOVERY_LOG_FIRST || ordinal == (i < n ? i + 1u : 0u));
            CHECK(ordinal == 0u || ordinal <= AGXW_G17_RECOVERY_LOG_FIRST ||
                  ordinal + AGXW_G17_RECOVERY_LOG_EVENTS - AGXW_G17_RECOVERY_LOG_FIRST > n);
            newest = ordinal > newest ? ordinal : newest;
        }
        CHECK(newest == n && b->recovery_log.count == n);
    }
    recovery_free(b, &h);
}

static void test_recovery(uint32_t profile)
{
    struct recovery_harness h;
    struct agxw_g17_boot *b;

    /* Nothing halted: about a tenth of a second, and nothing is touched. */
    b = recovery_boot(&h, profile, RECOVERY_WORKS);
    CHECK(agxw_g17_boot_recoverable(b) && !agxw_g17_boot_recovery_pending(b));
    CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_OK);
    CHECK(agxw_g17_boot_recover(b, recovery_halted, &h) == AGXW_G17_BOOT_ERR_BUSY);
    CHECK(h.callbacks == 0u && rd32_le(h.priv, PHASE_AT) == 0u && !b->faulted);
    CHECK(h.sleeps <= 101u && b->recovery.failed == 0u);
    recovery_free(b, &h);

    for (uint32_t mode = RECOVERY_WORKS; mode <= RECOVERY_LATE_PHASE; mode++)
    {
        b = recovery_boot(&h, profile, (enum recovery_mode)mode);
        recovery_report(&h);
        if (mode == RECOVERY_WORKS)
            wr32_le(h.priv, PHASE_AT, 1u);
        /* The halt stays reported until it is answered, and is no failed boot. */
        CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_ERR_REPORT);
        CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_ERR_REPORT);
        CHECK(!b->faulted && b->running && agxw_g17_boot_recovery_pending(b));
        CHECK(agxw_g17_boot_recover(b, recovery_halted, &h) == 0);
        CHECK(h.callbacks == 1u && h.phase_at_callback == 1u && !h.go_ahead_before_callback);
        CHECK(rd32_le(h.priv, PHASE_AT) == 0u && !agxw_g17_boot_recovery_pending(b));
        CHECK(b->recovery.completed == 1u && b->recovery.halts == 1u && b->recovery.failed == 0u);
        CHECK(b->recovery.last.slots_walked == 2u && b->recovery.last.slot_word == 5u &&
              b->recovery.last.reason == 0u &&
              b->recovery.last.detail == UINT64_C(0x1122334455667788) &&
              b->recovery.last.slot_mask == 2u && b->recovery.generation == 7u);
        CHECK(memcmp(&b->recovery.first, &b->recovery.last, sizeof(b->recovery.first)) == 0);
        CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_OK && !b->faulted);
        recovery_free(b, &h);
    }

    /* The phase word alone is enough. Its report, when it comes, is no new halt;
     * the one after that is, and so is a halt whose predecessor never reported. */
    for (uint32_t late = 0; late < 2u; late++)
    {
        b = recovery_boot(&h, profile, RECOVERY_WORKS);
        wr32_le(h.priv, PHASE_AT, 1u);
        CHECK(agxw_g17_boot_recover(b, recovery_halted, &h) == 0 && b->recovery.completed == 1u);
        CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_OK);
        if (late != 0u)
        {
            recovery_report(&h);
            CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_OK && !agxw_g17_boot_recovery_pending(b));
        }
        wr32_le(h.priv, PHASE_AT, 1u);
        recovery_report(&h);
        CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_ERR_REPORT);
        h.callbacks = 0u;
        CHECK(agxw_g17_boot_recover(b, recovery_halted, &h) == 0 && b->recovery.completed == 2u);
        CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_OK && !b->faulted);
        recovery_free(b, &h);
    }

    /* A second halt behind the reset is the next recovery's. */
    b = recovery_boot(&h, profile, RECOVERY_AGAIN);
    recovery_report(&h);
    wr32_le(h.priv, PHASE_AT, 1u);
    CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_ERR_REPORT);
    CHECK(agxw_g17_boot_recover(b, recovery_halted, &h) == 0);
    CHECK(agxw_g17_boot_recovery_pending(b) && agxw_g17_boot_poll(b) == AGXW_G17_BOOT_ERR_REPORT);
    CHECK(agxw_g17_boot_reports_need_wake(b) != 0);
    recovery_free(b, &h);

    /* A handshake that does not finish is an error within its budget. */
    for (uint32_t mode = RECOVERY_NO_PHASE; mode <= RECOVERY_WRONG_ANSWER; mode++)
    {
        b = recovery_boot(&h, profile, (enum recovery_mode)mode);
        recovery_report(&h);
        if (mode != RECOVERY_NO_PHASE)
            wr32_le(h.priv, PHASE_AT, 1u);
        CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_ERR_REPORT);
        CHECK(agxw_g17_boot_recover(b, recovery_halted, &h) ==
              (mode == RECOVERY_WRONG_ANSWER ? AGXW_G17_BOOT_ERR_REPORT
                                             : AGXW_G17_BOOT_ERR_TIMEOUT));
        CHECK(b->recovery.failed == 1u && b->recovery.completed == 0u);
        CHECK(agxw_g17_boot_recovery_pending(b) && h.ticks <= UINT64_C(24) * 1110000u);
        recovery_free(b, &h);
    }

    /* Not while the GPU is off, and never on a dead boot. */
    b = recovery_boot(&h, profile, RECOVERY_WORKS);
    b->powered_off = 1;
    CHECK(!agxw_g17_boot_recoverable(b));
    b->powered_off = 0;
    b->soc_held = 1;
    CHECK(!agxw_g17_boot_recoverable(b));
    b->soc_held = 0;
    b->faulted = 1;
    CHECK(!agxw_g17_boot_recoverable(b));
    CHECK(agxw_g17_boot_recover(b, recovery_halted, &h) == AGXW_G17_BOOT_ERR_STATE);
    recovery_free(b, &h);
}

/* Firmware whose recovery is not ported: the report is a failure of the boot, as before. */
static void test_recovery_unsupported(uint32_t profile)
{
    struct recovery_harness h;
    struct agxw_g17_boot *b = recovery_boot(&h, profile, RECOVERY_WORKS);
    recovery_report(&h);
    CHECK(!agxw_g17_boot_recoverable(b));
    CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_ERR_REPORT);
    CHECK(b->trace.status == AGXW_G17_BOOT_ERR_REPORT && b->trace.detail == 4u &&
          !agxw_g17_boot_recovery_pending(b));
    recovery_free(b, &h);
}

static void test_unified_pstate_cap(void)
{
    struct harness h;

    /* FM-PSTATE-1: G15C (T6031) */
    {
        struct agxw_g17_boot *b = (struct agxw_g17_boot *)calloc(1u, sizeof(*b));
        struct agxw_g15_boot_state *s =
            (struct agxw_g15_boot_state *)calloc(1u, sizeof(*s));
        uint8_t *globals = (uint8_t *)calloc(1u, 0x2000u);
        uint8_t *pp = (uint8_t *)calloc(1u, 0x4000u);
        CHECK(b != NULL && s != NULL && globals != NULL && pp != NULL);
        memset(&h, 0, sizeof(h));

        b->running = 1u;
        b->config.is_g15c = 1u;
        b->config.chip_id = 0x6031u;
        b->ops.context = &h;
        b->ops.barrier = mock_barrier;
        b->g15 = s;
        s->chip = agxw_g15_chip_lookup(0x6031u);
        CHECK(s->chip != NULL);
        s->init[AGXW_G15_ID_GLOBALS].buf.cpu = globals;
        s->init[AGXW_G15_ID_POWER_PERFORMANCE].buf.cpu = pp;
        s->pstate_cap = 800u;
        wr32_le(globals, 0x07cu, 116739u);
        wr32_le(globals, 0x08cu, 800u);
        wr32_le(globals, 0x090u, 800u);
        wr32_le(globals, 0x09cu, 800u);
        wr32_le(pp, 0x2220u, 800u);

        CHECK(agxw_g17_boot_set_pstate_cap(b, 600u, 45000u) == AGXW_G17_BOOT_OK);
        CHECK(rd32_le(globals, 0x08cu) == 600u && rd32_le(globals, 0x090u) == 600u &&
              rd32_le(globals, 0x09cu) == 600u && rd32_le(pp, 0x2220u) == 600u);
        CHECK(rd32_le(globals, 0x07cu) == 45000u);
        CHECK(b->current_pstate_cap == 600u && b->current_max_power_mw == 45000u);

        /* set_effort(MAX) MUST NOT clobber thermal pstate cap! */
        CHECK(agxw_g17_boot_set_effort(b, AGXW_G17_EFFORT_MAX) == AGXW_G17_BOOT_OK);
        CHECK(rd32_le(globals, 0x08cu) == 600u && rd32_le(pp, 0x2220u) == 600u);
        /* Lower effort still scales below thermal cap. */
        CHECK(agxw_g17_boot_set_effort(b, 0u) == AGXW_G17_BOOT_OK);
        CHECK(rd32_le(globals, 0x08cu) == 100u && rd32_le(pp, 0x2220u) == 100u);
        /* Raising effort clamps back at thermal cap. */
        CHECK(agxw_g17_boot_set_effort(b, AGXW_G17_EFFORT_MAX) == AGXW_G17_BOOT_OK);
        CHECK(rd32_le(globals, 0x08cu) == 600u);

        /* Release thermal cap restores defaults. */
        CHECK(agxw_g17_boot_set_pstate_cap(b, 0u, 0u) == AGXW_G17_BOOT_OK);
        CHECK(rd32_le(globals, 0x08cu) == 800u && rd32_le(globals, 0x07cu) == 116739u);
        CHECK(b->current_pstate_cap == 800u && b->current_max_power_mw == 116739u);

        free(pp);
        free(globals);
        free(s);
        free(b);
    }

    /* FM-PSTATE-2: G14 v27.2 (M1/M2) */
    {
        struct agxw_g17_boot *b = (struct agxw_g17_boot *)calloc(1u, sizeof(*b));
        struct agxw_g14v27_boot_state *s =
            (struct agxw_g14v27_boot_state *)calloc(1u, sizeof(*s));
        uint8_t *globals = (uint8_t *)calloc(1u, 0x1000u);
        uint8_t *power = (uint8_t *)calloc(1u, 0x1000u);
        CHECK(b != NULL && s != NULL && globals != NULL && power != NULL);
        memset(&h, 0, sizeof(h));

        b->running = 1u;
        b->config.is_g14_v27_2 = 1u;
        b->ops.context = &h;
        b->ops.barrier = mock_barrier;
        b->g14 = s;
        s->globals.buf.cpu = globals;
        s->power.buf.cpu = power;
        s->pstate_ceiling = 600u;
        wr32_le(globals, 0x0084u, 15000u);
        wr32_le(globals, 0x0088u, 600u);
        wr32_le(globals, 0x008cu, 600u);
        wr32_le(globals, 0x0098u, 600u);
        wr32_le(power, 0x012cu, 15000u);

        CHECK(agxw_g17_boot_set_pstate_cap(b, 400u, 8000u) == AGXW_G17_BOOT_OK);
        CHECK(rd32_le(globals, 0x0088u) == 400u && rd32_le(globals, 0x008cu) == 400u &&
              rd32_le(globals, 0x0098u) == 400u);
        CHECK(rd32_le(globals, 0x0084u) == 8000u && rd32_le(power, 0x012cu) == 8000u);

        CHECK(agxw_g17_boot_set_effort(b, AGXW_G17_EFFORT_MAX) == AGXW_G17_BOOT_OK);
        CHECK(rd32_le(globals, 0x0088u) == 400u);

        CHECK(agxw_g17_boot_set_pstate_cap(b, 0u, 0u) == AGXW_G17_BOOT_OK);
        CHECK(rd32_le(globals, 0x0088u) == 600u && rd32_le(globals, 0x0084u) == 15000u &&
              rd32_le(power, 0x012cu) == 15000u);

        free(power);
        free(globals);
        free(s);
        free(b);
    }

    /* FM-PSTATE-3: G16X (M4 Pro/Max) */
    {
        struct agxw_g17_boot *b = (struct agxw_g17_boot *)calloc(1u, sizeof(*b));
        struct agxw_g16x_boot_state *st =
            (struct agxw_g16x_boot_state *)calloc(1u, sizeof(*st));
        uint8_t *rc_buf = (uint8_t *)calloc(1u, 0x2000u);
        CHECK(b != NULL && st != NULL && rc_buf != NULL);
        memset(&h, 0, sizeof(h));

        b->running = 1u;
        b->config.is_g16x = 1u;
        b->ops.context = &h;
        b->ops.barrier = mock_barrier;
        b->g16x = st;
        st->region_c.cpu = rc_buf;
        st->max_power_mw = 45000u;
        wr32_le(rc_buf, 0x88u, 45000u);
        wr32_le(rc_buf, 0x8cu, 1000u);
        wr32_le(rc_buf, 0x90u, 1000u);
        wr32_le(rc_buf, 0x9cu, 1000u);

        CHECK(agxw_g17_boot_set_pstate_cap(b, 800u, 30000u) == AGXW_G17_BOOT_OK);
        CHECK(rd32_le(rc_buf, 0x88u) == 30000u && rd32_le(rc_buf, 0x8cu) == 800u &&
              rd32_le(rc_buf, 0x90u) == 800u && rd32_le(rc_buf, 0x9cu) == 800u);

        CHECK(agxw_g17_boot_set_pstate_cap(b, 0u, 0u) == AGXW_G17_BOOT_OK);
        CHECK(rd32_le(rc_buf, 0x88u) == 45000u && rd32_le(rc_buf, 0x8cu) == 1000u &&
              rd32_le(rc_buf, 0x9cu) == 1000u);

        free(rc_buf);
        free(st);
        free(b);
    }

    /* FM-PSTATE-4: G18G (M6) */
    {
        struct agxw_g17_boot *b = (struct agxw_g17_boot *)calloc(1u, sizeof(*b));
        struct agxw_g18_boot_state *s =
            (struct agxw_g18_boot_state *)calloc(1u, sizeof(*s));
        uint8_t *rc_buf = (uint8_t *)calloc(1u, 0x2000u);
        CHECK(b != NULL && s != NULL && rc_buf != NULL);
        memset(&h, 0, sizeof(h));

        b->running = 1u;
        b->config.is_g18g = 1u;
        b->ops.context = &h;
        b->ops.barrier = mock_barrier;
        b->g18 = s;
        s->objects[AGXW_G18_OBJ_REGION_C].cpu = rc_buf;
        wr32_le(rc_buf, 0x88u, 0x8f16u);
        wr32_le(rc_buf, 0x8cu, 1300u);
        wr32_le(rc_buf, 0x90u, 1300u);
        wr32_le(rc_buf, 0x9cu, 1300u);

        CHECK(agxw_g17_boot_set_pstate_cap(b, 1000u, 22000u) == AGXW_G17_BOOT_OK);
        CHECK(rd32_le(rc_buf, 0x88u) == 22000u && rd32_le(rc_buf, 0x8cu) == 1000u &&
              rd32_le(rc_buf, 0x90u) == 1000u && rd32_le(rc_buf, 0x9cu) == 1000u);

        CHECK(agxw_g17_boot_set_pstate_cap(b, 0u, 0u) == AGXW_G17_BOOT_OK);
        CHECK(rd32_le(rc_buf, 0x88u) == 0x8f16u && rd32_le(rc_buf, 0x8cu) == 1300u &&
              rd32_le(rc_buf, 0x9cu) == 1300u);

        free(rc_buf);
        free(s);
        free(b);
    }
}

static void perf_wr32_le(uint8_t *buf, size_t off, uint32_t v)
{
    buf[off + 0u] = (uint8_t)(v & 0xffu);
    buf[off + 1u] = (uint8_t)((v >> 8) & 0xffu);
    buf[off + 2u] = (uint8_t)((v >> 16) & 0xffu);
    buf[off + 3u] = (uint8_t)((v >> 24) & 0xffu);
}

static void test_shared_perf_layouts(void)
{
    struct agxw_g17_boot *b = (struct agxw_g17_boot *)calloc(1u, sizeof(*b));
    uint8_t *sh = (uint8_t *)calloc(1u, 0x8000u);
    struct agxw_g17_perf_snapshot perf;

    CHECK(b != NULL && sh != NULL);
    b->running = 1;
    b->current_effort = 0x10000u;
    b->graph.buffers[AGXW_G17_SHARED_CLUSTER].cpu = sh;

    /* 1. 25G76 layout (class 0). */
    memset(sh, 0, 0x8000u);
    b->profile = AGXW_G17_PROFILE_25G76;
    perf_wr32_le(sh, 0x0fc4u, 12u);
    perf_wr32_le(sh, 0x0fc8u + 7u * 4u, 1084u);
    perf_wr32_le(sh, 0x1008u + 7u * 0x40u, 720u);
    perf_wr32_le(sh, 0x1008u + 12u * 0x40u, 910u);
    perf_wr32_le(sh, 0x526cu, 7u);
    perf_wr32_le(sh, 0x5270u, 9u);
    perf_wr32_le(sh, 0x5284u, 1u);
    perf_wr32_le(sh, 0x5288u, 1200u);
    perf_wr32_le(sh, 0x52dcu, 0x44878000u);
    perf_wr32_le(sh, 0x5d00u, 4200u);
    perf_wr32_le(sh, 0x74e4u, 1578u);
    perf_wr32_le(sh, 0x754cu, 51u);
    CHECK(agxw_g17_boot_read_perf(b, &perf) == AGXW_G17_BOOT_OK);
    CHECK(perf.max_pstate == 12u && perf.actual_pstate == 7u && perf.tgt_pstate == 9u);
    CHECK(perf.freq_mhz == 1084u && perf.voltage_mv == 720u && perf.max_voltage_mv == 910u);
    CHECK(perf.limiter_mask == 1u && perf.limiter_limit == 1200u);
    CHECK(perf.freq_f32_bits == 0x44878000u && perf.gpu_power_mw == 4200u);
    CHECK(perf.max_freq_mhz == 1578u && perf.temp_c_raw == 51u);

    /* 2. common26 layout (class 1, J704). */
    memset(sh, 0, 0x8000u);
    b->profile = AGXW_G17_PROFILE_J704_26B123;
    perf_wr32_le(sh, 0x10e0u, 13u);
    perf_wr32_le(sh, 0x10e4u + 13u * 4u, 1620u);
    perf_wr32_le(sh, 0x1124u + 13u * 0x40u, 950u);
    perf_wr32_le(sh, 0x53acu, 13u);
    perf_wr32_le(sh, 0x53b0u, 13u);
    perf_wr32_le(sh, 0x53c4u, 2u);
    perf_wr32_le(sh, 0x53c8u, 1300u);
    perf_wr32_le(sh, 0x542cu, 0x44ca8000u);
    perf_wr32_le(sh, 0x5e50u, 8500u);
    perf_wr32_le(sh, 0x7634u, 1620u);
    perf_wr32_le(sh, 0x769cu, 62u);
    CHECK(agxw_g17_boot_read_perf(b, &perf) == AGXW_G17_BOOT_OK);
    CHECK(perf.max_pstate == 13u && perf.actual_pstate == 13u && perf.freq_mhz == 1620u);
    CHECK(perf.voltage_mv == 950u && perf.max_voltage_mv == 950u);
    CHECK(perf.limiter_mask == 2u && perf.limiter_limit == 1300u);
    CHECK(perf.freq_f32_bits == 0x44ca8000u && perf.gpu_power_mw == 8500u);
    CHECK(perf.max_freq_mhz == 1620u && perf.temp_c_raw == 62u);

    /* 3. M5_GRAPH layout (class 2, J714s T6050). */
    memset(sh, 0, 0x8000u);
    b->profile = AGXW_G17_PROFILE_J714_26B123;
    perf_wr32_le(sh, 0x10e0u, 13u);
    perf_wr32_le(sh, 0x10e4u + 5u * 4u, 888u);
    perf_wr32_le(sh, 0x1124u + 5u * 0x40u, 680u);
    perf_wr32_le(sh, 0x1124u + 13u * 0x40u, 960u);
    perf_wr32_le(sh, 0x53acu, 5u);
    perf_wr32_le(sh, 0x53b0u, 8u);
    perf_wr32_le(sh, 0x53c4u, 1u);
    perf_wr32_le(sh, 0x53c8u, 1300u);
    perf_wr32_le(sh, 0x5430u, 0x445e0000u);
    perf_wr32_le(sh, 0x5e54u, 11200u);
    perf_wr32_le(sh, 0x7638u, 1620u);
    perf_wr32_le(sh, 0x76a0u, 55u);
    CHECK(agxw_g17_boot_read_perf(b, &perf) == AGXW_G17_BOOT_OK);
    CHECK(perf.max_pstate == 13u && perf.actual_pstate == 5u && perf.tgt_pstate == 8u);
    CHECK(perf.freq_mhz == 888u && perf.voltage_mv == 680u && perf.max_voltage_mv == 960u);
    CHECK(perf.limiter_mask == 1u && perf.limiter_limit == 1300u);
    CHECK(perf.freq_f32_bits == 0x445e0000u && perf.gpu_power_mw == 11200u);
    CHECK(perf.max_freq_mhz == 1620u && perf.temp_c_raw == 55u);

    free(sh);
    free(b);
}

/* Thermal safety policy tests (P0-7: FM-TH1..FM-TH10). */
static void test_thermal_safety_policy(void)
{
    struct agxw_thermal_policy_input in;
    struct agxw_thermal_policy_output out;

    /* FM-TH1 & FM-TH2: activeFans derived strictly from SMC fan telemetry, never is_g15c. */
    CHECK(agxw_boot_has_active_fans(0, 0) == 0u);
    CHECK(agxw_boot_has_active_fans(-1, 0) == 0u);
    CHECK(agxw_boot_has_active_fans(5500, 0) == 1u);   /* idle fanned MBP: F0Mx>0, F0Ac==0 */
    CHECK(agxw_boot_has_active_fans(0, 1800) == 1u);   /* spinning fan even if F0Mx missed */
    CHECK(agxw_boot_has_active_fans(6200, 3100) == 1u);

    /* FM-TH3: Fanless Hot pre-pace (-25000 = 2.5 ms) gated strictly on !active_fans. */
    CHECK(agxw_boot_thermal_cool_delay_100ns(2, 950, 0, 0u, 0u, 0u) == -25000ll);
    CHECK(agxw_boot_thermal_cool_delay_100ns(2, 950, 0, 0u, 0u, 1u) == 0ll);
    CHECK(agxw_boot_thermal_cool_delay_100ns(3, 1000, 0, 0u, 0u, 1u) == -65000ll);
    CHECK(agxw_boot_thermal_cool_delay_100ns(3, 1020, 0, 0u, 0u, 0u) == -100000ll);
    CHECK(agxw_boot_thermal_cool_delay_100ns(1, 1035, 0, 0u, 0u, 1u) == -140000ll);

    /* FM-TH1: Fanless M3/M4 Air (T8122/T8132, non-M5, active_fans=0) throttles at Warm/Hot/Crit. */
    memset(&in, 0, sizeof(in));
    in.active_fans = 0u;
    in.is_m5_regionc_dvfs = 0u;
    in.default_pstate_cap_a = 800u;
    in.default_max_power_mw = 18000u;
    in.fallback_pstate_cap_a = 800u;
    in.thermal_level = 1u;
    agxw_boot_compute_thermal_caps(&in, &out);
    CHECK(out.pstate_cap_x100 == 700u && out.power_cap_mw == 14400u);
    in.thermal_level = 2u;
    agxw_boot_compute_thermal_caps(&in, &out);
    CHECK(out.pstate_cap_x100 == 600u && out.power_cap_mw == 12240u);
    in.thermal_level = 3u;
    agxw_boot_compute_thermal_caps(&in, &out);
    CHECK(out.pstate_cap_x100 == 500u && out.power_cap_mw == 9900u);

    /* FM-TH6: Fanless J813/J815 (10-core M5 Air) preserves live-verified empirical caps. */
    memset(&in, 0, sizeof(in));
    in.active_fans = 0u;
    in.is_m5_regionc_dvfs = 1u;
    in.default_pstate_cap_a = 1200u;
    in.default_max_power_mw = 24240u;
    in.fallback_pstate_cap_a = 1200u;
    in.thermal_level = 0u;
    agxw_boot_compute_thermal_caps(&in, &out);
    CHECK(out.pstate_cap_x100 == 0u && out.power_cap_mw == 0u);
    in.thermal_level = 1u;
    agxw_boot_compute_thermal_caps(&in, &out);
    CHECK(out.pstate_cap_x100 == 1100u && out.power_cap_mw == 11500u);
    in.thermal_level = 2u;
    agxw_boot_compute_thermal_caps(&in, &out);
    CHECK(out.pstate_cap_x100 == 1000u && out.power_cap_mw == 9500u);
    in.thermal_level = 3u;
    agxw_boot_compute_thermal_caps(&in, &out);
    CHECK(out.pstate_cap_x100 == 900u && out.power_cap_mw == 7800u);

    /* FM-TH4: Fanned M5 Macs (J704, T6050_S/C/D) MUST get Hot/Critical safety-net caps. */
    {
        static const struct {
            uint32_t board_j704;
            uint32_t m5_graph;
            uint32_t def_pwr;
        } kFannedM5[] = {
            { 1u, 0u, 38110u  }, /* J704 M5 MBP 14" */
            { 0u, 1u, 98884u  }, /* T6050_S M5 Pro */
            { 0u, 1u, 196098u }, /* T6050_C / T6051 M5 Max */
            { 0u, 1u, 345262u }, /* T6050_D M5 Ultra */
        };
        for (size_t i = 0; i < sizeof(kFannedM5) / sizeof(kFannedM5[0]); i++)
        {
            uint32_t hotPwr, critPwr;
            memset(&in, 0, sizeof(in));
            in.active_fans = 1u;
            in.is_m5_regionc_dvfs = 1u;
            in.board_j704 = kFannedM5[i].board_j704;
            in.m5_graph = kFannedM5[i].m5_graph;
            in.default_pstate_cap_a = 1300u;
            in.default_max_power_mw = kFannedM5[i].def_pwr;
            in.fallback_pstate_cap_a = 1200u;

            /* Normal & Warm: uncapped so fans ramp first. */
            in.thermal_level = 0u;
            agxw_boot_compute_thermal_caps(&in, &out);
            CHECK(out.pstate_cap_x100 == 0u && out.power_cap_mw == 0u);
            in.thermal_level = 1u;
            agxw_boot_compute_thermal_caps(&in, &out);
            CHECK(out.pstate_cap_x100 == 0u && out.power_cap_mw == 0u);

            /* Hot: proportional 85% P-state (1100) + 80% power safety net. */
            in.thermal_level = 2u;
            agxw_boot_compute_thermal_caps(&in, &out);
            CHECK(out.pstate_cap_x100 == 1100u);
            CHECK(out.power_cap_mw > 0u && out.power_cap_mw < kFannedM5[i].def_pwr);
            hotPwr = out.power_cap_mw;

            /* Critical: proportional 70% P-state (900) + 65% power safety net. */
            in.thermal_level = 3u;
            agxw_boot_compute_thermal_caps(&in, &out);
            CHECK(out.pstate_cap_x100 == 900u);
            CHECK(out.power_cap_mw > 0u && out.power_cap_mw < hotPwr);
            critPwr = out.power_cap_mw;
            CHECK(critPwr == (uint32_t)(((uint64_t)kFannedM5[i].def_pwr * 65u) / 100u));
        }
    }

    /* FM-TH5: T8140 (6-core A18 Pro / J700 Neo, 10-OPP, 9550 mW) MUST NOT get J813 11.5/9.5/7.8 W caps. */
    {
        uint32_t warmPwr, hotPwr, critPwr;
        memset(&in, 0, sizeof(in));
        in.active_fans = 0u;
        in.is_m5_regionc_dvfs = 1u;
        in.g17p_regs = 1u;
        in.default_pstate_cap_a = 1000u;
        in.default_max_power_mw = 9550u;
        in.fallback_pstate_cap_a = 1200u;

        in.thermal_level = 1u;
        agxw_boot_compute_thermal_caps(&in, &out);
        CHECK(out.pstate_cap_x100 > 0u && out.pstate_cap_x100 < 1000u);
        CHECK(out.power_cap_mw > 4000u && out.power_cap_mw < 9550u);
        warmPwr = out.power_cap_mw;

        in.thermal_level = 2u;
        agxw_boot_compute_thermal_caps(&in, &out);
        CHECK(out.pstate_cap_x100 == 800u);
        CHECK(out.power_cap_mw > 4000u && out.power_cap_mw < warmPwr);
        hotPwr = out.power_cap_mw;

        in.thermal_level = 3u;
        agxw_boot_compute_thermal_caps(&in, &out);
        CHECK(out.pstate_cap_x100 == 600u);
        CHECK(out.power_cap_mw >= 4000u && out.power_cap_mw < hotPwr);
        critPwr = out.power_cap_mw;
        CHECK(critPwr == 5252u);

        /* T8140 fallback defaults when Boot defaults are 0 before first RegionC read. */
        in.default_pstate_cap_a = 0u;
        in.default_max_power_mw = 0u;
        in.thermal_level = 1u;
        agxw_boot_compute_thermal_caps(&in, &out);
        CHECK(out.pstate_cap_x100 == 900u && out.power_cap_mw == 7640u);
    }

    /* FM-TH7: Fanned M5 with missing/failed fan telemetry (active_fans=0) scales from its own defaults,
     * never crushing T6050 Ultra (345 W) down to J813's 7.8 W! */
    memset(&in, 0, sizeof(in));
    in.active_fans = 0u;
    in.is_m5_regionc_dvfs = 1u;
    in.m5_graph = 1u;
    in.default_pstate_cap_a = 1300u;
    in.default_max_power_mw = 345262u;
    in.thermal_level = 3u;
    agxw_boot_compute_thermal_caps(&in, &out);
    CHECK(out.pstate_cap_x100 == 800u);
    CHECK(out.power_cap_mw == (uint32_t)(((uint64_t)345262u * 55u) / 100u));

    /* FM-TH8: m5DvfsHolding verifies actual_pstate <= commanded thermal_pstate_cap / 100. */
    /* T8140 at Critical (cap=600 -> P6) running unthrottled at P10: NOT holding -> EX_TIMER engages! */
    CHECK(agxw_boot_thermal_cool_delay_100ns(3, 1000, 10, 600u, 1u, 0u) == -65000ll);
    /* T8140 at Critical holding P6: holding -> 0 ms pause below 102.5 C, emergency rails above! */
    CHECK(agxw_boot_thermal_cool_delay_100ns(3, 1000, 6, 600u, 1u, 0u) == 0ll);
    CHECK(agxw_boot_thermal_cool_delay_100ns(3, 1025, 6, 600u, 1u, 0u) == -40000ll);
    CHECK(agxw_boot_thermal_cool_delay_100ns(3, 1035, 6, 600u, 1u, 0u) == -120000ll);
    /* J813 at Hot holding P10 (cap=1000): holding -> 0 ms pause below 102.5 C. */
    CHECK(agxw_boot_thermal_cool_delay_100ns(2, 980, 10, 1000u, 1u, 0u) == 0ll);
    /* Fanned M5 at Critical with cap=900 holding P9: holding -> 0 ms pause; if ignoring cap (P13): -65000ll! */
    CHECK(agxw_boot_thermal_cool_delay_100ns(3, 1000, 9, 900u, 1u, 1u) == 0ll);
    CHECK(agxw_boot_thermal_cool_delay_100ns(3, 1000, 13, 900u, 1u, 1u) == -65000ll);
    /* FM-TH11: cap_ps rounding aligns with agxw_boot_apply_pstate_cap ((cap_x100 + 50)/100, min 1). */
    CHECK(agxw_boot_thermal_cool_delay_100ns(3, 1000, 9, 850u, 1u, 1u) == 0ll);
    CHECK(agxw_boot_thermal_cool_delay_100ns(3, 1000, 10, 850u, 1u, 1u) == -65000ll);
    CHECK(agxw_boot_thermal_cool_delay_100ns(3, 1000, 1, 10u, 1u, 0u) == 0ll);
    CHECK(agxw_boot_thermal_cool_delay_100ns(3, 1000, 2, 10u, 1u, 0u) == -65000ll);

    /* FM-TH9: agx3_boot_set_pstate_cap fallback_cap_a respects board class when RegionC reads 0. */
    {
        struct agxw_g17_boot *b = (struct agxw_g17_boot *)calloc(1u, sizeof(*b));
        uint8_t *rc_buf = (uint8_t *)calloc(1u, 0x4000u);
        struct harness h;
        CHECK(b != NULL && rc_buf != NULL);
        memset(&h, 0, sizeof(h));
        b->running = 1u;
        b->profile = AGXW_G17_PROFILE_J704_26B123;
        b->config.board_j704 = 1u;
        b->ops.context = &h;
        b->ops.barrier = mock_barrier;
        b->graph.buffers[AGXW_G17_REGION_C].cpu = rc_buf;
        CHECK(agxw_g17_boot_set_pstate_cap(b, 0u, 0u) == AGXW_G17_BOOT_OK);
        CHECK(b->default_pstate_cap_a == 1300u);

        memset(b, 0, sizeof(*b));
        memset(rc_buf, 0, 0x4000u);
        b->running = 1u;
        b->profile = AGXW_G17_PROFILE_J700_26B123;
        b->config.g17p_regs = 1u;
        b->ops.context = &h;
        b->ops.barrier = mock_barrier;
        b->graph.buffers[AGXW_G17_REGION_C].cpu = rc_buf;
        CHECK(agxw_g17_boot_set_pstate_cap(b, 0u, 0u) == AGXW_G17_BOOT_OK);
        CHECK(b->default_pstate_cap_a == 1000u);
        free(rc_buf);
        free(b);
    }

    /* FM-TH10: Out-of-range thermal_level clamps safely; NULL input/output no-op. */
    memset(&in, 0, sizeof(in));
    in.thermal_level = 99u;
    in.active_fans = 1u;
    in.is_m5_regionc_dvfs = 1u;
    in.board_j704 = 1u;
    in.default_pstate_cap_a = 1300u;
    in.default_max_power_mw = 38110u;
    agxw_boot_compute_thermal_caps(&in, &out);
    CHECK(out.pstate_cap_x100 == 900u && out.power_cap_mw == 24771u);
    agxw_boot_compute_thermal_caps(NULL, &out);
    CHECK(out.pstate_cap_x100 == 0u && out.power_cap_mw == 0u);
    agxw_boot_compute_thermal_caps(&in, NULL);
}

/* Every store to the power controller's words, in order, as the firmware would see them. */
static struct { uint8_t *base; uint32_t seen[64][3]; uint32_t n; uint32_t off[3]; } g_pt;
static void power_target_barrier(void *context)
{
    (void)context;
    if (g_pt.n < 64u)
    {
        for (uint32_t i = 0; i < 3u; i++)
            g_pt.seen[g_pt.n][i] = rd32_le(g_pt.base, g_pt.off[i]);
        g_pt.n++;
    }
}

/* The low power target: what the firmware sees and when, and that nothing is written without need. */
static void test_power_target(uint32_t profile, uint32_t enable, uint32_t target, uint32_t reason)
{
    enum { OWN = 24240u, LOW = 0x31200003u, BACK = 0x3000001du };
    struct agxw_g17_boot *b = (struct agxw_g17_boot *)calloc(1u, sizeof(*b));
    uint8_t *priv = (uint8_t *)calloc(1u, 0x10000u);

    CHECK(b != NULL && priv != NULL);
    b->profile = profile;
    b->running = 1u;
    b->ops.barrier = power_target_barrier;
    b->graph.buffers[AGXW_G17_PRIVATE_CLUSTER].cpu = priv;
    g_pt.base = priv; g_pt.n = 0u;
    g_pt.off[0] = reason; g_pt.off[1] = target; g_pt.off[2] = enable;

    /* A firmware without a target of its own is never asked to follow one. */
    CHECK(!agxw_g17_boot_takes_power_target(b));
    CHECK(agxw_g17_boot_set_power_target(b, 5000u) == AGXW_G17_BOOT_OK && g_pt.n == 0u);

    wr32_le(priv, enable, 1u);
    wr32_le(priv, target, OWN);
    CHECK(agxw_g17_boot_takes_power_target(b));
    CHECK(agxw_g17_boot_set_power_target(b, 0u) == AGXW_G17_BOOT_OK && g_pt.n == 0u);
    CHECK(agxw_g17_boot_set_power_target(b, OWN) == AGXW_G17_BOOT_OK && g_pt.n == 0u);

    /* Reason, target, enable, each one visible before the next. */
    CHECK(agxw_g17_boot_set_power_target(b, 5000u) == AGXW_G17_BOOT_OK && g_pt.n == 3u);
    CHECK(g_pt.seen[0][0] == LOW && g_pt.seen[0][1] == OWN);
    CHECK(g_pt.seen[1][1] == 5000u && g_pt.seen[2][2] == 1u);
    CHECK(agxw_g17_boot_set_power_target(b, 5000u) == AGXW_G17_BOOT_OK && g_pt.n == 3u);
    CHECK(agxw_g17_boot_set_power_target(b, 1250u) == AGXW_G17_BOOT_OK && g_pt.n == 6u &&
          rd32_le(priv, target) == 1250u);

    /* Set up again after a sleep: the same cap goes in again, and the own target is still known. */
    wr32_le(priv, target, OWN); wr32_le(priv, reason, 0u);
    CHECK(agxw_g17_boot_set_power_target(b, 1250u) == AGXW_G17_BOOT_OK && g_pt.n == 9u &&
          rd32_le(priv, target) == 1250u && rd32_le(priv, reason) == LOW);

    /* Not while the GPU is off or held; the cap is still ours afterwards. */
    b->soc_held = 1u;
    CHECK(!agxw_g17_boot_takes_power_target(b));
    CHECK(agxw_g17_boot_set_power_target(b, 0u) == AGXW_G17_BOOT_ERR_STATE && g_pt.n == 9u);
    b->soc_held = 0u;
    CHECK(agxw_g17_boot_set_power_target(b, 0u) == AGXW_G17_BOOT_OK && g_pt.n == 12u &&
          rd32_le(priv, target) == OWN && rd32_le(priv, reason) == BACK);
    CHECK(agxw_g17_boot_set_power_target(b, 0u) == AGXW_G17_BOOT_OK && g_pt.n == 12u);

    /* Once given back, a new own target is the firmware's business and counts next time. */
    wr32_le(priv, target, 20000u);
    CHECK(agxw_g17_boot_set_power_target(b, 0u) == AGXW_G17_BOOT_OK && g_pt.n == 12u);
    CHECK(agxw_g17_boot_set_power_target(b, 5000u) == AGXW_G17_BOOT_OK && g_pt.n == 15u);
    CHECK(agxw_g17_boot_set_power_target(b, 0u) == AGXW_G17_BOOT_OK && rd32_le(priv, target) == 20000u);

    /* Another backend has no such words. */
    b->config.is_g16x = 1u;
    CHECK(!agxw_g17_boot_takes_power_target(b) &&
          agxw_g17_boot_set_power_target(b, 5000u) == AGXW_G17_BOOT_ERR_STATE);
    free(priv);
    free(b);
}

/* FM-PT-1: Unverified layout_class == 1 profiles (T8140 / J700) and M5 Pro/Max graphs
 * must refuse power-target writes cleanly without touching PRIVATE memory. */
static void test_power_target_unverified_profiles(void)
{
    static const struct {
        uint32_t profile;
        uint32_t g17p_regs;
    } kRefused[] = {
        { AGXW_G17_PROFILE_J700_26B123, 0u },
        { AGXW_G17_PROFILE_J700_26B123, 1u },
        { AGXW_G17_PROFILE_J700_26C62,  1u },
        { AGXW_G17_PROFILE_26B123,      1u }, /* g17p_regs guard even if profile mismatched */
        { AGXW_G17_PROFILE_J714_26B123, 0u },
        { AGXW_G17_PROFILE_J716C_26C62, 0u },
        { AGXW_G17_PROFILE_J775D_26C62, 0u },
    };

    for (size_t i = 0; i < sizeof(kRefused) / sizeof(kRefused[0]); i++)
    {
        struct agxw_g17_boot *b = (struct agxw_g17_boot *)calloc(1u, sizeof(*b));
        uint8_t *priv = (uint8_t *)calloc(1u, 0x10000u);
        CHECK(b != NULL && priv != NULL);
        b->profile = kRefused[i].profile;
        b->config.g17p_regs = kRefused[i].g17p_regs;
        b->running = 1u;
        b->ops.barrier = power_target_barrier;
        b->graph.buffers[AGXW_G17_PRIVATE_CLUSTER].cpu = priv;
        wr32_le(priv, 0xeba8u, 1u);
        wr32_le(priv, 0xebacu, 24240u);
        g_pt.base = priv; g_pt.n = 0u;
        g_pt.off[0] = 0xebc4u; g_pt.off[1] = 0xebacu; g_pt.off[2] = 0xeba8u;

        CHECK(!agxw_g17_boot_takes_power_target(b));
        CHECK(agxw_g17_boot_set_power_target(b, 5000u) == AGXW_G17_BOOT_ERR_STATE);
        CHECK(g_pt.n == 0u && rd32_le(priv, 0xebacu) == 24240u && rd32_le(priv, 0xebc4u) == 0u);
        free(priv);
        free(b);
    }
}

int main(void)
{
    test_power_target(AGXW_G17_PROFILE_25G76, 0xe8a8u, 0xe8acu, 0xe8c4u);
    test_power_target(AGXW_G17_PROFILE_26B123, 0xeba8u, 0xebacu, 0xebc4u);
    test_power_target(AGXW_G17_PROFILE_J704_26B123, 0xeba8u, 0xebacu, 0xebc4u);
    test_power_target(AGXW_G17_PROFILE_26C62, 0xeba8u, 0xebacu, 0xebc4u);
    test_power_target(AGXW_G17_PROFILE_J704_26C62, 0xeba8u, 0xebacu, 0xebc4u);
    test_power_target_unverified_profiles();
    test_effort_profile(AGXW_G17_PROFILE_25G76);
    test_effort_profile(AGXW_G17_PROFILE_26B123);
    test_tvb_grow_tally_profile(AGXW_G17_PROFILE_25G76);
    test_tvb_grow_tally_profile(AGXW_G17_PROFILE_26B123);
    test_ta_progress_profile(AGXW_G17_PROFILE_25G76, 0x99cu);
    test_ta_progress_profile(AGXW_G17_PROFILE_26B123, 0x9a0u);
    test_ta_progress_profile(AGXW_G17_PROFILE_J700_26B123, 0x9a0u);
    test_ta_progress_profile(AGXW_G17_PROFILE_J704_26B123, 0x9a0u);
    test_ta_progress_profile(AGXW_G17_PROFILE_J714_26B123, 0x9a4u);
    test_ta_progress_profile(AGXW_G17_PROFILE_J716C_26B123, 0x9a4u);
    test_ta_progress_profile(AGXW_G17_PROFILE_J775D_26B123, 0x9a4u);
    test_ta_progress_profile(AGXW_G17_PROFILE_26C62, 0x9a0u);
    test_ta_progress_profile(AGXW_G17_PROFILE_J700_26C62, 0x9a0u);
    test_ta_progress_profile(AGXW_G17_PROFILE_J704_26C62, 0x9a0u);
    test_ta_progress_profile(AGXW_G17_PROFILE_J714_26C62, 0x9a4u);
    test_ta_progress_profile(AGXW_G17_PROFILE_J716C_26C62, 0x9a4u);
    test_ta_progress_profile(AGXW_G17_PROFILE_J775D_26C62, 0x9a4u);
    test_g15c_power_lost();
    test_recovery(AGXW_G17_PROFILE_26B123);
    test_recovery(AGXW_G17_PROFILE_26C62);
    test_recovery(AGXW_G17_PROFILE_J704_26B123);
    test_recovery(AGXW_G17_PROFILE_J704_26C62);
    test_recovery_log(AGXW_G17_PROFILE_26B123);
    test_recovery_log(AGXW_G17_PROFILE_26C62);
    test_recovery_unsupported(AGXW_G17_PROFILE_25G76);
    test_unified_pstate_cap();
    test_shared_perf_layouts();
    test_thermal_safety_policy();
    puts("agxw-agx3-boot-regionc: PASS (25G76 + 26B123 effort order, power_assert_tally, G15C power_lost, "
         "GPU recovery, unified pstate cap, perf layouts, thermal safety policy)");
    return 0;
}
