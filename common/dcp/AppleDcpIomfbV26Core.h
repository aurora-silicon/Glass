/* SPDX-License-Identifier: MIT */
/* Wire layout derived from the MIT option of the Asahi Linux DCP driver.
 * Copyright 2021 Alyssa Rosenzweig
 * Copyright The Asahi Linux Contributors */
#ifndef ASI_APPLE_DCP_IOMFB_H17G_CORE_H
#define ASI_APPLE_DCP_IOMFB_H17G_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* H17G (M5, T8142 / J813 internal panel) IOMFB swap records: firmware
 * compatibility H17P with the H17G method profile, DCP_FW_VERSION(26, 6, 0)
 * in the Linux driver. This is NOT the H17P wire record (that one moves the
 * surfaces to +0x588) and NOT the 26A428/27.0 v27 record.
 *
 * The codec builds and parses bytes only. It creates no session, owns no
 * mapping, and never decides that a surface may be released. The caller must
 * have adopted the live DCP session (the boot loader leaves DCP running; the
 * ASC is never stopped or restarted) and must map every IOVA it passes.
 *
 * Deliberately absent: set_power_state (A473). On H17G, power state 0 times
 * out and the following power-on is never answered, which freezes the panel
 * until reboot. Display off is asi_dcp_h17g_blank_pack(): a black,
 * surface-free swap that takes the backlight to 0 nits while the pipe keeps
 * running (Linux b6674cb5, tested on J813). See tests/H17G-FAILURE-MODEL.md.
 */
#define ASI_DCP_H17G_SURFACES 4u
#define ASI_DCP_H17G_SURFACE_SIZE 0x22cu
#define ASI_DCP_H17G_SWAP_RECORD_SIZE 0x58au
#define ASI_DCP_H17G_SUBMIT_SIZE 0xe9cu
#define ASI_DCP_H17G_SUBMIT_REPLY_SIZE 0xcu
#define ASI_DCP_H17G_START_SIZE 0x10u
#define ASI_DCP_H17G_START_REPLY_SIZE 0x8u
#define ASI_DCP_H17G_COMPLETE_TAG 590u
#define ASI_DCP_H17G_COMPLETE_SIZE 0x730u
#define ASI_DCP_H17G_BACKGROUND UINT32_C(0x80000000)
#define ASI_DCP_H17G_BLACK UINT32_C(0xff000000)
/* Upper bound for commanded and ceiling nits; J813 publishes 500. */
#define ASI_DCP_H17G_MAX_NITS 10000u

enum asi_dcp_h17g_status {
    ASI_DCP_H17G_OK = 0,
    ASI_DCP_H17G_ERR_ARGUMENT = -290,
    ASI_DCP_H17G_ERR_SIZE = -291,
    ASI_DCP_H17G_ERR_RANGE = -292,
    ASI_DCP_H17G_ERR_WIRE = -293
};

enum asi_dcp_h17g_method {
    ASI_DCP_H17G_SWAP_START,
    ASI_DCP_H17G_SWAP_SUBMIT,
    ASI_DCP_H17G_METHOD_COUNT
};

/* Returns NULL for an unknown method. Tags are display-order ASCII; the
 * dcpep framing codec performs their wire byte reversal. Sizes are the exact
 * in/out record lengths the firmware expects. */
const char *asi_dcp_h17g_method_tag(enum asi_dcp_h17g_method method);
int asi_dcp_h17g_method_sizes(enum asi_dcp_h17g_method method,
                              uint32_t *in_size, uint32_t *out_size);

/* Source tags for RGB surfaces. The internal panel takes P3-D65 (its EDID
 * primaries) so the firmware shows the compositor's values unconverted.
 * Wire values match Linux drivers/gpu/drm/apple/iomfb_plane.h. */
