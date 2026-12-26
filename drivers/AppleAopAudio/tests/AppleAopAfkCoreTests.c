/* SPDX-License-Identifier: MIT */
/* Host tests for AppleAopAfkCore: the AOP AFK ring transport. */

#include <stdio.h>
#include <string.h>

#include "../AppleAopAfkCore.h"

static int failures;

#define check(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            failures++;                                                                  \
        }                                                                                \
    } while (0)

/* Build an INIT_RX/INIT_TX doorbell the way the coprocessor does. */
static uint64_t initrb_msg(uint32_t opcode, uint32_t blocks, uint32_t offset_blocks)
{
    return ((uint64_t)opcode << 48) | ((uint64_t)offset_blocks << 32) |
           ((uint64_t)blocks << 16);
}

static void test_doorbells(void)
{
    uint64_t msg = 0;

    check(ntasi_aop_afk_msg_opcode(ntasi_aop_afk_msg_init()) == NTASI_AOP_AFK_OPC_INIT);
    check(ntasi_aop_afk_msg_opcode(ntasi_aop_afk_msg_init_ack()) ==
          NTASI_AOP_AFK_MSG_INIT_ACK);
    check(ntasi_aop_afk_msg_opcode(ntasi_aop_afk_msg_start()) == NTASI_AOP_AFK_MSG_START);
    check(ntasi_aop_afk_msg_opcode(ntasi_aop_afk_msg_shutdown()) ==
          NTASI_AOP_AFK_MSG_SHUTDOWN);

    check(ntasi_aop_afk_msg_send(0x1234) ==
          (((uint64_t)NTASI_AOP_AFK_OPC_SEND << 48) | 0x1234ull));

    check(ntasi_aop_afk_msg_getbuf_ack(0x800000000ull, &msg) == NTASI_AOP_OK);
    check(msg == (((uint64_t)NTASI_AOP_AFK_MSG_GET_BUF_ACK << 48) | 0x800000000ull));
    check(ntasi_aop_afk_msg_opcode(msg) == NTASI_AOP_AFK_MSG_GET_BUF_ACK);

    /* A DVA that would overlap the opcode field is refused, not truncated. */
    check(ntasi_aop_afk_msg_getbuf_ack(0x1000000000000ull, &msg) == NTASI_AOP_ERR_ARGUMENT);

    /* GETBUF uses its own size expression. */
    check(ntasi_aop_afk_getbuf_size(0x0000000000200000ull) == 0x20u * 0x40u);
}

static void test_ring_parse(void)
{
    struct ntasi_aop_afk_ring ring;
    uint64_t msg;

    /*
     * A realistic shape: 0x40-byte header blocks and a 0x1000-byte data area,
     * so total = 0xc0 + 0x1000 = 0x10c0 == 67 blocks of 0x40.
     */
    msg = initrb_msg(NTASI_AOP_AFK_OPC_INIT_RX, 0x43, 0);
    check(ntasi_aop_afk_ring_parse(msg, 0x1000, 0x4000, &ring) == NTASI_AOP_OK);
    check(ring.offset == 0);
    check(ring.block_size == 0x40);
    check(ring.buf_size == 0x1000);
    check(ntasi_aop_afk_ring_bufsz_offset(&ring) == 0);
    check(ntasi_aop_afk_ring_rptr_offset(&ring) == 0x40);
    check(ntasi_aop_afk_ring_wptr_offset(&ring) == 0x80);
    check(ntasi_aop_afk_ring_data_offset(&ring) == 0xc0);

    /* A second ring further into the same allocation. */
    msg = initrb_msg(NTASI_AOP_AFK_OPC_INIT_TX, 0x43, 0x43);
    check(ntasi_aop_afk_ring_parse(msg, 0x1000, 0x4000, &ring) == NTASI_AOP_OK);
    check(ring.offset == 0x43u * 0x40u);
    check(ntasi_aop_afk_ring_data_offset(&ring) == 0x43u * 0x40u + 0xc0u);

    /* total <= bufsz cannot describe three header blocks. */
    check(ntasi_aop_afk_ring_parse(initrb_msg(0x8b, 0x40, 0), 0x1000, 0x4000, &ring) ==
          NTASI_AOP_ERR_MALFORMED);
    /* (total - bufsz) must divide by three. */
    check(ntasi_aop_afk_ring_parse(initrb_msg(0x8b, 0x42, 0), 0x1000, 0x4000, &ring) ==
          NTASI_AOP_ERR_MALFORMED);
    /* bufsz must be a whole number of blocks. */
    check(ntasi_aop_afk_ring_parse(initrb_msg(0x8b, 0x43, 0), 0x1004, 0x4000, &ring) ==
          NTASI_AOP_ERR_MALFORMED);
    /* the ring must fit inside the shared allocation. */
    check(ntasi_aop_afk_ring_parse(initrb_msg(0x8b, 0x43, 0x43), 0x1000, 0x1100, &ring) ==
          NTASI_AOP_ERR_CAPACITY);
    /* zero-length is not a ring. */
    check(ntasi_aop_afk_ring_parse(initrb_msg(0x8b, 0, 0), 0x1000, 0x4000, &ring) ==
          NTASI_AOP_ERR_MALFORMED);
}

