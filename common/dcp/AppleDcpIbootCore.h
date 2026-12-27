/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DCP_IBOOT_H
#define ASI_APPLE_DCP_IBOOT_H

/*
 * Apple DCP "iboot" swap interface, host-testable seam: the path to a boot
 * framebuffer (power on, wait for a display, pick a mode, hand DCP a
 * surface).
 *
 * Ported from the MIT-licensed m1n1 driver (m1n1/src/dcp_iboot.c,
 * dcp_iboot.h) and pinned against common/dcp/README.md SS3 (dcp_iboot
 * swap interface) and SS5.4 (worked test vectors). This is EPIC endpoint
 * 0x23's "disp0-service": every op is one afk_epic_command with EPIC
 * sub-type 0xc0 (dcp_iboot.c:174) carrying a 16-byte { op, len, unk1, unk2 }
 * request header (struct txcmd, dcp_iboot.c:17-23) and, for replies, an
 * 8-byte { op, len } header (struct rxcmd, dcp_iboot.c:25-29) in front of an
 * op-specific payload.
 *
 * This module models ONLY the op+len/payload byte encoding (pure field
 * packing, no MMIO/UEFI/WDK dependency, no dynamic allocation). It
 * deliberately does NOT depend on src/apple-afk-core -- the AFK/EPIC ring
 * transport this rides on is a separate, already-seamed module; this seam
 * only produces/consumes the bytes that would go in an AFK command's OOL tx
 * buffer (what afk_epic_command's `data`/`data_len` args point at,
 * dcp_iboot.c:174-175) and reads the bytes that would come back in the OOL
 * rx buffer. Wire values are marshaled as explicit bytes (see
 * put_u32le/put_u64le in apple_dcp_iboot.c) so output does not depend on
 * host endianness or compiler struct-layout ABI, matching apple-afk-core's
 * approach.
 *
 * DCP's on-wire ABI is FIRMWARE-VERSION-GATED. The one gate m1n1's C code
 * pins is SWAP_SET_LAYER's payload growing 208 -> 216 bytes at V13_3
 * (dcp_iboot.c:92-101, 282-289); dptx-port support requires exactly V13_5
 * (dcp.c:151-155); Sequoia (V15_0B1+) needs a panel power-cycle workaround
 * (display.c:654-659). This module takes that one known gate as an explicit
 * boolean parameter (`fw_v13_3_plus`) rather than guessing a version number.
 * T6050's macOS-26-era DCP firmware is NEWER than anything m1n1's C tables
 * cover -- whether opcodes 1..18 are still exactly this set, whether
 * SWAP_SET_LAYER has grown a THIRD layout, and whether any other op's
 * payload has shifted are all UNKNOWN pending a live capture. This module
 * does not invent T6050 layouts; see README.md "Left uncovered / UNKNOWN".
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- Endpoint / transport constants (dcp_iboot.c:11-15) ---- */

#define ASI_DCP_IB_ENDPOINT 0x23u  /* EPIC application endpoint, "disp0-service" (dcp_iboot.c:11, 107) */
#define ASI_DCP_IB_SUBTYPE  0xc0u  /* EPIC sub-type for every iboot command (dcp_iboot.c:174) */
#define ASI_DCP_IB_TXBUF_LEN 0x4000u /* OOL tx buffer size (dcp_iboot.c:14) */
#define ASI_DCP_IB_RXBUF_LEN 0x4000u /* OOL rx buffer size (dcp_iboot.c:15) */

/* ---- Request/reply header sizes (struct txcmd/rxcmd, dcp_iboot.c:17-29) ---- */

#define ASI_DCP_IB_TXHDR_SIZE 16u /* op u32, len u32, unk1 u32, unk2 u32 */
#define ASI_DCP_IB_RXHDR_SIZE 8u  /* op u32, len u32; payload follows at offset 8 */

/* ---- Wire body sizes (dcp_iboot.h structs) ---- */

#define ASI_DCP_PLANE_SIZE 44u        /* dcp_plane_t, dcp_iboot.h:71-79 */
#define ASI_DCP_LAYER_SIZE 164u       /* dcp_layer_t, dcp_iboot.h:81-92 */
#define ASI_DCP_RECT_SIZE 16u         /* dcp_rect_t, dcp_iboot.h:94-96 */
#define ASI_DCP_TIMING_MODE_SIZE 24u  /* dcp_timing_mode_t, dcp_iboot.h:54-60 */
#define ASI_DCP_COLOR_MODE_SIZE 24u   /* dcp_color_mode_t, dcp_iboot.h:62-69 */

/* SWAP_SET_LAYER payload (struct swap_set_layer_cmd[_v13_3]), the firmware
 * version gate (dcp_iboot.c:83-101, 282-289). */
