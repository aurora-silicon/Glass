/* SPDX-License-Identifier: MIT */
#include "AppleDisplayDirectCore.h"

#include "../adt/AppleAdtCore.h"
#include "../../drivers/AppleDart/AppleDartCore.h"
#include "../../drivers/AppleDart/AppleDartInheritedLookupCore.h"
#include "../../drivers/AppleDart/AppleDartT8110HandoffMmioCore.h"

#include <string.h>

const struct asi_dcp_board_config asi_dcp_board_j813 = {
    .board_id = ASI_DCP_BOARD_J813,
    .proto = ASI_DCP_PROTO_H17G_26,
    .windows = {
        [ASI_DIRECT_DISP_0] = {ASI_J813_DISP_0_BASE, ASI_J813_DISP_0_LENGTH},
        [ASI_DIRECT_DISP_1] = {ASI_J813_DISP_1_BASE, ASI_J813_DISP_1_LENGTH},
        [ASI_DIRECT_DISP0_DART] = {ASI_J813_DISP0_DART_BASE,
                                 ASI_J813_DISP0_DART_LENGTH},
        [ASI_DIRECT_DCP_DART] = {ASI_J813_DCP_DART_BASE, ASI_J813_DCP_DART_LENGTH},
        [ASI_DIRECT_DISP_2] = {ASI_J813_DISP_2_BASE, ASI_J813_DISP_2_LENGTH},
        [ASI_DIRECT_DISP_3] = {ASI_J813_DISP_3_BASE, ASI_J813_DISP_3_LENGTH},
        [ASI_DIRECT_DISP_4] = {ASI_J813_DISP_4_BASE, ASI_J813_DISP_4_LENGTH},
    },
    .asc_offset = ASI_J813_ASC_OFFSET,
    .mailbox_offset = ASI_J813_MAILBOX_OFFSET,
    .sid_dcp = ASI_J813_DCP_SID,
    .sid_piodma = ASI_J813_PIODMA_SID,
    .sid_scanout = ASI_J813_SCANOUT_SID,
    .require_range_inv = 1u,
    .dva_base = ASI_J813_DVA_BASE,
    .arena_base = ASI_J813_ARENA_BASE,
    .arena_length = ASI_J813_ARENA_LENGTH,
    .d411_regs = {
        {ASI_J813_DISP_0_BASE, ASI_J813_DISP_0_LENGTH},
        {ASI_J813_DISP_1_BASE, ASI_J813_DISP_1_LENGTH},
        {ASI_J813_DISP_2_BASE, ASI_J813_DISP_2_LENGTH},
        {ASI_J813_DISP_3_BASE, ASI_J813_DISP_3_LENGTH},
        {ASI_J813_DISP_4_BASE, ASI_J813_DISP_4_LENGTH},
        {UINT64_C(0x382720000), 8u},
        {UINT64_C(0x3827a4000), 4u},
    },
    .d411_reg_count = 7u,
    .bw_scratch_addr = UINT64_C(0x382720000),
    .bw_doorbell_addr = UINT64_C(0x3827a4000),
    .clocks_hz = {UINT64_C(24000000), 0u},
    .clock_count = 1u,
    .primary_slot = 2u,
    .cursor_slot = 3u,
    .panel_width = 2560u,
    .panel_height = 1664u,
    .panel_stride = 10240u,
    .panel_width_mm = 302u,
    .panel_height_mm = 196u,
    .panel_max_nits = 500u,
    .panel_peak_nits = 500u,
    .edr_ceiling_x1000 = 1000u,
    .preferred_refresh_hz = 60u,
    .crashlog_iova = UINT64_C(0x100070c4000),
    .crashlog_size = 0x16000u,
    .s2r_t8142 = 1u,
};

const struct asi_dcp_board_config asi_dcp_board_j815 = {
    .board_id = ASI_DCP_BOARD_J815,
    .proto = ASI_DCP_PROTO_V27_2,
    .windows = {
        [ASI_DIRECT_DISP_0] = {ASI_J813_DISP_0_BASE, ASI_J813_DISP_0_LENGTH},
        [ASI_DIRECT_DISP_1] = {ASI_J813_DISP_1_BASE, ASI_J813_DISP_1_LENGTH},
        [ASI_DIRECT_DISP0_DART] = {ASI_J813_DISP0_DART_BASE,
                                 ASI_J813_DISP0_DART_LENGTH},
        [ASI_DIRECT_DCP_DART] = {ASI_J813_DCP_DART_BASE, ASI_J813_DCP_DART_LENGTH},
        [ASI_DIRECT_DISP_2] = {ASI_J813_DISP_2_BASE, ASI_J813_DISP_2_LENGTH},
        [ASI_DIRECT_DISP_3] = {ASI_J813_DISP_3_BASE, ASI_J813_DISP_3_LENGTH},
        [ASI_DIRECT_DISP_4] = {ASI_J813_DISP_4_BASE, ASI_J813_DISP_4_LENGTH},
    },
    .asc_offset = ASI_J813_ASC_OFFSET,
    .mailbox_offset = ASI_J813_MAILBOX_OFFSET,
    .sid_dcp = ASI_J813_DCP_SID,
    .sid_piodma = ASI_J813_PIODMA_SID,
    .sid_scanout = ASI_J813_SCANOUT_SID,
    .require_range_inv = 1u,
    .dva_base = ASI_J813_DVA_BASE,
    .arena_base = ASI_J815_ARENA_BASE,
    .arena_length = ASI_J815_ARENA_LENGTH,
    .d411_regs = {
        {ASI_J813_DISP_0_BASE, ASI_J813_DISP_0_LENGTH},
        {ASI_J813_DISP_1_BASE, ASI_J813_DISP_1_LENGTH},
        {ASI_J813_DISP_2_BASE, ASI_J813_DISP_2_LENGTH},
        {ASI_J813_DISP_3_BASE, ASI_J813_DISP_3_LENGTH},
        {ASI_J813_DISP_4_BASE, ASI_J813_DISP_4_LENGTH},
        {UINT64_C(0x382720000), 8u},
        {UINT64_C(0x3827a4000), 4u},
    },
    .d411_reg_count = 7u,
    .bw_scratch_addr = UINT64_C(0x382720000),
    .bw_doorbell_addr = UINT64_C(0x3827a4000),
    .clocks_hz = {UINT64_C(24000000), 0u},
    .clock_count = 1u,
    .primary_slot = 2u,
    .cursor_slot = 3u,
    .panel_width = 2880u,
    .panel_height = 1864u,
    .panel_stride = 11520u,
    .panel_width_mm = 326u,
    .panel_height_mm = 211u,
    .panel_max_nits = 500u,
    .panel_peak_nits = 500u,
    .edr_ceiling_x1000 = 1000u,
    .preferred_refresh_hz = 60u,
    .crashlog_iova = UINT64_C(0x100081fc000),
    .crashlog_size = 0x17000u,
    .s2r_t8142 = 1u,
};

const struct asi_dcp_board_config asi_dcp_board_j704 = {
    .board_id = ASI_DCP_BOARD_J704,
    .proto = ASI_DCP_PROTO_V27_2,
    .windows = {
        [ASI_DIRECT_DISP_0] = {ASI_J813_DISP_0_BASE, ASI_J813_DISP_0_LENGTH},
        [ASI_DIRECT_DISP_1] = {ASI_J813_DISP_1_BASE, ASI_J813_DISP_1_LENGTH},
        [ASI_DIRECT_DISP0_DART] = {ASI_J813_DISP0_DART_BASE,
                                 ASI_J813_DISP0_DART_LENGTH},
        [ASI_DIRECT_DCP_DART] = {ASI_J813_DCP_DART_BASE, ASI_J813_DCP_DART_LENGTH},
        [ASI_DIRECT_DISP_2] = {ASI_J813_DISP_2_BASE, ASI_J813_DISP_2_LENGTH},
        [ASI_DIRECT_DISP_3] = {ASI_J813_DISP_3_BASE, ASI_J813_DISP_3_LENGTH},
        [ASI_DIRECT_DISP_4] = {ASI_J813_DISP_4_BASE, ASI_J813_DISP_4_LENGTH},
    },
    .asc_offset = ASI_J813_ASC_OFFSET,
    .mailbox_offset = ASI_J813_MAILBOX_OFFSET,
    .sid_dcp = ASI_J813_DCP_SID,
    .sid_piodma = ASI_J813_PIODMA_SID,
    .sid_scanout = ASI_J813_SCANOUT_SID,
    .require_range_inv = 1u,
    .dva_base = ASI_J813_DVA_BASE,
    .arena_base = ASI_J815_ARENA_BASE,
    .arena_length = ASI_J815_ARENA_LENGTH,
    .d411_regs = {
        {ASI_J813_DISP_0_BASE, ASI_J813_DISP_0_LENGTH},
        {ASI_J813_DISP_1_BASE, ASI_J813_DISP_1_LENGTH},
        {ASI_J813_DISP_2_BASE, ASI_J813_DISP_2_LENGTH},
        {ASI_J813_DISP_3_BASE, ASI_J813_DISP_3_LENGTH},
        {ASI_J813_DISP_4_BASE, ASI_J813_DISP_4_LENGTH},
        {UINT64_C(0x382720000), 8u},
        {UINT64_C(0x3827a4000), 4u},
    },
    .d411_reg_count = 7u,
    .bw_scratch_addr = UINT64_C(0x382720000),
    .bw_doorbell_addr = UINT64_C(0x3827a4000),
    .clocks_hz = {UINT64_C(24000000), 0u},
    .clock_count = 1u,
    .primary_slot = 2u,
    .cursor_slot = 3u,
    .panel_width = ASI_J704_PANEL_WIDTH,
    .panel_height = ASI_J704_PANEL_HEIGHT,
    .panel_stride = ASI_J704_PANEL_STRIDE,
    .panel_width_mm = ASI_J704_PANEL_WIDTH_MM,
    .panel_height_mm = ASI_J704_PANEL_HEIGHT_MM,
    .panel_max_nits = ASI_J704_PANEL_MAX_NITS,
    .panel_peak_nits = ASI_J704_PANEL_PEAK_NITS,
    .edr_ceiling_x1000 = ASI_J704_EDR_CEILING_X1000,
    .preferred_refresh_hz = ASI_J704_PREFERRED_REFRESH_HZ,
    .crashlog_iova = 0u,
    .crashlog_size = 0u,
};

const struct asi_dcp_board_config asi_dcp_board_j516c = {
    .board_id = ASI_DCP_BOARD_J516C,
    .proto = ASI_DCP_PROTO_V27_2,
    .windows = {
        [ASI_DIRECT_DISP_0] = {ASI_J516C_DISP_0_BASE, ASI_J516C_DISP_0_LENGTH},
        [ASI_DIRECT_DISP_1] = {ASI_J516C_DISP_1_BASE, ASI_J516C_DISP_1_LENGTH},
        [ASI_DIRECT_DISP0_DART] = {ASI_J516C_DISP0_DART_BASE,
                                 ASI_J516C_DISP0_DART_LENGTH},
        [ASI_DIRECT_DCP_DART] = {ASI_J516C_DCP_DART_BASE, ASI_J516C_DCP_DART_LENGTH},
        [ASI_DIRECT_DISP_2] = {ASI_J516C_DISP_2_BASE, ASI_J516C_DISP_2_LENGTH},
        [ASI_DIRECT_DISP_3] = {ASI_J516C_DISP_3_BASE, ASI_J516C_DISP_3_LENGTH},
        [ASI_DIRECT_DISP_4] = {ASI_J516C_DISP_4_BASE, ASI_J516C_DISP_4_LENGTH},
    },
    .asc_offset = ASI_J516C_ASC_OFFSET,
    .mailbox_offset = ASI_J516C_MAILBOX_OFFSET,
    .sid_dcp = ASI_J516C_DCP_SID,
    .sid_piodma = ASI_J516C_PIODMA_SID,
    .sid_scanout = ASI_J516C_SCANOUT_SID,
    .require_range_inv = 0u, /* T6031 DART < v2.2: whole-SID FLUSH_SID */
    .dva_base = ASI_J516C_DVA_BASE,
    .arena_base = ASI_J516C_ARENA_BASE,
    .arena_length = ASI_J516C_ARENA_LENGTH,
    .d411_regs = {
        {ASI_J516C_DISP_0_BASE, ASI_J516C_DISP_0_D411_LENGTH},
        {ASI_J516C_DISP_1_BASE, ASI_J516C_DISP_1_LENGTH},
        {ASI_J516C_DISP_2_BASE, ASI_J516C_DISP_2_LENGTH},
        {ASI_J516C_DISP_3_BASE, ASI_J516C_DISP_3_LENGTH},
        {ASI_J516C_DISP_4_BASE, ASI_J516C_DISP_4_LENGTH},
        {0u, 0u},
        {0u, 0u},
    },
    .d411_reg_count = 5u,
    .bw_scratch_addr = ASI_J516C_BW_SCRATCH_BASE,
    .bw_doorbell_addr = 0u,
    .clocks_hz = {ASI_J516C_CLOCK0_HZ, 0u},
    .clock_count = 2u,
    .primary_slot = ASI_J516C_PRIMARY_SLOT,
    .cursor_slot = ASI_J516C_CURSOR_SLOT,
    .panel_width = ASI_J516C_PANEL_WIDTH,
    .panel_height = ASI_J516C_PANEL_HEIGHT,
    .panel_stride = ASI_J516C_PANEL_STRIDE,
    .panel_width_mm = ASI_J516C_PANEL_WIDTH_MM,
    .panel_height_mm = ASI_J516C_PANEL_HEIGHT_MM,
    .panel_max_nits = ASI_J516C_PANEL_MAX_NITS,
    .panel_peak_nits = ASI_J516C_PANEL_PEAK_NITS,
    .edr_ceiling_x1000 = ASI_J516C_EDR_CEILING_X1000,
    .preferred_refresh_hz = ASI_J516C_PREFERRED_REFRESH_HZ,
    .crashlog_iova = 0u,
    .crashlog_size = 0u,
};

const struct asi_dcp_board_config asi_dcp_board_j514s = {
    .board_id = ASI_DCP_BOARD_J514S,
    .proto = ASI_DCP_PROTO_V27_2,
    .windows = {
        [ASI_DIRECT_DISP_0] = {ASI_J514S_DISP_0_BASE, ASI_J514S_DISP_0_LENGTH},
        [ASI_DIRECT_DISP_1] = {ASI_J514S_DISP_1_BASE, ASI_J514S_DISP_1_LENGTH},
        [ASI_DIRECT_DISP0_DART] = {ASI_J514S_DISP0_DART_BASE,
                                 ASI_J514S_DISP0_DART_LENGTH},
        [ASI_DIRECT_DCP_DART] = {ASI_J514S_DCP_DART_BASE, ASI_J514S_DCP_DART_LENGTH},
        [ASI_DIRECT_DISP_2] = {ASI_J514S_DISP_2_BASE, ASI_J514S_DISP_2_LENGTH},
        [ASI_DIRECT_DISP_3] = {ASI_J514S_DISP_3_BASE, ASI_J514S_DISP_3_LENGTH},
        [ASI_DIRECT_DISP_4] = {ASI_J514S_DISP_4_BASE, ASI_J514S_DISP_4_LENGTH},
    },
    .asc_offset = ASI_J514S_ASC_OFFSET,
    .mailbox_offset = ASI_J514S_MAILBOX_OFFSET,
    .sid_dcp = ASI_J514S_DCP_SID,
    .sid_piodma = ASI_J514S_PIODMA_SID,
    .sid_scanout = ASI_J514S_SCANOUT_SID,
    .require_range_inv = 0u, /* T6030 DART < v2.2: whole-SID FLUSH_SID */
    .dva_base = ASI_J514S_DVA_BASE,
    .arena_base = ASI_J514S_ARENA_BASE,
    .arena_length = ASI_J514S_ARENA_LENGTH,
    .d411_regs = {
        {ASI_J514S_DISP_0_BASE, ASI_J514S_DISP_0_D411_LENGTH},
        {ASI_J514S_DISP_1_BASE, ASI_J514S_DISP_1_LENGTH},
        {ASI_J514S_DISP_2_BASE, ASI_J514S_DISP_2_LENGTH},
        {ASI_J514S_DISP_3_BASE, ASI_J514S_DISP_3_LENGTH},
        {ASI_J514S_DISP_4_BASE, ASI_J514S_DISP_4_LENGTH},
        {0u, 0u},
        {0u, 0u},
    },
    .d411_reg_count = 5u,
    .bw_scratch_addr = ASI_J514S_BW_SCRATCH_BASE,
    .bw_doorbell_addr = 0u,
    .clocks_hz = {ASI_J514S_CLOCK0_HZ, 0u},
    .clock_count = 2u,
    .primary_slot = ASI_J514S_PRIMARY_SLOT,
    .cursor_slot = ASI_J514S_CURSOR_SLOT,
    .panel_width = ASI_J514S_PANEL_WIDTH,
    .panel_height = ASI_J514S_PANEL_HEIGHT,
    .panel_stride = ASI_J514S_PANEL_STRIDE,
    .panel_width_mm = ASI_J514S_PANEL_WIDTH_MM,
    .panel_height_mm = ASI_J514S_PANEL_HEIGHT_MM,
    .panel_max_nits = ASI_J514S_PANEL_MAX_NITS,
    .panel_peak_nits = ASI_J514S_PANEL_PEAK_NITS,
    .edr_ceiling_x1000 = ASI_J514S_EDR_CEILING_X1000,
    .preferred_refresh_hz = ASI_J514S_PREFERRED_REFRESH_HZ,
    .crashlog_iova = 0u,
    .crashlog_size = 0u,
    .dart_t8020 = 0u,
};

