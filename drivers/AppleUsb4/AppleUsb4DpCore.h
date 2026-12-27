/* SPDX-License-Identifier: MIT */
/** @file
  Portable, host-testable USB4 DisplayPort tunneling core for Apple Silicon
  host routers (USB4 1.0/2.0 Chapter 10 DP tunneling & Apple ACIO DP IN).
**/

#ifndef NTASI_APPLE_USB4_DP_CORE_H
#define NTASI_APPLE_USB4_DP_CORE_H

#include <stddef.h>
#include <stdint.h>

/* USB4 Adapter Types (ADP_CS_2[23:0]) */
#define NTASI_USB4_TYPE_DP_IN                   0x0E0101u
#define NTASI_USB4_TYPE_DP_OUT                  0x0E0102u

/* USB4 Adapter Capability IDs */
#define NTASI_USB4_ADP_CAP_TMU                  0x03u
#define NTASI_USB4_ADP_CAP_DP                   0x04u

/* Apple SSC recovery offset in Peer DP OUT TMU capability word +6 */
#define NTASI_USB4_DP_APPLE_SSC_OFFSET          1500u

/* Apple Host DP IN NFC video credits requirement */
#define NTASI_USB4_DP_APPLE_HOST_NFC_CREDITS    5u

/* Default lane NFC credits when total buffers are unknown */
#define NTASI_USB4_DP_DEFAULT_LANE_NFC_CREDITS  12u

/* Fixed DP adapter local HopIDs per USB4 Chapter 10 */
#define NTASI_USB4_DP_ADP_AUX_HOP_ID            8u
#define NTASI_USB4_DP_ADP_VIDEO_HOP_ID          9u

/* Non-colliding lane HopID base (USB3 uses 8, PCIe uses 9) */
#define NTASI_USB4_DP_LANE_HOP_BASE             10u
#define NTASI_USB4_DP_LANE_HOP_STRIDE           3u

/* DP Path priorities & weights */
#define NTASI_USB4_DP_VIDEO_PRIORITY            1u
#define NTASI_USB4_DP_VIDEO_WEIGHT              1u
#define NTASI_USB4_DP_AUX_PRIORITY              2u
#define NTASI_USB4_DP_AUX_WEIGHT                1u
#define NTASI_USB4_DP_AUX_CREDITS               1u

/* DP Adapter Capability Registers (offsets from ADP_CAP_DP) */
#define NTASI_USB4_ADP_DP_CS_0                  0x00u
#define NTASI_USB4_ADP_DP_CS_0_VIDEO_HOP_MASK   (0x7FFu << 16)
#define NTASI_USB4_ADP_DP_CS_0_VIDEO_HOP_SHIFT  16u
#define NTASI_USB4_ADP_DP_CS_0_AE               (1u << 30)
#define NTASI_USB4_ADP_DP_CS_0_VE               (1u << 31)

#define NTASI_USB4_ADP_DP_CS_1                  0x01u
#define NTASI_USB4_ADP_DP_CS_1_AUX_TX_MASK      0x7FFu
#define NTASI_USB4_ADP_DP_CS_1_AUX_RX_MASK      (0x7FFu << 11)
#define NTASI_USB4_ADP_DP_CS_1_AUX_RX_SHIFT     11u

#define NTASI_USB4_ADP_DP_CS_2                  0x02u
#define NTASI_USB4_ADP_DP_CS_2_NRD_MLC_MASK     0x7u
#define NTASI_USB4_ADP_DP_CS_2_HPD              (1u << 6)
#define NTASI_USB4_ADP_DP_CS_2_NRD_MLR_MASK     (0x7u << 7)
#define NTASI_USB4_ADP_DP_CS_2_NRD_MLR_SHIFT    7u
#define NTASI_USB4_ADP_DP_CS_2_CA               (1u << 10)
#define NTASI_USB4_ADP_DP_CS_2_GR_MASK          (0x3u << 11)
#define NTASI_USB4_ADP_DP_CS_2_GR_SHIFT         11u
#define NTASI_USB4_ADP_DP_CS_2_GR_0_25G         0x0u
#define NTASI_USB4_ADP_DP_CS_2_GR_0_5G          0x1u
#define NTASI_USB4_ADP_DP_CS_2_GR_1G            0x2u
#define NTASI_USB4_ADP_DP_CS_2_GROUP_ID_MASK    (0x7u << 13)
#define NTASI_USB4_ADP_DP_CS_2_GROUP_ID_SHIFT   13u
#define NTASI_USB4_ADP_DP_CS_2_CM_ID_MASK       (0xFu << 16)
#define NTASI_USB4_ADP_DP_CS_2_CM_ID_SHIFT      16u
#define NTASI_USB4_ADP_DP_CS_2_CMMS             (1u << 20)
#define NTASI_USB4_ADP_DP_CS_2_EST_BW_MASK      (0xFFu << 24)
#define NTASI_USB4_ADP_DP_CS_2_EST_BW_SHIFT     24u

