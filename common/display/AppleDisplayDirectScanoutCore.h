/* SPDX-License-Identifier: MIT */
#ifndef APPLE_DISPLAY_DIRECT_SCANOUT_CORE_H
#define APPLE_DISPLAY_DIRECT_SCANOUT_CORE_H
#include "AppleDisplayDirectSessionCore.h"
#include "AppleDisplayGpuInterface.h"
#define ASI_DIRECT_EXTERNAL_SURFACES 8u
struct asi_direct_external_surface {
    uint64_t token, mapped;
    struct asi_direct_scanout fb;
    uint8_t ready, retired;
};
/* The video under the desktop: a surface from asi_direct_external_map_video()
 * and its place, `dst` in pixels of the desktop. Token zero is no video. */
struct asi_direct_external_video {
    uint64_t token;
    struct asi_dcp_h17g_rect src, dst;
};
/* Serialized by the sole session owner's mutex. Tokens never dereference
 * caller pointers. No local memory lifetime or GPU fence is inferred here. */
struct asi_direct_external {
    struct asi_direct_session *session;
    struct asi_direct_scanout inherited;
    struct asi_direct_external_surface surfaces[ASI_DIRECT_EXTERNAL_SURFACES];
    uint64_t next_token, current, target, previous, generation;
    /* The same three for the video. A swap changes both at once. */
    struct asi_direct_external_video video_current, video_target, video_previous;
    uint32_t pending_id, last_id;
    uint32_t *published_id; /* only during synchronous Present */
    uint8_t active, closed, pending, event_ready;
    struct apple_display_present_completion event;
    uint64_t restore_generation, restore_physical;
    uint32_t restore_id;
    uint8_t closing, restore_issued, restore_complete;
    /* Owner-initiated brightness/power swaps serialized against external A408s
     * without disturbing external completion events or surface retirement. */
    uint32_t internal_id;
    uint8_t internal_op, internal_done;
    /* Async cursor-only swap serialized with primary flips. */
    uint32_t cursor_id;
    uint8_t cursor_pending;
};
void asi_direct_external_init(struct asi_direct_external *b);
int asi_direct_external_acquire(struct asi_direct_external *b,
    struct asi_direct_session *s, struct asi_direct_owner *o);
int asi_direct_external_map(struct asi_direct_external *b, const uint64_t *pages,
    uint32_t count, uint32_t width, uint32_t height, uint32_t stride,
    uint32_t format, uint64_t *token, uint64_t *dva);
/* Map a linear NV12 or P010 buffer (ASI_DIRECT_SCANOUT_*) for the video layer.
 * The chroma plane starts `chroma_offset` bytes into the pages. */
int asi_direct_external_map_video(struct asi_direct_external *b,
    const uint64_t *pages, uint32_t count, uint32_t width, uint32_t height,
    uint32_t stride, uint32_t chroma_offset, uint32_t format, uint64_t *token,
    uint64_t *dva);
int asi_direct_external_present(struct asi_direct_external *b, uint64_t token,
    uint32_t nits, uint32_t *swap_id);
/* The same with a video under the desktop, or without one when `video` is
 * NULL. Every swap names the video again; one that does not ends it. The
 * video surface retires like the desktop's, on the exact completion of the
 * swap that replaced it. */
int asi_direct_external_present_video(struct asi_direct_external *b,
    uint64_t token, const struct asi_direct_external_video *video,
    uint32_t nits, uint32_t *swap_id);
int asi_direct_external_set_surface_color(struct asi_direct_external *b,
    uint64_t token, uint8_t colorspace, uint8_t xfer_func,
    uint32_t edr_headroom_x1000);
int asi_direct_external_reconfigure(struct asi_direct_external *b,
    uint64_t token, uint32_t width, uint32_t height, uint32_t stride);
int asi_direct_external_retired(struct asi_direct_external *b, uint64_t token,
    uint32_t *retired);
/* Unmap a retired surface. Works while the display domains are off too: the
 * page tables change in RAM and the TLB invalidate runs at the next power-up,
 * so a surface never waits for the panel to come back on. */
int asi_direct_external_unmap(struct asi_direct_external *b, uint64_t token);
int asi_direct_external_event(struct asi_direct_external *b,
    struct apple_display_present_completion *event);
/* Apply brightness or child monitor power (D3 blank / D0 restore) while the
 * external scanout lease is active. Settles any in-flight external swap first
 * (leaving its completion in b->event) and runs a synchronous internal swap on
 * the currently scanned surface without altering external retirement state. */
int asi_direct_external_set_brightness(struct asi_direct_external *b,
    struct asi_direct_owner *o, uint32_t nits);
int asi_direct_external_panel_power(struct asi_direct_external *b,
    struct asi_direct_owner *o, struct asi_direct_gate *g, int on);
/* After asi_direct_session_restart_cold: an in-flight external swap is
 * reported ABANDONED, internal and cursor swaps are dropped and the swap id
 * floor follows the new firmware. The caller then re-presents with
 * asi_direct_external_panel_power(b, o, g, 1). */
int asi_direct_external_cold_restarted(struct asi_direct_external *b);
/* Retire the current surface while the panel is off and the firmware scans
 * nothing of ours, so its pages can be unmapped without a swap. BUSY while
 * the panel is on, a swap is pending, or the pipe may still read the
 * surface; STATE while the display domains are off (the DART cannot be
 * flushed then). A video goes with it, or both stay. The next panel-on shows the owner's own surface until the
 * next present. */
int asi_direct_external_release_dark(struct asi_direct_external *b,
    const struct asi_direct_owner *o);
/* Submit an async cursor-only swap re-presenting the currently active primary
 * surface with the session's updated cursor plane. Does not disturb external
 * completion events or primary retirement. */
int asi_direct_external_cursor_present(struct asi_direct_external *b,
    const struct asi_direct_owner *o, uint32_t *submit_ret_out);
/* Wait for any in-flight async cursor-only swap to complete (no-op if none). */
int asi_direct_external_settle_cursor(struct asi_direct_external *b);
/* Owner lock held; success proves exact POST replacement, allowing the GPU
 * caller to unmap retired tokens. stop_ready separately requires zero tokens.
 * Neither function releases retained inherited firmware/DART backing. */
int asi_direct_external_quiesce(struct asi_direct_external *b,
    struct asi_direct_session *s, struct asi_direct_owner *o);
int asi_direct_external_stop_ready(struct asi_direct_external *b,
    struct asi_direct_owner *o);
/* Owner lock held, after quiesce said busy: 1 while a completion is on its way
 * that can still end it, 0 when asking again cannot help. */
int asi_direct_external_quiesce_waits(const struct asi_direct_external *b);
/* Asked while frames are still shown, changes nothing: 1 unless something is
 * already there that makes quiesce, stop_ready or asi_direct_owner_save refuse
 * whatever happens until then. A frame on its way is no such thing. */
int asi_direct_external_can_stop(const struct asi_direct_external *b,
    const struct asi_direct_session *s, const struct asi_direct_owner *o);
#endif
