/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../AppleUsb4DpCore.h"
#include "../AppleUsb4TunnelCore.h"

static void
test_depth1_hop_plan(void)
{
    struct ntasi_usb4_dp_route_params p;
    struct ntasi_usb4_dp_hop_plan plan;
    uint8_t wire[8];

    memset(&p, 0, sizeof(p));
    p.tunnel_slot = 0u;
    p.depth = 1u;
    p.host_dpin_port = 5u;
    p.host_lane_port = 1u;
    p.d1_route = 1u;
    p.d1_up_lane_port = 1u;
    p.peer_dpout_port = 12u;

    assert(ntasi_usb4_dp_hop_plan_build(&p, &plan) == NTASI_USB4_DP_OK);
    assert(plan.video_lane_hop == 10u);
    assert(plan.aux_tx_lane_hop == 11u);
    assert(plan.aux_rx_lane_hop == 12u);
    assert(plan.hop_count == 6u);

    /* Hop 0: Video Host DP IN:9 -> Host Lane:10 (NFC, prio 1, credits 0, Apple host DP IN) */
    assert(plan.hops[0].route == 0u);
    assert(plan.hops[0].in_port == 5u && plan.hops[0].in_hop == 9u);
    assert(plan.hops[0].out_port == 1u && plan.hops[0].out_hop == 10u);
    assert(plan.hops[0].priority == 1u && plan.hops[0].initial_credits == 0u);
    assert(plan.hops[0].ingress_fc == 0u && plan.hops[0].egress_fc == 0u);
    assert(plan.hops[0].needs_nfc_credits == 1u && plan.hops[0].is_apple_host_dpin == 1u);

    /* Hop 1: Video Peer UpLane:10 -> Peer DP OUT:9 (NFC) */
    assert(plan.hops[1].route == 1u);
    assert(plan.hops[1].in_port == 1u && plan.hops[1].in_hop == 10u);
    assert(plan.hops[1].out_port == 12u && plan.hops[1].out_hop == 9u);
    assert(plan.hops[1].needs_nfc_credits == 1u && plan.hops[1].is_apple_host_dpin == 0u);

    /* Hop 2 & 3: AUX TX (FC, egress FC on source only) */
    assert(plan.hops[2].in_port == 5u && plan.hops[2].in_hop == 8u);
    assert(plan.hops[2].out_port == 1u && plan.hops[2].out_hop == 11u);
    assert(plan.hops[2].priority == 2u && plan.hops[2].initial_credits == 1u);
    assert(plan.hops[2].ingress_fc == 1u && plan.hops[2].egress_fc == 1u);

    assert(plan.hops[3].route == 1u && plan.hops[3].in_port == 1u && plan.hops[3].in_hop == 11u);
    assert(plan.hops[3].out_port == 12u && plan.hops[3].out_hop == 8u);
    assert(plan.hops[3].ingress_fc == 1u && plan.hops[3].egress_fc == 0u);

    /* Hop 4 & 5: AUX RX (Peer DP OUT -> Host DP IN) */
    assert(plan.hops[4].route == 1u && plan.hops[4].in_port == 12u && plan.hops[4].in_hop == 8u);
    assert(plan.hops[4].out_port == 1u && plan.hops[4].out_hop == 12u);
    assert(plan.hops[4].ingress_fc == 1u && plan.hops[4].egress_fc == 1u);

    assert(plan.hops[5].route == 0u && plan.hops[5].in_port == 1u && plan.hops[5].in_hop == 12u);
    assert(plan.hops[5].out_port == 5u && plan.hops[5].out_hop == 8u);
    assert(plan.hops[5].ingress_fc == 1u && plan.hops[5].egress_fc == 0u);

    /* Every hop encodes cleanly with ntasi_usb4_hop_encode */
    for (uint32_t i = 0u; i < plan.hop_count; i++) {
        struct ntasi_usb4_hop_fields f;
        memset(&f, 0, sizeof(f));
        f.out_hop = plan.hops[i].out_hop;
        f.out_port = plan.hops[i].out_port;
        f.initial_credits = plan.hops[i].initial_credits;
        f.priority = plan.hops[i].priority;
        f.weight = plan.hops[i].weight;
        f.valid = 1u;
        f.ingress_flow_control = plan.hops[i].ingress_fc;
        f.egress_flow_control = plan.hops[i].egress_fc;
        assert(ntasi_usb4_hop_encode(wire, &f) == NTASI_USB4_TUNNEL_OK);
    }
}

