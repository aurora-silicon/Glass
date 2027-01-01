/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_PRESENT_CORE_H
#define ASI_APPLE_DISPLAY_PRESENT_CORE_H

/*
 * Display-only present core, host-testable seam: the pure-memory engine
 * behind DxgkDdiPresentDisplayOnly, DxgkDdiSystemDisplayWrite, and source
 * blanking.
 *
 * WDDM 1.2 display-only presentation hands the KMD a CPU-visible source
 * buffer plus dirty rectangles (and optional move rectangles); the KMD
 * copies them into the scanout framebuffer.  On J414s the scanout is the
 * inherited linear BGRA32 3024x1964 stride-12096 buffer that DISP0 scans
 * continuously through m1n1's DART setup (see AppleDisplayModeCore.h for
 * provenance), so a plain CPU copy is immediately visible -- the same
 * mechanism BasicDisplay uses today.
 *
 * Everything here is fail-closed: rectangles are clipped to both surfaces,
 * inconsistent surface descriptors are rejected before any byte moves, and
 * overlapping move-rects pick a safe copy direction.  Pure C11, no
 * WDK/UEFI/MMIO dependency, no dynamic allocation.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleDisplayModeCore.h" /* status codes, fb validation */

/* A CPU-visible 32-bpp surface. `stride` is in bytes.  The buffer must be
 * at least stride * height bytes; the last row may be short only by the
 * stride-vs-width slack (validated). */
struct asi_disp_surface {
    uint8_t *base;
    uint32_t width;   /* pixels */
    uint32_t height;  /* rows */
    uint32_t stride;  /* bytes per row, >= width * 4, multiple of 4 */
};

/* Inclusive-exclusive rectangle in pixels, Windows RECT convention. */
struct asi_disp_prect {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
};

/* A move: copy the rectangle `dst` within a single surface from the same-
 * size rectangle whose top-left is `src_x`/`src_y` (D3DKMT_MOVE_RECT
 * shape). */
struct asi_disp_move {
    int32_t src_x;
    int32_t src_y;
    struct asi_disp_prect dst;
};

/* WDDM present-path rotations, kept independent of the WDK so the memory
 * engine can be tested on the host. Values are intentionally not tied to
 * D3DKMDT_VIDPN_PRESENT_PATH_ROTATION's numeric representation. */
enum asi_disp_rotation {
    ASI_DISP_ROTATE_IDENTITY = 0,
    ASI_DISP_ROTATE_90,
    ASI_DISP_ROTATE_180,
    ASI_DISP_ROTATE_270,
};

/* Validate a surface descriptor (NULL base / zero extent / stride rules
 * from asi_disp_fb_validate). */
int asi_disp_surface_validate(const struct asi_disp_surface *s);

/*
 * Copy `count` dirty rectangles from `src` to `dst`.  Rectangles are in
 * the shared pixel space (same coordinates on both surfaces, as WDDM
 * display-only presents guarantee for the primary); each is clipped to
 * both surfaces and empty results are skipped.  Returns ASI_DISP_OK even
 * if everything clipped away; ASI_DISP_ERR_ARGUMENT for NULL surfaces or
 * (rects == NULL && count > 0); ASI_DISP_ERR_RANGE for invalid
 * surfaces.  No partial-failure state: descriptors are validated before
 * the first byte is copied.
 */
int asi_disp_present_copy_rects(const struct asi_disp_surface *dst,
                                  const struct asi_disp_surface *src,
                                  const struct asi_disp_prect *rects,
                                  uint32_t count);

/* Copy rectangles expressed in the logical source coordinate space while
 * rotating into the physical framebuffer. For 90/270, src must be
 * dst->height by dst->width; for identity/180 it must match dst. The mapping
 * matches Microsoft's KMDOD convention: ROTATE_90 maps logical (x,y) to
 * physical (y, dst->height - 1 - x). */
int asi_disp_present_copy_rects_rotated(
    const struct asi_disp_surface *dst,
    const struct asi_disp_surface *src,
    const struct asi_disp_prect *rects, uint32_t count,
    enum asi_disp_rotation rotation);

/*
 * Apply `count` move rectangles within `surf` (screen-to-screen scrolls).
 * Each move's source and destination are clipped identically so the copy
 * stays in bounds; overlap is handled by choosing row order (and memmove
 * within rows), so a move over its own source is safe.
 */
int asi_disp_present_move_rects(const struct asi_disp_surface *surf,
                                  const struct asi_disp_move *moves,
                                  uint32_t count);

/* Apply logical move rectangles to a physically rotated framebuffer. */
int asi_disp_present_move_rects_rotated(
    const struct asi_disp_surface *surf,
    const struct asi_disp_move *moves, uint32_t count,
    enum asi_disp_rotation rotation);

/* Copy a standalone block (SystemDisplayWrite shape) at a logical desktop
 * position into the physical framebuffer, with clipping and rotation. */
int asi_disp_present_copy_block_rotated(
    const struct asi_disp_surface *dst,
    const struct asi_disp_surface *src_block,
    uint32_t logical_x, uint32_t logical_y,
    enum asi_disp_rotation rotation);

/*
 * Fill a rectangle with a 32-bit pixel value (bytes written verbatim in
 * little-endian order -- for BGRA32 pass 0xAARRGGBB).  Used for source
 * blanking (SetVidPnSourceVisibility FALSE) and the bugcheck
 * SystemDisplay background.  Clips to the surface.
 */
int asi_disp_present_fill(const struct asi_disp_surface *surf,
                            const struct asi_disp_prect *rect, uint32_t pixel);

#endif