#define ASI_DCP_SWAP_LAYER_CMD_SIZE       208u /* fw < V13_3 (dcp_iboot.c:83-90) */
#define ASI_DCP_SWAP_LAYER_CMD_V13_3_SIZE 216u /* fw >= V13_3 (dcp_iboot.c:92-101) */

/* Reply payload sizes for the ops that return one (dcp_iboot.c:60-81). */
#define ASI_DCP_GET_HPD_RESP_SIZE 12u     /* struct get_hpd_resp, dcp_iboot.c:60-65 */
#define ASI_DCP_SWAP_START_RESP_SIZE 20u  /* struct swap_start_resp, dcp_iboot.c:77-81 */
/* GET_TIMING_MODES / GET_COLOR_MODES replies: u32 count then count entries
 * (struct get_tmode_resp / get_cmode_resp, dcp_iboot.c:67-75). */
#define ASI_DCP_MODES_RESP_HDR_SIZE 4u

/* ---- Full request message sizes (ASI_DCP_IB_TXHDR_SIZE + body) ---- */

/* GET_HPD / GET_TIMING_MODES / GET_COLOR_MODES / SWAP_BEGIN: no payload. */
#define ASI_DCP_IB_HDR_ONLY_MSG_SIZE ASI_DCP_IB_TXHDR_SIZE /* 16 */

#define ASI_DCP_IB_SET_SURFACE_MSG_SIZE \
    (ASI_DCP_IB_TXHDR_SIZE + ASI_DCP_LAYER_SIZE) /* 16+164 = 180 = 0xB4 */

/* SET_POWER's `len` counts only 1 payload byte even though the host writes a
 * full u32 (dcp_iboot.c:186-192: `u32 *pwr = payload; *pwr = power;` but
 * `dcp_ib_cmd(iboot, IBOOT_SET_POWER, 1)` passes in_size=1, and
 * afk_epic_command's txlen is `sizeof(struct txcmd) + in_size` = 17 -- only
 * the first byte of the u32 actually goes over the wire). Reproduced
 * verbatim, not "fixed" (dcp-display-contract.md SS6 point 5). */
#define ASI_DCP_IB_SET_POWER_MSG_SIZE (ASI_DCP_IB_TXHDR_SIZE + 1u) /* 17 = 0x11 */

#define ASI_DCP_IB_SET_MODE_MSG_SIZE \
    (ASI_DCP_IB_TXHDR_SIZE + ASI_DCP_TIMING_MODE_SIZE + ASI_DCP_COLOR_MODE_SIZE) /* 16+48 = 64 */

#define ASI_DCP_IB_SWAP_END_MSG_SIZE (ASI_DCP_IB_TXHDR_SIZE + 12u) /* 16+12 = 28 = 0x1C, dcp_iboot.c:291-295 */

#define ASI_DCP_IB_SWAP_SET_LAYER_MSG_SIZE \
    (ASI_DCP_IB_TXHDR_SIZE + ASI_DCP_SWAP_LAYER_CMD_SIZE) /* 16+208 = 224 */
#define ASI_DCP_IB_SWAP_SET_LAYER_V13_3_MSG_SIZE \
    (ASI_DCP_IB_TXHDR_SIZE + ASI_DCP_SWAP_LAYER_CMD_V13_3_SIZE) /* 16+216 = 232 */

/* ---- Opcodes (enum IBootCmd, dcp_iboot.c:48-58) ---- */

enum asi_dcp_ib_op {
    ASI_DCP_IB_OP_SET_SURFACE = 1,
    ASI_DCP_IB_OP_SET_POWER = 2,
    ASI_DCP_IB_OP_GET_HPD = 3,
    ASI_DCP_IB_OP_GET_TIMING_MODES = 4,
    ASI_DCP_IB_OP_GET_COLOR_MODES = 5,
    ASI_DCP_IB_OP_SET_MODE = 6,
    ASI_DCP_IB_OP_SWAP_BEGIN = 15,
    ASI_DCP_IB_OP_SWAP_SET_LAYER = 16,
    ASI_DCP_IB_OP_SWAP_END = 18,
};

/* ---- Surface / mode enums (dcp_iboot.h:10-52) ---- */

enum asi_dcp_eotf {
    ASI_DCP_EOTF_GAMMA_SDR = 1,
    ASI_DCP_EOTF_GAMMA_HDR = 2,
};

enum asi_dcp_encoding {
    ASI_DCP_ENC_RGB = 1,
    ASI_DCP_ENC_YCBCR_444 = 3,
    ASI_DCP_ENC_YCBCR_422 = 4,
    ASI_DCP_ENC_YCBCR_420 = 5,
};

enum asi_dcp_colorimetry {
    ASI_DCP_CLR_BT601_709 = 1,
    ASI_DCP_CLR_BT2020 = 2,
    ASI_DCP_CLR_DCIP3 = 3,
};

