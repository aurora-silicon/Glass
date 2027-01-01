/* SPDX-License-Identifier: MIT */
/* Copyright 2021 Alyssa Rosenzweig
 * Copyright The Asahi Linux Contributors
 * Independently compiled reference layout from the Linux headers: the
 * preprocessor output of iomfb_template.h / iomfb_plane.h with DCP_FW h17p and
 * DCP_FW_VER DCP_FW_VERSION(26, 6, 0). See H17G-PROVENANCE.json.
 * Test-only, never linked into the kernel driver. */
#ifndef ASI_H17G_LINUX_REFERENCE_H
#define ASI_H17G_LINUX_REFERENCE_H
#include <stddef.h>
#include <stdint.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
#define __packed __attribute__((packed))
struct dcp_rect {
 u32 x;
 u32 y;
 u32 w;
 u32 h;
} __packed;
struct dcp_plane_info {
 u32 width;
 u32 height;
 u32 base;
 u32 offset;
 u32 stride;
 u32 size;
 u16 tile_size;
 u8 tile_w;
 u8 tile_h;
 u8 unk[0xd];
 u8 address_fmt;
 u8 unk3[0x26];
} __packed;
struct dcp_component_types {
 u8 count;
 u8 types[7];
} __packed;
struct dcp_compression_info {
 u32 tile_w;
 u32 tile_h;
 u32 metadata_offset;
 u32 data_offset;
 u32 meta_bytes;
 u32 tiles_w;
 u32 tiles_h;
 u32 unk_1;
 u32 compression_type;
 u32 unk3;
 u8 padding[3];
 u32 tile_bytes;
 u32 row_stride;
 u8 pad2;
} __packed;
struct dcp_surface {
 u8 is_tiled;
 u8 is_tearing_allowed;
 u8 is_premultiplied;
 u32 plane_cnt;
 u32 plane_cnt2;
 u32 format;
 u32 ycbcr_matrix;
 u8 xfer_func;
 u8 colorspace;
 u32 stride;
 u16 pix_size;
 u8 pel_w;
 u8 pel_h;
 u32 offset;
 u32 width;
 u32 height;
 u32 buf_size;
 u64 protection_opts;
 u32 surface_id;
 struct dcp_component_types comp_types[3];
 u64 has_comp;
 struct dcp_plane_info planes[3];
 u64 has_planes;
 struct dcp_compression_info compression_info[3];
 u64 has_compr_info;
 u32 unk_num;
 u32 unk_denom;
} __packed;
struct dcp_surface_h17p {
 struct dcp_surface base;
 u8 padding[47];
} __packed;
struct dcp_swap_h17p {
 u64 timestamp[7];
 u64 unk_38;
 u64 flags1;
 u64 flags2;
 u8 h17p_pre_swap_id[0x48];
 u32 swap_id;
 u32 surf_ids[4];
 struct dcp_rect src_rect[4];
 u32 surf_flags[4];
 u32 surf_unk[4];
 struct dcp_rect dst_rect[4];
 u32 swap_enabled;
 u32 swap_completed;
 u32 bg_color;
 u8 unk_110[0x30];
 u32 active_region_en[4];
 struct dcp_rect active_regions[4];
 u8 unk_190[0x138];
 u32 unk_2c8;
 u8 unk_2cc[0x14];
 u32 unk_2e0;
 u8 unk_2e2[3];
 u64 bl_unk;
 u32 bl_value;
 u8 bl_power;
 u8 unk_2f3[0x2d];
 u8 unk_320[0x13f];
 u32 unk_flags;
 u32 unk_flags2;
 u8 h17p_tail[0xda];
} __packed;
struct dcp_swap_submit_req_h17p {
 struct dcp_swap_h17p swap;
 struct dcp_surface_h17p surf[4];
 u64 surf_iova[4];
 u64 unk_u64_a[4];
 u8 unkbool;
 u64 unkdouble;
 u64 unkU64;
 u8 unkbool2;
 u32 clear;
 u32 unkU32Ptr;
 u8 swap_null;
 u8 surf_null[4];
 u8 unkoutbool_null;
 u8 unknown_pointer_null;
 u8 unknown_output_null;
} __packed;
struct dcp_swap_submit_resp_h17p {
 u8 unkoutbool;
 u32 unkU32out;
 u32 ret;
 u8 padding[3];
} __packed;
struct dcp_swap_start_req_h17p {
 u32 swap_id;
 u64 client;
 u8 client_null;
 u8 padding[3];
} __packed;
struct dcp_swap_start_resp_h17p {
 u32 swap_id;
 u32 ret;
} __packed;
_Static_assert(sizeof(struct dcp_swap_h17p) == 0x58a, "H17P swap record");
_Static_assert(sizeof(struct dcp_surface_h17p) == 0x22c, "H17P surface");
_Static_assert(sizeof(struct dcp_swap_submit_req_h17p) == 0xe9c,
               "H17P submit request");
_Static_assert(sizeof(struct dcp_swap_submit_resp_h17p) == 0x0c,
               "H17P submit reply");
_Static_assert(sizeof(struct dcp_swap_start_req_h17p) == 0x10,
               "H17P start request");
_Static_assert(sizeof(struct dcp_swap_start_resp_h17p) == 0x8,
               "H17P start reply");
_Static_assert(offsetof(struct dcp_swap_submit_req_h17p, surf_iova) == 0xe3a,
               "H17P source IOVA offset before the H17G shift");
#endif
