/* SPDX-License-Identifier: MIT */
/*
 * Host tests for the IOMFB AP-client core: the version-gated method-tag
 * table, the boot-callback-storm handlers (replies byte-checked against the
 * m1n1 ipc.py V13_5 layouts and Asahi's cb_handlers behaviour), the nested
 * D120 boot chain, the A401..A411 open chain, and the fail-safe paths.
 */
#include "../AppleDcpIomfbCore.h"
#include "../AppleDcpV13Color.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-dcp-iomfb: FAIL: %s\n", what);
        exit(1);
    }
}

/* ---- Fake platform ---- */

#define FAKE_MAX_CALLS 64u

struct fake_call {
    char tag[5];
    uint32_t in_len;
    uint32_t out_len;
    uint8_t input[64];
};

struct fake {
    struct asi_dcp_iomfb_client *client;
    struct fake_call calls[FAKE_MAX_CALLS];
    unsigned int call_count;
    /* Scripted behaviour */
    const char *fail_tag;      /* transport-fail this call */
    int storm_on_a401;         /* replay a callback storm inside A401 */
    int storm_boot1_only;      /* replay only D120 inside A401 */
    /* Ops accounting */
    unsigned int alloc_count;
    unsigned int release_count;
    unsigned int chunk_allocs;
    unsigned int chunk_frees;
    uint64_t next_dva;
    uint64_t wall_ms;
    int fail_alloc;
    /* Piodma ops accounting (the D201/D202 accept-path table). */
    unsigned int piodma_maps;
    unsigned int piodma_unmaps;
    uint64_t piodma_last_dva;
    int fail_piodma;
    /* Breadcrumb log: (chain << 8) | step, in emission order. */
    uint32_t notes[FAKE_MAX_CALLS];
    unsigned int note_count;
};

static int fake_dispatch_cb(struct fake *f, const char *tag,
                            const uint8_t *input, uint32_t in_len,
                            uint8_t *output, uint32_t out_len);

static int fake_call(void *opaque, const char tag[4], const void *input,
                     uint32_t input_len, uint32_t output_len, uint8_t *output,
                     size_t output_capacity)
{
    struct fake *f = opaque;
    struct fake_call *rec;

    check(output_capacity >= output_len, "call output capacity");
    check(f->call_count < FAKE_MAX_CALLS, "call log capacity");
    rec = &f->calls[f->call_count++];
    memcpy(rec->tag, tag, 4);
    rec->tag[4] = '\0';
    rec->in_len = input_len;
    rec->out_len = output_len;
    if (input_len != 0 && input_len <= sizeof(rec->input))
        memcpy(rec->input, input, input_len);
    if (f->fail_tag != NULL && memcmp(tag, f->fail_tag, 4) == 0)
        return -1;
    if (output_len != 0)
        memset(output, 0, output_len);
    if (memcmp(tag, "A412", 4) == 0 && output_len >= 4u) {
        output[0] = 0x78u;
        output[1] = 0x56u;
        output[2] = 0x34u;
        output[3] = 0x12u;
    }
    if (memcmp(tag, "A401", 4) == 0 && (f->storm_on_a401 || f->storm_boot1_only)) {
        /* The storm arrives while A401 is outstanding, exactly as the real
         * runtime delivers it reentrantly from the call's wait loop. */
        uint8_t out4[4];
        uint8_t out_rtbw[0x3c];
        uint8_t out_membw[20];
        uint8_t in_membw[28];
        uint8_t out_time[8];

        if (f->storm_on_a401) {
            memset(out4, 0, sizeof(out4));
            check(fake_dispatch_cb(f, "D108", NULL, 0, out4, 4) ==
                      ASI_DCP_IOMFB_OK,
                  "storm D108 handled");
            check(out4[0] == 1 && out4[1] == 0 && out4[2] == 0 && out4[3] == 0,
                  "D108 create_provider_service replies true");

            memset(out_rtbw, 0, sizeof(out_rtbw));
            memset(out4, 0, sizeof(out4));
            check(fake_dispatch_cb(f, "D003", out4, 4, out_rtbw,
                                   sizeof(out_rtbw)) == ASI_DCP_IOMFB_OK,
                  "storm D3 handled");

            memset(in_membw, 0, sizeof(in_membw));
            in_membw[0] = 0x11; /* unk1 = 0x11 */
            in_membw[8] = 0x22; /* unk2 = 0x22 */
            memset(out_membw, 0, sizeof(out_membw));
            check(fake_dispatch_cb(f, "D129", in_membw, sizeof(in_membw),
                                   out_membw, sizeof(out_membw)) ==
                      ASI_DCP_IOMFB_OK,
                  "storm D129 handled");
            check(out_membw[0] == 0x11 && out_membw[8] == 0x22 &&
                      out_membw[16] == 1,
                  "D129 echoes unk1/unk2 and returns 1");

            memset(out_time, 0, sizeof(out_time));
            check(fake_dispatch_cb(f, "D209", NULL, 0, out_time,
                                   sizeof(out_time)) == ASI_DCP_IOMFB_OK,
                  "storm D209 handled");

            memset(out4, 0, sizeof(out4));
            check(fake_dispatch_cb(f, "D206", NULL, 0, out4, 4) ==
                      ASI_DCP_IOMFB_OK,
                  "storm D206 handled");
            check(out4[0] == 1, "D206 match_pmu_service_2 replies true");
        }

        memset(out4, 0, sizeof(out4));
        /* D120 boot_1 nests the whole A373..A463 chain before its ack. */
        if (fake_dispatch_cb(f, "D120", NULL, 0, out4, 4) ==
            ASI_DCP_IOMFB_OK) {
            check(out4[0] == 1, "boot_1 replies true after the chain");
        }
    }
    if (memcmp(tag, "A411", 4) == 0 && output_len >= 1)
        output[0] = 1; /* is_main_display: internal panel */
    return 0;
}

static int fake_dispatch_cb(struct fake *f, const char *tag,
                            const uint8_t *input, uint32_t in_len,
                            uint8_t *output, uint32_t out_len)
{
    /* The runtime hands the handler the DECODED, natural-order tag
     * (asi_dcpep_cb_plan.tag via asi_dcpep_tag_decode): "D120" with
     * tag[0]=='D', exactly what a caller writes here. */
    return asi_dcp_iomfb_client_callback(f->client, tag, input, in_len,
                                         output, out_len);
}

static int fake_alloc_map(void *opaque, uint64_t size, uint64_t *dva,
                          void **cookie)
{
    struct fake *f = opaque;

    (void)size;
    if (f->fail_alloc)
        return -1;
    f->alloc_count++;
    *dva = f->next_dva;
    f->next_dva += 0x100000u;
    *cookie = f;
    return 0;
}

static int fake_map_physical(void *opaque, uint64_t physical, uint64_t size,
                             uint64_t *dva, void **cookie)
{
    struct fake *f = opaque;

    (void)size;
    f->alloc_count++;
    *dva = physical | UINT64_C(0x8000000000);
    *cookie = f;
    return 0;
}

static void fake_release_mapping(void *opaque, void *cookie)
{
    struct fake *f = opaque;

    (void)cookie;
    f->release_count++;
}

static uint64_t fake_wall_clock_ms(void *opaque)
{
    struct fake *f = opaque;

    return f->wall_ms;
}

static int fake_chunk_alloc(void *opaque, size_t size, void **buffer)
{
    struct fake *f = opaque;

    f->chunk_allocs++;
    *buffer = malloc(size);
    return *buffer != NULL ? 0 : -1;
}

static void fake_chunk_free(void *opaque, void *buffer)
{
    struct fake *f = opaque;

    f->chunk_frees++;
    free(buffer);
}

static void fake_note(void *opaque, uint32_t chain, uint32_t step)
{
    struct fake *f = opaque;

    check(f->note_count < FAKE_MAX_CALLS, "note log capacity");
    f->notes[f->note_count++] = (chain << 8) | step;
}

#define NOTE_OPEN(step) ((ASI_DCP_IOMFB_NOTE_OPEN << 8) | (step))
#define NOTE_BOOT1(step) ((ASI_DCP_IOMFB_NOTE_BOOT1 << 8) | (step))

static const struct asi_dcp_iomfb_ops g_ops = {
    fake_call,
    fake_alloc_map,
    fake_map_physical,
    fake_release_mapping,
    NULL, /* map_piodma: reject path under test */
    NULL,
    fake_wall_clock_ms,
    fake_chunk_alloc,
    fake_chunk_free,
    fake_note,
};

/* The accept-path piodma ops, mirroring the platform contract: map echoes
 * the memdesc's own DVA (Asahi maps at memdesc->dva and replies with it,
 * iomfb_template.c:263-301). */
static int fake_map_piodma(void *opaque, void *cookie, uint64_t dva,
                           uint64_t *piodma_dva)
{
    struct fake *f = opaque;

    (void)cookie;
    if (f->fail_piodma)
        return -1;
    f->piodma_maps++;
    f->piodma_last_dva = dva;
    *piodma_dva = dva;
    return 0;
}

static void fake_unmap_piodma(void *opaque, void *cookie)
{
    struct fake *f = opaque;

    (void)cookie;
    f->piodma_unmaps++;
}

static const struct asi_dcp_iomfb_ops g_ops_piodma = {
    fake_call,
    fake_alloc_map,
    fake_map_physical,
    fake_release_mapping,
    fake_map_piodma,
    fake_unmap_piodma,
    fake_wall_clock_ms,
    fake_chunk_alloc,
    fake_chunk_free,
    fake_note,
};

/* J414s/t6020 register inventory (t602x-die0.dtsi:615-627). */
static const struct asi_dcp_iomfb_reg g_regs[5] = {
    {UINT64_C(0x388000000), UINT64_C(0x61c000)},
    {UINT64_C(0x389320000), UINT64_C(0x4000)},
    {UINT64_C(0x389344000), UINT64_C(0x4000)},
    {UINT64_C(0x389800000), UINT64_C(0x800000)},
    {UINT64_C(0x28e3d0000), UINT64_C(0x4000)},
};

static void fixture(struct fake *f, struct asi_dcp_iomfb_client *client)
{
    memset(f, 0, sizeof(*f));
    f->client = client;
    f->next_dva = UINT64_C(0x10010000);
    f->wall_ms = UINT64_C(1723600000123);
    check(asi_dcp_iomfb_client_init(client, ASI_DCP_IOMFB_FW_V13_5, &g_ops, f,
                                    g_regs, 5u, 4u, 0x1208u, true) ==
              ASI_DCP_IOMFB_OK,
          "client init");
}

/* Build the runtime-order tag for the client ("D451" -> handler sees
 * tag[3]=='D').  The dcpep plan hands the tag in dcpep decode order where
 * asi_dcpep_tag_decode yields e.g. {'4','5','1','D'} for wire "D451". */
static void cb(struct fake *f, const char *name, const uint8_t *in,
               uint32_t in_len, uint8_t *out, uint32_t out_len, int expect)
{
    check(fake_dispatch_cb(f, name, in, in_len, out, out_len) == expect,
          name);
}

/* ---- Tag table ---- */