enum asi_dcp_surface_fmt {
    ASI_DCP_FMT_BGRA = 1,
    ASI_DCP_FMT_RGBA = 3,
    ASI_DCP_FMT_W18P = 4,
    ASI_DCP_FMT_444V = 6,
    ASI_DCP_FMT_422V = 7,
    ASI_DCP_FMT_420V = 8,
    ASI_DCP_FMT_W30R = 9,  /* x2r10g10b10, m1n1's boot fb format (display.c:378) */
    ASI_DCP_FMT_W40A = 10,
};

enum asi_dcp_transform {
    ASI_DCP_XFRM_NONE = 0,
    ASI_DCP_XFRM_XFLIP = 1,
    ASI_DCP_XFRM_YFLIP = 2,
    ASI_DCP_XFRM_ROT_90 = 3,
    ASI_DCP_XFRM_ROT_180 = 4,
    ASI_DCP_XFRM_ROT_270 = 5,
};

enum asi_dcp_addr_format {
    ASI_DCP_ADDR_PLANAR = 1,
    ASI_DCP_ADDR_TILED = 2,
    ASI_DCP_ADDR_AGX = 3,
};

/* ---- Status codes ---- */

enum asi_dcp_status {
    ASI_DCP_OK = 0,
    ASI_DCP_ERR_ARGUMENT = -1, /* NULL pointer where a value was required */
    ASI_DCP_ERR_RANGE = -2,    /* output/input buffer too small, or index out of bounds */
};

/*
 * PACKED wire structs below exist so their sizeof()/offsetof() can be
 * _Static_assert'd against dcp_iboot.{c,h}'s layouts at compile time
 * (mirrors apple_afk.h's approach). The pack/parse functions in
 * apple_dcp_iboot.c still marshal explicit little-endian bytes at these
 * offsets rather than relying on memcpy of these structs.
 *
 * PACKING PORTABILITY -- read before moving any struct across this line.
 *
 * Every struct from here down to the matching ASI_DCP_PACK_POP marker is a
 * dcp_iboot wire-ABI layout and must be byte-exact. GCC/Clang express that
 * with `__attribute__((packed))`; MSVC's cl.exe cannot parse that syntax at
 * all (the identical incompatibility once blocked the entire `gpu/agxkmd`
 * Windows kernel driver build -- see src/agx-initdata-core/agx_initdata.h for
 * that precedent and the fix this mirrors), which matters here because a
 * Windows DCP display driver built with cl.exe would include this header.
 *
 * So: the attribute becomes ASI_DCP_PACKED (empty under MSVC), and MSVC
 * instead gets a `#pragma pack(push, 1)` region covering the same structs.
 *
 * WHY A REGION AND NOT (JUST) THE WHOLE FILE, EXPLICITLY: unlike
 * src/agx-initdata-core/agx_initdata.h (which has two deliberately-unpacked
 * structs it must keep outside its pragma region), this file has NONE --
 * checked with `grep -n "^struct \|ASI_DCP_PACKED\|^};"
 * apple_dcp_iboot.h`: every one of the eleven `struct asi_dcp_*`
 * definitions in this file (asi_dcp_ib_txhdr through
 * asi_dcp_swap_layer_cmd_v13_3) closes with `ASI_DCP_PACKED`, and no
 * struct anywhere in the file lacks it. A whole-file pragma would therefore
 * be safe here. This still scopes the region to start at the first packed
 * struct and end at the last (rather than wrapping the whole file, e.g. the
 * enums/macros above), matching this tree's established pattern and keeping
 * the region's boundary self-evident from the markers rather than from
 * "nothing above/below happens to be a struct".
 *
 * This is verified, not asserted: every struct in the region carries a
 * `_Static_assert(sizeof(...) == N)` plus per-field `offsetof` checks below,
 * so if MSVC's packing ever disagreed with the GCC/Clang layout the build
 * would fail rather than emit a driver with silently wrong DCP wire structs.
 */
#if defined(_MSC_VER)
#  define ASI_DCP_PACKED
#  pragma pack(push, 1)
#else
#  define ASI_DCP_PACKED __attribute__((packed))
#endif

/* struct txcmd, dcp_iboot.c:17-23. */
struct asi_dcp_ib_txhdr {
    uint32_t op;
    uint32_t len;
    uint32_t unk1;
    uint32_t unk2;
} ASI_DCP_PACKED;

_Static_assert(sizeof(struct asi_dcp_ib_txhdr) == ASI_DCP_IB_TXHDR_SIZE,
               "txcmd header size 16 (dcp_iboot.c:17-23)");
_Static_assert(offsetof(struct asi_dcp_ib_txhdr, op) == 0, "txhdr.op offset");
_Static_assert(offsetof(struct asi_dcp_ib_txhdr, len) == 4, "txhdr.len offset");
_Static_assert(offsetof(struct asi_dcp_ib_txhdr, unk1) == 8, "txhdr.unk1 offset");
_Static_assert(offsetof(struct asi_dcp_ib_txhdr, unk2) == 12, "txhdr.unk2 offset");

