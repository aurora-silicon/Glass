/* SPDX-License-Identifier: MIT */
/*
 * Host tests for core/agxw_video_plane.c, written from
 * FAILURE-MODES-video-plane.md before the code. Each test names the failure
 * modes it covers. What needs the display or Windows is not here.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_video_plane.h"

static int g_checks;

static void check(int cond, const char *what)
{
    g_checks++;
    if (!cond) {
        printf("agxw-video-plane: FAIL: %s\n", what);
        exit(1);
    }
}

/* P9: the numbers the user mode driver's buffers have. */
static void test_storage(void)
{
    struct agxw_video_storage s;
    uint32_t w, h;

    check(agxw_video_storage(AGXW_VIDEO_FORMAT_NV12, 1920, 1080, &s) == 0 &&
          s.stride == 1920 && s.chroma_offset == 2073600 && s.bytes == 3110400,
          "NV12 1920x1080");
    check(agxw_video_storage(AGXW_VIDEO_FORMAT_NV12, 1366, 768, &s) == 0 &&
          s.stride == 1408 && s.chroma_offset == 1408 * 768 &&
          s.bytes == 1408u * (768u + 384u), "NV12 with a padded line");
    check(agxw_video_storage(AGXW_VIDEO_FORMAT_P010, 3840, 2160, &s) == 0 &&
          s.stride == 7680 && s.chroma_offset == 16588800 && s.bytes == 24883200,
          "P010 3840x2160");
    check(agxw_video_storage(AGXW_VIDEO_FORMAT_NV12, 639, 361, &s) == 0 &&
          s.stride == 640 && s.chroma_offset == 640 * 361 &&
          s.bytes == 640u * (361u + 181u), "an odd size keeps its last samples");

    /* Every size: a line holds its samples, the planes do not overlap. */
    for (w = 1; w <= 4200; w += 37) {
        for (h = 1; h <= 2400; h += 41) {
            check(agxw_video_storage(AGXW_VIDEO_FORMAT_P010, w, h, &s) == 0 &&
                  s.stride >= ((w + 1u) & ~1u) * 2u &&
                  s.stride % AGXW_VIDEO_STRIDE_ALIGN == 0 &&
                  s.stride < ((w + 1u) & ~1u) * 2u + AGXW_VIDEO_STRIDE_ALIGN &&
                  s.chroma_offset == s.stride * h &&
                  s.bytes - s.chroma_offset == (uint64_t)s.stride * ((h + 1u) / 2u),
                  "P010 of any size");
        }
    }
    check(agxw_video_storage(AGXW_VIDEO_FORMAT_NV12, 0, 1080, &s) != 0 &&
          agxw_video_storage(AGXW_VIDEO_FORMAT_NV12, 1920, 0, &s) != 0,
          "nothing has no storage");
    check(agxw_video_storage(AGXW_VIDEO_FORMAT_NV12, AGXW_VIDEO_MAX_SIZE + 1u,
                             16, &s) != 0 &&
          agxw_video_storage(AGXW_VIDEO_FORMAT_NV12, 16, 0xffffffffu, &s) != 0,
          "a size from a broken descriptor is refused, not wrapped");
    check(agxw_video_storage(AGXW_VIDEO_DESKTOP_FORMAT, 1920, 1080, &s) != 0 &&
          agxw_video_storage(0, 1920, 1080, &s) != 0, "only video formats");
    check(agxw_video_storage(AGXW_VIDEO_FORMAT_NV12, 1920, 1080, NULL) != 0,
          "no place for the result");
}