const struct asi_dcp_board_config asi_dcp_board_j516s = {
    .board_id = ASI_DCP_BOARD_J516S,
    .proto = ASI_DCP_PROTO_V27_2,
    .windows = {
        [ASI_DIRECT_DISP_0] = {ASI_J514S_DISP_0_BASE, ASI_J514S_DISP_0_LENGTH},
        [ASI_DIRECT_DISP_1] = {ASI_J514S_DISP_1_BASE, ASI_J514S_DISP_1_LENGTH},
        [ASI_DIRECT_DISP0_DART] = {ASI_J514S_DISP0_DART_BASE,
                                 ASI_J514S_DISP0_DART_LENGTH},
        [ASI_DIRECT_DCP_DART] = {ASI_J514S_DCP_DART_BASE, ASI_J514S_DCP_DART_LENGTH},
        [ASI_DIRECT_DISP_2] = {ASI_J514S_DISP_2_BASE, ASI_J514S_DISP_2_LENGTH},
        [ASI_DIRECT_DISP_3] = {ASI_J514S_DISP_3_BASE, ASI_J514S_DISP_3_LENGTH},
        [ASI_DIRECT_DISP_4] = {ASI_J514S_DISP_4_BASE, ASI_J514S_DISP_4_LENGTH},
    },
    .asc_offset = ASI_J514S_ASC_OFFSET,
    .mailbox_offset = ASI_J514S_MAILBOX_OFFSET,
    .sid_dcp = ASI_J514S_DCP_SID,
    .sid_piodma = ASI_J514S_PIODMA_SID,
    .sid_scanout = ASI_J514S_SCANOUT_SID,
    .require_range_inv = 0u,
    .dva_base = ASI_J514S_DVA_BASE,
    .arena_base = ASI_J514S_ARENA_BASE,
    .arena_length = ASI_J514S_ARENA_LENGTH,
    .d411_regs = {
        {ASI_J514S_DISP_0_BASE, ASI_J514S_DISP_0_D411_LENGTH},
        {ASI_J514S_DISP_1_BASE, ASI_J514S_DISP_1_LENGTH},
        {ASI_J514S_DISP_2_BASE, ASI_J514S_DISP_2_LENGTH},
        {ASI_J514S_DISP_3_BASE, ASI_J514S_DISP_3_LENGTH},
        {ASI_J514S_DISP_4_BASE, ASI_J514S_DISP_4_LENGTH},
        {0u, 0u},
        {0u, 0u},
    },
    .d411_reg_count = 5u,
    .bw_scratch_addr = ASI_J514S_BW_SCRATCH_BASE,
    .bw_doorbell_addr = 0u,
    .clocks_hz = {ASI_J514S_CLOCK0_HZ, 0u},
    .clock_count = 2u,
    .primary_slot = ASI_J514S_PRIMARY_SLOT,
    .cursor_slot = ASI_J514S_CURSOR_SLOT,
    .panel_width = ASI_J516C_PANEL_WIDTH,
    .panel_height = ASI_J516C_PANEL_HEIGHT,
    .panel_stride = ASI_J516C_PANEL_STRIDE,
    .panel_width_mm = ASI_J516C_PANEL_WIDTH_MM,
    .panel_height_mm = ASI_J516C_PANEL_HEIGHT_MM,
    .panel_max_nits = ASI_J516C_PANEL_MAX_NITS,
    .panel_peak_nits = ASI_J516C_PANEL_PEAK_NITS,
    .edr_ceiling_x1000 = ASI_J516C_EDR_CEILING_X1000,
    .preferred_refresh_hz = ASI_J516C_PREFERRED_REFRESH_HZ,
    .crashlog_iova = 0u,
    .crashlog_size = 0u,
    .dart_t8020 = 0u,
};

const struct asi_dcp_board_config asi_dcp_board_j514c = {
    .board_id = ASI_DCP_BOARD_J514C,
    .proto = ASI_DCP_PROTO_V27_2,
    .windows = {
        [ASI_DIRECT_DISP_0] = {ASI_J516C_DISP_0_BASE, ASI_J516C_DISP_0_LENGTH},
        [ASI_DIRECT_DISP_1] = {ASI_J516C_DISP_1_BASE, ASI_J516C_DISP_1_LENGTH},
        [ASI_DIRECT_DISP0_DART] = {ASI_J516C_DISP0_DART_BASE,
                                 ASI_J516C_DISP0_DART_LENGTH},
        [ASI_DIRECT_DCP_DART] = {ASI_J516C_DCP_DART_BASE, ASI_J516C_DCP_DART_LENGTH},
        [ASI_DIRECT_DISP_2] = {ASI_J516C_DISP_2_BASE, ASI_J516C_DISP_2_LENGTH},
        [ASI_DIRECT_DISP_3] = {ASI_J516C_DISP_3_BASE, ASI_J516C_DISP_3_LENGTH},
        [ASI_DIRECT_DISP_4] = {ASI_J516C_DISP_4_BASE, ASI_J516C_DISP_4_LENGTH},
    },
    .asc_offset = ASI_J516C_ASC_OFFSET,
    .mailbox_offset = ASI_J516C_MAILBOX_OFFSET,
    .sid_dcp = ASI_J516C_DCP_SID,
    .sid_piodma = ASI_J516C_PIODMA_SID,
    .sid_scanout = ASI_J516C_SCANOUT_SID,
    .require_range_inv = 0u,
    .dva_base = ASI_J516C_DVA_BASE,
    .arena_base = ASI_J516C_ARENA_BASE,
    .arena_length = ASI_J516C_ARENA_LENGTH,
    .d411_regs = {
        {ASI_J516C_DISP_0_BASE, ASI_J516C_DISP_0_D411_LENGTH},
        {ASI_J516C_DISP_1_BASE, ASI_J516C_DISP_1_LENGTH},
        {ASI_J516C_DISP_2_BASE, ASI_J516C_DISP_2_LENGTH},
        {ASI_J516C_DISP_3_BASE, ASI_J516C_DISP_3_LENGTH},
        {ASI_J516C_DISP_4_BASE, ASI_J516C_DISP_4_LENGTH},
        {0u, 0u},
        {0u, 0u},
    },
    .d411_reg_count = 5u,
    .bw_scratch_addr = ASI_J516C_BW_SCRATCH_BASE,
    .bw_doorbell_addr = 0u,
    .clocks_hz = {ASI_J516C_CLOCK0_HZ, 0u},
    .clock_count = 2u,
    .primary_slot = ASI_J516C_PRIMARY_SLOT,
    .cursor_slot = ASI_J516C_CURSOR_SLOT,
    .panel_width = ASI_J514S_PANEL_WIDTH,
    .panel_height = ASI_J514S_PANEL_HEIGHT,
    .panel_stride = ASI_J514S_PANEL_STRIDE,
    .panel_width_mm = ASI_J514S_PANEL_WIDTH_MM,
    .panel_height_mm = ASI_J514S_PANEL_HEIGHT_MM,
    .panel_max_nits = ASI_J514S_PANEL_MAX_NITS,
    .panel_peak_nits = ASI_J514S_PANEL_PEAK_NITS,
    .edr_ceiling_x1000 = ASI_J514S_EDR_CEILING_X1000,
    .preferred_refresh_hz = ASI_J514S_PREFERRED_REFRESH_HZ,
    .crashlog_iova = 0u,
    .crashlog_size = 0u,
    .dart_t8020 = 0u,
};

const struct asi_dcp_board_config asi_dcp_board_j514m = {
    .board_id = ASI_DCP_BOARD_J514M,
    .proto = ASI_DCP_PROTO_V27_2,
    .windows = {
        [ASI_DIRECT_DISP_0] = {ASI_J516C_DISP_0_BASE, ASI_J516C_DISP_0_LENGTH},
        [ASI_DIRECT_DISP_1] = {ASI_J516C_DISP_1_BASE, ASI_J516C_DISP_1_LENGTH},
        [ASI_DIRECT_DISP0_DART] = {ASI_J516C_DISP0_DART_BASE,
                                 ASI_J516C_DISP0_DART_LENGTH},
        [ASI_DIRECT_DCP_DART] = {ASI_J516C_DCP_DART_BASE, ASI_J516C_DCP_DART_LENGTH},
        [ASI_DIRECT_DISP_2] = {ASI_J516C_DISP_2_BASE, ASI_J516C_DISP_2_LENGTH},
        [ASI_DIRECT_DISP_3] = {ASI_J516C_DISP_3_BASE, ASI_J516C_DISP_3_LENGTH},
        [ASI_DIRECT_DISP_4] = {ASI_J516C_DISP_4_BASE, ASI_J516C_DISP_4_LENGTH},
    },
    .asc_offset = ASI_J516C_ASC_OFFSET,
    .mailbox_offset = ASI_J516C_MAILBOX_OFFSET,
    .sid_dcp = ASI_J516C_DCP_SID,
    .sid_piodma = ASI_J516C_PIODMA_SID,
    .sid_scanout = ASI_J516C_SCANOUT_SID,
    .require_range_inv = 0u,
    .dva_base = ASI_J516C_DVA_BASE,
    .arena_base = ASI_J516C_ARENA_BASE,
    .arena_length = ASI_J516C_ARENA_LENGTH,
    .d411_regs = {
        {ASI_J516C_DISP_0_BASE, ASI_J516C_DISP_0_D411_LENGTH},
        {ASI_J516C_DISP_1_BASE, ASI_J516C_DISP_1_LENGTH},
        {ASI_J516C_DISP_2_BASE, ASI_J516C_DISP_2_LENGTH},
        {ASI_J516C_DISP_3_BASE, ASI_J516C_DISP_3_LENGTH},
        {ASI_J516C_DISP_4_BASE, ASI_J516C_DISP_4_LENGTH},
        {0u, 0u},
        {0u, 0u},
    },
    .d411_reg_count = 5u,
    .bw_scratch_addr = ASI_J516C_BW_SCRATCH_BASE,
    .bw_doorbell_addr = 0u,
    .clocks_hz = {ASI_J516C_CLOCK0_HZ, 0u},
    .clock_count = 2u,
    .primary_slot = ASI_J516C_PRIMARY_SLOT,
    .cursor_slot = ASI_J516C_CURSOR_SLOT,
    .panel_width = ASI_J514S_PANEL_WIDTH,
    .panel_height = ASI_J514S_PANEL_HEIGHT,
    .panel_stride = ASI_J514S_PANEL_STRIDE,
    .panel_width_mm = ASI_J514S_PANEL_WIDTH_MM,
    .panel_height_mm = ASI_J514S_PANEL_HEIGHT_MM,
    .panel_max_nits = ASI_J514S_PANEL_MAX_NITS,
    .panel_peak_nits = ASI_J514S_PANEL_PEAK_NITS,
    .edr_ceiling_x1000 = ASI_J514S_EDR_CEILING_X1000,
    .preferred_refresh_hz = ASI_J514S_PREFERRED_REFRESH_HZ,
    .crashlog_iova = 0u,
    .crashlog_size = 0u,
    .dart_t8020 = 0u,
};

const struct asi_dcp_board_config asi_dcp_board_j516m = {
    .board_id = ASI_DCP_BOARD_J516M,
    .proto = ASI_DCP_PROTO_V27_2,
    .windows = {
        [ASI_DIRECT_DISP_0] = {ASI_J516C_DISP_0_BASE, ASI_J516C_DISP_0_LENGTH},
        [ASI_DIRECT_DISP_1] = {ASI_J516C_DISP_1_BASE, ASI_J516C_DISP_1_LENGTH},
        [ASI_DIRECT_DISP0_DART] = {ASI_J516C_DISP0_DART_BASE,
                                 ASI_J516C_DISP0_DART_LENGTH},
        [ASI_DIRECT_DCP_DART] = {ASI_J516C_DCP_DART_BASE, ASI_J516C_DCP_DART_LENGTH},
        [ASI_DIRECT_DISP_2] = {ASI_J516C_DISP_2_BASE, ASI_J516C_DISP_2_LENGTH},
        [ASI_DIRECT_DISP_3] = {ASI_J516C_DISP_3_BASE, ASI_J516C_DISP_3_LENGTH},
        [ASI_DIRECT_DISP_4] = {ASI_J516C_DISP_4_BASE, ASI_J516C_DISP_4_LENGTH},
    },
    .asc_offset = ASI_J516C_ASC_OFFSET,
    .mailbox_offset = ASI_J516C_MAILBOX_OFFSET,
    .sid_dcp = ASI_J516C_DCP_SID,
    .sid_piodma = ASI_J516C_PIODMA_SID,
    .sid_scanout = ASI_J516C_SCANOUT_SID,
    .require_range_inv = 0u,
    .dva_base = ASI_J516C_DVA_BASE,
    .arena_base = ASI_J516C_ARENA_BASE,
    .arena_length = ASI_J516C_ARENA_LENGTH,
    .d411_regs = {
        {ASI_J516C_DISP_0_BASE, ASI_J516C_DISP_0_D411_LENGTH},
        {ASI_J516C_DISP_1_BASE, ASI_J516C_DISP_1_LENGTH},
        {ASI_J516C_DISP_2_BASE, ASI_J516C_DISP_2_LENGTH},
        {ASI_J516C_DISP_3_BASE, ASI_J516C_DISP_3_LENGTH},
        {ASI_J516C_DISP_4_BASE, ASI_J516C_DISP_4_LENGTH},
        {0u, 0u},
        {0u, 0u},
    },
    .d411_reg_count = 5u,
    .bw_scratch_addr = ASI_J516C_BW_SCRATCH_BASE,
    .bw_doorbell_addr = 0u,
    .clocks_hz = {ASI_J516C_CLOCK0_HZ, 0u},
    .clock_count = 2u,
    .primary_slot = ASI_J516C_PRIMARY_SLOT,
    .cursor_slot = ASI_J516C_CURSOR_SLOT,
    .panel_width = ASI_J516C_PANEL_WIDTH,
    .panel_height = ASI_J516C_PANEL_HEIGHT,
    .panel_stride = ASI_J516C_PANEL_STRIDE,
    .panel_width_mm = ASI_J516C_PANEL_WIDTH_MM,
    .panel_height_mm = ASI_J516C_PANEL_HEIGHT_MM,
    .panel_max_nits = ASI_J516C_PANEL_MAX_NITS,
    .panel_peak_nits = ASI_J516C_PANEL_PEAK_NITS,
    .edr_ceiling_x1000 = ASI_J516C_EDR_CEILING_X1000,
    .preferred_refresh_hz = ASI_J516C_PREFERRED_REFRESH_HZ,
    .crashlog_iova = 0u,
    .crashlog_size = 0u,
    .dart_t8020 = 0u,
};