/* struct rxcmd, dcp_iboot.c:25-29 (payload[] flexible array starts at 8). */
struct asi_dcp_ib_rxhdr {
    uint32_t op;
    uint32_t len;
} ASI_DCP_PACKED;

_Static_assert(sizeof(struct asi_dcp_ib_rxhdr) == ASI_DCP_IB_RXHDR_SIZE,
               "rxcmd header size 8 (dcp_iboot.c:25-29)");
_Static_assert(offsetof(struct asi_dcp_ib_rxhdr, op) == 0, "rxhdr.op offset");
_Static_assert(offsetof(struct asi_dcp_ib_rxhdr, len) == 4, "rxhdr.len offset");

/* struct dcp_plane_t, dcp_iboot.h:71-79. */
struct asi_dcp_plane {
    uint32_t unk1;
    uint64_t addr;       /* DVA, valid in both dart-dcp and dart-disp0 */
    uint32_t tile_size;  /* 0 for linear */
    uint32_t stride;     /* bytes per row */
    uint32_t unk2[4];
    uint32_t addr_format; /* enum asi_dcp_addr_format */
    uint32_t unk3;
} ASI_DCP_PACKED;

_Static_assert(sizeof(struct asi_dcp_plane) == ASI_DCP_PLANE_SIZE,
               "dcp_plane_t size 44 (dcp_iboot.h:71-79)");
_Static_assert(offsetof(struct asi_dcp_plane, unk1) == 0, "plane.unk1 offset");
_Static_assert(offsetof(struct asi_dcp_plane, addr) == 4, "plane.addr offset");
_Static_assert(offsetof(struct asi_dcp_plane, tile_size) == 12, "plane.tile_size offset");
_Static_assert(offsetof(struct asi_dcp_plane, stride) == 16, "plane.stride offset");
_Static_assert(offsetof(struct asi_dcp_plane, unk2) == 20, "plane.unk2 offset");
_Static_assert(offsetof(struct asi_dcp_plane, addr_format) == 36, "plane.addr_format offset");
_Static_assert(offsetof(struct asi_dcp_plane, unk3) == 40, "plane.unk3 offset");

/* struct dcp_layer_t, dcp_iboot.h:81-92. */
struct asi_dcp_layer {
    struct asi_dcp_plane planes[3];
    uint32_t unk;
    uint32_t plane_cnt;
    uint32_t width;
    uint32_t height;
    uint32_t surface_fmt; /* enum asi_dcp_surface_fmt */
    uint32_t colorspace;
    uint32_t eotf;        /* enum asi_dcp_eotf */
    uint8_t transform;    /* enum asi_dcp_transform */
    uint8_t padding[3];
} ASI_DCP_PACKED;

_Static_assert(sizeof(struct asi_dcp_layer) == ASI_DCP_LAYER_SIZE,
               "dcp_layer_t size 164 (dcp_iboot.h:81-92)");
_Static_assert(offsetof(struct asi_dcp_layer, planes) == 0, "layer.planes offset");
_Static_assert(offsetof(struct asi_dcp_layer, unk) == 132, "layer.unk offset");
_Static_assert(offsetof(struct asi_dcp_layer, plane_cnt) == 136, "layer.plane_cnt offset");
_Static_assert(offsetof(struct asi_dcp_layer, width) == 140, "layer.width offset");
_Static_assert(offsetof(struct asi_dcp_layer, height) == 144, "layer.height offset");
_Static_assert(offsetof(struct asi_dcp_layer, surface_fmt) == 148, "layer.surface_fmt offset");
_Static_assert(offsetof(struct asi_dcp_layer, colorspace) == 152, "layer.colorspace offset");
_Static_assert(offsetof(struct asi_dcp_layer, eotf) == 156, "layer.eotf offset");
_Static_assert(offsetof(struct asi_dcp_layer, transform) == 160, "layer.transform offset");
_Static_assert(offsetof(struct asi_dcp_layer, padding) == 161, "layer.padding offset");

/* struct dcp_rect_t, dcp_iboot.h:94-96. */
struct asi_dcp_rect {
    uint32_t w;
    uint32_t h;
    uint32_t x;
    uint32_t y;
} ASI_DCP_PACKED;

_Static_assert(sizeof(struct asi_dcp_rect) == ASI_DCP_RECT_SIZE, "dcp_rect_t size 16 (dcp_iboot.h:94-96)");
_Static_assert(offsetof(struct asi_dcp_rect, w) == 0, "rect.w offset");
_Static_assert(offsetof(struct asi_dcp_rect, h) == 4, "rect.h offset");
_Static_assert(offsetof(struct asi_dcp_rect, x) == 8, "rect.x offset");
_Static_assert(offsetof(struct asi_dcp_rect, y) == 12, "rect.y offset");

