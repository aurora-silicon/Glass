/* SPDX-License-Identifier: MIT */
/*
 * Host tests for AppleIspStreamCore -- the buffer-exchange loop.
 *
 * The tests that matter here are the two that encode firmware behaviour a
 * compiler cannot check and hardware would only reveal as "streaming silently
 * stops":
 *
 *   test_find_slot_matches_low_32_bits_only  -- the firmware returns a
 *       truncated IOVA (isp-v4l2.c:82, :90).  A 64-bit comparison matches
 *       nothing and the host never resubmits.
 *   test_bt_reply_carries_the_bufexc_ack     -- BUF_T2H is the one channel
 *       whose acknowledgement is not a bare ACK (isp-v4l2.c:111-113).
 *
 * Both were live defects in this driver before this file existed.
 */

#include <stdio.h>
#include <string.h>

#include "../AppleIspStreamCore.h"

static int failures;

#define check(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            failures++;                                                                  \
        }                                                                                \
    } while (0)

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)(v & 0xffffffffu));
    put32(p + 4, (uint32_t)((v >> 32) & 0xffffffffu));
}

/* -- isp_bufexc_stat ------------------------------------------------------ */

static void test_bufexc_stat_offsets(void)
{
    uint8_t raw[NTASI_ISP_BUFEXC_STAT_SIZE];
    struct ntasi_isp_bufexc_stat stat;

    memset(raw, 0, sizeof(raw));
    put64(raw + 0x10, 0x00d00000ull);
    put64(raw + 0x30, 0x4840ull);
    put64(raw + 0x50, 0x01000000ull);
    put64(raw + 0x58, 0x01200000ull);
    put32(raw + 0x218, 7u);
    raw[0x21c] = 0x00;
    raw[0x21d] = 0x05; /* 0x0500 = 1280 */
    raw[0x21e] = 0xd0;
    raw[0x21f] = 0x02; /* 0x02d0 = 720  */

    check(ntasi_isp_bufexc_stat_decode(raw, sizeof(raw), &stat));
    check(stat.meta_iova == 0x00d00000ull);
    /* The meta size the firmware reports back must be the one this machine's
     * pool config declared; a mismatch means the T8103 constant leaked in. */
    check(stat.meta_size == NTASI_ISP_META_SIZE);
    check(stat.iova[0] == 0x01000000ull);
    check(stat.iova[1] == 0x01200000ull);
    check(stat.index == 7u);
    check(stat.bes_width == 1280u);
    check(stat.bes_height == 720u);

    /* A block shorter than 0x280 is refused: the firmware always writes the
     * full structure, so a short read means we handed it a short buffer. */
    check(!ntasi_isp_bufexc_stat_decode(raw, NTASI_ISP_BUFEXC_STAT_SIZE - 1u, &stat));
    check(!ntasi_isp_bufexc_stat_decode(NULL, sizeof(raw), &stat));
}

/* -- submission ----------------------------------------------------------- */

static void test_render_pool_type_follows_scl1(void)
{
    /* T6020 sets .scl1 = true (isp-drv.c:530), so 0x9, not 0x1.  Submitting
     * under 0x1 on this machine does not error -- the firmware simply never
     * renders into the buffers. */
    check(ntasi_isp_stream_render_pool_type(true) ==
          NTASI_ISP_POOL_TYPE_RENDERED_SCL1);
    check(ntasi_isp_stream_render_pool_type(false) == NTASI_ISP_POOL_TYPE_RENDERED);
    check(ntasi_isp_stream_render_pool_type(NTASI_ISP_T6020_SCL1 != 0) == 0x9u);
}