const struct asi_dcp_board_config asi_dcp_board_j313 = {
    .board_id = ASI_DCP_BOARD_J313,
    .proto = ASI_DCP_PROTO_V27_2,
    .windows = {
        [ASI_DIRECT_DISP_0] = {ASI_J313_DISP_0_BASE, ASI_J313_DISP_0_LENGTH},
        [ASI_DIRECT_DISP_1] = {ASI_J313_DISP_1_BASE, ASI_J313_DISP_1_LENGTH},
        [ASI_DIRECT_DISP0_DART] = {ASI_J313_DISP0_DART_BASE,
                                 ASI_J313_DISP0_DART_LENGTH},
        [ASI_DIRECT_DCP_DART] = {ASI_J313_DCP_DART_BASE, ASI_J313_DCP_DART_LENGTH},
        [ASI_DIRECT_DISP_2] = {ASI_J313_DISP_2_BASE, ASI_J313_DISP_2_LENGTH},
        [ASI_DIRECT_DISP_3] = {ASI_J313_DISP_3_BASE, ASI_J313_DISP_3_LENGTH},
        [ASI_DIRECT_DISP_4] = {ASI_J313_DISP_4_BASE, ASI_J313_DISP_4_LENGTH},
    },
    .asc_offset = ASI_J313_ASC_OFFSET,
    .mailbox_offset = ASI_J313_MAILBOX_OFFSET,
    .sid_dcp = ASI_J313_DCP_SID,
    .sid_piodma = ASI_J313_PIODMA_SID,
    .sid_scanout = ASI_J313_SCANOUT_SID,
    .require_range_inv = 0u, /* T8020 DART: whole-SID STREAM_COMMAND INVALIDATE */
    .dva_base = ASI_J313_DVA_BASE,
    .arena_base = ASI_J313_ARENA_BASE,
    .arena_length = ASI_J313_ARENA_LENGTH,
    .d411_regs = {
        {ASI_J313_DISP_0_BASE, ASI_J313_DISP_0_LENGTH},
        {ASI_J313_DISP_1_BASE, ASI_J313_DISP_1_LENGTH},
        {ASI_J313_DISP_2_BASE, ASI_J313_DISP_2_LENGTH},
        {ASI_J313_DISP_3_BASE, ASI_J313_DISP_3_LENGTH},
        {ASI_J313_DISP_4_BASE, ASI_J313_DISP_4_LENGTH},
        {ASI_J313_BW_SCRATCH_REG_BASE, ASI_J313_BW_SCRATCH_REG_LENGTH},
        {ASI_J313_BW_DOORBELL_REG_BASE, ASI_J313_BW_DOORBELL_REG_LENGTH},
    },
    .d411_reg_count = 7u,
    .bw_scratch_addr = ASI_J313_BW_SCRATCH_BASE,
    /* v27.2 D003 leaves clock_request == 0 (Linux iomfb_v27.c dcp_v27_rt_bw_reply);
     * the PMGR doorbell window is passed via d411_regs[6]. */
    .bw_doorbell_addr = 0u,
    .clocks_hz = {ASI_J313_CLOCK0_HZ, 0u},
    .clock_count = 2u,
    .primary_slot = ASI_J313_PRIMARY_SLOT,
    .cursor_slot = ASI_J313_CURSOR_SLOT,
    .panel_width = ASI_J313_PANEL_WIDTH,
    .panel_height = ASI_J313_PANEL_HEIGHT,
    .panel_stride = ASI_J313_PANEL_STRIDE,
    .panel_width_mm = ASI_J313_PANEL_WIDTH_MM,
    .panel_height_mm = ASI_J313_PANEL_HEIGHT_MM,
    .panel_max_nits = ASI_J313_PANEL_MAX_NITS,
    .panel_peak_nits = ASI_J313_PANEL_PEAK_NITS,
    .edr_ceiling_x1000 = ASI_J313_EDR_CEILING_X1000,
    .preferred_refresh_hz = ASI_J313_PREFERRED_REFRESH_HZ,
    .crashlog_iova = 0u,
    .crashlog_size = 0u,
    .dart_t8020 = 1u,
};

const struct asi_dcp_board_config asi_dcp_board_j804 = {
    .board_id = ASI_DCP_BOARD_J804,
    .proto = ASI_DCP_PROTO_V27_2,
    .windows = {
        [ASI_DIRECT_DISP_0] = {ASI_J804_DISP_0_BASE, ASI_J804_DISP_0_LENGTH},
        [ASI_DIRECT_DISP_1] = {ASI_J804_DISP_1_BASE, ASI_J804_DISP_1_LENGTH},
        [ASI_DIRECT_DISP0_DART] = {ASI_J804_DISP0_DART_BASE,
                                 ASI_J804_DISP0_DART_LENGTH},
        [ASI_DIRECT_DCP_DART] = {ASI_J804_DCP_DART_BASE, ASI_J804_DCP_DART_LENGTH},
        [ASI_DIRECT_DISP_2] = {ASI_J804_DISP_2_BASE, ASI_J804_DISP_2_LENGTH},
        [ASI_DIRECT_DISP_3] = {ASI_J804_DISP_3_BASE, ASI_J804_DISP_3_LENGTH},
        [ASI_DIRECT_DISP_4] = {ASI_J804_DISP_4_BASE, ASI_J804_DISP_4_LENGTH},
    },
    .asc_offset = ASI_J804_ASC_OFFSET,
    .mailbox_offset = 0u,
    .sid_dcp = ASI_J804_DCP_SID,
    .sid_piodma = ASI_J804_PIODMA_SID,
    .sid_scanout = ASI_J804_SCANOUT_SID,
    .require_range_inv = 0u,
    .dva_base = ASI_J804_DVA_BASE,
    .arena_base = ASI_J804_ARENA_BASE,
    .arena_length = ASI_J804_ARENA_LENGTH,
    .d411_regs = {
        {ASI_J804_DISP_0_BASE, ASI_J804_DISP_0_LENGTH},
        {ASI_J804_DISP_1_BASE, ASI_J804_DISP_1_LENGTH},
        {ASI_J804_DISP_2_BASE, ASI_J804_DISP_2_LENGTH},
        {ASI_J804_DISP_3_BASE, ASI_J804_DISP_3_LENGTH},
        {ASI_J804_DISP_4_BASE, ASI_J804_DISP_4_LENGTH},
        {0u, 0u},
        {0u, 0u},
    },
    .d411_reg_count = 5u,
    .bw_scratch_addr = 0u,
    .bw_doorbell_addr = 0u,
    .clocks_hz = {UINT64_C(24000000), 0u},
    .clock_count = 1u,
    .primary_slot = 2u,
    .cursor_slot = 3u,
    .panel_width = ASI_J804_PANEL_WIDTH,
    .panel_height = ASI_J804_PANEL_HEIGHT,
    .panel_stride = ASI_J804_PANEL_STRIDE,
    .panel_width_mm = ASI_J804_PANEL_WIDTH_MM,
    .panel_height_mm = ASI_J804_PANEL_HEIGHT_MM,
    .panel_max_nits = ASI_J804_PANEL_MAX_NITS,
    .panel_peak_nits = ASI_J804_PANEL_PEAK_NITS,
    .edr_ceiling_x1000 = ASI_J804_EDR_CEILING_X1000,
    .preferred_refresh_hz = ASI_J804_PREFERRED_REFRESH_HZ,
    .crashlog_iova = 0u,
    .crashlog_size = 0u,
    .dart_t8020 = 0u,
    .dart_gen3 = 1u,
    .asc_v8_postoffice = 1u,
    .postoffice_mbox_pa = ASI_J804_POSTOFFICE_MBOX_BASE,
    .postoffice_mbox_length = ASI_J804_POSTOFFICE_MBOX_LENGTH,
};

#define ASI_T8132_BOARD_COMMON                                                \
    .proto = ASI_DCP_PROTO_V27_2,                                             \
    .windows = {                                                              \
        [ASI_DIRECT_DISP_0] = {ASI_T8132_DISP_0_BASE,                         \
                               ASI_T8132_DISP_0_LENGTH},                      \
        [ASI_DIRECT_DISP_1] = {ASI_T8132_DISP_1_BASE,                         \
                               ASI_T8132_DISP_1_LENGTH},                      \
        [ASI_DIRECT_DISP0_DART] = {ASI_T8132_DISP0_DART_BASE,                 \
                                   ASI_T8132_DISP0_DART_LENGTH},              \
        [ASI_DIRECT_DCP_DART] = {ASI_T8132_DCP_DART_BASE,                     \
                                 ASI_T8132_DCP_DART_LENGTH},                  \
        [ASI_DIRECT_DISP_2] = {ASI_T8132_DISP_2_BASE,                         \
                               ASI_T8132_DISP_2_LENGTH},                      \
        [ASI_DIRECT_DISP_3] = {ASI_T8132_DISP_3_BASE,                         \
                               ASI_T8132_DISP_3_LENGTH},                      \
        [ASI_DIRECT_DISP_4] = {ASI_T8132_DISP_4_BASE,                         \
                               ASI_T8132_DISP_4_LENGTH},                      \
    },                                                                        \
    .asc_offset = ASI_T8132_ASC_OFFSET,                                       \
    .mailbox_offset = ASI_T8132_MAILBOX_OFFSET,                               \
    .sid_dcp = ASI_T8132_DCP_SID,                                             \
    .sid_piodma = ASI_T8132_PIODMA_SID,                                       \
    .sid_scanout = ASI_T8132_SCANOUT_SID,                                     \
    .require_range_inv = 1u,                                                  \
    .dva_base = ASI_T8132_DVA_BASE,                                           \
    .arena_base = ASI_T8132_ARENA_BASE,                                       \
    .arena_length = ASI_T8132_ARENA_LENGTH,                                   \
    .d411_regs = {                                                            \
        {ASI_T8132_DISP_0_BASE, ASI_T8132_DISP_0_LENGTH},                     \
        {ASI_T8132_DISP_1_BASE, ASI_T8132_DISP_1_LENGTH},                     \
        {ASI_T8132_DISP_2_BASE, ASI_T8132_DISP_2_LENGTH},                     \
        {ASI_T8132_DISP_3_BASE, ASI_T8132_DISP_3_LENGTH},                     \
        {ASI_T8132_DISP_4_BASE, ASI_T8132_DISP_4_LENGTH},                     \
        {0u, 0u},                                                             \
        {0u, 0u},                                                             \
    },                                                                        \
    .d411_reg_count = 5u,                                                     \
    .bw_scratch_addr = 0u,                                                    \
    .bw_doorbell_addr = 0u,                                                   \
    .clocks_hz = {ASI_T8132_CLOCK0_HZ, 0u},                                   \
    .clock_count = 1u,                                                        \
    .primary_slot = ASI_T8132_PRIMARY_SLOT,                                   \
    .cursor_slot = ASI_T8132_CURSOR_SLOT,                                     \
    .crashlog_iova = 0u,                                                      \
    .crashlog_size = 0u

const struct asi_dcp_board_config asi_dcp_board_j713 = {
    .board_id = ASI_DCP_BOARD_J713,
    ASI_T8132_BOARD_COMMON,
    .panel_width = ASI_J713_PANEL_WIDTH,
    .panel_height = ASI_J713_PANEL_HEIGHT,
    .panel_stride = ASI_J713_PANEL_STRIDE,
    .panel_width_mm = ASI_J713_PANEL_WIDTH_MM,
    .panel_height_mm = ASI_J713_PANEL_HEIGHT_MM,
    .panel_max_nits = ASI_J713_PANEL_MAX_NITS,
    .panel_peak_nits = ASI_J713_PANEL_PEAK_NITS,
    .edr_ceiling_x1000 = ASI_J713_EDR_CEILING_X1000,
    .preferred_refresh_hz = ASI_J713_PREFERRED_REFRESH_HZ,
};

const struct asi_dcp_board_config asi_dcp_board_j715 = {
    .board_id = ASI_DCP_BOARD_J715,
    ASI_T8132_BOARD_COMMON,
    .panel_width = ASI_J715_PANEL_WIDTH,
    .panel_height = ASI_J715_PANEL_HEIGHT,
    .panel_stride = ASI_J715_PANEL_STRIDE,
    .panel_width_mm = ASI_J715_PANEL_WIDTH_MM,
    .panel_height_mm = ASI_J715_PANEL_HEIGHT_MM,
    .panel_max_nits = ASI_J715_PANEL_MAX_NITS,
    .panel_peak_nits = ASI_J715_PANEL_PEAK_NITS,
    .edr_ceiling_x1000 = ASI_J715_EDR_CEILING_X1000,
    .preferred_refresh_hz = ASI_J715_PREFERRED_REFRESH_HZ,
};

const struct asi_dcp_board_config asi_dcp_board_j604 = {
    .board_id = ASI_DCP_BOARD_J604,
    ASI_T8132_BOARD_COMMON,
    .panel_width = ASI_J604_PANEL_WIDTH,
    .panel_height = ASI_J604_PANEL_HEIGHT,
    .panel_stride = ASI_J604_PANEL_STRIDE,
    .panel_width_mm = ASI_J604_PANEL_WIDTH_MM,
    .panel_height_mm = ASI_J604_PANEL_HEIGHT_MM,
    .panel_max_nits = ASI_J604_PANEL_MAX_NITS,
    .panel_peak_nits = ASI_J604_PANEL_PEAK_NITS,
    .edr_ceiling_x1000 = ASI_J604_EDR_CEILING_X1000,
    .preferred_refresh_hz = ASI_J604_PREFERRED_REFRESH_HZ,
};

#define ASI_T604X_BOARD_COMMON                                                \
    .proto = ASI_DCP_PROTO_V27_2,                                             \
    .windows = {                                                              \
        [ASI_DIRECT_DISP_0] = {ASI_T604X_DISP_0_BASE,                         \
                               ASI_T604X_DISP_0_LENGTH},                      \
        [ASI_DIRECT_DISP_1] = {ASI_T604X_DISP_1_BASE,                         \
                               ASI_T604X_DISP_1_LENGTH},                      \
        [ASI_DIRECT_DISP0_DART] = {ASI_T604X_DISP0_DART_BASE,                 \
                                   ASI_T604X_DISP0_DART_LENGTH},              \
        [ASI_DIRECT_DCP_DART] = {ASI_T604X_DCP_DART_BASE,                     \
                                 ASI_T604X_DCP_DART_LENGTH},                  \
        [ASI_DIRECT_DISP_2] = {ASI_T604X_DISP_2_BASE,                         \
                               ASI_T604X_DISP_2_LENGTH},                      \
        [ASI_DIRECT_DISP_3] = {ASI_T604X_DISP_3_BASE,                         \
                               ASI_T604X_DISP_3_LENGTH},                      \
        [ASI_DIRECT_DISP_4] = {ASI_T604X_DISP_4_BASE,                         \
                               ASI_T604X_DISP_4_LENGTH},                      \
    },                                                                        \
    .asc_offset = ASI_T604X_ASC_OFFSET,                                       \
    .mailbox_offset = ASI_T604X_MAILBOX_OFFSET,                               \
    .sid_dcp = ASI_T604X_DCP_SID,                                             \
    .sid_piodma = ASI_T604X_PIODMA_SID,                                       \
    .sid_scanout = ASI_T604X_SCANOUT_SID,                                     \
    .require_range_inv = 1u,                                                  \
    .dva_base = ASI_T604X_DVA_BASE,                                           \
    .arena_base = ASI_T604X_ARENA_BASE,                                       \
    .arena_length = ASI_T604X_ARENA_LENGTH,                                   \
    .d411_regs = {                                                            \
        {ASI_T604X_DISP_0_BASE, ASI_T604X_DISP_0_D411_LENGTH},                \
        {ASI_T604X_DISP_1_BASE, ASI_T604X_DISP_1_LENGTH},                     \
        {ASI_T604X_DISP_2_BASE, ASI_T604X_DISP_2_LENGTH},                     \
        {ASI_T604X_DISP_3_BASE, ASI_T604X_DISP_3_LENGTH},                     \
        {ASI_T604X_DISP_4_BASE, ASI_T604X_DISP_4_LENGTH},                     \
        {0u, 0u},                                                             \
        {0u, 0u},                                                             \
    },                                                                        \
    .d411_reg_count = 5u,                                                     \
    .bw_scratch_addr = ASI_T604X_BW_SCRATCH_BASE,                             \
    .bw_doorbell_addr = 0u,                                                   \
    .clocks_hz = {ASI_T604X_CLOCK0_HZ, 0u},                                   \
    .clock_count = 2u,                                                        \
    .primary_slot = ASI_T604X_PRIMARY_SLOT,                                   \
    .cursor_slot = ASI_T604X_CURSOR_SLOT,                                     \
    .crashlog_iova = 0u,                                                      \
    .crashlog_size = 0u

