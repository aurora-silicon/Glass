/* SPDX-License-Identifier: MIT */
/* Copyright 2021 Alyssa Rosenzweig
 * Copyright The Asahi Linux Contributors
 * Independently compiled reference layout from the Linux headers.
 * See V27-PROVENANCE.json. Test-only, never linked into the kernel driver. */
#ifndef ASI_V27_LINUX_REFERENCE_H
#define ASI_V27_LINUX_REFERENCE_H
#include <stdint.h>
#define DCP_SURF_MAX_PLANES 3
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
 u32 unk[13];
} __packed;
struct dcp_component_types {
 u8 count;
 u8 types[7];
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
 struct dcp_component_types comp_types[DCP_SURF_MAX_PLANES];
 u64 has_comp;
 struct dcp_plane_info planes[DCP_SURF_MAX_PLANES];
 u64 has_planes;
 u32 compression_info[DCP_SURF_MAX_PLANES][13];
 u64 has_compr_info;
 u32 unk_num;
 u32 unk_denom;
} __packed;
struct reference_dcp_swap {
 u64 timestamp[7];
 u64 unk_38;
 u64 debug_info[2];
 u64 event_wait[4];
 u64 event_signal_on_glass;
 u64 event_signal[4];
 u32 swap_id;
 u32 surf_ids[4];
 struct dcp_rect src_rect[4];
 u32 surf_flags[4];
 u32 surf_unk[4];
 struct dcp_rect dst_rect[4];
 u32 swap_enabled;
 u32 swap_completed;
 u32 bg_color;
 u8 reserved_158[0x1fc];
 u8 brightness_update;
 u8 reserved_355[9];
 u64 brightness_nits;
 u8 reserved_366[0x37a];
} __packed;
struct reference_dcp_surface {
 struct dcp_surface base;
 u8 padding[47];
} __packed;
struct reference_dcp_swap_submit_req {
 struct reference_dcp_swap swap;
 struct reference_dcp_surface surf[4];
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
 u8 unkU32Ptr_null;
 u8 unkU32out_null;
 u8 padding[2];
} __packed;
struct reference_dcp_swap_submit_resp {
 u8 unkoutbool;
 u32 unkU32out;
 u32 ret;
 u8 padding[3];
} __packed;
struct reference_dc_swap_complete_resp {
 u32 swap_id;
 u8 unkbool;
 u32 hol_swap_ids[4];
 u32 hol_arg;
 u32 hol_count;
 u8 hol_valid;
 u64 displayed_data;
 u8 notify_displayed;
 u8 swap_info[8][0xe0];
 u32 swap_info_count;
 u8 completion_flag;
 u8 swap_data_null;
 u8 padding[3];
} __packed;

#undef __packed
#endif