/* P8. */
static void test_color(void)
{
    static const struct {
        uint32_t space, nv12, p010;
        uint8_t colorspace;
    } want[] = {
        {6, AGXW_VIDEO_SCAN_NV12, AGXW_VIDEO_SCAN_P010, AGXW_VIDEO_COLORSPACE_BT601},
        {7, AGXW_VIDEO_SCAN_NV12_FULL, AGXW_VIDEO_SCAN_P010_FULL, AGXW_VIDEO_COLORSPACE_BT601},
        {8, AGXW_VIDEO_SCAN_NV12, AGXW_VIDEO_SCAN_P010, AGXW_VIDEO_COLORSPACE_BT709},
        {9, AGXW_VIDEO_SCAN_NV12_FULL, AGXW_VIDEO_SCAN_P010_FULL, AGXW_VIDEO_COLORSPACE_BT709},
        {22, AGXW_VIDEO_SCAN_NV12, AGXW_VIDEO_SCAN_P010, AGXW_VIDEO_COLORSPACE_BT709},
    };
    struct agxw_video_color c;
    uint32_t space, i;

    for (space = 0; space < 64; space++) {
        for (i = 0; i < sizeof(want) / sizeof(want[0]); i++)
            if (want[i].space == space)
                break;
        if (i == sizeof(want) / sizeof(want[0])) {
            check(agxw_video_color(AGXW_VIDEO_FORMAT_NV12, space, &c) != 0 &&
                  agxw_video_color(AGXW_VIDEO_FORMAT_P010, space, &c) != 0,
                  "RGB, wide, PQ and HLG colour spaces are refused");
            continue;
        }
        check(agxw_video_color(AGXW_VIDEO_FORMAT_NV12, space, &c) == 0 &&
              c.scan_format == want[i].nv12 && c.colorspace == want[i].colorspace &&
              c.transfer == AGXW_VIDEO_TRANSFER_BT1886, "NV12 colours");
        check(agxw_video_color(AGXW_VIDEO_FORMAT_P010, space, &c) == 0 &&
              c.scan_format == want[i].p010 && c.colorspace == want[i].colorspace,
              "P010 colours");
    }
    check(agxw_video_color(AGXW_VIDEO_DESKTOP_FORMAT, 8, &c) != 0,
          "a desktop has no video colours");
}

/* P1, P3, P5, P10: every list of up to two planes. */
static void test_plan(void)
{
    struct agxw_video_plane l[3];
    struct agxw_video_plan p;
    uint32_t a, b;

    for (a = 0; a < 2; a++) {
        l[0].layer = 0; l[0].enabled = a;
        check(agxw_video_plan(l, 1, &p) == 0 && p.desktop_index == 0 &&
              p.video_index == -1 &&
              p.desktop == (a ? AGXW_VIDEO_SHOW : AGXW_VIDEO_HIDE) &&
              p.video == (a ? AGXW_VIDEO_KEEP : AGXW_VIDEO_HIDE),
              "the desktop alone leaves the video, no desktop takes it along");
        l[0].layer = 1;
        check(agxw_video_plan(l, 1, &p) == 0 && p.desktop_index == -1 &&
              p.video_index == 0 && p.desktop == AGXW_VIDEO_KEEP &&
              p.video == (a ? AGXW_VIDEO_SHOW : AGXW_VIDEO_HIDE),
              "the video alone leaves the desktop");
        for (b = 0; b < 2; b++) {
            uint32_t first;
            for (first = 0; first < 2; first++) {
                l[0].layer = first; l[1].layer = 1u - first;
                l[first ? 1 : 0].enabled = a;  /* the desktop */
                l[first ? 0 : 1].enabled = b;  /* the video */
                check(agxw_video_plan(l, 2, &p) == 0 &&
                      p.desktop_index == (int32_t)first &&
                      p.video_index == (int32_t)(1u - first) &&
                      p.desktop == (a ? AGXW_VIDEO_SHOW : AGXW_VIDEO_HIDE) &&
                      p.video == (a && b ? AGXW_VIDEO_SHOW : AGXW_VIDEO_HIDE),
                      "both planes, in either order");
            }
        }
    }
    l[0].layer = l[1].layer = 0; l[0].enabled = l[1].enabled = 1;
    check(agxw_video_plan(l, 2, &p) != 0, "the desktop twice");
    l[0].layer = l[1].layer = 1;
    check(agxw_video_plan(l, 2, &p) != 0, "the video twice");
    l[0].layer = 2;
    check(agxw_video_plan(l, 1, &p) != 0, "a third layer");
    l[0].layer = 0; l[1].layer = 1; l[2].layer = 2;
    check(agxw_video_plan(l, 3, &p) != 0 && agxw_video_plan(l, 0, &p) != 0 &&
          agxw_video_plan(NULL, 1, &p) != 0, "lists that are not ours");
}

/* P19, P20: all pairs of flips. A merged pair does what both flips did one
 * after the other, and each plane is changed by at most one of the two. */