const struct asi_dcp_board_config asi_dcp_board_j614s = {
    .board_id = ASI_DCP_BOARD_J614S,
    ASI_T604X_BOARD_COMMON,
    .panel_width = ASI_J614_PANEL_WIDTH,
    .panel_height = ASI_J614_PANEL_HEIGHT,
    .panel_stride = ASI_J614_PANEL_STRIDE,
    .panel_width_mm = ASI_J614_PANEL_WIDTH_MM,
    .panel_height_mm = ASI_J614_PANEL_HEIGHT_MM,
    .panel_max_nits = ASI_J614_PANEL_MAX_NITS,
    .panel_peak_nits = ASI_J614_PANEL_PEAK_NITS,
    .edr_ceiling_x1000 = ASI_J614_EDR_CEILING_X1000,
    .preferred_refresh_hz = ASI_J614_PREFERRED_REFRESH_HZ,
};

const struct asi_dcp_board_config asi_dcp_board_j616s = {
    .board_id = ASI_DCP_BOARD_J616S,
    ASI_T604X_BOARD_COMMON,
    .panel_width = ASI_J616_PANEL_WIDTH,
    .panel_height = ASI_J616_PANEL_HEIGHT,
    .panel_stride = ASI_J616_PANEL_STRIDE,
    .panel_width_mm = ASI_J616S_PANEL_WIDTH_MM,
    .panel_height_mm = ASI_J616_PANEL_HEIGHT_MM,
    .panel_max_nits = ASI_J616_PANEL_MAX_NITS,
    .panel_peak_nits = ASI_J616_PANEL_PEAK_NITS,
    .edr_ceiling_x1000 = ASI_J616_EDR_CEILING_X1000,
    .preferred_refresh_hz = ASI_J616_PREFERRED_REFRESH_HZ,
};

const struct asi_dcp_board_config asi_dcp_board_j614c = {
    .board_id = ASI_DCP_BOARD_J614C,
    ASI_T604X_BOARD_COMMON,
    .panel_width = ASI_J614_PANEL_WIDTH,
    .panel_height = ASI_J614_PANEL_HEIGHT,
    .panel_stride = ASI_J614_PANEL_STRIDE,
    .panel_width_mm = ASI_J614_PANEL_WIDTH_MM,
    .panel_height_mm = ASI_J614_PANEL_HEIGHT_MM,
    .panel_max_nits = ASI_J614_PANEL_MAX_NITS,
    .panel_peak_nits = ASI_J614_PANEL_PEAK_NITS,
    .edr_ceiling_x1000 = ASI_J614_EDR_CEILING_X1000,
    .preferred_refresh_hz = ASI_J614_PREFERRED_REFRESH_HZ,
};

const struct asi_dcp_board_config asi_dcp_board_j616c = {
    .board_id = ASI_DCP_BOARD_J616C,
    ASI_T604X_BOARD_COMMON,
    .panel_width = ASI_J616_PANEL_WIDTH,
    .panel_height = ASI_J616_PANEL_HEIGHT,
    .panel_stride = ASI_J616_PANEL_STRIDE,
    .panel_width_mm = ASI_J616C_PANEL_WIDTH_MM,
    .panel_height_mm = ASI_J616_PANEL_HEIGHT_MM,
    .panel_max_nits = ASI_J616_PANEL_MAX_NITS,
    .panel_peak_nits = ASI_J616_PANEL_PEAK_NITS,
    .edr_ceiling_x1000 = ASI_J616_EDR_CEILING_X1000,
    .preferred_refresh_hz = ASI_J616_PREFERRED_REFRESH_HZ,
};

const struct asi_dcp_board_config asi_dcp_board_j714s = {
    .board_id = ASI_DCP_BOARD_J714S,
    .proto = ASI_DCP_PROTO_V27_2,
    .windows = {
        [ASI_DIRECT_DISP_0] = {ASI_J714S_DISP_0_BASE, ASI_J714S_DISP_0_LENGTH},
        [ASI_DIRECT_DISP_1] = {ASI_J714S_DISP_1_BASE, ASI_J714S_DISP_1_LENGTH},
        [ASI_DIRECT_DISP0_DART] = {ASI_J714S_DISP0_DART_BASE,
                                 ASI_J714S_DISP0_DART_LENGTH},
        [ASI_DIRECT_DCP_DART] = {ASI_J714S_DCP_DART_BASE, ASI_J714S_DCP_DART_LENGTH},
        [ASI_DIRECT_DISP_2] = {ASI_J714S_DISP_2_BASE, ASI_J714S_DISP_2_LENGTH},
        [ASI_DIRECT_DISP_3] = {ASI_J714S_DISP_3_BASE, ASI_J714S_DISP_3_LENGTH},
        [ASI_DIRECT_DISP_4] = {ASI_J714S_DISP_4_BASE, ASI_J714S_DISP_4_LENGTH},
    },
    .asc_offset = ASI_J714S_ASC_OFFSET,
    .mailbox_offset = ASI_J714S_MAILBOX_OFFSET,
    .sid_dcp = ASI_J714S_DCP_SID,
    .sid_piodma = ASI_J714S_PIODMA_SID,
    .sid_scanout = ASI_J714S_SCANOUT_SID,
    .require_range_inv = 1u,
    .dva_base = ASI_J714S_DVA_BASE,
    .arena_base = ASI_J714S_ARENA_BASE,
    .arena_length = ASI_J714S_ARENA_LENGTH,
    .d411_regs = {
        {ASI_J714S_DISP_0_BASE, ASI_J714S_DISP_0_D411_LENGTH},
        {ASI_J714S_DISP_1_BASE, ASI_J714S_DISP_1_LENGTH},
        {ASI_J714S_DISP_2_BASE, ASI_J714S_DISP_2_LENGTH},
        {ASI_J714S_DISP_3_BASE, ASI_J714S_DISP_3_LENGTH},
        {ASI_J714S_DISP_4_BASE, ASI_J714S_DISP_4_LENGTH},
        {ASI_J714S_BW_SCRATCH_BASE, 8u},
        {0u, 0u},
    },
    .d411_reg_count = 6u,
    .bw_scratch_addr = ASI_J714S_BW_SCRATCH_BASE,
    .bw_doorbell_addr = 0u,
    .clocks_hz = {UINT64_C(24000000), 0u},
    .clock_count = 1u,
    .primary_slot = ASI_J714S_PRIMARY_SLOT,
    .cursor_slot = ASI_J714S_CURSOR_SLOT,
    .panel_width = ASI_J714S_PANEL_WIDTH,
    .panel_height = ASI_J714S_PANEL_HEIGHT,
    .panel_stride = ASI_J714S_PANEL_STRIDE,
    .panel_width_mm = ASI_J714S_PANEL_WIDTH_MM,
    .panel_height_mm = ASI_J714S_PANEL_HEIGHT_MM,
    .panel_max_nits = ASI_J714S_PANEL_MAX_NITS,
    .panel_peak_nits = ASI_J714S_PANEL_PEAK_NITS,
    .edr_ceiling_x1000 = ASI_J714S_EDR_CEILING_X1000,
    .preferred_refresh_hz = ASI_J714S_PREFERRED_REFRESH_HZ,
    .crashlog_iova = 0u,
    .crashlog_size = 0u,
    .dart_four_level = 1u,
};

const struct asi_dcp_board_config *asi_dcp_board_lookup(uint32_t board_id)
{
    if (board_id == ASI_DCP_BOARD_J813)
        return &asi_dcp_board_j813;
    if (board_id == ASI_DCP_BOARD_J815)
        return &asi_dcp_board_j815;
    if (board_id == ASI_DCP_BOARD_J516C)
        return &asi_dcp_board_j516c;
    if (board_id == ASI_DCP_BOARD_J514S)
        return &asi_dcp_board_j514s;
    if (board_id == ASI_DCP_BOARD_J313)
        return &asi_dcp_board_j313;
    if (board_id == ASI_DCP_BOARD_J804)
        return &asi_dcp_board_j804;
    if (board_id == ASI_DCP_BOARD_J713)
        return &asi_dcp_board_j713;
    if (board_id == ASI_DCP_BOARD_J715)
        return &asi_dcp_board_j715;
    if (board_id == ASI_DCP_BOARD_J604)
        return &asi_dcp_board_j604;
    if (board_id == ASI_DCP_BOARD_J614S)
        return &asi_dcp_board_j614s;
    if (board_id == ASI_DCP_BOARD_J616S)
        return &asi_dcp_board_j616s;
    if (board_id == ASI_DCP_BOARD_J614C)
        return &asi_dcp_board_j614c;
    if (board_id == ASI_DCP_BOARD_J616C)
        return &asi_dcp_board_j616c;
    if (board_id == ASI_DCP_BOARD_J516S)
        return &asi_dcp_board_j516s;
    if (board_id == ASI_DCP_BOARD_J514C)
        return &asi_dcp_board_j514c;
    if (board_id == ASI_DCP_BOARD_J514M)
        return &asi_dcp_board_j514m;
    if (board_id == ASI_DCP_BOARD_J516M)
        return &asi_dcp_board_j516m;
    if (board_id == ASI_DCP_BOARD_J704)
        return &asi_dcp_board_j704;
    if (board_id == ASI_DCP_BOARD_J714S)
        return &asi_dcp_board_j714s;
    return NULL;
}

const struct asi_dcp_board_config *asi_dcp_board_resolve_handover(
    uint32_t handover_board_id,
    const struct asi_dcp_board_config *family_board)
{
    const struct asi_dcp_board_config *board;

    if (family_board == NULL)
        return NULL;
    if (handover_board_id == ASI_DCP_BOARD_DYNAMIC ||
        family_board->board_id == ASI_DCP_BOARD_DYNAMIC) {
        if (handover_board_id != ASI_DCP_BOARD_DYNAMIC ||
            family_board->board_id != ASI_DCP_BOARD_DYNAMIC)
            return NULL;
        board = family_board;
    } else {
        board = asi_dcp_board_lookup(handover_board_id);
    }
    if (board == NULL)
        return NULL;
    if (memcmp(board->windows, family_board->windows,
               sizeof(board->windows)) != 0)
        return NULL;
    return board;
}

static bool asi_dcp_target_eq_ci(const char *raw, size_t raw_len,
                                 const char *lower_name)
{
    size_t i;

    for (i = 0; lower_name[i] != '\0'; ++i) {
        char c;

        if (i >= raw_len)
            return false;
        c = raw[i];
        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
        if (c != lower_name[i])
            return false;
    }
    return i == raw_len;
}

const struct asi_dcp_board_config *asi_dcp_board_lookup_by_target_type(
    const char *target_type,
    const struct asi_dcp_board_config *window_family)
{
    static const struct {
        const char *name;
        const struct asi_dcp_board_config *board;
    } kTargets[] = {
        { "j813",  &asi_dcp_board_j813  },
        { "j815",  &asi_dcp_board_j815  },
        { "j704",  &asi_dcp_board_j704  },
        { "j516c", &asi_dcp_board_j516c },
        { "j514c", &asi_dcp_board_j514c },
        { "j514m", &asi_dcp_board_j514m },
        { "j516m", &asi_dcp_board_j516m },
        { "j514s", &asi_dcp_board_j514s },
        { "j516s", &asi_dcp_board_j516s },
        { "j313",  &asi_dcp_board_j313  },
        { "j804",  &asi_dcp_board_j804  },
        { "j713",  &asi_dcp_board_j713  },
        { "j715",  &asi_dcp_board_j715  },
        { "j604",  &asi_dcp_board_j604  },
        { "j614s", &asi_dcp_board_j614s },
        { "j616s", &asi_dcp_board_j616s },
        { "j614c", &asi_dcp_board_j614c },
        { "j616c", &asi_dcp_board_j616c },
        { "j714s", &asi_dcp_board_j714s },
    };
    size_t len;
    size_t i;

    if (target_type == NULL || target_type[0] == '\0')
        return NULL;
    len = strlen(target_type);
    if (len > 2u &&
        (target_type[len - 2u] == 'A' || target_type[len - 2u] == 'a') &&
        (target_type[len - 1u] == 'P' || target_type[len - 1u] == 'p')) {
        len -= 2u;
    }
    for (i = 0; i < sizeof(kTargets) / sizeof(kTargets[0]); ++i) {
        if (!asi_dcp_target_eq_ci(target_type, len, kTargets[i].name))
            continue;
        if (window_family != NULL &&
            kTargets[i].board->windows[ASI_DIRECT_DISP_0].start !=
                window_family->windows[ASI_DIRECT_DISP_0].start)
            return NULL;
        return kTargets[i].board;
    }
    return NULL;
}

const struct asi_dcp_board_config *asi_dcp_board_detect_from_windows(
    const struct asi_direct_range *memory, size_t memory_count)
{
    struct asi_direct_range tmp[ASI_DIRECT_RESOURCE_COUNT];
    if (memory == NULL || memory_count != ASI_DIRECT_RESOURCE_COUNT)
        return NULL;
    if (asi_direct_resources_validate_ex(&asi_dcp_board_j813, memory,
                                       memory_count, 0, tmp) == ASI_DIRECT_OK)
        return &asi_dcp_board_j813;
    if (asi_direct_resources_validate_ex(&asi_dcp_board_j516c, memory,
                                       memory_count, 0, tmp) == ASI_DIRECT_OK)
        return &asi_dcp_board_j516c;
    if (asi_direct_resources_validate_ex(&asi_dcp_board_j514s, memory,
                                       memory_count, 0, tmp) == ASI_DIRECT_OK)
        return &asi_dcp_board_j514s;
    if (asi_direct_resources_validate_ex(&asi_dcp_board_j313, memory,
                                       memory_count, 0, tmp) == ASI_DIRECT_OK)
        return &asi_dcp_board_j313;
    if (asi_direct_resources_validate_ex(&asi_dcp_board_j804, memory,
                                       memory_count, 0, tmp) == ASI_DIRECT_OK)
        return &asi_dcp_board_j804;
    if (asi_direct_resources_validate_ex(&asi_dcp_board_j713, memory,
                                       memory_count, 0, tmp) == ASI_DIRECT_OK)
        return &asi_dcp_board_j713;
    if (asi_direct_resources_validate_ex(&asi_dcp_board_j614s, memory,
                                       memory_count, 0, tmp) == ASI_DIRECT_OK)
        return &asi_dcp_board_j614s;
    if (asi_direct_resources_validate_ex(&asi_dcp_board_j714s, memory,
                                       memory_count, 0, tmp) == ASI_DIRECT_OK)
        return &asi_dcp_board_j714s;
    return NULL;
}

static uint32_t asi_dcp_gpu_gen_from_chip_id(uint32_t chip_id)
{
    switch (chip_id) {
    case 0x8103u:
    case 0x6000u:
    case 0x6001u:
    case 0x6002u:
        return 13u;
    case 0x8112u:
    case 0x6020u:
    case 0x6021u:
    case 0x6022u:
        return 14u;
    case 0x8122u:
    case 0x6030u:
    case 0x6031u:
    case 0x6034u:
        return 15u;
    case 0x8132u:
    case 0x6040u:
    case 0x6041u:
        return 16u;
    case 0x8140u:
    case 0x8142u:
    case 0x6050u:
    case 0x6051u:
    case 0x6052u:
        return 17u;
    case 0x8152u:
        return 18u;
    default:
        return 0u;
    }
}

static uint32_t asi_dcp_adt_dart_kind(const uint8_t *prop_val,
                                      uint32_t prop_size)
{
    if (AppleAdtCompatListContains(prop_val, prop_size, "dart,gen3"))
        return ASI_DCP_DART_GEN3;
    if (AppleAdtCompatListContains(prop_val, prop_size, "dart,t8020"))
        return ASI_DCP_DART_T8020;
    if (AppleAdtCompatListContains(prop_val, prop_size, "dart,t6000"))
        return ASI_DCP_DART_T6000;
    if (AppleAdtCompatListContains(prop_val, prop_size, "dart,t8110"))
        return ASI_DCP_DART_T8110;
    return ASI_DCP_DART_UNKNOWN;
}

