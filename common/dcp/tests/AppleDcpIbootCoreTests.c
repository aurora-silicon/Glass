/* SPDX-License-Identifier: MIT */
#include "../AppleDcpIbootCore.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-dcp-iboot: FAIL: %s\n", what);
        exit(1);
    }
}

static void check_bytes(const uint8_t *got, const uint8_t *want, size_t len, const char *what)
{
    if (memcmp(got, want, len) != 0) {
        printf("apple-dcp-iboot: FAIL: %s (byte mismatch)\n", what);
        for (size_t i = 0; i < len; i++)
            printf("  [%2zu] got 0x%02x want 0x%02x%s\n", i, got[i], want[i],
                   got[i] != want[i] ? "  <--" : "");
        exit(1);
    }
}

static uint32_t rd_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd_u64le(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}

/* ---- Opcodes (dcp_iboot.c:48-58) ---- */

static void test_opcodes(void)
{
    check(ASI_DCP_IB_OP_SET_SURFACE == 1, "op SET_SURFACE");
    check(ASI_DCP_IB_OP_SET_POWER == 2, "op SET_POWER");
    check(ASI_DCP_IB_OP_GET_HPD == 3, "op GET_HPD");
    check(ASI_DCP_IB_OP_GET_TIMING_MODES == 4, "op GET_TIMING_MODES");
    check(ASI_DCP_IB_OP_GET_COLOR_MODES == 5, "op GET_COLOR_MODES");
    check(ASI_DCP_IB_OP_SET_MODE == 6, "op SET_MODE");
    check(ASI_DCP_IB_OP_SWAP_BEGIN == 15, "op SWAP_BEGIN");
    check(ASI_DCP_IB_OP_SWAP_SET_LAYER == 16, "op SWAP_SET_LAYER");
    check(ASI_DCP_IB_OP_SWAP_END == 18, "op SWAP_END");
}

/* ---- txhdr pack / rxhdr parse ---- */

