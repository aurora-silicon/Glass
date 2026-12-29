/* SPDX-License-Identifier: MIT */
/*
 * Constants and struct layouts in this file are ported from
 * m1n1/src/dcp/dptx_port_ep.c / .h ("// SPDX-License-Identifier:
 * GPL-2.0-only OR MIT"), used under the MIT arm, and from
 * m1n1/src/afk.c (MIT, no dual-license caveat). See apple_dcp_dptx.h
 * for the full citation list and scope notes.
 */
#include "AppleDcpDptxCore.h"

#include <string.h>

/*
 * Little-endian byte marshaling helpers, mirroring apple_afk.c /
 * apple_dcp_iboot.c / apple_dcp_dcpep.c: the PACKED wire structs in
 * apple_dcp_dptx.h exist for compile-time _Static_assert of their
 * sizeof()/offsetof() against the source's layout; the functions below
 * write/read explicit LE bytes through those offsets instead of memcpy-ing
 * the struct, so output does not depend on host endianness or compiler
 * struct-layout ABI.
 */

static void put_u16le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static uint16_t get_u16le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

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

static uint64_t get_u64le(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}

/* =====================================================================
 * SS1. Connect target word + link rate enum
 * ===================================================================== */

uint32_t asi_dcpdptx_target(uint8_t core, uint8_t dfp, uint8_t die, bool connected)
{
    uint32_t v = 0;
    v |= ((uint32_t)core << 0) & (uint32_t)ASI_DCPDPTX_TARGET_CORE_MASK;
    v |= ((uint32_t)dfp << 4) & (uint32_t)ASI_DCPDPTX_TARGET_DFP_MASK;
    v |= ((uint32_t)die << 8) & (uint32_t)ASI_DCPDPTX_TARGET_DIE_MASK;
    if (connected)
        v |= (uint32_t)1u << ASI_DCPDPTX_TARGET_CONNECTED_BIT;
    return v;
}

void asi_dcpdptx_target_parse(uint32_t target, uint8_t *core, uint8_t *dfp, uint8_t *die,
                                 bool *connected)
{
    if (core)
        *core = (uint8_t)(target & (uint32_t)ASI_DCPDPTX_TARGET_CORE_MASK);
    if (dfp)
        *dfp = (uint8_t)((target & (uint32_t)ASI_DCPDPTX_TARGET_DFP_MASK) >> 4);
    if (die)
        *die = (uint8_t)((target & (uint32_t)ASI_DCPDPTX_TARGET_DIE_MASK) >> 8);
    if (connected)
        *connected = (target & ((uint32_t)1u << ASI_DCPDPTX_TARGET_CONNECTED_BIT)) != 0;
}

/* =====================================================================
 * SS2. DCP->AP dispatch table
 * ===================================================================== */

