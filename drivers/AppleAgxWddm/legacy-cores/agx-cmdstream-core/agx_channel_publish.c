/* SPDX-License-Identifier: MIT */

#include "agx_channel_publish.h"

#include "agx_event_backing.h"
#include "agx_queue.h"
#include "agx_queue_backing.h"

#include <limits.h>
#include <string.h>

#define NTASI_AGX_CHANNEL_PUBLISH_PREPARED 1u
#define NTASI_AGX_CHANNEL_PUBLISH_WRITTEN 2u
#define NTASI_AGX_CHANNEL_PUBLISH_ADVANCED 3u

static uint32_t load_u32le(const uint8_t *p)
{
    return *(const volatile uint32_t *)(const void *)p;
}

static void store_u32le(uint8_t *p, uint32_t value)
{
    *(volatile uint32_t *)(void *)p = value;
}

static bool version_equal(const struct ntasi_agx_ver *a,
                          const struct ntasi_agx_ver *b)
{
    return a->gen == b->gen && a->x == b->x &&
           a->fw_major == b->fw_major && a->fw_minor == b->fw_minor;
}

static bool ranges_overlap_uintptr(uintptr_t a, size_t a_size,
                                   uintptr_t b, size_t b_size)
{
    return a < b + b_size && b < a + a_size;
}

static bool ranges_overlap_u64(uint64_t a, uint64_t a_size,
                               uint64_t b, uint64_t b_size)
{
    return a < b + b_size && b < a + a_size;
}

static int validate_publication(
    const struct ntasi_agx_run_cmdqueue_publication *publication)
{
    if (publication == NULL || publication->token == 0 ||
        publication->queue_id == 0 ||
        publication->queue_id > NTASI_AGX_QUEUE_MAX_LOGICAL ||
        publication->queue_generation == 0 ||
        publication->pipe >= NTASI_AGX_CHANNEL_PUBLISH_PIPE_COUNT ||
        publication->priority >= NTASI_AGX_CHANNEL_PUBLISH_PRIORITY_COUNT ||
        publication->reserved != 0 || publication->cmdqueue_dva == 0 ||
        (publication->cmdqueue_dva & UINT64_C(7)) != 0 ||
        publication->head >= NTASI_AGX_G14X_WQ_ENTRY_COUNT ||
        publication->event_number >= NTASI_AGX_EVENT_SLOT_COUNT)
        return NTASI_AGX_CHANNEL_PUBLISH_ERR_ARGUMENT;
    return NTASI_AGX_CHANNEL_PUBLISH_OK;
}

static int expected_geometry(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_run_cmdqueue_publication *publication,
    unsigned int *channel_out, struct ntasi_agx_ring *geometry_out)
{
    unsigned int channel;
    unsigned int subrings = 0;
    int rc;

    if (version == NULL || channel_out == NULL || geometry_out == NULL)
        return NTASI_AGX_CHANNEL_PUBLISH_ERR_ARGUMENT;
    rc = validate_publication(publication);
    if (rc != NTASI_AGX_CHANNEL_PUBLISH_OK)
        return rc;
    channel = (unsigned int)publication->priority *
                  NTASI_AGX_CHANNEL_PUBLISH_PIPE_COUNT +
              (unsigned int)publication->pipe;
    if (channel > NTASI_AGX_CHAN_CL3)
        return NTASI_AGX_CHANNEL_PUBLISH_ERR_GEOMETRY;
    rc = ntasi_agx_channel_geom(version, channel, geometry_out, &subrings);
    if (rc != NTASI_AGX_OK || subrings != 1u ||
        geometry_out->count != 0x100u || geometry_out->msg_size == 0 ||
        geometry_out->msg_size > NTASI_AGX_CHANNEL_PUBLISH_MAX_MESSAGE_SIZE)
        return NTASI_AGX_CHANNEL_PUBLISH_ERR_GEOMETRY;
    *channel_out = channel;
    return NTASI_AGX_CHANNEL_PUBLISH_OK;
}

