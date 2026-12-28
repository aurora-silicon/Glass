/* SPDX-License-Identifier: MIT */
#include "AppleDcpIbootCore.h"

#include <string.h>

/*
 * Little-endian byte marshaling helpers, mirroring apple_afk.c: the wire
 * structs in apple_dcp_iboot.h exist for compile-time _Static_assert of
 * sizeof()/offsetof() against dcp_iboot.{c,h}; the functions below write/
 * read explicit LE bytes through those offsets instead of memcpy-ing the
 * structs, so output does not depend on host endianness or struct-layout
 * ABI.
 */

static void put_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint32_t get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void put_u64le(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)((v >> (8 * i)) & 0xffu);
}

/* ---- Request header pack / reply header parse ---- */

size_t asi_dcp_ib_txhdr_pack(uint32_t op, uint32_t len, uint8_t out[ASI_DCP_IB_TXHDR_SIZE])
{
    if (out != NULL) {
        put_u32le(out + offsetof(struct asi_dcp_ib_txhdr, op), op);
        put_u32le(out + offsetof(struct asi_dcp_ib_txhdr, len), len);
        put_u32le(out + offsetof(struct asi_dcp_ib_txhdr, unk1), 0);
        put_u32le(out + offsetof(struct asi_dcp_ib_txhdr, unk2), 0);
    }
    return ASI_DCP_IB_TXHDR_SIZE;
}

int asi_dcp_ib_rxhdr_parse(const uint8_t *in, size_t in_len, uint32_t *op, uint32_t *len)
{
    if (in == NULL || op == NULL || len == NULL)
        return ASI_DCP_ERR_ARGUMENT;
    if (in_len < ASI_DCP_IB_RXHDR_SIZE)
        return ASI_DCP_ERR_RANGE;

    *op = get_u32le(in + offsetof(struct asi_dcp_ib_rxhdr, op));
    *len = get_u32le(in + offsetof(struct asi_dcp_ib_rxhdr, len));
    return ASI_DCP_OK;
}

int asi_dcp_ib_msg_pack(uint32_t op, const uint8_t *body, size_t body_len, uint8_t *out,
                          size_t out_cap, size_t *out_len)
{
    if (out == NULL || out_len == NULL || (body_len > 0 && body == NULL))
        return ASI_DCP_ERR_ARGUMENT;
    /* Mirrors dcp_ib_cmd's assert(in_size <= TXBUF_LEN - sizeof(struct
     * txcmd)) (dcp_iboot.c:169). */
    if (body_len > ASI_DCP_IB_TXBUF_LEN - ASI_DCP_IB_TXHDR_SIZE)
        return ASI_DCP_ERR_RANGE;

    size_t total = ASI_DCP_IB_TXHDR_SIZE + body_len;
    if (out_cap < total)
        return ASI_DCP_ERR_RANGE;

    asi_dcp_ib_txhdr_pack(op, (uint32_t)total, out);
    if (body_len > 0)
        memcpy(out + ASI_DCP_IB_TXHDR_SIZE, body, body_len);

    *out_len = total;
    return ASI_DCP_OK;
}

/* ---- Body packers ---- */

size_t asi_dcp_layer_pack(uint64_t addr, uint32_t stride, uint32_t addr_format, uint32_t width,
                            uint32_t height, uint32_t surface_fmt, uint32_t colorspace,
                            uint32_t eotf, uint8_t transform, uint8_t out[ASI_DCP_LAYER_SIZE])
{
    if (out != NULL) {
        memset(out, 0, ASI_DCP_LAYER_SIZE);

        size_t plane0 = offsetof(struct asi_dcp_layer, planes); /* + 0 * ASI_DCP_PLANE_SIZE */
        /* plane[0].unk1 = 0 (already memset), tile_size = 0, unk2[4] = 0, unk3 = 0. */
        put_u64le(out + plane0 + offsetof(struct asi_dcp_plane, addr), addr);
        put_u32le(out + plane0 + offsetof(struct asi_dcp_plane, stride), stride);
        put_u32le(out + plane0 + offsetof(struct asi_dcp_plane, addr_format), addr_format);
        /* planes[1], planes[2] stay zeroed (memset above). */

        put_u32le(out + offsetof(struct asi_dcp_layer, plane_cnt), 1); /* 1 for RGB (dcp-display-contract.md SS3.2) */
        put_u32le(out + offsetof(struct asi_dcp_layer, width), width);
        put_u32le(out + offsetof(struct asi_dcp_layer, height), height);
        put_u32le(out + offsetof(struct asi_dcp_layer, surface_fmt), surface_fmt);
        put_u32le(out + offsetof(struct asi_dcp_layer, colorspace), colorspace);
        put_u32le(out + offsetof(struct asi_dcp_layer, eotf), eotf);
        out[offsetof(struct asi_dcp_layer, transform)] = transform;
        /* padding[3] stays zeroed (memset above). */
    }
    return ASI_DCP_LAYER_SIZE;
}