static void test_version_gate(void)
{
    static const struct {
        enum asi_dcp_iomfb_method method;
        const char *v13_5;
        const char *v12_3;
    } rows[] = {
        {ASI_DCP_IOMFB_LATE_INIT_SIGNAL, "A000", "A000"},
        {ASI_DCP_IOMFB_SETUP_VIDEO_LIMITS, "A029", "A029"},
        {ASI_DCP_IOMFB_UPDATE_NOTIFY_CLIENTS, "A034", "A034"},
        {ASI_DCP_IOMFB_PMU_SERVICE_MATCHED, "A131", "A131"},
        {ASI_DCP_IOMFB_BACKLIGHT_SERVICE_MATCHED, "A132", "A132"},
        {ASI_DCP_IOMFB_SET_CREATE_DFB, "A373", "A357"},
        {ASI_DCP_IOMFB_VI_SET_TEMPERATURE_HINT, "A374", "A358"},
        {ASI_DCP_IOMFB_START_SIGNAL, "A401", "A401"},
        {ASI_DCP_IOMFB_IS_MAIN_DISPLAY, "A411", "A411"},
        {ASI_DCP_IOMFB_SET_DIGITAL_OUT_MODE, "A412", "A412"},
        {ASI_DCP_IOMFB_GET_COLOR_REMAP_MODE, "A426", "A426"},
        {ASI_DCP_IOMFB_CREATE_DEFAULT_FB, "A445", "A443"},
        {ASI_DCP_IOMFB_VIDEO_POWER_SAVINGS, "A449", "A447"},
        {ASI_DCP_IOMFB_FIRST_CLIENT_OPEN, "A456", "A454"},
        {ASI_DCP_IOMFB_LAST_CLIENT_CLOSE, "A457", "A455"},
        {ASI_DCP_IOMFB_SET_DISPLAY_REFRESH_PROPERTIES, "A463", "A460"},
        {ASI_DCP_IOMFB_FLUSH_SUPPORTS_POWER, "A466", "A463"},
        {ASI_DCP_IOMFB_ABORT_SWAPS, "A467", "A464"},
        {ASI_DCP_IOMFB_SET_POWER_STATE, "A472", "A468"},
        {ASI_DCP_IOMFB_IS_KEEP_ON_SCREEN, "A473", "A469"},
    };
    char tag[4];
    size_t i;

    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        check(asi_dcp_iomfb_call_tag(ASI_DCP_IOMFB_FW_V13_5, rows[i].method,
                                     tag) == ASI_DCP_IOMFB_OK &&
                  memcmp(tag, rows[i].v13_5, 4) == 0,
              "V13_5 method tag (ipc.py:793-831 else-branch)");
        check(asi_dcp_iomfb_call_tag(ASI_DCP_IOMFB_FW_V12_3, rows[i].method,
                                     tag) == ASI_DCP_IOMFB_OK &&
                  memcmp(tag, rows[i].v12_3, 4) == 0,
              "V12_3 method tag (ipc.py:793-808 if-branch)");
    }
    /* The dangerous renumbering pairs named in the task must actually differ
     * between the versions -- this is the whole point of the gate. */
    check(asi_dcp_iomfb_call_tag(ASI_DCP_IOMFB_FW_V13_5,
                                 ASI_DCP_IOMFB_FIRST_CLIENT_OPEN, tag) ==
                  ASI_DCP_IOMFB_OK &&
              memcmp(tag, "A456", 4) == 0,
          "first_client_open is A456 on V13_5, never A454");
    check(asi_dcp_iomfb_late_init_takes_arg(ASI_DCP_IOMFB_FW_V13_5) &&
              !asi_dcp_iomfb_late_init_takes_arg(ASI_DCP_IOMFB_FW_V12_3),
          "late_init_signal bool argument is V13_5-only (ipc.py:588-592)");
    check(asi_dcp_iomfb_call_tag(ASI_DCP_IOMFB_FW_V13_5,
                                 ASI_DCP_IOMFB_METHOD_COUNT, tag) ==
              ASI_DCP_IOMFB_ERR_ARGUMENT,
          "unknown method rejected");
}

static void test_init_refuses_wrong_firmware(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;

    memset(&f, 0, sizeof(f));
    check(asi_dcp_iomfb_client_init(&client, ASI_DCP_IOMFB_FW_V12_3, &g_ops,
                                    &f, g_regs, 5u, 4u, 0x1208u, true) ==
              ASI_DCP_IOMFB_ERR_ARGUMENT,
          "V12_3 client refused: the callback table is V13_5-numbered");
}

static void test_set_digital_out_mode(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;
    uint8_t request[8];
    uint32_t result = 0u;

    check(asi_dcp_iomfb_pack_set_digital_out_mode(
              UINT32_C(0x11223344), UINT32_C(0xa1b2c3d4), request) ==
              ASI_DCP_IOMFB_OK,
          "A412 request packs");
    check(request[0] == 0x44u && request[1] == 0x33u &&
              request[2] == 0x22u && request[3] == 0x11u &&
              request[4] == 0xd4u && request[5] == 0xc3u &&
              request[6] == 0xb2u && request[7] == 0xa1u,
          "A412 request is color ID then timing ID, both little endian");

    fixture(&f, &client);
    check(asi_dcp_iomfb_client_set_digital_out_mode(
              &client, UINT32_C(0x11223344), UINT32_C(0xa1b2c3d4),
              &result) == ASI_DCP_IOMFB_OK,
          "A412 client call succeeds");
    check(result == UINT32_C(0x12345678),
          "A412 client returns firmware's u32 result");
    check(f.call_count == 1u && memcmp(f.calls[0].tag, "A412", 4) == 0 &&
              f.calls[0].in_len == 8u && f.calls[0].out_len == 4u &&
              memcmp(f.calls[0].input, request, sizeof(request)) == 0,
          "A412 helper dispatches the packed request through ops.call");
}

static void test_set_power_state(void)
{
    static const uint8_t on_request[12] = {1u};
    static const uint8_t off_request[12] = {0u};
    struct asi_dcp_iomfb_client client;
    struct fake f;
    uint32_t result = UINT32_MAX;

    fixture(&f, &client);
    check(asi_dcp_iomfb_client_set_power_state(&client, false, &result) ==
              ASI_DCP_IOMFB_OK &&
              asi_dcp_iomfb_client_set_power_state(&client, true, &result) ==
              ASI_DCP_IOMFB_OK,
          "A472 client calls succeed");
    check(f.call_count == 2u && memcmp(f.calls[0].tag, "A472", 4) == 0 &&
              f.calls[0].in_len == 12u && f.calls[0].out_len == 8u &&
              memcmp(f.calls[0].input, off_request, 12) == 0 &&
              memcmp(f.calls[1].input, on_request, 12) == 0,
          "A472 packs the state as a u64 with zero trailing flags");
}

/* ---- Storm replies ---- */

static void test_constant_replies(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;
    uint8_t out[8];
    static const char *true_cbs[] = {"D000", "D001", "D108", "D109", "D110",
                                     "D111", "D112", "D113", "D552", "D561",
                                     "D563", "D565", "D567", "D413", "D414",
                                     "D415", "D582"};
    static const char *void_or_zero_cbs[] = {
        "D002", "D102", "D103", "D104", "D107", "D121", "D122", "D101",
        "D115", "D577", "D584", "D588", "D594", "D596", "D597", "D598",
        "D574", "D208", "D300", "D404", "D406", "D591", "D593"};
    size_t i;

    fixture(&f, &client);
    for (i = 0; i < sizeof(true_cbs) / sizeof(true_cbs[0]); i++) {
        memset(out, 0, sizeof(out));
        cb(&f, true_cbs[i], NULL, 0, out, 4, ASI_DCP_IOMFB_OK);
        check(out[0] == 1 && out[1] == 0,
              "boolean-true reply is a single 1 byte (Asahi trampoline_true)");
    }
    for (i = 0; i < sizeof(void_or_zero_cbs) / sizeof(void_or_zero_cbs[0]);
         i++) {
        memset(out, 0, sizeof(out));
        cb(&f, void_or_zero_cbs[i], NULL, 0, out, 4, ASI_DCP_IOMFB_OK);
        check(out[0] == 0, "void/false/zero reply leaves the region zeroed");
    }
    /* D114 get_tiling_state: value 0, ret 1 at offset 4
     * (Asahi iomfb_template.c dcpep_cb_get_tiling_state). */
    {
        uint8_t zin[16];

        memset(zin, 0, sizeof(zin));
        memset(out, 0, sizeof(out));
        cb(&f, "D114", zin, 16, out, 8, ASI_DCP_IOMFB_OK);
    }
    check(out[0] == 0 && out[4] == 1, "D114 tiling {value=0, ret=1}");
    check(client.callbacks_unknown == 0, "no storm reply was unknown");
}

static void test_rt_bandwidth_reply(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;
    uint8_t out[0x3c];
    uint64_t scratch;
    size_t i;

    fixture(&f, &client);
    memset(out, 0xAA, sizeof(out));
    /* in: config_null + pad = 4 bytes; out: rt_bw_config_t = 0x3c
     * (ipc.py:398-405; Asahi struct dcp_rt_bandwidth iomfb.h:121-128).  The
     * runtime pre-zeroes the reply region; emulate that. */
    {
        uint8_t zin[4] = {0, 0, 0, 0};

        memset(out, 0, sizeof(out));
        cb(&f, "D003", zin, 4, out, sizeof(out), ASI_DCP_IOMFB_OK);
    }
    scratch = 0;
    for (i = 0; i < 8; i++)
        scratch |= (uint64_t)out[8 + i] << (8 * i);
    check(scratch == UINT64_C(0x28e3d1208),
          "reg_scratch = pmgr_dcp + 0x1208 (t602x-die0.dtsi:627)");
    for (i = 16; i < sizeof(out); i++)
        check(out[i] == 0, "no doorbell on t602x: rest of D3 reply is zero");
}

