/* SPDX-License-Identifier: MIT */
#ifndef AGXW_VIDEO_PLANE_H
#define AGXW_VIDEO_PLANE_H
/*
 * A video on its own display layer under the desktop: the decisions, without
 * the WDK. FAILURE-MODES-video-plane.md (P1-P30) says what each of them guards.
 *
 * Layer numbers are Windows': 0 is the desktop (top), 1 the video under it.
 */
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

#define AGXW_VIDEO_LAYER_DESKTOP 0u
#define AGXW_VIDEO_LAYER_VIDEO   1u
#define AGXW_VIDEO_LAYERS        2u

/* The formats of a video buffer in the allocation descriptor. */
#define AGXW_VIDEO_FORMAT_P010 0xf010u
#define AGXW_VIDEO_FORMAT_NV12 0xf012u

int agxw_video_format(uint32_t format);

/* Both planes of a 4:2:0 picture in one buffer. The drawing side uses the
 * same rule (P9). */
struct agxw_video_storage {
    uint32_t stride;        /* bytes per line, luma and chroma */
    uint32_t chroma_offset;
    uint64_t bytes;
};
#define AGXW_VIDEO_STRIDE_ALIGN 128u
#define AGXW_VIDEO_MAX_SIZE     8192u

/* 0, or -1 for another format or a size that has no storage. */
int agxw_video_storage(uint32_t format, uint32_t width, uint32_t height,
                       struct agxw_video_storage *out);

/* What the display is told about the samples. The values are the display
 * side's (km/ asserts it). */
struct agxw_video_color {
    uint32_t scan_format;
    uint8_t colorspace;
    uint8_t transfer;
};
enum agxw_video_scan_format {
    AGXW_VIDEO_SCAN_NV12 = 2,
    AGXW_VIDEO_SCAN_NV12_FULL = 3,
    AGXW_VIDEO_SCAN_P010 = 4,
    AGXW_VIDEO_SCAN_P010_FULL = 5
};
#define AGXW_VIDEO_COLORSPACE_BT601 1u
#define AGXW_VIDEO_COLORSPACE_BT709 2u
#define AGXW_VIDEO_TRANSFER_BT1886  4u

/* 0, or -1 for a colour space (D3DDDI_COLOR_SPACE_TYPE) that is not shown
 * (P8). */
int agxw_video_color(uint32_t format, uint32_t color_space,
                     struct agxw_video_color *out);

/* What one flip does to a layer. Zero: nothing, the layer stays as it is. */
enum agxw_video_op {
    AGXW_VIDEO_KEEP = 0,
    AGXW_VIDEO_SHOW = 1,
    AGXW_VIDEO_HIDE = 2
};

struct agxw_video_plane {
    uint32_t layer;
    uint32_t enabled;
};

struct agxw_video_plan {
    uint32_t desktop;       /* enum agxw_video_op */
    uint32_t video;
    int32_t desktop_index;  /* entry of the list, -1: the layer is not in it */
    int32_t video_index;
};

/* What a plane list asks for. 0, or -1 for a list that is not ours: empty,
 * more than two entries, another layer, a layer twice. Without a desktop
 * nothing can be shown, so hiding it hides the video too (P5, P10). */
int agxw_video_plan(const struct agxw_video_plane *planes, uint32_t count,
                    struct agxw_video_plan *out);

/* DxgkDdiPresent with a plane list instead of an allocation list (P25-P28).
 * DXGK_PRESENTFLAGS: the list's own flag, and the two that may come with it. */
#define AGXW_VIDEO_PRESENT_FLAG_FLIP    0x0004u
#define AGXW_VIDEO_PRESENT_FLAG_NO_WAIT 0x0008u
#define AGXW_VIDEO_PRESENT_FLAG_PLANES  0x1000u
struct agxw_video_present_plane {
    uint32_t layer;
    uint32_t enabled;
    uint32_t has_allocation;
};
enum agxw_video_present {
    AGXW_VIDEO_PRESENT_OK = 0,
    AGXW_VIDEO_PRESENT_FLAGS = 1,
    AGXW_VIDEO_PRESENT_LIST = 2,
    AGXW_VIDEO_PRESENT_ALLOCATION = 3 /* a plane is on and has none */
};
/* An empty list is taken; planes may be NULL then. */
enum agxw_video_present
agxw_video_present_check(uint32_t flags,
                         const struct agxw_video_present_plane *planes,
                         uint32_t count);

/* A queued flip, for the question whether it goes into one swap with the next
 * one (P19, P20). */
struct agxw_video_flip {
    uint32_t desktop;       /* enum agxw_video_op */
    uint32_t video;
    uint32_t overlay_call;  /* came through the plane list call */
    uint32_t immediate;
    uint32_t waits;         /* the GPU still writes one of its buffers */
};
enum agxw_video_fold {
    AGXW_VIDEO_FOLD_NONE = 0,
    AGXW_VIDEO_FOLD_VIDEO = 1,  /* the older flip's video goes into the newer */
    AGXW_VIDEO_FOLD_DESKTOP = 2 /* the older flip's desktop goes into the newer */
};
enum agxw_video_fold agxw_video_fold(const struct agxw_video_flip *older,
                                     const struct agxw_video_flip *newer);