static void test_submission_layout(void)
{
    uint8_t raw[0x600];
    struct ntasi_isp_stream_slot meta[3];
    struct ntasi_isp_stream_slot frames[2];
    struct ntasi_isp_frame_geometry geometry;
    struct ntasi_isp_stream_plan plan;
    struct ntasi_isp_buflist_entry entry;
    uint64_t type = 0;
    uint64_t count = 0;

    check(ntasi_isp_nv12_geometry(1920, 1080, &geometry));

    memset(raw, 0xaa, sizeof(raw));
    memset(meta, 0, sizeof(meta));
    memset(frames, 0, sizeof(frames));

    meta[0].iova = 0x00d00000ull;
    meta[1].iova = 0x00d08000ull;
    meta[1].submitted = true; /* already with the firmware -- must be skipped */
    meta[2].iova = 0x00d10000ull;

    frames[0].iova = 0x01000000ull;
    frames[1].iova = 0x01400000ull;
    frames[1].held = true; /* host is still copying it out -- must be skipped */

    check(ntasi_isp_stream_build_submission(raw, sizeof(raw), meta, 3, frames, 2,
                                            &geometry,
                                            NTASI_ISP_POOL_TYPE_RENDERED_SCL1,
                                            &plan));

    /* Two meta plus one frame; the submitted and held slots are absent. */
    check(plan.entry_count == 3u);
    check(plan.meta_count == 2u);
    check(plan.meta[0] == 0u && plan.meta[1] == 2u);
    check(plan.frame_count == 1u);
    check(plan.frame[0] == 0u);

    check(ntasi_isp_buflist_read_header(raw, sizeof(raw), &type, &count));
    check(type == NTASI_ISP_BUFLIST_TYPE);
    check(count == 3u);

    /* Meta entries: one plane, pool 0, the plane flag. */
    check(ntasi_isp_buflist_read_entry(raw, sizeof(raw), 0, &entry));
    check(entry.num_planes == 1u);
    check(entry.pool_type == NTASI_ISP_POOL_TYPE_META);
    check(entry.iova[0] == 0x00d00000ull);
    check(entry.flags[0] == NTASI_ISP_BUFLIST_PLANE_FLAG);
    check(entry.iova[1] == 0u && entry.flags[1] == 0u);

    check(ntasi_isp_buflist_read_entry(raw, sizeof(raw), 1, &entry));
    check(entry.iova[0] == 0x00d10000ull);

    /*
     * The frame entry is the one that has to be exactly right: two planes,
     * both flagged, the second at the luma plane's size into the SAME
     * allocation.  1920x1080 NV12 -> plane 0 is 1920*1080 = 0x1FA400.
     */
    check(ntasi_isp_buflist_read_entry(raw, sizeof(raw), 2, &entry));
    check(entry.num_planes == 2u);
    check(entry.pool_type == NTASI_ISP_POOL_TYPE_RENDERED_SCL1);
    check(entry.iova[0] == 0x01000000ull);
    check(entry.iova[1] == 0x01000000ull + geometry.plane_offset[1]);
    check(geometry.plane_offset[1] == 1920u * 1080u);
    check(entry.flags[0] == NTASI_ISP_BUFLIST_PLANE_FLAG);
    check(entry.flags[1] == NTASI_ISP_BUFLIST_PLANE_FLAG);
    check(entry.iova[2] == 0u && entry.flags[2] == 0u);

    /* Three entries is 0x10 + 3*0x40 = 0xd0 bytes written, but arg1 must still
     * declare 0x280 -- the firmware writes an isp_bufexc_stat back over it. */
    check(plan.length == NTASI_ISP_BUFEXC_STAT_SIZE);
}

static void test_submission_length_floor_and_growth(void)
{
    uint8_t raw[0x800];
    struct ntasi_isp_stream_slot meta[NTASI_ISP_STREAM_META_BUFFERS];
    struct ntasi_isp_stream_slot frames[NTASI_ISP_STREAM_MAX_FRAMES];
    struct ntasi_isp_frame_geometry geometry;
    struct ntasi_isp_stream_plan plan;
    uint32_t i;

    check(ntasi_isp_nv12_geometry(640, 480, &geometry));
    memset(meta, 0, sizeof(meta));
    memset(frames, 0, sizeof(frames));
    for (i = 0; i < NTASI_ISP_STREAM_META_BUFFERS; i++)
        meta[i].iova = 0x00d00000ull + (uint64_t)i * 0x8000ull;
    for (i = 0; i < NTASI_ISP_STREAM_MAX_FRAMES; i++)
        frames[i].iova = 0x01000000ull + (uint64_t)i * 0x100000ull;

    check(ntasi_isp_stream_build_submission(raw, sizeof(raw), meta,
                                            NTASI_ISP_STREAM_META_BUFFERS, frames,
                                            NTASI_ISP_STREAM_MAX_FRAMES, &geometry,
                                            NTASI_ISP_POOL_TYPE_RENDERED_SCL1,
                                            &plan));
    check(plan.entry_count == NTASI_ISP_STREAM_META_BUFFERS + NTASI_ISP_STREAM_MAX_FRAMES);
    /* 24 entries is 0x10 + 24*0x40 = 0x610, comfortably past the floor. */
    check(plan.length == 0x610u);
}

