/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DCP_H17G_SYSTEM_CORE_H
#define ASI_APPLE_DCP_H17G_SYSTEM_CORE_H

/*
 * H17P/H17G system endpoint (0x20) EPIC messages, as Linux e50ba38 reads
 * them: afk.c afk_recv_handle() with the H17P header (a 16-byte epic_hdr,
 * then an 8-byte epic_sub_hdr_h17p {type, category, flags, tag}; the real
 * channel is the le16 at +2; announce subtype 0x11), afk_recv_handle_init()
 * for announces (a 32-byte service name, then properties), and systemep.c
 * powerlog_report() + parser.c parse_system_log_mnits() for the backlight
 * report: a serialized dictionary (header 0xd3) with logEvent "Display
 * (Event Forward)", mNits, iDAC and timestamp. On H17G this report, not a
 * D300 property, is where the firmware states the panel's brightness
 * (brightness.nits = mNits / 1000).
 *
 * Bytes in, facts out: no allocation, bounded nesting, every read checked.
 */

#include <stddef.h>
#include <stdint.h>

#define ASI_DCP_H17G_EPIC_HEADER_SIZE 24u /* epic_hdr + epic_sub_hdr_h17p */
#define ASI_DCP_H17G_SERVICE_NAME_SIZE 32u

enum asi_dcp_h17g_system_status {
    ASI_DCP_H17G_SYSTEM_OK = 0,
    ASI_DCP_H17G_SYSTEM_ERR_ARGUMENT = -370,
    ASI_DCP_H17G_SYSTEM_ERR_SHORT = -371,
    ASI_DCP_H17G_SYSTEM_ERR_FORMAT = -372,
};

enum asi_dcp_h17g_system_kind {
    ASI_DCP_H17G_SYSTEM_OTHER = 0,    /* parsed header, nothing we use */
    ASI_DCP_H17G_SYSTEM_ANNOUNCE = 1, /* service announce: name, channel */
    ASI_DCP_H17G_SYSTEM_MNITS = 2,    /* powerlog backlight report */
};

struct asi_dcp_h17g_system_msg {
    uint32_t kind;
    uint16_t channel;  /* EPIC channel (le16 at +2), not the queue channel */
    uint8_t subtype;   /* 0x11 announce, 0xc0 standard service */
    uint8_t category;  /* 0x00 report, 0x10 notify, ... */
    char name[ASI_DCP_H17G_SERVICE_NAME_SIZE + 1]; /* ANNOUNCE */
    uint32_t millinits; /* MNITS */
    int64_t idac;
    int64_t timestamp;
};

/* One drained AFK RX entry: queue entry `type` (EPIC type; 0 = notify) and
 * its payload. Returns OK with msg->kind set, or an error for a message too
 * short for the H17P header. A report that is not the mNits event is OTHER,
 * as in Linux (parse errors there are ignored too). */
int asi_dcp_h17g_system_parse(uint32_t type, const uint8_t *data, size_t size,
                              struct asi_dcp_h17g_system_msg *msg);

#endif