static void test_memdesc_lifecycle(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;
    uint8_t in[24];
    uint8_t out[28];
    uint32_t id;
    uint64_t dva;
    size_t i;

    fixture(&f, &client);

    /* D451 allocate_buffer: unk0@0, size u64@4 (ipc.py:889). */
    memset(in, 0, sizeof(in));
    in[4] = 0x00;
    in[5] = 0x50; /* size = 0x5000 */
    memset(out, 0, sizeof(out));
    cb(&f, "D451", in, 20, out, 28, ASI_DCP_IOMFB_OK);
    dva = 0;
    for (i = 0; i < 8; i++)
        dva |= (uint64_t)out[8 + i] << (8 * i);
    check(dva == UINT64_C(0x10010000), "D451 returns the mapped dva at +8");
    check(out[16] == 0x00 && out[17] == 0x50,
          "D451 dva_size = align_up(size, 4096) at +16 "
          "(Asahi iomfb_template.c:350)");
    id = (uint32_t)out[24];
    /* THE ID-0 REGRESSION PIN.  mem_desc_id 0 is the wire's failure
     * sentinel (Asahi's overflow reject replies id 0, iomfb_template.c:
     * 350-356, and its bind reserves bit 0, dcp.c:1071-1073; m1n1's first
     * mapid is 1).  Handing out id 0 for the boot's first allocation made
     * DCP read success as failure and silently abandon late_init (J414s
     * 0.1.331/332: 178 callbacks ending on D451, then silence). */
    check(id == 1, "first allocation id is 1, never the id-0 sentinel");
    check(f.alloc_count == 1 && client.memdesc_active == 1,
          "allocation accounted");

    /* D454 release_mem_desc: u32 id, reply u8 1 (Asahi 13.3 slot 454 =
     * release_mem_desc; m1n1 disagrees and calls 454 "prepare" -- Asahi is
     * followed, see core). */
    memset(in, 0, sizeof(in));
    in[0] = (uint8_t)id;
    memset(out, 0, sizeof(out));
    cb(&f, "D454", in, 4, out, 4, ASI_DCP_IOMFB_OK);
    check(out[0] == 1 && f.release_count == 1 && client.memdesc_active == 0,
          "D454 releases and replies true");

    /* Releasing it again: Asahi warns and replies 0. */
    memset(out, 0xFF, sizeof(out));
    out[0] = 0xFF;
    cb(&f, "D454", in, 4, out, 4, ASI_DCP_IOMFB_OK);
    check(out[0] == 0, "double release replies false");

    /* D452 map_physical inside REG0 succeeds... */
    memset(in, 0, sizeof(in));
    in[3] = 0x88;
    in[4] = 0x03; /* paddr = 0x388000000 */
    in[8] = 0x00;
    in[9] = 0x40; /* size = 0x4000 */
    memset(out, 0, sizeof(out));
    cb(&f, "D452", in, 24, out, 20, ASI_DCP_IOMFB_OK);
    check(out[3] == 0x88 && out[4] == 0x83 && out[9] == 0x40,
          "in-range map_physical returns dva@0 and dva_size@8");
    /* ...and a range outside every display register window is refused with
     * the all-zero reply (Asahi iomfb_template.c:441-444). */
    memset(in, 0, sizeof(in));
    in[5] = 0x10; /* paddr = 0x1000000000 - not a disp register */
    in[8] = 0x00;
    in[9] = 0x40;
    memset(out, 0, sizeof(out));
    cb(&f, "D452", in, 24, out, 20, ASI_DCP_IOMFB_OK);
    for (i = 0; i < sizeof(out); i++)
        check(out[i] == 0, "out-of-range map_physical replies all-zero");

    /* D411 map_reg: valid index -> dva/addr/length/ret=0; invalid -> ret=1
     * (Asahi iomfb_template.c:465-495). */
    memset(in, 0, sizeof(in));
    in[4] = 2; /* index 2 */
    memset(out, 0, sizeof(out));
    cb(&f, "D411", in, 16, out, 28, ASI_DCP_IOMFB_OK);
    check(out[24] == 0, "valid map_reg ret 0");
    dva = 0;
    for (i = 0; i < 8; i++)
        dva |= (uint64_t)out[8 + i] << (8 * i);
    check(dva == UINT64_C(0x389344000), "map_reg echoes the register base");
    memset(in, 0, sizeof(in));
    in[4] = 7; /* out of range */
    memset(out, 0, sizeof(out));
    cb(&f, "D411", in, 16, out, 28, ASI_DCP_IOMFB_OK);
    check(out[24] == 1, "invalid map_reg index ret 1");

    /* D201 map_piodma with no piodma op: ret = EINVAL (22), the value
     * Asahi's own reject path returns (iomfb_template.c:295-298). */
    memset(in, 0, sizeof(in));
    memset(out, 0, sizeof(out));
    cb(&f, "D201", in, 12, out, 20, ASI_DCP_IOMFB_OK);
    check(out[16] == ASI_DCP_IOMFB_MAP_PIODMA_REJECT &&
              client.piodma_rejects == 1,
          "map_piodma rejected with EINVAL and counted");
}

/*
 * D201/D202 ACCEPT path -- the 0.1.330 boot-chain wall.  On hardware the
 * reject path (ops.map_piodma NULL) was measured as: 178 boot-storm
 * callbacks, exactly ONE declined, D120 chain stuck at Boot1Step=5 (A000
 * late_init_signal).  With the ops provided, D201 must map the memdesc at
 * its OWN DVA and reply {vaddr 0, dva, ret 0}, and D202 must unmap it --
 * matching Asahi dcpep_cb_map_piodma/dcpep_cb_unmap_piodma
 * (iomfb_template.c:263-332).
 */
static void test_piodma_map_unmap(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;
    uint8_t in[28];
    uint8_t out[28];
    uint64_t dva;
    uint32_t id;
    unsigned int i;

    memset(&f, 0, sizeof(f));
    f.client = &client;
    f.next_dva = UINT64_C(0x10010000);
    f.wall_ms = UINT64_C(1723600000123);
    check(asi_dcp_iomfb_client_init(&client, ASI_DCP_IOMFB_FW_V13_5,
                                    &g_ops_piodma, &f, g_regs, 5u, 4u,
                                    0x1208u, true) == ASI_DCP_IOMFB_OK,
          "piodma client init");

    /* D451 allocate_buffer: unk0@0, size u64@4. */
    memset(in, 0, sizeof(in));
    in[5] = 0x20; /* size 0x2000 */
    memset(out, 0, sizeof(out));
    cb(&f, "D451", in, 12, out, 28, ASI_DCP_IOMFB_OK);
    dva = 0;
    for (i = 0; i < 8; i++)
        dva |= (uint64_t)out[8 + i] << (8 * i);
    id = out[24];
    check(id == 1 && dva == UINT64_C(0x10010000) && client.memdesc[id].used,
          "allocate_buffer created memdesc id 1 (0 is the failure sentinel)");

    /* D201 map_piodma: buffer u64@0; resp vaddr@0=0, dva@8, ret@16=0. */
    memset(in, 0, sizeof(in));
    in[0] = (uint8_t)id;
    memset(out, 0xFF, sizeof(out));
    cb(&f, "D201", in, 12, out, 20, ASI_DCP_IOMFB_OK);
    check(f.piodma_maps == 1 && f.piodma_last_dva == dva,
          "map_piodma op invoked with the memdesc's own DVA");
    {
        uint64_t reply_dva = 0;

        for (i = 0; i < 8; i++)
            reply_dva |= (uint64_t)out[8 + i] << (8 * i);
        check(reply_dva == dva, "D201 replies the piodma DVA at offset 8");
    }
    check(client.memdesc[id].piodma_mapped == 1u,
          "memdesc records the piodma mapping");
    check(client.piodma_rejects == 0, "accept path counts no reject");

    /* D202 unmap_piodma: buffer u64@0, vaddr u64@8, dva u64@16.  A dva
     * MISMATCH is warn-and-ignore (Asahi iomfb_template.c:322-327). */
    memset(in, 0, sizeof(in));
    in[0] = (uint8_t)id;
    in[16] = 0xAA; /* wrong dva */
    cb(&f, "D202", in, 28, NULL, 0, ASI_DCP_IOMFB_OK);
    check(f.piodma_unmaps == 0 && client.memdesc[id].piodma_mapped == 1u,
          "dva mismatch does not unmap");

    memset(in, 0, sizeof(in));
    in[0] = (uint8_t)id;
    for (i = 0; i < 8; i++)
        in[16 + i] = (uint8_t)(dva >> (8 * i));
    cb(&f, "D202", in, 28, NULL, 0, ASI_DCP_IOMFB_OK);
    check(f.piodma_unmaps == 1 && client.memdesc[id].piodma_mapped == 0u,
          "matching unmap_piodma unmaps and clears the flag");

    /* A second D202 for the now-unmapped buffer: warn-and-return. */
    cb(&f, "D202", in, 28, NULL, 0, ASI_DCP_IOMFB_OK);
    check(f.piodma_unmaps == 1, "double unmap is ignored");

    /* A failing platform map falls back to the EINVAL reject reply. */
    f.fail_piodma = 1;
    memset(in, 0, sizeof(in));
    in[0] = (uint8_t)id;
    memset(out, 0, sizeof(out));
    cb(&f, "D201", in, 12, out, 20, ASI_DCP_IOMFB_OK);
    check(out[16] == ASI_DCP_IOMFB_MAP_PIODMA_REJECT &&
              client.piodma_rejects == 1,
          "platform map failure produces Asahi's EINVAL reject");
}

/* ---- Behavioral TimingElements parser fixtures ---- */

#define PROP_TEST_CAPACITY 32768u

struct property_blob {
    uint8_t data[PROP_TEST_CAPACITY];
    size_t length;
};

enum test_property_type {
    TEST_PROPERTY_DICTIONARY = 1,
    TEST_PROPERTY_ARRAY = 2,
    TEST_PROPERTY_INT64 = 4,
    TEST_PROPERTY_STRING = 9,
    TEST_PROPERTY_BLOB = 10,
    TEST_PROPERTY_BOOL = 11,
};

static void property_bytes(struct property_blob *blob, const void *data,
                           size_t length)
{
    check(length <= PROP_TEST_CAPACITY - blob->length,
          "property fixture capacity");
    memcpy(blob->data + blob->length, data, length);
    blob->length += length;
}

static void property_u32(struct property_blob *blob, uint32_t value)
{
    uint8_t bytes[4] = {(uint8_t)value, (uint8_t)(value >> 8),
                        (uint8_t)(value >> 16), (uint8_t)(value >> 24)};

    property_bytes(blob, bytes, sizeof(bytes));
}

static void property_align(struct property_blob *blob)
{
    static const uint8_t zero[3] = {0u, 0u, 0u};
    size_t padding = (4u - (blob->length & 3u)) & 3u;

    property_bytes(blob, zero, padding);
}

static void property_tag(struct property_blob *blob, uint8_t type,
                         uint32_t size)
{
    check(size <= UINT32_C(0x00ffffff), "property tag size");
    property_align(blob);
    property_u32(blob, size | ((uint32_t)type << 24));
}

static void property_string(struct property_blob *blob, const char *value)
{
    size_t length = strlen(value);

    check(length <= UINT32_MAX, "property string length");
    property_tag(blob, TEST_PROPERTY_STRING, (uint32_t)length);
    property_bytes(blob, value, length);
}

static void property_int(struct property_blob *blob, uint64_t value)
{
    uint8_t bytes[8];
    unsigned int i;

    property_tag(blob, TEST_PROPERTY_INT64, 0u);
    for (i = 0u; i < sizeof(bytes); i++)
        bytes[i] = (uint8_t)(value >> (i * 8u));
    property_bytes(blob, bytes, sizeof(bytes));
}

static void property_bool(struct property_blob *blob, bool value)
{
    property_tag(blob, TEST_PROPERTY_BOOL, value ? 1u : 0u);
}

static void property_dimension(struct property_blob *blob, uint32_t active,
                               uint32_t total, uint32_t front,
                               uint32_t sync, uint32_t rate,
                               bool include_rate)
{
    property_tag(blob, TEST_PROPERTY_DICTIONARY, include_rate ? 5u : 4u);
    property_string(blob, "Active");
    property_int(blob, active);
    property_string(blob, "Total");
    property_int(blob, total);
    property_string(blob, "FrontPorch");
    property_int(blob, front);
    property_string(blob, "SyncWidth");
    property_int(blob, sync);
    if (include_rate) {
        property_string(blob, "PreciseSyncRate");
        property_int(blob, rate);
    }
}

static void property_color(struct property_blob *blob, uint32_t id,
                           uint32_t score, uint32_t depth, uint32_t eotf,
                           uint32_t encoding, bool is_virtual)
{
    property_tag(blob, TEST_PROPERTY_DICTIONARY, 9u);
    property_string(blob, "Colorimetry");
    property_int(blob, 10u);
    property_string(blob, "Depth");
    property_int(blob, depth);
    property_string(blob, "DynamicRange");
    property_int(blob, 0u);
    property_string(blob, "EOTF");
    property_int(blob, eotf);
    property_string(blob, "ID");
    property_int(blob, id);
    property_string(blob, "IsVirtual");
    property_bool(blob, is_virtual);
    property_string(blob, "PixelEncoding");
    property_int(blob, encoding);
    property_string(blob, "Score");
    property_int(blob, score);
    /* An unknown blob proves that selection does not depend on a closed list
     * of firmware keys. */
    property_string(blob, "FirmwareColorData");
    property_tag(blob, TEST_PROPERTY_BLOB, 3u);
    property_bytes(blob, "rgb", 3u);
}