enum asi_dcp_h17g_colorspace {
    ASI_DCP_H17G_COLORSPACE_UNSPECIFIED = 0,
    ASI_DCP_H17G_COLORSPACE_BT601 = 1,
    ASI_DCP_H17G_COLORSPACE_BT709 = 2,
    ASI_DCP_H17G_COLORSPACE_BT2020 = 9,
    ASI_DCP_H17G_COLORSPACE_P3_D65 = 12
};

/* Transfer functions for DCP surface headers (zero = sRGB/SDR default). */
enum asi_dcp_h17g_xfer_func {
    ASI_DCP_H17G_XFER_SRGB = 0,   /* DCP wire 13 (DCP_XFER_FUNC_SDR) */
    ASI_DCP_H17G_XFER_PQ = 1,     /* DCP wire 16 (DCP_XFER_FUNC_PQ / ST 2084) */
    ASI_DCP_H17G_XFER_LINEAR = 2, /* DCP wire 8  (DCP_XFER_FUNC_LINEAR) */
    ASI_DCP_H17G_XFER_BT601 = 3,  /* DCP wire 1  (DCP_XFER_FUNC_BT601) */
    ASI_DCP_H17G_XFER_BT1886 = 4  /* DCP wire 2  (BT.709 and BT.2020 video) */
};

struct asi_dcp_h17g_rect { uint32_t x, y, width, height; };

/* Linear formats Linux presents on H17G (plane.c drm_format_to_dcp). The RGB
 * formats are one plane of four bytes per pixel. The video formats are a luma
 * plane and one interleaved chroma plane at half the width and height, both
 * with the same stride, in one mapping; only firmware 27.x describes them. */
enum asi_dcp_h17g_format {
    /* DRM XRGB8888 / ARGB8888 -> DCP 'ARGB' (BGRA in memory). */
    ASI_DCP_H17G_FORMAT_BGRA8 = 0,
    /* DRM XRGB2101010 / ARGB2101010 -> DCP 'r01l' (L10R): the J813 boot
     * scanout iBoot leaves, X2R10G10B10. */
    ASI_DCP_H17G_FORMAT_L10R = 1,
    /* DRM NV12 -> DCP '420v' / '420f': 8-bit limited / full range. */
    ASI_DCP_H17G_FORMAT_NV12 = 2,
    ASI_DCP_H17G_FORMAT_NV12_FULL = 3,
    /* DRM P010 -> DCP 'x420' / 'xf20': 10-bit limited / full range. */
    ASI_DCP_H17G_FORMAT_P010 = 4,
    ASI_DCP_H17G_FORMAT_P010_FULL = 5,
    ASI_DCP_H17G_FORMAT_COUNT
};

static inline bool asi_dcp_h17g_format_is_video(enum asi_dcp_h17g_format format)
{
    return format >= ASI_DCP_H17G_FORMAT_NV12 &&
           format <= ASI_DCP_H17G_FORMAT_P010_FULL;
}

/* Bytes per pixel of the first plane. */
static inline uint32_t asi_dcp_h17g_format_bytes(enum asi_dcp_h17g_format format)
{
    switch (format) {
    case ASI_DCP_H17G_FORMAT_NV12:
    case ASI_DCP_H17G_FORMAT_NV12_FULL:
        return 1u;
    case ASI_DCP_H17G_FORMAT_P010:
    case ASI_DCP_H17G_FORMAT_P010_FULL:
        return 2u;
    default:
        return 4u;
    }
}

/* DCP takes no layer that shows fewer pixels than this on the screen, and
 * scales a layer up to four times or down to half its size. */
#define ASI_DCP_H17G_LAYER_MIN_PIXELS 32u
#define ASI_DCP_H17G_MAX_UPSCALE 4u
#define ASI_DCP_H17G_MAX_DOWNSCALE 2u