size_t asi_dcp_rect_pack(uint32_t w, uint32_t h, uint32_t x, uint32_t y,
                           uint8_t out[ASI_DCP_RECT_SIZE])
{
    if (out != NULL) {
        put_u32le(out + offsetof(struct asi_dcp_rect, w), w);
        put_u32le(out + offsetof(struct asi_dcp_rect, h), h);
        put_u32le(out + offsetof(struct asi_dcp_rect, x), x);
        put_u32le(out + offsetof(struct asi_dcp_rect, y), y);
    }
    return ASI_DCP_RECT_SIZE;
}

size_t asi_dcp_timing_mode_pack(uint32_t valid, uint32_t width, uint32_t height, uint32_t fps,
                                  uint8_t out[ASI_DCP_TIMING_MODE_SIZE])
{
    if (out != NULL) {
        put_u32le(out + offsetof(struct asi_dcp_timing_mode, valid), valid);
        put_u32le(out + offsetof(struct asi_dcp_timing_mode, width), width);
        put_u32le(out + offsetof(struct asi_dcp_timing_mode, height), height);
        put_u32le(out + offsetof(struct asi_dcp_timing_mode, fps), fps);
        memset(out + offsetof(struct asi_dcp_timing_mode, pad), 0, 8);
    }
    return ASI_DCP_TIMING_MODE_SIZE;
}

size_t asi_dcp_color_mode_pack(uint32_t valid, uint32_t colorimetry, uint32_t eotf,
                                 uint32_t encoding, uint32_t bpp,
                                 uint8_t out[ASI_DCP_COLOR_MODE_SIZE])
{
    if (out != NULL) {
        put_u32le(out + offsetof(struct asi_dcp_color_mode, valid), valid);
        put_u32le(out + offsetof(struct asi_dcp_color_mode, colorimetry), colorimetry);
        put_u32le(out + offsetof(struct asi_dcp_color_mode, eotf), eotf);
        put_u32le(out + offsetof(struct asi_dcp_color_mode, encoding), encoding);
        put_u32le(out + offsetof(struct asi_dcp_color_mode, bpp), bpp);
        memset(out + offsetof(struct asi_dcp_color_mode, pad), 0, 4);
    }
    return ASI_DCP_COLOR_MODE_SIZE;
}