const struct asi_dcpdptx_apcall_entry asi_dcpdptx_apcall_table[ASI_DCPDPTX_APCALL_COUNT] = {
    {0, "ACTIVATE", ASI_DCPDPTX_APCALL_KIND_ACTIVATE},
    {1, "DEACTIVATE", ASI_DCPDPTX_APCALL_KIND_ECHO_ACK},
    {2, "GET_MAX_DRIVE_SETTINGS", ASI_DCPDPTX_APCALL_KIND_TYPED},
    {3, "SET_DRIVE_SETTINGS", ASI_DCPDPTX_APCALL_KIND_ECHO_ACK},
    {4, "GET_DRIVE_SETTINGS", ASI_DCPDPTX_APCALL_KIND_ECHO_ACK},
    {5, "WILL_CHANGE_LINK_CONFIG", ASI_DCPDPTX_APCALL_KIND_TYPED},
    {6, "DID_CHANGE_LINK_CONFIG", ASI_DCPDPTX_APCALL_KIND_TYPED},
    {7, "GET_MAX_LINK_RATE", ASI_DCPDPTX_APCALL_KIND_TYPED},
    {8, "GET_LINK_RATE", ASI_DCPDPTX_APCALL_KIND_TYPED},
    {9, "SET_LINK_RATE", ASI_DCPDPTX_APCALL_KIND_TYPED},
    {10, "GET_MAX_LANE_COUNT", ASI_DCPDPTX_APCALL_KIND_TYPED},
    {11, "GET_ACTIVE_LANE_COUNT", ASI_DCPDPTX_APCALL_KIND_ECHO_ACK},
    {12, "SET_ACTIVE_LANE_COUNT", ASI_DCPDPTX_APCALL_KIND_TYPED},
    {13, "GET_SUPPORTS_DOWN_SPREAD", ASI_DCPDPTX_APCALL_KIND_TYPED},
    {14, "GET_DOWN_SPREAD", ASI_DCPDPTX_APCALL_KIND_ECHO_ACK},
    {15, "SET_DOWN_SPREAD", ASI_DCPDPTX_APCALL_KIND_ECHO_ACK},
    {16, "GET_SUPPORTS_LANE_MAPPING", ASI_DCPDPTX_APCALL_KIND_ECHO_ACK},
    {17, "SET_LANE_MAP", ASI_DCPDPTX_APCALL_KIND_ECHO_ACK},
    {18, "GET_SUPPORTS_HPD", ASI_DCPDPTX_APCALL_KIND_TYPED},
    {19, "FORCE_HOTPLUG_DETECT", ASI_DCPDPTX_APCALL_KIND_ECHO_ACK},
    {20, "INACTIVE_SINK_DETECTED", ASI_DCPDPTX_APCALL_KIND_ECHO_ACK},
    {21, "SET_TILED_DISPLAY_HINTS", ASI_DCPDPTX_APCALL_KIND_TYPED},
    {22, "DEVICE_NOT_RESPONDING", ASI_DCPDPTX_APCALL_KIND_ECHO_ACK},
    {23, "DEVICE_BUSY_TIMEOUT", ASI_DCPDPTX_APCALL_KIND_ECHO_ACK},
    {24, "DEVICE_NOT_STARTED", ASI_DCPDPTX_APCALL_KIND_ECHO_ACK},
};

int asi_dcpdptx_apcall_lookup(uint32_t idx, const struct asi_dcpdptx_apcall_entry **out)
{
    if (out == NULL)
        return ASI_DCPDPTX_ERR_ARGUMENT;
    if (idx >= ASI_DCPDPTX_APCALL_COUNT)
        return ASI_DCPDPTX_ERR_NOT_FOUND;

    *out = &asi_dcpdptx_apcall_table[idx];
    return ASI_DCPDPTX_OK;
}

/* ---- SS2b. Typed reply structs ---- */

size_t asi_dcpdptx_apcall_link_rate_pack(uint32_t retcode, uint32_t link_rate,
                                            uint8_t out[ASI_DCPDPTX_APCALL_LINK_RATE_SIZE])
{
    memset(out, 0, ASI_DCPDPTX_APCALL_LINK_RATE_SIZE);
    put_u32le(out + offsetof(struct asi_dcpdptx_apcall_link_rate, retcode), retcode);
    put_u32le(out + offsetof(struct asi_dcpdptx_apcall_link_rate, link_rate), link_rate);
    return ASI_DCPDPTX_APCALL_LINK_RATE_SIZE;
}

int asi_dcpdptx_apcall_link_rate_parse(const uint8_t in[ASI_DCPDPTX_APCALL_LINK_RATE_SIZE],
                                          uint32_t *retcode, uint32_t *link_rate)
{
    if (in == NULL || retcode == NULL || link_rate == NULL)
        return ASI_DCPDPTX_ERR_ARGUMENT;

    *retcode = get_u32le(in + offsetof(struct asi_dcpdptx_apcall_link_rate, retcode));
    *link_rate = get_u32le(in + offsetof(struct asi_dcpdptx_apcall_link_rate, link_rate));
    return ASI_DCPDPTX_OK;
}

size_t asi_dcpdptx_apcall_lane_count_pack(uint32_t retcode, uint64_t lane_count,
                                             uint8_t out[ASI_DCPDPTX_APCALL_LANE_COUNT_SIZE])
{
    memset(out, 0, ASI_DCPDPTX_APCALL_LANE_COUNT_SIZE);
    put_u32le(out + offsetof(struct asi_dcpdptx_apcall_lane_count, retcode), retcode);
    put_u64le(out + offsetof(struct asi_dcpdptx_apcall_lane_count, lane_count), lane_count);
    return ASI_DCPDPTX_APCALL_LANE_COUNT_SIZE;
}

