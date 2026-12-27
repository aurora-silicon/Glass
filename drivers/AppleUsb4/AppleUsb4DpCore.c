/* SPDX-License-Identifier: MIT */
/** @file
  Portable USB4 DisplayPort tunneling core (USB4 Chapter 10 & Apple ACIO DP IN).
**/

#include "AppleUsb4DpCore.h"

static void
set_hop(
    struct ntasi_usb4_dp_hop_spec *h,
    uint64_t route,
    uint8_t in_port,
    uint16_t in_hop,
    uint8_t out_port,
    uint16_t out_hop,
    uint8_t priority,
    uint8_t weight,
    uint8_t initial_credits,
    uint8_t ingress_fc,
    uint8_t egress_fc,
    uint8_t path_kind,
    uint8_t needs_nfc,
    uint8_t is_apple_host_dpin
)
{
    h->route = route;
    h->in_port = in_port;
    h->in_hop = in_hop;
    h->out_port = out_port;
    h->out_hop = out_hop;
    h->priority = priority;
    h->weight = weight;
    h->initial_credits = initial_credits;
    h->ingress_fc = ingress_fc;
    h->egress_fc = egress_fc;
    h->shared_buf = 0u;
    h->path_kind = path_kind;
    h->needs_nfc_credits = needs_nfc;
    h->is_apple_host_dpin = is_apple_host_dpin;
}