static void test_submission_rejects_a_short_area(void)
{
    uint8_t raw[NTASI_ISP_BUFEXC_STAT_SIZE];
    struct ntasi_isp_stream_slot meta[1];
    struct ntasi_isp_frame_geometry geometry;
    struct ntasi_isp_stream_plan plan;

    check(ntasi_isp_nv12_geometry(640, 480, &geometry));
    memset(meta, 0, sizeof(meta));
    meta[0].iova = 0x00d00000ull;

    /*
     * An area smaller than the read-back block is refused BEFORE anything is
     * sent.  Discovering it afterwards is a firmware DMA past the end of the
     * IPC surface, which is unrecoverable and looks like random corruption.
     */
    check(!ntasi_isp_stream_build_submission(raw, NTASI_ISP_BUFEXC_STAT_SIZE - 1u,
                                             meta, 1, NULL, 0, &geometry,
                                             NTASI_ISP_POOL_TYPE_RENDERED_SCL1,
                                             &plan));
    check(ntasi_isp_stream_build_submission(raw, sizeof(raw), meta, 1, NULL, 0,
                                            &geometry,
                                            NTASI_ISP_POOL_TYPE_RENDERED_SCL1,
                                            &plan));
    check(plan.entry_count == 1u);
}

static void test_empty_plan_is_success_not_failure(void)
{
    uint8_t raw[NTASI_ISP_BUFEXC_STAT_SIZE];
    struct ntasi_isp_stream_slot meta[2];
    struct ntasi_isp_frame_geometry geometry;
    struct ntasi_isp_stream_plan plan;

    check(ntasi_isp_nv12_geometry(640, 480, &geometry));
    memset(meta, 0, sizeof(meta));
    meta[0].iova = 0x00d00000ull;
    meta[0].submitted = true;
    meta[1].iova = 0x00d08000ull;
    meta[1].submitted = true;

    /* Everything is already with the firmware.  That is the steady state, not
     * an error -- but entry_count 0 means the caller must NOT send, because a
     * zero-entry list still makes the firmware write 0x280 bytes back. */
    check(ntasi_isp_stream_build_submission(raw, sizeof(raw), meta, 2, NULL, 0,
                                            &geometry,
                                            NTASI_ISP_POOL_TYPE_RENDERED_SCL1,
                                            &plan));
    check(plan.entry_count == 0u);
}

static void test_submit_request_args(void)
{
    struct ntasi_isp_message req;

    memset(&req, 0xff, sizeof(req));
    ntasi_isp_stream_submit_request(&req, 0x00c48200ull, 0x280u);
    check(req.arg[0] == 0x00c48200ull);
    check(req.arg[1] == 0x280u);
    check(req.arg[2] == NTASI_ISP_BUFEXC_FLAG_COMMAND);
    check(req.arg[2] == 0x30000000u);
    check(req.arg[3] == 0u && req.arg[7] == 0u);
}

/* -- the return path ------------------------------------------------------ */

static void test_classify_return(void)
{
    struct ntasi_isp_buflist_entry entry;

    memset(&entry, 0, sizeof(entry));
    entry.pool_type = NTASI_ISP_POOL_TYPE_META;
    check(ntasi_isp_stream_classify_return(&entry) == NTASI_ISP_STREAM_RETURN_META);

    entry.pool_type = NTASI_ISP_POOL_TYPE_RENDERED_SCL1;
    check(ntasi_isp_stream_classify_return(&entry) == NTASI_ISP_STREAM_RETURN_RENDER);

    /*
     * Anything that is not the meta pool counts as a render buffer, including
     * the non-SCL1 value.  The reference makes no equality test either, and a
     * firmware that returned 0x1 on a .scl1 machine would otherwise strand
     * every frame it ever produced.
     */
    entry.pool_type = NTASI_ISP_POOL_TYPE_RENDERED;
    check(ntasi_isp_stream_classify_return(&entry) == NTASI_ISP_STREAM_RETURN_RENDER);
}

