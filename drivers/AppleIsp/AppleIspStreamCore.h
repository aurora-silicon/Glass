/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_ISP_STREAM_CORE_H
#define NTASI_APPLE_ISP_STREAM_CORE_H

/*
 * Apple ISP buffer-exchange layer: the frame loop, as data.
 *
 * Reimplemented from the GPL-2.0 Linux driver drivers/media/platform/apple/isp/
 * at Asahi linux-asahi 030248d39b401c94695c9f7df2fed630d35120cd
 * (isp-v4l2.c isp_submit_buffers()/ipc_bt_handle(), isp-ipc.c struct
 * isp_bufexc_stat).  Only the wire layout -- structure offsets, flag values,
 * the pool-type encoding and the matching rule -- is reproduced; the
 * implementation is this project's own.  See LICENSES.md.
 *
 * ==========================================================================
 * WHAT THE FRAME LOOP ACTUALLY IS
 * ==========================================================================
 * There is no "capture" command that returns a frame.  The host hands the
 * firmware a *list* of buffers it may write into, on the BUF_H2T channel, and
 * the firmware hands buffers back on BUF_T2H when it has finished with them.
 * Both directions use the same 0x40-byte descriptor (AppleIspIpcCore.h), and
 * both lists live in the shared command area inside the IPC surface.
 *
 * Two kinds of buffer travel on it and they are NOT interchangeable:
 *
 *   pool_type 0  (META)              -- statistics blocks the firmware fills
 *                                       for its own 3A loops.  One plane.
 *                                       The host never reads them; it only has
 *                                       to keep the firmware supplied.
 *   pool_type 1  (RENDERED) or
 *   pool_type 9  (RENDERED_SCL1)     -- the actual NV12 frames.  Two planes on
 *                                       this machine, submitted as two IOVAs
 *                                       into one allocation.
 *
 * T6020 sets .scl1 = true (isp-drv.c:530), so the render pool here is 0x9, not
 * 0x1.  Submitting frames under the wrong pool type does not produce an error:
 * the firmware simply never renders into them.
 *
 * ==========================================================================
 * THE MATCHING RULE, WHICH IS THE EASIEST THING TO GET WRONG
 * ==========================================================================
 * When the firmware returns a buffer it does NOT return the full 64-bit IOVA
 * the host submitted.  isp-v4l2.c:82 and :90 both compare
 *
 *     (u32)bufd->iovas[0] == (u32)surface->iova
 *
 * i.e. the LOW 32 BITS ONLY.  That is a firmware fact, not a Linux
 * convenience: the high bits come back as something else.  A 64-bit comparison
 * here matches nothing, every returned buffer looks unknown, the host never
 * resubmits anything, and streaming stops after exactly one pool's worth of
 * frames with no error anywhere.
 *
 * This driver's IOVA window starts at heap_top (0xc48000) and is 0xa0000000
 * long, so the low 32 bits are unique across every surface it can allocate --
 * but that is a property of the window, not of the comparison, so
 * ntasi_isp_stream_find_slot() also rejects a table that contains two slots
 * with the same low 32 bits rather than silently returning the first.
 *
 * No MMIO, no WDK dependency.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleIspCore.h"
#include "AppleIspIpcCore.h"

/* -- struct isp_bufexc_stat (isp-ipc.c:18-56) ---------------------------- *
 *
 * The firmware writes this 0x280-byte block back over the buffer list the host
 * submitted, which is why ntasi_isp_buflist_request_length() has 0x280 as a
 * floor.
 *
 * VERIFIED offsets, laid out from the packed struct rather than taken from the
 * reference's field names.  Two of those names are wrong: `pad_20[3]` actually
 * begins at 0x18, and `pad_224[3]` at 0x224 is preceded by `unk_220` at 0x220
 * only because bes_width/bes_height are u16 and pack into 0x21c..0x21f.  The
 * one offset the reference states independently -- ISP_IPC_BUFEXC_STAT_META_OFFSET
 * 0x10 (isp-ipc.c:10) -- agrees with the layout computed here, which is the
 * cross-check that makes the rest of it trustworthy.
 */
#define NTASI_ISP_BUFEXC_STAT_META_IOVA_OFFSET  0x10u
#define NTASI_ISP_BUFEXC_STAT_META_SIZE_OFFSET  0x30u
#define NTASI_ISP_BUFEXC_STAT_IOVA0_OFFSET      0x50u
#define NTASI_ISP_BUFEXC_STAT_IOVA_SLOTS        4u
#define NTASI_ISP_BUFEXC_STAT_INDEX_OFFSET      0x218u
#define NTASI_ISP_BUFEXC_STAT_BES_WIDTH_OFFSET  0x21cu
#define NTASI_ISP_BUFEXC_STAT_BES_HEIGHT_OFFSET 0x21eu