int
ntasi_usb4_dp_hop_plan_build(
    const struct ntasi_usb4_dp_route_params *params,
    struct ntasi_usb4_dp_hop_plan *plan
)
{
    uint16_t v_hop;
    uint16_t tx_hop;
    uint16_t rx_hop;
    uint8_t aux_cr;
    uint32_t n = 0u;

    if (params == NULL || plan == NULL) {
        return NTASI_USB4_DP_ERR_ARGUMENT;
    }
    if (params->tunnel_slot > 3u || (params->depth != 1u && params->depth != 2u)) {
        return NTASI_USB4_DP_ERR_ARGUMENT;
    }
    if (params->host_dpin_port == 0u || params->host_dpin_port > 0x3Fu ||
        params->host_lane_port == 0u || params->host_lane_port > 0x3Fu ||
        params->d1_route == 0u || (params->d1_route >> 54) != 0u ||
        params->d1_up_lane_port == 0u || params->d1_up_lane_port > 0x3Fu ||
        params->peer_dpout_port == 0u || params->peer_dpout_port > 0x3Fu) {
        return NTASI_USB4_DP_ERR_ARGUMENT;
    }
    if (params->depth == 2u) {
        if (params->d1_down_lane_port == 0u || params->d1_down_lane_port > 0x3Fu ||
            params->d2_route == 0u || (params->d2_route >> 54) != 0u ||
            params->d2_up_lane_port == 0u || params->d2_up_lane_port > 0x3Fu) {
            return NTASI_USB4_DP_ERR_ARGUMENT;
        }
    }

    v_hop = (uint16_t)(NTASI_USB4_DP_LANE_HOP_BASE +
                       (uint16_t)params->tunnel_slot * NTASI_USB4_DP_LANE_HOP_STRIDE);
    tx_hop = (uint16_t)(v_hop + 1u);
    rx_hop = (uint16_t)(v_hop + 2u);
    aux_cr = (params->aux_credits != 0u && params->aux_credits <= 0x7Fu)
                 ? params->aux_credits
                 : NTASI_USB4_DP_AUX_CREDITS;

    plan->video_lane_hop = v_hop;
    plan->aux_tx_lane_hop = tx_hop;
    plan->aux_rx_lane_hop = rx_hop;

    if (params->depth == 1u) {
        /* 1. Video Main Link (Non-Flow-Controlled, priority 1, initial_credits = 0) */
        set_hop(&plan->hops[n++], 0u,
                params->host_dpin_port, NTASI_USB4_DP_ADP_VIDEO_HOP_ID,
                params->host_lane_port, v_hop,
                NTASI_USB4_DP_VIDEO_PRIORITY, NTASI_USB4_DP_VIDEO_WEIGHT,
                0u, 0u, 0u, NTASI_USB4_DP_PATH_VIDEO, 1u, 1u);
        set_hop(&plan->hops[n++], params->d1_route,
                params->d1_up_lane_port, v_hop,
                params->peer_dpout_port, NTASI_USB4_DP_ADP_VIDEO_HOP_ID,
                NTASI_USB4_DP_VIDEO_PRIORITY, NTASI_USB4_DP_VIDEO_WEIGHT,
                0u, 0u, 0u, NTASI_USB4_DP_PATH_VIDEO, 1u, 0u);

        /* 2. AUX TX (Host DP IN -> Peer DP OUT, flow-controlled) */
        set_hop(&plan->hops[n++], 0u,
                params->host_dpin_port, NTASI_USB4_DP_ADP_AUX_HOP_ID,
                params->host_lane_port, tx_hop,
                NTASI_USB4_DP_AUX_PRIORITY, NTASI_USB4_DP_AUX_WEIGHT,
                aux_cr, 1u, 1u, NTASI_USB4_DP_PATH_AUX_TX, 0u, 0u);
        set_hop(&plan->hops[n++], params->d1_route,
                params->d1_up_lane_port, tx_hop,
                params->peer_dpout_port, NTASI_USB4_DP_ADP_AUX_HOP_ID,
                NTASI_USB4_DP_AUX_PRIORITY, NTASI_USB4_DP_AUX_WEIGHT,
                aux_cr, 1u, 0u, NTASI_USB4_DP_PATH_AUX_TX, 0u, 0u);

        /* 3. AUX RX (Peer DP OUT -> Host DP IN, flow-controlled) */
        set_hop(&plan->hops[n++], params->d1_route,
                params->peer_dpout_port, NTASI_USB4_DP_ADP_AUX_HOP_ID,
                params->d1_up_lane_port, rx_hop,
                NTASI_USB4_DP_AUX_PRIORITY, NTASI_USB4_DP_AUX_WEIGHT,
                aux_cr, 1u, 1u, NTASI_USB4_DP_PATH_AUX_RX, 0u, 0u);
        set_hop(&plan->hops[n++], 0u,
                params->host_lane_port, rx_hop,
                params->host_dpin_port, NTASI_USB4_DP_ADP_AUX_HOP_ID,
                NTASI_USB4_DP_AUX_PRIORITY, NTASI_USB4_DP_AUX_WEIGHT,
                aux_cr, 1u, 0u, NTASI_USB4_DP_PATH_AUX_RX, 0u, 0u);
    } else {
        /* Depth-2: Host -> Depth-1 -> Depth-2 */
        /* 1. Video Main Link (3 hops, all NFC) */
        set_hop(&plan->hops[n++], 0u,
                params->host_dpin_port, NTASI_USB4_DP_ADP_VIDEO_HOP_ID,
                params->host_lane_port, v_hop,
                NTASI_USB4_DP_VIDEO_PRIORITY, NTASI_USB4_DP_VIDEO_WEIGHT,
                0u, 0u, 0u, NTASI_USB4_DP_PATH_VIDEO, 1u, 1u);
        set_hop(&plan->hops[n++], params->d1_route,
                params->d1_up_lane_port, v_hop,
                params->d1_down_lane_port, v_hop,
                NTASI_USB4_DP_VIDEO_PRIORITY, NTASI_USB4_DP_VIDEO_WEIGHT,
                0u, 0u, 0u, NTASI_USB4_DP_PATH_VIDEO, 1u, 0u);
        set_hop(&plan->hops[n++], params->d2_route,
                params->d2_up_lane_port, v_hop,
                params->peer_dpout_port, NTASI_USB4_DP_ADP_VIDEO_HOP_ID,
                NTASI_USB4_DP_VIDEO_PRIORITY, NTASI_USB4_DP_VIDEO_WEIGHT,
                0u, 0u, 0u, NTASI_USB4_DP_PATH_VIDEO, 1u, 0u);

        /* 2. AUX TX (3 hops, Egress FC on source + internal, off on destination) */
        set_hop(&plan->hops[n++], 0u,
                params->host_dpin_port, NTASI_USB4_DP_ADP_AUX_HOP_ID,
                params->host_lane_port, tx_hop,
                NTASI_USB4_DP_AUX_PRIORITY, NTASI_USB4_DP_AUX_WEIGHT,
                aux_cr, 1u, 1u, NTASI_USB4_DP_PATH_AUX_TX, 0u, 0u);
        set_hop(&plan->hops[n++], params->d1_route,
                params->d1_up_lane_port, tx_hop,
                params->d1_down_lane_port, tx_hop,
                NTASI_USB4_DP_AUX_PRIORITY, NTASI_USB4_DP_AUX_WEIGHT,
                aux_cr, 1u, 1u, NTASI_USB4_DP_PATH_AUX_TX, 0u, 0u);
        set_hop(&plan->hops[n++], params->d2_route,
                params->d2_up_lane_port, tx_hop,
                params->peer_dpout_port, NTASI_USB4_DP_ADP_AUX_HOP_ID,
                NTASI_USB4_DP_AUX_PRIORITY, NTASI_USB4_DP_AUX_WEIGHT,
                aux_cr, 1u, 0u, NTASI_USB4_DP_PATH_AUX_TX, 0u, 0u);

        /* 3. AUX RX (3 hops, Egress FC on source + internal, off on destination) */
        set_hop(&plan->hops[n++], params->d2_route,
                params->peer_dpout_port, NTASI_USB4_DP_ADP_AUX_HOP_ID,
                params->d2_up_lane_port, rx_hop,
                NTASI_USB4_DP_AUX_PRIORITY, NTASI_USB4_DP_AUX_WEIGHT,
                aux_cr, 1u, 1u, NTASI_USB4_DP_PATH_AUX_RX, 0u, 0u);
        set_hop(&plan->hops[n++], params->d1_route,
                params->d1_down_lane_port, rx_hop,
                params->d1_up_lane_port, rx_hop,
                NTASI_USB4_DP_AUX_PRIORITY, NTASI_USB4_DP_AUX_WEIGHT,
                aux_cr, 1u, 1u, NTASI_USB4_DP_PATH_AUX_RX, 0u, 0u);
        set_hop(&plan->hops[n++], 0u,
                params->host_lane_port, rx_hop,
                params->host_dpin_port, NTASI_USB4_DP_ADP_AUX_HOP_ID,
                NTASI_USB4_DP_AUX_PRIORITY, NTASI_USB4_DP_AUX_WEIGHT,
                aux_cr, 1u, 0u, NTASI_USB4_DP_PATH_AUX_RX, 0u, 0u);
    }

    plan->hop_count = n;
    return NTASI_USB4_DP_OK;
}

