/* SPDX-License-Identifier: MIT */
#include "../AppleDcpDptxCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-dcp-dptx: FAIL: %s\n", what);
        exit(1);
    }
}

static void check_bytes(const uint8_t *got, const uint8_t *want, size_t len, const char *what)
{
    if (memcmp(got, want, len) != 0) {
        printf("apple-dcp-dptx: FAIL: %s (byte mismatch)\n", what);
        for (size_t i = 0; i < len; i++)
            printf("  [%2zu] got 0x%02x want 0x%02x%s\n", i, got[i], want[i],
                   got[i] != want[i] ? "  <--" : "");
        exit(1);
    }
}

/* Small local helper the SS4 tests use to peek at a packed data_len field
 * without re-deriving offsetof by hand in the test file. */
static uint32_t get_u32le_test(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ---- Constants ---- */

static void test_constants(void)
{
    check(ASI_DCPDPTX_ENDPOINT == 0x2au, "endpoint 0x2a (dptx_port_ep.c:16, iboot.py:208)");
    check(ASI_DCPDPTX_TXBUF_LEN == 0x4000u, "txbuf len (dptx_port_ep.c:18)");
    check(ASI_DCPDPTX_RXBUF_LEN == 0x4000u, "rxbuf len (dptx_port_ep.c:19)");
    check(strcmp(ASI_DCPDPTX_SERVICE_NAME, "dcpdptx-port-epic") == 0,
          "service name (dptx_port_ep.c:481, dcpav.py:54)");
    check(strcmp(ASI_DCPDPTX_SERVICE_ECLASS, "AppleDCPDPTXRemotePort") == 0,
          "service eclass (dptx_port_ep.c:483)");
    check(ASI_DCPDPTX_MAX_PORTS == 2u, "max ports (dptx_port_ep.c:486-501, 515)");

    check(ASI_DCPDPTX_APCALL_COUNT == 25u, "apcall dispatch table size (dptx_port_ep.h:15-41)");
    check(ASI_DCPDPTX_SVC_CALL_METHOD_COUNT == 5u, "svc call method count (dptx_port_ep.c:143-213)");

    check(ASI_DCPDPTX_LINK_RATE_RBR == 0x06, "link rate RBR");
    check(ASI_DCPDPTX_LINK_RATE_HBR == 0x0a, "link rate HBR");
    check(ASI_DCPDPTX_LINK_RATE_HBR2 == 0x14, "link rate HBR2");
    check(ASI_DCPDPTX_LINK_RATE_HBR3 == 0x1e, "link rate HBR3 (dptx_port_ep.h:48-53)");

    check(ASI_DCPDPTX_SVC_CALL_MAGIC == 0x69706378u, "svc call magic \"xcpi\" (dptx_port_ep.c:75)");
    check(ASI_DCPDPTX_APCALL_HDR_SIZE == 68u, "apcall header size 68 (afk.c:423-430)");
    check(ASI_DCPDPTX_SVC_CALL_HDR_SIZE == 64u, "svc call header size 64 (dptx_port_ep.c:70-78)");
    check(ASI_DCPDPTX_NOTIFY_ACK_ENVELOPE_SIZE == 40u, "notify_ack envelope 16+24 (afk.c:50-68)");
    check(ASI_DCPDPTX_CONNECTION_UNK_MARKER == 0x100u, "connection unk marker (dptx_port_ep.c:159)");
    check(ASI_DCPDPTX_TILED_RETCODE_UNSUPPORTED == 1u, "tiled retcode (dptx_port_ep.c:422)");
}

/* ---- SS1: connect target word ---- */

static void test_target(void)
{
    /* common/dcp/README.md SS5.4 worked vector. */
    uint32_t t = asi_dcpdptx_target(0, 5, 1, true);
    check(t == 0x8150u, "target worked vector core=0 dfp=5 die=1 connected -> 0x8150");

    /* connected=false clears bit 15 but leaves the rest. */
    uint32_t t2 = asi_dcpdptx_target(0, 5, 1, false);
    check(t2 == 0x0150u, "target connected=false clears bit 15");

    /* Round trip. */
    uint8_t core = 0xff, dfp = 0xff, die = 0xff;
    bool connected = false;
    asi_dcpdptx_target_parse(t, &core, &dfp, &die, &connected);
    check(core == 0 && dfp == 5 && die == 1 && connected, "target_parse round trip");

    /* Max field values (CORE/DFP are 4 bits, DIE is 4 bits). */
    uint32_t t3 = asi_dcpdptx_target(0xf, 0xf, 0xf, true);
    check(t3 == 0x8fffu, "target all-ones fields");
    asi_dcpdptx_target_parse(t3, &core, &dfp, &die, &connected);
    check(core == 0xf && dfp == 0xf && die == 0xf && connected, "target_parse all-ones round trip");

    /* NULL out-params are all individually optional. */
    asi_dcpdptx_target_parse(t, NULL, NULL, NULL, NULL);
}

/* ---- SS2: DCP->AP dispatch table ---- */

static void test_apcall_table(void)
{
    const struct asi_dcpdptx_apcall_entry *e = NULL;

    check(asi_dcpdptx_apcall_lookup(0, &e) == ASI_DCPDPTX_OK, "lookup idx 0");
    check(strcmp(e->name, "ACTIVATE") == 0 && e->kind == ASI_DCPDPTX_APCALL_KIND_ACTIVATE,
          "idx 0 ACTIVATE (dptx_port_ep.h:16, c:455-460)");

    check(asi_dcpdptx_apcall_lookup(1, &e) == ASI_DCPDPTX_OK, "lookup idx 1");
    check(strcmp(e->name, "DEACTIVATE") == 0 && e->kind == ASI_DCPDPTX_APCALL_KIND_ECHO_ACK,
          "idx 1 DEACTIVATE echo-ack (dptx_port_ep.c:466-471)");

    check(asi_dcpdptx_apcall_lookup(7, &e) == ASI_DCPDPTX_OK, "lookup idx 7");
    check(strcmp(e->name, "GET_MAX_LINK_RATE") == 0 && e->kind == ASI_DCPDPTX_APCALL_KIND_TYPED,
          "idx 7 GET_MAX_LINK_RATE typed (dptx_port_ep.c:231-244)");

    check(asi_dcpdptx_apcall_lookup(12, &e) == ASI_DCPDPTX_OK, "lookup idx 12");
    check(strcmp(e->name, "SET_ACTIVE_LANE_COUNT") == 0 && e->kind == ASI_DCPDPTX_APCALL_KIND_TYPED,
          "idx 12 SET_ACTIVE_LANE_COUNT typed (dptx_port_ep.c:261-293)");

    check(asi_dcpdptx_apcall_lookup(21, &e) == ASI_DCPDPTX_OK, "lookup idx 21");
    check(strcmp(e->name, "SET_TILED_DISPLAY_HINTS") == 0 &&
              e->kind == ASI_DCPDPTX_APCALL_KIND_TYPED,
          "idx 21 SET_TILED_DISPLAY_HINTS typed (dptx_port_ep.c:413-424)");

    /* An index with no explicit case at all -- falls into `default`, same
     * echo-ack behavior as DEACTIVATE (dptx_port_ep.c:461-464). */
    check(asi_dcpdptx_apcall_lookup(24, &e) == ASI_DCPDPTX_OK, "lookup idx 24");
    check(strcmp(e->name, "DEVICE_NOT_STARTED") == 0 && e->kind == ASI_DCPDPTX_APCALL_KIND_ECHO_ACK,
          "idx 24 DEVICE_NOT_STARTED echo-ack (no case label, dptx_port_ep.c:40)");

    check(asi_dcpdptx_apcall_lookup(25, &e) == ASI_DCPDPTX_ERR_NOT_FOUND, "lookup idx 25 OOB");
    check(asi_dcpdptx_apcall_lookup(1000, &e) == ASI_DCPDPTX_ERR_NOT_FOUND, "lookup idx 1000 OOB");
    check(asi_dcpdptx_apcall_lookup(0, NULL) == ASI_DCPDPTX_ERR_ARGUMENT, "lookup null out");

    /* Every table entry's idx field matches its own array index, and every
     * enum value 0..24 is exactly represented once. */
    for (uint32_t i = 0; i < ASI_DCPDPTX_APCALL_COUNT; i++) {
        check(asi_dcpdptx_apcall_table[i].idx == i, "apcall_table idx matches array position");
        check(asi_dcpdptx_apcall_table[i].name != NULL, "apcall_table entry has a name");
    }
}

/* ---- SS2b: typed reply structs ---- */

static void test_typed_replies(void)
{
    uint8_t out[32];

    /* common/dcp/README.md SS5.4: "apcall reply for GET_MAX_LINK_RATE:
     * 32 bytes, retcode@0 = 0, link_rate@16 = 0x1E (HBR3)". */
    check(asi_dcpdptx_apcall_link_rate_pack(0, ASI_DCPDPTX_LINK_RATE_HBR3, out) == 32,
          "link_rate_pack returns 32");
    check(out[0] == 0 && out[16] == 0x1e, "link_rate_pack worked vector byte positions");
    uint32_t retcode = 0xff, link_rate = 0xff;
    check(asi_dcpdptx_apcall_link_rate_parse(out, &retcode, &link_rate) == ASI_DCPDPTX_OK,
          "link_rate_parse ok");
    check(retcode == 0 && link_rate == ASI_DCPDPTX_LINK_RATE_HBR3, "link_rate_parse round trip");
    check(asi_dcpdptx_apcall_link_rate_parse(NULL, &retcode, &link_rate) ==
              ASI_DCPDPTX_ERR_ARGUMENT,
          "link_rate_parse null in");

    /* m1n1's own GET_MAX_LANE_COUNT answer: lane_count=4 (dptx_port_ep.c:256). */
    check(asi_dcpdptx_apcall_lane_count_pack(0, ASI_DCPDPTX_M1N1_MAX_LANE_COUNT, out) == 32,
          "lane_count_pack returns 32");
    check(out[16] == 4 && out[17] == 0 && out[23] == 0, "lane_count_pack u64 at offset 16, LE");
    uint64_t lane_count = 0xff;
    check(asi_dcpdptx_apcall_lane_count_parse(out, &retcode, &lane_count) == ASI_DCPDPTX_OK,
          "lane_count_parse ok");
    check(retcode == 0 && lane_count == 4, "lane_count_parse round trip");

    /* GET_SUPPORTS_HPD / GET_SUPPORTS_DOWN_SPREAD: m1n1 always answers 0
     * (dptx_port_ep.c:395, 409). */
    check(asi_dcpdptx_apcall_support_pack(0, ASI_DCPDPTX_M1N1_SUPPORTS_HPD, out) == 32,
          "support_pack returns 32");
    uint32_t supported = 0xff;
    check(asi_dcpdptx_apcall_support_parse(out, &retcode, &supported) == ASI_DCPDPTX_OK &&
              supported == 0,
          "support_parse round trip");

    /* GET_MAX_DRIVE_SETTINGS: m1n1 always answers {3, 3} (dptx_port_ep.c:225-226). */
    check(asi_dcpdptx_apcall_max_drive_settings_pack(0, ASI_DCPDPTX_M1N1_MAX_DRIVE_SETTING_0,
                                                        ASI_DCPDPTX_M1N1_MAX_DRIVE_SETTING_1,
                                                        out) == 32,
          "max_drive_settings_pack returns 32");
    check(out[16] == 3 && out[20] == 3, "max_drive_settings_pack values at offsets 16/20");
    uint32_t s0 = 0xff, s1 = 0xff;
    check(asi_dcpdptx_apcall_max_drive_settings_parse(out, &retcode, &s0, &s1) == ASI_DCPDPTX_OK &&
              s0 == 3 && s1 == 3,
          "max_drive_settings_parse round trip");

    /* SET_TILED_DISPLAY_HINTS: m1n1 always answers retcode=1, "not supported"
     * (dptx_port_ep.c:422). */
    uint8_t tiled[4];
    check(asi_dcpdptx_apcall_tiled_reply_pack(ASI_DCPDPTX_TILED_RETCODE_UNSUPPORTED, tiled) == 4,
          "tiled_reply_pack returns 4");
    uint8_t want_tiled[4] = {1, 0, 0, 0};
    check_bytes(tiled, want_tiled, 4, "tiled_reply_pack bytes");
}

/* ---- SS3: 68-byte apcall header + reply framing ---- */

static void test_apcall_hdr(void)
{
    uint8_t out[ASI_DCPDPTX_APCALL_HDR_SIZE];

    check(asi_dcpdptx_apcall_hdr_pack(0xAAAAAAAAu, 0xBBBBBBBBu, 7u, 32u, 0xDEADBEEFu, out) == 68,
          "apcall_hdr_pack returns 68");

    uint32_t unk0 = 0, unk1 = 0, type = 0, len = 0, magic = 0;
    check(asi_dcpdptx_apcall_hdr_parse(out, &unk0, &unk1, &type, &len, &magic) == ASI_DCPDPTX_OK,
          "apcall_hdr_parse ok");
    check(unk0 == 0xAAAAAAAAu && unk1 == 0xBBBBBBBBu && type == 7 && len == 32 &&
              magic == 0xDEADBEEFu,
          "apcall_hdr_parse round trip");

    check(asi_dcpdptx_apcall_hdr_parse(NULL, &unk0, &unk1, &type, &len, &magic) ==
              ASI_DCPDPTX_ERR_ARGUMENT,
          "apcall_hdr_parse null in");

    /* GET_MAX_LINK_RATE (idx 7), 32-byte reply body -> payload_len 100. */
    uint8_t reply_body[32];
    asi_dcpdptx_apcall_link_rate_pack(0, ASI_DCPDPTX_LINK_RATE_HBR3, reply_body);

    uint8_t payload[200];
    size_t payload_len = 0;
    check(asi_dcpdptx_apcall_reply_payload_pack(out, reply_body, sizeof(reply_body), payload,
                                                   sizeof(payload), &payload_len) == ASI_DCPDPTX_OK,
          "reply_payload_pack ok");
    check(payload_len == 68 + 32, "reply_payload_pack payload_len == hdr+body");
    check_bytes(payload, out, 68, "reply_payload_pack echoes call header verbatim (afk.c:463)");
    check_bytes(payload + 68, reply_body, 32, "reply_payload_pack appends reply body");

    check(asi_dcpdptx_apcall_reply_payload_pack(out, reply_body, sizeof(reply_body), payload, 99,
                                                   &payload_len) == ASI_DCPDPTX_ERR_RANGE,
          "reply_payload_pack rejects out_cap too small");
    check(asi_dcpdptx_apcall_reply_payload_pack(NULL, reply_body, 32, payload, sizeof(payload),
                                                   &payload_len) == ASI_DCPDPTX_ERR_ARGUMENT,
          "reply_payload_pack null call_hdr");

    /* A reply with no body at all is valid (e.g. NULL/0-len data for a
     * request_display-style zero-payload exchange). */
    size_t empty_len = 0xff;
    check(asi_dcpdptx_apcall_reply_payload_pack(out, NULL, 0, payload, sizeof(payload),
                                                   &empty_len) == ASI_DCPDPTX_OK,
          "reply_payload_pack accepts NULL body with len 0");
    check(empty_len == 68, "reply_payload_pack empty body payload_len == 68");
}

/* ---- SS3: NOTIFY_ACK envelope ---- */

static void test_notify_ack_pack(void)
{
    uint8_t payload[100];
    memset(payload, 0x5A, sizeof(payload));

    uint8_t out[200];
    size_t total_len = 0;
    check(asi_dcpdptx_notify_ack_pack(5, 7, payload, sizeof(payload), out, sizeof(out),
                                        &total_len) == ASI_DCPDPTX_OK,
          "notify_ack_pack ok");
    check(total_len == 40 + 100, "notify_ack_pack total_len == envelope + payload");

    /* epic_hdr (afk.c:50-56, 471-472): version=2, seq=5, pad=0, unk=0, timestamp=0. */
    check(out[0] == 2, "notify_ack epic_hdr.version");
    check(out[1] == 5 && out[2] == 0, "notify_ack epic_hdr.seq LE");
    check(out[3] == 0, "notify_ack epic_hdr.pad");
    uint8_t zero8[8] = {0};
    check_bytes(out + 4, zero8, 4, "notify_ack epic_hdr.unk zero");
    check_bytes(out + 8, zero8, 8, "notify_ack epic_hdr.timestamp zero");

    /* epic_sub_hdr at offset 16 (afk.c:58-68, 474-480): length=100, version=4,
     * category=CAT_REPLY(0x20), type=SUBTYPE_STD_SERVICE(0xc0), seq=7,
     * unk=0, flags=0x08, inline_len=96. */
    check(out[16] == 100 && out[17] == 0 && out[18] == 0 && out[19] == 0, "notify_ack sub.length LE");
    check(out[20] == 4, "notify_ack sub.version");
    check(out[21] == 0x20, "notify_ack sub.category CAT_REPLY");
    check(out[22] == 0xc0 && out[23] == 0, "notify_ack sub.type SUBTYPE_STD_SERVICE LE");
    check_bytes(out + 24, zero8, 8, "notify_ack sub.timestamp zero");
    check(out[32] == 7 && out[33] == 0, "notify_ack sub.seq echoes the notify's sub-seq");
    check(out[34] == 0, "notify_ack sub.unk");
    check(out[35] == 0x08, "notify_ack sub.flags (afk.c:479)");
    check(out[36] == 96 && out[37] == 0 && out[38] == 0 && out[39] == 0,
          "notify_ack sub.inline_len == payload_len - 4 (afk.c:480)");

    check_bytes(out + 40, payload, sizeof(payload), "notify_ack payload bytes appended after envelope");

    /* payload_len < 4 would underflow inline_len; rejected. */
    check(asi_dcpdptx_notify_ack_pack(0, 0, payload, 3, out, sizeof(out), &total_len) ==
              ASI_DCPDPTX_ERR_ARGUMENT,
          "notify_ack_pack rejects payload_len < 4");

    check(asi_dcpdptx_notify_ack_pack(0, 0, payload, sizeof(payload), out, 100, &total_len) ==
              ASI_DCPDPTX_ERR_RANGE,
          "notify_ack_pack rejects out_cap too small");
    check(asi_dcpdptx_notify_ack_pack(0, 0, payload, sizeof(payload), NULL, sizeof(out),
                                        &total_len) == ASI_DCPDPTX_ERR_ARGUMENT,
          "notify_ack_pack rejects null out");
}

/* ---- SS4: epic_service_call header pack/parse ---- */

static void test_svc_call_pack(void)
{
    /* common/dcp/README.md SS5.4 worked vector:
     * ntasi_epic_svc_call_pack(group=8, command=8, data_len=20+12) -> header
     * bytes 00 00 | 08 00 | 08 00 00 00 | 20 00 00 00 | 78 63 70 69 | 00*48.
     * Reproduced with no real payload bytes (data=NULL, data_len=0) and
     * pad=32, so the data_len *field* still comes out 0x20 (32). */
    uint8_t out[64];
    size_t total_len = 0;
    check(asi_dcpdptx_svc_call_pack(8, 8, NULL, 0, 32, out, sizeof(out), &total_len) ==
              ASI_DCPDPTX_OK,
          "svc_call_pack worked-vector call ok");
    check(total_len == 64, "svc_call_pack worked-vector total_len == header only");
    uint8_t want[64] = {0x00, 0x00, 0x08, 0x00, 0x08, 0x00, 0x00, 0x00,
                         0x20, 0x00, 0x00, 0x00, 0x78, 0x63, 0x70, 0x69};
    /* bytes 16..63 are the 48-byte pad, already zero in `want`. */
    check_bytes(out, want, 64, "svc_call_pack worked vector bytes (dptx_port_ep.c:70-78, set_hpd)");

    /* With real payload bytes: "connect" (group=0, command=11), an 8-byte
     * dcpdptx_connection_cmd, pad=24 -> data_len field 32, total_len 72. */
    uint8_t cmd[ASI_DCPDPTX_CONNECTION_CMD_SIZE];
    asi_dcpdptx_connection_cmd_pack(0, asi_dcpdptx_target(0, 1, 1, true), cmd);

    uint8_t out2[128];
    check(asi_dcpdptx_svc_call_pack(0, 11, cmd, sizeof(cmd), 24, out2, sizeof(out2), &total_len) ==
              ASI_DCPDPTX_OK,
          "svc_call_pack connect ok");
    check(total_len == 64 + 8, "svc_call_pack connect total_len");
    uint32_t data_len_field = get_u32le_test(out2 + 8);
    check(data_len_field == 32, "svc_call_pack connect data_len field == req_size+pad (8+24)");
    check_bytes(out2 + 64, cmd, 8, "svc_call_pack connect appends the connection_cmd bytes");

    /* Bounds / argument checks. */
    check(asi_dcpdptx_svc_call_pack(0, 11, cmd, sizeof(cmd), 24, out2, 71, &total_len) ==
              ASI_DCPDPTX_ERR_RANGE,
          "svc_call_pack rejects out_cap too small");
    check(asi_dcpdptx_svc_call_pack(0, 11, NULL, sizeof(cmd), 24, out2, sizeof(out2), &total_len) ==
              ASI_DCPDPTX_ERR_ARGUMENT,
          "svc_call_pack rejects null data with nonzero data_len");
    check(asi_dcpdptx_svc_call_pack(0, 11, cmd, sizeof(cmd), 24, NULL, sizeof(out2), &total_len) ==
              ASI_DCPDPTX_ERR_ARGUMENT,
          "svc_call_pack rejects null out");
}

static void test_svc_call_parse(void)
{
    uint8_t out[128];
    size_t total_len = 0;
    uint8_t cmd[ASI_DCPDPTX_CONNECTION_CMD_SIZE];
    asi_dcpdptx_connection_cmd_pack(ASI_DCPDPTX_CONNECTION_UNK_MARKER, 0x8150, cmd);
    asi_dcpdptx_svc_call_pack(0, 12, cmd, sizeof(cmd), 40, out, sizeof(out), &total_len);

    uint32_t data_len_field = 0;
    check(asi_dcpdptx_svc_call_parse(out, total_len, 0, 12, &data_len_field) == ASI_DCPDPTX_OK,
          "svc_call_parse validate ok");
    check(data_len_field == 48, "svc_call_parse validate data_len field == 8+40");

    check(asi_dcpdptx_svc_call_parse(out, total_len, 0, 99, &data_len_field) ==
              ASI_DCPDPTX_ERR_TYPE,
          "svc_call_parse rejects wrong command");
    check(asi_dcpdptx_svc_call_parse(out, total_len, 5, 12, &data_len_field) ==
              ASI_DCPDPTX_ERR_TYPE,
          "svc_call_parse rejects wrong group");

    uint8_t bad_magic[64];
    memcpy(bad_magic, out, 64);
    bad_magic[12] = 0x00; /* corrupt magic byte */
    check(asi_dcpdptx_svc_call_parse(bad_magic, 64, 0, 12, &data_len_field) ==
              ASI_DCPDPTX_ERR_TYPE,
          "svc_call_parse rejects bad magic");

    check(asi_dcpdptx_svc_call_parse(out, 63, 0, 12, &data_len_field) == ASI_DCPDPTX_ERR_RANGE,
          "svc_call_parse rejects buffer shorter than header");
    check(asi_dcpdptx_svc_call_parse(NULL, total_len, 0, 12, &data_len_field) ==
              ASI_DCPDPTX_ERR_ARGUMENT,
          "svc_call_parse rejects null in");
}

/* ---- SS4: buffer-length arithmetic + the five known methods ---- */

static void test_svc_call_buf_len(void)
{
    /* dptx_port_ep.c:102: bfr_len = max(data_len+data_pad, output_len+output_pad) + 64. */
    check(asi_dcpdptx_svc_call_buf_len(8, 40, 8, 40) == 112, "svc_call_buf_len validate == 112");
    check(asi_dcpdptx_svc_call_buf_len(8, 24, 8, 24) == 96, "svc_call_buf_len connect == 96");
    check(asi_dcpdptx_svc_call_buf_len(0, 16, 0, 16) == 80,
          "svc_call_buf_len request_display == 80");
    check(asi_dcpdptx_svc_call_buf_len(20, 12, 20, 12) == 96, "svc_call_buf_len set_hpd == 96");

    /* An asymmetric request/reply pair takes the max, not the sum. */
    check(asi_dcpdptx_svc_call_buf_len(8, 0, 100, 0) == 164, "svc_call_buf_len takes the max side");

    /* Cross-check every pinned method entry against this same arithmetic. */
    for (unsigned i = 0; i < ASI_DCPDPTX_SVC_CALL_METHOD_COUNT; i++) {
        const struct asi_dcpdptx_svc_call_method *m = &asi_dcpdptx_svc_call_methods[i];
        size_t got = asi_dcpdptx_svc_call_buf_len(m->req_size, m->req_pad, m->resp_size, m->resp_pad);
        check(got >= ASI_DCPDPTX_SVC_CALL_HDR_SIZE, "svc_call_buf_len at least the header size");
    }
}

static void test_svc_call_methods(void)
{
    const struct asi_dcpdptx_svc_call_method *m = NULL;

    check(asi_dcpdptx_svc_call_method_lookup("connect", &m) == ASI_DCPDPTX_OK, "lookup connect");
    check(m->group == 0 && m->command == 11, "connect (0,11) (dptx_port_ep.c:175)");

    check(asi_dcpdptx_svc_call_method_lookup("validate", &m) == ASI_DCPDPTX_OK, "lookup validate");
    check(m->group == 0 && m->command == 12, "validate (0,12) (dptx_port_ep.c:153)");

    check(asi_dcpdptx_svc_call_method_lookup("request_display", &m) == ASI_DCPDPTX_OK,
          "lookup request_display");
    check(m->group == 0 && m->command == 6, "request_display (0,6) (dptx_port_ep.c:189)");

    check(asi_dcpdptx_svc_call_method_lookup("release_display", &m) == ASI_DCPDPTX_OK,
          "lookup release_display");
    check(m->group == 0 && m->command == 7, "release_display (0,7) (dptx_port_ep.c:194)");

    check(asi_dcpdptx_svc_call_method_lookup("set_hpd", &m) == ASI_DCPDPTX_OK, "lookup set_hpd");
    check(m->group == 8 && m->command == 8, "set_hpd (8,8) (dptx_port_ep.c:207)");
    check(m->req_size == 20 && m->req_pad == 12, "set_hpd req size/pad -> data_len 32 (worked vector)");

    check(asi_dcpdptx_svc_call_method_lookup("nonexistent", &m) == ASI_DCPDPTX_ERR_NOT_FOUND,
          "lookup unknown method name");
    check(asi_dcpdptx_svc_call_method_lookup(NULL, &m) == ASI_DCPDPTX_ERR_ARGUMENT,
          "lookup null name");
}

/* ---- SS4: connection_cmd / hotplug_cmd ---- */

static void test_connection_cmd(void)
{
    uint8_t out[ASI_DCPDPTX_CONNECTION_CMD_SIZE];

    /* unk=0x100 (validate's request), target = the SS5.4 worked vector 0x8150. */
    check(asi_dcpdptx_connection_cmd_pack(ASI_DCPDPTX_CONNECTION_UNK_MARKER, 0x8150u, out) == 8,
          "connection_cmd_pack returns 8");
    uint8_t want[8] = {0x00, 0x01, 0x00, 0x00, 0x50, 0x81, 0x00, 0x00};
    check_bytes(out, want, 8, "connection_cmd_pack bytes: unk@0 LE, target@4 LE (dptx_port_ep.c:21-24)");

    uint32_t unk = 0xff, target = 0xff;
    check(asi_dcpdptx_connection_cmd_parse(out, &unk, &target) == ASI_DCPDPTX_OK,
          "connection_cmd_parse ok");
    check(unk == 0x100 && target == 0x8150, "connection_cmd_parse round trip");
    check(asi_dcpdptx_connection_cmd_parse(NULL, &unk, &target) == ASI_DCPDPTX_ERR_ARGUMENT,
          "connection_cmd_parse null in");

    /* connect's actual request: unk=0 (commented out in source,
     * dptx_port_ep.c:174) even though the reply is still expected to carry
     * unk=0x100 (dptx_port_ep.c:181) -- the asymmetry the header documents. */
    asi_dcpdptx_connection_cmd_pack(0, 0x8150u, out);
    check(asi_dcpdptx_connection_cmd_parse(out, &unk, &target) == ASI_DCPDPTX_OK &&
              unk == 0 && target == 0x8150,
          "connection_cmd_pack connect request has unk=0");
}

static void test_hotplug_cmd(void)
{
    uint8_t out[ASI_DCPDPTX_HOTPLUG_CMD_SIZE];

    check(asi_dcpdptx_hotplug_cmd_pack(true, out) == 20, "hotplug_cmd_pack returns 20");
    uint8_t zero16[16] = {0};
    check_bytes(out, zero16, 16, "hotplug_cmd_pack pad is zero");
    check(out[16] == 1 && out[17] == 0 && out[18] == 0 && out[19] == 0,
          "hotplug_cmd_pack hpd=true -> unk=1 (dptx_port_ep.c:204-205)");

    check(asi_dcpdptx_hotplug_cmd_pack(false, out) == 20, "hotplug_cmd_pack returns 20 (false)");
    check(out[16] == 0, "hotplug_cmd_pack hpd=false -> unk=0");

    uint32_t unk = 0xff;
    check(asi_dcpdptx_hotplug_cmd_parse(out, &unk) == ASI_DCPDPTX_OK && unk == 0,
          "hotplug_cmd_parse round trip false");
    asi_dcpdptx_hotplug_cmd_pack(true, out);
    check(asi_dcpdptx_hotplug_cmd_parse(out, &unk) == ASI_DCPDPTX_OK && unk == 1,
          "hotplug_cmd_parse round trip true");
    check(asi_dcpdptx_hotplug_cmd_parse(NULL, &unk) == ASI_DCPDPTX_ERR_ARGUMENT,
          "hotplug_cmd_parse null in");
}

/* ---- Full framing round trip: a DCP->AP GET_MAX_LINK_RATE call ---- */

static void test_full_round_trip(void)
{
    /* 1. DCP sends a std-service NOTIFY: 68-byte apcall header (type =
     * GET_MAX_LINK_RATE = 7, len = 32, arbitrary unk0/unk1/magic) followed by
     * 32 zeroed argument bytes (the real call carries no meaningful
     * arguments for this method -- dptxport_call_get_max_link_rate ignores
     * `data`, dptx_port_ep.c:231-244). */
    uint8_t call_hdr[ASI_DCPDPTX_APCALL_HDR_SIZE];
    asi_dcpdptx_apcall_hdr_pack(0x11111111u, 0x22222222u, ASI_DCPDPTX_APCALL_GET_MAX_LINK_RATE,
                                  32u, 0x33333333u, call_hdr);

    /* 2. AP dispatches on `type`. */
    const struct asi_dcpdptx_apcall_entry *entry = NULL;
    check(asi_dcpdptx_apcall_lookup(ASI_DCPDPTX_APCALL_GET_MAX_LINK_RATE, &entry) ==
              ASI_DCPDPTX_OK,
          "round trip: dispatch lookup ok");
    check(entry->kind == ASI_DCPDPTX_APCALL_KIND_TYPED, "round trip: GET_MAX_LINK_RATE is typed");

    /* 3. AP builds its typed reply body (m1n1's own answer: HBR3). */
    uint8_t reply_body[ASI_DCPDPTX_APCALL_LINK_RATE_SIZE];
    asi_dcpdptx_apcall_link_rate_pack(0, ASI_DCPDPTX_M1N1_MAX_LINK_RATE, reply_body);

    /* 4. Assemble the reply payload: echoed 68-byte header + reply body. */
    uint8_t payload[128];
    size_t payload_len = 0;
    check(asi_dcpdptx_apcall_reply_payload_pack(call_hdr, reply_body, sizeof(reply_body), payload,
                                                   sizeof(payload), &payload_len) == ASI_DCPDPTX_OK,
          "round trip: reply payload pack ok");
    check(payload_len == 100, "round trip: payload_len 68+32");

    /* 5. Wrap in the NOTIFY_ACK envelope (hdr_seq is the endpoint's own
     * counter; sub_seq echoes the incoming notify's sub-seq, here 0x2a
     * chosen arbitrarily to be distinct from every other constant in this
     * test). */
    uint8_t msg[256];
    size_t total_len = 0;
    check(asi_dcpdptx_notify_ack_pack(9, 0x2au, payload, payload_len, msg, sizeof(msg),
                                        &total_len) == ASI_DCPDPTX_OK,
          "round trip: notify_ack_pack ok");
    check(total_len == 40 + 100, "round trip: total_len 40+100");

    /* 6. Spot-check the fully assembled message: the echoed call header
     * lands at envelope offset 40 (unchanged from what DCP sent), and the
     * link_rate value lands at 40 + 68 + 16 = 124. */
    check_bytes(msg + 40, call_hdr, ASI_DCPDPTX_APCALL_HDR_SIZE,
                "round trip: echoed call header intact inside the final message");
    check(msg[40 + 68 + 16] == ASI_DCPDPTX_LINK_RATE_HBR3, "round trip: link_rate value in place");
    check(msg[32] == 0x2a && msg[33] == 0, "round trip: sub.seq == echoed sub_seq 0x2a");
}

int main(void)
{
    test_constants();
    test_target();
    test_apcall_table();
    test_typed_replies();
    test_apcall_hdr();
    test_notify_ack_pack();
    test_svc_call_pack();
    test_svc_call_parse();
    test_svc_call_buf_len();
    test_svc_call_methods();
    test_connection_cmd();
    test_hotplug_cmd();
    test_full_round_trip();

    printf("apple-dcp-dptx: dptx-port endpoint AP-call framing + dispatch codec contract passed\n");
    return 0;
}