static void test_rx_wrap_and_advance(void)
{
    struct ntasi_aop_afk_ring ring;
    uint32_t rptr = 0;

    check(ntasi_aop_afk_ring_parse(initrb_msg(0x8b, 0x43, 0), 0x1000, 0x4000, &ring) ==
          NTASI_AOP_OK);

    /* Comfortably inside the ring. */
    check(!ntasi_aop_afk_rx_rewinds(&ring, 0, 0x40));
    check(ntasi_aop_afk_rx_advance(&ring, 0, 0x40, &rptr) == NTASI_AOP_OK);
    /* align_up(0 + 16 + 0x40, 0x40) == 0x80. */
    check(rptr == 0x80);

    /* Exactly filling the tail is fine; one more byte is not. */
    check(!ntasi_aop_afk_rx_rewinds(&ring, 0x1000 - 0x40, 0x40 - NTASI_AOP_QE_SIZE));
    check(ntasi_aop_afk_rx_rewinds(&ring, 0x1000 - 0x40, 0x40 - NTASI_AOP_QE_SIZE + 1u));

    /* An advance that exactly reaches the end wraps to zero. */
    check(ntasi_aop_afk_rx_advance(&ring, 0x1000 - 0x40, 0x40 - NTASI_AOP_QE_SIZE,
                                   &rptr) == NTASI_AOP_OK);
    check(rptr == 0);

    /* Out-of-range pointers and impossible sizes are rejected. */
    check(ntasi_aop_afk_rx_advance(&ring, 0x1000, 0x10, &rptr) == NTASI_AOP_ERR_MALFORMED);
    check(ntasi_aop_afk_rx_advance(&ring, 0, 0x1000, &rptr) == NTASI_AOP_ERR_MALFORMED);
    check(ntasi_aop_afk_rx_rewinds(&ring, 0x1000, 4));
}

static void test_tx_plan(void)
{
    struct ntasi_aop_afk_ring ring;
    struct ntasi_aop_afk_tx_plan plan;

    check(ntasi_aop_afk_ring_parse(initrb_msg(0x8a, 0x43, 0), 0x1000, 0x4000, &ring) ==
          NTASI_AOP_OK);

    check(ntasi_aop_afk_tx_plan(&ring, 0, 0, 0x30, &plan) == NTASI_AOP_OK);
    check(plan.entry_offset == 0);
    check(plan.payload_offset == NTASI_AOP_QE_SIZE);
    check(!plan.rewound);
    /* align_up(0 + 16 + 0x30, 0x40) == 0x40. */
    check(plan.next_wptr == 0x40);

    check(ntasi_aop_afk_tx_plan(&ring, 0, 0x40, 0x30, &plan) == NTASI_AOP_OK);
    check(plan.entry_offset == 0x40);
    check(plan.next_wptr == 0x80);

    /*
     * Near the end of the ring the entry restarts at zero.  The reader must
     * have caught up first, otherwise the rewind would clobber unread entries;
     * aop.rs does not check that, this does.
     */
    check(ntasi_aop_afk_tx_plan(&ring, 0x1000 - 0x20, 0x1000 - 0x20, 0x30, &plan) ==
          NTASI_AOP_OK);
    check(plan.rewound);
    check(plan.entry_offset == 0);
    check(plan.next_wptr == 0x40);

    /* ... but not over an unread reader, wherever that reader happens to be. */
    check(ntasi_aop_afk_tx_plan(&ring, 0x20, 0x1000 - 0x20, 0x30, &plan) ==
          NTASI_AOP_ERR_CAPACITY);
    check(ntasi_aop_afk_tx_plan(&ring, 0, 0x1000 - 0x20, 0x30, &plan) ==
          NTASI_AOP_ERR_CAPACITY);

    /* The producer's own full test. */
    check(ntasi_aop_afk_tx_plan(&ring, 0x20, 0x18, 0x10, &plan) == NTASI_AOP_ERR_CAPACITY);

    /* An entry that could never fit. */
    check(ntasi_aop_afk_tx_plan(&ring, 0, 0, 0x1000, &plan) == NTASI_AOP_ERR_CAPACITY);
    check(ntasi_aop_afk_tx_plan(&ring, 0, 0, 0, &plan) == NTASI_AOP_ERR_ARGUMENT);
}