static int asi_dcp_adt_parse_bool(const uint8_t *prop_val, uint32_t prop_size)
{
    if (prop_val == NULL)
        return -1;
    if (prop_size == 4u)
        return AppleAdtRd32(prop_val) != 0u ? 1 : 0;
    if (prop_size == 5u && memcmp(prop_val, "true", 5u) == 0)
        return 1;
    if (prop_size == 6u && memcmp(prop_val, "false", 6u) == 0)
        return 0;
    return -1;
}

struct asi_dcp_adt_walk_ctx {
    APPLE_ADT_ARMIO_ROOT root;
    uint8_t has_disp0;
    uint8_t has_dcp;
    uint8_t dcp_used_primary;
    uint8_t has_dart_dcp;
    uint8_t dart_dcp_used_primary;
    uint8_t has_dart_disp0;

    uint8_t has_disp0_reg0_len;
    uint64_t disp0_reg0_len;

    uint8_t dcp_is_asc_v8;
    uint8_t dcp_bad_v8_prop;
    uint8_t dcp_has_reg0;
    uint64_t dcp_reg0_bus;
    uint64_t dcp_reg0_size;
    uint8_t dcp_has_reg2;
    uint64_t dcp_reg2_bus;
    uint64_t dcp_reg2_size;
    uint32_t dcp_mbox_num;
    int dcp_using_postoffice;
    int dcp_using_alias;

    uint32_t dart_dcp_kind;
    uint32_t dart_disp0_kind;
    uint8_t has_dcp_vm_base;
    uint64_t dcp_vm_base;
    uint8_t has_dart_dcp_sid;
    uint8_t dart_dcp_sid;
    uint8_t has_mapper_dcp_sid;
    uint8_t mapper_dcp_sid;
    uint8_t has_sid_scanout;
    uint8_t sid_scanout;
    uint8_t has_sid_piodma;
    uint8_t sid_piodma;
    uint8_t has_dcp_flush_by_dva;
    uint8_t dcp_flush_by_dva;
    uint8_t has_disp0_flush_by_dva;
    uint8_t disp0_flush_by_dva;

    uint8_t has_crashlog;
    uint64_t crashlog_iova;
    uint32_t crashlog_size;
};

static int asi_dcp_adt_walk_cb(
    const char *const *path,
    const uint32_t *path_len,
    uint32_t depth,
    const char *prop_name,
    const uint8_t *prop_val,
    uint32_t prop_size,
    uint32_t prop_raw_size,
    void *user_ctx)
{
    struct asi_dcp_adt_walk_ctx *w = (struct asi_dcp_adt_walk_ctx *)user_ctx;
    (void)prop_raw_size;

    if (depth == 1u) {
        (void)AppleAdtHandleArmIoRootProp(&w->root, path, path_len, depth,
                                          prop_name, prop_val, prop_size);
        return 1;
    }
    if (depth < 2u || !AppleAdtStrEq(path[1], path_len[1], "arm-io"))
        return 1;

    if (depth == 2u) {
        if (AppleAdtStrEq(path[2], path_len[2], "disp0")) {
            w->has_disp0 = 1u;
            if (AppleAdtStrEq(prop_name, 32u, "reg") && prop_size >= 16u) {
                uint64_t bus[1], sz[1];
                if (AppleAdtParseRegPairs(prop_val, prop_size, bus, sz, 1u) >= 1u &&
                    sz[0] >= UINT64_C(0x4000) && sz[0] <= UINT64_C(0x10000000)) {
                    w->disp0_reg0_len = sz[0];
                    w->has_disp0_reg0_len = 1u;
                }
            }
            return 1;
        }
        if (AppleAdtStrEq(path[2], path_len[2], "dcp") ||
            (!w->dcp_used_primary &&
             AppleAdtStrEq(path[2], path_len[2], "dcp0"))) {
            if (AppleAdtStrEq(path[2], path_len[2], "dcp") &&
                !w->dcp_used_primary) {
                w->dcp_used_primary = 1u;
                w->dcp_is_asc_v8 = 0u;
                w->dcp_bad_v8_prop = 0u;
                w->dcp_has_reg0 = 0u;
                w->dcp_has_reg2 = 0u;
                w->dcp_mbox_num = 0u;
                w->dcp_using_postoffice = 0;
                w->dcp_using_alias = 0;
            }
            w->has_dcp = 1u;
            if (AppleAdtStrEq(prop_name, 32u, "compatible")) {
                if (AppleAdtCompatListContains(prop_val, prop_size,
                                               "iop,ascwrap-v8") ||
                    AppleAdtCompatListContains(prop_val, prop_size,
                                               "iop-sep,ascwrap-v8")) {
                    w->dcp_is_asc_v8 = 1u;
                }
            } else if (AppleAdtStrEq(prop_name, 32u, "reg") &&
                       prop_size >= 16u) {
                uint64_t bus[3], sz[3];
                uint32_t n = AppleAdtParseRegPairs(prop_val, prop_size, bus,
                                                   sz, 3u);
                if (n >= 1u && sz[0] != 0u) {
                    w->dcp_reg0_bus = bus[0];
                    w->dcp_reg0_size = sz[0];
                    w->dcp_has_reg0 = 1u;
                }
                if (n >= 3u && sz[2] != 0u) {
                    w->dcp_reg2_bus = bus[2];
                    w->dcp_reg2_size = sz[2];
                    w->dcp_has_reg2 = 1u;
                }
            } else if (AppleAdtStrEq(prop_name, 32u, "msgbox-mailbox-num")) {
                if (prop_size != 4u)
                    w->dcp_bad_v8_prop = 1u;
                else
                    w->dcp_mbox_num = AppleAdtRd32(prop_val);
            } else if (AppleAdtStrEq(prop_name, 32u,
                                     "msgbox-using-postoffice")) {
                int v = asi_dcp_adt_parse_bool(prop_val, prop_size);
                if (v < 0)
                    w->dcp_bad_v8_prop = 1u;
                else
                    w->dcp_using_postoffice = v;
            } else if (AppleAdtStrEq(prop_name, 32u, "msgbox-using-alias")) {
                int v = asi_dcp_adt_parse_bool(prop_val, prop_size);
                if (v < 0)
                    w->dcp_bad_v8_prop = 1u;
                else
                    w->dcp_using_alias = v;
            }
            return 1;
        }
        if (AppleAdtStrEq(path[2], path_len[2], "dart-dcp") ||
            (!w->dart_dcp_used_primary &&
             AppleAdtStrEq(path[2], path_len[2], "dart-dcp0"))) {
            if (AppleAdtStrEq(path[2], path_len[2], "dart-dcp") &&
                !w->dart_dcp_used_primary) {
                w->dart_dcp_used_primary = 1u;
                w->dart_dcp_kind = ASI_DCP_DART_UNKNOWN;
                w->has_dcp_vm_base = 0u;
                w->has_dart_dcp_sid = 0u;
                w->has_dcp_flush_by_dva = 0u;
            }
            w->has_dart_dcp = 1u;
            if (AppleAdtStrEq(prop_name, 32u, "compatible")) {
                w->dart_dcp_kind = asi_dcp_adt_dart_kind(prop_val, prop_size);
            } else if (AppleAdtStrEq(prop_name, 32u, "vm-base")) {
                if (prop_size == 4u) {
                    w->dcp_vm_base = (uint64_t)AppleAdtRd32(prop_val);
                    w->has_dcp_vm_base = 1u;
                } else if (prop_size == 8u) {
                    w->dcp_vm_base = AppleAdtRd64(prop_val);
                    w->has_dcp_vm_base = 1u;
                }
            } else if (AppleAdtStrEq(prop_name, 32u, "sid") &&
                       prop_size == 4u) {
                uint32_t sid = AppleAdtRd32(prop_val);
                if (sid <= 255u) {
                    w->dart_dcp_sid = (uint8_t)sid;
                    w->has_dart_dcp_sid = 1u;
                }
            } else if (AppleAdtStrEq(prop_name, 32u, "flush-by-dva") &&
                       prop_size == 4u) {
                w->dcp_flush_by_dva = AppleAdtRd32(prop_val) != 0u ? 1u : 0u;
                w->has_dcp_flush_by_dva = 1u;
            }
            return 1;
        }
        if (AppleAdtStrEq(path[2], path_len[2], "dart-disp0")) {
            w->has_dart_disp0 = 1u;
            if (AppleAdtStrEq(prop_name, 32u, "compatible")) {
                w->dart_disp0_kind = asi_dcp_adt_dart_kind(prop_val, prop_size);
            } else if (AppleAdtStrEq(prop_name, 32u, "flush-by-dva") &&
                       prop_size == 4u) {
                w->disp0_flush_by_dva = AppleAdtRd32(prop_val) != 0u ? 1u : 0u;
                w->has_disp0_flush_by_dva = 1u;
            }
            return 1;
        }
        return 1;
    }

    if (depth == 3u) {
        if ((AppleAdtStrEq(path[2], path_len[2], "dart-dcp") ||
             (!w->dart_dcp_used_primary &&
              AppleAdtStrEq(path[2], path_len[2], "dart-dcp0"))) &&
            (AppleAdtStrEq(path[3], path_len[3], "mapper-dcp") ||
             AppleAdtStrEq(path[3], path_len[3], "mapper-dcp0")) &&
            AppleAdtStrEq(prop_name, 32u, "reg") && prop_size >= 4u) {
            uint32_t sid = AppleAdtRd32(prop_val);
            if (sid <= 255u) {
                w->mapper_dcp_sid = (uint8_t)sid;
                w->has_mapper_dcp_sid = 1u;
            }
        } else if (AppleAdtStrEq(path[2], path_len[2], "dart-disp0") &&
                   AppleAdtStrEq(prop_name, 32u, "reg") && prop_size >= 4u) {
            uint32_t sid = AppleAdtRd32(prop_val);
            if (sid <= 255u) {
                if (AppleAdtStrEq(path[3], path_len[3], "mapper-disp0")) {
                    w->sid_scanout = (uint8_t)sid;
                    w->has_sid_scanout = 1u;
                } else if (AppleAdtStrEq(path[3], path_len[3],
                                         "mapper-disp0-piodma") ||
                           AppleAdtStrEq(path[3], path_len[3],
                                         "mapper-piodma")) {
                    w->sid_piodma = (uint8_t)sid;
                    w->has_sid_piodma = 1u;
                }
            }
        } else if ((AppleAdtStrEq(path[2], path_len[2], "dcp") ||
                    (!w->dcp_used_primary &&
                     AppleAdtStrEq(path[2], path_len[2], "dcp0"))) &&
                   (AppleAdtStrEq(path[3], path_len[3], "iop-dcp-nub") ||
                    AppleAdtStrEq(path[3], path_len[3], "iop-dcp0-nub")) &&
                   AppleAdtStrEq(prop_name, 32u, "crashlog-region") &&
                   prop_size >= 16u) {
            uint64_t cl_iova = AppleAdtRd64(prop_val + 0u);
            uint64_t cl_size = AppleAdtRd64(prop_val + 8u);
            if (cl_iova != 0u && cl_size >= UINT64_C(0x1000) &&
                cl_size <= UINT64_C(0x200000) &&
                ((cl_iova | cl_size) & UINT64_C(0xfff)) == 0u) {
                w->crashlog_iova = cl_iova;
                w->crashlog_size = (uint32_t)cl_size;
                w->has_crashlog = 1u;
            }
        }
    }
    return 1;
}

bool asi_dcp_dynamic_hints_from_adt(const uint8_t *adt_bytes,
                                    uint32_t adt_size,
                                    struct asi_dcp_dynamic_hints *hints)
{
    struct asi_dcp_adt_walk_ctx w;
    uint32_t chip_id;
    uint32_t dart_kind;

    if (hints == NULL)
        return false;
    memset(hints, 0, sizeof(*hints));
    if (adt_bytes == NULL || adt_size < 64u)
        return false;

    memset(&w, 0, sizeof(w));
    if (!AppleAdtWalkProps(adt_bytes, adt_size, asi_dcp_adt_walk_cb, &w))
        return false;

    chip_id = AppleAdtRootChipId(&w.root);
    if (chip_id == 0u || chip_id == 0x6032u)
        return false;
    if (!w.has_disp0 || !w.has_dcp || !w.has_dart_disp0 || !w.has_dart_dcp)
        return false;

    if (w.dart_dcp_kind != ASI_DCP_DART_UNKNOWN &&
        w.dart_disp0_kind != ASI_DCP_DART_UNKNOWN &&
        w.dart_dcp_kind != w.dart_disp0_kind) {
        return false;
    }
    dart_kind = w.dart_dcp_kind != ASI_DCP_DART_UNKNOWN ? w.dart_dcp_kind
                                                        : w.dart_disp0_kind;

    hints->chip_id = chip_id;
    hints->gpu_gen = asi_dcp_gpu_gen_from_chip_id(chip_id);
    hints->dart_kind = dart_kind;

    if (w.has_disp0_reg0_len) {
        hints->has_d411_disp0_length = 1u;
        hints->d411_disp0_length = w.disp0_reg0_len;
    }
    if (w.dcp_has_reg0) {
        hints->asc_pa = AppleAdtTranslateArmIoAddr(
            w.root.Ranges, w.root.RangeCount, w.dcp_reg0_bus, w.dcp_reg0_size);
        hints->has_asc_pa = hints->asc_pa != 0u ? 1u : 0u;
    }
    if (w.dcp_is_asc_v8) {
        uint64_t msgbox_pa;
        uint64_t off;
        if (w.dcp_bad_v8_prop || !w.dcp_has_reg2 ||
            w.dcp_reg2_size < UINT64_C(0x80)) {
            memset(hints, 0, sizeof(*hints));
            return false;
        }
        off = (UINT64_C(2) * (uint64_t)w.dcp_mbox_num +
               (w.dcp_using_postoffice ? 0u : 1u)) *
              UINT64_C(0x80);
        if (!w.dcp_using_alias)
            off += UINT64_C(0x10000);
        msgbox_pa = AppleAdtTranslateArmIoAddr(
            w.root.Ranges, w.root.RangeCount, w.dcp_reg2_bus, w.dcp_reg2_size);
        if (msgbox_pa == 0u || off > w.dcp_reg2_size - UINT64_C(0x80) ||
            msgbox_pa > UINT64_MAX - off - UINT64_C(0x80)) {
            memset(hints, 0, sizeof(*hints));
            return false;
        }
        hints->has_postoffice = 1u;
        hints->asc_v8_postoffice = 1u;
        hints->postoffice_mbox_pa = msgbox_pa + off;
        hints->postoffice_mbox_length = 0x80u;
    } else {
        hints->has_postoffice = 1u;
        hints->asc_v8_postoffice = 0u;
    }

    if (w.has_dcp_vm_base) {
        hints->has_dva_base = 1u;
        hints->dva_base = w.dcp_vm_base;
    }
    if (w.has_mapper_dcp_sid) {
        hints->has_sid_dcp = 1u;
        hints->sid_dcp = w.mapper_dcp_sid;
    } else if (w.has_dart_dcp_sid) {
        hints->has_sid_dcp = 1u;
        hints->sid_dcp = w.dart_dcp_sid;
    }
    if (w.has_sid_scanout) {
        hints->has_sid_scanout = 1u;
        hints->sid_scanout = w.sid_scanout;
    }
    if (w.has_sid_piodma) {
        hints->has_sid_piodma = 1u;
        hints->sid_piodma = w.sid_piodma;
    }
    if (w.has_dcp_flush_by_dva || w.has_disp0_flush_by_dva) {
        hints->has_flush_by_dva = 1u;
        if (w.has_dcp_flush_by_dva && w.has_disp0_flush_by_dva)
            hints->flush_by_dva =
                (w.dcp_flush_by_dva && w.disp0_flush_by_dva) ? 1u : 0u;
        else
            hints->flush_by_dva =
                w.has_dcp_flush_by_dva ? w.dcp_flush_by_dva
                                       : w.disp0_flush_by_dva;
    }
    if (w.has_crashlog) {
        hints->has_crashlog = 1u;
        hints->crashlog_iova = w.crashlog_iova;
        hints->crashlog_size = w.crashlog_size;
    }
    return true;
}