static void test_find_slot_matches_low_32_bits_only(void)
{
    struct ntasi_isp_stream_slot slots[3];

    memset(slots, 0, sizeof(slots));
    slots[0].iova = 0x00000000c48000ull;
    slots[1].iova = 0x00000001000000ull;
    slots[2].iova = 0x00000001400000ull;

    check(ntasi_isp_stream_find_slot(slots, 3, 0x1000000ull) == 1u);

    /*
     * THE TEST THIS FILE EXISTS FOR.  The firmware does not return the high
     * bits, so a returned value whose top 32 bits are garbage must still match.
     * A 64-bit comparison returns NO_SLOT here, the host resubmits nothing, and
     * streaming stops after one pool of frames with no error reported anywhere.
     */
    check(ntasi_isp_stream_find_slot(slots, 3, 0xdeadbeef01000000ull) == 1u);
    check(ntasi_isp_stream_find_slot(slots, 3, 0xffffffff00c48000ull) == 0u);

    /* No match is NO_SLOT, not slot 0. */
    check(ntasi_isp_stream_find_slot(slots, 3, 0x2000000ull) ==
          NTASI_ISP_STREAM_NO_SLOT);

    /* An empty slot never matches, even against a returned zero. */
    memset(slots, 0, sizeof(slots));
    check(ntasi_isp_stream_find_slot(slots, 3, 0ull) == NTASI_ISP_STREAM_NO_SLOT);
}

static void test_find_slot_refuses_an_aliased_table(void)
{
    struct ntasi_isp_stream_slot slots[2];

    memset(slots, 0, sizeof(slots));
    /* Two surfaces 4 GiB apart alias in the low 32 bits.  This driver's IOVA
     * window is 0xa0000000 long so it cannot happen -- but that is a property
     * of the window, and if the window ever grows, resubmitting the WRONG
     * buffer would corrupt a frame in flight. */
    slots[0].iova = 0x000000001000000ull;
    slots[1].iova = 0x000000101000000ull;
    check(ntasi_isp_stream_find_slot(slots, 2, 0x1000000ull) ==
          NTASI_ISP_STREAM_NO_SLOT);
}

static void test_return_is_rendered_is_an_equality_test(void)
{
    check(ntasi_isp_stream_return_is_rendered(NTASI_ISP_BUFEXC_FLAG_RENDER));
    check(ntasi_isp_stream_return_is_rendered(0x10000000ull));

    /* Not a mask test.  isp-v4l2.c:99 compares arg2 for equality, and anything
     * else completes the batch as an ERROR -- the frames are not late, their
     * contents are not valid. */
    check(!ntasi_isp_stream_return_is_rendered(0x10000001ull));
    check(!ntasi_isp_stream_return_is_rendered(0x30000000ull));
    check(!ntasi_isp_stream_return_is_rendered(0ull));
}

static void test_bt_reply_carries_the_bufexc_ack(void)
{
    struct ntasi_isp_message rsp;

    memset(&rsp, 0xff, sizeof(rsp));
    ntasi_isp_stream_bt_reply(&rsp, 0x00d00040ull);

    check(rsp.arg[0] == (0x00d00040ull | NTASI_ISP_IPC_FLAG_ACK));
    check(rsp.arg[1] == 0u);

    /*
     * THE OTHER TEST THIS FILE EXISTS FOR.  Every other channel replies with a
     * bare ACK and arg2 = 0.  BUF_T2H does not: isp-v4l2.c:113 sets
     * ISP_IPC_BUFEXC_FLAG_ACK.  Before this core existed, AppleIspServiceChannels
     * answered BUF_T2H with ntasi_isp_sm_reply_ack(), i.e. arg2 = 0.
     */
    check(rsp.arg[2] == NTASI_ISP_BUFEXC_FLAG_ACK);
    check(rsp.arg[2] == 0x80000000u);
    check(rsp.arg[3] == 0u && rsp.arg[7] == 0u);
}

/* -- the bring-up instrument ---------------------------------------------- */