int
ntasi_usb4_dp_compute_lane_nfc_credits(
    uint32_t adp_cs4,
    uint32_t min_dp_main_credits,
    uint32_t *out_nfc_credits
)
{
    uint32_t cur_nfc;
    uint32_t total_bufs;
    uint32_t want;
    uint32_t free_bufs;

    if (out_nfc_credits == NULL) {
        return NTASI_USB4_DP_ERR_ARGUMENT;
    }

    cur_nfc = adp_cs4 & NTASI_USB4_ADP_CS_4_NFC_MASK;
    total_bufs = (adp_cs4 >> NTASI_USB4_ADP_CS_4_TOTAL_SHIFT) & NTASI_USB4_ADP_CS_4_TOTAL_MASK;

    if (min_dp_main_credits != 0u) {
        want = min_dp_main_credits;
    } else if (total_bufs == 0u) {
        want = NTASI_USB4_DP_DEFAULT_LANE_NFC_CREDITS;
    } else if (total_bufs <= 2u) {
        return NTASI_USB4_DP_ERR_CREDITS;
    } else {
        uint32_t cap = total_bufs - 2u;
        want = (cap < NTASI_USB4_DP_DEFAULT_LANE_NFC_CREDITS)
                   ? cap
                   : NTASI_USB4_DP_DEFAULT_LANE_NFC_CREDITS;
    }

    if (total_bufs != 0u) {
        if (cur_nfc + 2u >= total_bufs) {
            return NTASI_USB4_DP_ERR_CREDITS;
        }
        free_bufs = total_bufs - 2u - cur_nfc;
        if (want > free_bufs) {
            want = free_bufs;
        }
        if (want == 0u) {
            return NTASI_USB4_DP_ERR_CREDITS;
        }
    }

    if (cur_nfc + want > NTASI_USB4_ADP_CS_4_NFC_MASK) {
        return NTASI_USB4_DP_ERR_CREDITS;
    }

    *out_nfc_credits = want;
    return NTASI_USB4_DP_OK;
}