int asi_direct_resources_validate_dynamic(
    const struct asi_direct_range *memory, size_t memory_count,
    size_t interrupt_count,
    struct asi_direct_range out[ASI_DIRECT_RESOURCE_COUNT])
{
    if (memory == NULL || out == NULL)
        return ASI_DIRECT_ERR_ARGUMENT;
    if (interrupt_count != 0u)
        return ASI_DIRECT_ERR_INTERRUPT;
    if (memory_count != ASI_DIRECT_RESOURCE_COUNT)
        return ASI_DIRECT_ERR_COUNT;
    for (size_t i = 0u; i < ASI_DIRECT_RESOURCE_COUNT; ++i) {
        uint64_t start = memory[i].start;
        uint64_t length = memory[i].length;
        if (start == 0u || length == 0u ||
            start > UINT64_MAX - length ||
            ((start | length) & UINT64_C(0x3fff)) != 0u ||
            length > (UINT64_C(64) << 20)) {
            return ASI_DIRECT_ERR_MEMORY;
        }
        for (size_t j = 0u; j < i; ++j) {
            if (start < memory[j].start + memory[j].length &&
                memory[j].start < start + length) {
                return ASI_DIRECT_ERR_MEMORY;
            }
        }
    }
    memcpy(out, memory, ASI_DIRECT_RESOURCE_COUNT * sizeof(*out));
    return ASI_DIRECT_OK;
}

bool asi_dcp_board_synthesize_from_windows(
    const struct asi_direct_range *memory, size_t memory_count,
    const struct asi_dcp_dynamic_hints *hints,
    struct asi_dcp_board_config *out)
{
    const struct asi_dcp_board_config *known;
    struct asi_direct_range norm[ASI_DIRECT_RESOURCE_COUNT];
    struct asi_direct_range verify[ASI_DIRECT_RESOURCE_COUNT];
    struct asi_dcp_board_config cfg;
    uint32_t chip_gen = 0u;
    uint32_t gen = 0u;
    uint32_t dart_kind = ASI_DCP_DART_UNKNOWN;
    uint8_t asc_v8 = 0u;
    uint32_t asc_offset = 0u;
    uint32_t mailbox_offset = 0u;
    bool is_t8020_mmio;
    uint32_t max_sid;
    uint8_t sid_scanout;
    uint8_t sid_piodma;
    uint8_t sid_dcp;
    uint64_t dva_base;
    uint64_t arena_base;
    uint64_t arena_length = UINT64_C(0x10000000);

    if (out == NULL)
        return false;
    memset(out, 0, sizeof(*out));
    if (memory == NULL || memory_count != ASI_DIRECT_RESOURCE_COUNT)
        return false;

    /* 1. Fast path: verified static boards remain byte-for-byte identical. */
    known = asi_dcp_board_detect_from_windows(memory, memory_count);
    if (known != NULL) {
        *out = *known;
        return true;
    }

    /* 2. Fail closed without ADT or SoC hints. */
    if (hints == NULL)
        return false;
    if (hints->chip_id == 0x6032u)
        return false;

    if (asi_direct_resources_validate_dynamic(memory, memory_count, 0u,
                                              norm) != ASI_DIRECT_OK)
        return false;

    if (hints->chip_id != 0u) {
        chip_gen = asi_dcp_gpu_gen_from_chip_id(hints->chip_id);
        if (chip_gen == 0u && hints->gpu_gen == 0u &&
            (hints->dart_kind == ASI_DCP_DART_UNKNOWN || !hints->has_asc_pa)) {
            return false;
        }
    }
    if (chip_gen != 0u && hints->gpu_gen != 0u && chip_gen != hints->gpu_gen)
        return false;
    gen = chip_gen != 0u ? chip_gen : hints->gpu_gen;
    if (gen == 0u) {
        if (hints->dart_kind == ASI_DCP_DART_UNKNOWN || !hints->has_asc_pa)
            return false;
    } else if (gen < 13u || gen > 18u) {
        if (hints->dart_kind == ASI_DCP_DART_UNKNOWN || !hints->has_asc_pa)
            return false;
    }

    /* 3. Resolve DART generation (T8020 vs T6000 vs T8110 vs Gen3). */
    if (hints->dart_kind != ASI_DCP_DART_UNKNOWN) {
        if (hints->dart_kind != ASI_DCP_DART_T8020 &&
            hints->dart_kind != ASI_DCP_DART_T6000 &&
            hints->dart_kind != ASI_DCP_DART_T8110 &&
            hints->dart_kind != ASI_DCP_DART_GEN3)
            return false;
        dart_kind = hints->dart_kind;
    } else if (hints->chip_id == 0x8103u) {
        dart_kind = ASI_DCP_DART_T8020;
    } else if (hints->chip_id == 0x6000u || hints->chip_id == 0x6001u ||
               hints->chip_id == 0x6002u) {
        dart_kind = ASI_DCP_DART_T6000;
    } else if (gen >= 14u && gen <= 17u) {
        dart_kind = ASI_DCP_DART_T8110;
    } else if (gen >= 18u) {
        dart_kind = ASI_DCP_DART_GEN3;
    } else {
        /* Gen 13 without chip_id or ADT DART compatible is ambiguous between
         * 36-bit T8020 PTEs and 42-bit T6000 PTEs; fail closed. */
        return false;
    }

    /* 4. Resolve ASC and mailbox offsets strictly inside disp-3 (or postoffice). */
    if (hints->has_postoffice)
        asc_v8 = hints->asc_v8_postoffice != 0u ? 1u : 0u;
    else
        asc_v8 = (dart_kind == ASI_DCP_DART_GEN3 || gen >= 18u) ? 1u : 0u;

    if (hints->has_asc_pa) {
        uint64_t diff;
        if (hints->asc_pa < norm[ASI_DIRECT_DISP_3].start)
            return false;
        diff = hints->asc_pa - norm[ASI_DIRECT_DISP_3].start;
        if ((diff & UINT64_C(0x3fff)) != 0u ||
            diff > UINT32_MAX - UINT32_C(0x4000) ||
            diff + UINT64_C(0x4000) > norm[ASI_DIRECT_DISP_3].length)
            return false;
        asc_offset = (uint32_t)diff;
    } else if (gen >= 13u && gen <= 15u) {
        asc_offset = UINT32_C(0x400000);
    } else if (gen >= 16u && gen <= 18u) {
        asc_offset = UINT32_C(0x600000);
    } else {
        return false;
    }
    if ((uint64_t)asc_offset + UINT64_C(0x4000) >
        norm[ASI_DIRECT_DISP_3].length)
        return false;

    if (asc_v8 != 0u) {
        if (hints->postoffice_mbox_pa == 0u ||
            hints->postoffice_mbox_length < 0x80u ||
            hints->postoffice_mbox_length > 0x4000u ||
            ((hints->postoffice_mbox_pa |
              (uint64_t)hints->postoffice_mbox_length) &
             UINT64_C(0x7f)) != 0u ||
            hints->postoffice_mbox_pa >
                UINT64_MAX - (uint64_t)hints->postoffice_mbox_length)
            return false;
        mailbox_offset = 0u;
    } else {
        if (asc_offset > UINT32_MAX - UINT32_C(0xc000))
            return false;
        mailbox_offset = asc_offset + UINT32_C(0x8000);
        if ((uint64_t)mailbox_offset + UINT64_C(0x4000) >
            norm[ASI_DIRECT_DISP_3].length)
            return false;
    }

    /* 5. Resolve DART stream IDs and DVA arena. */
    is_t8020_mmio = (dart_kind == ASI_DCP_DART_T8020 ||
                     dart_kind == ASI_DCP_DART_T6000);
    max_sid = is_t8020_mmio ? NTASI_DART_T8020_HANDOFF_MAX_SID
                            : NTASI_DART_T8110_HANDOFF_MAX_SID;
    sid_scanout = hints->has_sid_scanout ? hints->sid_scanout : 0u;
    sid_piodma =
        hints->has_sid_piodma ? hints->sid_piodma : (gen >= 16u ? 16u : 4u);
    sid_dcp = hints->has_sid_dcp
                  ? hints->sid_dcp
                  : (is_t8020_mmio ? 0u : (gen >= 16u ? 23u : 5u));
    if (sid_scanout > max_sid || sid_piodma > max_sid || sid_dcp > max_sid ||
        sid_scanout == sid_piodma)
        return false;

    if (is_t8020_mmio) {
        dva_base = 0u;
        arena_base = ASI_J313_ARENA_BASE;
    } else {
        if (hints->has_dva_base) {
            if ((hints->dva_base & (ASI_DIRECT_ROOT_SLOT_SPAN - 1u)) != 0u)
                return false;
            dva_base = hints->dva_base;
        } else if (hints->chip_id == 0x8112u) {
            dva_base = UINT64_C(0x800000000);
        } else {
            dva_base = UINT64_C(0x10000000000);
        }
        if (dva_base > UINT64_MAX - UINT64_C(0x20000000))
            return false;
        arena_base = dva_base + UINT64_C(0x10000000);
    }

    memset(&cfg, 0, sizeof(cfg));
    cfg.board_id = ASI_DCP_BOARD_DYNAMIC;
    cfg.proto = ASI_DCP_PROTO_V27_2;
    memcpy(cfg.windows, norm, sizeof(norm));
    cfg.asc_offset = asc_offset;
    cfg.mailbox_offset = mailbox_offset;
    cfg.sid_dcp = sid_dcp;
    cfg.sid_piodma = sid_piodma;
    cfg.sid_scanout = sid_scanout;
    if (dart_kind == ASI_DCP_DART_T8110) {
        cfg.require_range_inv =
            hints->has_flush_by_dva ? (hints->flush_by_dva != 0u ? 1u : 0u)
                                    : (gen >= 16u ? 1u : 0u);
    } else {
        cfg.require_range_inv = 0u;
    }
    cfg.dva_base = dva_base;
    cfg.arena_base = arena_base;
    cfg.arena_length = arena_length;

    cfg.d411_regs[0] = norm[ASI_DIRECT_DISP_0];
    if (hints->has_d411_disp0_length &&
        hints->d411_disp0_length >= norm[ASI_DIRECT_DISP_0].length &&
        hints->d411_disp0_length <= UINT64_C(0x10000000)) {
        cfg.d411_regs[0].length = hints->d411_disp0_length;
    }
    cfg.d411_regs[1] = norm[ASI_DIRECT_DISP_1];
    cfg.d411_regs[2] = norm[ASI_DIRECT_DISP_2];
    cfg.d411_regs[3] = norm[ASI_DIRECT_DISP_3];
    cfg.d411_regs[4] = norm[ASI_DIRECT_DISP_4];
    cfg.d411_reg_count = 5u;

    cfg.bw_scratch_addr = hints->has_bw_scratch ? hints->bw_scratch_addr : 0u;
    cfg.bw_doorbell_addr = 0u;
    cfg.clocks_hz[0] = (hints->has_clock0 && hints->clock0_hz != 0u)
                           ? hints->clock0_hz
                           : (gen >= 16u ? UINT64_C(24000000)
                                         : UINT64_C(533333328));
    cfg.clock_count = (gen >= 16u) ? 1u : 2u;
    cfg.primary_slot = (gen >= 16u) ? 2u : 0u;
    cfg.cursor_slot = (gen >= 16u) ? 3u : 1u;

    if (hints->has_panel_size && hints->panel_width != 0u &&
        hints->panel_height != 0u) {
        if (hints->panel_width > UINT32_MAX / 4u)
            return false;
        cfg.panel_width = hints->panel_width;
        cfg.panel_height = hints->panel_height;
        cfg.panel_stride = hints->panel_width * 4u;
        cfg.panel_width_mm = hints->panel_width_mm;
        cfg.panel_height_mm = hints->panel_height_mm;
    }
    cfg.panel_max_nits = ASI_DCP_DEFAULT_PANEL_PEAK_NITS;
    cfg.panel_peak_nits = ASI_DCP_DEFAULT_PANEL_PEAK_NITS;
    cfg.edr_ceiling_x1000 = ASI_DCP_DEFAULT_EDR_CEILING_X1000;
    cfg.preferred_refresh_hz = hints->preferred_refresh_hz;

    if (hints->has_crashlog) {
        cfg.crashlog_iova = hints->crashlog_iova;
        cfg.crashlog_size = hints->crashlog_size;
    }
    cfg.dart_t8020 = is_t8020_mmio ? 1u : 0u;
    cfg.dart_t6000 = (dart_kind == ASI_DCP_DART_T6000) ? 1u : 0u;
    cfg.dart_gen3 = (dart_kind == ASI_DCP_DART_GEN3) ? 1u : 0u;
    cfg.dart_four_level = (dart_kind == ASI_DCP_DART_T8110 &&
                           (hints->chip_id == 0x6050u ||
                            hints->chip_id == 0x6051u ||
                            hints->chip_id == 0x6052u))
                              ? 1u
                              : 0u;
    cfg.asc_v8_postoffice = asc_v8;
    if (asc_v8 != 0u) {
        cfg.postoffice_mbox_pa = hints->postoffice_mbox_pa;
        cfg.postoffice_mbox_length = hints->postoffice_mbox_length;
    }

    /* Final invariant check: synthesized board must validate its own windows
     * and place its arena inside the DART root table. */
    if (asi_direct_resources_validate_ex(&cfg, norm, ASI_DIRECT_RESOURCE_COUNT,
                                         0u, verify) != ASI_DIRECT_OK ||
        asi_direct_root_slot_ex(&cfg, cfg.arena_base) == UINT32_MAX ||
        asi_direct_root_slot_ex(&cfg, cfg.arena_base + cfg.arena_length - 1u) ==
            UINT32_MAX) {
        return false;
    }

    *out = cfg;
    return true;
}

bool asi_dcp_resolve_mailbox_from_windows(
    const struct asi_direct_range *memory, size_t memory_count,
    uint32_t gpu_gen, uint64_t *mailbox_phys_out, uint32_t *mailbox_len_out,
    uint8_t *asc_v8_postoffice_out)
{
    const struct asi_dcp_board_config *board;
    uint32_t mailbox_offset;
    uint64_t disp3_start;
    uint64_t disp3_len;

    if (memory == NULL ||
        (memory_count != ASI_DIRECT_RESOURCE_COUNT &&
         memory_count != ASI_DIRECT_RESOURCE_COUNT + 1u) ||
        mailbox_phys_out == NULL || mailbox_len_out == NULL ||
        asc_v8_postoffice_out == NULL)
        return false;

    board = asi_dcp_board_detect_from_windows(memory, ASI_DIRECT_RESOURCE_COUNT);
    if (memory_count == ASI_DIRECT_RESOURCE_COUNT + 1u) {
        const struct asi_direct_range *po = &memory[ASI_DIRECT_RESOURCE_COUNT];
        bool allow_postoffice = (board != NULL)
                                    ? (board->asc_v8_postoffice != 0u)
                                    : (gpu_gen >= 18u);

        if (!allow_postoffice || po->start == 0u ||
            po->length < UINT64_C(0x80) || po->length > UINT64_C(0x4000) ||
            ((po->start | po->length) & UINT64_C(0x7f)) != 0u ||
            po->start > UINT64_MAX - po->length)
            return false;

        *mailbox_phys_out = po->start;
        *mailbox_len_out = (uint32_t)po->length;
        *asc_v8_postoffice_out = 1u;
        return true;
    }

    if (board != NULL) {
        if (board->asc_v8_postoffice != 0u) {
            /* ASCWrap v8 post-office mailbox PA must come from _CRS (passed as
             * memory[ASI_DIRECT_RESOURCE_COUNT]), never a hardcoded board PA. */
            return false;
        }
        *mailbox_phys_out =
            board->windows[ASI_DIRECT_DISP_3].start + board->mailbox_offset;
        *mailbox_len_out = 0x4000u;
        *asc_v8_postoffice_out = 0u;
        return *mailbox_phys_out != 0u;
    }

    /* Unified fallback for SoCs whose display windows are not in the static
     * board table yet (M1 Pro/Max/Ultra, M2 family, M3 base, M5 Pro/Max):
     * derive strictly from _CRS disp-3 using the generation's ASC mailbox
     * offset. Gen 18+ uses an external ASCWrap v8 post-office window (passed
     * at memory[ASI_DIRECT_RESOURCE_COUNT]) and unknown generations fail
     * closed rather than guessing a hardcoded PA. */
    if (gpu_gen >= 13u && gpu_gen <= 15u) {
        mailbox_offset = UINT32_C(0x408000);
    } else if (gpu_gen >= 16u && gpu_gen <= 17u) {
        mailbox_offset = UINT32_C(0x608000);
    } else {
        return false;
    }

    disp3_start = memory[ASI_DIRECT_DISP_3].start;
    disp3_len = memory[ASI_DIRECT_DISP_3].length;
    if (disp3_start == 0u ||
        disp3_len < (uint64_t)mailbox_offset + UINT64_C(0x4000) ||
        disp3_start > UINT64_MAX - (uint64_t)mailbox_offset - UINT64_C(0x4000))
        return false;

    *mailbox_phys_out = disp3_start + (uint64_t)mailbox_offset;
    *mailbox_len_out = 0x4000u;
    *asc_v8_postoffice_out = 0u;
    return true;
}