/* struct dcp_timing_mode_t, dcp_iboot.h:54-60. fps is 16.16 fixed point
 * (display.c:133, 345-352); this module treats it as an opaque u32. */
struct asi_dcp_timing_mode {
    uint32_t valid;
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint8_t pad[8];
} ASI_DCP_PACKED;

_Static_assert(sizeof(struct asi_dcp_timing_mode) == ASI_DCP_TIMING_MODE_SIZE,
               "dcp_timing_mode_t size 24 (dcp_iboot.h:54-60)");
_Static_assert(offsetof(struct asi_dcp_timing_mode, valid) == 0, "tmode.valid offset");
_Static_assert(offsetof(struct asi_dcp_timing_mode, width) == 4, "tmode.width offset");
_Static_assert(offsetof(struct asi_dcp_timing_mode, height) == 8, "tmode.height offset");
_Static_assert(offsetof(struct asi_dcp_timing_mode, fps) == 12, "tmode.fps offset");
_Static_assert(offsetof(struct asi_dcp_timing_mode, pad) == 16, "tmode.pad offset");

/* struct dcp_color_mode_t, dcp_iboot.h:62-69. */
struct asi_dcp_color_mode {
    uint32_t valid;
    uint32_t colorimetry; /* enum asi_dcp_colorimetry */
    uint32_t eotf;         /* enum asi_dcp_eotf */
    uint32_t encoding;     /* enum asi_dcp_encoding */
    uint32_t bpp;
    uint8_t pad[4];
} ASI_DCP_PACKED;

_Static_assert(sizeof(struct asi_dcp_color_mode) == ASI_DCP_COLOR_MODE_SIZE,
               "dcp_color_mode_t size 24 (dcp_iboot.h:62-69)");
_Static_assert(offsetof(struct asi_dcp_color_mode, valid) == 0, "cmode.valid offset");
_Static_assert(offsetof(struct asi_dcp_color_mode, colorimetry) == 4, "cmode.colorimetry offset");
_Static_assert(offsetof(struct asi_dcp_color_mode, eotf) == 8, "cmode.eotf offset");
_Static_assert(offsetof(struct asi_dcp_color_mode, encoding) == 12, "cmode.encoding offset");
_Static_assert(offsetof(struct asi_dcp_color_mode, bpp) == 16, "cmode.bpp offset");
_Static_assert(offsetof(struct asi_dcp_color_mode, pad) == 20, "cmode.pad offset");

/* struct get_hpd_resp, dcp_iboot.c:60-65. */
struct asi_dcp_get_hpd_resp {
    uint8_t hpd;
    uint8_t pad[3];
    uint32_t timing_cnt;
    uint32_t color_cnt;
} ASI_DCP_PACKED;

_Static_assert(sizeof(struct asi_dcp_get_hpd_resp) == ASI_DCP_GET_HPD_RESP_SIZE,
               "get_hpd_resp size 12 (dcp_iboot.c:60-65)");
_Static_assert(offsetof(struct asi_dcp_get_hpd_resp, hpd) == 0, "hpd_resp.hpd offset");
_Static_assert(offsetof(struct asi_dcp_get_hpd_resp, pad) == 1, "hpd_resp.pad offset");
_Static_assert(offsetof(struct asi_dcp_get_hpd_resp, timing_cnt) == 4, "hpd_resp.timing_cnt offset");
_Static_assert(offsetof(struct asi_dcp_get_hpd_resp, color_cnt) == 8, "hpd_resp.color_cnt offset");

/* struct swap_start_resp, dcp_iboot.c:77-81. */
struct asi_dcp_swap_start_resp {
    uint32_t unk1;
    uint32_t unk2;
    uint32_t unk3;
    uint32_t swap_id;
    uint32_t unk4;
} ASI_DCP_PACKED;

_Static_assert(sizeof(struct asi_dcp_swap_start_resp) == ASI_DCP_SWAP_START_RESP_SIZE,
               "swap_start_resp size 20 (dcp_iboot.c:77-81)");
_Static_assert(offsetof(struct asi_dcp_swap_start_resp, unk1) == 0, "swap_start.unk1 offset");
_Static_assert(offsetof(struct asi_dcp_swap_start_resp, unk2) == 4, "swap_start.unk2 offset");
_Static_assert(offsetof(struct asi_dcp_swap_start_resp, unk3) == 8, "swap_start.unk3 offset");
_Static_assert(offsetof(struct asi_dcp_swap_start_resp, swap_id) == 12, "swap_start.swap_id offset");
_Static_assert(offsetof(struct asi_dcp_swap_start_resp, unk4) == 16, "swap_start.unk4 offset");

/* struct swap_set_layer_cmd, fw < V13_3 (dcp_iboot.c:83-90). */
struct asi_dcp_swap_layer_cmd {
    uint32_t unk;
    uint32_t layer_id;
    struct asi_dcp_layer layer;
    struct asi_dcp_rect src;
    struct asi_dcp_rect dst;
    uint32_t unk2;
} ASI_DCP_PACKED;