static void test_luma_stats_separate_black_from_image(void)
{
    static uint8_t plane[64 * 8];
    struct ntasi_isp_luma_stats stats;
    uint32_t y;
    uint32_t x;

    /* A frame the firmware returned but never wrote: all zero. */
    memset(plane, 0, sizeof(plane));
    check(ntasi_isp_frame_luma_stats(plane, sizeof(plane), 48, 8, 64, 1, &stats));
    check(stats.mean == 0u && stats.min == 0u && stats.max == 0u);
    check(stats.rows_sampled == 8u);

    /* A frame with an image in it. */
    for (y = 0; y < 8; y++)
        for (x = 0; x < 64; x++)
            plane[y * 64 + x] = (uint8_t)(x < 48 ? (x * 4u) : 0xffu);
    check(ntasi_isp_frame_luma_stats(plane, sizeof(plane), 48, 8, 64, 1, &stats));
    check(stats.min == 0u);
    check(stats.max == 47u * 4u);
    check(stats.mean == 94u); /* mean of 0,4,...,188 */

    /*
     * The padding between `width` and `stride` must never be sampled.  It is
     * exactly where a stride bug hides: reading it would make a black frame
     * look like an image, or vice versa, and the whole point of this number is
     * to tell those two apart.
     */
    check(stats.max != 0xffu);
}

static void test_luma_stats_row_step_and_bounds(void)
{
    static uint8_t plane[64 * 8];
    struct ntasi_isp_luma_stats stats;

    memset(plane, 0x40, sizeof(plane));
    check(ntasi_isp_frame_luma_stats(plane, sizeof(plane), 48, 8, 64, 4, &stats));
    check(stats.rows_sampled == 2u);
    check(stats.mean == 0x40u);

    /* A plane shorter than the last row is refused rather than read past. */
    check(!ntasi_isp_frame_luma_stats(plane, (size_t)(7 * 64 + 48) - 1u, 48, 8, 64,
                                      1, &stats));
    /* Exactly enough for the last row is accepted. */
    check(ntasi_isp_frame_luma_stats(plane, (size_t)(7 * 64 + 48), 48, 8, 64, 1,
                                     &stats));

    /* stride < width is a caller bug, not something to clamp. */
    check(!ntasi_isp_frame_luma_stats(plane, sizeof(plane), 64, 8, 48, 1, &stats));
    check(!ntasi_isp_frame_luma_stats(plane, sizeof(plane), 48, 8, 64, 0, &stats));
    check(!ntasi_isp_frame_luma_stats(NULL, sizeof(plane), 48, 8, 64, 1, &stats));
}

/*
 * The published modes must all fit the frame-slot budget and the command area.
 * This is the seam where "we published a mode we cannot allocate buffers for"
 * turns into a test failure rather than a run-time allocation failure on the
 * one boot we get.
 */
static void test_every_published_mode_fits_the_command_area(void)
{
    uint32_t i;

    for (i = 0; i < NTASI_ISP_J414S_LANDSCAPE_MODE_COUNT; i++) {
        struct ntasi_isp_frame_geometry geometry;
        uint64_t length;

        check(ntasi_isp_mode_geometry(ntasi_isp_j414s_landscape_modes[i], &geometry));
        check(geometry.plane_count == 2u);

        length = ntasi_isp_buflist_request_length(NTASI_ISP_STREAM_META_BUFFERS +
                                                  NTASI_ISP_STREAM_MAX_FRAMES);
        /*
         * The command area is whatever is left of the 0x1c000 IPC surface after
         * the bootargs, so it is tens of kilobytes.  The list for a full
         * submission is 0x610 bytes; assert it stays under a conservative 4 KiB
         * so that a future increase in buffer counts trips here first.
         */
        check(length < 0x1000u);
    }
}

/* ---- a stream that went silent ---- */

#define MS 10000u

/* Look every `step` ms for `ms`, with a picture every `every` ms (0: none).
 * Returns how long it took to call the stream lost, 0 if it did not. */
static uint32_t watch_run(struct ntasi_isp_watch *w, uint64_t *now,
                          uint32_t *pictures, uint32_t ms, uint32_t step,
                          uint32_t every, bool waiting)
{
    uint32_t t;

    for (t = step; t <= ms; t += step) {
        *now += (uint64_t)step * MS;
        if (every != 0u && t / every != (t - step) / every)
            (*pictures)++;
        if (ntasi_isp_watch_look(w, *now, *pictures, waiting))
            return t;
    }
    return 0u;
}