int asi_dcp_swap_layer_cmd_pack(bool fw_v13_3_plus, uint32_t layer_id,
                                  const uint8_t layer[ASI_DCP_LAYER_SIZE],
                                  const uint8_t src[ASI_DCP_RECT_SIZE],
                                  const uint8_t dst[ASI_DCP_RECT_SIZE], uint8_t *out,
                                  size_t out_cap, size_t *out_len)
{
    if (layer == NULL || src == NULL || dst == NULL || out == NULL || out_len == NULL)
        return ASI_DCP_ERR_ARGUMENT;

    if (!fw_v13_3_plus) {
        if (out_cap < ASI_DCP_SWAP_LAYER_CMD_SIZE)
            return ASI_DCP_ERR_RANGE;

        memset(out, 0, ASI_DCP_SWAP_LAYER_CMD_SIZE); /* unk = unk2 = 0 */
        put_u32le(out + offsetof(struct asi_dcp_swap_layer_cmd, layer_id), layer_id);
        memcpy(out + offsetof(struct asi_dcp_swap_layer_cmd, layer), layer, ASI_DCP_LAYER_SIZE);
        memcpy(out + offsetof(struct asi_dcp_swap_layer_cmd, src), src, ASI_DCP_RECT_SIZE);
        memcpy(out + offsetof(struct asi_dcp_swap_layer_cmd, dst), dst, ASI_DCP_RECT_SIZE);

        *out_len = ASI_DCP_SWAP_LAYER_CMD_SIZE;
        return ASI_DCP_OK;
    }

    if (out_cap < ASI_DCP_SWAP_LAYER_CMD_V13_3_SIZE)
        return ASI_DCP_ERR_RANGE;

    memset(out, 0, ASI_DCP_SWAP_LAYER_CMD_V13_3_SIZE); /* unk = unk3 = unk4 = unk2 = 0 */
    put_u32le(out + offsetof(struct asi_dcp_swap_layer_cmd_v13_3, layer_id), layer_id);
    memcpy(out + offsetof(struct asi_dcp_swap_layer_cmd_v13_3, layer), layer, ASI_DCP_LAYER_SIZE);
    memcpy(out + offsetof(struct asi_dcp_swap_layer_cmd_v13_3, src), src, ASI_DCP_RECT_SIZE);
    memcpy(out + offsetof(struct asi_dcp_swap_layer_cmd_v13_3, dst), dst, ASI_DCP_RECT_SIZE);

    *out_len = ASI_DCP_SWAP_LAYER_CMD_V13_3_SIZE;
    return ASI_DCP_OK;
}

/* ---- Named per-op request packers ---- */

size_t asi_dcp_ib_set_surface_pack(uint64_t addr, uint32_t stride, uint32_t addr_format,
                                     uint32_t width, uint32_t height, uint32_t surface_fmt,
                                     uint32_t colorspace, uint32_t eotf, uint8_t transform,
                                     uint8_t out[ASI_DCP_IB_SET_SURFACE_MSG_SIZE])
{
    if (out == NULL)
        return ASI_DCP_IB_SET_SURFACE_MSG_SIZE;

    uint8_t layer[ASI_DCP_LAYER_SIZE];
    asi_dcp_layer_pack(addr, stride, addr_format, width, height, surface_fmt, colorspace, eotf,
                         transform, layer);

    size_t len = 0;
    asi_dcp_ib_msg_pack(ASI_DCP_IB_OP_SET_SURFACE, layer, ASI_DCP_LAYER_SIZE, out,
                          ASI_DCP_IB_SET_SURFACE_MSG_SIZE, &len);
    return len;
}

size_t asi_dcp_ib_set_power_pack(bool power, uint8_t out[ASI_DCP_IB_SET_POWER_MSG_SIZE])
{
    if (out == NULL)
        return ASI_DCP_IB_SET_POWER_MSG_SIZE;

    /* Only 1 byte is actually transmitted (the length quirk); write it
     * directly rather than the full u32 dcp_ib_set_power stores host-side
     * (dcp_iboot.c:186-192). */
    uint8_t payload_byte = power ? 1u : 0u;

    size_t len = 0;
    asi_dcp_ib_msg_pack(ASI_DCP_IB_OP_SET_POWER, &payload_byte, 1, out,
                          ASI_DCP_IB_SET_POWER_MSG_SIZE, &len);
    return len;
}

static size_t hdr_only_pack(uint32_t op, uint8_t out[ASI_DCP_IB_HDR_ONLY_MSG_SIZE])
{
    if (out == NULL)
        return ASI_DCP_IB_HDR_ONLY_MSG_SIZE;

    size_t len = 0;
    asi_dcp_ib_msg_pack(op, NULL, 0, out, ASI_DCP_IB_HDR_ONLY_MSG_SIZE, &len);
    return len;
}

size_t asi_dcp_ib_get_hpd_pack(uint8_t out[ASI_DCP_IB_HDR_ONLY_MSG_SIZE])
{
    return hdr_only_pack(ASI_DCP_IB_OP_GET_HPD, out);
}

size_t asi_dcp_ib_get_timing_modes_pack(uint8_t out[ASI_DCP_IB_HDR_ONLY_MSG_SIZE])
{
    return hdr_only_pack(ASI_DCP_IB_OP_GET_TIMING_MODES, out);
}