/* Linear surface, BGRA8 unless `format` says otherwise. */
struct asi_dcp_h17g_surface {
    uint32_t width, height;
    /* Bytes per row; a multiple of 64 and at least width * pixel bytes. */
    uint32_t stride;
    /* Size of the already-mapped allocation, including stride padding. */
    uint64_t mapped_size;
    uint64_t iova;
    enum asi_dcp_h17g_colorspace colorspace;
    /* Zero (BGRA8) for every caller written before L10R existed. */
    enum asi_dcp_h17g_format format;
    /* Zero (sRGB/SDR) for every caller written before HDR/PQ existed. */
    enum asi_dcp_h17g_xfer_func xfer_func;
    /* Zero (premultiplied) for primary scanout; 1 for straight-alpha cursor
     * surfaces on firmware 27.2 (v27_h17g_surface_write emits is_premultiplied=0). */
    uint8_t straight_alpha;
    /* Video formats only: where the chroma plane starts, in bytes from iova. */
    uint32_t chroma_offset;
};

struct asi_dcp_h17g_plane {
    bool present;
    struct asi_dcp_h17g_surface surface;
    struct asi_dcp_h17g_rect src, dst;
};

struct asi_dcp_h17g_swap {
    /* From the A406 reply for this swap. */
    uint32_t swap_id;
    /* Low four bits update IOMFB slots, including slots without a plane,
     * which clears them. Bit 31 updates the background. The completed mask
     * always mirrors this on the wire. J813 scans the primary plane out on
     * slot 2 (DT apple,iomfb-surfaces = <0 0 1 0>). */
    uint32_t enabled;
    uint32_t background;
    struct asi_dcp_h17g_plane planes[ASI_DCP_H17G_SURFACES];
    /* Native continuous counter ticks; zero leaves every timestamp zero, as
     * Linux does on H17 without VRR or explicit timestamps. */
    uint64_t timestamp, previous_submit_timestamp;
    bool clear;
    /* A brightness change rides on a present. Nits must be 1..max: Linux
     * sends no update rather than 0 nits on a present; 0 is blank only. */
    bool brightness_update;
    uint32_t brightness_nits;
    uint32_t brightness_max_nits;
    /* Optional EDR headroom in milli-units (0 or 1000 = 1.0x SDR; up to 16000
     * = 16.0x XDR on J516c mini-LED). Panel peak ceiling (e.g. 1600 nits)
     * applies when edr_headroom_x1000 > 1000; 0 falls back to brightness_max_nits. */
    uint32_t edr_headroom_x1000;
    uint32_t edr_peak_nits;
};

struct asi_dcp_h17g_submit_reply {
    bool out_value;
    uint32_t out_u32;
    uint32_t firmware_status;
};

struct asi_dcp_h17g_completion {
    uint32_t swap_id;
    /* An observation, never permission to release a mapping. The lifetime
     * core must match the exact outstanding swap and session. */
};

/* Input structs and output buffers must not overlap. All validation precedes
 * output writes; errors leave the destination unchanged. Records are
 * marshalled byte by byte, so output buffers may be unaligned. */
int asi_dcp_h17g_start_pack(void *out, size_t size);
int asi_dcp_h17g_start_reply(const void *data, size_t size,
                             uint32_t *swap_id, uint32_t *firmware_status);
int asi_dcp_h17g_swap_pack(void *out, size_t size,
                           const struct asi_dcp_h17g_swap *swap);
/* The H17G display-off record: Linux iomfb_blank_h17p() exactly. */
int asi_dcp_h17g_blank_pack(void *out, size_t size, uint32_t swap_id,
                            uint32_t max_nits);
int asi_dcp_h17g_submit_reply_parse(const void *data, size_t size,
                                    struct asi_dcp_h17g_submit_reply *reply);
int asi_dcp_h17g_completion_parse(unsigned int tag, const void *data,
                                  size_t size,
                                  struct asi_dcp_h17g_completion *completion);
/* Exact IEEE 754 binary64 of an integer nit value, without FP. */
uint64_t asi_dcp_h17g_nits_binary64(uint32_t nits);

#endif