static void property_colors(struct property_blob *blob, uint32_t base_id)
{
    property_tag(blob, TEST_PROPERTY_ARRAY, 4u);
    property_color(blob, base_id + 1u, 900u, 10u, 0u, 0u, true);
    property_color(blob, base_id + 2u, 800u, 10u, 2u, 0u, false);
    property_color(blob, base_id + 3u, 700u, 10u, 0u, 2u, false);
    property_color(blob, base_id + 4u, 600u, 10u, 0u, 0u, false);
}

static void property_timing(struct property_blob *blob, uint32_t width,
                            uint32_t height, uint32_t rate, uint32_t timing_id,
                            uint32_t timing_score, uint32_t color_base,
                            bool is_virtual)
{
    property_tag(blob, TEST_PROPERTY_DICTIONARY, 9u);
    property_string(blob, "HorizontalAttributes");
    /* Real catalogs do not require a horizontal PreciseSyncRate. */
    property_dimension(blob, width, width + 76u, 20u, 20u, 0u, false);
    property_string(blob, "VerticalAttributes");
    property_dimension(blob, height, height + 36u, 10u, 10u, rate, true);
    property_string(blob, "MinimumVariableRefreshRate");
    property_int(blob, UINT32_C(24) << 16);
    property_string(blob, "MaximumVariableRefreshRate");
    property_int(blob, UINT32_C(120) << 16);
    property_string(blob, "ColorModes");
    property_colors(blob, color_base);
    property_string(blob, "ID");
    property_int(blob, timing_id);
    property_string(blob, "IsVirtual");
    property_bool(blob, is_virtual);
    property_string(blob, "Score");
    property_int(blob, timing_score);
    property_string(blob, "FirmwarePrivate");
    property_tag(blob, TEST_PROPERTY_DICTIONARY, 1u);
    property_string(blob, "Version");
    property_int(blob, 7u);
}

static void build_timing_elements(struct property_blob *blob)
{
    memset(blob, 0, sizeof(*blob));
    property_u32(blob, UINT32_C(0xd3));
    property_tag(blob, TEST_PROPERTY_ARRAY, 5u);
    /* Virtual high-score mode must not win. */
    property_timing(blob, 3024u, 1964u, UINT32_C(120) << 16, 0x901u, 1000u,
                    0x9000u, true);
    /* The second 60 Hz entry has the higher timing score and should win. */
    property_timing(blob, 3024u, 1964u, UINT32_C(60) << 16, 0x601u, 100u,
                    0x6000u, false);
    property_timing(blob, 3024u, 1964u, (UINT32_C(60) << 16) + 100u, 0x602u, 200u,
                    0x6100u, false);
    property_timing(blob, 3024u, 1964u, (UINT32_C(120) << 16) + 31u, 0x120u, 300u,
                    0x1200u, false);
    /* A valid non-J414s timing is parsed but not retained. */
    property_timing(blob, 3456u, 2234u, UINT32_C(120) << 16, 0x316u, 400u,
                    0x3100u, false);
}

static void test_timing_elements_parser(void)
{
    struct property_blob blob;
    struct asi_dcp_iomfb_timing_catalog catalog;
    size_t prefix;

    build_timing_elements(&blob);
    memset(&catalog, 0, sizeof(catalog));
    check(asi_dcp_iomfb_parse_timing_elements(blob.data, blob.length,
                                               &catalog) ==
              ASI_DCP_IOMFB_OK,
          "TimingElements byte stream parses");
    check(catalog.complete == 1u && catalog.modes_seen == 5u &&
              catalog.modes_rejected == 2u,
          "catalog retains both J414s rates and counts ignored modes");
    check(catalog.hz60.valid && catalog.hz60.timing_mode_id == 0x602u &&
              catalog.hz60.color_mode_id == 0x6104u &&
              catalog.hz60.timing_score == 200u &&
              catalog.hz60.color_score == 600u &&
              catalog.hz60.precise_sync_rate ==
                  (UINT32_C(60) << 16) + 100u &&
              catalog.hz60.use_swap_timestamps == 0u,
          "60 Hz keeps the highest timing score and nested SDR RGB color");
    check(catalog.hz120.valid && catalog.hz120.timing_mode_id == 0x120u &&
              catalog.hz120.color_mode_id == 0x1204u &&
              catalog.hz120.use_swap_timestamps == 1u &&
              catalog.hz120.h_total == 3100u &&
              catalog.hz120.v_total == 2000u &&
              catalog.hz120.min_vrr == (UINT32_C(24) << 16) &&
              catalog.hz120.max_vrr == (UINT32_C(120) << 16),
          "120 Hz retains A412 IDs, timing geometry, VRR range and timestamp flag");

    /* A malformed property must not partially overwrite the caller's last
     * known-good result. */
    catalog.hz60.timing_mode_id = UINT32_C(0xfeedbeef);
    check(asi_dcp_iomfb_parse_timing_elements(blob.data, blob.length - 1u,
                                               &catalog) ==
              ASI_DCP_IOMFB_ERR_PROPERTY,
          "truncated TimingElements rejected");
    check(catalog.hz60.timing_mode_id == UINT32_C(0xfeedbeef),
          "failed parse leaves the caller's result untouched");

    for (prefix = 0u; prefix < blob.length; prefix++) {
        int status = asi_dcp_iomfb_parse_timing_elements(
            blob.data, prefix, &catalog);

        check(status != ASI_DCP_IOMFB_OK,
              "every truncated TimingElements prefix is rejected");
    }

    blob.data[0] = 0u;
    check(asi_dcp_iomfb_parse_timing_elements(blob.data, blob.length,
                                               &catalog) ==
              ASI_DCP_IOMFB_ERR_PROPERTY,
          "wrong property header rejected");
}

static void send_property(struct fake *f, const struct property_blob *blob,
                          const char *key, uint8_t *reply,
                          struct asi_dcp_iomfb_property_result *result)
{
    uint8_t start[4];
    uint8_t *chunk;
    uint8_t end[0x40];
    size_t offset;

    check(blob->length <= UINT32_MAX, "D126 fixture length");
    start[0] = (uint8_t)blob->length;
    start[1] = (uint8_t)(blob->length >> 8);
    start[2] = (uint8_t)(blob->length >> 16);
    start[3] = (uint8_t)(blob->length >> 24);
    memset(reply, 0, 4u);
    cb(f, "D126", start, sizeof(start), reply, 4u, ASI_DCP_IOMFB_OK);
    check(reply[0] == 1u, "D126 accepts TimingElements allocation");

    chunk = calloc(1u, 0x1008u);
    check(chunk != NULL, "D127 fixture allocation");
    for (offset = 0u; offset < blob->length;) {
        size_t remaining = blob->length - offset;
        uint32_t length = remaining > 0x1000u ? 0x1000u : (uint32_t)remaining;
        uint32_t wire_offset = (uint32_t)offset;

        memset(chunk, 0, 0x1008u);
        memcpy(chunk, blob->data + offset, length);
        chunk[0x1000] = (uint8_t)wire_offset;
        chunk[0x1001] = (uint8_t)(wire_offset >> 8);
        chunk[0x1002] = (uint8_t)(wire_offset >> 16);
        chunk[0x1003] = (uint8_t)(wire_offset >> 24);
        chunk[0x1004] = (uint8_t)length;
        chunk[0x1005] = (uint8_t)(length >> 8);
        chunk[0x1006] = (uint8_t)(length >> 16);
        chunk[0x1007] = (uint8_t)(length >> 24);
        memset(reply, 0, 4u);
        cb(f, "D127", chunk, 0x1008u, reply, 4u, ASI_DCP_IOMFB_OK);
        check(reply[0] == 1u, "D127 accepts contiguous property chunk");
        offset += length;
    }
    free(chunk);

    memset(end, 0, sizeof(end));
    memcpy(end, key, strlen(key));
    memset(reply, 0, 4u);
    check(asi_dcp_iomfb_client_callback_result(
              f->client, "D128", end, sizeof(end), reply, 4u, result) ==
              ASI_DCP_IOMFB_OK,
          "D128 result callback");
}

static void property_timing_wh(struct property_blob *blob, uint32_t width,
                               uint32_t height, uint32_t rate,
                               uint32_t timing_id, uint64_t timing_score,
                               uint32_t color_base, bool is_virtual)
{
    property_tag(blob, TEST_PROPERTY_DICTIONARY, 9u);
    property_string(blob, "HorizontalAttributes");
    property_dimension(blob, width, width + 76u, 20u, 20u, 0u, false);
    property_string(blob, "VerticalAttributes");
    property_dimension(blob, height, height + 36u, 10u, 10u, rate, true);
    property_string(blob, "MinimumVariableRefreshRate");
    property_int(blob, UINT32_C(24) << 16);
    property_string(blob, "MaximumVariableRefreshRate");
    property_int(blob, UINT32_C(120) << 16);
    property_string(blob, "ColorModes");
    property_colors(blob, color_base);
    property_string(blob, "ID");
    property_int(blob, timing_id);
    property_string(blob, "IsVirtual");
    property_bool(blob, is_virtual);
    property_string(blob, "Score");
    property_int(blob, timing_score);
    property_string(blob, "FirmwarePrivate");
    property_tag(blob, TEST_PROPERTY_DICTIONARY, 1u);
    property_string(blob, "Version");
    property_int(blob, 7u);
}