static int validate_live(
    const struct ntasi_agx_pipe_channel_live *live,
    unsigned int channel, const struct ntasi_agx_ring *geometry)
{
    size_t ring_extent;
    uintptr_t ring_cpu;
    uintptr_t state_cpu;
    uint64_t ring_extent_u64;

    if (live == NULL || geometry == NULL || live->channel != channel ||
        live->ring.data == NULL || live->state.data == NULL ||
        geometry->count == 0 || geometry->msg_size == 0 ||
        (size_t)geometry->count > SIZE_MAX / (size_t)geometry->msg_size)
        return NTASI_AGX_CHANNEL_PUBLISH_ERR_ARGUMENT;
    ring_extent = (size_t)geometry->count * (size_t)geometry->msg_size;
    if (live->ring.size < ring_extent ||
        live->state.size < NTASI_AGX_CHANSTATE_SIZE ||
        live->ring.dva == 0 || live->state.dva == 0 ||
        (live->ring.dva & UINT64_C(7)) != 0 ||
        (live->state.dva & UINT64_C(3)) != 0)
        return NTASI_AGX_CHANNEL_PUBLISH_ERR_ARGUMENT;

    ring_cpu = (uintptr_t)live->ring.data;
    state_cpu = (uintptr_t)live->state.data;
    if ((state_cpu & (uintptr_t)3u) != 0 ||
        ring_cpu > UINTPTR_MAX - ring_extent ||
        state_cpu > UINTPTR_MAX - NTASI_AGX_CHANSTATE_SIZE)
        return NTASI_AGX_CHANNEL_PUBLISH_ERR_ARGUMENT;
    ring_extent_u64 = (uint64_t)ring_extent;
    if (live->ring.dva > UINT64_MAX - ring_extent_u64 ||
        live->state.dva > UINT64_MAX - NTASI_AGX_CHANSTATE_SIZE ||
        ranges_overlap_uintptr(ring_cpu, ring_extent, state_cpu,
                               NTASI_AGX_CHANSTATE_SIZE) ||
        ranges_overlap_u64(live->ring.dva, ring_extent_u64,
                           live->state.dva, NTASI_AGX_CHANSTATE_SIZE))
        return NTASI_AGX_CHANNEL_PUBLISH_ERR_ARGUMENT;
    return NTASI_AGX_CHANNEL_PUBLISH_OK;
}

static int pack_message(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_run_cmdqueue_publication *publication,
    const struct ntasi_agx_ring *geometry,
    uint8_t message[NTASI_AGX_CHANNEL_PUBLISH_MAX_MESSAGE_SIZE])
{
    size_t length = NTASI_AGX_CHANNEL_PUBLISH_MAX_MESSAGE_SIZE;
    int rc;

    memset(message, 0, NTASI_AGX_CHANNEL_PUBLISH_MAX_MESSAGE_SIZE);
    rc = ntasi_agx_pack_run_cmdqueue(
        version, publication->pipe, publication->cmdqueue_dva,
        publication->head, publication->event_number,
        publication->new_queue, message, &length);
    if (rc != NTASI_AGX_OK || length != (size_t)geometry->msg_size)
        return NTASI_AGX_CHANNEL_PUBLISH_ERR_PACK;
    return NTASI_AGX_CHANNEL_PUBLISH_OK;
}

int ntasi_agx_channel_publish_prepare(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_run_cmdqueue_publication *publication,
    const struct ntasi_agx_pipe_channel_live *live,
    struct ntasi_agx_channel_publish_transaction *transaction)
{
    struct ntasi_agx_channel_publish_transaction next;
    struct ntasi_agx_ring geometry;
    unsigned int channel;
    uint32_t rptr;
    uint32_t wptr;
    uint32_t next_wptr;
    size_t entry_offset;
    int rc;

    if (transaction == NULL)
        return NTASI_AGX_CHANNEL_PUBLISH_ERR_ARGUMENT;
    rc = expected_geometry(version, publication, &channel, &geometry);
    if (rc != NTASI_AGX_CHANNEL_PUBLISH_OK)
        return rc;
    rc = validate_live(live, channel, &geometry);
    if (rc != NTASI_AGX_CHANNEL_PUBLISH_OK)
        return rc;
    rptr = load_u32le(live->state.data + NTASI_AGX_CHANSTATE_RPTR);
    wptr = load_u32le(live->state.data + NTASI_AGX_CHANSTATE_WPTR);
    if (rptr >= geometry.count || wptr >= geometry.count)
        return NTASI_AGX_CHANNEL_PUBLISH_ERR_STALE;
    next_wptr = ntasi_agx_ring_next(&geometry, wptr);
    if (next_wptr == rptr)
        return NTASI_AGX_CHANNEL_PUBLISH_ERR_FULL;
    entry_offset = (size_t)wptr * (size_t)geometry.msg_size;