#define NTASI_USB4_ADP_DP_CS_3                  0x03u
#define NTASI_USB4_ADP_DP_CS_3_NO_AUTO_LT       (1u << 8)
#define NTASI_USB4_ADP_DP_CS_3_HPDC             (1u << 9)
#define NTASI_USB4_ADP_DP_CS_3_HPD_PROPAGATE    (1u << 10)

#define NTASI_USB4_DP_LOCAL_CAP                 0x04u
#define NTASI_USB4_DP_REMOTE_CAP                0x05u
#define NTASI_USB4_DP_STATUS                    0x06u /* DP IN */
#define NTASI_USB4_DP_STATUS_ALLOC_BW_MASK      (0xFFu << 24)
#define NTASI_USB4_DP_STATUS_ALLOC_BW_SHIFT     24u
#define NTASI_USB4_DP_STATUS_CTRL               0x06u /* DP OUT */
#define NTASI_USB4_DP_STATUS_CTRL_CMHS          (1u << 25)
#define NTASI_USB4_DP_STATUS_CTRL_UF            (1u << 26)
#define NTASI_USB4_DP_COMMON_CAP                0x07u

#define NTASI_USB4_DP_CAP_RATE_MASK             (0xFu << 8)
#define NTASI_USB4_DP_CAP_RATE_SHIFT            8u
#define NTASI_USB4_DP_CAP_RATE_RBR              0x0u
#define NTASI_USB4_DP_CAP_RATE_HBR              0x1u
#define NTASI_USB4_DP_CAP_RATE_HBR2             0x2u
#define NTASI_USB4_DP_CAP_RATE_HBR3             0x3u
#define NTASI_USB4_DP_CAP_LANES_MASK            (0x7u << 12)
#define NTASI_USB4_DP_CAP_LANES_SHIFT           12u
#define NTASI_USB4_DP_CAP_1_LANE                0x0u
#define NTASI_USB4_DP_CAP_2_LANES               0x1u
#define NTASI_USB4_DP_CAP_4_LANES               0x2u
#define NTASI_USB4_DP_CAP_UHBR10                (1u << 17)
#define NTASI_USB4_DP_CAP_UHBR20                (1u << 18)
#define NTASI_USB4_DP_CAP_UHBR13_5              (1u << 19)
#define NTASI_USB4_DP_CAP_LTTPR_NS              (1u << 27)
#define NTASI_USB4_DP_CAP_BW_MODE               (1u << 28)
#define NTASI_USB4_DP_CAP_DPRX_DONE             (1u << 31)

#define NTASI_USB4_ADP_DP_CS_8                  0x08u
#define NTASI_USB4_ADP_DP_CS_8_REQ_BW_MASK      0xFFu
#define NTASI_USB4_ADP_DP_CS_8_DPME             (1u << 30)
#define NTASI_USB4_ADP_DP_CS_8_DR               (1u << 31)

/* ADP_CS_4 NFC and Total Buffers fields */
#define NTASI_USB4_ADP_CS_4_NFC_MASK            0x3FFu
#define NTASI_USB4_ADP_CS_4_TOTAL_SHIFT         20u
#define NTASI_USB4_ADP_CS_4_TOTAL_MASK          0x3FFu