static void test_timing_elements_d128_dynamic_fallback(void)
{
    struct asi_dcp_iomfb_client client;
    struct property_blob blob;
    struct fake f;
    struct asi_dcp_iomfb_property_result result;
    uint8_t reply[4];

    /* iMac 4.5K (4480x2520 @ 60 Hz) TimingElements must parse dynamically
     * without hardcoding 3024x1964 or 3456x2234. */
    fixture(&f, &client);
    memset(&blob, 0, sizeof(blob));
    property_u32(&blob, UINT32_C(0xd3));
    property_tag(&blob, TEST_PROPERTY_ARRAY, 1u);
    property_timing_wh(&blob, 4480u, 2520u, UINT32_C(60) << 16,
                       0x450u, 300u, 0x4500u, false);
    memset(&result, 0, sizeof(result));
    send_property(&f, &blob, "TimingElements", reply, &result);
    check(reply[0] == 1u && result.has_timing_catalog == 1u &&
              result.timing_status == ASI_DCP_IOMFB_OK &&
              result.timing_catalog.hz60.valid == 1u &&
              result.timing_catalog.hz60.h_active == 4480u &&
              result.timing_catalog.hz60.v_active == 2520u &&
              result.timing_catalog.hz60.timing_mode_id == 0x450u,
          "D128 dynamically parses non-MBP iMac 4.5K 4480x2520 TimingElements");

    /* Explicit active size filters a mixed catalog (even when a higher-scored
     * 3024x1964 entry is present) to the active panel resolution. */
    fixture(&f, &client);
    asi_dcp_iomfb_client_set_active_size(&client, 4480u, 2520u);
    memset(&blob, 0, sizeof(blob));
    property_u32(&blob, UINT32_C(0xd3));
    property_tag(&blob, TEST_PROPERTY_ARRAY, 3u);
    property_timing_wh(&blob, 3024u, 1964u, UINT32_C(60) << 16,
                       0x301u, 900u, 0x3000u, false);
    property_timing_wh(&blob, 4480u, 2520u, UINT32_C(60) << 16,
                       0x451u, 200u, 0x4500u, false);
    property_timing_wh(&blob, 4480u, 2520u, UINT32_C(120) << 16,
                       0x452u, 250u, 0x4600u, false);
    memset(&result, 0, sizeof(result));
    send_property(&f, &blob, "TimingElements", reply, &result);
    check(reply[0] == 1u && result.has_timing_catalog == 1u &&
              result.timing_status == ASI_DCP_IOMFB_OK &&
              result.timing_catalog.complete == 1u &&
              result.timing_catalog.hz60.timing_mode_id == 0x451u &&
              result.timing_catalog.hz120.timing_mode_id == 0x452u &&
              result.timing_catalog.hz120.use_swap_timestamps == 1u,
          "set_active_size selects 4480x2520 over higher-scored 3024x1964");

    /* Studio Display 5120x2880 and 16-inch MBP 3456x2234 via set_active_size. */
    fixture(&f, &client);
    asi_dcp_iomfb_client_set_active_size(&client, 5120u, 2880u);
    memset(&blob, 0, sizeof(blob));
    property_u32(&blob, UINT32_C(0xd3));
    property_tag(&blob, TEST_PROPERTY_ARRAY, 1u);
    property_timing_wh(&blob, 5120u, 2880u, UINT32_C(60) << 16,
                       0x512u, 300u, 0x5100u, false);
    memset(&result, 0, sizeof(result));
    send_property(&f, &blob, "TimingElements", reply, &result);
    check(reply[0] == 1u && result.timing_catalog.hz60.valid == 1u &&
              result.timing_catalog.hz60.h_active == 5120u &&
              result.timing_catalog.hz60.v_active == 2880u &&
              result.timing_catalog.hz60.timing_mode_id == 0x512u,
          "set_active_size selects Studio 5120x2880");

    fixture(&f, &client);
    asi_dcp_iomfb_client_set_active_size(&client, 3456u, 2234u);
    memset(&blob, 0, sizeof(blob));
    property_u32(&blob, UINT32_C(0xd3));
    property_tag(&blob, TEST_PROPERTY_ARRAY, 2u);
    property_timing_wh(&blob, 3456u, 2234u, UINT32_C(60) << 16,
                       0x160u, 200u, 0x1600u, false);
    property_timing_wh(&blob, 3456u, 2234u, UINT32_C(120) << 16,
                       0x161u, 300u, 0x1700u, false);
    memset(&result, 0, sizeof(result));
    send_property(&f, &blob, "TimingElements", reply, &result);
    check(reply[0] == 1u && result.timing_catalog.complete == 1u &&
              result.timing_catalog.hz60.timing_mode_id == 0x160u &&
              result.timing_catalog.hz120.timing_mode_id == 0x161u,
          "set_active_size keeps 16-inch MBP 3456x2234 60/120 Hz intact");
}

static void test_timing_elements_d128_result(void)
{
    struct asi_dcp_iomfb_client client;
    struct property_blob blob;
    struct fake f;
    struct asi_dcp_iomfb_property_result result;
    uint8_t reply[4];

    fixture(&f, &client);
    build_timing_elements(&blob);
    memset(&result, 0, sizeof(result));
    send_property(&f, &blob, "TimingElements", reply, &result);
    check(reply[0] == 1u && f.chunk_frees == 1u,
          "D128 accepts parsed TimingElements and frees the transfer");
    check(result.has_timing_catalog == 1u &&
              result.timing_status == ASI_DCP_IOMFB_OK &&
              result.timing_catalog.complete,
          "D128 returns the allocation-free TimingElements result");
    check(result.timing_catalog.hz60.timing_mode_id == 0x602u &&
              result.timing_catalog.hz120.timing_mode_id == 0x120u,
          "D128 result carries validated 60/120 timing IDs");

    /* Truncation remains a complete D126/D127 transfer, so this exercises
     * parser rejection rather than the chunk completeness gate. */
    blob.length--;
    memset(&result, 0xff, sizeof(result));
    send_property(&f, &blob, "TimingElements", reply, &result);
    check(reply[0] == 0u && f.chunk_frees == 2u &&
              result.has_timing_catalog == 1u &&
              result.timing_status == ASI_DCP_IOMFB_ERR_PROPERTY,
          "D128 reports malformed TimingElements and still frees the buffer");
    check(!result.timing_catalog.hz60.valid &&
              !result.timing_catalog.hz120.valid,
          "malformed D128 result contains no stale mode IDs");

    memset(&blob, 0, sizeof(blob));
    property_u32(&blob, UINT32_C(0xd3));
    property_tag(&blob, TEST_PROPERTY_ARRAY, 3u);
    property_timing(&blob, 3456u, 2234u, 60u << 16, 1u, 100u, 10u, false);
    property_timing(&blob, 3456u, 2234u, 120u << 16, 2u, 100u, 20u, false);
    property_timing(&blob, 3456u, 2160u, 120u << 16, 3u, 200u, 30u, false);
    send_property(&f, &blob, "TimingElements", reply, &result);
    check(result.timing_catalog.complete &&
          result.timing_catalog.hz120.timing_mode_id == 2u,
          "without J414s rates, D128 falls back to the full 16-inch catalog");
    client.panel_16 = 1u;
    client.notch_cropped = 1u;
    send_property(&f, &blob, "TimingElements", reply, &result);
    check(!result.timing_catalog.hz60.valid &&
          result.timing_catalog.hz120.timing_mode_id == 3u &&
          result.timing_catalog.hz120.use_swap_timestamps,
          "cropped 16-inch D128 never mixes in full-height rates");
    memset(&blob, 0, sizeof(blob));
    property_u32(&blob, UINT32_C(0xd3));
    property_tag(&blob, TEST_PROPERTY_ARRAY, 2u);
    property_timing(&blob, 3456u, 2234u, 60u << 16, 1u, 100u, 10u, false);
    property_timing(&blob, 3456u, 2234u, 120u << 16, 2u, 100u, 20u, false);
    send_property(&f, &blob, "TimingElements", reply, &result);
    check(result.timing_catalog.complete &&
          result.timing_catalog.hz120.v_active == 2234u &&
          result.timing_catalog.hz60.v_active == 2234u,
          "below-notch GOP on a full-raster-only panel keeps both native rates");
}

static void test_prop_chunks(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;
    uint8_t start_in[4] = {0x00, 0x20, 0, 0}; /* length 0x2000 */
    uint8_t *chunk_in;
    uint8_t out[4];

    fixture(&f, &client);
    chunk_in = calloc(1, 0x1008);
    check(chunk_in != NULL, "chunk buffer");

    memset(out, 0, sizeof(out));
    cb(&f, "D126", start_in, 4, out, 4, ASI_DCP_IOMFB_OK);
    check(out[0] == 1 && f.chunk_allocs == 1, "prop_start accepted");

    /* Spurious second start is refused (Asahi iomfb_template.c:514-517). */
    memset(out, 0, sizeof(out));
    cb(&f, "D126", start_in, 4, out, 4, ASI_DCP_IOMFB_OK);
    check(out[0] == 0, "spurious prop_start refused");

    /* chunk: data[0x1000], offset@0x1000, length@0x1004. */
    chunk_in[0x1000] = 0x00; /* offset 0 */
    chunk_in[0x1004] = 0x00;
    chunk_in[0x1005] = 0x10; /* length 0x1000 */
    memset(out, 0, sizeof(out));
    cb(&f, "D127", chunk_in, 0x1008, out, 4, ASI_DCP_IOMFB_OK);
    check(out[0] == 1, "first chunk accepted");

    /* Overflowing chunk refused (Asahi iomfb_template.c:536-539). */
    chunk_in[0x1000] = 0x00;
    chunk_in[0x1001] = 0x18; /* offset 0x1800, 0x1800+0x1000 > 0x2000 */
    memset(out, 0, sizeof(out));
    cb(&f, "D127", chunk_in, 0x1008, out, 4, ASI_DCP_IOMFB_OK);
    check(out[0] == 0, "overflowing chunk refused");

    memset(chunk_in, 0, 0x40);
    memset(out, 0, sizeof(out));
    cb(&f, "D128", chunk_in, 0x40, out, 4, ASI_DCP_IOMFB_OK);
    check(out[0] == 1 && f.chunk_frees == 1, "prop_end frees and accepts");
    free(chunk_in);
}

static void test_get_time_and_clock(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;
    uint8_t out[8];
    uint64_t v;
    size_t i;

    fixture(&f, &client);
    memset(out, 0, sizeof(out));
    cb(&f, "D209", NULL, 0, out, 8, ASI_DCP_IOMFB_OK);
    v = 0;
    for (i = 0; i < 8; i++)
        v |= (uint64_t)out[i] << (8 * i);
    check(v == f.wall_ms, "D209 returns the platform wall clock in ms");

    {
        uint8_t zin[8];

        memset(zin, 0, sizeof(zin));
        memset(out, 0, sizeof(out));
        cb(&f, "D408", zin, 8, out, 8, ASI_DCP_IOMFB_OK);
    }
    v = 0;
    for (i = 0; i < 8; i++)
        v |= (uint64_t)out[i] << (8 * i);
    check(v == ASI_DCP_IOMFB_CLOCK_FREQUENCY,
          "D408 returns m1n1's clock constant (UNVERIFIED for t6020)");
}

static void test_mini_led_temperature(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;
    uint8_t in[0x50];
    uint8_t out[12];
    uint64_t v;
    size_t i;

    fixture(&f, &client);
    /* obj bytes on the wire are 'S','U','M','P' (byte-reversed "PMUS"),
     * key "Temperature" (Asahi iomfb_template.c:225-236). */
    memset(in, 0, sizeof(in));
    in[0] = 'S';
    in[1] = 'U';
    in[2] = 'M';
    in[3] = 'P';
    memcpy(in + 4, "Temperature", 11);
    memset(out, 0, sizeof(out));
    cb(&f, "D401", in, sizeof(in), out, sizeof(out), ASI_DCP_IOMFB_OK);
    v = 0;
    for (i = 0; i < 8; i++)
        v |= (uint64_t)out[i] << (8 * i);
    check(v == ASI_DCP_IOMFB_MINI_LED_TEMPERATURE && out[8] == 1,
          "mini-LED SUMP/Temperature answered 3029/true");

    /* Any other property: value 0, ret false. */
    memset(in, 0, sizeof(in));
    memcpy(in, "XXXX", 4);
    memset(out, 0xFF, sizeof(out));
    memset(out, 0, sizeof(out));
    cb(&f, "D401", in, sizeof(in), out, sizeof(out), ASI_DCP_IOMFB_OK);
    check(out[8] == 0, "unknown sr_get_uint_prop stays false");
}

static void test_read_edt_data_echo(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;
    uint8_t in[0x64];
    uint8_t out[36];

    fixture(&f, &client);
    /* key[0x40]@0, count@0x40, value[8]@0x44; Asahi echoes value[0] and
     * returns ret 0 (iomfb_template.c:487-494). */
    memset(in, 0, sizeof(in));
    in[0x44] = 0x5A;
    in[0x45] = 0xA5;
    memset(out, 0, sizeof(out));
    cb(&f, "D124", in, sizeof(in), out, sizeof(out), ASI_DCP_IOMFB_OK);
    check(out[0] == 0x5A && out[1] == 0xA5 && out[32] == 0,
          "read_edt_data echoes value[0] with ret 0");
}