    memset(&next, 0, sizeof(next));
    rc = pack_message(version, publication, &geometry, next.after_message);
    if (rc != NTASI_AGX_CHANNEL_PUBLISH_OK)
        return rc;
    memcpy(next.before_message, live->ring.data + entry_offset,
           geometry.msg_size);
    next.token = publication->token;
    next.cmdqueue_dva = publication->cmdqueue_dva;
    next.ring_dva = live->ring.dva;
    next.state_dva = live->state.dva;
    next.ring_cpu = (uintptr_t)live->ring.data;
    next.state_cpu = (uintptr_t)live->state.data;
    next.ring_size = live->ring.size;
    next.state_size = live->state.size;
    next.entry_offset = (uint64_t)entry_offset;
    next.queue_id = publication->queue_id;
    next.queue_generation = publication->queue_generation;
    next.head = publication->head;
    next.event_number = publication->event_number;
    next.ring_count = geometry.count;
    next.message_size = geometry.msg_size;
    next.before_rptr = rptr;
    next.before_wptr = wptr;
    next.after_wptr = next_wptr;
    next.channel = channel;
    next.version = *version;
    next.pipe = publication->pipe;
    next.priority = publication->priority;
    next.new_queue = publication->new_queue ? 1u : 0u;
    next.state = NTASI_AGX_CHANNEL_PUBLISH_PREPARED;
    *transaction = next;
    return NTASI_AGX_CHANNEL_PUBLISH_OK;
}

static int validate_transaction(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_run_cmdqueue_publication *publication,
    const struct ntasi_agx_channel_publish_transaction *transaction,
    uint8_t expected_state, struct ntasi_agx_ring *geometry_out)
{
    uint8_t expected_message[NTASI_AGX_CHANNEL_PUBLISH_MAX_MESSAGE_SIZE];
    unsigned int channel;
    uint32_t expected_after_wptr;
    size_t expected_offset;
    size_t i;
    int rc;

    if (transaction == NULL || geometry_out == NULL ||
        transaction->state != expected_state)
        return NTASI_AGX_CHANNEL_PUBLISH_ERR_STATE;
    if (version == NULL || !version_equal(version, &transaction->version))
        return NTASI_AGX_CHANNEL_PUBLISH_ERR_STALE;
    rc = expected_geometry(version, publication, &channel, geometry_out);
    if (rc != NTASI_AGX_CHANNEL_PUBLISH_OK)
        return rc;
    expected_after_wptr = ntasi_agx_ring_next(
        geometry_out, transaction->before_wptr);
    expected_offset = (size_t)transaction->before_wptr *
                      (size_t)geometry_out->msg_size;
    if (transaction->token != publication->token ||
        transaction->queue_id != publication->queue_id ||
        transaction->queue_generation != publication->queue_generation ||
        transaction->cmdqueue_dva != publication->cmdqueue_dva ||
        transaction->head != publication->head ||
        transaction->event_number != publication->event_number ||
        transaction->pipe != publication->pipe ||
        transaction->priority != publication->priority ||
        transaction->new_queue != (publication->new_queue ? 1u : 0u) ||
        transaction->channel != channel ||
        transaction->ring_count != geometry_out->count ||
        transaction->message_size != geometry_out->msg_size ||
        transaction->before_rptr >= geometry_out->count ||
        transaction->before_wptr >= geometry_out->count ||
        transaction->after_wptr != expected_after_wptr ||
        transaction->after_wptr == transaction->before_rptr ||
        transaction->entry_offset != (uint64_t)expected_offset)
        return NTASI_AGX_CHANNEL_PUBLISH_ERR_STALE;
    rc = pack_message(version, publication, geometry_out, expected_message);
    if (rc != NTASI_AGX_CHANNEL_PUBLISH_OK)
        return rc;
    if (memcmp(transaction->after_message, expected_message,
               NTASI_AGX_CHANNEL_PUBLISH_MAX_MESSAGE_SIZE) != 0)
        return NTASI_AGX_CHANNEL_PUBLISH_ERR_STALE;
    for (i = (size_t)transaction->message_size;
         i < NTASI_AGX_CHANNEL_PUBLISH_MAX_MESSAGE_SIZE; i++)
        if (transaction->before_message[i] != 0)
            return NTASI_AGX_CHANNEL_PUBLISH_ERR_STALE;
    return NTASI_AGX_CHANNEL_PUBLISH_OK;
}

