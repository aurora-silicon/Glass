/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DCP_AV_AUDIO_CORE_H
#define ASI_APPLE_DCP_AV_AUDIO_CORE_H

/*
 * Firmware 14.7+ / 27.x external DCP AV Audio endpoint (0x29,
 * dcpav-audio-interface-epic) protocol codec and OSSerialize element parser.
 *
 * Matches Aurora Silicon Linux drivers/gpu/drm/apple/{av.c,audio.c,parser.c}:
 *   - Endpoint 0x29 (AV_ENDPOINT on T8142 dcpext0/1)
 *   - Group 0: open=4 (32B), close=5 (16B), prepare=6 (64B), start_link=7 (64B),
 *              stop_link=10 (64B), unprepare=11 (64B)
 *   - Group 1: get_elements=16 (48B osobject hdr + OSSerialize binary blob),
 *              get_product_attrs=18
 *   - Group 2 report: command 1 = Terminate
 *   - Link calls carry the selected element's 32-byte ElementData cookie at
 *     body+0 (link source 0 at +32) and return status at reply+48 (0 = OK).
 *
 * Pure C11, host-testable, zero WDK dependency.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ASI_DCP_AV_ENDPOINT             0x29u
#define ASI_DCP_AV_AUDIO_SVC_NAME       "dcpav-audio-interface-epic"
#define ASI_DCP_AV_AUDIO_SVC_CUT_PREFIX "dcpav-audio-interface-ep"
#define ASI_DCP_AV_CEC_SVC_CUT_PREFIX   "dcpav-cec-interface-ep"

#define ASI_DCP_AV_GROUP_LINK           0u
#define ASI_DCP_AV_GROUP_INFO           1u
#define ASI_DCP_AV_GROUP_REPORT         2u

#define ASI_DCP_AV_V27_CMD_OPEN         4u
#define ASI_DCP_AV_V27_CMD_CLOSE        5u
#define ASI_DCP_AV_V27_CMD_PREPARE      6u
#define ASI_DCP_AV_V27_CMD_START_LINK   7u
#define ASI_DCP_AV_V27_CMD_STOP_LINK    10u
#define ASI_DCP_AV_V27_CMD_UNPREPARE    11u
#define ASI_DCP_AV_V27_CMD_GET_ELEMENTS 16u
#define ASI_DCP_AV_V27_CMD_GET_ATTRS    18u
#define ASI_DCP_AV_REPORT_TERMINATE     1u

#define ASI_DCP_AV_OPEN_SIZE            32u
#define ASI_DCP_AV_CLOSE_SIZE           16u
#define ASI_DCP_AV_LINK_BODY_SIZE       64u
#define ASI_DCP_AV_OSOBJ_HDR_SIZE       48u
#define ASI_DCP_AV_COOKIE_SIZE_V27      32u
#define ASI_DCP_AV_COOKIE_SIZE_LEGACY   24u
#define ASI_DCP_AV_MAX_ELEMENTS         64u

#define ASI_DCP_AV_FMT_LPCM             1u

/* CTA-861 rate bits */
#define ASI_DCP_AV_RATE_32000           (1u << 0)
#define ASI_DCP_AV_RATE_44100           (1u << 1)
#define ASI_DCP_AV_RATE_48000           (1u << 2)
#define ASI_DCP_AV_RATE_88200           (1u << 3)
#define ASI_DCP_AV_RATE_96000           (1u << 4)
#define ASI_DCP_AV_RATE_176400          (1u << 5)
#define ASI_DCP_AV_RATE_192000          (1u << 6)

/* CTA-861 LPCM depth bits */
#define ASI_DCP_AV_BITS_16              (1u << 0)
#define ASI_DCP_AV_BITS_20              (1u << 1)
#define ASI_DCP_AV_BITS_24              (1u << 2)

enum asi_dcp_av_status {
    ASI_DCP_AV_OK = 0,
    ASI_DCP_AV_ERR_ARGUMENT = -1,
    ASI_DCP_AV_ERR_RANGE = -2,
    ASI_DCP_AV_ERR_PROTO = -3,
    ASI_DCP_AV_ERR_FIRMWARE = -4,
    ASI_DCP_AV_ERR_NOT_FOUND = -5,
};