static void test_fold(void)
{
    uint32_t n, m, folded = 0;

    for (n = 0; n < 72; n++) {
        for (m = 0; m < 72; m++) {
            struct agxw_video_flip a = {n % 3, n / 3 % 3, n / 9 % 2, n / 18 % 2, n / 36};
            struct agxw_video_flip b = {m % 3, m / 3 % 3, m / 9 % 2, m / 18 % 2, m / 36};
            enum agxw_video_fold f = agxw_video_fold(&a, &b);
            uint32_t desktop = b.desktop, video = b.video;

            if (f == AGXW_VIDEO_FOLD_NONE)
                continue;
            folded++;
            check(a.overlay_call && b.overlay_call && !a.immediate && !b.immediate &&
                  !a.waits && !b.waits, "only plane list flips that are ready");
            check(a.desktop != AGXW_VIDEO_HIDE && b.desktop != AGXW_VIDEO_HIDE,
                  "a blank stays its own swap");
            if (f == AGXW_VIDEO_FOLD_VIDEO) {
                check(b.video == AGXW_VIDEO_KEEP && a.desktop == AGXW_VIDEO_KEEP,
                      "no video operation and no desktop is lost");
                video = a.video;
            } else {
                check(b.desktop == AGXW_VIDEO_KEEP && a.video == AGXW_VIDEO_KEEP,
                      "no desktop and no video operation is lost");
                desktop = a.desktop;
            }
            check(desktop == (b.desktop ? b.desktop : a.desktop) &&
                  video == (b.video ? b.video : a.video),
                  "the same screen as one after the other");
            check(desktop != AGXW_VIDEO_KEEP && video != AGXW_VIDEO_KEEP,
                  "the merged swap changes both planes");
        }
    }
    /* desktop then video {show, hide}, video {show, hide} then desktop. */
    check(folded == 4, "exactly the four useful pairs are merged");
}

/* P17, P18. */
static void test_done(void)
{
    struct agxw_video_done d[AGXW_VIDEO_LAYERS];

    check(agxw_video_done(0, 0, d) == 0, "nothing to report");
    check(agxw_video_done(7, 0, d) == 1 && d[0].layer == 0 && d[0].present_id == 7,
          "only the desktop");
    check(agxw_video_done(0, 9, d) == 1 && d[0].layer == 1 && d[0].present_id == 9,
          "only the video");
    check(agxw_video_done(7, UINT64_C(0x100000009), d) == 2 && d[0].layer == 0 &&
          d[0].present_id == 7 && d[1].layer == 1 &&
          d[1].present_id == UINT64_C(0x100000009), "both, with whole numbers");
}

/* P12. */
static void test_share(void)
{
    check(agxw_video_share_fits(4096, 0, 4096), "the whole share");
    check(!agxw_video_share_fits(4096, 1, 4096), "one page too many");
    check(!agxw_video_share_fits(4096, 4096, 1), "a full share");
    check(!agxw_video_share_fits(4096, 0, 0), "an empty buffer");
    check(!agxw_video_share_fits(0, 0, 1), "no share with the switch off");
    check(!agxw_video_share_fits(4096, 4090, 0xffffffffu), "no wrap");
    check(!agxw_video_share_fits(100, 200, 1), "an overdrawn share");
}

