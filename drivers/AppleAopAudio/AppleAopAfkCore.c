/* SPDX-License-Identifier: MIT */
/*
 * AOP-flavour AFK ring transport.  See AppleAopAfkCore.h for provenance and
 * for the four ways it differs from ../AppleRtkit/AppleAfkCore.
 */

#include <string.h>

#include "AppleAopAfkCore.h"

static void put32(uint8_t *p, size_t off, uint32_t v)
{
    p[off + 0] = (uint8_t)(v & 0xffu);
    p[off + 1] = (uint8_t)((v >> 8) & 0xffu);
    p[off + 2] = (uint8_t)((v >> 16) & 0xffu);
    p[off + 3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint32_t get32(const uint8_t *p, size_t off)
{
    return (uint32_t)p[off] | ((uint32_t)p[off + 1] << 8) | ((uint32_t)p[off + 2] << 16) |
           ((uint32_t)p[off + 3] << 24);
}

static uint32_t align_up_u32(uint32_t value, uint32_t alignment)
{
    return (value + alignment - 1u) & ~(alignment - 1u);
}

/* -- doorbell codec ------------------------------------------------------ */

uint32_t ntasi_aop_afk_msg_opcode(uint64_t msg)
{
    return (uint32_t)((msg >> 48) & 0xffffu);
}

static uint64_t opcode_msg(uint32_t opcode)
{
    return (uint64_t)opcode << 48;
}

uint64_t ntasi_aop_afk_msg_init(void)
{
    return opcode_msg(NTASI_AOP_AFK_OPC_INIT);
}

uint64_t ntasi_aop_afk_msg_init_ack(void)
{
    return opcode_msg(NTASI_AOP_AFK_MSG_INIT_ACK);
}

uint64_t ntasi_aop_afk_msg_start(void)
{
    return opcode_msg(NTASI_AOP_AFK_MSG_START);
}

uint64_t ntasi_aop_afk_msg_shutdown(void)
{
    return opcode_msg(NTASI_AOP_AFK_MSG_SHUTDOWN);
}

uint64_t ntasi_aop_afk_msg_send(uint32_t wptr)
{
    return opcode_msg(NTASI_AOP_AFK_OPC_SEND) | (uint64_t)wptr;
}

int ntasi_aop_afk_msg_getbuf_ack(uint64_t dva, uint64_t *out)
{
    if (out == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    /*
     * The opcode occupies bits 63:48, so a DVA with any bit set above 47 would
     * corrupt it.  The AOP DART is a 42-bit address space, so a DVA that fails
     * this test is a bug on our side, not a hardware limit.
     */
    if ((dva & ~NTASI_AOP_AFK_DVA_MASK) != 0)
        return NTASI_AOP_ERR_ARGUMENT;

    *out = opcode_msg(NTASI_AOP_AFK_MSG_GET_BUF_ACK) | dva;
    return NTASI_AOP_OK;
}

uint32_t ntasi_aop_afk_getbuf_size(uint64_t msg)
{
    return (uint32_t)(((msg & 0xFFFF0000u) >> 16) * NTASI_AOP_AFK_RB_BLOCK_STEP);
}

/* -- ring geometry ------------------------------------------------------- */

int ntasi_aop_afk_ring_parse(uint64_t initrb_msg, uint32_t bufsz, uint32_t shared_size,
                             struct ntasi_aop_afk_ring *out)
{
    uint32_t total;
    uint32_t offset;
    uint32_t headers;
    uint32_t block_size;

    if (out == NULL)
        return NTASI_AOP_ERR_ARGUMENT;

    total = (uint32_t)(((initrb_msg >> 16) & 0xFFFFu) * NTASI_AOP_AFK_RB_BLOCK_STEP);
    offset = (uint32_t)(((initrb_msg >> 32) & 0xFFFFu) * NTASI_AOP_AFK_RB_BLOCK_STEP);

    if (total == 0 || bufsz == 0)
        return NTASI_AOP_ERR_MALFORMED;
    if (total <= bufsz)
        return NTASI_AOP_ERR_MALFORMED;

    headers = total - bufsz;
    if ((headers % 3u) != 0)
        return NTASI_AOP_ERR_MALFORMED;

    block_size = headers / 3u;
    /* Each of the three header blocks holds one u32 pointer. */
    if (block_size < sizeof(uint32_t))
        return NTASI_AOP_ERR_MALFORMED;
    /* align_up(..., block_size) requires a power of two. */
    if ((block_size & (block_size - 1u)) != 0)
        return NTASI_AOP_ERR_MALFORMED;
    /* The pointer advance is modulo bufsz after aligning to block_size. */
    if ((bufsz % block_size) != 0)
        return NTASI_AOP_ERR_MALFORMED;
    /* An entry needs its 16-byte header plus at least one payload byte. */
    if (bufsz <= NTASI_AOP_QE_SIZE)
        return NTASI_AOP_ERR_MALFORMED;

    if (offset > shared_size || total > shared_size - offset)
        return NTASI_AOP_ERR_CAPACITY;

    out->offset = offset;
    out->block_size = block_size;
    out->buf_size = bufsz;
    return NTASI_AOP_OK;
}

uint32_t ntasi_aop_afk_ring_bufsz_offset(const struct ntasi_aop_afk_ring *ring)
{
    return ring->offset;
}

uint32_t ntasi_aop_afk_ring_rptr_offset(const struct ntasi_aop_afk_ring *ring)
{
    return ring->offset + ring->block_size;
}

uint32_t ntasi_aop_afk_ring_wptr_offset(const struct ntasi_aop_afk_ring *ring)
{
    return ring->offset + ring->block_size * 2u;
}

uint32_t ntasi_aop_afk_ring_data_offset(const struct ntasi_aop_afk_ring *ring)
{
    return ring->offset + ring->block_size * 3u;
}

/* -- receive side -------------------------------------------------------- */

bool ntasi_aop_afk_rx_rewinds(const struct ntasi_aop_afk_ring *ring, uint32_t rptr,
                              uint32_t qe_size)
{
    uint32_t tail;

    if (ring == NULL)
        return false;
    if (rptr >= ring->buf_size)
        return true;
    if (ring->buf_size - rptr <= NTASI_AOP_QE_SIZE)
        return true;

    tail = ring->buf_size - rptr - NTASI_AOP_QE_SIZE;
    return qe_size > tail;
}

int ntasi_aop_afk_rx_advance(const struct ntasi_aop_afk_ring *ring, uint32_t rptr,
                             uint32_t qe_size, uint32_t *out_rptr)
{
    uint32_t end;

    if (ring == NULL || out_rptr == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (rptr >= ring->buf_size)
        return NTASI_AOP_ERR_MALFORMED;
    if (qe_size > ring->buf_size - NTASI_AOP_QE_SIZE)
        return NTASI_AOP_ERR_MALFORMED;
    if (ring->buf_size - rptr - NTASI_AOP_QE_SIZE < qe_size)
        return NTASI_AOP_ERR_MALFORMED;

    end = align_up_u32(rptr + NTASI_AOP_QE_SIZE + qe_size, ring->block_size);
    *out_rptr = end % ring->buf_size;
    return NTASI_AOP_OK;
}

/* -- transmit side ------------------------------------------------------- */

int ntasi_aop_afk_tx_plan(const struct ntasi_aop_afk_ring *ring, uint32_t rptr,
                          uint32_t wptr, uint32_t payload_len,
                          struct ntasi_aop_afk_tx_plan *out)
{
    uint32_t entry;
    uint32_t end;

    if (ring == NULL || out == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (payload_len == 0)
        return NTASI_AOP_ERR_ARGUMENT;
    if (rptr >= ring->buf_size || wptr >= ring->buf_size)
        return NTASI_AOP_ERR_MALFORMED;
    if (payload_len > ring->buf_size - NTASI_AOP_QE_SIZE)
        return NTASI_AOP_ERR_CAPACITY;

    /* The producer's own full test, aop.rs:505-508. */
    if (wptr < rptr && wptr + NTASI_AOP_QE_SIZE >= rptr)
        return NTASI_AOP_ERR_CAPACITY;

    memset(out, 0, sizeof(*out));
    entry = wptr;
    if (payload_len > ring->buf_size - wptr - NTASI_AOP_QE_SIZE) {
        entry = 0;
        out->rewound = true;
        /*
         * Rewinding past an unread reader is the one case aop.rs does not
         * check.  Refuse instead of overwriting entries the AOP has not
         * consumed: rptr == 0 means the reader is exactly where we would start.
         */
        if (rptr != 0 && rptr <= NTASI_AOP_QE_SIZE + payload_len)
            return NTASI_AOP_ERR_CAPACITY;
        if (rptr == 0 && wptr != 0)
            return NTASI_AOP_ERR_CAPACITY;
    }

    out->entry_offset = entry;
    out->payload_offset = entry + NTASI_AOP_QE_SIZE;
    end = align_up_u32(entry + NTASI_AOP_QE_SIZE + payload_len, ring->block_size);
    out->next_wptr = end % ring->buf_size;
    return NTASI_AOP_OK;
}

/* -- queue-entry header -------------------------------------------------- */

int ntasi_aop_afk_qe_pack(uint32_t channel, uint32_t type, uint32_t size, uint8_t *out,
                          size_t capacity)
{
    if (out == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (capacity < NTASI_AOP_QE_SIZE)
        return NTASI_AOP_ERR_CAPACITY;

    put32(out, NTASI_AOP_QE_OFF_MAGIC, NTASI_AOP_QE_MAGIC1);
    put32(out, NTASI_AOP_QE_OFF_SIZE, size);
    put32(out, NTASI_AOP_QE_OFF_CHANNEL, channel);
    put32(out, NTASI_AOP_QE_OFF_TYPE, type);
    return NTASI_AOP_OK;
}

int ntasi_aop_afk_qe_parse(const uint8_t *in, size_t length, uint32_t *out_size,
                           uint32_t *out_channel, uint32_t *out_type)
{
    uint32_t magic;

    if (in == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (length < NTASI_AOP_QE_SIZE)
        return NTASI_AOP_ERR_MALFORMED;

    magic = get32(in, NTASI_AOP_QE_OFF_MAGIC);
    if (magic != NTASI_AOP_QE_MAGIC1 && magic != NTASI_AOP_QE_MAGIC2)
        return NTASI_AOP_ERR_MALFORMED;

    if (out_size != NULL)
        *out_size = get32(in, NTASI_AOP_QE_OFF_SIZE);
    if (out_channel != NULL)
        *out_channel = get32(in, NTASI_AOP_QE_OFF_CHANNEL);
    if (out_type != NULL)
        *out_type = get32(in, NTASI_AOP_QE_OFF_TYPE);
    return NTASI_AOP_OK;
}

/* -- endpoint handshake -------------------------------------------------- */

void ntasi_aop_afk_endpoint_init(struct ntasi_aop_afk_endpoint *ep, uint8_t index)
{
    if (ep == NULL)
        return;

    memset(ep, 0, sizeof(*ep));
    ep->index = index;
    ep->state = NTASI_AOP_EP_INIT_SENT;
}

static void set_event(struct ntasi_aop_afk_event *out, enum ntasi_aop_afk_action action,
                      uint64_t param)
{
    out->action = action;
    out->param = param;
}

int ntasi_aop_afk_endpoint_recv(struct ntasi_aop_afk_endpoint *ep, uint64_t msg,
                                struct ntasi_aop_afk_event *out)
{
    uint32_t opcode;

    if (ep == NULL || out == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (ep->state == NTASI_AOP_EP_STOPPED || ep->state == NTASI_AOP_EP_FAILED)
        return NTASI_AOP_ERR_MISMATCH;

    set_event(out, NTASI_AOP_ACT_NONE, 0);
    opcode = ntasi_aop_afk_msg_opcode(msg);

    switch (opcode) {
    case NTASI_AOP_AFK_OPC_INIT:
        if (ep->state != NTASI_AOP_EP_INIT_SENT)
            goto fail;
        ep->state = NTASI_AOP_EP_BUF_WANTED;
        set_event(out, NTASI_AOP_ACT_SEND_INIT_ACK, 0);
        return NTASI_AOP_OK;

    case NTASI_AOP_AFK_OPC_GET_BUF: {
        uint32_t size = ntasi_aop_afk_getbuf_size(msg);

        /* A second GETBUF would strand the first allocation (aop.rs:313-320). */
        if (ep->state != NTASI_AOP_EP_BUF_WANTED)
            goto fail;
        if (size == 0)
            goto fail;
        ep->state = NTASI_AOP_EP_RINGS;
        set_event(out, NTASI_AOP_ACT_ALLOC_BUFFER, size);
        return NTASI_AOP_OK;
    }

    case NTASI_AOP_AFK_OPC_INIT_RX:
        if (ep->state != NTASI_AOP_EP_RINGS || ep->have_rx)
            goto fail;
        set_event(out, NTASI_AOP_ACT_SET_RX, msg);
        return NTASI_AOP_OK;

    case NTASI_AOP_AFK_OPC_INIT_TX:
        if (ep->state != NTASI_AOP_EP_RINGS || ep->have_tx)
            goto fail;
        set_event(out, NTASI_AOP_ACT_SET_TX, msg);
        return NTASI_AOP_OK;

    case NTASI_AOP_AFK_OPC_INIT_UNK:
        /* aop.rs:206 explicitly ignores this one. */
        return NTASI_AOP_OK;

    case NTASI_AOP_AFK_OPC_START_ACK:
        if (ep->state == NTASI_AOP_EP_STARTED)
            ep->state = NTASI_AOP_EP_RUNNING;
        return NTASI_AOP_OK;

    case NTASI_AOP_AFK_OPC_SLEEP_ACK:
        /* The sleep sequence waits on it in the pump (aop.rs sleep_answered). */
        return NTASI_AOP_OK;

    case NTASI_AOP_AFK_OPC_RECV:
        if (ep->state != NTASI_AOP_EP_STARTED && ep->state != NTASI_AOP_EP_RUNNING &&
            ep->state != NTASI_AOP_EP_STOPPING)
            goto fail;
        set_event(out, NTASI_AOP_ACT_DRAIN_RX, 0);
        return NTASI_AOP_OK;

    case NTASI_AOP_AFK_OPC_SHUTDOWN_ACK:
        ep->state = NTASI_AOP_EP_STOPPED;
        set_event(out, NTASI_AOP_ACT_SHUTDOWN_DONE, 0);
        return NTASI_AOP_OK;

    default:
        goto fail;
    }

fail:
    ep->state = NTASI_AOP_EP_FAILED;
    return NTASI_AOP_ERR_MISMATCH;
}

int ntasi_aop_afk_endpoint_set_ring(struct ntasi_aop_afk_endpoint *ep, bool is_rx,
                                    const struct ntasi_aop_afk_ring *ring,
                                    struct ntasi_aop_afk_event *out)
{
    if (ep == NULL || ring == NULL || out == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (ep->state != NTASI_AOP_EP_RINGS)
        return NTASI_AOP_ERR_MISMATCH;

    set_event(out, NTASI_AOP_ACT_NONE, 0);
    if (is_rx) {
        if (ep->have_rx)
            return NTASI_AOP_ERR_MISMATCH;
        ep->rx = *ring;
        ep->have_rx = true;
    } else {
        if (ep->have_tx)
            return NTASI_AOP_ERR_MISMATCH;
        ep->tx = *ring;
        ep->have_tx = true;
    }

    /* aop.rs sends START as soon as both rings exist, in either order. */
    if (ep->have_rx && ep->have_tx) {
        ep->state = NTASI_AOP_EP_STARTED;
        set_event(out, NTASI_AOP_ACT_SEND_START, 0);
    }
    return NTASI_AOP_OK;
}

/* -- in-flight call table ------------------------------------------------ */

void ntasi_aop_call_table_init(struct ntasi_aop_call_table *table)
{
    if (table != NULL)
        memset(table, 0, sizeof(*table));
}

int ntasi_aop_call_alloc(struct ntasi_aop_call_table *table, uint16_t subtype,
                         uint16_t *out_tag)
{
    unsigned int i;

    if (table == NULL || out_tag == NULL)
        return NTASI_AOP_ERR_ARGUMENT;

    for (i = 0; i < NTASI_AOP_MAX_CALLS; i++) {
        if (table->slots[i].in_use)
            continue;
        table->slots[i].in_use = true;
        table->slots[i].complete = false;
        table->slots[i].subtype = subtype;
        table->slots[i].retcode = 0;
        *out_tag = (uint16_t)(i + 1u);
        return NTASI_AOP_OK;
    }
    return NTASI_AOP_ERR_CAPACITY;
}

static int slot_for_tag(struct ntasi_aop_call_table *table, uint16_t tag,
                        struct ntasi_aop_call_slot **out)
{
    if (table == NULL || out == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (tag == 0 || (uint32_t)(tag - 1u) >= NTASI_AOP_MAX_CALLS)
        return NTASI_AOP_ERR_MALFORMED;

    *out = &table->slots[tag - 1u];
    if (!(*out)->in_use)
        return NTASI_AOP_ERR_MISMATCH;
    return NTASI_AOP_OK;
}

int ntasi_aop_call_complete(struct ntasi_aop_call_table *table, uint16_t tag,
                            uint32_t retcode)
{
    struct ntasi_aop_call_slot *slot = NULL;
    int rc = slot_for_tag(table, tag, &slot);

    if (rc != NTASI_AOP_OK)
        return rc;
    if (slot->complete)
        return NTASI_AOP_ERR_MISMATCH;

    slot->complete = true;
    slot->retcode = retcode;
    return NTASI_AOP_OK;
}

int ntasi_aop_call_take(struct ntasi_aop_call_table *table, uint16_t tag,
                        uint32_t *out_retcode)
{
    struct ntasi_aop_call_slot *slot = NULL;
    int rc;

    if (out_retcode == NULL)
        return NTASI_AOP_ERR_ARGUMENT;

    rc = slot_for_tag(table, tag, &slot);
    if (rc != NTASI_AOP_OK)
        return rc;
    if (!slot->complete)
        return NTASI_AOP_ERR_MISMATCH;

    *out_retcode = slot->retcode;
    memset(slot, 0, sizeof(*slot));
    return NTASI_AOP_OK;
}

int ntasi_aop_call_release(struct ntasi_aop_call_table *table, uint16_t tag)
{
    struct ntasi_aop_call_slot *slot = NULL;
    int rc = slot_for_tag(table, tag, &slot);

    if (rc != NTASI_AOP_OK)
        return rc;

    memset(slot, 0, sizeof(*slot));
    return NTASI_AOP_OK;
}
