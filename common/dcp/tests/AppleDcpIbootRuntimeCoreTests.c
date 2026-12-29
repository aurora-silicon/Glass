/* SPDX-License-Identifier: MIT */
/*
 * iBoot command/reply contract tests with a fake AFK transport.
 *
 * In particular, m1n1's afk_epic_command accepts retcode-zero write-only
 * replies with rxlen == 0, and iboot.py defines the rx header's length as
 * the total message size.  Both details are hardware-significant: POWER is
 * the first write-only command issued by AppleDisplay takeover.
 */
#include "../AppleDcpIbootRuntimeCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_BUFFER_SIZE 64u

enum fake_rx_mode {
    FAKE_RX_REPLY = 0,
    FAKE_RX_EMPTY,
    FAKE_RX_WRONG_CHANNEL,
    FAKE_RX_MALFORMED,
    FAKE_RX_ERROR,
};

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-dcp-iboot-runtime: FAIL: %s\n", what);
        exit(1);
    }
}

static void put_u32le(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

struct fixture {
    struct asi_dcp_iboot_runtime runtime;
    struct asi_dcp_afk_transport afk;
    uint8_t tx[TEST_BUFFER_SIZE];
    uint8_t rx[TEST_BUFFER_SIZE];
    uint8_t reply[NTASI_EPIC_CMD_MSG_SIZE];
    uint64_t reply_dva;
    uint32_t reply_rx_length;
    uint32_t reply_header_op;
    uint32_t reply_header_length;
    uint16_t reply_header_sequence;
    int32_t reply_retcode;
    enum fake_rx_mode rx_mode;
    int tx_status;
    int ack_status;
    int pump_status;
    unsigned int tx_count;
    unsigned int ack_count;
    unsigned int read_barriers;
    unsigned int write_barriers;
};

static struct fixture *g_fixture;

static void build_reply(struct fixture *fixture)
{
    size_t sub_base = offsetof(struct ntasi_epic_cmd_msg, sub);
    size_t cmd_base = offsetof(struct ntasi_epic_cmd_msg, cmd);
    size_t index;

    (void)ntasi_epic_cmd_pack(
        fixture->reply_header_sequence, ASI_DCP_IB_SUBTYPE, 0, 0,
        fixture->reply_dva,
        fixture->reply_rx_length, fixture->reply);
    fixture->reply[sub_base +
                   offsetof(struct ntasi_epic_sub_hdr, category)] =
        NTASI_EPIC_CAT_REPLY;
    put_u32le(fixture->reply + cmd_base +
                  offsetof(struct ntasi_epic_cmd, retcode),
              (uint32_t)fixture->reply_retcode);

    if (fixture->reply_rx_length >= ASI_DCP_IB_RXHDR_SIZE) {
        put_u32le(fixture->rx, fixture->reply_header_op);
        put_u32le(fixture->rx + 4, fixture->reply_header_length);
        for (index = ASI_DCP_IB_RXHDR_SIZE;
             index < fixture->reply_rx_length && index < sizeof(fixture->rx);
             index++) {
            fixture->rx[index] = (uint8_t)(0xa0u + index);
        }
    }
}

static int fake_pump(void *opaque)
{
    struct fixture *fixture = opaque;

    return fixture->pump_status;
}

static void fake_read_barrier(void *opaque)
{
    struct fixture *fixture = opaque;
    fixture->read_barriers++;
}

static void fake_write_barrier(void *opaque)
{
    struct fixture *fixture = opaque;
    fixture->write_barriers++;
}

static void prepare(struct fixture *fixture)
{
    static const struct asi_dcp_iboot_runtime_ops ops = {
        .pump = fake_pump,
        .read_barrier = fake_read_barrier,
        .write_barrier = fake_write_barrier,
    };

    memset(fixture, 0, sizeof(*fixture));
    fixture->afk.afk.state = NTASI_AFK_STATE_STARTED;
    fixture->runtime.afk = &fixture->afk;
    fixture->runtime.ops = ops;
    fixture->runtime.opaque = fixture;
    fixture->runtime.poll_limit = 2;
    fixture->runtime.channel = 7;
    fixture->runtime.service_ready = 1;
    fixture->runtime.buffers_ready = 1;
    fixture->runtime.tx.iova = UINT64_C(0x100000);
    fixture->runtime.tx.mapped_length = sizeof(fixture->tx);
    fixture->runtime.tx.allocation.cpu_address = fixture->tx;
    fixture->runtime.tx.allocation.size = sizeof(fixture->tx);
    fixture->runtime.rx.iova = UINT64_C(0x200000);
    fixture->runtime.rx.mapped_length = sizeof(fixture->rx);
    fixture->runtime.rx.allocation.cpu_address = fixture->rx;
    fixture->runtime.rx.allocation.size = sizeof(fixture->rx);
    fixture->reply_dva = fixture->runtime.rx.iova;
    /* EPIC hdr.seq is sender-local in Asahi. It is deliberately unrelated
     * to the first AP command's hdr.seq, which starts at zero. */
    fixture->reply_header_sequence = UINT16_C(0xa55a);
    fixture->rx_mode = FAKE_RX_REPLY;
    fixture->tx_status = NTASI_AFK_RUNTIME_OK;
    fixture->ack_status = NTASI_AFK_RUNTIME_OK;
    g_fixture = fixture;
}

/* ---- Fake dependencies used by AppleDcpIbootRuntimeCore ---- */

int asi_dcp_afk_transport_tx(
    struct asi_dcp_afk_transport *transport, uint32_t channel,
    uint32_t type, const void *payload, uint32_t payload_size)
{
    (void)transport;
    (void)payload;
    check(g_fixture != NULL, "fixture installed");
    check(channel == g_fixture->runtime.channel, "command channel");
    check(type == NTASI_EPIC_TYPE_COMMAND, "command EPIC type");
    check(payload_size == NTASI_EPIC_CMD_MSG_SIZE, "command descriptor size");
    g_fixture->tx_count++;
    build_reply(g_fixture);
    return g_fixture->tx_status;
}

int asi_dcp_afk_transport_rx_peek(
    struct asi_dcp_afk_transport *transport,
    struct ntasi_afk_runtime_entry *entry)
{
    (void)transport;
    if (g_fixture->rx_mode == FAKE_RX_ERROR) {
        return NTASI_AFK_RUNTIME_ERR_TRANSPORT;
    }
    if (g_fixture->rx_mode == FAKE_RX_EMPTY) {
        return NTASI_AFK_RUNTIME_OK;
    }
    entry->payload = g_fixture->reply;
    entry->size = g_fixture->rx_mode == FAKE_RX_MALFORMED
                      ? NTASI_EPIC_CMD_MSG_SIZE - 1u
                      : (uint32_t)sizeof(g_fixture->reply);
    entry->channel = g_fixture->runtime.channel +
                     (g_fixture->rx_mode == FAKE_RX_WRONG_CHANNEL ? 1u : 0u);
    entry->type = NTASI_EPIC_TYPE_REPLY;
    return NTASI_AFK_RUNTIME_DATA_READY;
}

int asi_dcp_afk_transport_rx_ack(struct asi_dcp_afk_transport *transport)
{
    (void)transport;
    g_fixture->ack_count++;
    return g_fixture->ack_status;
}

int ntasi_dart_handoff_map_pages(
    struct ntasi_dart_handoff_runtime *runtime,
    const uint64_t *physical_pages, size_t page_count, uint64_t *iova)
{
    (void)runtime;
    (void)physical_pages;
    (void)page_count;
    (void)iova;
    return NTASI_DART_HANDOFF_ERR_STATE;
}

int ntasi_dart_handoff_unmap(struct ntasi_dart_handoff_runtime *runtime,
                             uint64_t iova, uint64_t length)
{
    (void)runtime;
    (void)iova;
    (void)length;
    return NTASI_DART_HANDOFF_ERR_STATE;
}

int asi_dcp_service_announcement_parse(
    const uint8_t *payload, size_t payload_size,
    struct asi_dcp_service_announcement *announcement)
{
    (void)payload;
    (void)payload_size;
    (void)announcement;
    return ASI_DCP_SERVICE_ERR_WIRE;
}

static void test_no_response_zero_length(void)
{
    struct fixture fixture;
    uint8_t request[ASI_DCP_IB_SET_POWER_MSG_SIZE];

    prepare(&fixture);
    fixture.reply_rx_length = 0;
    (void)asi_dcp_ib_set_power_pack(true, request);
    check(asi_dcp_iboot_runtime_command_no_response(
              &fixture.runtime, ASI_DCP_IB_OP_SET_POWER, request,
              sizeof(request)) == ASI_DCP_IBOOT_RUNTIME_OK,
          "write-only rxlen=0 succeeds");
    check(fixture.tx_count == 1 && fixture.ack_count == 1,
          "write-only reply transmitted and acknowledged");
    check(fixture.write_barriers == 1 && fixture.read_barriers == 0,
          "zero-length reply needs no read barrier");
    check(fixture.runtime.command_active == 0 &&
              fixture.runtime.channel_dirty == 0,
          "terminal success releases reusable OOL buffers");
}

static void test_no_response_optional_header(void)
{
    struct fixture fixture;
    uint8_t request[ASI_DCP_IB_SET_POWER_MSG_SIZE];

    prepare(&fixture);
    fixture.reply_rx_length = ASI_DCP_IB_RXHDR_SIZE;
    fixture.reply_header_op = ASI_DCP_IB_OP_SET_POWER;
    fixture.reply_header_length = ASI_DCP_IB_RXHDR_SIZE;
    (void)asi_dcp_ib_set_power_pack(true, request);
    check(asi_dcp_iboot_runtime_command_no_response(
              &fixture.runtime, ASI_DCP_IB_OP_SET_POWER, request,
              sizeof(request)) == ASI_DCP_IBOOT_RUNTIME_OK,
          "write-only exact optional header succeeds");
    check(fixture.read_barriers == 1, "optional header read barrier");

    prepare(&fixture);
    fixture.reply_rx_length = ASI_DCP_IB_RXHDR_SIZE;
    fixture.reply_header_op = ASI_DCP_IB_OP_SET_SURFACE;
    fixture.reply_header_length = ASI_DCP_IB_RXHDR_SIZE;
    check(asi_dcp_iboot_runtime_command_no_response(
              &fixture.runtime, ASI_DCP_IB_OP_SET_POWER, request,
              sizeof(request)) == ASI_DCP_IBOOT_RUNTIME_ERR_PROTOCOL,
          "write-only wrong reply op rejected");

    prepare(&fixture);
    fixture.reply_rx_length = ASI_DCP_IB_RXHDR_SIZE + 1u;
    fixture.reply_header_op = ASI_DCP_IB_OP_SET_POWER;
    fixture.reply_header_length = ASI_DCP_IB_RXHDR_SIZE + 1u;
    check(asi_dcp_iboot_runtime_command_no_response(
              &fixture.runtime, ASI_DCP_IB_OP_SET_POWER, request,
              sizeof(request)) == ASI_DCP_IBOOT_RUNTIME_ERR_PROTOCOL,
          "write-only response body rejected");
}

static void test_response_total_length(void)
{
    struct fixture fixture;
    uint8_t request[ASI_DCP_IB_HDR_ONLY_MSG_SIZE];
    uint8_t response[ASI_DCP_IB_RXHDR_SIZE + ASI_DCP_GET_HPD_RESP_SIZE];
    size_t response_size = SIZE_MAX;

    prepare(&fixture);
    fixture.reply_rx_length = sizeof(response);
    fixture.reply_header_op = ASI_DCP_IB_OP_GET_HPD;
    fixture.reply_header_length = sizeof(response);
    (void)asi_dcp_ib_get_hpd_pack(request);
    check(asi_dcp_iboot_runtime_command(
              &fixture.runtime, ASI_DCP_IB_OP_GET_HPD, request,
              sizeof(request), response, sizeof(response), &response_size) ==
              ASI_DCP_IBOOT_RUNTIME_OK,
          "response with total length succeeds");
    check(response_size == sizeof(response), "complete response size");
    check(response[ASI_DCP_IB_RXHDR_SIZE] ==
              (uint8_t)(0xa0u + ASI_DCP_IB_RXHDR_SIZE),
          "response body copied");

    prepare(&fixture);
    fixture.reply_rx_length = sizeof(response);
    fixture.reply_header_op = ASI_DCP_IB_OP_GET_HPD;
    fixture.reply_header_length = ASI_DCP_GET_HPD_RESP_SIZE;
    response_size = SIZE_MAX;
    check(asi_dcp_iboot_runtime_command(
              &fixture.runtime, ASI_DCP_IB_OP_GET_HPD, request,
              sizeof(request), response, sizeof(response), &response_size) ==
              ASI_DCP_IBOOT_RUNTIME_ERR_PROTOCOL,
          "legacy body-length interpretation rejected");
    check(response_size == 0, "failed response publishes no bytes");
}

static void test_reply_descriptor_validation(void)
{
    struct fixture fixture;
    uint8_t request[ASI_DCP_IB_SET_POWER_MSG_SIZE];

    (void)asi_dcp_ib_set_power_pack(true, request);
    prepare(&fixture);
    fixture.reply_rx_length = 0;
    fixture.reply_dva = 0;
    check(asi_dcp_iboot_runtime_command_no_response(
              &fixture.runtime, ASI_DCP_IB_OP_SET_POWER, request,
              sizeof(request)) == ASI_DCP_IBOOT_RUNTIME_ERR_RANGE,
          "zero-length reply still validates RX DVA");
    check(fixture.runtime.command_active == 0 &&
              fixture.runtime.channel_dirty != 0,
          "malformed terminal descriptor poisons channel integrity");

    prepare(&fixture);
    fixture.reply_rx_length = 0;
    fixture.reply_retcode = -1;
    check(asi_dcp_iboot_runtime_command_no_response(
              &fixture.runtime, ASI_DCP_IB_OP_SET_POWER, request,
              sizeof(request)) == ASI_DCP_IBOOT_RUNTIME_ERR_FIRMWARE,
          "write-only firmware error retained");
    check(fixture.ack_count == 1, "firmware-error reply acknowledged");
    check(fixture.runtime.command_active == 0 &&
              fixture.runtime.channel_dirty == 0,
          "explicit firmware NAK releases command ownership");

    fixture.reply_retcode = 0;
    check(asi_dcp_iboot_runtime_command_no_response(
              &fixture.runtime, ASI_DCP_IB_OP_SET_POWER, request,
              sizeof(request)) == ASI_DCP_IBOOT_RUNTIME_OK,
          "explicit firmware NAK permits a clean retry");
    check(fixture.tx_count == 2,
          "firmware NAK retry emits exactly one new command");
}

static void test_timeout_blocks_buffer_reuse(void)
{
    struct fixture fixture;
    uint8_t first_request[ASI_DCP_IB_SET_POWER_MSG_SIZE];
    uint8_t second_request[ASI_DCP_IB_SET_POWER_MSG_SIZE];
    uint8_t owned_tx[TEST_BUFFER_SIZE];

    prepare(&fixture);
    fixture.rx_mode = FAKE_RX_EMPTY;
    (void)asi_dcp_ib_set_power_pack(true, first_request);
    (void)asi_dcp_ib_set_power_pack(false, second_request);
    check(asi_dcp_iboot_runtime_command_no_response(
              &fixture.runtime, ASI_DCP_IB_OP_SET_POWER, first_request,
              sizeof(first_request)) == ASI_DCP_IBOOT_RUNTIME_ERR_TIMEOUT,
          "post-submit timeout is reported");
    check(fixture.runtime.command_active == 0 &&
              fixture.runtime.channel_dirty != 0,
          "post-submit timeout retains an abandoned command owner");
    memcpy(owned_tx, fixture.tx, sizeof(owned_tx));

    check(asi_dcp_iboot_runtime_command_no_response(
              &fixture.runtime, ASI_DCP_IB_OP_SET_POWER, second_request,
              sizeof(second_request)) == ASI_DCP_IBOOT_RUNTIME_ERR_STATE,
          "dirty channel rejects a second command");
    check(fixture.tx_count == 1,
          "dirty channel blocks a second AFK descriptor");
    check(memcmp(owned_tx, fixture.tx, sizeof(owned_tx)) == 0,
          "dirty channel preserves firmware-owned TX bytes");
}

static void test_ambiguous_post_submit_errors_poison(void)
{
    struct fixture fixture;
    uint8_t request[ASI_DCP_IB_SET_POWER_MSG_SIZE];
    int status;

    (void)asi_dcp_ib_set_power_pack(true, request);

    prepare(&fixture);
    fixture.rx_mode = FAKE_RX_MALFORMED;
    status = asi_dcp_iboot_runtime_command_no_response(
        &fixture.runtime, ASI_DCP_IB_OP_SET_POWER, request,
        sizeof(request));
    check(status != ASI_DCP_IBOOT_RUNTIME_OK && fixture.tx_count == 1,
          "malformed post-submit reply fails after one TX");
    check(fixture.runtime.command_active == 0 &&
              fixture.runtime.channel_dirty != 0,
          "malformed post-submit reply poisons the channel");

    prepare(&fixture);
    fixture.rx_mode = FAKE_RX_WRONG_CHANNEL;
    status = asi_dcp_iboot_runtime_command_no_response(
        &fixture.runtime, ASI_DCP_IB_OP_SET_POWER, request,
        sizeof(request));
    check(status != ASI_DCP_IBOOT_RUNTIME_OK && fixture.tx_count == 1,
          "wrong-channel traffic cannot complete the command");
    check(fixture.runtime.command_active == 0 &&
              fixture.runtime.channel_dirty != 0,
          "unresolved command behind wrong-channel traffic poisons channel");

    prepare(&fixture);
    fixture.tx_status = NTASI_AFK_RUNTIME_ERR_TRANSPORT;
    status = asi_dcp_iboot_runtime_command_no_response(
        &fixture.runtime, ASI_DCP_IB_OP_SET_POWER, request,
        sizeof(request));
    check(status == ASI_DCP_IBOOT_RUNTIME_ERR_TRANSPORT &&
              fixture.tx_count == 1,
          "post-commit transport failure is reported");
    check(fixture.runtime.command_active == 0 &&
              fixture.runtime.channel_dirty != 0,
          "post-commit transport failure poisons channel");

    prepare(&fixture);
    fixture.rx_mode = FAKE_RX_EMPTY;
    fixture.pump_status = -1;
    status = asi_dcp_iboot_runtime_command_no_response(
        &fixture.runtime, ASI_DCP_IB_OP_SET_POWER, request,
        sizeof(request));
    check(status == ASI_DCP_IBOOT_RUNTIME_ERR_TRANSPORT &&
              fixture.tx_count == 1,
          "post-submit pump failure is reported");
    check(fixture.runtime.command_active == 0 &&
              fixture.runtime.channel_dirty != 0,
          "post-submit pump failure poisons channel");

    prepare(&fixture);
    fixture.rx_mode = FAKE_RX_ERROR;
    status = asi_dcp_iboot_runtime_command_no_response(
        &fixture.runtime, ASI_DCP_IB_OP_SET_POWER, request,
        sizeof(request));
    check(status == ASI_DCP_IBOOT_RUNTIME_ERR_PROTOCOL &&
              fixture.tx_count == 1,
          "post-submit RX failure is reported");
    check(fixture.runtime.command_active == 0 &&
              fixture.runtime.channel_dirty != 0,
          "post-submit RX failure poisons channel");

    prepare(&fixture);
    fixture.reply_rx_length = 0;
    fixture.ack_status = NTASI_AFK_RUNTIME_ERR_TRANSPORT;
    status = asi_dcp_iboot_runtime_command_no_response(
        &fixture.runtime, ASI_DCP_IB_OP_SET_POWER, request,
        sizeof(request));
    check(status == ASI_DCP_IBOOT_RUNTIME_ERR_PROTOCOL &&
              fixture.tx_count == 1 && fixture.ack_count == 1,
          "reply ACK failure is reported");
    check(fixture.runtime.command_active == 0 &&
              fixture.runtime.channel_dirty != 0,
          "reply ACK failure retains channel ownership");
}

static void test_physical_quiesce_clears_command_owner(void)
{
    struct fixture fixture;

    prepare(&fixture);
    fixture.runtime.command_active = 1;
    fixture.runtime.channel_dirty = 1;
    fixture.runtime.firmware_has_buffers = 1;
    check(asi_dcp_iboot_runtime_mark_firmware_quiesced(
              &fixture.runtime) == ASI_DCP_IBOOT_RUNTIME_OK,
          "physical quiesce accepted");
    check(fixture.runtime.command_active == 0 &&
              fixture.runtime.channel_dirty == 0,
          "physical quiesce clears active and abandoned command ownership");
    check(fixture.runtime.firmware_has_buffers == 0 &&
              fixture.runtime.firmware_quiesced != 0,
          "physical quiesce clears firmware buffer ownership");
}

int main(void)
{
    test_no_response_zero_length();
    test_no_response_optional_header();
    test_response_total_length();
    test_reply_descriptor_validation();
    test_timeout_blocks_buffer_reuse();
    test_ambiguous_post_submit_errors_poison();
    test_physical_quiesce_clears_command_owner();
    printf("apple-dcp-iboot-runtime: PASS\n");
    return 0;
}