int asi_dcpdptx_apcall_lane_count_parse(const uint8_t in[ASI_DCPDPTX_APCALL_LANE_COUNT_SIZE],
                                           uint32_t *retcode, uint64_t *lane_count)
{
    if (in == NULL || retcode == NULL || lane_count == NULL)
        return ASI_DCPDPTX_ERR_ARGUMENT;

    *retcode = get_u32le(in + offsetof(struct asi_dcpdptx_apcall_lane_count, retcode));
    *lane_count = get_u64le(in + offsetof(struct asi_dcpdptx_apcall_lane_count, lane_count));
    return ASI_DCPDPTX_OK;
}

size_t asi_dcpdptx_apcall_support_pack(uint32_t retcode, uint32_t supported,
                                          uint8_t out[ASI_DCPDPTX_APCALL_SUPPORT_SIZE])
{
    memset(out, 0, ASI_DCPDPTX_APCALL_SUPPORT_SIZE);
    put_u32le(out + offsetof(struct asi_dcpdptx_apcall_support, retcode), retcode);
    put_u32le(out + offsetof(struct asi_dcpdptx_apcall_support, supported), supported);
    return ASI_DCPDPTX_APCALL_SUPPORT_SIZE;
}

int asi_dcpdptx_apcall_support_parse(const uint8_t in[ASI_DCPDPTX_APCALL_SUPPORT_SIZE],
                                        uint32_t *retcode, uint32_t *supported)
{
    if (in == NULL || retcode == NULL || supported == NULL)
        return ASI_DCPDPTX_ERR_ARGUMENT;

    *retcode = get_u32le(in + offsetof(struct asi_dcpdptx_apcall_support, retcode));
    *supported = get_u32le(in + offsetof(struct asi_dcpdptx_apcall_support, supported));
    return ASI_DCPDPTX_OK;
}

size_t asi_dcpdptx_apcall_max_drive_settings_pack(
    uint32_t retcode, uint32_t setting0, uint32_t setting1,
    uint8_t out[ASI_DCPDPTX_APCALL_MAX_DRIVE_SETTINGS_SIZE])
{
    size_t base = offsetof(struct asi_dcpdptx_apcall_max_drive_settings, max_drive_settings);

    memset(out, 0, ASI_DCPDPTX_APCALL_MAX_DRIVE_SETTINGS_SIZE);
    put_u32le(out + offsetof(struct asi_dcpdptx_apcall_max_drive_settings, retcode), retcode);
    put_u32le(out + base, setting0);
    put_u32le(out + base + 4, setting1);
    return ASI_DCPDPTX_APCALL_MAX_DRIVE_SETTINGS_SIZE;
}

int asi_dcpdptx_apcall_max_drive_settings_parse(
    const uint8_t in[ASI_DCPDPTX_APCALL_MAX_DRIVE_SETTINGS_SIZE], uint32_t *retcode,
    uint32_t *setting0, uint32_t *setting1)
{
    size_t base = offsetof(struct asi_dcpdptx_apcall_max_drive_settings, max_drive_settings);

    if (in == NULL || retcode == NULL || setting0 == NULL || setting1 == NULL)
        return ASI_DCPDPTX_ERR_ARGUMENT;

    *retcode = get_u32le(in + offsetof(struct asi_dcpdptx_apcall_max_drive_settings, retcode));
    *setting0 = get_u32le(in + base);
    *setting1 = get_u32le(in + base + 4);
    return ASI_DCPDPTX_OK;
}

size_t asi_dcpdptx_apcall_tiled_reply_pack(uint32_t retcode,
                                              uint8_t out[ASI_DCPDPTX_APCALL_TILED_SIZE])
{
    put_u32le(out, retcode);
    return ASI_DCPDPTX_APCALL_TILED_SIZE;
}

/* =====================================================================
 * SS3. The 68-byte std-service AP-call header + NOTIFY_ACK reply scheme
 * ===================================================================== */