static void test_qe_header(void)
{
    uint8_t buf[NTASI_AOP_QE_SIZE];
    uint32_t size = 0, channel = 0, type = 0;

    check(ntasi_aop_afk_qe_pack(0x11, NTASI_AOP_EPIC_TYPE_NOTIFY, 0x68, buf,
                                sizeof(buf)) == NTASI_AOP_OK);
    check(ntasi_aop_afk_qe_parse(buf, sizeof(buf), &size, &channel, &type) == NTASI_AOP_OK);
    check(size == 0x68);
    check(channel == 0x11);
    check(type == NTASI_AOP_EPIC_TYPE_NOTIFY);

    /* Anything else is refused rather than silently consumed. */
    buf[0] = 'X';
    buf[1] = 'Y';
    buf[2] = 'Z';
    buf[3] = '!';
    check(ntasi_aop_afk_qe_parse(buf, sizeof(buf), &size, &channel, &type) ==
          NTASI_AOP_ERR_MALFORMED);

    /*
     * Both magics are accepted on receive (aop.rs:351, :366).  " POA" is a
     * big-endian FourCC stored little-endian, so it is the bytes 'A','O','P',' '.
     */
    buf[0] = 0x41;
    buf[1] = 0x4f;
    buf[2] = 0x50;
    buf[3] = 0x20;
    check(ntasi_aop_afk_qe_parse(buf, sizeof(buf), &size, &channel, &type) == NTASI_AOP_OK);
    /* ... and the packer always emits " POI", which is what aop.rs sends. */
    check(ntasi_aop_afk_qe_pack(0, 0, 1, buf, sizeof(buf)) == NTASI_AOP_OK);
    check(buf[0] == 0x49 && buf[1] == 0x4f && buf[2] == 0x50 && buf[3] == 0x20);

    check(ntasi_aop_afk_qe_pack(0, 0, 0, buf, 4) == NTASI_AOP_ERR_CAPACITY);
    check(ntasi_aop_afk_qe_parse(buf, 4, &size, &channel, &type) == NTASI_AOP_ERR_MALFORMED);
}