static int validate_live_identity(
    const struct ntasi_agx_pipe_channel_live *live,
    const struct ntasi_agx_channel_publish_transaction *transaction,
    const struct ntasi_agx_ring *geometry)
{
    int rc = validate_live(live, transaction->channel, geometry);

    if (rc != NTASI_AGX_CHANNEL_PUBLISH_OK)
        return rc;
    if (transaction->ring_cpu != (uintptr_t)live->ring.data ||
        transaction->state_cpu != (uintptr_t)live->state.data ||
        transaction->ring_size != live->ring.size ||
        transaction->state_size != live->state.size ||
        transaction->ring_dva != live->ring.dva ||
        transaction->state_dva != live->state.dva)
        return NTASI_AGX_CHANNEL_PUBLISH_ERR_STALE;
    return NTASI_AGX_CHANNEL_PUBLISH_OK;
}

static int validate_image(
    const struct ntasi_agx_pipe_channel_live *live,
    const struct ntasi_agx_channel_publish_transaction *transaction,
    const struct ntasi_agx_ring *geometry,
    const uint8_t *message, uint32_t wptr)
{
    uint32_t rptr = load_u32le(
        live->state.data + NTASI_AGX_CHANSTATE_RPTR);
    uint32_t live_wptr = load_u32le(
        live->state.data + NTASI_AGX_CHANSTATE_WPTR);
    uint32_t consumed;
    uint32_t available;

    if (geometry == NULL || rptr >= geometry->count)
        return NTASI_AGX_CHANNEL_PUBLISH_ERR_STALE;
    /* rptr belongs to firmware and may consume older messages while the host
     * flushes queue/channel backing.  Accept that one-way progress up to the
     * host's prior wptr; crossing it would mean firmware consumed the staged,
     * not-yet-doorbelled message and rollback is no longer safe. */
    consumed = rptr >= transaction->before_rptr
                   ? rptr - transaction->before_rptr
                   : geometry->count - transaction->before_rptr + rptr;
    available = transaction->before_wptr >= transaction->before_rptr
                    ? transaction->before_wptr - transaction->before_rptr
                    : geometry->count - transaction->before_rptr +
                          transaction->before_wptr;
    if (consumed > available || live_wptr != wptr ||
        memcmp(live->ring.data + (size_t)transaction->entry_offset,
               message, transaction->message_size) != 0)
        return NTASI_AGX_CHANNEL_PUBLISH_ERR_STALE;
    return NTASI_AGX_CHANNEL_PUBLISH_OK;
}

int ntasi_agx_channel_publish_write(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_run_cmdqueue_publication *publication,
    struct ntasi_agx_pipe_channel_live *live,
    struct ntasi_agx_channel_publish_transaction *transaction)
{
    struct ntasi_agx_ring geometry;
    int rc = validate_transaction(
        version, publication, transaction, NTASI_AGX_CHANNEL_PUBLISH_PREPARED,
        &geometry);

    if (rc != NTASI_AGX_CHANNEL_PUBLISH_OK)
        return rc;
    rc = validate_live_identity(live, transaction, &geometry);
    if (rc != NTASI_AGX_CHANNEL_PUBLISH_OK)
        return rc;
    rc = validate_image(live, transaction, &geometry,
                        transaction->before_message,
                        transaction->before_wptr);
    if (rc != NTASI_AGX_CHANNEL_PUBLISH_OK)
        return rc;
    memcpy(live->ring.data + (size_t)transaction->entry_offset,
           transaction->after_message, transaction->message_size);
    transaction->state = NTASI_AGX_CHANNEL_PUBLISH_WRITTEN;
    return NTASI_AGX_CHANNEL_PUBLISH_OK;
}