static void
test_depth2_hop_plan(void)
{
    struct ntasi_usb4_dp_route_params p;
    struct ntasi_usb4_dp_hop_plan plan;

    memset(&p, 0, sizeof(p));
    p.tunnel_slot = 1u;
    p.depth = 2u;
    p.host_dpin_port = 6u;
    p.host_lane_port = 1u;
    p.d1_route = 1u;
    p.d1_up_lane_port = 1u;
    p.d1_down_lane_port = 3u;
    p.d2_route = 0x301u;
    p.d2_up_lane_port = 1u;
    p.peer_dpout_port = 13u;

    assert(ntasi_usb4_dp_hop_plan_build(&p, &plan) == NTASI_USB4_DP_OK);
    assert(plan.video_lane_hop == 13u);
    assert(plan.aux_tx_lane_hop == 14u);
    assert(plan.aux_rx_lane_hop == 15u);
    assert(plan.hop_count == 9u);

    /* Verify internal Depth-1 hop has egress_fc=1 for AUX TX and AUX RX */
    assert(plan.hops[1].route == 1u && plan.hops[1].in_port == 1u && plan.hops[1].out_port == 3u);
    assert(plan.hops[4].route == 1u && plan.hops[4].ingress_fc == 1u && plan.hops[4].egress_fc == 1u);
    assert(plan.hops[5].route == 0x301u && plan.hops[5].ingress_fc == 1u && plan.hops[5].egress_fc == 0u);
    assert(plan.hops[7].route == 1u && plan.hops[7].in_port == 3u && plan.hops[7].out_port == 1u);
    assert(plan.hops[7].ingress_fc == 1u && plan.hops[7].egress_fc == 1u);
    assert(plan.hops[8].route == 0u && plan.hops[8].ingress_fc == 1u && plan.hops[8].egress_fc == 0u);
}

static void
test_nfc_and_register_packing(void)
{
    uint32_t nfc = 0u;
    /* Total buffers = 64, current NFC = 0 -> 12 default credits */
    assert(ntasi_usb4_dp_compute_lane_nfc_credits(64u << 20, 0u, &nfc) == NTASI_USB4_DP_OK);
    assert(nfc == 12u);
    /* Explicit min_dp_main_credits = 18 -> 18 credits */
    assert(ntasi_usb4_dp_compute_lane_nfc_credits(64u << 20, 18u, &nfc) == NTASI_USB4_DP_OK);
    assert(nfc == 18u);
    /* Almost full lane -> clamped to remaining free buffers */
    assert(ntasi_usb4_dp_compute_lane_nfc_credits((10u << 20) | 4u, 12u, &nfc) == NTASI_USB4_DP_OK);
    assert(nfc == 4u);
    /* Full lane -> error */
    assert(ntasi_usb4_dp_compute_lane_nfc_credits((10u << 20) | 8u, 12u, &nfc) == NTASI_USB4_DP_ERR_CREDITS);

    /* Apply NFC delta preserves upper bits and clamps floor/ceiling */
    uint32_t cs4 = (64u << 20) | 0x00010000u;
    cs4 = ntasi_usb4_dp_apply_nfc_delta(cs4, 5);
    assert((cs4 & 0x3FFu) == 5u && (cs4 >> 20) == 64u);
    cs4 = ntasi_usb4_dp_apply_nfc_delta(cs4, -10);
    assert((cs4 & 0x3FFu) == 0u && (cs4 >> 20) == 64u);

    /* CS_0 / CS_1 packing */
    assert(ntasi_usb4_dp_pack_cs0_hop(0x00000004u, 9u) == 0x00090004u);
    assert(ntasi_usb4_dp_pack_cs1_hops(0xC0000000u, 8u, 8u) == (0xC0000000u | 8u | (8u << 11)));
}