static void test_watch(void)
{
    struct ntasi_isp_watch w;
    uint64_t now = 77u;
    uint32_t pictures = 0xfffffffeu; /* the counter wraps early in the test */
    uint32_t i;

    memset(&w, 0xff, sizeof(w));

    /* Dead before the first picture: 5 s.  After pictures: 2 s. */
    ntasi_isp_watch_start(&w, now, pictures, true);
    check(watch_run(&w, &now, &pictures, 60000u, 4u, 0u, false) == 5000u);
    ntasi_isp_watch_start(&w, now, pictures, true);
    check(watch_run(&w, &now, &pictures, 4900u, 4u, 0u, false) == 0u);
    check(watch_run(&w, &now, &pictures, 10000u, 4u, 67u, false) == 0u);
    check(watch_run(&w, &now, &pictures, 60000u, 4u, 0u, false) <= 2000u);
    check(w.silent == NTASI_ISP_WATCH_SILENT_100NS);

    /* A slow camera is not a dead one. */
    ntasi_isp_watch_start(&w, now, pictures, true);
    check(watch_run(&w, &now, &pictures, 60000u, 4u, 1500u, false) == 0u);

    /* Nobody collects the pictures: not the camera's fault, and the time does
     * not count once somebody does. */
    ntasi_isp_watch_start(&w, now, pictures, true);
    check(watch_run(&w, &now, &pictures, 200u, 4u, 33u, false) == 0u);
    check(watch_run(&w, &now, &pictures, 3600000u, 4u, 0u, true) == 0u);
    check(watch_run(&w, &now, &pictures, 60000u, 4u, 0u, false) == 2000u);

    /* The machine slept for a day, or the clock went back: one short look. */
    ntasi_isp_watch_start(&w, now, pictures, true);
    check(watch_run(&w, &now, &pictures, 200u, 4u, 33u, false) == 0u);
    now += 86400000ull * MS;
    check(!ntasi_isp_watch_look(&w, now, pictures, false));
    now -= 86400000ull * MS;
    check(!ntasi_isp_watch_look(&w, now, pictures, false));
    check(w.silent <= 2u * NTASI_ISP_WATCH_LOOK_100NS);

    /* Three restarts, then no more; pictures for a minute give them back, less
     * does not, and neither does a camera that dies again after each one. */
    ntasi_isp_watch_start(&w, now, pictures, true);
    for (i = 0; i < NTASI_ISP_WATCH_RESTARTS; i++) {
        check(ntasi_isp_watch_take_restart(&w));
        ntasi_isp_watch_start(&w, now, pictures, false);
        check(watch_run(&w, &now, &pictures, 50000u, 4u, 33u, false) == 0u);
        check(watch_run(&w, &now, &pictures, 60000u, 4u, 0u, false) != 0u);
    }
    check(!ntasi_isp_watch_take_restart(&w));
    ntasi_isp_watch_start(&w, now, pictures, false);
    check(watch_run(&w, &now, &pictures, 61000u, 4u, 33u, false) == 0u);
    check(ntasi_isp_watch_take_restart(&w));

    /* A new stream has all of them. */
    while (ntasi_isp_watch_take_restart(&w))
        ;
    ntasi_isp_watch_start(&w, now, pictures, true);
    check(ntasi_isp_watch_take_restart(&w));
}

int main(void)
{
    test_bufexc_stat_offsets();
    test_render_pool_type_follows_scl1();
    test_submission_layout();
    test_submission_length_floor_and_growth();
    test_submission_rejects_a_short_area();
    test_empty_plan_is_success_not_failure();
    test_submit_request_args();
    test_classify_return();
    test_find_slot_matches_low_32_bits_only();
    test_find_slot_refuses_an_aliased_table();
    test_return_is_rendered_is_an_equality_test();
    test_bt_reply_carries_the_bufexc_ack();
    test_luma_stats_separate_black_from_image();
    test_luma_stats_row_step_and_bounds();
    test_every_published_mode_fits_the_command_area();
    test_watch();

    if (failures != 0) {
        printf("apple-isp-stream: %d check(s) FAILED\n", failures);
        return 1;
    }
    printf("apple-isp-stream: buffer exchange, return matching, luma stats "
           "and the silent-stream watch passed\n");
    return 0;
}