_Static_assert(sizeof(struct asi_dcp_swap_layer_cmd) == ASI_DCP_SWAP_LAYER_CMD_SIZE,
               "swap_set_layer_cmd size 208 (dcp_iboot.c:83-90)");
_Static_assert(offsetof(struct asi_dcp_swap_layer_cmd, unk) == 0, "swap_cmd.unk offset");
_Static_assert(offsetof(struct asi_dcp_swap_layer_cmd, layer_id) == 4, "swap_cmd.layer_id offset");
_Static_assert(offsetof(struct asi_dcp_swap_layer_cmd, layer) == 8, "swap_cmd.layer offset");
_Static_assert(offsetof(struct asi_dcp_swap_layer_cmd, src) == 172, "swap_cmd.src offset");
_Static_assert(offsetof(struct asi_dcp_swap_layer_cmd, dst) == 188, "swap_cmd.dst offset");
_Static_assert(offsetof(struct asi_dcp_swap_layer_cmd, unk2) == 204, "swap_cmd.unk2 offset");

/* struct swap_set_layer_cmd_v13_3, fw >= V13_3 (dcp_iboot.c:92-101): inserts
 * unk3/unk4 after the layer, shifting src/dst/unk2 by 8 bytes. */
struct asi_dcp_swap_layer_cmd_v13_3 {
    uint32_t unk;
    uint32_t layer_id;
    struct asi_dcp_layer layer;
    uint32_t unk3; /* "possibly part of layer", dcp_iboot.c:96 */
    uint32_t unk4; /* "possibly part of layer", dcp_iboot.c:97 */
    struct asi_dcp_rect src;
    struct asi_dcp_rect dst;
    uint32_t unk2;
} ASI_DCP_PACKED;

_Static_assert(sizeof(struct asi_dcp_swap_layer_cmd_v13_3) == ASI_DCP_SWAP_LAYER_CMD_V13_3_SIZE,
               "swap_set_layer_cmd_v13_3 size 216 (dcp_iboot.c:92-101)");
_Static_assert(offsetof(struct asi_dcp_swap_layer_cmd_v13_3, unk) == 0, "swap_cmd_v13_3.unk offset");
_Static_assert(offsetof(struct asi_dcp_swap_layer_cmd_v13_3, layer_id) == 4, "swap_cmd_v13_3.layer_id offset");
_Static_assert(offsetof(struct asi_dcp_swap_layer_cmd_v13_3, layer) == 8, "swap_cmd_v13_3.layer offset");
_Static_assert(offsetof(struct asi_dcp_swap_layer_cmd_v13_3, unk3) == 172, "swap_cmd_v13_3.unk3 offset");
_Static_assert(offsetof(struct asi_dcp_swap_layer_cmd_v13_3, unk4) == 176, "swap_cmd_v13_3.unk4 offset");
_Static_assert(offsetof(struct asi_dcp_swap_layer_cmd_v13_3, src) == 180, "swap_cmd_v13_3.src offset");
_Static_assert(offsetof(struct asi_dcp_swap_layer_cmd_v13_3, dst) == 196, "swap_cmd_v13_3.dst offset");
_Static_assert(offsetof(struct asi_dcp_swap_layer_cmd_v13_3, unk2) == 212, "swap_cmd_v13_3.unk2 offset");

/* ASI_DCP_PACK_POP -- end of the byte-exact dcp_iboot wire-ABI region
 * opened above. As documented there, no struct in this file needs to stay
 * outside this region, but the marker is kept for consistency with the rest
 * of this tree and so a future addition above this line is obviously inside
 * the pragma scope. */
#if defined(_MSC_VER)
#  pragma pack(pop)
#endif

/* ---- Request header pack / reply header parse ---- */

/* Pack the 16-byte txcmd header (op, len=ASI_DCP_IB_TXHDR_SIZE+body_len,
 * unk1=0, unk2=0). Always succeeds; returns ASI_DCP_IB_TXHDR_SIZE. If out
 * is NULL, only computes the size (writes nothing). */
size_t asi_dcp_ib_txhdr_pack(uint32_t op, uint32_t len, uint8_t out[ASI_DCP_IB_TXHDR_SIZE]);

/* Parse the 8-byte rxcmd header. Rejects a buffer shorter than
 * ASI_DCP_IB_RXHDR_SIZE. Payload (if any) starts at
 * in + ASI_DCP_IB_RXHDR_SIZE. */
int asi_dcp_ib_rxhdr_parse(const uint8_t *in, size_t in_len, uint32_t *op, uint32_t *len);