size_t asi_dcp_ib_get_color_modes_pack(uint8_t out[ASI_DCP_IB_HDR_ONLY_MSG_SIZE])
{
    return hdr_only_pack(ASI_DCP_IB_OP_GET_COLOR_MODES, out);
}

size_t asi_dcp_ib_set_mode_pack(const uint8_t timing[ASI_DCP_TIMING_MODE_SIZE],
                                  const uint8_t color[ASI_DCP_COLOR_MODE_SIZE],
                                  uint8_t out[ASI_DCP_IB_SET_MODE_MSG_SIZE])
{
    if (out == NULL)
        return ASI_DCP_IB_SET_MODE_MSG_SIZE;

    uint8_t body[ASI_DCP_TIMING_MODE_SIZE + ASI_DCP_COLOR_MODE_SIZE];
    memcpy(body, timing, ASI_DCP_TIMING_MODE_SIZE);
    memcpy(body + ASI_DCP_TIMING_MODE_SIZE, color, ASI_DCP_COLOR_MODE_SIZE);

    size_t len = 0;
    asi_dcp_ib_msg_pack(ASI_DCP_IB_OP_SET_MODE, body, sizeof(body), out,
                          ASI_DCP_IB_SET_MODE_MSG_SIZE, &len);
    return len;
}

size_t asi_dcp_ib_swap_begin_pack(uint8_t out[ASI_DCP_IB_HDR_ONLY_MSG_SIZE])
{
    return hdr_only_pack(ASI_DCP_IB_OP_SWAP_BEGIN, out);
}

int asi_dcp_ib_swap_set_layer_pack(bool fw_v13_3_plus, uint32_t layer_id,
                                     const uint8_t layer[ASI_DCP_LAYER_SIZE],
                                     const uint8_t src[ASI_DCP_RECT_SIZE],
                                     const uint8_t dst[ASI_DCP_RECT_SIZE], uint8_t *out,
                                     size_t out_cap, size_t *out_len)
{
    uint8_t body[ASI_DCP_SWAP_LAYER_CMD_V13_3_SIZE]; /* largest of the two layouts */
    size_t body_len = 0;

    int rc = asi_dcp_swap_layer_cmd_pack(fw_v13_3_plus, layer_id, layer, src, dst, body,
                                           sizeof(body), &body_len);
    if (rc != ASI_DCP_OK)
        return rc;

    return asi_dcp_ib_msg_pack(ASI_DCP_IB_OP_SWAP_SET_LAYER, body, body_len, out, out_cap,
                                 out_len);
}

size_t asi_dcp_ib_swap_end_pack(uint8_t out[ASI_DCP_IB_SWAP_END_MSG_SIZE])
{
    if (out == NULL)
        return ASI_DCP_IB_SWAP_END_MSG_SIZE;

    uint8_t zero12[12] = {0}; /* dcp_iboot.c:293 memset(payload, 0, 12) */

    size_t len = 0;
    asi_dcp_ib_msg_pack(ASI_DCP_IB_OP_SWAP_END, zero12, sizeof(zero12), out,
                          ASI_DCP_IB_SWAP_END_MSG_SIZE, &len);
    return len;
}

/* ---- Reply parsers ---- */

int asi_dcp_ib_get_hpd_parse(const uint8_t *payload, size_t payload_len, bool *hpd,
                               uint32_t *timing_cnt, uint32_t *color_cnt)
{
    if (payload == NULL || hpd == NULL || timing_cnt == NULL || color_cnt == NULL)
        return ASI_DCP_ERR_ARGUMENT;
    if (payload_len < ASI_DCP_GET_HPD_RESP_SIZE)
        return ASI_DCP_ERR_RANGE;

    *hpd = payload[offsetof(struct asi_dcp_get_hpd_resp, hpd)] != 0;
    *timing_cnt = get_u32le(payload + offsetof(struct asi_dcp_get_hpd_resp, timing_cnt));
    *color_cnt = get_u32le(payload + offsetof(struct asi_dcp_get_hpd_resp, color_cnt));
    return ASI_DCP_OK;
}