/* Apple atc{p}-dpin{0..3} register offsets (relative to dpin block base) */
#define NTASI_APPLE_DPIN_REG_STATUS             0x00u
#define NTASI_APPLE_DPIN_STATUS_HPD             (1u << 2)
#define NTASI_APPLE_DPIN_REG_IRQ_STATUS         0x04u
#define NTASI_APPLE_DPIN_IRQ_HPD_CHANGE         (1u << 0)
#define NTASI_APPLE_DPIN_IRQ_SINK_IRQ           (1u << 1)
#define NTASI_APPLE_DPIN_REG_IRQ_ENABLE         0x08u
#define NTASI_APPLE_DPIN_REG_CTRL               0x0Cu
#define NTASI_APPLE_DPIN_CTRL_INACTIVE          (1u << 0)
#define NTASI_APPLE_DPIN_REG_ACK                0x10u
#define NTASI_APPLE_DPIN_ACK_INACTIVE           (1u << 0)

/* USB4 Router & Lane Adapter TMU Capability Registers (USB4 Spec Section 7.5) */
#define NTASI_USB4_TMU_RTR_CS_0                 0x00u
#define NTASI_USB4_TMU_RTR_CS_0_FREQ_WIND_MASK  (0x7FFu << 16)
#define NTASI_USB4_TMU_RTR_CS_0_FREQ_WIND_SHIFT 16u
#define NTASI_USB4_TMU_RTR_CS_0_TD              (1u << 27)
#define NTASI_USB4_TMU_RTR_CS_0_UCAP            (1u << 30)
#define NTASI_USB4_TMU_RTR_CS_1                 0x01u
#define NTASI_USB4_TMU_RTR_CS_2                 0x02u
#define NTASI_USB4_TMU_RTR_CS_3                 0x03u
#define NTASI_USB4_TMU_RTR_CS_3_TS_INT_MASK     (0xFFFFu << 16)
#define NTASI_USB4_TMU_RTR_CS_3_TS_INT_SHIFT    16u
#define NTASI_USB4_TMU_RTR_CS_15                0x0Fu
#define NTASI_USB4_TMU_RTR_CS_15_AVG_MASK       0x00FFFFFFu
#define NTASI_USB4_TMU_RTR_CS_15_DEFAULT_AVG    0x00208208u
#define NTASI_USB4_TMU_FREQ_WINDOW_DEFAULT      800u
#define NTASI_USB4_TMU_RATE_OFF                 0u
#define NTASI_USB4_TMU_RATE_HIFI                16u
#define NTASI_USB4_TMU_RATE_LOWRES              1000u

#define NTASI_USB4_TMU_ADP_CS_3                 0x03u
#define NTASI_USB4_TMU_ADP_CS_3_UDM             (1u << 29)
#define NTASI_USB4_TMU_ADP_CS_6                 0x06u
#define NTASI_USB4_TMU_ADP_CS_6_DTS             (1u << 1)

#define NTASI_APPLE_DPIN_MAX_INSTANCES          4u
#define NTASI_APPLE_DPIN_MMIO_SIZE              0x4000u

#define NTASI_USB4_DP_MAX_HOPS                  9u

enum ntasi_usb4_dp_result {
    NTASI_USB4_DP_OK = 0,
    NTASI_USB4_DP_ERR_ARGUMENT = -1,
    NTASI_USB4_DP_ERR_RANGE = -2,
    NTASI_USB4_DP_ERR_CREDITS = -3,
};

enum ntasi_usb4_dp_path_kind {
    NTASI_USB4_DP_PATH_VIDEO = 0,
    NTASI_USB4_DP_PATH_AUX_TX = 1,
    NTASI_USB4_DP_PATH_AUX_RX = 2,
};

struct ntasi_usb4_dp_hop_spec {
    uint64_t route;
    uint8_t  in_port;
    uint16_t in_hop;
    uint8_t  out_port;
    uint16_t out_hop;
    uint8_t  priority;
    uint8_t  weight;
    uint8_t  initial_credits;
    uint8_t  ingress_fc;
    uint8_t  egress_fc;
    uint8_t  shared_buf;
    uint8_t  path_kind;
    uint8_t  needs_nfc_credits;
    uint8_t  is_apple_host_dpin;
};