/* Immediate flip protection for MPO3 video-plane slots:
 * - agxw_video_merge_clears_immediate: non-zero when a merged MPO3 slot carries
 *   video state and must not keep AGXW_DISPLAY_FLIP_FLAG_IMMEDIATE.
 * - agxw_video_slot_blocks_immediate_drop: non-zero when an MPO3 slot carries
 *   video state or DesktopKept and must never be recycled or dropped by
 *   immediate latest-wins coalescing. */
int agxw_video_merge_clears_immediate(uint32_t video_op,
                                      uint64_t video_present_id,
                                      int has_video_allocation);
int agxw_video_slot_blocks_immediate_drop(uint32_t desktop_kept,
                                          uint32_t video_op,
                                          uint64_t video_present_id,
                                          int has_video_allocation);

/* The layers a finished swap is reported for, 0 to 2 of them (P17, P18). */
struct agxw_video_done {
    uint32_t layer;
    uint64_t present_id;
};
uint32_t agxw_video_done(uint64_t desktop_id, uint64_t video_id,
                         struct agxw_video_done out[AGXW_VIDEO_LAYERS]);

/* Video buffers have their own share of the display's memory (P12). */
int agxw_video_share_fits(uint32_t share, uint32_t used, uint32_t pages);

/* Why a pair of planes is refused. Numbers 1-15 are the single plane's. */
enum agxw_video_refusal {
    AGXW_VIDEO_OK = 0,
    AGXW_VIDEO_REFUSED_LIST = 16,
    AGXW_VIDEO_REFUSED_DESKTOP_FORMAT = 17,
    AGXW_VIDEO_REFUSED_DESKTOP_BLEND = 18,
    AGXW_VIDEO_REFUSED_DESKTOP_SIZE = 19,
    AGXW_VIDEO_REFUSED_DESKTOP_MEMORY = 20,
    AGXW_VIDEO_REFUSED_FORMAT = 21,
    AGXW_VIDEO_REFUSED_BLEND = 22,
    AGXW_VIDEO_REFUSED_TURNED = 23,
    AGXW_VIDEO_REFUSED_COLOR = 24,
    AGXW_VIDEO_REFUSED_MEMORY = 25,
    AGXW_VIDEO_REFUSED_BYTES = 26,
    AGXW_VIDEO_REFUSED_RECTS = 27,
    AGXW_VIDEO_REFUSED_DISPLAY = 28
};

/* The two planes as Windows describes them. */
struct agxw_video_pair {
    uint32_t desktop_format;      /* D3DDDIFORMAT */
    uint32_t desktop_alpha_blend;
    uint32_t desktop_covers_mode; /* unscaled, unclipped, not turned */
    uint32_t desktop_display_memory;
    uint32_t video_format;
    uint32_t video_alpha_blend;
    uint32_t video_turned;        /* flipped or rotated */
    uint32_t video_color_space;
    uint32_t video_display_memory;
    uint32_t video_width;
    uint32_t video_height;
    uint64_t video_bytes;         /* size of the allocation */
    uint32_t video_page_limit;    /* most pages the display side takes */
    uint32_t video_rects_ok;      /* asi_disp_video_layer_rects */
};
#define AGXW_VIDEO_DESKTOP_FORMAT 21u /* D3DDDIFMT_A8R8G8B8 */
#define AGXW_VIDEO_PAGE_SIZE      16384u

/* The first reason against the pair in the order of the enum, or
 * AGXW_VIDEO_OK. */
enum agxw_video_refusal agxw_video_pair_check(const struct agxw_video_pair *p);

/* Registry value AgxwVideoPlaneV1 (REG_BINARY, device driver key), written at
 * most once a second while something changes (P24). Counts since start. */
#define AGXW_VIDEO_RECORD_MAGIC   UINT32_C(0x314c5056) /* 'VPL1' */
#define AGXW_VIDEO_RECORD_VERSION 1u
struct agxw_video_record_v1 {
    uint32_t magic;
    uint32_t version;
    uint32_t bytes;
    uint32_t writes;
    uint32_t enabled;           /* the switch */
    uint32_t display_ready;     /* the display takes a video */
    uint32_t share_pages;       /* display memory for videos */
    uint32_t share_used;
    uint32_t share_peak;
    uint32_t share_refused;     /* buffers that did not get display memory */
    uint32_t caps_queries;
    uint32_t caps_planes;       /* planes offered last */
    uint32_t checks_single;
    uint32_t checks_pair;
    uint32_t checks_pair_ok;
    uint32_t last_refusal;      /* enum agxw_video_refusal */
    struct agxw_video_pair last_refused;
    int32_t last_refused_rects[12]; /* video: source, destination, clip */
    uint32_t flips_pair;        /* desktop and video in one call */
    uint32_t flips_video;       /* only the video */
    uint32_t flips_hide;
    uint32_t swaps_with_video;
    uint32_t swaps_folded;
    uint32_t frames_dropped;    /* completed, but not shown */
    uint32_t maps;
    uint32_t map_evictions;
    uint32_t map_failures;
    uint32_t library_refused;
    uint32_t last_status;       /* NTSTATUS of the last map or swap that failed */
    uint32_t reported;          /* completions with the video's layer */
    uint32_t last_video[8];     /* source and destination of the last swap */
    uint32_t presents;          /* presents with a plane list */
    uint32_t presents_refused;
    uint32_t last_present_flags; /* of the last refused one */
    uint32_t last_present_refusal; /* AGXW_FLIP_REJECT_* */
};

#if defined(__cplusplus)
}
#endif
#endif