struct ntasi_isp_bufexc_stat {
    uint64_t meta_iova;
    uint64_t meta_size;
    uint64_t iova[NTASI_ISP_BUFEXC_STAT_IOVA_SLOTS];
    uint32_t index;
    uint16_t bes_width;
    uint16_t bes_height;
};

/*
 * Decode the block.  Purely informational for this driver -- nothing in the
 * frame loop depends on it -- but bes_width/bes_height are the firmware
 * stating what it actually rendered, which is the cheapest available check
 * that the crop/output configuration took effect.
 */
bool ntasi_isp_bufexc_stat_decode(const uint8_t *raw, size_t raw_len,
                                  struct ntasi_isp_bufexc_stat *out);

/* -- slot bookkeeping ----------------------------------------------------- */

/*
 * The most frame buffers a submission may describe.  This is the codec's
 * ceiling, not the driver's choice -- AppleIsp.h picks NTASI_ISP_FRAME_BUFFERS
 * (four) and a C_ASSERT there keeps it under this.  Each 1920x1440 NV12 frame
 * is 4 MiB of physically contiguous memory (see AppleIsp.h on why contiguous),
 * and the firmware only needs enough to keep a pipeline full.
 *
 * The reference caps userspace at ISP_MAX_BUFFERS = 16 (isp-v4l2.c:234-240)
 * because submitting more buffers than the pool config declared makes the
 * firmware TIME OUT rather than error; fewer is always safe, more is not.
 */
#define NTASI_ISP_STREAM_MAX_FRAMES 8u

/*
 * Meta buffers.  Sixteen, matching the reference's isp->meta_surfs[] exactly
 * (isp-v4l2.c:811-819), because the meta pool config declares
 * ISP_MAX_BUFFERS and the firmware expects to be able to hold that many.
 */
#define NTASI_ISP_STREAM_META_BUFFERS 16u

struct ntasi_isp_stream_slot {
    uint64_t iova;
    /* True while the firmware owns it.  A submitted buffer must never be
     * resubmitted; the reference tracks exactly this with surf->submitted and
     * a bufs_submitted list. */
    bool submitted;
    /* True while the host is still reading the frame out of it.  No analogue
     * in the reference, which hands the page directly to userspace; here the
     * frame is copied into a KS buffer first (a DART page is 16 KiB and a
     * Windows page is 4 KiB, so a user allocation cannot be DART-mapped), and
     * the surface must not go back to the firmware until that copy is done. */
    bool held;
};

/* What one submission would send. */
struct ntasi_isp_stream_plan {
    uint32_t entry_count;
    uint64_t length; /* what goes in arg1: max(0x280, bytes written) */
    /* Indices marked submitted by this plan, so the caller can commit them
     * only after the send actually succeeds. */
    uint32_t meta[NTASI_ISP_STREAM_META_BUFFERS];
    uint32_t meta_count;
    uint32_t frame[NTASI_ISP_STREAM_MAX_FRAMES];
    uint32_t frame_count;
};

/*
 * The pool type render buffers travel under.  T6020 is .scl1 = true.
 */
uint32_t ntasi_isp_stream_render_pool_type(bool scl1);

/*
 * Build a BUF_H2T submission into `raw`.
 *
 * Adds every meta slot that is not already submitted, then every frame slot
 * that is neither submitted nor held, in that order -- the reference emits
 * meta first (isp-v4l2.c:135-152) and then renders (:154-180), and the
 * firmware has never been observed with any other ordering.
 *
 * Returns false only on a malformed request (null pointers, no geometry, a
 * buffer too small for the entries plus the 0x280 read-back floor).  An empty
 * plan -- nothing to submit -- is a SUCCESS with entry_count 0; the caller must
 * check that and not send, because a zero-entry list still causes the firmware
 * to write 0x280 bytes back.
 */
bool ntasi_isp_stream_build_submission(uint8_t *raw, size_t raw_len,
                                       const struct ntasi_isp_stream_slot *meta,
                                       uint32_t meta_count,
                                       const struct ntasi_isp_stream_slot *frames,
                                       uint32_t frame_count,
                                       const struct ntasi_isp_frame_geometry *geometry,
                                       uint32_t render_pool_type,
                                       struct ntasi_isp_stream_plan *plan);

/* isp-v4l2.c:184-187.  arg0 is the command-area IOVA, arg1 the declared
 * length, arg2 the COMMAND flag. */
void ntasi_isp_stream_submit_request(struct ntasi_isp_message *req,
                                     uint64_t cmd_iova, uint64_t length);

/* -- the return path ------------------------------------------------------ */

enum ntasi_isp_stream_return_kind {
    NTASI_ISP_STREAM_RETURN_META = 0,
    NTASI_ISP_STREAM_RETURN_RENDER
};

/* isp-v4l2.c:79: pool_type 0 is the meta pool; everything else is a render
 * buffer.  Deliberately not an equality test against RENDERED_SCL1 -- the
 * reference does not make one either, and a firmware that returned 0x1 on a
 * .scl1 machine would otherwise strand every frame. */