uint32_t
ntasi_usb4_dp_apply_nfc_delta(uint32_t adp_cs4, int32_t delta)
{
    int32_t cur = (int32_t)(adp_cs4 & NTASI_USB4_ADP_CS_4_NFC_MASK);
    int32_t next = cur + delta;
    uint32_t total_bufs = (adp_cs4 >> NTASI_USB4_ADP_CS_4_TOTAL_SHIFT) &
                          NTASI_USB4_ADP_CS_4_TOTAL_MASK;

    if (next < 0) {
        next = 0;
    }
    if ((uint32_t)next > NTASI_USB4_ADP_CS_4_NFC_MASK) {
        next = (int32_t)NTASI_USB4_ADP_CS_4_NFC_MASK;
    }
    if (total_bufs != 0u && (uint32_t)next > total_bufs) {
        next = (int32_t)total_bufs;
    }
    return (adp_cs4 & ~NTASI_USB4_ADP_CS_4_NFC_MASK) | ((uint32_t)next & NTASI_USB4_ADP_CS_4_NFC_MASK);
}

uint32_t
ntasi_usb4_dp_pack_cs0_hop(uint32_t orig_cs0, uint16_t video_hop_id)
{
    return (orig_cs0 & ~NTASI_USB4_ADP_DP_CS_0_VIDEO_HOP_MASK) |
           (((uint32_t)video_hop_id & 0x7FFu) << NTASI_USB4_ADP_DP_CS_0_VIDEO_HOP_SHIFT);
}

uint32_t
ntasi_usb4_dp_pack_cs1_hops(uint32_t orig_cs1, uint16_t aux_tx_hop, uint16_t aux_rx_hop)
{
    uint32_t mask = NTASI_USB4_ADP_DP_CS_1_AUX_TX_MASK | NTASI_USB4_ADP_DP_CS_1_AUX_RX_MASK;
    uint32_t val = ((uint32_t)aux_tx_hop & 0x7FFu) |
                   (((uint32_t)aux_rx_hop & 0x7FFu) << NTASI_USB4_ADP_DP_CS_1_AUX_RX_SHIFT);
    return (orig_cs1 & ~mask) | val;
}

