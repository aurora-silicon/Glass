/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../AppleDcpAvAudioCore.h"

struct os_writer {
    uint8_t buf[2048];
    size_t pos;
};

static void ow_u32(struct os_writer *w, uint32_t v)
{
    assert(w->pos + 4u <= sizeof(w->buf));
    w->buf[w->pos + 0u] = (uint8_t)(v & 0xffu);
    w->buf[w->pos + 1u] = (uint8_t)((v >> 8) & 0xffu);
    w->buf[w->pos + 2u] = (uint8_t)((v >> 16) & 0xffu);
    w->buf[w->pos + 3u] = (uint8_t)((v >> 24) & 0xffu);
    w->pos += 4u;
}

static void ow_u64(struct os_writer *w, uint64_t v)
{
    ow_u32(w, (uint32_t)(v & 0xffffffffu));
    ow_u32(w, (uint32_t)(v >> 32));
}

static void ow_align4(struct os_writer *w)
{
    while ((w->pos & 3u) != 0u)
        w->buf[w->pos++] = 0u;
}

static void ow_tag(struct os_writer *w, uint32_t type, uint32_t size)
{
    ow_align4(w);
    ow_u32(w, ((type & 0x1fu) << 24) | (size & 0x00ffffffu));
}

static void ow_str(struct os_writer *w, const char *s)
{
    size_t n = strlen(s);
    ow_tag(w, 9u, (uint32_t)n);
    assert(w->pos + n <= sizeof(w->buf));
    memcpy(w->buf + w->pos, s, n);
    w->pos += n;
}

static void ow_int(struct os_writer *w, int64_t v)
{
    ow_tag(w, 4u, 8u);
    ow_u64(w, (uint64_t)v);
}

static void ow_blob(struct os_writer *w, const uint8_t *data, size_t n)
{
    ow_tag(w, 10u, (uint32_t)n);
    assert(w->pos + n <= sizeof(w->buf));
    memcpy(w->buf + w->pos, data, n);
    w->pos += n;
}

static void test_names_and_cmds(void)
{
    assert(asi_dcp_av_name_is_audio("dcpav-audio-interface-epic"));
    assert(asi_dcp_av_name_is_audio("dcpav-audio-interface-ep"));
    assert(asi_dcp_av_name_is_audio("dispext0:dcpav-audio-interface-epic:0"));
    assert(asi_dcp_av_name_is_audio("dispext1:dcpav-audio-interface-ep"));
    assert(!asi_dcp_av_name_is_audio("dcpav-cec-interface-ep"));
    assert(!asi_dcp_av_name_is_audio("disp0-service"));

    assert(asi_dcp_av_name_is_cec("dcpav-cec-interface-ep"));
    assert(asi_dcp_av_name_is_cec("dispext0:dcpav-cec-interface-epic:0"));
    assert(!asi_dcp_av_name_is_cec("dcpav-audio-interface-epic"));

    assert(asi_dcp_av_v27_command(ASI_DCP_AV_OP_OPEN) == 4u);
    assert(asi_dcp_av_v27_command(ASI_DCP_AV_OP_CLOSE) == 5u);
    assert(asi_dcp_av_v27_command(ASI_DCP_AV_OP_PREPARE) == 6u);
    assert(asi_dcp_av_v27_command(ASI_DCP_AV_OP_START) == 7u);
    assert(asi_dcp_av_v27_command(ASI_DCP_AV_OP_STOP) == 10u);
    assert(asi_dcp_av_v27_command(ASI_DCP_AV_OP_UNPREPARE) == 11u);
}