size_t asi_dcpdptx_apcall_hdr_pack(uint32_t unk0, uint32_t unk1, uint32_t type, uint32_t len,
                                      uint32_t magic, uint8_t out[ASI_DCPDPTX_APCALL_HDR_SIZE])
{
    memset(out, 0, ASI_DCPDPTX_APCALL_HDR_SIZE);
    put_u32le(out + offsetof(struct asi_dcpdptx_apcall_hdr, unk0), unk0);
    put_u32le(out + offsetof(struct asi_dcpdptx_apcall_hdr, unk1), unk1);
    put_u32le(out + offsetof(struct asi_dcpdptx_apcall_hdr, type), type);
    put_u32le(out + offsetof(struct asi_dcpdptx_apcall_hdr, len), len);
    put_u32le(out + offsetof(struct asi_dcpdptx_apcall_hdr, magic), magic);
    return ASI_DCPDPTX_APCALL_HDR_SIZE;
}

int asi_dcpdptx_apcall_hdr_parse(const uint8_t in[ASI_DCPDPTX_APCALL_HDR_SIZE], uint32_t *unk0,
                                    uint32_t *unk1, uint32_t *type, uint32_t *len, uint32_t *magic)
{
    if (in == NULL || unk0 == NULL || unk1 == NULL || type == NULL || len == NULL || magic == NULL)
        return ASI_DCPDPTX_ERR_ARGUMENT;

    *unk0 = get_u32le(in + offsetof(struct asi_dcpdptx_apcall_hdr, unk0));
    *unk1 = get_u32le(in + offsetof(struct asi_dcpdptx_apcall_hdr, unk1));
    *type = get_u32le(in + offsetof(struct asi_dcpdptx_apcall_hdr, type));
    *len = get_u32le(in + offsetof(struct asi_dcpdptx_apcall_hdr, len));
    *magic = get_u32le(in + offsetof(struct asi_dcpdptx_apcall_hdr, magic));
    return ASI_DCPDPTX_OK;
}

int asi_dcpdptx_apcall_reply_payload_pack(const uint8_t call_hdr[ASI_DCPDPTX_APCALL_HDR_SIZE],
                                             const void *reply_body, size_t reply_body_len,
                                             uint8_t *out, size_t out_cap, size_t *payload_len)
{
    size_t total;

    if (call_hdr == NULL || out == NULL || payload_len == NULL)
        return ASI_DCPDPTX_ERR_ARGUMENT;
    if (reply_body_len > 0 && reply_body == NULL)
        return ASI_DCPDPTX_ERR_ARGUMENT;

    total = (size_t)ASI_DCPDPTX_APCALL_HDR_SIZE + reply_body_len;
    if (out_cap < total)
        return ASI_DCPDPTX_ERR_RANGE;

    memcpy(out, call_hdr, ASI_DCPDPTX_APCALL_HDR_SIZE);
    if (reply_body_len > 0)
        memcpy(out + ASI_DCPDPTX_APCALL_HDR_SIZE, reply_body, reply_body_len);

    *payload_len = total;
    return ASI_DCPDPTX_OK;
}

int asi_dcpdptx_notify_ack_pack(uint16_t hdr_seq, uint16_t sub_seq, const void *payload,
                                   size_t payload_len, uint8_t *out, size_t out_cap,
                                   size_t *total_len)
{
    size_t total;
    uint8_t *p;
    uint8_t *s;

    if (out == NULL || total_len == NULL)
        return ASI_DCPDPTX_ERR_ARGUMENT;
    if (payload_len > 0 && payload == NULL)
        return ASI_DCPDPTX_ERR_ARGUMENT;
    if (payload_len < 4)
        return ASI_DCPDPTX_ERR_ARGUMENT; /* would underflow inline_len = payload_len - 4 */

    total = (size_t)ASI_DCPDPTX_NOTIFY_ACK_ENVELOPE_SIZE + payload_len;
    if (out_cap < total)
        return ASI_DCPDPTX_ERR_RANGE;

    memset(out, 0, ASI_DCPDPTX_NOTIFY_ACK_ENVELOPE_SIZE);
    p = out;

    /* epic_hdr, afk.c:50-56, 471-472. */
    p[0] = 2; /* version */
    put_u16le(p + 1, hdr_seq);
    p[3] = 0; /* pad */
    put_u32le(p + 4, 0); /* unk */
    put_u64le(p + 8, 0); /* timestamp */

    /* epic_sub_hdr, afk.c:58-68, 474-480, at offset 16. */
    s = out + 16;
    put_u32le(s + 0, (uint32_t)payload_len); /* length */
    s[4] = 4; /* version */
    s[5] = (uint8_t)ASI_DCPDPTX_EPIC_CAT_REPLY; /* category */
    put_u16le(s + 6, (uint16_t)ASI_DCPDPTX_EPIC_SUBTYPE_STD_SERVICE); /* type */
    put_u64le(s + 8, 0); /* timestamp */
    put_u16le(s + 16, sub_seq); /* seq */
    s[18] = 0; /* unk */
    s[19] = 0x08; /* flags */
    put_u32le(s + 20, (uint32_t)(payload_len - 4)); /* inline_len */

    if (payload_len > 0)
        memcpy(out + ASI_DCPDPTX_NOTIFY_ACK_ENVELOPE_SIZE, payload, payload_len);

    *total_len = total;
    return ASI_DCPDPTX_OK;
}