void
ntasi_usb4_dp_decode_caps(
    uint32_t cap_word,
    uint32_t *out_max_rate_mbps,
    uint32_t *out_max_lanes
)
{
    uint32_t rate_code = (cap_word & NTASI_USB4_DP_CAP_RATE_MASK) >> NTASI_USB4_DP_CAP_RATE_SHIFT;
    uint32_t lane_code = (cap_word & NTASI_USB4_DP_CAP_LANES_MASK) >> NTASI_USB4_DP_CAP_LANES_SHIFT;
    uint32_t rate_mbps;
    uint32_t lanes;

    if ((cap_word & NTASI_USB4_DP_CAP_UHBR20) != 0u) {
        rate_mbps = 20000u;
    } else if ((cap_word & NTASI_USB4_DP_CAP_UHBR13_5) != 0u) {
        rate_mbps = 13500u;
    } else if ((cap_word & NTASI_USB4_DP_CAP_UHBR10) != 0u) {
        rate_mbps = 10000u;
    } else {
        switch (rate_code) {
        case NTASI_USB4_DP_CAP_RATE_RBR:  rate_mbps = 1620u; break;
        case NTASI_USB4_DP_CAP_RATE_HBR:  rate_mbps = 2700u; break;
        case NTASI_USB4_DP_CAP_RATE_HBR2: rate_mbps = 5400u; break;
        default:                          rate_mbps = 8100u; break;
        }
    }

    switch (lane_code) {
    case NTASI_USB4_DP_CAP_1_LANE:  lanes = 1u; break;
    case NTASI_USB4_DP_CAP_2_LANES: lanes = 2u; break;
    default:                        lanes = 4u; break;
    }

    if (out_max_rate_mbps != NULL) {
        *out_max_rate_mbps = rate_mbps;
    }
    if (out_max_lanes != NULL) {
        *out_max_lanes = lanes;
    }
}

uint32_t
ntasi_usb4_dp_bw_granularity_mbps(uint32_t dp_cs2)
{
    uint32_t gr = (dp_cs2 & NTASI_USB4_ADP_DP_CS_2_GR_MASK) >> NTASI_USB4_ADP_DP_CS_2_GR_SHIFT;
    switch (gr) {
    case NTASI_USB4_ADP_DP_CS_2_GR_0_25G: return 250u;
    case NTASI_USB4_ADP_DP_CS_2_GR_0_5G:  return 500u;
    case NTASI_USB4_ADP_DP_CS_2_GR_1G:    return 1000u;
    default:                              return 250u;
    }
}

uint32_t
ntasi_usb4_dp_estimate_bw_units(uint32_t link_speed_gbps, uint32_t granularity_mbps)
{
    uint32_t usable_mbps;
    uint32_t units;

    if (granularity_mbps == 0u) {
        return 0u;
    }
    if (link_speed_gbps == 0u) {
        link_speed_gbps = 40u;
    }
    /* Reserve 10% headroom for control, PCIe, and USB3 bulk traffic. */
    usable_mbps = link_speed_gbps * 900u;
    units = usable_mbps / granularity_mbps;
    if (units > 0xFFu) {
        units = 0xFFu;
    }
    return units;
}

uint32_t
ntasi_usb4_dp_pack_bw_cs2(
    uint32_t orig_cs2,
    uint8_t cm_id,
    uint8_t group_id,
    uint8_t estimated_bw_units
)
{
    uint32_t mask = NTASI_USB4_ADP_DP_CS_2_CM_ID_MASK |
                    NTASI_USB4_ADP_DP_CS_2_GROUP_ID_MASK |
                    NTASI_USB4_ADP_DP_CS_2_CMMS |
                    NTASI_USB4_ADP_DP_CS_2_EST_BW_MASK;
    uint32_t val = (((uint32_t)cm_id & 0xFu) << NTASI_USB4_ADP_DP_CS_2_CM_ID_SHIFT) |
                   (((uint32_t)group_id & 0x7u) << NTASI_USB4_ADP_DP_CS_2_GROUP_ID_SHIFT) |
                   NTASI_USB4_ADP_DP_CS_2_CMMS |
                   ((uint32_t)estimated_bw_units << NTASI_USB4_ADP_DP_CS_2_EST_BW_SHIFT);
    return (orig_cs2 & ~mask) | val;
}