static void test_endpoint_handshake(void)
{
    struct ntasi_aop_afk_endpoint ep;
    struct ntasi_aop_afk_event ev;
    struct ntasi_aop_afk_ring rx, tx;

    ntasi_aop_afk_endpoint_init(&ep, 0x27);
    check(ep.state == NTASI_AOP_EP_INIT_SENT);

    check(ntasi_aop_afk_endpoint_recv(&ep, ntasi_aop_afk_msg_init(), &ev) == NTASI_AOP_OK);
    check(ev.action == NTASI_AOP_ACT_SEND_INIT_ACK);
    check(ep.state == NTASI_AOP_EP_BUF_WANTED);

    check(ntasi_aop_afk_endpoint_recv(&ep, ((uint64_t)NTASI_AOP_AFK_OPC_GET_BUF << 48) |
                                               0x00200000ull,
                                      &ev) == NTASI_AOP_OK);
    check(ev.action == NTASI_AOP_ACT_ALLOC_BUFFER);
    check(ev.param == 0x20u * 0x40u);
    check(ep.state == NTASI_AOP_EP_RINGS);

    /* A second GETBUF would strand the first allocation. */
    {
        struct ntasi_aop_afk_endpoint dup = ep;

        check(ntasi_aop_afk_endpoint_recv(
                  &dup, ((uint64_t)NTASI_AOP_AFK_OPC_GET_BUF << 48) | 0x00200000ull,
                  &ev) == NTASI_AOP_ERR_MISMATCH);
        check(dup.state == NTASI_AOP_EP_FAILED);
    }

    check(ntasi_aop_afk_endpoint_recv(&ep, initrb_msg(NTASI_AOP_AFK_OPC_INIT_RX, 0x43, 0),
                                      &ev) == NTASI_AOP_OK);
    check(ev.action == NTASI_AOP_ACT_SET_RX);
    check(ntasi_aop_afk_ring_parse(ev.param, 0x1000, 0x4000, &rx) == NTASI_AOP_OK);
    check(ntasi_aop_afk_endpoint_set_ring(&ep, true, &rx, &ev) == NTASI_AOP_OK);
    check(ev.action == NTASI_AOP_ACT_NONE); /* still waiting for TX */

    check(ntasi_aop_afk_endpoint_recv(&ep,
                                      initrb_msg(NTASI_AOP_AFK_OPC_INIT_TX, 0x43, 0x43),
                                      &ev) == NTASI_AOP_OK);
    check(ev.action == NTASI_AOP_ACT_SET_TX);
    check(ntasi_aop_afk_ring_parse(ev.param, 0x1000, 0x4000, &tx) == NTASI_AOP_OK);
    check(ntasi_aop_afk_endpoint_set_ring(&ep, false, &tx, &ev) == NTASI_AOP_OK);
    check(ev.action == NTASI_AOP_ACT_SEND_START);
    check(ep.state == NTASI_AOP_EP_STARTED);

    check(ntasi_aop_afk_endpoint_recv(&ep, ((uint64_t)NTASI_AOP_AFK_OPC_START_ACK << 48),
                                      &ev) == NTASI_AOP_OK);
    check(ep.state == NTASI_AOP_EP_RUNNING);

    check(ntasi_aop_afk_endpoint_recv(&ep, ((uint64_t)NTASI_AOP_AFK_OPC_RECV << 48),
                                      &ev) == NTASI_AOP_OK);
    check(ev.action == NTASI_AOP_ACT_DRAIN_RX);

    /* INIT_UNK is explicitly a no-op upstream. */
    check(ntasi_aop_afk_endpoint_recv(&ep, ((uint64_t)NTASI_AOP_AFK_OPC_INIT_UNK << 48),
                                      &ev) == NTASI_AOP_OK);
    check(ev.action == NTASI_AOP_ACT_NONE);

    /*
     * A sleep answer, and the start answer that follows a wake, leave a
     * running endpoint running (aop.rs sleep_answered).
     */
    check(ntasi_aop_afk_endpoint_recv(&ep, ((uint64_t)NTASI_AOP_AFK_OPC_SLEEP_ACK << 48),
                                      &ev) == NTASI_AOP_OK);
    check(ev.action == NTASI_AOP_ACT_NONE);
    check(ep.state == NTASI_AOP_EP_RUNNING);
    check(ntasi_aop_afk_endpoint_recv(&ep, ((uint64_t)NTASI_AOP_AFK_OPC_START_ACK << 48),
                                      &ev) == NTASI_AOP_OK);
    check(ev.action == NTASI_AOP_ACT_NONE);
    check(ep.state == NTASI_AOP_EP_RUNNING);

    /* An unknown opcode fails closed rather than being ignored. */
    {
        struct ntasi_aop_afk_endpoint bad = ep;

        check(ntasi_aop_afk_endpoint_recv(&bad, ((uint64_t)0x77 << 48), &ev) ==
              NTASI_AOP_ERR_MISMATCH);
        check(bad.state == NTASI_AOP_EP_FAILED);
        /* A failed endpoint refuses further traffic. */
        check(ntasi_aop_afk_endpoint_recv(&bad, ntasi_aop_afk_msg_init(), &ev) ==
              NTASI_AOP_ERR_MISMATCH);
    }

    check(ntasi_aop_afk_endpoint_recv(&ep, ((uint64_t)NTASI_AOP_AFK_OPC_SHUTDOWN_ACK << 48),
                                      &ev) == NTASI_AOP_OK);
    check(ev.action == NTASI_AOP_ACT_SHUTDOWN_DONE);
    check(ep.state == NTASI_AOP_EP_STOPPED);
}