/* =====================================================================
 * SS4. AP->DCP service calls
 * ===================================================================== */

int asi_dcpdptx_svc_call_pack(uint16_t group, uint32_t command, const void *data, size_t data_len,
                                 size_t pad, uint8_t *out, size_t out_cap, size_t *total_len)
{
    size_t total;

    if (out == NULL || total_len == NULL)
        return ASI_DCPDPTX_ERR_ARGUMENT;
    if (data_len > 0 && data == NULL)
        return ASI_DCPDPTX_ERR_ARGUMENT;

    total = (size_t)ASI_DCPDPTX_SVC_CALL_HDR_SIZE + data_len;
    if (out_cap < total)
        return ASI_DCPDPTX_ERR_RANGE;

    memset(out, 0, ASI_DCPDPTX_SVC_CALL_HDR_SIZE);
    put_u16le(out + offsetof(struct asi_dcpdptx_svc_call_hdr, group), group);
    put_u32le(out + offsetof(struct asi_dcpdptx_svc_call_hdr, command), command);
    put_u32le(out + offsetof(struct asi_dcpdptx_svc_call_hdr, data_len),
              (uint32_t)(data_len + pad));
    put_u32le(out + offsetof(struct asi_dcpdptx_svc_call_hdr, magic), ASI_DCPDPTX_SVC_CALL_MAGIC);

    if (data_len > 0)
        memcpy(out + ASI_DCPDPTX_SVC_CALL_HDR_SIZE, data, data_len);

    *total_len = total;
    return ASI_DCPDPTX_OK;
}

int asi_dcpdptx_svc_call_parse(const uint8_t *in, size_t in_len, uint16_t expect_group,
                                  uint32_t expect_command, uint32_t *data_len_field)
{
    uint16_t group;
    uint32_t command, magic;

    if (in == NULL || data_len_field == NULL)
        return ASI_DCPDPTX_ERR_ARGUMENT;
    if (in_len < ASI_DCPDPTX_SVC_CALL_HDR_SIZE)
        return ASI_DCPDPTX_ERR_RANGE;

    group = get_u16le(in + offsetof(struct asi_dcpdptx_svc_call_hdr, group));
    command = get_u32le(in + offsetof(struct asi_dcpdptx_svc_call_hdr, command));
    magic = get_u32le(in + offsetof(struct asi_dcpdptx_svc_call_hdr, magic));

    if (magic != ASI_DCPDPTX_SVC_CALL_MAGIC)
        return ASI_DCPDPTX_ERR_TYPE;
    if (group != expect_group || command != expect_command)
        return ASI_DCPDPTX_ERR_TYPE;

    *data_len_field = get_u32le(in + offsetof(struct asi_dcpdptx_svc_call_hdr, data_len));
    return ASI_DCPDPTX_OK;
}

size_t asi_dcpdptx_svc_call_buf_len(size_t data_len, size_t data_pad, size_t output_len,
                                       size_t output_pad)
{
    size_t req = data_len + data_pad;
    size_t resp = output_len + output_pad;
    size_t m = (req > resp) ? req : resp;
    return m + ASI_DCPDPTX_SVC_CALL_HDR_SIZE;
}