uint32_t
ntasi_usb4_dp_pack_nrd_cs2(uint32_t orig_cs2, uint32_t cap_word)
{
    uint32_t rate_code = (cap_word & NTASI_USB4_DP_CAP_RATE_MASK) >> NTASI_USB4_DP_CAP_RATE_SHIFT;
    uint32_t lane_code = (cap_word & NTASI_USB4_DP_CAP_LANES_MASK) >> NTASI_USB4_DP_CAP_LANES_SHIFT;
    uint32_t mask = NTASI_USB4_ADP_DP_CS_2_NRD_MLC_MASK | NTASI_USB4_ADP_DP_CS_2_NRD_MLR_MASK;

    if (rate_code > NTASI_USB4_DP_CAP_RATE_HBR3) {
        rate_code = NTASI_USB4_DP_CAP_RATE_HBR3;
    }
    if (lane_code > NTASI_USB4_DP_CAP_4_LANES) {
        lane_code = NTASI_USB4_DP_CAP_4_LANES;
    }
    return (orig_cs2 & ~mask) |
           (lane_code & NTASI_USB4_ADP_DP_CS_2_NRD_MLC_MASK) |
           ((rate_code << NTASI_USB4_ADP_DP_CS_2_NRD_MLR_SHIFT) & NTASI_USB4_ADP_DP_CS_2_NRD_MLR_MASK);
}

uint32_t
ntasi_usb4_dp_pack_alloc_bw_status(uint32_t orig_status, uint8_t alloc_bw_units)
{
    return (orig_status & ~NTASI_USB4_DP_STATUS_ALLOC_BW_MASK) |
           ((uint32_t)alloc_bw_units << NTASI_USB4_DP_STATUS_ALLOC_BW_SHIFT);
}

int
ntasi_usb4_dp_dpin_index_from_port(
    const uint8_t *sorted_dpin_ports,
    size_t count,
    uint8_t adapter_port,
    uint32_t *out_index
)
{
    if (sorted_dpin_ports == NULL || out_index == NULL || count == 0u ||
        count > NTASI_APPLE_DPIN_MAX_INSTANCES) {
        return NTASI_USB4_DP_ERR_ARGUMENT;
    }
    for (size_t i = 0u; i < count; i++) {
        if (sorted_dpin_ports[i] == adapter_port) {
            *out_index = (uint32_t)i;
            return NTASI_USB4_DP_OK;
        }
    }
    return NTASI_USB4_DP_ERR_RANGE;
}

uint32_t
ntasi_usb4_dp_dpin_mmio_offset(uint32_t dpin_index)
{
    static const uint32_t kOffsets[NTASI_APPLE_DPIN_MAX_INSTANCES] = {
        0x390000u,
        0x398000u,
        0x3A8000u,
        0x3B0000u,
    };
    if (dpin_index >= NTASI_APPLE_DPIN_MAX_INSTANCES) {
        return 0u;
    }
    return kOffsets[dpin_index];
}

uint32_t
ntasi_usb4_tmu_pack_rtr_cs0(uint32_t orig_cs0)
{
    uint32_t v = orig_cs0 & ~NTASI_USB4_TMU_RTR_CS_0_TD;
    if ((v & NTASI_USB4_TMU_RTR_CS_0_FREQ_WIND_MASK) == 0u) {
        v |= (NTASI_USB4_TMU_FREQ_WINDOW_DEFAULT << NTASI_USB4_TMU_RTR_CS_0_FREQ_WIND_SHIFT) &
             NTASI_USB4_TMU_RTR_CS_0_FREQ_WIND_MASK;
    }
    return v;
}

uint32_t
ntasi_usb4_tmu_pack_rtr_cs3(uint32_t orig_cs3, uint16_t ts_packet_interval)
{
    return (orig_cs3 & ~NTASI_USB4_TMU_RTR_CS_3_TS_INT_MASK) |
           ((uint32_t)ts_packet_interval << NTASI_USB4_TMU_RTR_CS_3_TS_INT_SHIFT);
}