static void test_endpoint_ring_order_independence(void)
{
    struct ntasi_aop_afk_endpoint ep;
    struct ntasi_aop_afk_event ev;
    struct ntasi_aop_afk_ring ring;

    /* TX arriving before RX must produce START just the same. */
    ntasi_aop_afk_endpoint_init(&ep, 0x27);
    check(ntasi_aop_afk_endpoint_recv(&ep, ntasi_aop_afk_msg_init(), &ev) == NTASI_AOP_OK);
    check(ntasi_aop_afk_endpoint_recv(&ep, ((uint64_t)NTASI_AOP_AFK_OPC_GET_BUF << 48) |
                                               0x00200000ull,
                                      &ev) == NTASI_AOP_OK);
    check(ntasi_aop_afk_ring_parse(initrb_msg(0x8a, 0x43, 0), 0x1000, 0x4000, &ring) ==
          NTASI_AOP_OK);
    check(ntasi_aop_afk_endpoint_set_ring(&ep, false, &ring, &ev) == NTASI_AOP_OK);
    check(ev.action == NTASI_AOP_ACT_NONE);
    /* A duplicate TX ring is refused. */
    check(ntasi_aop_afk_endpoint_set_ring(&ep, false, &ring, &ev) == NTASI_AOP_ERR_MISMATCH);
    check(ntasi_aop_afk_endpoint_set_ring(&ep, true, &ring, &ev) == NTASI_AOP_OK);
    check(ev.action == NTASI_AOP_ACT_SEND_START);
}

static void test_call_table(void)
{
    struct ntasi_aop_call_table table;
    uint16_t tag = 0;
    uint16_t tags[NTASI_AOP_MAX_CALLS];
    uint32_t retcode = 0;
    unsigned int i;

    ntasi_aop_call_table_init(&table);

    check(ntasi_aop_call_alloc(&table, NTASI_AOP_EPIC_SUBTYPE_WRAPPED_CALL, &tag) ==
          NTASI_AOP_OK);
    check(tag == 1); /* tags are 1-based; 0 means "no call" */
    check(ntasi_aop_call_complete(&table, tag, 0) == NTASI_AOP_OK);
    /* A second reply for the same tag is a protocol error. */
    check(ntasi_aop_call_complete(&table, tag, 0) == NTASI_AOP_ERR_MISMATCH);
    check(ntasi_aop_call_take(&table, tag, &retcode) == NTASI_AOP_OK);
    check(retcode == 0);
    /* The slot is free again. */
    check(ntasi_aop_call_take(&table, tag, &retcode) == NTASI_AOP_ERR_MISMATCH);

    /* Exhaustion is reported, not wrapped around. */
    ntasi_aop_call_table_init(&table);
    for (i = 0; i < NTASI_AOP_MAX_CALLS; i++) {
        check(ntasi_aop_call_alloc(&table, 0x20, &tags[i]) == NTASI_AOP_OK);
        check(tags[i] == (uint16_t)(i + 1u));
    }
    check(ntasi_aop_call_alloc(&table, 0x20, &tag) == NTASI_AOP_ERR_CAPACITY);
    check(ntasi_aop_call_release(&table, tags[3]) == NTASI_AOP_OK);
    check(ntasi_aop_call_alloc(&table, 0x20, &tag) == NTASI_AOP_OK);
    check(tag == tags[3]);

    /* Out-of-range tags: 0 and len + 1.  aop.rs:438 admits the latter. */
    check(ntasi_aop_call_complete(&table, 0, 0) == NTASI_AOP_ERR_MALFORMED);
    check(ntasi_aop_call_complete(&table, (uint16_t)(NTASI_AOP_MAX_CALLS + 1u), 0) ==
          NTASI_AOP_ERR_MALFORMED);
    check(ntasi_aop_call_take(&table, 0, &retcode) == NTASI_AOP_ERR_MALFORMED);

    /* Taking an incomplete call is refused. */
    check(ntasi_aop_call_take(&table, tags[0], &retcode) == NTASI_AOP_ERR_MISMATCH);
}

int main(void)
{
    test_doorbells();
    test_ring_parse();
    test_rx_wrap_and_advance();
    test_tx_plan();
    test_qe_header();
    test_endpoint_handshake();
    test_endpoint_ring_order_independence();
    test_call_table();

    if (failures != 0) {
        printf("apple-aop-afk-core: %d failure(s)\n", failures);
        return 1;
    }
    printf("apple-aop-afk-core: ok\n");
    return 0;
}