struct ntasi_usb4_dp_route_params {
    uint8_t  tunnel_slot;          /* 0 or 1 */
    uint8_t  depth;                /* 1 or 2 */
    uint8_t  host_dpin_port;       /* Route 0 DP IN adapter */
    uint8_t  host_lane_port;       /* Route 0 downstream lane */
    uint64_t d1_route;             /* Depth-1 router route */
    uint8_t  d1_up_lane_port;      /* Depth-1 upstream lane */
    uint8_t  d1_down_lane_port;    /* Depth-1 downstream lane (depth == 2 only) */
    uint64_t d2_route;             /* Depth-2 router route (depth == 2 only) */
    uint8_t  d2_up_lane_port;      /* Depth-2 upstream lane (depth == 2 only) */
    uint8_t  peer_dpout_port;      /* Terminal DP OUT adapter on d1 (depth=1) or d2 (depth=2) */
    uint8_t  aux_credits;          /* 0 -> default (1) */
};

struct ntasi_usb4_dp_hop_plan {
    uint16_t video_lane_hop;
    uint16_t aux_tx_lane_hop;
    uint16_t aux_rx_lane_hop;
    uint32_t hop_count;
    struct ntasi_usb4_dp_hop_spec hops[NTASI_USB4_DP_MAX_HOPS];
};

/* Build complete Video + AUX TX + AUX RX hop table plan for a Depth-1 (6 hops)
 * or Depth-2 (9 hops) USB4 DisplayPort tunnel. */
int ntasi_usb4_dp_hop_plan_build(
    const struct ntasi_usb4_dp_route_params *params,
    struct ntasi_usb4_dp_hop_plan *plan
);

/* Compute safe lane NFC credits to allocate for a DP Video hop on a lane adapter. */
int ntasi_usb4_dp_compute_lane_nfc_credits(
    uint32_t adp_cs4,
    uint32_t min_dp_main_credits,
    uint32_t *out_nfc_credits
);

/* Update ADP_CS_4 NFC buffer count by signed delta (clamped to [0, total_buffers]). */
uint32_t ntasi_usb4_dp_apply_nfc_delta(uint32_t adp_cs4, int32_t delta);

/* Pack ADP_DP_CS_0 (Video HopID) and ADP_DP_CS_1 (AUX TX/RX HopIDs) preserving other bits. */
uint32_t ntasi_usb4_dp_pack_cs0_hop(uint32_t orig_cs0, uint16_t video_hop_id);
uint32_t ntasi_usb4_dp_pack_cs1_hops(uint32_t orig_cs1, uint16_t aux_tx_hop, uint16_t aux_rx_hop);

/* Decode negotiated max link rate (Mbps) and lane count from DP_COMMON_CAP (or LOCAL & REMOTE). */
void ntasi_usb4_dp_decode_caps(
    uint32_t cap_word,
    uint32_t *out_max_rate_mbps,
    uint32_t *out_max_lanes
);

/* Bandwidth Allocation Mode helpers (USB4 Spec Section 10.6). */
uint32_t ntasi_usb4_dp_bw_granularity_mbps(uint32_t dp_cs2);
uint32_t ntasi_usb4_dp_estimate_bw_units(uint32_t link_speed_gbps, uint32_t granularity_mbps);
uint32_t ntasi_usb4_dp_pack_bw_cs2(
    uint32_t orig_cs2,
    uint8_t cm_id,
    uint8_t group_id,
    uint8_t estimated_bw_units
);
uint32_t ntasi_usb4_dp_pack_nrd_cs2(uint32_t orig_cs2, uint32_t cap_word);
uint32_t ntasi_usb4_dp_pack_alloc_bw_status(uint32_t orig_status, uint8_t alloc_bw_units);

/* Map sorted Host DP IN adapter list to Apple atc{p}-dpin{0..3} instance index & RC-relative offset. */
int ntasi_usb4_dp_dpin_index_from_port(
    const uint8_t *sorted_dpin_ports,
    size_t count,
    uint8_t adapter_port,
    uint32_t *out_index
);
uint32_t ntasi_usb4_dp_dpin_mmio_offset(uint32_t dpin_index);

/* USB4 HiFi Bi-Directional TMU register packing helpers (USB4 Spec Section 7.5). */
uint32_t ntasi_usb4_tmu_pack_rtr_cs0(uint32_t orig_cs0);
uint32_t ntasi_usb4_tmu_pack_rtr_cs3(uint32_t orig_cs3, uint16_t ts_packet_interval);

#endif /* NTASI_APPLE_USB4_DP_CORE_H */