static void test_unknown_callback_is_counted(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;
    uint8_t out[8];

    fixture(&f, &client);
    memset(out, 0, sizeof(out));
    check(fake_dispatch_cb(&f, "D575", out, 4, out, 8) ==
              ASI_DCP_IOMFB_UNHANDLED,
          "unmodelled D575 declined (zeros ack via the runtime)");
    check(client.callbacks_unknown == 1 && client.last_unknown_id == 575,
          "first stranger recorded");
}

/* ---- Open chain ---- */

static void test_open_chain_success(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;
    static const char *expected[] = {
        "A401", /* start_signal, storm arrives inside */
        "A374", /* nested from D100? not scripted here */
    };
    unsigned int i;
    unsigned int idx;

    (void)expected;
    fixture(&f, &client);
    f.storm_on_a401 = 1;
    check(asi_dcp_iomfb_client_open(&client) == ASI_DCP_IOMFB_OK,
          "open chain succeeds");
    check(client.open_complete == 1 &&
              client.open_step == ASI_DCP_IOMFB_STEP_DONE,
          "open recorded as complete");
    check(client.is_main_display == 1, "is_main_display captured");
    check(client.boot1_seen == 1 && client.boot1_status == ASI_DCP_IOMFB_OK,
          "boot_1 chain ran to completion");

    /* Exact call order: A401 first; the D120 chain (A373 A445 A029 A466 A000
     * A463) nests INSIDE it, plus D206's A131; then A426 A449 A456 A411
     * (Asahi iomfb_template.c:1440-1476 + 606-656). */
    {
        static const char *want[] = {"A401", "A131", "A373", "A445", "A029",
                                     "A466", "A000", "A463", "A426", "A449",
                                     "A456", "A411"};
        check(f.call_count == sizeof(want) / sizeof(want[0]),
              "expected number of AP calls");
        for (i = 0; i < f.call_count; i++) {
            check(memcmp(f.calls[i].tag, want[i], 4) == 0,
                  "call order matches Asahi's chain");
        }
    }
    /* The version-gated wire details: A466/A000 carry a 4-byte padded true;
     * A000 is the V13_5 with-argument form. */
    for (idx = 0; idx < f.call_count; idx++) {
        if (memcmp(f.calls[idx].tag, "A466", 4) == 0 ||
            memcmp(f.calls[idx].tag, "A000", 4) == 0) {
            check(f.calls[idx].in_len == 4 && f.calls[idx].input[0] == 1 &&
                      f.calls[idx].input[1] == 0,
                  "flush_supports_power/late_init carry padded bool true");
        }
        if (memcmp(f.calls[idx].tag, "A426", 4) == 0) {
            check(f.calls[idx].in_len == 8 && f.calls[idx].input[0] == 6,
                  "get_color_remap_mode(mode=6) (Asahi iomfb_template.c:1464)");
        }
        if (memcmp(f.calls[idx].tag, "A449", 4) == 0) {
            check(f.calls[idx].in_len == 4 && f.calls[idx].input[0] == 0,
                  "enable_disable_video_power_savings(0)");
        }
        if (memcmp(f.calls[idx].tag, "A456", 4) == 0) {
            check(f.calls[idx].in_len == 0 && f.calls[idx].out_len == 0,
                  "first_client_open is void/void");
        }
    }
#if AGXW_ENABLE_IOMFB_CLIENT
    /* Breadcrumbs: every step announced BEFORE its call, the boot chain
     * nested inside step 1, and both chains explicitly completed.  This is
     * the record a hung boot leaves behind, so the exact order is the
     * contract. */
    {
        static const uint32_t want_notes[] = {
            NOTE_OPEN(ASI_DCP_IOMFB_STEP_START_SIGNAL),
            NOTE_BOOT1(1u), NOTE_BOOT1(2u), NOTE_BOOT1(3u),
            NOTE_BOOT1(4u), NOTE_BOOT1(5u), NOTE_BOOT1(6u),
            NOTE_BOOT1(ASI_DCP_IOMFB_NOTE_BOOT1_DONE),
            NOTE_OPEN(ASI_DCP_IOMFB_STEP_COLOR_REMAP),
            NOTE_OPEN(ASI_DCP_IOMFB_STEP_POWER_SAVINGS),
            NOTE_OPEN(ASI_DCP_IOMFB_STEP_FIRST_CLIENT_OPEN),
            NOTE_OPEN(ASI_DCP_IOMFB_STEP_IS_MAIN_DISPLAY),
            NOTE_OPEN(ASI_DCP_IOMFB_STEP_DONE),
        };

        check(f.note_count == sizeof(want_notes) / sizeof(want_notes[0]),
              "expected number of breadcrumbs");
        for (i = 0; i < f.note_count; i++) {
            check(f.notes[i] == want_notes[i],
                  "breadcrumb order names each step before its call");
        }
    }
#endif
    /* Re-open without reset is refused. */
    check(asi_dcp_iomfb_client_open(&client) == ASI_DCP_IOMFB_ERR_STATE,
          "second open refused");
}

static void test_open_chain_fails_safe_on_late_step(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;

    fixture(&f, &client);
    f.storm_boot1_only = 1;
    f.fail_tag = "A456";
    check(asi_dcp_iomfb_client_open(&client) == ASI_DCP_IOMFB_ERR_CALL,
          "open fails when first_client_open fails");
    check(client.open_complete == 0 &&
              client.open_step == ASI_DCP_IOMFB_STEP_FIRST_CLIENT_OPEN,
          "failure records the exact step");
    check(client.open_status == ASI_DCP_IOMFB_ERR_CALL, "status retained");
#if AGXW_ENABLE_IOMFB_CLIENT
    check(f.note_count != 0 &&
              f.notes[f.note_count - 1u] ==
                  NOTE_OPEN(ASI_DCP_IOMFB_STEP_FIRST_CLIENT_OPEN),
          "last breadcrumb names the failing open step");
#endif
}

static void test_open_chain_fails_safe_on_boot1(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;

    fixture(&f, &client);
    f.storm_boot1_only = 1;
    f.fail_tag = "A029"; /* fail mid-boot-chain */
    check(asi_dcp_iomfb_client_open(&client) != ASI_DCP_IOMFB_OK,
          "open fails when the nested boot chain fails");
    check(client.boot1_seen == 1 && client.boot1_status != ASI_DCP_IOMFB_OK &&
              client.boot1_step == 3u,
          "boot chain failure names the failing nested call");
    check(client.open_complete == 0, "client not reported open");
#if AGXW_ENABLE_IOMFB_CLIENT
    /* The last breadcrumb is the dying call, never a completion marker --
     * exactly what a post-hang registry read must be able to rely on. */
    check(f.note_count == 4u && f.notes[f.note_count - 1u] == NOTE_BOOT1(3u),
          "last breadcrumb names the failing nested call");
#endif
}

static void test_reset_releases_everything(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;
    uint8_t in[24];
    uint8_t out[28];

    fixture(&f, &client);
    memset(in, 0, sizeof(in));
    in[5] = 0x01; /* size 0x10000 */
    memset(out, 0, sizeof(out));
    cb(&f, "D451", in, 20, out, 28, ASI_DCP_IOMFB_OK);
    memset(in, 0, sizeof(in));
    in[4] = 1; /* map_reg index 1 */
    memset(out, 0, sizeof(out));
    cb(&f, "D411", in, 16, out, 28, ASI_DCP_IOMFB_OK);
    check(f.alloc_count == 2, "two mappings live");
    asi_dcp_iomfb_client_reset(&client);
    check(f.release_count == 2, "reset released every mapping");
    check(client.open_attempted == 0 && client.callbacks_handled == 0,
          "reset clears the open record");
    /* Static configuration survives so a re-open can run. */
    check(client.reg_count == 5u && client.bw_scratch_index == 4u,
          "reset preserves the register inventory");
}

/* ---- v13.5 ColorManager block contract ----------------------------------
 *
 * The firmware owns layer-0 slot-0 colour through two IOMFB blocks: a
 * transfer curve (0x33) and a gamut matrix (0x32).  These tests pin the
 * exact A120/A119 argument and payload layout, the PQ/BT.2020 values the
 * manager writes, the saved-SDR restore path, and every partial-failure
 * outcome (failed reads, failed sets, curve rollback, backoff and retry).
 */

#define V13_LOG_MAX 24u

struct v13_log {
    char tag[5];
    uint32_t block_type;
    uint32_t param_count;
    uint64_t param2;
    uint64_t param3;
    uint64_t data_size;
    uint8_t data[ASI_V13_COLOR_BLOCK_SIZE];
    uint32_t request_size;
    uint32_t response_size;
    int ok;
};

struct v13_fake {
    unsigned int calls;
    unsigned int get_calls;
    unsigned int set_calls;
    unsigned int curve_gets;
    unsigned int matrix_gets;
    unsigned int curve_set_attempts;
    unsigned int curve_sets;
    unsigned int matrix_sets;
    int bad;
    int fail_get_on_call;       /* 1-based among A120 calls */
    int fail_set_on_call;       /* 1-based among A119 calls */
    int fail_curve_set_on_call; /* 1-based among curve A119 attempts */
    int transport_get_on_call;  /* 1-based among A120 calls */
    int transport_set_on_call;  /* 1-based among A119 calls */
    int always_fail_get;
    int always_fail_set;
    int always_fail_matrix_set;
    uint8_t sdr_curve[ASI_V13_COLOR_BLOCK_SIZE];
    uint8_t sdr_matrix[ASI_V13_COLOR_BLOCK_SIZE];
    struct v13_log log[V13_LOG_MAX];
};

static uint32_t v13_get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t v13_get64(const uint8_t *p)
{
    return (uint64_t)v13_get32(p) | ((uint64_t)v13_get32(p + 4) << 32);
}

static void v13_put32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static const uint32_t v13_bt2020_to_xyz_d50[9] = {
    0x3f2c6933u, 0x3e29a5b6u, 0x3e000cbeu,
    0x3e8edeabu, 0x3f2ce360u, 0x3d3ad49du,
    0xbafd6cebu, 0x3cf59e98u, 0x3f4bfe67u,
};

static void v13_fake_init(struct v13_fake *f)
{
    unsigned int i;

    memset(f, 0, sizeof(*f));
    /* Realistic iBoot SDR blocks: version 1, sRGB-ish curve type 4 and a
     * non-BT.2020 matrix. */
    v13_put32(f->sdr_curve, 1u);
    v13_put32(f->sdr_curve + 8u, 4u);
    v13_put32(f->sdr_matrix, 1u);
    for (i = 0; i < 9u; i++)
        v13_put32(f->sdr_matrix + 16u + i * 4u,
                  0x3f000000u + i * 0x00010000u);
}