static void test_txhdr_pack(void)
{
    uint8_t out[ASI_DCP_IB_TXHDR_SIZE];
    check(asi_dcp_ib_txhdr_pack(1, 0xB4, out) == ASI_DCP_IB_TXHDR_SIZE, "txhdr_pack size");
    uint8_t want[16] = {0x01, 0, 0, 0, 0xB4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    check_bytes(out, want, 16, "txhdr op=1 len=0xB4");

    /* out==NULL still reports the size without writing. */
    check(asi_dcp_ib_txhdr_pack(1, 0xB4, NULL) == ASI_DCP_IB_TXHDR_SIZE, "txhdr_pack size-only");
}

static void test_rxhdr_parse(void)
{
    uint8_t in[8] = {0x03, 0, 0, 0, 0x0C, 0, 0, 0}; /* op=3 (GET_HPD), len=12 */
    uint32_t op = 0, len = 0;
    check(asi_dcp_ib_rxhdr_parse(in, sizeof(in), &op, &len) == ASI_DCP_OK, "rxhdr_parse ok");
    check(op == 3 && len == 12, "rxhdr_parse fields");

    check(asi_dcp_ib_rxhdr_parse(in, 7, &op, &len) == ASI_DCP_ERR_RANGE, "rxhdr_parse short");
    check(asi_dcp_ib_rxhdr_parse(NULL, sizeof(in), &op, &len) == ASI_DCP_ERR_ARGUMENT,
          "rxhdr_parse null in");
    check(asi_dcp_ib_rxhdr_parse(in, sizeof(in), NULL, &len) == ASI_DCP_ERR_ARGUMENT,
          "rxhdr_parse null op");
}

/* ---- generic msg_pack combinator ---- */

static void test_msg_pack_generic(void)
{
    uint8_t body[3] = {0xAA, 0xBB, 0xCC};
    uint8_t out[32];
    size_t len = 0;

    check(asi_dcp_ib_msg_pack(7, body, sizeof(body), out, sizeof(out), &len) == ASI_DCP_OK,
          "msg_pack ok");
    check(len == 19, "msg_pack total len 16+3");
    check(rd_u32le(out) == 7, "msg_pack op field");
    check(rd_u32le(out + 4) == 19, "msg_pack len field == total");
    check(memcmp(out + 16, body, 3) == 0, "msg_pack body bytes");

    /* out_cap too small. */
    check(asi_dcp_ib_msg_pack(7, body, sizeof(body), out, 18, &len) == ASI_DCP_ERR_RANGE,
          "msg_pack cap too small");

    /* Argument guards. */
    check(asi_dcp_ib_msg_pack(7, body, sizeof(body), NULL, sizeof(out), &len) ==
              ASI_DCP_ERR_ARGUMENT,
          "msg_pack null out");
    check(asi_dcp_ib_msg_pack(7, body, sizeof(body), out, sizeof(out), NULL) ==
              ASI_DCP_ERR_ARGUMENT,
          "msg_pack null out_len");
    check(asi_dcp_ib_msg_pack(7, NULL, sizeof(body), out, sizeof(out), &len) ==
              ASI_DCP_ERR_ARGUMENT,
          "msg_pack null body nonzero len");

    /* body_len == 0 with body == NULL is fine (header-only ops). */
    check(asi_dcp_ib_msg_pack(3, NULL, 0, out, sizeof(out), &len) == ASI_DCP_OK,
          "msg_pack null body zero len ok");
    check(len == 16, "msg_pack header-only len");

    /* A body too large for dcp_iboot's 0x4000 tx buffer is rejected
     * (dcp_iboot.c:169's assert). The bound check happens before any
     * dereference of `body`, so a small stand-in pointer is safe here. */
    uint8_t stub = 0;
    size_t oversized = ASI_DCP_IB_TXBUF_LEN - ASI_DCP_IB_TXHDR_SIZE + 1;
    check(asi_dcp_ib_msg_pack(1, &stub, oversized, out, sizeof(out), &len) ==
              ASI_DCP_ERR_RANGE,
          "msg_pack body too large for txbuf");
}

/* ---- SET_POWER (op 2): op=2 len=0x11 (16+1), length quirk ---- */

static void test_set_power(void)
{
    uint8_t out[ASI_DCP_IB_SET_POWER_MSG_SIZE];
    check(asi_dcp_ib_set_power_pack(true, out) == ASI_DCP_IB_SET_POWER_MSG_SIZE,
          "set_power size");
    check(ASI_DCP_IB_SET_POWER_MSG_SIZE == 17, "set_power msg size == 17 (0x11)");

    /* dcp-display-contract.md SS5.4: tx = 02 00 00 00 | 11 00 00 00 | 00*8 | 01 */
    uint8_t want[17] = {0x02, 0, 0, 0, 0x11, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01};
    check_bytes(out, want, 17, "set_power(true) vector");

    uint8_t out_off[ASI_DCP_IB_SET_POWER_MSG_SIZE];
    asi_dcp_ib_set_power_pack(false, out_off);
    check(out_off[16] == 0x00, "set_power(false) payload byte");
    check(rd_u32le(out_off) == 2 && rd_u32le(out_off + 4) == 0x11, "set_power(false) header");

    check(asi_dcp_ib_set_power_pack(true, NULL) == ASI_DCP_IB_SET_POWER_MSG_SIZE,
          "set_power size-only");
}

/* ---- SET_SURFACE (op 1) + dcp_layer_t worked vector ---- */

static void test_layer_pack_and_set_surface(void)
{
    /* dcp-display-contract.md SS5.4, m1n1's actual boot-fb values
     * (display.c:372-385): dva 0x10010000, stride 7680, w 1920, h 1080,
     * FMT_w30r(9), colorspace 2, EOTF_GAMMA_SDR(1), XFRM_NONE(0),
     * ADDR_PLANAR(1). */
    uint8_t layer[ASI_DCP_LAYER_SIZE];
    check(asi_dcp_layer_pack(0x10010000ull, 7680, ASI_DCP_ADDR_PLANAR, 1920, 1080,
                               ASI_DCP_FMT_W30R, 2, ASI_DCP_EOTF_GAMMA_SDR, ASI_DCP_XFRM_NONE,
                               layer) == ASI_DCP_LAYER_SIZE,
          "layer_pack size");

    uint8_t want_addr[8] = {0x00, 0x00, 0x01, 0x10, 0x00, 0x00, 0x00, 0x00};
    check_bytes(layer + 4, want_addr, 8, "layer plane[0].addr bytes (offset 4)");
    check(rd_u64le(layer + 4) == 0x10010000ull, "layer plane[0].addr value");

    uint8_t want_stride[4] = {0x00, 0x1E, 0x00, 0x00};
    check_bytes(layer + 16, want_stride, 4, "layer plane[0].stride bytes (offset 16)");

    uint8_t want_addrfmt[4] = {0x01, 0x00, 0x00, 0x00};
    check_bytes(layer + 36, want_addrfmt, 4, "layer plane[0].addr_format bytes (offset 36)");

    uint8_t want_planecnt[4] = {0x01, 0x00, 0x00, 0x00};
    check_bytes(layer + 136, want_planecnt, 4, "layer.plane_cnt bytes (offset 136)");

    check(rd_u32le(layer + 140) == 1920, "layer.width (offset 140)");
    check(rd_u32le(layer + 144) == 1080, "layer.height (offset 144)");
    check(rd_u32le(layer + 148) == 9, "layer.surface_fmt == FMT_w30r (offset 148)");
    check(rd_u32le(layer + 152) == 2, "layer.colorspace (offset 152)");
    check(rd_u32le(layer + 156) == 1, "layer.eotf == EOTF_GAMMA_SDR (offset 156)");
    check(layer[160] == 0, "layer.transform == XFRM_NONE (offset 160)");

    /* planes[1] / planes[2] are zeroed (single-plane RGB surface). */
    uint8_t zero44[ASI_DCP_PLANE_SIZE] = {0};
    check_bytes(layer + ASI_DCP_PLANE_SIZE, zero44, ASI_DCP_PLANE_SIZE, "layer plane[1] zeroed");
    check_bytes(layer + 2 * ASI_DCP_PLANE_SIZE, zero44, ASI_DCP_PLANE_SIZE,
                "layer plane[2] zeroed");

    /* Full SET_SURFACE message: op 1, len 16+164 = 0xB4 = 180. */
    uint8_t out[ASI_DCP_IB_SET_SURFACE_MSG_SIZE];
    check(asi_dcp_ib_set_surface_pack(0x10010000ull, 7680, ASI_DCP_ADDR_PLANAR, 1920, 1080,
                                        ASI_DCP_FMT_W30R, 2, ASI_DCP_EOTF_GAMMA_SDR,
                                        ASI_DCP_XFRM_NONE,
                                        out) == ASI_DCP_IB_SET_SURFACE_MSG_SIZE,
          "set_surface_pack size");
    check(ASI_DCP_IB_SET_SURFACE_MSG_SIZE == 180, "set_surface msg size == 180 (0xB4)");
    check(rd_u32le(out) == 1, "set_surface op == 1");
    check(rd_u32le(out + 4) == 0xB4, "set_surface len == 0xB4");
    check(memcmp(out + ASI_DCP_IB_TXHDR_SIZE, layer, ASI_DCP_LAYER_SIZE) == 0,
          "set_surface payload == layer bytes");
}

/* ---- GET_HPD (op 3) ---- */

static void test_get_hpd(void)
{
    uint8_t out[ASI_DCP_IB_HDR_ONLY_MSG_SIZE];
    check(asi_dcp_ib_get_hpd_pack(out) == ASI_DCP_IB_HDR_ONLY_MSG_SIZE, "get_hpd_pack size");
    check(rd_u32le(out) == 3 && rd_u32le(out + 4) == 16, "get_hpd request op/len");

    /* dcp-display-contract.md SS5.4: 01 00 00 00 | 08 00 00 00 | 04 00 00 00
     * -> hpd=true, timing_cnt=8, color_cnt=4. */
    uint8_t payload[ASI_DCP_GET_HPD_RESP_SIZE] = {0x01, 0, 0, 0, 0x08, 0, 0, 0, 0x04, 0, 0, 0};
    bool hpd = false;
    uint32_t timing_cnt = 0, color_cnt = 0;
    check(asi_dcp_ib_get_hpd_parse(payload, sizeof(payload), &hpd, &timing_cnt, &color_cnt) ==
              ASI_DCP_OK,
          "get_hpd_parse ok");
    check(hpd == true, "get_hpd hpd");
    check(timing_cnt == 8, "get_hpd timing_cnt");
    check(color_cnt == 4, "get_hpd color_cnt");

    check(asi_dcp_ib_get_hpd_parse(payload, 11, &hpd, &timing_cnt, &color_cnt) ==
              ASI_DCP_ERR_RANGE,
          "get_hpd_parse short payload");
}

static void test_get_modes_request(void)
{
    uint8_t out[ASI_DCP_IB_HDR_ONLY_MSG_SIZE];
    check(asi_dcp_ib_get_timing_modes_pack(out) == ASI_DCP_IB_HDR_ONLY_MSG_SIZE,
          "get_timing_modes_pack size");
    check(rd_u32le(out) == 4 && rd_u32le(out + 4) == 16, "get_timing_modes request op/len");

    check(asi_dcp_ib_get_color_modes_pack(out) == ASI_DCP_IB_HDR_ONLY_MSG_SIZE,
          "get_color_modes_pack size");
    check(rd_u32le(out) == 5 && rd_u32le(out + 4) == 16, "get_color_modes request op/len");
}

/* ---- SET_MODE (op 6) ---- */

static void test_set_mode(void)
{
    uint8_t timing[ASI_DCP_TIMING_MODE_SIZE];
    uint8_t color[ASI_DCP_COLOR_MODE_SIZE];
    check(asi_dcp_timing_mode_pack(1, 1920, 1080, 0x3C0000u, timing) ==
              ASI_DCP_TIMING_MODE_SIZE,
          "timing_mode_pack size");
    check(asi_dcp_color_mode_pack(1, ASI_DCP_CLR_BT601_709, ASI_DCP_EOTF_GAMMA_SDR,
                                    ASI_DCP_ENC_RGB, 32, color) == ASI_DCP_COLOR_MODE_SIZE,
          "color_mode_pack size");

    check(rd_u32le(timing) == 1 && rd_u32le(timing + 4) == 1920 && rd_u32le(timing + 8) == 1080 &&
              rd_u32le(timing + 12) == 0x3C0000u,
          "timing_mode fields");
    uint8_t zero8[8] = {0};
    check_bytes(timing + 16, zero8, 8, "timing_mode pad zeroed");

    check(rd_u32le(color) == 1 && rd_u32le(color + 4) == 1 && rd_u32le(color + 8) == 1 &&
              rd_u32le(color + 12) == 1 && rd_u32le(color + 16) == 32,
          "color_mode fields");
    uint8_t zero4[4] = {0};
    check_bytes(color + 20, zero4, 4, "color_mode pad zeroed");

    uint8_t out[ASI_DCP_IB_SET_MODE_MSG_SIZE];
    check(asi_dcp_ib_set_mode_pack(timing, color, out) == ASI_DCP_IB_SET_MODE_MSG_SIZE,
          "set_mode_pack size");
    check(ASI_DCP_IB_SET_MODE_MSG_SIZE == 64, "set_mode msg size == 64 (0x40)");
    check(rd_u32le(out) == 6, "set_mode op == 6");
    check(rd_u32le(out + 4) == 0x40, "set_mode len == 0x40");
    check(memcmp(out + ASI_DCP_IB_TXHDR_SIZE, timing, ASI_DCP_TIMING_MODE_SIZE) == 0,
          "set_mode payload timing bytes");
    check(memcmp(out + ASI_DCP_IB_TXHDR_SIZE + ASI_DCP_TIMING_MODE_SIZE, color,
                 ASI_DCP_COLOR_MODE_SIZE) == 0,
          "set_mode payload color bytes");
}

/* ---- SWAP_BEGIN (op 15) ---- */

static void test_swap_begin(void)
{
    uint8_t out[ASI_DCP_IB_HDR_ONLY_MSG_SIZE];
    check(asi_dcp_ib_swap_begin_pack(out) == ASI_DCP_IB_HDR_ONLY_MSG_SIZE,
          "swap_begin_pack size");
    check(rd_u32le(out) == 15 && rd_u32le(out + 4) == 16, "swap_begin request op/len");

    /* dcp-display-contract.md SS5.4: 01 00 00 00 | 00*8 | 2A 00 00 00 | ...
     * -> swap_id 0x2A at payload offset 12. */
    uint8_t payload[ASI_DCP_SWAP_START_RESP_SIZE] = {0x01, 0, 0, 0, 0, 0, 0, 0,
                                                        0,    0, 0, 0, 0x2A, 0, 0, 0,
                                                        0,    0, 0, 0};
    uint32_t swap_id = 0;
    check(asi_dcp_ib_swap_begin_parse(payload, sizeof(payload), &swap_id) == ASI_DCP_OK,
          "swap_begin_parse ok");
    check(swap_id == 0x2A, "swap_begin swap_id");

    check(asi_dcp_ib_swap_begin_parse(payload, 19, &swap_id) == ASI_DCP_ERR_RANGE,
          "swap_begin_parse short");
}

/* ---- SWAP_END (op 18) ---- */

static void test_swap_end(void)
{
    uint8_t out[ASI_DCP_IB_SWAP_END_MSG_SIZE];
    check(asi_dcp_ib_swap_end_pack(out) == ASI_DCP_IB_SWAP_END_MSG_SIZE, "swap_end_pack size");
    check(ASI_DCP_IB_SWAP_END_MSG_SIZE == 28, "swap_end msg size == 28 (0x1C)");

    check(rd_u32le(out) == 18, "swap_end op == 18 (0x12)");
    check(rd_u32le(out + 4) == 0x1C, "swap_end len == 0x1C");
    uint8_t zero12[12] = {0};
    check_bytes(out + ASI_DCP_IB_TXHDR_SIZE, zero12, 12, "swap_end 12 zero payload bytes");
}

/* ---- SWAP_SET_LAYER (op 16): firmware version gate ---- */

static void test_swap_set_layer_fw_gate(void)
{
    uint8_t layer[ASI_DCP_LAYER_SIZE];
    asi_dcp_layer_pack(0x20000000ull, 4096, ASI_DCP_ADDR_PLANAR, 1024, 768, ASI_DCP_FMT_BGRA,
                         2, ASI_DCP_EOTF_GAMMA_SDR, ASI_DCP_XFRM_NONE, layer);
    uint8_t src[ASI_DCP_RECT_SIZE], dst[ASI_DCP_RECT_SIZE];
    asi_dcp_rect_pack(1024, 768, 0, 0, src);
    asi_dcp_rect_pack(1024, 768, 10, 20, dst);

    /* fw < V13_3: 208-byte body, src at body offset 172. */
    uint8_t body_v12[ASI_DCP_SWAP_LAYER_CMD_SIZE];
    size_t body_v12_len = 0;
    check(asi_dcp_swap_layer_cmd_pack(false, 7, layer, src, dst, body_v12, sizeof(body_v12),
                                        &body_v12_len) == ASI_DCP_OK,
          "swap_layer_cmd_pack v12.3 ok");
    check(body_v12_len == 208, "swap_layer_cmd v12.3 body len == 208");
    check(rd_u32le(body_v12) == 0, "swap_layer_cmd v12.3 unk == 0");
    check(rd_u32le(body_v12 + 4) == 7, "swap_layer_cmd v12.3 layer_id");
    check(memcmp(body_v12 + 8, layer, ASI_DCP_LAYER_SIZE) == 0, "swap_layer_cmd v12.3 layer bytes");
    check(memcmp(body_v12 + 172, src, ASI_DCP_RECT_SIZE) == 0, "swap_layer_cmd v12.3 src @172");
    check(memcmp(body_v12 + 188, dst, ASI_DCP_RECT_SIZE) == 0, "swap_layer_cmd v12.3 dst @188");
    check(rd_u32le(body_v12 + 204) == 0, "swap_layer_cmd v12.3 unk2 == 0");

    /* fw >= V13_3: 216-byte body, src shifts to offset 180. */
    uint8_t body_v13[ASI_DCP_SWAP_LAYER_CMD_V13_3_SIZE];
    size_t body_v13_len = 0;
    check(asi_dcp_swap_layer_cmd_pack(true, 7, layer, src, dst, body_v13, sizeof(body_v13),
                                        &body_v13_len) == ASI_DCP_OK,
          "swap_layer_cmd_pack v13.3 ok");
    check(body_v13_len == 216, "swap_layer_cmd v13.3 body len == 216");
    check(memcmp(body_v13 + 8, layer, ASI_DCP_LAYER_SIZE) == 0, "swap_layer_cmd v13.3 layer bytes");
    check(rd_u32le(body_v13 + 172) == 0, "swap_layer_cmd v13.3 unk3 == 0");
    check(rd_u32le(body_v13 + 176) == 0, "swap_layer_cmd v13.3 unk4 == 0");
    check(memcmp(body_v13 + 180, src, ASI_DCP_RECT_SIZE) == 0, "swap_layer_cmd v13.3 src @180");
    check(memcmp(body_v13 + 196, dst, ASI_DCP_RECT_SIZE) == 0, "swap_layer_cmd v13.3 dst @196");
    check(rd_u32le(body_v13 + 212) == 0, "swap_layer_cmd v13.3 unk2 == 0");

    /* Same content, different fw flag: the first 172 bytes (unk/layer_id/layer)
     * are identical; only the tail differs by the inserted 8 bytes. */
    check(memcmp(body_v12, body_v13, 172) == 0, "swap_layer_cmd v12.3/v13.3 share the first 172 B");

    /* Full request message: header + body. */
    uint8_t msg_v12[ASI_DCP_IB_SWAP_SET_LAYER_MSG_SIZE];
    size_t msg_v12_len = 0;
    check(asi_dcp_ib_swap_set_layer_pack(false, 7, layer, src, dst, msg_v12, sizeof(msg_v12),
                                           &msg_v12_len) == ASI_DCP_OK,
          "swap_set_layer_pack v12.3 ok");
    check(msg_v12_len == ASI_DCP_IB_SWAP_SET_LAYER_MSG_SIZE, "swap_set_layer v12.3 total 224");
    check(rd_u32le(msg_v12) == 16, "swap_set_layer v12.3 op == 16");
    check(rd_u32le(msg_v12 + 4) == 224, "swap_set_layer v12.3 len == 224");

    uint8_t msg_v13[ASI_DCP_IB_SWAP_SET_LAYER_V13_3_MSG_SIZE];
    size_t msg_v13_len = 0;
    check(asi_dcp_ib_swap_set_layer_pack(true, 7, layer, src, dst, msg_v13, sizeof(msg_v13),
                                           &msg_v13_len) == ASI_DCP_OK,
          "swap_set_layer_pack v13.3 ok");
    check(msg_v13_len == ASI_DCP_IB_SWAP_SET_LAYER_V13_3_MSG_SIZE,
          "swap_set_layer v13.3 total 232");
    check(rd_u32le(msg_v13 + 4) == 232, "swap_set_layer v13.3 len == 232");

    /* Undersized output buffer is rejected, not silently truncated. */
    uint8_t small[10];
    size_t small_len = 0;
    check(asi_dcp_swap_layer_cmd_pack(false, 7, layer, src, dst, small, sizeof(small),
                                        &small_len) == ASI_DCP_ERR_RANGE,
          "swap_layer_cmd_pack rejects undersized out");
    check(asi_dcp_ib_swap_set_layer_pack(false, 7, layer, src, dst, small, sizeof(small),
                                           &small_len) == ASI_DCP_ERR_RANGE,
          "swap_set_layer_pack rejects undersized out");

    /* Argument guards. */
    check(asi_dcp_swap_layer_cmd_pack(false, 7, NULL, src, dst, body_v12, sizeof(body_v12),
                                        &body_v12_len) == ASI_DCP_ERR_ARGUMENT,
          "swap_layer_cmd_pack null layer");
}

/* ---- GET_TIMING_MODES / GET_COLOR_MODES reply array ---- */

static void test_modes_array_parse(void)
{
    /* Build a reply payload: u32 count=2, then 2 timing-mode entries. */
    uint8_t payload[ASI_DCP_MODES_RESP_HDR_SIZE + 2 * ASI_DCP_TIMING_MODE_SIZE];
    payload[0] = 2;
    payload[1] = payload[2] = payload[3] = 0;
    asi_dcp_timing_mode_pack(1, 1920, 1080, 0x3C0000u,
                               payload + ASI_DCP_MODES_RESP_HDR_SIZE);
    asi_dcp_timing_mode_pack(1, 3840, 2160, 0x3C0000u,
                               payload + ASI_DCP_MODES_RESP_HDR_SIZE + ASI_DCP_TIMING_MODE_SIZE);

    uint32_t count = 0;
    check(asi_dcp_ib_timing_modes_count_parse(payload, sizeof(payload), &count) == ASI_DCP_OK,
          "timing_modes_count_parse ok");
    check(count == 2, "timing_modes count == 2");

    uint32_t valid, width, height, fps;
    check(asi_dcp_timing_mode_at_parse(payload, sizeof(payload), 0, &valid, &width, &height,
                                         &fps) == ASI_DCP_OK,
          "timing_mode_at_parse[0] ok");
    check(valid == 1 && width == 1920 && height == 1080 && fps == 0x3C0000u,
          "timing_mode_at_parse[0] fields");

    check(asi_dcp_timing_mode_at_parse(payload, sizeof(payload), 1, &valid, &width, &height,
                                         &fps) == ASI_DCP_OK,
          "timing_mode_at_parse[1] ok");
    check(width == 3840 && height == 2160, "timing_mode_at_parse[1] fields");

    /* Out of range index. */
    check(asi_dcp_timing_mode_at_parse(payload, sizeof(payload), 2, &valid, &width, &height,
                                         &fps) == ASI_DCP_ERR_RANGE,
          "timing_mode_at_parse index == count rejected");

    /* Truncated payload (count claims 2 but buffer only holds 1). */
    check(asi_dcp_timing_mode_at_parse(payload, ASI_DCP_MODES_RESP_HDR_SIZE +
                                             ASI_DCP_TIMING_MODE_SIZE,
                                         1, &valid, &width, &height, &fps) == ASI_DCP_ERR_RANGE,
          "timing_mode_at_parse truncated payload rejected");

    /* Same shape for color modes. */
    uint8_t cpayload[ASI_DCP_MODES_RESP_HDR_SIZE + ASI_DCP_COLOR_MODE_SIZE];
    cpayload[0] = 1;
    cpayload[1] = cpayload[2] = cpayload[3] = 0;
    asi_dcp_color_mode_pack(1, ASI_DCP_CLR_BT2020, ASI_DCP_EOTF_GAMMA_HDR,
                              ASI_DCP_ENC_YCBCR_420, 30, cpayload + ASI_DCP_MODES_RESP_HDR_SIZE);

    uint32_t ccount = 0;
    check(asi_dcp_ib_color_modes_count_parse(cpayload, sizeof(cpayload), &ccount) ==
              ASI_DCP_OK,
          "color_modes_count_parse ok");
    check(ccount == 1, "color_modes count == 1");

    uint32_t cvalid, colorimetry, ceotf, encoding, bpp;
    check(asi_dcp_color_mode_at_parse(cpayload, sizeof(cpayload), 0, &cvalid, &colorimetry,
                                        &ceotf, &encoding, &bpp) == ASI_DCP_OK,
          "color_mode_at_parse[0] ok");
    check(cvalid == 1 && colorimetry == ASI_DCP_CLR_BT2020 && ceotf == ASI_DCP_EOTF_GAMMA_HDR &&
              encoding == ASI_DCP_ENC_YCBCR_420 && bpp == 30,
          "color_mode_at_parse[0] fields");

    check(asi_dcp_ib_timing_modes_count_parse(payload, 3, &count) == ASI_DCP_ERR_RANGE,
          "timing_modes_count_parse short payload");
}

/* ---- Argument validation across the surface ---- */

static void test_argument_validation(void)
{
    uint8_t layer[ASI_DCP_LAYER_SIZE];
    asi_dcp_layer_pack(0, 0, ASI_DCP_ADDR_PLANAR, 1, 1, ASI_DCP_FMT_BGRA, 0, 1, 0, layer);

    /* Size-only queries (out == NULL) never crash and report the fixed size. */
    check(asi_dcp_layer_pack(0, 0, 0, 0, 0, 0, 0, 0, 0, NULL) == ASI_DCP_LAYER_SIZE,
          "layer_pack size-only");
    check(asi_dcp_rect_pack(0, 0, 0, 0, NULL) == ASI_DCP_RECT_SIZE, "rect_pack size-only");
    check(asi_dcp_timing_mode_pack(0, 0, 0, 0, NULL) == ASI_DCP_TIMING_MODE_SIZE,
          "timing_mode_pack size-only");
    check(asi_dcp_color_mode_pack(0, 0, 0, 0, 0, NULL) == ASI_DCP_COLOR_MODE_SIZE,
          "color_mode_pack size-only");
    check(asi_dcp_ib_get_hpd_pack(NULL) == ASI_DCP_IB_HDR_ONLY_MSG_SIZE, "get_hpd size-only");
    check(asi_dcp_ib_swap_begin_pack(NULL) == ASI_DCP_IB_HDR_ONLY_MSG_SIZE,
          "swap_begin size-only");
    check(asi_dcp_ib_swap_end_pack(NULL) == ASI_DCP_IB_SWAP_END_MSG_SIZE, "swap_end size-only");
    check(asi_dcp_ib_set_surface_pack(0, 0, 0, 0, 0, 0, 0, 0, 0, NULL) ==
              ASI_DCP_IB_SET_SURFACE_MSG_SIZE,
          "set_surface size-only");

    /* Reply parsers reject NULL. */
    bool hpd = false;
    uint32_t a = 0, b = 0;
    uint8_t payload[ASI_DCP_GET_HPD_RESP_SIZE] = {0};
    check(asi_dcp_ib_get_hpd_parse(NULL, sizeof(payload), &hpd, &a, &b) == ASI_DCP_ERR_ARGUMENT,
          "get_hpd_parse null payload");
    check(asi_dcp_ib_get_hpd_parse(payload, sizeof(payload), NULL, &a, &b) ==
              ASI_DCP_ERR_ARGUMENT,
          "get_hpd_parse null hpd");
    check(asi_dcp_ib_swap_begin_parse(NULL, 20, &a) == ASI_DCP_ERR_ARGUMENT,
          "swap_begin_parse null payload");

    (void)layer;
}

int main(void)
{
    test_opcodes();
    test_txhdr_pack();
    test_rxhdr_parse();
    test_msg_pack_generic();
    test_set_power();
    test_layer_pack_and_set_surface();
    test_get_hpd();
    test_get_modes_request();
    test_set_mode();
    test_swap_begin();
    test_swap_end();
    test_swap_set_layer_fw_gate();
    test_modes_array_parse();
    test_argument_validation();

    printf("apple-dcp-iboot: iboot swap interface codec contract passed\n");
    return 0;
}