static void test_open_close_link_replies(void)
{
    uint8_t open_rep[ASI_DCP_AV_OPEN_SIZE];
    uint8_t close_rep[ASI_DCP_AV_CLOSE_SIZE];
    uint8_t link_rep[ASI_DCP_AV_LINK_BODY_SIZE];
    uint8_t link_req[ASI_DCP_AV_LINK_BODY_SIZE];
    uint8_t cookie[ASI_DCP_AV_COOKIE_SIZE_V27];
    uint32_t fw_st = 99u;

    memset(open_rep, 0, sizeof(open_rep));
    assert(asi_dcp_av_check_open_reply(open_rep, sizeof(open_rep)) == ASI_DCP_AV_ERR_FIRMWARE);
    open_rep[16] = 1u;
    assert(asi_dcp_av_check_open_reply(open_rep, sizeof(open_rep)) == ASI_DCP_AV_OK);
    open_rep[0] = 1u; /* nonzero status */
    assert(asi_dcp_av_check_open_reply(open_rep, sizeof(open_rep)) == ASI_DCP_AV_ERR_FIRMWARE);

    memset(close_rep, 0, sizeof(close_rep));
    assert(asi_dcp_av_check_close_reply(close_rep, sizeof(close_rep)) == ASI_DCP_AV_OK);
    close_rep[0] = 0x10u;
    assert(asi_dcp_av_check_close_reply(close_rep, sizeof(close_rep)) == ASI_DCP_AV_ERR_FIRMWARE);

    memset(cookie, 0x5Au, sizeof(cookie));
    assert(asi_dcp_av_pack_link_body(cookie, sizeof(cookie), link_req) == ASI_DCP_AV_OK);
    assert(memcmp(link_req, cookie, sizeof(cookie)) == 0);
    assert(link_req[32] == 0u && link_req[63] == 0u);

    memset(link_rep, 0, sizeof(link_rep));
    assert(asi_dcp_av_check_link_reply(link_rep, sizeof(link_rep), &fw_st) == ASI_DCP_AV_OK);
    assert(fw_st == 0u);
    link_rep[48] = 0x05u;
    assert(asi_dcp_av_check_link_reply(link_rep, sizeof(link_rep), &fw_st) == ASI_DCP_AV_ERR_FIRMWARE);
    assert(fw_st == 5u);
}