const struct asi_dcp_board_config *asi_dcp_board_refine_from_fb_length(
    const struct asi_dcp_board_config *board, uint64_t fb_length)
{
    uint64_t j815_min;

    if (board == NULL)
        return NULL;
    j815_min = (uint64_t)asi_dcp_board_j815.panel_stride *
               (uint64_t)asi_dcp_board_j815.panel_height;
    /* J815 native framebuffer is ~21.5 MiB (j815_min) and its BGRA-shadow alias
     * maps 0x04FA8000 (~79.6 MiB); J704 native is ~23.8 MiB (3024x1964); J813
     * native is ~16.2 MiB and its BGRA-shadow maps 0x03F70000 (~66.5 MiB). */
    if (board->board_id == ASI_DCP_BOARD_J813) {
        uint64_t j704_min = (uint64_t)asi_dcp_board_j704.panel_stride *
                            (uint64_t)asi_dcp_board_j704.panel_height;
        if (fb_length >= j704_min && fb_length < UINT64_C(0x2000000))
            return &asi_dcp_board_j704;
        if ((fb_length >= j815_min && fb_length < j704_min) ||
            fb_length >= UINT64_C(0x4000000))
            return &asi_dcp_board_j815;
    }
    if (board->board_id == ASI_DCP_BOARD_J514S) {
        uint64_t j516s_min = (uint64_t)asi_dcp_board_j516s.panel_stride *
                             (uint64_t)asi_dcp_board_j516s.panel_height;
        if (fb_length >= j516s_min && fb_length < UINT64_C(0x4000000))
            return &asi_dcp_board_j516s;
    }
    if (board->board_id == ASI_DCP_BOARD_J516C) {
        uint64_t j514c_min = (uint64_t)asi_dcp_board_j514c.panel_stride *
                             (uint64_t)asi_dcp_board_j514c.panel_height;
        uint64_t j516c_min = (uint64_t)asi_dcp_board_j516c.panel_stride *
                             (uint64_t)asi_dcp_board_j516c.panel_height;
        if (fb_length >= j514c_min && fb_length < j516c_min)
            return &asi_dcp_board_j514c;
    }
    if (board->board_id == ASI_DCP_BOARD_J713) {
        uint64_t j604_min = (uint64_t)asi_dcp_board_j604.panel_stride *
                            (uint64_t)asi_dcp_board_j604.panel_height;
        uint64_t j715_min = (uint64_t)asi_dcp_board_j715.panel_stride *
                            (uint64_t)asi_dcp_board_j715.panel_height;
        if (fb_length >= j604_min && fb_length < UINT64_C(0x2000000))
            return &asi_dcp_board_j604;
        if (fb_length >= j715_min && fb_length < j604_min)
            return &asi_dcp_board_j715;
    }
    if (board->board_id == ASI_DCP_BOARD_J614S ||
        board->board_id == ASI_DCP_BOARD_J614C) {
        uint64_t j616_min = (uint64_t)asi_dcp_board_j616s.panel_stride *
                            (uint64_t)asi_dcp_board_j616s.panel_height;
        if (fb_length >= j616_min && fb_length < UINT64_C(0x4000000))
            return board->board_id == ASI_DCP_BOARD_J614C ? &asi_dcp_board_j616c
                                                          : &asi_dcp_board_j616s;
    }
    return board;
}

#define STREAM_SCANOUT 0u
#define STREAM_DCP 2u

static const struct asi_dcp_board_config *board_or_default(
    const struct asi_dcp_board_config *board)
{
    /* Fail closed: callers of *_ex APIs must pass a resolved board descriptor
     * instead of silently pretending an unknown Mac is a J813. Legacy J813
     * non-_ex wrappers pass &asi_dcp_board_j813 explicitly. */
    return board;
}

static uint8_t board_stream_sid(const struct asi_dcp_board_config *b, size_t idx)
{
    if (idx == 0u) return b->sid_scanout;
    if (idx == 1u) return b->sid_piodma;
    return b->sid_dcp;
}

static enum asi_direct_role board_stream_dart(size_t idx)
{
    return idx == 2u ? ASI_DIRECT_DCP_DART : ASI_DIRECT_DISP0_DART;
}

int asi_direct_resources_validate_ex(const struct asi_dcp_board_config *board,
                                   const struct asi_direct_range *memory,
                                   size_t memory_count, size_t interrupt_count,
                                   struct asi_direct_range out[ASI_DIRECT_RESOURCE_COUNT])
{
    const struct asi_dcp_board_config *b = board_or_default(board);
    bool seen[ASI_DIRECT_RESOURCE_COUNT] = {false};

    if (b == NULL || memory == NULL || out == NULL)
        return ASI_DIRECT_ERR_ARGUMENT;
    if (interrupt_count != 0)
        return ASI_DIRECT_ERR_INTERRUPT;
    if (memory_count != ASI_DIRECT_RESOURCE_COUNT)
        return ASI_DIRECT_ERR_COUNT;
    for (size_t i = 0; i < memory_count; ++i) {
        size_t role;
        for (role = 0; role < ASI_DIRECT_RESOURCE_COUNT; ++role) {
            if (memory[i].start == b->windows[role].start &&
                memory[i].length == b->windows[role].length)
                break;
        }
        if (role == ASI_DIRECT_RESOURCE_COUNT || seen[role])
            return ASI_DIRECT_ERR_MEMORY;
        seen[role] = true;
    }
    memcpy(out, b->windows, sizeof(b->windows));
    return ASI_DIRECT_OK;
}

int asi_direct_resources_validate(const struct asi_direct_range *memory,
                                size_t memory_count, size_t interrupt_count,
                                struct asi_direct_range out[ASI_DIRECT_RESOURCE_COUNT])
{
    return asi_direct_resources_validate_ex(&asi_dcp_board_j813, memory,
                                          memory_count, interrupt_count, out);
}

uint32_t asi_direct_root_slot_ex(const struct asi_dcp_board_config *board,
                               uint64_t iova)
{
    const struct asi_dcp_board_config *b = board_or_default(board);
    uint32_t max_entries;

    if (b == NULL)
        return UINT32_MAX;
    max_entries = b->dart_t8020 ? NTASI_DART_T8020_HANDOFF_ROOT_ENTRIES
                                : ASI_DIRECT_ROOT_ENTRIES;
    if (iova < b->dva_base ||
        iova - b->dva_base >= (uint64_t)max_entries * ASI_DIRECT_ROOT_SLOT_SPAN)
        return UINT32_MAX;
    return (uint32_t)((iova - b->dva_base) / ASI_DIRECT_ROOT_SLOT_SPAN);
}

uint32_t asi_direct_root_slot(uint64_t iova)
{
    return asi_direct_root_slot_ex(&asi_dcp_board_j813, iova);
}

int asi_direct_arena_check_ex(const struct asi_dcp_board_config *board,
                            const uint64_t root[ASI_DIRECT_ROOT_ENTRIES],
                            uint32_t *first_busy)
{
    const struct asi_dcp_board_config *b = board_or_default(board);
    uint32_t max_entries;
    uint32_t first;
    uint32_t count;

    if (b == NULL || root == NULL)
        return ASI_DIRECT_ERR_ARGUMENT;
    max_entries = b->dart_t8020 ? NTASI_DART_T8020_HANDOFF_ROOT_ENTRIES
                                : ASI_DIRECT_ROOT_ENTRIES;
    first = asi_direct_root_slot_ex(b, b->arena_base);
    count = (uint32_t)(b->arena_length / ASI_DIRECT_ROOT_SLOT_SPAN);

    if (first == UINT32_MAX || count == 0 ||
        first > max_entries || count > max_entries - first)
        return ASI_DIRECT_ERR_ARGUMENT;
    for (uint32_t slot = first; slot < first + count; ++slot) {
        if (root[slot] != 0) {
            if (first_busy)
                *first_busy = slot;
            return ASI_DIRECT_ERR_AMBIGUOUS;
        }
    }
    return ASI_DIRECT_OK;
}

int asi_direct_arena_check(const uint64_t root[ASI_DIRECT_ROOT_ENTRIES],
                         uint32_t *first_busy)
{
    return asi_direct_arena_check_ex(&asi_dcp_board_j813, root, first_busy);
}

static bool dart_offset_allowed_ex(const struct asi_dcp_board_config *b,
                                   uint32_t offset)
{
    if (b->dart_t8020) {
        if (offset == NTASI_DART_T8020_HANDOFF_PARAMS1_OFFSET ||
            offset == NTASI_DART_T8020_HANDOFF_PARAMS2_OFFSET ||
            offset == NTASI_DART_T8020_HANDOFF_STREAM_COMMAND_OFFSET ||
            offset == NTASI_DART_T8020_HANDOFF_CONFIG_OFFSET ||
            offset == NTASI_DART_T8020_HANDOFF_STREAMS_ENABLE_OFFSET)
            return true;
        for (size_t i = 0; i < ASI_DIRECT_PROBE_STREAMS; ++i) {
            uint32_t sid = board_stream_sid(b, i);
            if (offset == NTASI_DART_T8020_HANDOFF_TCR_BASE_OFFSET +
                              sid * NTASI_DART_T8020_HANDOFF_TCR_STRIDE ||
                offset == NTASI_DART_T8020_HANDOFF_TTBR_BASE_OFFSET +
                              sid * NTASI_DART_T8020_HANDOFF_TTBR_STRIDE)
                return true;
        }
        return false;
    }
    if (offset == NTASI_DART_T8110_HANDOFF_PARAMS1_OFFSET ||
        offset == NTASI_DART_T8110_HANDOFF_PARAMS3_OFFSET ||
        offset == NTASI_DART_T8110_HANDOFF_PARAMS4_OFFSET ||
        offset == NTASI_DART_T8110_HANDOFF_PROTECT_OFFSET ||
        offset == NTASI_DART_T8110_HANDOFF_TLB_COMMAND_OFFSET)
        return true;
    for (size_t i = 0; i < ASI_DIRECT_PROBE_STREAMS; ++i) {
        uint32_t sid = board_stream_sid(b, i);
        if (offset == NTASI_DART_T8110_HANDOFF_TCR_BASE_OFFSET +
                          sid * NTASI_DART_T8110_HANDOFF_REGISTER_STRIDE ||
            offset == NTASI_DART_T8110_HANDOFF_TTBR_BASE_OFFSET +
                          sid * NTASI_DART_T8110_HANDOFF_REGISTER_STRIDE)
            return true;
    }
    return false;
}

bool asi_direct_probe_offset_allowed_ex(const struct asi_dcp_board_config *board,
                                      enum asi_direct_role role, uint32_t offset)
{
    const struct asi_dcp_board_config *b = board_or_default(board);

    if (b == NULL)
        return false;
    switch (role) {
    case ASI_DIRECT_DISP_3:
        /* CONTROL/STATUS only: the SEND/RECV FIFO registers pop or push.
         * ASCWrap v8 uses an external post-office mailbox, not disp-3. */
        if (b->asc_v8_postoffice != 0u)
            return offset == b->asc_offset + 0x44u ||
                   offset == b->asc_offset + 0x48u;
        return offset == b->asc_offset + 0x44u ||
               offset == b->asc_offset + 0x48u ||
               offset == b->mailbox_offset + 0x110u ||
               offset == b->mailbox_offset + 0x114u;
    case ASI_DIRECT_DISP0_DART:
    case ASI_DIRECT_DCP_DART:
        return dart_offset_allowed_ex(b, offset);
    default:
        return false;
    }
}

bool asi_direct_probe_offset_allowed(enum asi_direct_role role, uint32_t offset)
{
    return asi_direct_probe_offset_allowed_ex(&asi_dcp_board_j813, role, offset);
}

void asi_direct_probe_init_ex(const struct asi_dcp_board_config *board,
                            struct asi_direct_probe_result *result)
{
    const struct asi_dcp_board_config *b = board_or_default(board);
    if (result == NULL)
        return;
    memset(result, 0, sizeof(*result));
    if (b == NULL) {
        result->status = ASI_DIRECT_ERR_ARGUMENT;
        result->fb_status = ASI_DIRECT_ERR_ARGUMENT;
        for (size_t i = 0; i < ASI_DIRECT_PROBE_STREAMS; ++i) {
            result->streams[i].dart_role = (uint8_t)board_stream_dart(i);
            result->streams[i].attach_status = ASI_DIRECT_ERR_INCOMPLETE;
            result->streams[i].walk_status = ASI_DIRECT_ERR_INCOMPLETE;
        }
        return;
    }
    result->fb_status = ASI_DIRECT_ERR_NOT_FOUND;
    for (size_t i = 0; i < ASI_DIRECT_PROBE_STREAMS; ++i) {
        result->streams[i].dart_role = (uint8_t)board_stream_dart(i);
        result->streams[i].sid = board_stream_sid(b, i);
        result->streams[i].attach_status = ASI_DIRECT_ERR_INCOMPLETE;
        result->streams[i].walk_status = ASI_DIRECT_ERR_INCOMPLETE;
    }
}

void asi_direct_probe_init(struct asi_direct_probe_result *result)
{
    asi_direct_probe_init_ex(&asi_dcp_board_j813, result);
}

struct dart_io_context {
    const struct asi_dcp_board_config *board;
    const struct asi_direct_probe_io *io;
    enum asi_direct_role role;
};

static int dart_read32(void *context, uint32_t offset, uint32_t *value)
{
    const struct dart_io_context *c = context;
    if (!asi_direct_probe_offset_allowed_ex(c->board, c->role, offset))
        return -1;
    return c->io->read32(c->io->context, c->role, offset, value) == 0 ? 0
                                                                      : -1;
}

static int read_reg(const struct asi_dcp_board_config *board,
                    const struct asi_direct_probe_io *io,
                    enum asi_direct_role role, uint32_t offset,
                    uint32_t *value)
{
    if (!asi_direct_probe_offset_allowed_ex(board, role, offset))
        return ASI_DIRECT_ERR_ARGUMENT;
    return io->read32(io->context, role, offset, value) == 0
               ? ASI_DIRECT_OK
               : ASI_DIRECT_ERR_IO;
}

struct run_cursor {
    bool open;
    bool recorded;
    uint32_t index;
    uint64_t next_iova;
    uint64_t next_pa;
};

/* Account one mapped page. Runs are merged while both IOVA and PA continue;
 * every page is checked against OS RAM, so truncation never hides an
 * overlap. */
static void note_page(const struct asi_direct_probe_io *io,
                      struct asi_direct_probe_result *r, uint8_t stream,
                      uint64_t iova, uint64_t pa, struct run_cursor *c)
{
    struct asi_direct_probe_stream *s = &r->streams[stream];
    /* An unanswerable question counts as an overlap. */
    bool os_ram = io->os_ram_overlaps(io->context, pa,
                                      NTASI_DART_PAGE_SIZE) != 0;

    s->mapped_bytes += NTASI_DART_PAGE_SIZE;
    if (os_ram)
        s->os_ram_pages++;
    if (c->open && c->next_iova == iova && c->next_pa == pa) {
        if (c->recorded) {
            r->runs[c->index].length += NTASI_DART_PAGE_SIZE;
            r->runs[c->index].os_ram |= os_ram ? 1u : 0u;
        }
        c->next_iova += NTASI_DART_PAGE_SIZE;
        c->next_pa += NTASI_DART_PAGE_SIZE;
        return;
    }
    s->run_count++;
    c->open = true;
    c->next_iova = iova + NTASI_DART_PAGE_SIZE;
    c->next_pa = pa + NTASI_DART_PAGE_SIZE;
    if (r->run_count >= ASI_DIRECT_PROBE_MAX_RUNS) {
        r->runs_truncated = true;
        c->recorded = false;
        return;
    }
    c->recorded = true;
    c->index = r->run_count;
    r->runs[r->run_count].iova = iova;
    r->runs[r->run_count].physical_address = pa;
    r->runs[r->run_count].length = NTASI_DART_PAGE_SIZE;
    r->runs[r->run_count].stream = stream;
    r->runs[r->run_count].os_ram = os_ram ? 1u : 0u;
    r->run_count++;
}