/*
 * Build a full request message: 16-byte txcmd header (op, len = 16+body_len)
 * followed by `body_len` bytes copied from `body`. Mirrors dcp_ib_cmd's
 * header/payload assembly (dcp_iboot.c:166-176), including its bounds check
 * against the 0x4000-byte tx buffer (dcp_iboot.c:169). Rejects
 * (ASI_DCP_ERR_RANGE) a body that would not fit ASI_DCP_IB_TXBUF_LEN, or
 * an out buffer smaller than the total message; rejects
 * (ASI_DCP_ERR_ARGUMENT) NULL out/out_len, or NULL body with body_len > 0.
 * `body` may be NULL when body_len == 0.
 */
int asi_dcp_ib_msg_pack(uint32_t op, const uint8_t *body, size_t body_len, uint8_t *out,
                          size_t out_cap, size_t *out_len);

/* ---- Body packers (op-agnostic, reusable) ---- */

/* Pack a single-plane dcp_layer_t (plane_cnt=1, planes[1]/[2] zeroed) --
 * the shape m1n1's boot framebuffer path always uses (display.c:372-385).
 * Always succeeds; returns ASI_DCP_LAYER_SIZE. If out is NULL, only
 * computes the size. */
size_t asi_dcp_layer_pack(uint64_t addr, uint32_t stride, uint32_t addr_format, uint32_t width,
                            uint32_t height, uint32_t surface_fmt, uint32_t colorspace,
                            uint32_t eotf, uint8_t transform, uint8_t out[ASI_DCP_LAYER_SIZE]);

/* Pack a dcp_rect_t {w,h,x,y}. Always succeeds; returns ASI_DCP_RECT_SIZE. */
size_t asi_dcp_rect_pack(uint32_t w, uint32_t h, uint32_t x, uint32_t y,
                           uint8_t out[ASI_DCP_RECT_SIZE]);

/* Pack a dcp_timing_mode_t {valid,width,height,fps,pad[8]=0}; fps is the
 * caller's already-encoded 16.16 fixed-point value (display.c:133, 345-352
 * -- the Hz<->fixed-point conversion itself is display-policy, out of scope
 * here). Always succeeds; returns ASI_DCP_TIMING_MODE_SIZE. */
size_t asi_dcp_timing_mode_pack(uint32_t valid, uint32_t width, uint32_t height, uint32_t fps,
                                  uint8_t out[ASI_DCP_TIMING_MODE_SIZE]);

/* Pack a dcp_color_mode_t {valid,colorimetry,eotf,encoding,bpp,pad[4]=0}.
 * Always succeeds; returns ASI_DCP_COLOR_MODE_SIZE. */
size_t asi_dcp_color_mode_pack(uint32_t valid, uint32_t colorimetry, uint32_t eotf,
                                 uint32_t encoding, uint32_t bpp,
                                 uint8_t out[ASI_DCP_COLOR_MODE_SIZE]);

/*
 * Pack the firmware-gated SWAP_SET_LAYER body (swap_set_layer_cmd[_v13_3]):
 * unk=0, layer_id, layer, [v13_3: unk3=0, unk4=0], src, dst, unk2=0
 * (dcp_iboot.c:256-280). `fw_v13_3_plus` selects the 208- vs 216-byte
 * layout (`os_firmware.version < V13_3`, dcp_iboot.c:285). Writes
 * `*out_len` bytes (ASI_DCP_SWAP_LAYER_CMD_SIZE or
 * ASI_DCP_SWAP_LAYER_CMD_V13_3_SIZE) and returns ASI_DCP_OK, or
 * ASI_DCP_ERR_RANGE if out_cap is too small, or ASI_DCP_ERR_ARGUMENT on
 * a NULL required pointer.
 */
int asi_dcp_swap_layer_cmd_pack(bool fw_v13_3_plus, uint32_t layer_id,
                                  const uint8_t layer[ASI_DCP_LAYER_SIZE],
                                  const uint8_t src[ASI_DCP_RECT_SIZE],
                                  const uint8_t dst[ASI_DCP_RECT_SIZE], uint8_t *out,
                                  size_t out_cap, size_t *out_len);

/* ---- Named per-op request packers (dcp_ib_* mirrors) ---- */

/* SET_SURFACE (op 1): header + single-plane dcp_layer_t. Total
 * ASI_DCP_IB_SET_SURFACE_MSG_SIZE (180) bytes (dcp_iboot.c:178-184). */
size_t asi_dcp_ib_set_surface_pack(uint64_t addr, uint32_t stride, uint32_t addr_format,
                                     uint32_t width, uint32_t height, uint32_t surface_fmt,
                                     uint32_t colorspace, uint32_t eotf, uint8_t transform,
                                     uint8_t out[ASI_DCP_IB_SET_SURFACE_MSG_SIZE]);

/* SET_POWER (op 2): header + 1 payload byte (the length quirk,
 * dcp_iboot.c:186-192). Total ASI_DCP_IB_SET_POWER_MSG_SIZE (17) bytes. */
size_t asi_dcp_ib_set_power_pack(bool power, uint8_t out[ASI_DCP_IB_SET_POWER_MSG_SIZE]);