int asi_dcp_ib_swap_begin_parse(const uint8_t *payload, size_t payload_len, uint32_t *swap_id)
{
    if (payload == NULL || swap_id == NULL)
        return ASI_DCP_ERR_ARGUMENT;
    if (payload_len < ASI_DCP_SWAP_START_RESP_SIZE)
        return ASI_DCP_ERR_RANGE;

    *swap_id = get_u32le(payload + offsetof(struct asi_dcp_swap_start_resp, swap_id));
    return ASI_DCP_OK;
}

static int modes_count_parse(const uint8_t *payload, size_t payload_len, uint32_t *count)
{
    if (payload == NULL || count == NULL)
        return ASI_DCP_ERR_ARGUMENT;
    if (payload_len < ASI_DCP_MODES_RESP_HDR_SIZE)
        return ASI_DCP_ERR_RANGE;

    *count = get_u32le(payload);
    return ASI_DCP_OK;
}

int asi_dcp_ib_timing_modes_count_parse(const uint8_t *payload, size_t payload_len,
                                          uint32_t *count)
{
    return modes_count_parse(payload, payload_len, count);
}

int asi_dcp_ib_color_modes_count_parse(const uint8_t *payload, size_t payload_len,
                                         uint32_t *count)
{
    return modes_count_parse(payload, payload_len, count);
}

int asi_dcp_timing_mode_at_parse(const uint8_t *payload, size_t payload_len, uint32_t index,
                                   uint32_t *valid, uint32_t *width, uint32_t *height,
                                   uint32_t *fps)
{
    uint32_t count = 0;
    int rc = modes_count_parse(payload, payload_len, &count);
    if (rc != ASI_DCP_OK)
        return rc;
    if (valid == NULL || width == NULL || height == NULL || fps == NULL)
        return ASI_DCP_ERR_ARGUMENT;
    if (index >= count)
        return ASI_DCP_ERR_RANGE;

    size_t entry_off = ASI_DCP_MODES_RESP_HDR_SIZE + (size_t)index * ASI_DCP_TIMING_MODE_SIZE;
    if (payload_len < entry_off + ASI_DCP_TIMING_MODE_SIZE)
        return ASI_DCP_ERR_RANGE;

    const uint8_t *entry = payload + entry_off;
    *valid = get_u32le(entry + offsetof(struct asi_dcp_timing_mode, valid));
    *width = get_u32le(entry + offsetof(struct asi_dcp_timing_mode, width));
    *height = get_u32le(entry + offsetof(struct asi_dcp_timing_mode, height));
    *fps = get_u32le(entry + offsetof(struct asi_dcp_timing_mode, fps));
    return ASI_DCP_OK;
}

int asi_dcp_color_mode_at_parse(const uint8_t *payload, size_t payload_len, uint32_t index,
                                  uint32_t *valid, uint32_t *colorimetry, uint32_t *eotf,
                                  uint32_t *encoding, uint32_t *bpp)
{
    uint32_t count = 0;
    int rc = modes_count_parse(payload, payload_len, &count);
    if (rc != ASI_DCP_OK)
        return rc;
    if (valid == NULL || colorimetry == NULL || eotf == NULL || encoding == NULL || bpp == NULL)
        return ASI_DCP_ERR_ARGUMENT;
    if (index >= count)
        return ASI_DCP_ERR_RANGE;

    size_t entry_off = ASI_DCP_MODES_RESP_HDR_SIZE + (size_t)index * ASI_DCP_COLOR_MODE_SIZE;
    if (payload_len < entry_off + ASI_DCP_COLOR_MODE_SIZE)
        return ASI_DCP_ERR_RANGE;

    const uint8_t *entry = payload + entry_off;
    *valid = get_u32le(entry + offsetof(struct asi_dcp_color_mode, valid));
    *colorimetry = get_u32le(entry + offsetof(struct asi_dcp_color_mode, colorimetry));
    *eotf = get_u32le(entry + offsetof(struct asi_dcp_color_mode, eotf));
    *encoding = get_u32le(entry + offsetof(struct asi_dcp_color_mode, encoding));
    *bpp = get_u32le(entry + offsetof(struct asi_dcp_color_mode, bpp));
    return ASI_DCP_OK;
}