static void test_osobj_and_elements_parser(void)
{
    struct os_writer w;
    uint8_t cookie48[32], cookie44[32], picked[32];
    uint8_t osobj_req[ASI_DCP_AV_OSOBJ_HDR_SIZE];
    uint8_t osobj_rep[ASI_DCP_AV_OSOBJ_HDR_SIZE + 2048u];
    const uint8_t *payload = NULL;
    size_t payload_len = 0u;
    struct asi_dcp_av_element_table tbl;
    struct asi_dcp_av_sink_caps caps;
    uint8_t picked_len = 0u;
    size_t i;

    for (i = 0u; i < 32u; ++i) {
        cookie48[i] = (uint8_t)(0xA0u + i);
        cookie44[i] = (uint8_t)(0x40u + i);
    }

    memset(&w, 0, sizeof(w));
    ow_u32(&w, 0x000000d3u); /* Apple OSSerialize magic */
    ow_tag(&w, 2u, 2u);      /* top-level Array of 2 elements */

    /* Element 0: 48 kHz, 24-bit, 2ch + 6ch, unknown nested dict, 32B cookie */
    ow_tag(&w, 1u, 5u);
    ow_str(&w, "StreamSampleRate"); ow_int(&w, 48000);
    ow_str(&w, "SampleSize");       ow_int(&w, 24);
    ow_str(&w, "IgnoredKey");       ow_tag(&w, 11u, 1u); /* bool true */
    ow_str(&w, "AudioChannelLayoutElements");
    ow_tag(&w, 2u, 2u);
    ow_tag(&w, 1u, 1u); ow_str(&w, "ActiveChannelCount"); ow_int(&w, 2);
    ow_tag(&w, 1u, 2u); ow_str(&w, "ActiveChannelCount"); ow_int(&w, 6);
                        ow_str(&w, "ChannelLayout"); ow_tag(&w, 2u, 1u); ow_str(&w, "Front Left");
    ow_str(&w, "ElementData"); ow_blob(&w, cookie48, sizeof(cookie48));

    /* Element 1: 44.1 kHz, 16-bit, 2ch, 32B cookie */
    ow_tag(&w, 1u, 4u);
    ow_str(&w, "StreamSampleRate"); ow_int(&w, 44100);
    ow_str(&w, "SampleSize");       ow_int(&w, 16);
    ow_str(&w, "AudioChannelLayoutElements");
    ow_tag(&w, 2u, 1u);
    ow_tag(&w, 1u, 1u); ow_str(&w, "ActiveChannelCount"); ow_int(&w, 2);
    ow_str(&w, "ElementData"); ow_blob(&w, cookie44, sizeof(cookie44));

    assert(asi_dcp_av_pack_osobj_req(12000u, osobj_req) == ASI_DCP_AV_OK);
    memset(osobj_rep, 0, sizeof(osobj_rep));
    osobj_rep[32] = (uint8_t)(w.pos & 0xffu);
    osobj_rep[33] = (uint8_t)((w.pos >> 8) & 0xffu);
    memcpy(osobj_rep + ASI_DCP_AV_OSOBJ_HDR_SIZE, w.buf, w.pos);

    assert(asi_dcp_av_parse_osobj_reply(osobj_rep, ASI_DCP_AV_OSOBJ_HDR_SIZE + w.pos,
                                        &payload, &payload_len) == ASI_DCP_AV_OK);
    assert(payload_len == w.pos);

    assert(asi_dcp_av_parse_elements_blob(payload, payload_len, &tbl, &caps) == ASI_DCP_AV_OK);
    assert(tbl.count == 2u);
    assert(caps.present);
    assert(caps.max_channels == 6u);
    assert((caps.rate_mask & (ASI_DCP_AV_RATE_48000 | ASI_DCP_AV_RATE_44100)) ==
           (ASI_DCP_AV_RATE_48000 | ASI_DCP_AV_RATE_44100));
    assert((caps.bitdepth_mask & (ASI_DCP_AV_BITS_16 | ASI_DCP_AV_BITS_24)) ==
           (ASI_DCP_AV_BITS_16 | ASI_DCP_AV_BITS_24));

    assert(asi_dcp_av_select_cookie(&tbl, 48000u, 24u, 2u, picked, &picked_len) == ASI_DCP_AV_OK);
    assert(picked_len == 32u && memcmp(picked, cookie48, 32u) == 0);

    assert(asi_dcp_av_select_cookie(&tbl, 48000u, 24u, 6u, picked, &picked_len) == ASI_DCP_AV_OK);
    assert(picked_len == 32u && memcmp(picked, cookie48, 32u) == 0);

    assert(asi_dcp_av_select_cookie(&tbl, 44100u, 16u, 2u, picked, &picked_len) == ASI_DCP_AV_OK);
    assert(picked_len == 32u && memcmp(picked, cookie44, 32u) == 0);

    /* Fallback depth match (48 kHz 16-bit -> 48 kHz 24-bit element) */
    assert(asi_dcp_av_select_cookie(&tbl, 48000u, 16u, 2u, picked, &picked_len) == ASI_DCP_AV_OK);
    assert(memcmp(picked, cookie48, 32u) == 0);

    /* Unsupported rate */
    assert(asi_dcp_av_select_cookie(&tbl, 192000u, 24u, 2u, picked, &picked_len) ==
           ASI_DCP_AV_ERR_NOT_FOUND);

    /* Truncated blob must fail cleanly */
    assert(asi_dcp_av_parse_elements_blob(payload, 12u, &tbl, &caps) != ASI_DCP_AV_OK);
}

static void test_terminate_report(void)
{
    uint8_t rep[64];
    memset(rep, 0, sizeof(rep));
    rep[0] = 2u; /* group 2 */
    rep[12] = 'l'; rep[13] = 'l'; rep[14] = 'a'; rep[15] = 'c'; /* 'call' LE */
    rep[16] = 1u; /* command 1 = Terminate */
    assert(asi_dcp_av_is_terminate_report(rep, sizeof(rep)));

    rep[16] = 2u;
    assert(!asi_dcp_av_is_terminate_report(rep, sizeof(rep)));
}

int main(void)
{
    test_names_and_cmds();
    test_open_close_link_replies();
    test_osobj_and_elements_parser();
    test_terminate_report();
    printf("AppleDcpAvAudioCoreTests: ALL PASSED\n");
    return 0;
}