/* GET_HPD (op 3): header only, no payload (dcp_iboot.c:194-208). Total
 * ASI_DCP_IB_HDR_ONLY_MSG_SIZE (16) bytes. */
size_t asi_dcp_ib_get_hpd_pack(uint8_t out[ASI_DCP_IB_HDR_ONLY_MSG_SIZE]);

/* GET_TIMING_MODES (op 4): header only (dcp_iboot.c:210-220). */
size_t asi_dcp_ib_get_timing_modes_pack(uint8_t out[ASI_DCP_IB_HDR_ONLY_MSG_SIZE]);

/* GET_COLOR_MODES (op 5): header only (dcp_iboot.c:222-232). */
size_t asi_dcp_ib_get_color_modes_pack(uint8_t out[ASI_DCP_IB_HDR_ONLY_MSG_SIZE]);

/* SET_MODE (op 6): header + timing(24B) + color(24B), pre-packed by the
 * caller via asi_dcp_timing_mode_pack/asi_dcp_color_mode_pack
 * (dcp_iboot.c:234-244). Total ASI_DCP_IB_SET_MODE_MSG_SIZE (64) bytes. */
size_t asi_dcp_ib_set_mode_pack(const uint8_t timing[ASI_DCP_TIMING_MODE_SIZE],
                                  const uint8_t color[ASI_DCP_COLOR_MODE_SIZE],
                                  uint8_t out[ASI_DCP_IB_SET_MODE_MSG_SIZE]);

/* SWAP_BEGIN (op 15): header only (dcp_iboot.c:246-254). */
size_t asi_dcp_ib_swap_begin_pack(uint8_t out[ASI_DCP_IB_HDR_ONLY_MSG_SIZE]);

/*
 * SWAP_SET_LAYER (op 16): header + firmware-gated body (see
 * asi_dcp_swap_layer_cmd_pack). Writes `*out_len` bytes
 * (ASI_DCP_IB_SWAP_SET_LAYER_MSG_SIZE / _V13_3_MSG_SIZE) and returns
 * ASI_DCP_OK, or an error as asi_dcp_swap_layer_cmd_pack /
 * asi_dcp_ib_msg_pack would.
 */
int asi_dcp_ib_swap_set_layer_pack(bool fw_v13_3_plus, uint32_t layer_id,
                                     const uint8_t layer[ASI_DCP_LAYER_SIZE],
                                     const uint8_t src[ASI_DCP_RECT_SIZE],
                                     const uint8_t dst[ASI_DCP_RECT_SIZE], uint8_t *out,
                                     size_t out_cap, size_t *out_len);

/* SWAP_END (op 18): header + 12 zero bytes (dcp_iboot.c:291-295). Total
 * ASI_DCP_IB_SWAP_END_MSG_SIZE (28) bytes. */
size_t asi_dcp_ib_swap_end_pack(uint8_t out[ASI_DCP_IB_SWAP_END_MSG_SIZE]);

/* ---- Reply parsers ---- */

/* GET_HPD reply payload (ASI_DCP_GET_HPD_RESP_SIZE bytes,
 * dcp_iboot.c:194-208). Rejects a payload shorter than that. */
int asi_dcp_ib_get_hpd_parse(const uint8_t *payload, size_t payload_len, bool *hpd,
                               uint32_t *timing_cnt, uint32_t *color_cnt);

/* SWAP_BEGIN reply payload (ASI_DCP_SWAP_START_RESP_SIZE bytes,
 * dcp_iboot.c:246-254): swap_id at offset 12. Rejects a short payload. */
int asi_dcp_ib_swap_begin_parse(const uint8_t *payload, size_t payload_len, uint32_t *swap_id);

/* GET_TIMING_MODES / GET_COLOR_MODES reply: leading u32 count
 * (dcp_iboot.c:67-75). Rejects a payload shorter than 4 bytes. */
int asi_dcp_ib_timing_modes_count_parse(const uint8_t *payload, size_t payload_len,
                                          uint32_t *count);
int asi_dcp_ib_color_modes_count_parse(const uint8_t *payload, size_t payload_len,
                                         uint32_t *count);

/* Decode the `index`-th entry (0-based) of a GET_TIMING_MODES /
 * GET_COLOR_MODES reply. Re-reads the leading count itself and rejects
 * (ASI_DCP_ERR_RANGE) index >= count or a payload too short to hold
 * `index+1` entries. */
int asi_dcp_timing_mode_at_parse(const uint8_t *payload, size_t payload_len, uint32_t index,
                                   uint32_t *valid, uint32_t *width, uint32_t *height,
                                   uint32_t *fps);
int asi_dcp_color_mode_at_parse(const uint8_t *payload, size_t payload_len, uint32_t index,
                                  uint32_t *valid, uint32_t *colorimetry, uint32_t *eotf,
                                  uint32_t *encoding, uint32_t *bpp);

#endif