static int v13_fake_rpc(void *opaque, const char *tag, const uint8_t *input,
                        uint32_t input_size, uint8_t *output,
                        uint32_t output_size)
{
    struct v13_fake *f = opaque;
    struct v13_log *l;
    uint32_t block_type;
    uint32_t status = 0u;
    int get;
    int curve;

    if (f == NULL || tag == NULL || input == NULL || output == NULL) {
        if (f != NULL)
            f->bad = 1;
        return -1;
    }
    if (f->calls >= V13_LOG_MAX) {
        f->bad = 1;
        return -1;
    }
    l = &f->log[f->calls];
    memset(l, 0, sizeof(*l));
    memcpy(l->tag, tag, 4u);
    l->tag[4] = '\0';
    if (tag[4] != '\0')
        f->bad = 1;

    get = memcmp(tag, ASI_V13_COLOR_GET_TAG, 4u) == 0;
    if (!get && memcmp(tag, ASI_V13_COLOR_SET_TAG, 4u) != 0) {
        f->bad = 1;
        return -1;
    }
    if (input_size < ASI_V13_COLOR_BLOCK_ARGS_SIZE + 4u) {
        f->bad = 1;
        return -1;
    }
    block_type = v13_get32(input + 8u);
    curve = block_type == ASI_V13_COLOR_BLOCK_TYPE_CURVE;
    if (!curve && block_type != ASI_V13_COLOR_BLOCK_TYPE_MATRIX) {
        f->bad = 1;
        return -1;
    }
    l->block_type = block_type;
    l->param_count = v13_get32(input + 0x50u);
    l->param2 = v13_get64(input + 0x20u);
    l->param3 = v13_get64(input + 0x28u);
    l->request_size = input_size;
    l->response_size = output_size;

    /* All unused argument words must be zero. */
    if (v13_get64(input) != 0u || v13_get32(input + 0x0cu) != 0u ||
        v13_get64(input + 0x10u) != 0u ||
        v13_get64(input + 0x18u) != 0u)
        f->bad = 1;
    if (curve) {
        if (l->param_count != 4u || l->param2 != 7u || l->param3 != 0u)
            f->bad = 1;
    } else {
        if (l->param_count != 3u || l->param2 != 0u || l->param3 != 0u)
            f->bad = 1;
    }
    if (get) {
        if (input_size != ASI_V13_COLOR_GET_REQUEST_SIZE ||
            output_size != ASI_V13_COLOR_GET_RESPONSE_SIZE) {
            f->bad = 1;
        } else {
            l->data_size = v13_get64(input + 0x54u);
        }
    } else {
        if (input_size != ASI_V13_COLOR_SET_REQUEST_SIZE ||
            output_size != 4u) {
            f->bad = 1;
        } else {
            l->data_size = v13_get64(input + 0x1054u);
            memcpy(l->data, input + 0x54u, ASI_V13_COLOR_BLOCK_SIZE);
        }
    }
    if (l->data_size != ASI_V13_COLOR_BLOCK_SIZE)
        f->bad = 1;
    if (f->bad)
        return -1;

    f->calls++;
    if (get) {
        f->get_calls++;
        if (curve)
            f->curve_gets++;
        else
            f->matrix_gets++;
        if (f->transport_get_on_call > 0 &&
            (int)f->get_calls == f->transport_get_on_call)
            return -1;
        memset(output, 0, output_size);
        if (f->always_fail_get ||
            (f->fail_get_on_call > 0 &&
             (int)f->get_calls == f->fail_get_on_call))
            status = 1u;
        else if (curve)
            memcpy(output, f->sdr_curve, ASI_V13_COLOR_BLOCK_SIZE);
        else
            memcpy(output, f->sdr_matrix, ASI_V13_COLOR_BLOCK_SIZE);
        v13_put32(output + ASI_V13_COLOR_BLOCK_MAX_DATA, status);
        l->ok = status == 0u;
        return 0;
    }

    f->set_calls++;
    if (curve) {
        f->curve_set_attempts++;
        if (f->fail_curve_set_on_call > 0 &&
            (int)f->curve_set_attempts == f->fail_curve_set_on_call)
            status = 1u;
    } else if (f->always_fail_matrix_set) {
        status = 1u;
    }
    if (f->always_fail_set ||
        (f->fail_set_on_call > 0 &&
         (int)f->set_calls == f->fail_set_on_call))
        status = 1u;
    if (f->transport_set_on_call > 0 &&
        (int)f->set_calls == f->transport_set_on_call) {
        l->ok = 0;
        return -1;
    }
    v13_put32(output, status);
    l->ok = status == 0u;
    if (status == 0u) {
        if (curve)
            f->curve_sets++;
        else
            f->matrix_sets++;
    }
    return 0;
}

static const struct v13_log *v13_last_ok_set(const struct v13_fake *f,
                                             uint32_t block_type)
{
    unsigned int i;

    for (i = f->calls; i > 0u; i--) {
        const struct v13_log *l = &f->log[i - 1u];

        if (l->ok && memcmp(l->tag, ASI_V13_COLOR_SET_TAG, 4u) == 0 &&
            l->block_type == block_type)
            return l;
    }
    return NULL;
}

static void v13_check_restored_curve(const struct v13_fake *f,
                                     const uint8_t *expected,
                                     const char *what)
{
    const struct v13_log *l =
        v13_last_ok_set(f, ASI_V13_COLOR_BLOCK_TYPE_CURVE);

    check(l != NULL && memcmp(l->data, expected,
                              ASI_V13_COLOR_BLOCK_SIZE) == 0,
          what);
}

static void v13_check_pq_curve(const struct v13_log *l)
{
    check(l != NULL, "PQ curve write recorded");
    check(v13_get32(l->data) == ASI_V13_COLOR_CURVE_VERSION,
          "PQ curve carries the colour block version");
    check(v13_get32(l->data + 8u) == ASI_V13_COLOR_CURVE_TYPE_PQ_EOTF,
          "PQ curve carries EOTF type 7");
    check(v13_get32(l->data + 4u) == 0u && v13_get32(l->data + 12u) == 0u,
          "PQ curve padding is zero");
}

static void test_v13_color_roundtrip(void)
{
    struct asi_v13_color_state state;
    const struct v13_log *l;
    struct v13_fake f;
    unsigned int i;

    memset(&state, 0, sizeof(state));
    v13_fake_init(&f);
    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_OK,
          "first EDR entry succeeds");
    check(!f.bad, "A119/A120 argument and payload layout");
    check(f.get_calls == 2u && f.set_calls == 2u && f.calls == 4u,
          "EDR entry reads both SDR blocks then writes both PQ blocks");
    check(f.curve_gets == 1u && f.matrix_gets == 1u && f.curve_sets == 1u &&
              f.matrix_sets == 1u,
          "one read and one write per colour block");
    check(memcmp(f.log[0].tag, ASI_V13_COLOR_GET_TAG, 4u) == 0 &&
              memcmp(f.log[1].tag, ASI_V13_COLOR_GET_TAG, 4u) == 0 &&
              memcmp(f.log[2].tag, ASI_V13_COLOR_SET_TAG, 4u) == 0 &&
              memcmp(f.log[3].tag, ASI_V13_COLOR_SET_TAG, 4u) == 0,
          "A120 reads precede A119 writes");
    check(f.log[0].block_type == ASI_V13_COLOR_BLOCK_TYPE_CURVE &&
              f.log[1].block_type == ASI_V13_COLOR_BLOCK_TYPE_MATRIX &&
              f.log[2].block_type == ASI_V13_COLOR_BLOCK_TYPE_CURVE &&
              f.log[3].block_type == ASI_V13_COLOR_BLOCK_TYPE_MATRIX,
          "curve block 0x33 then matrix block 0x32");
    v13_check_pq_curve(&f.log[2]);
    check(v13_get32(f.log[3].data) == ASI_V13_COLOR_CURVE_VERSION,
          "matrix carries the colour block version");
    for (i = 0; i < 9u; i++)
        check(v13_get32(f.log[3].data + 16u + i * 4u) ==
                  v13_bt2020_to_xyz_d50[i],
              "matrix carries the exact BT.2020->XYZ(D50) word");
    check(state.saved && state.has_curve && state.has_matrix,
          "both SDR blocks saved");
    check(state.applied == (ASI_V13_COLOR_CURVE_EDR |
                            ASI_V13_COLOR_MATRIX_EDR),
          "both EDR blocks recorded applied");
    check(memcmp(state.sdr_curve, f.sdr_curve,
                 ASI_V13_COLOR_BLOCK_SIZE) == 0 &&
              memcmp(state.sdr_matrix, f.sdr_matrix,
                     ASI_V13_COLOR_BLOCK_SIZE) == 0,
          "saved SDR blocks match firmware");

    /* Steady-state EDR must not touch firmware again. */
    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_OK,
          "steady-state EDR succeeds");
    check(f.get_calls == 2u && f.set_calls == 2u && f.calls == 4u,
          "steady-state EDR issues no RPCs");

    check(asi_v13_color_set(&state, false, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_OK,
          "return to SDR succeeds");
    check(f.set_calls == 4u && f.get_calls == 2u,
          "SDR restore writes both blocks without re-reading");
    l = v13_last_ok_set(&f, ASI_V13_COLOR_BLOCK_TYPE_CURVE);
    check(l != NULL && memcmp(l->data, f.sdr_curve,
                             ASI_V13_COLOR_BLOCK_SIZE) == 0,
          "SDR curve restored byte-for-byte");
    l = v13_last_ok_set(&f, ASI_V13_COLOR_BLOCK_TYPE_MATRIX);
    check(l != NULL && memcmp(l->data, f.sdr_matrix,
                             ASI_V13_COLOR_BLOCK_SIZE) == 0,
          "SDR matrix restored byte-for-byte");
    check(state.applied == 0u, "no EDR block remains applied");

    check(asi_v13_color_set(&state, false, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_OK,
          "steady-state SDR succeeds");
    check(f.calls == 6u, "steady-state SDR issues no RPCs");

    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_OK,
          "second EDR entry succeeds");
    check(f.get_calls == 2u && f.set_calls == 6u,
          "second EDR entry reuses saved SDR blocks");
    v13_check_pq_curve(v13_last_ok_set(&f, ASI_V13_COLOR_BLOCK_TYPE_CURVE));
}

static void test_v13_color_partial_read_retry(void)
{
    struct asi_v13_color_state state;
    struct v13_fake f;

    memset(&state, 0, sizeof(state));
    v13_fake_init(&f);
    f.fail_get_on_call = 2; /* matrix read fails after curve read succeeds */
    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) !=
              ASI_V13_COLOR_OK,
          "failed matrix read fails EDR entry");
    check(!f.bad && f.get_calls == 2u && f.set_calls == 0u,
          "no PQ write after a failed restore read");
    check(!state.saved && state.has_curve && !state.has_matrix,
          "only the successful SDR curve read is retained");
    check((state.read_mask & ASI_V13_COLOR_CURVE_EDR) != 0u &&
              (state.read_mask & ASI_V13_COLOR_MATRIX_EDR) == 0u,
          "read progress names the missing block");
    check(state.applied == 0u, "nothing applied after failed read");

    f.fail_get_on_call = 0;
    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_OK,
          "next frame retries only the missing read");
    check(f.get_calls == 3u && f.set_calls == 2u,
          "retry reads one block and applies both");
    check(state.saved && state.applied == 3u,
          "complete EDR state after retry");
}

static void test_v13_color_read_transport_retry(void)
{
    struct asi_v13_color_state state;
    struct v13_fake f;

    memset(&state, 0, sizeof(state));
    v13_fake_init(&f);
    f.transport_get_on_call = 1;
    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) !=
              ASI_V13_COLOR_OK,
          "transport failure on the first read fails EDR entry");
    check(!f.bad && f.get_calls == 1u && f.set_calls == 0u,
          "transport failure stops before the matrix read");
    check(state.read_mask == 0u && state.applied == 0u &&
              !state.saved,
          "no read progress retained after transport failure");

    f.transport_get_on_call = 0;
    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_OK,
          "transport failure is retried");
    check(f.get_calls == 3u && f.set_calls == 2u,
          "retry performs both reads and both writes");
    check(state.saved && state.applied == 3u,
          "EDR state complete after transport retry");
}