int ntasi_agx_channel_publish_advance(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_run_cmdqueue_publication *publication,
    struct ntasi_agx_pipe_channel_live *live,
    struct ntasi_agx_channel_publish_transaction *transaction)
{
    struct ntasi_agx_ring geometry;
    int rc = validate_transaction(
        version, publication, transaction, NTASI_AGX_CHANNEL_PUBLISH_WRITTEN,
        &geometry);

    if (rc != NTASI_AGX_CHANNEL_PUBLISH_OK)
        return rc;
    rc = validate_live_identity(live, transaction, &geometry);
    if (rc != NTASI_AGX_CHANNEL_PUBLISH_OK)
        return rc;
    rc = validate_image(live, transaction, &geometry,
                        transaction->after_message,
                        transaction->before_wptr);
    if (rc != NTASI_AGX_CHANNEL_PUBLISH_OK)
        return rc;
    store_u32le(live->state.data + NTASI_AGX_CHANSTATE_WPTR,
                transaction->after_wptr);
    transaction->state = NTASI_AGX_CHANNEL_PUBLISH_ADVANCED;
    return NTASI_AGX_CHANNEL_PUBLISH_OK;
}

int ntasi_agx_channel_publish_rollback(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_run_cmdqueue_publication *publication,
    struct ntasi_agx_pipe_channel_live *live,
    struct ntasi_agx_channel_publish_transaction *transaction)
{
    struct ntasi_agx_ring geometry;
    uint8_t state;
    uint32_t expected_wptr;
    int rc;

    if (transaction == NULL)
        return NTASI_AGX_CHANNEL_PUBLISH_ERR_STATE;
    state = transaction->state;
    if (state != NTASI_AGX_CHANNEL_PUBLISH_WRITTEN &&
        state != NTASI_AGX_CHANNEL_PUBLISH_ADVANCED)
        return NTASI_AGX_CHANNEL_PUBLISH_ERR_STATE;
    rc = validate_transaction(version, publication, transaction, state,
                              &geometry);
    if (rc != NTASI_AGX_CHANNEL_PUBLISH_OK)
        return rc;
    rc = validate_live_identity(live, transaction, &geometry);
    if (rc != NTASI_AGX_CHANNEL_PUBLISH_OK)
        return rc;
    expected_wptr = state == NTASI_AGX_CHANNEL_PUBLISH_ADVANCED ?
                        transaction->after_wptr : transaction->before_wptr;
    rc = validate_image(live, transaction, &geometry,
                        transaction->after_message,
                        expected_wptr);
    if (rc != NTASI_AGX_CHANNEL_PUBLISH_OK)
        return rc;
    if (state == NTASI_AGX_CHANNEL_PUBLISH_ADVANCED)
        store_u32le(live->state.data + NTASI_AGX_CHANSTATE_WPTR,
                    transaction->before_wptr);
    memcpy(live->ring.data + (size_t)transaction->entry_offset,
           transaction->before_message, transaction->message_size);
    transaction->state = NTASI_AGX_CHANNEL_PUBLISH_PREPARED;
    return NTASI_AGX_CHANNEL_PUBLISH_OK;
}

int ntasi_agx_channel_publish_commit(
    struct ntasi_agx_channel_publish_transaction *transaction)
{
    if (transaction == NULL ||
        transaction->state != NTASI_AGX_CHANNEL_PUBLISH_ADVANCED)
        return NTASI_AGX_CHANNEL_PUBLISH_ERR_STATE;
    memset(transaction, 0, sizeof(*transaction));
    return NTASI_AGX_CHANNEL_PUBLISH_OK;
}

int ntasi_agx_channel_publish_abort(
    struct ntasi_agx_channel_publish_transaction *transaction)
{
    if (transaction == NULL ||
        transaction->state != NTASI_AGX_CHANNEL_PUBLISH_PREPARED)
        return NTASI_AGX_CHANNEL_PUBLISH_ERR_STATE;
    memset(transaction, 0, sizeof(*transaction));
    return NTASI_AGX_CHANNEL_PUBLISH_OK;
}