/* Method table (dptx_port_ep.c:143-213): name, (group, command), and the
 * {req,resp}{size,pad} values read directly from each call site's
 * afk_service_call() arguments. */
const struct asi_dcpdptx_svc_call_method
    asi_dcpdptx_svc_call_methods[ASI_DCPDPTX_SVC_CALL_METHOD_COUNT] = {
        /* validate: dptx_port_ep.c:143-163. */
        {"validate", 0, 12, ASI_DCPDPTX_CONNECTION_CMD_SIZE, 40, ASI_DCPDPTX_CONNECTION_CMD_SIZE,
         40},
        /* connect: dptx_port_ep.c:165-185. */
        {"connect", 0, 11, ASI_DCPDPTX_CONNECTION_CMD_SIZE, 24, ASI_DCPDPTX_CONNECTION_CMD_SIZE,
         24},
        /* request_display: dptx_port_ep.c:187-190. */
        {"request_display", 0, 6, 0, 16, 0, 16},
        /* release_display: dptx_port_ep.c:192-195. */
        {"release_display", 0, 7, 0, 16, 0, 16},
        /* set_hpd: dptx_port_ep.c:197-213. */
        {"set_hpd", 8, 8, ASI_DCPDPTX_HOTPLUG_CMD_SIZE, 12, ASI_DCPDPTX_HOTPLUG_CMD_SIZE, 12},
};

int asi_dcpdptx_svc_call_method_lookup(const char *name,
                                          const struct asi_dcpdptx_svc_call_method **out)
{
    size_t i;

    if (name == NULL || out == NULL)
        return ASI_DCPDPTX_ERR_ARGUMENT;

    for (i = 0; i < ASI_DCPDPTX_SVC_CALL_METHOD_COUNT; i++) {
        if (strcmp(name, asi_dcpdptx_svc_call_methods[i].name) == 0) {
            *out = &asi_dcpdptx_svc_call_methods[i];
            return ASI_DCPDPTX_OK;
        }
    }
    return ASI_DCPDPTX_ERR_NOT_FOUND;
}

size_t asi_dcpdptx_connection_cmd_pack(uint32_t unk, uint32_t target,
                                          uint8_t out[ASI_DCPDPTX_CONNECTION_CMD_SIZE])
{
    put_u32le(out + offsetof(struct asi_dcpdptx_connection_cmd, unk), unk);
    put_u32le(out + offsetof(struct asi_dcpdptx_connection_cmd, target), target);
    return ASI_DCPDPTX_CONNECTION_CMD_SIZE;
}

int asi_dcpdptx_connection_cmd_parse(const uint8_t in[ASI_DCPDPTX_CONNECTION_CMD_SIZE],
                                        uint32_t *unk, uint32_t *target)
{
    if (in == NULL || unk == NULL || target == NULL)
        return ASI_DCPDPTX_ERR_ARGUMENT;

    *unk = get_u32le(in + offsetof(struct asi_dcpdptx_connection_cmd, unk));
    *target = get_u32le(in + offsetof(struct asi_dcpdptx_connection_cmd, target));
    return ASI_DCPDPTX_OK;
}

size_t asi_dcpdptx_hotplug_cmd_pack(bool hpd, uint8_t out[ASI_DCPDPTX_HOTPLUG_CMD_SIZE])
{
    memset(out, 0, ASI_DCPDPTX_HOTPLUG_CMD_SIZE);
    put_u32le(out + offsetof(struct asi_dcpdptx_hotplug_cmd, unk), hpd ? 1u : 0u);
    return ASI_DCPDPTX_HOTPLUG_CMD_SIZE;
}

int asi_dcpdptx_hotplug_cmd_parse(const uint8_t in[ASI_DCPDPTX_HOTPLUG_CMD_SIZE], uint32_t *unk)
{
    if (in == NULL || unk == NULL)
        return ASI_DCPDPTX_ERR_ARGUMENT;

    *unk = get_u32le(in + offsetof(struct asi_dcpdptx_hotplug_cmd, unk));
    return ASI_DCPDPTX_OK;
}