static void test_v13_color_partial_set_retry(void)
{
    struct asi_v13_color_state state;
    struct v13_fake f;
    unsigned int curve_before;

    memset(&state, 0, sizeof(state));
    v13_fake_init(&f);
    f.fail_set_on_call = 2; /* curve set succeeds, matrix set fails */
    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) !=
              ASI_V13_COLOR_OK,
          "failed matrix write fails EDR entry");
    check(!f.bad && f.set_calls == 2u && f.curve_sets == 1u &&
              f.matrix_sets == 0u,
          "partial apply records the curve only");
    check(state.applied == ASI_V13_COLOR_CURVE_EDR && state.saved,
          "partial apply state");

    f.fail_set_on_call = 0;
    check(asi_v13_color_set(&state, false, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_OK,
          "return to SDR restores the partially applied curve");
    check(f.set_calls == 3u && f.curve_sets == 2u && f.matrix_sets == 0u,
          "only the applied curve is restored");
    check(state.applied == 0u, "partial apply fully unwound");
    v13_check_restored_curve(&f, f.sdr_curve,
                             "partial apply restores the saved SDR curve");

    /* Apply partially again, then prove the retry skips the applied curve. */
    f.always_fail_matrix_set = 1;
    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) !=
              ASI_V13_COLOR_OK,
          "second partial apply fails on the matrix");
    check(state.applied == ASI_V13_COLOR_CURVE_EDR,
          "second partial apply leaves the curve applied");
    f.always_fail_matrix_set = 0;
    curve_before = f.curve_sets;
    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_OK,
          "partial-apply retry succeeds");
    check(f.curve_sets == curve_before && f.matrix_sets == 1u,
          "retry writes only the missing matrix");
    check(state.applied == (ASI_V13_COLOR_CURVE_EDR |
                            ASI_V13_COLOR_MATRIX_EDR),
          "EDR state complete after partial-apply retry");
}

static void test_v13_color_matrix_rollback(void)
{
    struct asi_v13_color_state state;
    struct v13_fake f;
    unsigned int calls;

    memset(&state, 0, sizeof(state));
    v13_fake_init(&f);
    f.always_fail_matrix_set = 1;
    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) !=
              ASI_V13_COLOR_OK,
          "matrix failure attempt 1");
    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) !=
              ASI_V13_COLOR_OK,
          "matrix failure attempt 2");
    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) !=
              ASI_V13_COLOR_OK,
          "matrix failure attempt 3");
    check(!f.bad && f.curve_sets == 2u && f.matrix_sets == 0u,
          "third matrix failure rolls the curve back to SDR");
    check(state.applied == 0u && state.fail_count == 3u,
          "rollback leaves no EDR block and latches backoff");
    v13_check_restored_curve(&f, f.sdr_curve,
                             "rollback wrote the saved SDR curve");
    calls = f.calls;
    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_ERR_BACKOFF,
          "backoff stops further matrix attempts");
    check(f.calls == calls, "backoff issues no RPCs");

    check(asi_v13_color_set(&state, false, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_OK,
          "SDR target after backoff is already satisfied");
    check(f.calls == calls, "backoff SDR call issues no RPCs");
    f.always_fail_matrix_set = 0;
    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_OK,
          "EDR transition after backoff retries cleanly");
    check(f.curve_sets == 3u && f.matrix_sets == 1u &&
              state.applied == 3u && state.fail_count == 0u,
          "backoff retry writes both blocks and clears fail count");
}

static void test_v13_color_rollback_failure(void)
{
    struct asi_v13_color_state state;
    struct v13_fake f;
    unsigned int calls;

    memset(&state, 0, sizeof(state));
    v13_fake_init(&f);
    f.always_fail_matrix_set = 1;
    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) !=
              ASI_V13_COLOR_OK,
          "rollback-failure precondition 1");
    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) !=
              ASI_V13_COLOR_OK,
          "rollback-failure precondition 2");
    f.fail_curve_set_on_call = (int)f.curve_set_attempts + 1;
    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) !=
              ASI_V13_COLOR_OK,
          "failed rollback still fails EDR entry");
    check(f.curve_set_attempts == 2u && state.applied ==
              ASI_V13_COLOR_CURVE_EDR,
          "failed rollback leaves the PQ curve applied");
    check(state.fail_count == 4u,
          "failed rollback advances past the backoff threshold once");
    calls = f.calls;
    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_ERR_BACKOFF,
          "failed rollback latches backoff");
    check(f.calls == calls, "latched backoff issues no further RPCs");

    /* Fail closed: a later SDR request must still restore the curve. */
    check(asi_v13_color_set(&state, false, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_OK,
          "SDR request restores the curve after failed rollback");
    check(state.applied == 0u && state.fail_count == 0u,
          "failed-rollback recovery leaves a clean SDR state");
    v13_check_restored_curve(&f, f.sdr_curve,
                             "failed-rollback recovery restores the saved SDR curve");
}

static void test_v13_color_already_pq(void)
{
    struct asi_v13_color_state state;
    struct v13_fake f;
    unsigned int i;

    memset(&state, 0, sizeof(state));
    v13_fake_init(&f);
    v13_put32(f.sdr_curve + 8u, ASI_V13_COLOR_CURVE_TYPE_PQ_EOTF);
    for (i = 0; i < 9u; i++)
        v13_put32(f.sdr_matrix + 16u + i * 4u, v13_bt2020_to_xyz_d50[i]);

    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_OK,
          "firmware already holding PQ succeeds");
    check(!f.bad && f.get_calls == 2u && f.set_calls == 0u,
          "already-PQ blocks are read but never rewritten");
    check(state.saved && !state.has_curve && !state.has_matrix &&
              state.applied == 0u,
          "already-PQ blocks are not saved as SDR");
    check(asi_v13_color_set(&state, false, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_OK,
          "SDR request after already-PQ succeeds");
    check(f.set_calls == 0u, "already-PQ SDR request writes nothing");
}

static void test_v13_color_unsupported_blocks(void)
{
    struct asi_v13_color_state state;
    struct v13_fake f;

    /* A matrix whose version word is not 1 cannot be safely saved. */
    memset(&state, 0, sizeof(state));
    v13_fake_init(&f);
    v13_put32(f.sdr_matrix, 0u);
    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_ERR_UNSUPPORTED,
          "unknown matrix version fails closed");
    check(!f.bad && f.get_calls == 2u && f.set_calls == 0u,
          "unknown matrix version causes no writes");
    check(state.saved && (state.read_mask &
                          ASI_V13_COLOR_READ_UNSUPPORTED) != 0u &&
              state.applied == 0u,
          "unsupported block is remembered, not half-applied");
    check(asi_v13_color_set(&state, false, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_OK,
          "SDR request after unsupported block is a no-op");
    check(f.set_calls == 0u, "unsupported SDR request writes nothing");
    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_ERR_UNSUPPORTED,
          "unsupported matrix stays rejected without re-reading");
    check(f.get_calls == 2u, "unsupported state is cached");

    /* Same rule for the transfer curve. */
    memset(&state, 0, sizeof(state));
    v13_fake_init(&f);
    v13_put32(f.sdr_curve, 0u);
    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_ERR_UNSUPPORTED,
          "unknown curve version fails closed");
    check(!f.bad && f.get_calls == 2u && f.set_calls == 0u,
          "unknown curve version causes no writes");
    check(state.applied == 0u, "unknown curve leaves SDR untouched");
}

static void test_v13_color_empty_blocks(void)
{
    struct asi_v13_color_state state;
    struct v13_fake f;

    memset(&state, 0, sizeof(state));
    v13_fake_init(&f);
    memset(f.sdr_curve, 0, ASI_V13_COLOR_BLOCK_SIZE);
    memset(f.sdr_matrix, 0, ASI_V13_COLOR_BLOCK_SIZE);
    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_OK && f.set_calls == 0u && state.applied == 0u,
          "empty blocks leave PQ to the surface tags");
    check(asi_v13_color_set(&state, false, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_OK && f.set_calls == 0u,
          "empty blocks have nothing to restore");

    memset(&state, 0, sizeof(state));
    v13_fake_init(&f);
    memset(f.sdr_matrix, 0, ASI_V13_COLOR_BLOCK_SIZE);
    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_OK && f.curve_sets == 1u && f.matrix_sets == 0u,
          "an installed curve is replaced beside an empty matrix");
    check(asi_v13_color_set(&state, false, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_OK && f.curve_sets == 2u && f.matrix_sets == 0u,
          "only the installed curve is restored");
}

static void test_v13_color_get_backoff(void)
{
    struct asi_v13_color_state state;
    struct v13_fake f;
    unsigned int i;

    memset(&state, 0, sizeof(state));
    v13_fake_init(&f);
    f.always_fail_get = 1;
    for (i = 0; i < ASI_V13_COLOR_MAX_FAILURES; i++)
        check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) ==
                  ASI_V13_COLOR_ERR_FIRMWARE,
              "each failing restore read is reported");
    check(f.get_calls == ASI_V13_COLOR_MAX_FAILURES && f.set_calls == 0u,
          "three failed reads latch backoff");
    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_ERR_BACKOFF,
          "fourth read is skipped by backoff");
    check(f.get_calls == ASI_V13_COLOR_MAX_FAILURES,
          "backoff issues no A120");
    check(asi_v13_color_set(&state, false, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_OK,
          "SDR request clears the read backoff");
    f.always_fail_get = 0;
    check(asi_v13_color_set(&state, true, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_OK,
          "EDR transition after read backoff retries cleanly");
    check(f.get_calls == ASI_V13_COLOR_MAX_FAILURES + 2u &&
              f.set_calls == 2u && state.applied == 3u,
          "retry re-reads both blocks and applies them");
}

static void test_v13_color_arguments(void)
{
    struct asi_v13_color_state state;
    struct v13_fake f;

    memset(&state, 0, sizeof(state));
    v13_fake_init(&f);
    check(asi_v13_color_set(NULL, true, v13_fake_rpc, &f) ==
              ASI_V13_COLOR_ERR_ARGUMENT,
          "NULL state rejected");
    check(asi_v13_color_set(&state, true, NULL, &f) ==
              ASI_V13_COLOR_ERR_ARGUMENT,
          "NULL rpc rejected");
    check(f.calls == 0u && !f.bad, "argument rejection issues no RPCs");
}

int main(void)
{
    test_version_gate();
    test_init_refuses_wrong_firmware();
    test_set_digital_out_mode();
    test_set_power_state();
    test_constant_replies();
    test_rt_bandwidth_reply();
    test_memdesc_lifecycle();
    test_piodma_map_unmap();
    test_timing_elements_parser();
    test_timing_elements_d128_result();
    test_timing_elements_d128_dynamic_fallback();
    test_prop_chunks();
    test_get_time_and_clock();
    test_mini_led_temperature();
    test_read_edt_data_echo();
    test_unknown_callback_is_counted();
    test_open_chain_success();
    test_open_chain_fails_safe_on_late_step();
    test_open_chain_fails_safe_on_boot1();
    test_reset_releases_everything();
    test_v13_color_roundtrip();
    test_v13_color_partial_read_retry();
    test_v13_color_read_transport_retry();
    test_v13_color_partial_set_retry();
    test_v13_color_matrix_rollback();
    test_v13_color_rollback_failure();
    test_v13_color_already_pq();
    test_v13_color_unsupported_blocks();
    test_v13_color_empty_blocks();
    test_v13_color_get_backoff();
    test_v13_color_arguments();
    puts("apple-dcp-iomfb: IOMFB AP-client bring-up contract passed");
    return 0;
}