static int resolve_four_level_l1(const struct asi_dcp_board_config *b,
                                 const struct asi_direct_probe_io *io,
                                 uint64_t l0_pa, uint8_t pa_width,
                                 uint64_t *l1_pa_out)
{
    uint64_t top_index = b->dva_base >> 36;
    const uint64_t *l0 = NULL;
    uint64_t pte;
    uint64_t l1_pa = 0;

    if (top_index >= 64u)
        return ASI_DIRECT_ERR_UNSUPPORTED;
    if (io->os_ram_overlaps(io->context, l0_pa, NTASI_DART_PAGE_SIZE) != 0)
        return ASI_DIRECT_ERR_TABLE_IN_OS_RAM;
    if (io->map_table(io->context, l0_pa, &l0) != 0 || l0 == NULL)
        return ASI_DIRECT_ERR_MAP;
    pte = l0[top_index];
    io->unmap_table(io->context, l0, l0_pa);
    if (!ntasi_dart_pte_is_valid(pte))
        return ASI_DIRECT_ERR_NOT_FOUND;
    if (ntasi_dart_pte_decode(&ntasi_dart_params_t8110, pte, &l1_pa) !=
            NTASI_DART_OK ||
        l1_pa == 0 || (l1_pa & (NTASI_DART_PAGE_SIZE - 1u)) != 0 ||
        l1_pa >= ((uint64_t)1 << pa_width)) {
        return ASI_DIRECT_ERR_WIRE;
    }
    *l1_pa_out = l1_pa;
    return ASI_DIRECT_OK;
}

static int walk_stream(const struct asi_dcp_board_config *b,
                       const struct asi_direct_probe_io *io,
                       struct asi_direct_probe_result *r, uint8_t stream)
{
    struct asi_direct_probe_stream *s = &r->streams[stream];
    const struct ntasi_dart_params *dart_params =
        b->dart_t6000
            ? &ntasi_dart_params_t6000
            : (b->dart_t8020
                   ? &ntasi_dart_params_t8020
                   : (b->dart_gen3 ? &ntasi_dart_params_gen3
                                   : &ntasi_dart_params_t8110));
    const size_t root_entries = b->dart_t8020
                                    ? NTASI_DART_T8020_HANDOFF_ROOT_ENTRIES
                                    : NTASI_DART_INHERITED_TABLE_ENTRIES;
    const uint64_t *root = NULL;
    const uint8_t effective_pa_width =
        (b->dart_t6000 != 0u && s->pa_width < 42u) ? 42u : s->pa_width;
    const uint64_t pa_limit = (uint64_t)1 << effective_pa_width;
    const uint64_t page_mask = NTASI_DART_PAGE_SIZE - 1u;
    struct run_cursor cursor = {false, false, 0, 0, 0};
    int status = ASI_DIRECT_OK;

    if (io->os_ram_overlaps(io->context, s->root_physical,
                            NTASI_DART_PAGE_SIZE) != 0)
        return ASI_DIRECT_ERR_TABLE_IN_OS_RAM;
    if (io->map_table(io->context, s->root_physical, &root) != 0 ||
        root == NULL)
        return ASI_DIRECT_ERR_MAP;
    for (size_t ri = 0; ri < root_entries; ++ri) {
        const uint64_t *leaf = NULL;
        uint64_t leaf_pa = 0;

        if (!ntasi_dart_pte_is_valid(root[ri])) {
            cursor.open = false;
            continue;
        }
        if (ntasi_dart_pte_decode(dart_params, root[ri], &leaf_pa) !=
                NTASI_DART_OK ||
            leaf_pa == 0 || (leaf_pa & page_mask) != 0 ||
            leaf_pa >= pa_limit) {
            status = ASI_DIRECT_ERR_WIRE;
            break;
        }
        if (io->os_ram_overlaps(io->context, leaf_pa,
                                NTASI_DART_PAGE_SIZE) != 0) {
            status = ASI_DIRECT_ERR_TABLE_IN_OS_RAM;
            break;
        }
        if (io->map_table(io->context, leaf_pa, &leaf) != 0 ||
            leaf == NULL) {
            status = ASI_DIRECT_ERR_MAP;
            break;
        }
        for (size_t li = 0; li < NTASI_DART_INHERITED_TABLE_ENTRIES; ++li) {
            uint64_t pa = 0;
            uint64_t iova = b->dva_base +
                            (uint64_t)ri * NTASI_DART_INHERITED_L2_SPAN +
                            (uint64_t)li * NTASI_DART_PAGE_SIZE;

            if (!ntasi_dart_pte_is_valid(leaf[li])) {
                cursor.open = false;
                continue;
            }
            if (ntasi_dart_pte_decode(dart_params, leaf[li], &pa) !=
                    NTASI_DART_OK ||
                (pa & page_mask) != 0 || pa >= pa_limit) {
                status = ASI_DIRECT_ERR_WIRE;
                break;
            }
            note_page(io, r, stream, iova, pa, &cursor);
        }
        io->unmap_table(io->context, leaf, leaf_pa);
        if (status != ASI_DIRECT_OK)
            break;
    }
    io->unmap_table(io->context, root, s->root_physical);
    return status;
}

/* The inherited scanout surface: one large run mapped at the same IOVA to
 * the same pages for the DCP (23) and scanout (0) streams. */
static void find_framebuffer(struct asi_direct_probe_result *r)
{
    uint32_t found = 0;

    if (!r->streams[STREAM_SCANOUT].walked || !r->streams[STREAM_DCP].walked) {
        r->fb_status = ASI_DIRECT_ERR_INCOMPLETE;
        return;
    }
    for (uint32_t a = 0; a < r->run_count; ++a) {
        const struct asi_direct_probe_run *x = &r->runs[a];
        if (x->stream != STREAM_DCP)
            continue;
        for (uint32_t b = 0; b < r->run_count; ++b) {
            const struct asi_direct_probe_run *y = &r->runs[b];
            uint64_t lo, hi;
            if (y->stream != STREAM_SCANOUT ||
                x->iova - x->physical_address !=
                    y->iova - y->physical_address)
                continue;
            lo = x->iova > y->iova ? x->iova : y->iova;
            hi = x->iova + x->length < y->iova + y->length
                     ? x->iova + x->length
                     : y->iova + y->length;
            if (hi <= lo || hi - lo < ASI_DIRECT_PROBE_FB_MIN_LENGTH)
                continue;
            if (++found == 1) {
                r->fb_iova = lo;
                r->fb_physical_address = x->physical_address + (lo - x->iova);
                r->fb_length = hi - lo;
            }
        }
    }
    if (found == 1) {
        r->fb_status = r->runs_truncated ? ASI_DIRECT_ERR_INCOMPLETE
                                         : ASI_DIRECT_OK;
    } else {
        r->fb_status = found ? ASI_DIRECT_ERR_AMBIGUOUS
                             : (r->runs_truncated ? ASI_DIRECT_ERR_INCOMPLETE
                                                  : ASI_DIRECT_ERR_NOT_FOUND);
        r->fb_iova = r->fb_physical_address = r->fb_length = 0;
    }
}

int asi_direct_probe_collect_ex(const struct asi_dcp_board_config *board,
                              const struct asi_direct_probe_io *io,
                              struct asi_direct_probe_result *r)
{
    const struct asi_dcp_board_config *b = board_or_default(board);
    static const enum asi_direct_role darts[2] = {ASI_DIRECT_DISP0_DART,
                                                ASI_DIRECT_DCP_DART};
    static const uint32_t params_t8110[3] = {
        NTASI_DART_T8110_HANDOFF_PARAMS1_OFFSET,
        NTASI_DART_T8110_HANDOFF_PARAMS3_OFFSET,
        NTASI_DART_T8110_HANDOFF_PARAMS4_OFFSET};
    static const uint32_t params_t8020[3] = {
        NTASI_DART_T8020_HANDOFF_PARAMS1_OFFSET,
        NTASI_DART_T8020_HANDOFF_PARAMS2_OFFSET,
        NTASI_DART_T8020_HANDOFF_CONFIG_OFFSET};
    const uint32_t *params;
    int status;

    if (b == NULL) {
        if (r != NULL)
            asi_direct_probe_init_ex(NULL, r);
        return ASI_DIRECT_ERR_ARGUMENT;
    }
    if (io == NULL || r == NULL || io->read32 == NULL ||
        io->map_table == NULL || io->unmap_table == NULL ||
        io->os_ram_overlaps == NULL)
        return ASI_DIRECT_ERR_ARGUMENT;
    params = b->dart_t8020 ? params_t8020 : params_t8110;
    asi_direct_probe_init_ex(b, r);
    r->armed = true;

    if ((status = read_reg(b, io, ASI_DIRECT_DISP_3, b->asc_offset + 0x44u,
                           &r->asc_cpu_control)) != ASI_DIRECT_OK ||
        (status = read_reg(b, io, ASI_DIRECT_DISP_3, b->asc_offset + 0x48u,
                           &r->asc_cpu_status)) != ASI_DIRECT_OK) {
        r->status = status;
        return status;
    }
    if (b->asc_v8_postoffice == 0u) {
        if ((status = read_reg(b, io, ASI_DIRECT_DISP_3,
                               b->mailbox_offset + 0x110u,
                               &r->mbox_a2i_control)) != ASI_DIRECT_OK ||
            (status = read_reg(b, io, ASI_DIRECT_DISP_3,
                               b->mailbox_offset + 0x114u,
                               &r->mbox_i2a_control)) != ASI_DIRECT_OK) {
            r->status = status;
            return status;
        }
    }
    for (size_t d = 0; d < 2; ++d) {
        for (size_t p = 0; p < 3; ++p) {
            status = read_reg(b, io, darts[d], params[p], &r->dart_params[d][p]);
            if (status != ASI_DIRECT_OK) {
                r->status = status;
                return status;
            }
        }
    }
    r->registers_read = true;

    for (uint8_t i = 0; i < ASI_DIRECT_PROBE_STREAMS; ++i) {
        struct asi_direct_probe_stream *s = &r->streams[i];
        struct ntasi_dart_t8110_handoff_snapshot snap;
        struct dart_io_context ctx = {b, io, board_stream_dart(i)};
        struct ntasi_dart_t8110_handoff_mmio_io dart_io = {0};

        memset(&snap, 0, sizeof(snap));
        dart_io.context = &ctx;
        dart_io.read32 = dart_read32;
        s->attach_status =
            b->dart_t6000
                ? ntasi_dart_t6000_handoff_attach(&snap, &dart_io,
                                                  board_stream_sid(b, i))
                : (b->dart_t8020
                       ? ntasi_dart_t8020_handoff_attach(&snap, &dart_io,
                                                         board_stream_sid(b, i))
                       : (b->dart_four_level != 0u
                              ? ntasi_dart_t8110_handoff_attach_four_level(
                                    &snap, &dart_io, board_stream_sid(b, i))
                              : ntasi_dart_t8110_handoff_attach(
                                    &snap, &dart_io, board_stream_sid(b, i))));
        s->tcr = snap.tcr;
        s->ttbr = snap.ttbr;
        if (s->attach_status == NTASI_DART_T8110_HANDOFF_MMIO_ERR_IO) {
            r->status = ASI_DIRECT_ERR_IO;
            return r->status;
        }
        if (s->attach_status != NTASI_DART_T8110_HANDOFF_MMIO_OK) {
            s->walk_status = ASI_DIRECT_ERR_UNSUPPORTED;
            continue;
        }
        s->pa_width = snap.pa_width;
        if (b->dart_four_level != 0u) {
            uint64_t l1_pa = 0;
            int l1_status = resolve_four_level_l1(b, io, snap.root_physical,
                                                  snap.pa_width, &l1_pa);
            if (l1_status != ASI_DIRECT_OK) {
                s->root_physical = snap.root_physical;
                s->walk_status = l1_status;
                s->walked = 0u;
                continue;
            }
            s->root_physical = l1_pa;
        } else {
            s->root_physical = snap.root_physical;
        }
        s->walk_status = walk_stream(b, io, r, i);
        s->walked = s->walk_status == ASI_DIRECT_OK ? 1u : 0u;
    }
    find_framebuffer(r);
    r->status = ASI_DIRECT_OK;
    return ASI_DIRECT_OK;
}

int asi_direct_probe_collect(const struct asi_direct_probe_io *io,
                           struct asi_direct_probe_result *r)
{
    return asi_direct_probe_collect_ex(&asi_dcp_board_j813, io, r);
}

static void put32(uint8_t *p, uint32_t v)
{
    for (unsigned int i = 0; i < 4; ++i)
        p[i] = (uint8_t)(v >> (8u * i));
}

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v);
    put32(p + 4, (uint32_t)(v >> 32));
}

size_t asi_direct_probe_serialize(const struct asi_direct_probe_result *r,
                                uint8_t *out, size_t size)
{
    uint32_t recorded;
    size_t total;

    if (r == NULL || out == NULL)
        return 0;
    recorded = r->run_count > ASI_DIRECT_PROBE_MAX_RUNS
                   ? ASI_DIRECT_PROBE_MAX_RUNS
                   : r->run_count;
    total = ASI_DIRECT_PROBE_HEADER_SIZE +
            (size_t)recorded * ASI_DIRECT_PROBE_RUN_SIZE;
    if (size < total)
        return 0;
    memset(out, 0, total);
    put32(out + 0x00, ASI_DIRECT_PROBE_MAGIC);
    put32(out + 0x04, ASI_DIRECT_PROBE_VERSION);
    put32(out + 0x08, (uint32_t)total);
    put32(out + 0x0c, (uint32_t)r->status);
    put32(out + 0x10, (r->armed ? 1u : 0u) | (r->registers_read ? 2u : 0u) |
                          (r->runs_truncated ? 4u : 0u));
    put32(out + 0x14, r->asc_cpu_control);
    put32(out + 0x18, r->asc_cpu_status);
    put32(out + 0x1c, r->mbox_a2i_control);
    put32(out + 0x20, r->mbox_i2a_control);
    for (size_t d = 0; d < 2; ++d)
        for (size_t p = 0; p < 3; ++p)
            put32(out + 0x24 + 12u * d + 4u * p, r->dart_params[d][p]);
    put32(out + 0x3c, (uint32_t)r->fb_status);
    put64(out + 0x40, r->fb_iova);
    put64(out + 0x48, r->fb_physical_address);
    put64(out + 0x50, r->fb_length);
    for (size_t i = 0; i < ASI_DIRECT_PROBE_STREAMS; ++i) {
        const struct asi_direct_probe_stream *s = &r->streams[i];
        uint8_t *p = out + 0x58 + 0x30u * i;
        p[0] = s->dart_role;
        p[1] = s->sid;
        p[2] = s->pa_width;
        p[3] = s->walked;
        put32(p + 0x04, (uint32_t)s->attach_status);
        put32(p + 0x08, s->tcr);
        put32(p + 0x0c, s->ttbr);
        put64(p + 0x10, s->root_physical);
        put32(p + 0x18, (uint32_t)s->walk_status);
        put32(p + 0x1c, s->run_count);
        put64(p + 0x20, s->mapped_bytes);
        put32(p + 0x28, s->os_ram_pages);
    }
    put32(out + 0xe8, recorded);
    for (uint32_t i = 0; i < recorded; ++i) {
        const struct asi_direct_probe_run *run = &r->runs[i];
        uint8_t *p = out + ASI_DIRECT_PROBE_HEADER_SIZE +
                     (size_t)i * ASI_DIRECT_PROBE_RUN_SIZE;
        put64(p + 0x00, run->iova);
        put64(p + 0x08, run->physical_address);
        put64(p + 0x10, run->length);
        p[0x18] = run->stream;
        p[0x19] = run->os_ram;
    }
    return total;
}