/* P2, P4, P6, P8, P9, P23: each reason alone, and the order. */
static void test_pair(void)
{
    const struct agxw_video_pair good = {
        AGXW_VIDEO_DESKTOP_FORMAT, 1, 1, 1,
        AGXW_VIDEO_FORMAT_NV12, 0, 0, 8, 1, 1920, 1080, 190u * 16384u, 1312, 1};
    struct agxw_video_pair p = good;

    check(agxw_video_pair_check(&p) == AGXW_VIDEO_OK, "a 1080p window is taken");
    check(agxw_video_pair_check(NULL) == AGXW_VIDEO_REFUSED_LIST, "no pair");
    p.desktop_format = 35; /* A2B10G10R10 */
    check(agxw_video_pair_check(&p) == AGXW_VIDEO_REFUSED_DESKTOP_FORMAT, "10-bit desktop");
    p.desktop_format = 22; /* X8R8G8B8 */
    check(agxw_video_pair_check(&p) == AGXW_VIDEO_REFUSED_DESKTOP_FORMAT, "desktop without alpha");
    p = good; p.desktop_alpha_blend = 0;
    check(agxw_video_pair_check(&p) == AGXW_VIDEO_REFUSED_DESKTOP_BLEND, "opaque desktop");
    p = good; p.desktop_covers_mode = 0;
    check(agxw_video_pair_check(&p) == AGXW_VIDEO_REFUSED_DESKTOP_SIZE, "part of a desktop");
    p = good; p.desktop_display_memory = 0;
    check(agxw_video_pair_check(&p) == AGXW_VIDEO_REFUSED_DESKTOP_MEMORY, "desktop needs a copy");
    p = good; p.video_format = AGXW_VIDEO_DESKTOP_FORMAT;
    check(agxw_video_pair_check(&p) == AGXW_VIDEO_REFUSED_FORMAT, "RGB under the desktop");
    p = good; p.video_alpha_blend = 1;
    check(agxw_video_pair_check(&p) == AGXW_VIDEO_REFUSED_BLEND, "video with alpha");
    p = good; p.video_turned = 1;
    check(agxw_video_pair_check(&p) == AGXW_VIDEO_REFUSED_TURNED, "turned video");
    p = good; p.video_color_space = 13; /* PQ */
    check(agxw_video_pair_check(&p) == AGXW_VIDEO_REFUSED_COLOR, "HDR video");
    p = good; p.video_display_memory = 0;
    check(agxw_video_pair_check(&p) == AGXW_VIDEO_REFUSED_MEMORY, "video in ordinary memory");
    p = good; p.video_bytes = 3110399;
    check(agxw_video_pair_check(&p) == AGXW_VIDEO_REFUSED_BYTES, "one byte short");
    p.video_bytes = 3110400;
    check(agxw_video_pair_check(&p) == AGXW_VIDEO_OK, "exactly enough");
    p.video_page_limit = 189;
    check(agxw_video_pair_check(&p) == AGXW_VIDEO_REFUSED_BYTES, "more pages than fit");
    p.video_page_limit = 190;
    check(agxw_video_pair_check(&p) == AGXW_VIDEO_OK, "as many pages as fit");
    p = good; p.video_width = 0;
    check(agxw_video_pair_check(&p) == AGXW_VIDEO_REFUSED_BYTES, "a video without a size");
    p = good; p.video_rects_ok = 0;
    check(agxw_video_pair_check(&p) == AGXW_VIDEO_REFUSED_RECTS, "outside the screen");
    memset(&p, 0, sizeof(p));
    check(agxw_video_pair_check(&p) == AGXW_VIDEO_REFUSED_DESKTOP_FORMAT,
          "an empty description is refused");
}