enum asi_dcp_av_link_op {
    ASI_DCP_AV_OP_OPEN = 0,
    ASI_DCP_AV_OP_CLOSE = 1,
    ASI_DCP_AV_OP_PREPARE = 2,
    ASI_DCP_AV_OP_START = 3,
    ASI_DCP_AV_OP_STOP = 4,
    ASI_DCP_AV_OP_UNPREPARE = 5,
    ASI_DCP_AV_OP_QUERY = 6,
};

/* One parsed element from GET_ELEMENTS (matches Linux parser.c). */
struct asi_dcp_av_element {
    uint32_t sample_rate;
    uint32_t sample_bits;
    uint32_t channel_mask; /* bit N set => N active channels supported */
    uint8_t  cookie[ASI_DCP_AV_COOKIE_SIZE_V27];
    uint8_t  cookie_len;   /* 32 on v14.7/v27, 24 on legacy */
};

struct asi_dcp_av_element_table {
    uint32_t count;
    struct asi_dcp_av_element items[ASI_DCP_AV_MAX_ELEMENTS];
};

struct asi_dcp_av_sink_caps {
    bool    present;
    uint8_t max_channels;
    uint8_t rate_mask;
    uint8_t bitdepth_mask;
    uint8_t speaker_alloc;
};

/* Service name matching (admits full, role-prefixed, and truncated compact names). */
bool asi_dcp_av_name_is_audio(const char *name);
bool asi_dcp_av_name_is_cec(const char *name);

/* Command ID lookup (0 if invalid). */
uint32_t asi_dcp_av_v27_command(enum asi_dcp_av_link_op op);

/* Default fallback sink caps (48/44.1/32 kHz, 16/24-bit, 2ch). */
void asi_dcp_av_default_sink_caps(struct asi_dcp_av_sink_caps *caps);

/* Pack / validate v27 OPEN (32B) and CLOSE (16B) payloads. */
int asi_dcp_av_check_open_reply(const uint8_t *reply, size_t len);
int asi_dcp_av_check_close_reply(const uint8_t *reply, size_t len);

/* Pack / validate v27 link command (PREPARE/START/STOP/UNPREPARE, 64B). */
int asi_dcp_av_pack_link_body(const uint8_t *cookie, size_t cookie_len,
                              uint8_t body_out[ASI_DCP_AV_LINK_BODY_SIZE]);
int asi_dcp_av_check_link_reply(const uint8_t *reply, size_t len, uint32_t *fw_status);

/* Pack / validate Group 1 OSObject call header (48B) for GET_ELEMENTS. */
int asi_dcp_av_pack_osobj_req(uint64_t max_output_size,
                              uint8_t hdr_out[ASI_DCP_AV_OSOBJ_HDR_SIZE]);
int asi_dcp_av_parse_osobj_reply(const uint8_t *reply, size_t reply_len,
                                 const uint8_t **payload_out, size_t *payload_len_out);

/* Parse Apple OSSerialize binary blob (starting with 0x000000d3) returned by
 * GET_ELEMENTS into an element table and summary sink capabilities. */
int asi_dcp_av_parse_elements_blob(const uint8_t *blob, size_t len,
                                   struct asi_dcp_av_element_table *table_out,
                                   struct asi_dcp_av_sink_caps *caps_out);

/* Select the matching ElementData cookie for a requested PCM stream format. */
int asi_dcp_av_select_cookie(const struct asi_dcp_av_element_table *table,
                             uint32_t sample_rate, uint32_t sample_bits,
                             uint32_t channels,
                             uint8_t cookie_out[ASI_DCP_AV_COOKIE_SIZE_V27],
                             uint8_t *cookie_len_out);

/* Returns true if an EP 0x29 report payload is DCPAV Terminate (group 2, cmd 1). */
bool asi_dcp_av_is_terminate_report(const uint8_t *data, size_t len);

#endif