enum ntasi_isp_stream_return_kind
ntasi_isp_stream_classify_return(const struct ntasi_isp_buflist_entry *entry);

/*
 * Find the slot whose IOVA matches `returned` in the LOW 32 BITS -- see the
 * header comment.  Returns `count` when there is no match, and also when two
 * slots share the same low 32 bits (an aliased table is a driver bug, and
 * resubmitting the wrong buffer would corrupt a frame in flight).
 */
#define NTASI_ISP_STREAM_NO_SLOT 0xffffffffu
uint32_t ntasi_isp_stream_find_slot(const struct ntasi_isp_stream_slot *slots,
                                    uint32_t count, uint64_t returned);

/*
 * isp-v4l2.c:99-101: the whole batch is good only when arg2 of the BUF_T2H
 * request is exactly ISP_IPC_BUFEXC_FLAG_RENDER.  Anything else and the
 * reference completes the buffers as VB2_BUF_STATE_ERROR -- the frames are not
 * merely late, their contents are not valid.
 */
bool ntasi_isp_stream_return_is_rendered(uint64_t arg2);

/*
 * isp-v4l2.c:111-113.  Note arg2: a bare ACK (arg2 = 0) is NOT the right reply
 * on this channel.  The firmware wants ISP_IPC_BUFEXC_FLAG_ACK, and this is the
 * one channel in the whole IPC layer whose acknowledgement carries a payload
 * flag.
 */
void ntasi_isp_stream_bt_reply(struct ntasi_isp_message *rsp, uint64_t req_arg0);

/* -- a stream that went silent ------------------------------------------- *
 *
 * Not in the reference.  Firmware that dies in the middle of a stream tells the
 * host nothing: the buffers it holds just never come back.  This notices it by
 * the only thing that matters, pictures that stop coming.
 *
 * It must not take these for a dead firmware:
 *   - a program that does not collect its pictures, so the firmware has fewer
 *     buffers or none (`waiting`);
 *   - time in which nobody looked, because the machine slept or was busy: one
 *     look never counts for more than NTASI_ISP_WATCH_LOOK_100NS;
 *   - the first picture of a stream, which takes longer.
 * And it must not restart a camera that is broken for good again and again.
 *
 * Times are in 100 ns.
 */
#define NTASI_ISP_WATCH_LOOK_100NS       (100u * 10000u)        /* 100 ms */
#define NTASI_ISP_WATCH_SILENT_100NS     (2000u * 10000u)       /* 2 s */
#define NTASI_ISP_WATCH_FIRST_100NS      (5000u * 10000u)       /* 5 s */
#define NTASI_ISP_WATCH_GOOD_100NS       (60000u * 10000u)      /* 60 s */
#define NTASI_ISP_WATCH_RESTARTS         3u

struct ntasi_isp_watch {
    uint64_t last_look;
    uint64_t silent;    /* since the last picture, or since the start */
    uint64_t good;      /* with pictures, since the last restart */
    uint32_t pictures;  /* the caller's counter at the last look */
    uint32_t restarts;  /* used up; pictures for a minute give them back */
    bool seen;          /* a picture since the start */
};

/* The channel started, for a new stream (`fresh`) or after a restart. */
void ntasi_isp_watch_start(struct ntasi_isp_watch *w, uint64_t now,
                           uint32_t pictures, bool fresh);

/* One look at a running stream.  True: it is lost. */
bool ntasi_isp_watch_look(struct ntasi_isp_watch *w, uint64_t now,
                          uint32_t pictures, bool waiting);

/* Take one of the restarts.  False: none is left. */
bool ntasi_isp_watch_take_restart(struct ntasi_isp_watch *w);

/* -- the bring-up instrument ---------------------------------------------- *
 *
 * Not in the reference, and the single most useful thing this driver can
 * report on its first boot with a frame loop.
 *
 * "Did a frame arrive" and "did a frame arrive with an image in it" are
 * different questions, and on a machine with no working display driver the
 * second one cannot be answered by looking.  A luma mean over the Y plane
 * separates the three outcomes that otherwise look identical from user space:
 *
 *   no frames at all          -- FramesReturned stays 0
 *   frames, all zero          -- mean 0, min 0, max 0: the firmware is
 *                                returning buffers it never wrote, i.e. the
 *                                pool type or the crop config is wrong
 *   frames with an image      -- a mean somewhere in the tens or hundreds and
 *                                max > min
 *
 * `row_step` samples every Nth row so this stays cheap enough to run on every
 * frame; 1 means every row.
 */
struct ntasi_isp_luma_stats {
    uint32_t mean;
    uint8_t  min;
    uint8_t  max;
    uint32_t rows_sampled;
};

bool ntasi_isp_frame_luma_stats(const uint8_t *plane, size_t plane_len,
                                uint32_t width, uint32_t height, uint32_t stride,
                                uint32_t row_step,
                                struct ntasi_isp_luma_stats *out);

#endif /* NTASI_APPLE_ISP_STREAM_CORE_H */