/* P25-P27: every list of up to two planes, and the flags. */
static void test_present(void)
{
    const uint32_t mpo = AGXW_VIDEO_PRESENT_FLAG_PLANES;
    struct agxw_video_present_plane l[3];
    uint32_t n, bit;

    check(mpo == 0x1000u, "the flag's value in the WDK");
    l[0].layer = 0; l[0].enabled = 1; l[0].has_allocation = 1;
    check(agxw_video_present_check(mpo, l, 1) == AGXW_VIDEO_PRESENT_OK,
          "the desktop alone");
    check(agxw_video_present_check(mpo | 4u, l, 1) == AGXW_VIDEO_PRESENT_OK &&
          agxw_video_present_check(mpo | 8u, l, 1) == AGXW_VIDEO_PRESENT_OK &&
          agxw_video_present_check(mpo | 12u, l, 1) == AGXW_VIDEO_PRESENT_OK,
          "Flip and FlipWithNoWait may be set as well");
    for (bit = 0; bit < 32; bit++) {
        const uint32_t flag = UINT32_C(1) << bit;

        if (flag == mpo || flag == 4u || flag == 8u)
            continue;
        check(agxw_video_present_check(mpo | flag, l, 1) == AGXW_VIDEO_PRESENT_FLAGS,
              "a copy, a redirected flip, stereo and unknown flags are refused");
    }
    check(agxw_video_present_check(4u, l, 1) == AGXW_VIDEO_PRESENT_FLAGS &&
          agxw_video_present_check(0u, l, 1) == AGXW_VIDEO_PRESENT_FLAGS,
          "without its flag there is no plane list");
    check(agxw_video_present_check(mpo, NULL, 0) == AGXW_VIDEO_PRESENT_OK &&
          agxw_video_present_check(mpo, l, 0) == AGXW_VIDEO_PRESENT_OK,
          "an empty list");
    check(agxw_video_present_check(mpo, NULL, 1) == AGXW_VIDEO_PRESENT_LIST,
          "a count without a list");

    /* desktop {off, on}, video {off, on}, each with and without allocation. */
    for (n = 0; n < 32; n++) {
        const uint32_t first = n >> 4;
        const int wrong = ((n & 1u) && !(n & 2u)) || ((n & 4u) && !(n & 8u));

        l[first].layer = 0;
        l[first].enabled = n & 1u;
        l[first].has_allocation = n >> 1 & 1u;
        l[1u - first].layer = 1;
        l[1u - first].enabled = n >> 2 & 1u;
        l[1u - first].has_allocation = n >> 3 & 1u;
        check(agxw_video_present_check(mpo, l, 2) ==
                  (wrong ? AGXW_VIDEO_PRESENT_ALLOCATION : AGXW_VIDEO_PRESENT_OK),
              "only a plane that is on needs an allocation");
    }
    l[0].layer = 1; l[0].enabled = l[0].has_allocation = 1;
    check(agxw_video_present_check(mpo, l, 1) == AGXW_VIDEO_PRESENT_OK,
          "the video alone");
    l[1] = l[0];
    check(agxw_video_present_check(mpo, l, 2) == AGXW_VIDEO_PRESENT_LIST,
          "a layer twice");
    l[1].layer = 2;
    check(agxw_video_present_check(mpo, l, 2) == AGXW_VIDEO_PRESENT_LIST,
          "a third layer");
    l[0].layer = 0; l[1].layer = 1; l[2] = l[0]; l[2].layer = 2;
    check(agxw_video_present_check(mpo, l, 3) == AGXW_VIDEO_PRESENT_LIST &&
          agxw_video_present_check(mpo, l, 0xffffffffu) == AGXW_VIDEO_PRESENT_LIST,
          "more planes than were offered");
}

/* Immediate flip merge and recycle protection: an MPO3 slot that carries a
 * video op, Video.PresentId, Video.View.Allocation, or DesktopKept must never
 * inherit FlipImmediate or be recycled/dropped by immediate coalescing. */
static void test_immediate_guard(void)
{
    uint32_t op, kept, alloc;
    uint64_t pid;

    for (op = AGXW_VIDEO_KEEP; op <= AGXW_VIDEO_HIDE; op++) {
        for (kept = 0; kept < 2; kept++) {
            for (alloc = 0; alloc < 2; alloc++) {
                for (pid = 0; pid <= 1; pid++) {
                    const int clears = (op != AGXW_VIDEO_KEEP || pid != 0u || alloc != 0u);
                    const int blocks = (kept != 0u || clears);

                    check(agxw_video_merge_clears_immediate(op, pid, (int)alloc) == clears,
                          "merge clears FlipImmediate iff video state is carried");
                    check(agxw_video_slot_blocks_immediate_drop(kept, op, pid, (int)alloc) == blocks,
                          "immediate recycle/drop blocked whenever video or DesktopKept is carried");
                }
            }
        }
    }
    check(!agxw_video_slot_blocks_immediate_drop(0u, AGXW_VIDEO_KEEP, 0u, 0),
          "plain desktop-only MPO3 slot stays eligible for immediate drop/recycle");
    check(!agxw_video_merge_clears_immediate(AGXW_VIDEO_KEEP, 0u, 0),
          "plain desktop-only merge preserves immediate flag");
}

/* P24: the reader on the other side knows the layout by its size. */
static void test_record(void)
{
    check(sizeof(struct agxw_video_pair) == 64, "pair layout");
    check(sizeof(struct agxw_video_record_v1) == 16 * 4 + 64 + 12 * 4 + 12 * 4 + 8 * 4 + 4 * 4,
          "record layout");
}

int main(void)
{
    test_storage();
    test_color();
    test_plan();
    test_fold();
    test_done();
    test_share();
    test_pair();
    test_present();
    test_immediate_guard();
    test_record();
    printf("agxw-video-plane: %d checks passed\n", g_checks);
    return 0;
}