static void
test_caps_bw_and_dpin_mapping(void)
{
    uint32_t rate = 0u, lanes = 0u;
    ntasi_usb4_dp_decode_caps((NTASI_USB4_DP_CAP_RATE_HBR3 << 8) | (NTASI_USB4_DP_CAP_4_LANES << 12),
                              &rate, &lanes);
    assert(rate == 8100u && lanes == 4u);

    ntasi_usb4_dp_decode_caps(NTASI_USB4_DP_CAP_UHBR20 | (NTASI_USB4_DP_CAP_2_LANES << 12),
                              &rate, &lanes);
    assert(rate == 20000u && lanes == 2u);

    ntasi_usb4_dp_decode_caps(NTASI_USB4_DP_CAP_UHBR10 | (NTASI_USB4_DP_CAP_4_LANES << 12),
                              &rate, &lanes);
    assert(rate == 10000u && lanes == 4u);

    /* BW allocation math */
    assert(ntasi_usb4_dp_bw_granularity_mbps(0u) == 250u);
    assert(ntasi_usb4_dp_bw_granularity_mbps(1u << 11) == 500u);
    assert(ntasi_usb4_dp_bw_granularity_mbps(2u << 11) == 1000u);
    assert(ntasi_usb4_dp_estimate_bw_units(80u, 500u) == 144u);
    assert(ntasi_usb4_dp_estimate_bw_units(40u, 250u) == 144u);
    uint32_t cs2 = ntasi_usb4_dp_pack_bw_cs2(0x40u, 1u, 1u, 144u);
    assert((cs2 & NTASI_USB4_ADP_DP_CS_2_HPD) != 0u);
    assert((cs2 & NTASI_USB4_ADP_DP_CS_2_CMMS) != 0u);
    assert(((cs2 & NTASI_USB4_ADP_DP_CS_2_EST_BW_MASK) >> 24) == 144u);
    cs2 = ntasi_usb4_dp_pack_nrd_cs2(cs2, 0x85472335u);
    assert((cs2 & NTASI_USB4_ADP_DP_CS_2_NRD_MLC_MASK) == NTASI_USB4_DP_CAP_4_LANES);
    assert(((cs2 & NTASI_USB4_ADP_DP_CS_2_NRD_MLR_MASK) >> NTASI_USB4_ADP_DP_CS_2_NRD_MLR_SHIFT) == NTASI_USB4_DP_CAP_RATE_HBR3);
    assert((cs2 & NTASI_USB4_ADP_DP_CS_2_CMMS) != 0u);

    /* T6050 ACIO portmap DP IN ports: 5, 6, 9, 10 -> dpin0..3 */
    const uint8_t dpin_ports[4] = { 5u, 6u, 9u, 10u };
    uint32_t idx = 99u;
    assert(ntasi_usb4_dp_dpin_index_from_port(dpin_ports, 4u, 5u, &idx) == NTASI_USB4_DP_OK && idx == 0u);
    assert(ntasi_usb4_dp_dpin_index_from_port(dpin_ports, 4u, 6u, &idx) == NTASI_USB4_DP_OK && idx == 1u);
    assert(ntasi_usb4_dp_dpin_index_from_port(dpin_ports, 4u, 9u, &idx) == NTASI_USB4_DP_OK && idx == 2u);
    assert(ntasi_usb4_dp_dpin_index_from_port(dpin_ports, 4u, 10u, &idx) == NTASI_USB4_DP_OK && idx == 3u);
    assert(ntasi_usb4_dp_dpin_index_from_port(dpin_ports, 4u, 7u, &idx) == NTASI_USB4_DP_ERR_RANGE);

    /* T6050 RC-relative offsets */
    assert(ntasi_usb4_dp_dpin_mmio_offset(0u) == 0x390000u);
    assert(ntasi_usb4_dp_dpin_mmio_offset(1u) == 0x398000u);
    assert(ntasi_usb4_dp_dpin_mmio_offset(2u) == 0x3A8000u);
    assert(ntasi_usb4_dp_dpin_mmio_offset(3u) == 0x3B0000u);
    assert(ntasi_usb4_dp_dpin_mmio_offset(4u) == 0u);

    /* USB4 TMU HiFi Bi-Directional register packing */
    assert(ntasi_usb4_tmu_pack_rtr_cs0(0x43200335u) == 0x43200335u);
    assert(ntasi_usb4_tmu_pack_rtr_cs0(0x48000335u) == 0x43200335u);
    assert(ntasi_usb4_tmu_pack_rtr_cs3(0x00000000u, NTASI_USB4_TMU_RATE_HIFI) == 0x00100000u);
    assert(ntasi_usb4_tmu_pack_rtr_cs3(0x03E80042u, NTASI_USB4_TMU_RATE_HIFI) == 0x00100042u);
    assert(ntasi_usb4_tmu_pack_rtr_cs3(0x00100000u, NTASI_USB4_TMU_RATE_OFF) == 0x00000000u);
    assert(((0x00100000u | NTASI_USB4_TMU_ADP_CS_6_DTS) & ~NTASI_USB4_TMU_ADP_CS_6_DTS) == 0x00100000u);
}

int
main(void)
{
    test_depth1_hop_plan();
    test_depth2_hop_plan();
    test_nfc_and_register_packing();
    test_caps_bw_and_dpin_mapping();
    printf("AppleUsb4DpCoreTests: PASS\n");
    return 0;
}
