/* SPDX-License-Identifier: MIT */

#include "agx_event_drain.h"

#include <limits.h>
#include <string.h>

#define NTASI_AGX_EVENT_DRAIN_PREPARED 1u
#define NTASI_AGX_EVENT_DRAIN_INTERPRETED 2u
#define NTASI_AGX_EVENT_DRAIN_ADVANCED 3u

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

static bool version_supported(const struct ntasi_agx_ver *version)
{
    return version != NULL && version_equal(version, &ntasi_agx_ver_g14x);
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

static uint32_t ring_distance(uint32_t from, uint32_t to, uint32_t count)
{
    return (uint32_t)(((uint64_t)to + (uint64_t)count - (uint64_t)from) %
                      (uint64_t)count);
}

static int expected_geometry(const struct ntasi_agx_ver *version,
                             struct ntasi_agx_ring *geometry)
{
    unsigned int subrings = 0;
    int rc;

    if (!version_supported(version))
        return NTASI_AGX_EVENT_DRAIN_ERR_VERSION;
    if (geometry == NULL)
        return NTASI_AGX_EVENT_DRAIN_ERR_ARGUMENT;
    rc = ntasi_agx_channel_geom(
        version, NTASI_AGX_CHAN_EVENT, geometry, &subrings);
    if (rc != NTASI_AGX_OK || subrings != 1u ||
        geometry->count != NTASI_AGX_EVENT_DRAIN_RING_COUNT ||
        geometry->msg_size != NTASI_AGX_EVENT_MSG_SIZE)
        return NTASI_AGX_EVENT_DRAIN_ERR_GEOMETRY;
    return NTASI_AGX_EVENT_DRAIN_OK;
}

static int validate_live(const struct ntasi_agx_event_channel_live *live,
                         const struct ntasi_agx_ring *geometry)
{
    size_t ring_extent;
    uintptr_t ring_cpu;
    uintptr_t state_cpu;
    uintptr_t stamps_cpu;
    uint64_t ring_extent_u64;

    if (live == NULL || geometry == NULL ||
        live->channel != NTASI_AGX_CHAN_EVENT ||
        live->ring.data == NULL || live->state.data == NULL ||
        live->firmware_stamps.data == NULL || geometry->count == 0 ||
        geometry->msg_size == 0 ||
        (size_t)geometry->count > SIZE_MAX / (size_t)geometry->msg_size)
        return NTASI_AGX_EVENT_DRAIN_ERR_ARGUMENT;
    ring_extent = (size_t)geometry->count * (size_t)geometry->msg_size;
    if (live->ring.size < ring_extent ||
        live->state.size < NTASI_AGX_CHANSTATE_SIZE ||
        live->firmware_stamps.size < NTASI_AGX_EVENT_ARRAY_SIZE ||
        live->ring.dva == 0 || live->state.dva == 0 ||
        live->firmware_stamps.dva == 0 ||
        (live->ring.dva & UINT64_C(7)) != 0 ||
        (live->state.dva & UINT64_C(3)) != 0 ||
        (live->firmware_stamps.dva & UINT64_C(3)) != 0)
        return NTASI_AGX_EVENT_DRAIN_ERR_ARGUMENT;

    ring_cpu = (uintptr_t)live->ring.data;
    state_cpu = (uintptr_t)live->state.data;
    stamps_cpu = (uintptr_t)live->firmware_stamps.data;
    if ((state_cpu & (uintptr_t)3u) != 0 ||
        (stamps_cpu & (uintptr_t)3u) != 0 ||
        ring_cpu > UINTPTR_MAX - ring_extent ||
        state_cpu > UINTPTR_MAX - NTASI_AGX_CHANSTATE_SIZE ||
        stamps_cpu > UINTPTR_MAX - NTASI_AGX_EVENT_ARRAY_SIZE)
        return NTASI_AGX_EVENT_DRAIN_ERR_ARGUMENT;
    ring_extent_u64 = (uint64_t)ring_extent;
    if (live->ring.dva > UINT64_MAX - ring_extent_u64 ||
        live->state.dva > UINT64_MAX - NTASI_AGX_CHANSTATE_SIZE ||
        live->firmware_stamps.dva > UINT64_MAX - NTASI_AGX_EVENT_ARRAY_SIZE ||
        ranges_overlap_uintptr(ring_cpu, ring_extent, state_cpu,
                               NTASI_AGX_CHANSTATE_SIZE) ||
        ranges_overlap_uintptr(ring_cpu, ring_extent, stamps_cpu,
                               NTASI_AGX_EVENT_ARRAY_SIZE) ||
        ranges_overlap_uintptr(state_cpu, NTASI_AGX_CHANSTATE_SIZE, stamps_cpu,
                               NTASI_AGX_EVENT_ARRAY_SIZE) ||
        ranges_overlap_u64(live->ring.dva, ring_extent_u64, live->state.dva,
                           NTASI_AGX_CHANSTATE_SIZE) ||
        ranges_overlap_u64(live->ring.dva, ring_extent_u64,
                           live->firmware_stamps.dva,
                           NTASI_AGX_EVENT_ARRAY_SIZE) ||
        ranges_overlap_u64(live->state.dva, NTASI_AGX_CHANSTATE_SIZE,
                           live->firmware_stamps.dva,
                           NTASI_AGX_EVENT_ARRAY_SIZE))
        return NTASI_AGX_EVENT_DRAIN_ERR_ARGUMENT;
    return NTASI_AGX_EVENT_DRAIN_OK;
}

static int validate_identity(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_event_channel_live *live,
    const struct ntasi_agx_event_drain_transaction *transaction,
    uint8_t expected_state, struct ntasi_agx_ring *geometry)
{
    size_t expected_offset;
    int rc;

    if (transaction == NULL || transaction->state != expected_state)
        return NTASI_AGX_EVENT_DRAIN_ERR_STATE;
    if (!version_supported(version) ||
        !version_equal(version, &transaction->version))
        return NTASI_AGX_EVENT_DRAIN_ERR_VERSION;
    rc = expected_geometry(version, geometry);
    if (rc != NTASI_AGX_EVENT_DRAIN_OK)
        return rc;
    rc = validate_live(live, geometry);
    if (rc != NTASI_AGX_EVENT_DRAIN_OK)
        return rc;
    expected_offset = (size_t)transaction->before_rptr *
                      (size_t)geometry->msg_size;
    if (transaction->channel != NTASI_AGX_CHAN_EVENT ||
        transaction->reserved[0] != 0 || transaction->reserved[1] != 0 ||
        transaction->ring_count != geometry->count ||
        transaction->message_size != geometry->msg_size ||
        transaction->before_rptr >= geometry->count ||
        transaction->before_wptr >= geometry->count ||
        transaction->before_rptr == transaction->before_wptr ||
        transaction->after_rptr !=
            ntasi_agx_ring_next(geometry, transaction->before_rptr) ||
        transaction->pending_count !=
            ring_distance(transaction->before_rptr,
                          transaction->before_wptr, geometry->count) ||
        transaction->pending_count == 0 ||
        transaction->pending_count >= geometry->count ||
        transaction->ring_was_full !=
            (transaction->pending_count == geometry->count - 1u ? 1u : 0u) ||
        transaction->entry_offset != (uint64_t)expected_offset ||
        transaction->ring_cpu != (uintptr_t)live->ring.data ||
        transaction->state_cpu != (uintptr_t)live->state.data ||
        transaction->firmware_stamps_cpu !=
            (uintptr_t)live->firmware_stamps.data ||
        transaction->ring_dva != live->ring.dva ||
        transaction->state_dva != live->state.dva ||
        transaction->firmware_stamps_dva != live->firmware_stamps.dva ||
        transaction->ring_size != live->ring.size ||
        transaction->state_size != live->state.size ||
        transaction->firmware_stamps_size != live->firmware_stamps.size)
        return NTASI_AGX_EVENT_DRAIN_ERR_STALE;
    return NTASI_AGX_EVENT_DRAIN_OK;
}

static int validate_pending_image(
    const struct ntasi_agx_event_channel_live *live,
    const struct ntasi_agx_event_drain_transaction *transaction,
    const struct ntasi_agx_ring *geometry, uint32_t expected_rptr,
    bool require_original_wptr, uint32_t *current_wptr_out)
{
    uint32_t rptr = load_u32le(
        live->state.data + NTASI_AGX_CHANSTATE_RPTR);
    uint32_t wptr = load_u32le(
        live->state.data + NTASI_AGX_CHANSTATE_WPTR);
    uint32_t current_pending;

    if (rptr >= geometry->count || wptr >= geometry->count)
        return NTASI_AGX_EVENT_DRAIN_ERR_STALE;
    if (rptr != expected_rptr)
        return NTASI_AGX_EVENT_DRAIN_ERR_STALE;
    if (require_original_wptr && wptr != transaction->before_wptr)
        return NTASI_AGX_EVENT_DRAIN_ERR_STALE;
    if (expected_rptr == transaction->before_rptr) {
        current_pending = ring_distance(rptr, wptr, geometry->count);
        if (current_pending < transaction->pending_count ||
            current_pending >= geometry->count)
            return NTASI_AGX_EVENT_DRAIN_ERR_STALE;
    }
    if (memcmp(live->ring.data + (size_t)transaction->entry_offset,
               transaction->message, transaction->message_size) != 0)
        return NTASI_AGX_EVENT_DRAIN_ERR_TAMPER;
    if (current_wptr_out != NULL)
        *current_wptr_out = wptr;
    return NTASI_AGX_EVENT_DRAIN_OK;
}

int ntasi_agx_event_drain_prepare(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_event_channel_live *live,
    struct ntasi_agx_event_drain_transaction *transaction)
{
    struct ntasi_agx_event_drain_transaction next;
    struct ntasi_agx_ring geometry;
    uint32_t rptr;
    uint32_t wptr;
    uint32_t pending;
    size_t offset;
    int rc;

    if (transaction == NULL)
        return NTASI_AGX_EVENT_DRAIN_ERR_ARGUMENT;
    rc = expected_geometry(version, &geometry);
    if (rc != NTASI_AGX_EVENT_DRAIN_OK)
        return rc;
    rc = validate_live(live, &geometry);
    if (rc != NTASI_AGX_EVENT_DRAIN_OK)
        return rc;
    rptr = load_u32le(live->state.data + NTASI_AGX_CHANSTATE_RPTR);
    wptr = load_u32le(live->state.data + NTASI_AGX_CHANSTATE_WPTR);
    if (rptr >= geometry.count || wptr >= geometry.count)
        return NTASI_AGX_EVENT_DRAIN_ERR_STALE;
    if (rptr == wptr)
        return NTASI_AGX_EVENT_DRAIN_ERR_EMPTY;
    pending = ring_distance(rptr, wptr, geometry.count);
    if (pending == 0 || pending >= geometry.count)
        return NTASI_AGX_EVENT_DRAIN_ERR_STALE;
    offset = (size_t)rptr * (size_t)geometry.msg_size;

    memset(&next, 0, sizeof(next));
    next.version = *version;
    next.ring_cpu = (uintptr_t)live->ring.data;
    next.state_cpu = (uintptr_t)live->state.data;
    next.firmware_stamps_cpu = (uintptr_t)live->firmware_stamps.data;
    next.ring_dva = live->ring.dva;
    next.state_dva = live->state.dva;
    next.firmware_stamps_dva = live->firmware_stamps.dva;
    next.ring_size = live->ring.size;
    next.state_size = live->state.size;
    next.firmware_stamps_size = live->firmware_stamps.size;
    next.entry_offset = (uint64_t)offset;
    next.ring_count = geometry.count;
    next.message_size = geometry.msg_size;
    next.before_rptr = rptr;
    next.before_wptr = wptr;
    next.after_rptr = ntasi_agx_ring_next(&geometry, rptr);
    next.pending_count = pending;
    next.channel = live->channel;
    next.ring_was_full = pending == geometry.count - 1u ? 1u : 0u;
    memcpy(next.message, live->ring.data + offset, geometry.msg_size);
    next.state = NTASI_AGX_EVENT_DRAIN_PREPARED;
    *transaction = next;
    return NTASI_AGX_EVENT_DRAIN_OK;
}

int ntasi_agx_event_drain_interpret(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_event_channel_live *live,
    struct ntasi_agx_event_drain_transaction *transaction)
{
    struct ntasi_agx_event_drain_result result;
    struct ntasi_agx_event_message decoded;
    struct ntasi_agx_ring geometry;
    uint8_t slots[NTASI_AGX_EVENT_SLOT_COUNT];
    unsigned int count;
    int rc;

    rc = validate_identity(version, live, transaction,
                           NTASI_AGX_EVENT_DRAIN_PREPARED, &geometry);
    if (rc != NTASI_AGX_EVENT_DRAIN_OK)
        return rc;
    rc = validate_pending_image(live, transaction, &geometry,
                                transaction->before_rptr, false, NULL);
    if (rc != NTASI_AGX_EVENT_DRAIN_OK)
        return rc;
    rc = ntasi_agx_decode_event_message(
        transaction->message, transaction->message_size, &decoded);
    if (rc != NTASI_AGX_OK)
        return NTASI_AGX_EVENT_DRAIN_ERR_DECODE;

    memset(&result, 0, sizeof(result));
    result.kind = decoded.kind;
    if (decoded.kind == NTASI_AGX_EVENT_FLAG) {
        count = ntasi_agx_event_flag_slots(decoded.firing, slots);
        if (count > NTASI_AGX_EVENT_DRAIN_MAX_FIRED)
            return NTASI_AGX_EVENT_DRAIN_ERR_DECODE;
        result.fired_count = count;
        for (unsigned int i = 0; i < count; i++) {
            uint8_t slot = slots[i];

            result.fired_slot[i] = slot;
            result.observed_stamp[i] = load_u32le(
                live->firmware_stamps.data +
                (size_t)slot * NTASI_AGX_EVENT_STAMP_SIZE);
        }
    } else if (decoded.kind == NTASI_AGX_EVENT_TIMEOUT) {
        result.timeout_counter = decoded.timeout_counter;
        result.timeout_unk = decoded.timeout_unk;
        result.timeout_slot = decoded.timeout_slot;
    } else if (decoded.kind == NTASI_AGX_EVENT_GROW_TVB) {
        result.grow_vm_id = decoded.grow_vm_id;
        result.grow_buffer_id = decoded.grow_buffer_id;
        result.grow_counter = decoded.grow_counter;
    } else if (decoded.kind == NTASI_AGX_EVENT_CHANNEL_ERROR) {
        if (decoded.channel_event_slot >= NTASI_AGX_EVENT_SLOT_COUNT)
            return NTASI_AGX_EVENT_DRAIN_ERR_DECODE;
        result.channel_error_type = decoded.channel_error_type;
        result.channel_pipe_type = decoded.channel_pipe_type;
        result.channel_event_slot = decoded.channel_event_slot;
        result.channel_event_value = decoded.channel_event_value;
        result.channel_observed_stamp = load_u32le(
            live->firmware_stamps.data +
            (size_t)decoded.channel_event_slot * NTASI_AGX_EVENT_STAMP_SIZE);
        result.fired_count = 1u;
        result.fired_slot[0] = (uint8_t)decoded.channel_event_slot;
        result.observed_stamp[0] = result.channel_observed_stamp;
    }
    transaction->result = result;
    transaction->state = NTASI_AGX_EVENT_DRAIN_INTERPRETED;
    return NTASI_AGX_EVENT_DRAIN_OK;
}

int ntasi_agx_event_drain_advance(
    const struct ntasi_agx_ver *version,
    struct ntasi_agx_event_channel_live *live,
    struct ntasi_agx_event_drain_transaction *transaction)
{
    struct ntasi_agx_ring geometry;
    uint32_t current_wptr;
    int rc = validate_identity(version, live, transaction,
                               NTASI_AGX_EVENT_DRAIN_INTERPRETED, &geometry);

    if (rc != NTASI_AGX_EVENT_DRAIN_OK)
        return rc;
    rc = validate_pending_image(live, transaction, &geometry,
                                transaction->before_rptr, false,
                                &current_wptr);
    if (rc != NTASI_AGX_EVENT_DRAIN_OK)
        return rc;
    store_u32le(live->state.data + NTASI_AGX_CHANSTATE_RPTR,
                transaction->after_rptr);
    transaction->published_wptr = current_wptr;
    transaction->state = NTASI_AGX_EVENT_DRAIN_ADVANCED;
    return NTASI_AGX_EVENT_DRAIN_OK;
}
int ntasi_agx_event_drain_commit(
    struct ntasi_agx_event_drain_transaction *transaction)
{
    if (transaction == NULL ||
        transaction->state != NTASI_AGX_EVENT_DRAIN_ADVANCED)
        return NTASI_AGX_EVENT_DRAIN_ERR_STATE;
    memset(transaction, 0, sizeof(*transaction));
    return NTASI_AGX_EVENT_DRAIN_OK;
}

int ntasi_agx_event_drain_abort(
    struct ntasi_agx_event_drain_transaction *transaction)
{
    if (transaction == NULL ||
        (transaction->state != NTASI_AGX_EVENT_DRAIN_PREPARED &&
         transaction->state != NTASI_AGX_EVENT_DRAIN_INTERPRETED))
        return NTASI_AGX_EVENT_DRAIN_ERR_STATE;
    memset(transaction, 0, sizeof(*transaction));
    return NTASI_AGX_EVENT_DRAIN_OK;
}
int ntasi_agx_event_drain_probe_timeout_sequence(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_event_channel_live *live,
    const struct ntasi_agx_event_drain_transaction *transaction,
    const struct ntasi_agx_event_timeout_sequence *sequence,
    enum ntasi_agx_event_timeout_probe_result *result,
    uint32_t *observed_stamp, uint8_t *reached_pipe_mask,
    uint32_t observed_pipe_stamp[NTASI_AGX_QUEUE_PIPE_COUNT])
{
    struct ntasi_agx_ring geometry;
    uint8_t fired[NTASI_AGX_EVENT_SLOT_COUNT];
    uint32_t observed = 0u;
    uint8_t reached = 0u;
    uint32_t successor_rptr;
    uint32_t pending_index;
    int rc;

    if (sequence == NULL || result == NULL || observed_stamp == NULL ||
        reached_pipe_mask == NULL || observed_pipe_stamp == NULL ||
        sequence->pipe_mask == 0u ||
        (sequence->pipe_mask &
         ~((UINT8_C(1) << NTASI_AGX_QUEUE_PIPE_COUNT) - UINT8_C(1))) != 0u ||
        sequence->timeout_pipe >= NTASI_AGX_QUEUE_PIPE_COUNT ||
        (sequence->pipe_mask &
         (uint8_t)(UINT8_C(1) << sequence->timeout_pipe)) == 0u)
        return NTASI_AGX_EVENT_DRAIN_ERR_ARGUMENT;
    for (unsigned int pipe = 0u; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        if ((sequence->pipe_mask & (uint8_t)(UINT8_C(1) << pipe)) == 0u)
            continue;
        if (sequence->event_slot[pipe] >= NTASI_AGX_EVENT_SLOT_COUNT ||
            sequence->target_stamp[pipe] == 0u ||
            (uint8_t)(sequence->target_stamp[pipe] >> 24) !=
                sequence->event_slot[pipe])
            return NTASI_AGX_EVENT_DRAIN_ERR_ARGUMENT;
        for (unsigned int prior = 0u; prior < pipe; prior++) {
            if ((sequence->pipe_mask &
                 (uint8_t)(UINT8_C(1) << prior)) != 0u &&
                sequence->event_slot[prior] == sequence->event_slot[pipe])
                return NTASI_AGX_EVENT_DRAIN_ERR_ARGUMENT;
        }
    }
    rc = validate_identity(version, live, transaction,
                           NTASI_AGX_EVENT_DRAIN_INTERPRETED, &geometry);
    if (rc != NTASI_AGX_EVENT_DRAIN_OK)
        return rc;
    if (transaction->result.kind != NTASI_AGX_EVENT_TIMEOUT ||
        transaction->result.timeout_slot !=
            (int32_t)sequence->event_slot[sequence->timeout_pipe])
        return NTASI_AGX_EVENT_DRAIN_ERR_STATE;
    rc = validate_pending_image(live, transaction, &geometry,
                                transaction->before_rptr, false, NULL);
    if (rc != NTASI_AGX_EVENT_DRAIN_OK)
        return rc;
    memset(observed_pipe_stamp, 0,
           sizeof(uint32_t) * NTASI_AGX_QUEUE_PIPE_COUNT);
    for (unsigned int pipe = 0u; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        if ((sequence->pipe_mask &
             (uint8_t)(UINT8_C(1) << pipe)) == 0u)
            continue;
        observed_pipe_stamp[pipe] = load_u32le(
            live->firmware_stamps.data +
            (size_t)sequence->event_slot[pipe] *
                NTASI_AGX_EVENT_STAMP_SIZE);
    }
    /* The platform cache/acquire barrier precedes prepare.  Require the Flag
     * to have been inside that exact prepared wptr snapshot; a producer that
     * appends after prepare is observed only after this transaction is
     * aborted and rebuilt on the next poll. */
    if (transaction->pending_count < 2u) {
        *result = NTASI_AGX_EVENT_TIMEOUT_WAIT;
        *observed_stamp = 0u;
        *reached_pipe_mask = 0u;
        return NTASI_AGX_EVENT_DRAIN_OK;
    }

    successor_rptr = transaction->after_rptr;
    for (pending_index = 1u;
         pending_index < transaction->pending_count;
         pending_index++) {
        struct ntasi_agx_event_message successor;
        unsigned int fired_count;
        bool timeout_reached = false;

        rc = ntasi_agx_decode_event_message(
            live->ring.data + (size_t)successor_rptr * geometry.msg_size,
            geometry.msg_size, &successor);
        if (rc != NTASI_AGX_OK)
            return NTASI_AGX_EVENT_DRAIN_ERR_DECODE;
        if (successor.kind != NTASI_AGX_EVENT_FLAG)
            goto mismatch;
        fired_count = ntasi_agx_event_flag_slots(successor.firing, fired);
        if (fired_count == 0u)
            goto mismatch;
        for (unsigned int i = 0u; i < fired_count; i++) {
            unsigned int pipe;
            uint32_t pipe_observed;

            for (pipe = 0u; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
                if ((sequence->pipe_mask &
                     (uint8_t)(UINT8_C(1) << pipe)) != 0u &&
                    sequence->event_slot[pipe] == fired[i])
                    break;
            }
            if (pipe == NTASI_AGX_QUEUE_PIPE_COUNT)
                goto mismatch;
            pipe_observed = observed_pipe_stamp[pipe];
            if (!ntasi_agx_stamp_reached(
                    pipe_observed, sequence->target_stamp[pipe])) {
                *result = NTASI_AGX_EVENT_TIMEOUT_WAIT;
                *observed_stamp = pipe == sequence->timeout_pipe ?
                    pipe_observed : observed;
                *reached_pipe_mask = reached;
                return NTASI_AGX_EVENT_DRAIN_OK;
            }
            reached |= (uint8_t)(UINT8_C(1) << pipe);
            if (pipe == sequence->timeout_pipe) {
                observed = pipe_observed;
                timeout_reached = true;
            }
        }
        if (timeout_reached) {
            *result = NTASI_AGX_EVENT_TIMEOUT_SUPERSEDED;
            *observed_stamp = observed;
            *reached_pipe_mask = reached;
            return NTASI_AGX_EVENT_DRAIN_OK;
        }
        successor_rptr = (successor_rptr + 1u) % geometry.count;
    }
    *result = NTASI_AGX_EVENT_TIMEOUT_WAIT;
    *observed_stamp = observed;
    *reached_pipe_mask = reached;
    return NTASI_AGX_EVENT_DRAIN_OK;

mismatch:
    *result = NTASI_AGX_EVENT_TIMEOUT_MISMATCH;
    *observed_stamp = observed;
    *reached_pipe_mask = reached;
    return NTASI_AGX_EVENT_DRAIN_OK;
}
