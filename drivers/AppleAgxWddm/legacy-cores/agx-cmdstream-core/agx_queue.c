/* SPDX-License-Identifier: MIT */
#include "agx_queue.h"

#include "agx_cmdstream.h"

#include <string.h>

static struct ntasi_agx_queue_state *get_queue(struct ntasi_agx_queue_store *store,
                                                uint32_t queue_id)
{
    if (store == NULL || queue_id == 0 || queue_id > NTASI_AGX_QUEUE_MAX_LOGICAL)
        return NULL;
    if (!store->queues[queue_id - 1u].in_use)
        return NULL;
    return &store->queues[queue_id - 1u];
}

static const struct ntasi_agx_queue_state *get_queue_const(
    const struct ntasi_agx_queue_store *store, uint32_t queue_id)
{
    if (store == NULL || queue_id == 0 ||
        queue_id > NTASI_AGX_QUEUE_MAX_LOGICAL)
        return NULL;
    if (!store->queues[queue_id - 1u].in_use)
        return NULL;
    return &store->queues[queue_id - 1u];
}

static struct ntasi_agx_queue_record *get_record(struct ntasi_agx_queue_store *store,
                                                  uint64_t token, uint32_t *index_out)
{
    uint32_t i;

    if (store == NULL || token == 0)
        return NULL;
    for (i = 0; i < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; i++) {
        if (store->records[i].state != NTASI_AGX_QUEUE_RECORD_FREE &&
            store->records[i].token == token) {
            if (index_out != NULL)
                *index_out = i;
            return &store->records[i];
        }
    }
    return NULL;
}

static uint32_t ring_advance(uint32_t start, uint32_t count, uint32_t ring_count)
{
    return (uint32_t)(((uint64_t)start + (uint64_t)count) % ring_count);
}

static uint32_t stamp_advance(uint32_t stamp, uint32_t count)
{
    while (count-- != 0)
        stamp = ntasi_agx_stamp_next(stamp);
    return stamp;
}

static bool sync_valid(const struct ntasi_agx_queue_sync *sync)
{
    if (sync->handle == 0)
        return false;
    if (sync->kind == NTASI_AGX_QUEUE_SYNC_BINARY)
        return sync->point == 0;
    return sync->kind == NTASI_AGX_QUEUE_SYNC_TIMELINE;
}

static uint64_t allocate_token(struct ntasi_agx_queue_store *store)
{
    uint64_t token = store->next_token++;

    if (token == 0)
        token = store->next_token++;
    if (store->next_token == 0)
        store->next_token = 1;
    return token;
}

static int allocate_slot(struct ntasi_agx_queue_store *store, uint32_t queue_id,
                         uint32_t generation, uint8_t pipe, uint8_t *slot_out)
{
    uint32_t i;
    uint32_t best = NTASI_AGX_QUEUE_EVENT_SLOTS;
    uint64_t best_age = UINT64_MAX;

    /* Token pass: the same (queue, pipe) gets its previous slot back, with
     * its stamp continuity intact -- Asahi's slotalloc token reuse. */
    for (i = 0; i < NTASI_AGX_QUEUE_EVENT_SLOTS; i++) {
        struct ntasi_agx_queue_slot_state *slot = &store->slots[i];

        if (slot->in_use || slot->freed_seq == 0)
            continue;
        if (slot->owner_queue_id == queue_id && slot->owner_pipe == pipe) {
            best = i;
            break;
        }
    }
    /* Cold pass: otherwise take the LEAST recently freed free slot.
     * Never-freed slots (freed_seq 0) are coldest of all and preserve the
     * old lowest-index-first behavior on a fresh store. */
    if (best == NTASI_AGX_QUEUE_EVENT_SLOTS) {
        for (i = 0; i < NTASI_AGX_QUEUE_EVENT_SLOTS; i++) {
            struct ntasi_agx_queue_slot_state *slot = &store->slots[i];

            if (slot->in_use)
                continue;
            if (slot->freed_seq < best_age) {
                best_age = slot->freed_seq;
                best = i;
            }
        }
    }
    if (best == NTASI_AGX_QUEUE_EVENT_SLOTS)
        return NTASI_AGX_QUEUE_ERR_NO_SPACE;
    {
        struct ntasi_agx_queue_slot_state *slot = &store->slots[best];

        slot->in_use = true;
        slot->queue_id = queue_id;
        slot->queue_generation = generation;
        slot->pipe = pipe;
        slot->owner_queue_id = queue_id;
        slot->owner_pipe = pipe;
    }
    *slot_out = (uint8_t)best;
    return NTASI_AGX_QUEUE_OK;
}

static void release_slot(struct ntasi_agx_queue_store *store, uint8_t slot_index)
{
    struct ntasi_agx_queue_slot_state *slot;

    if (slot_index >= NTASI_AGX_QUEUE_EVENT_SLOTS)
        return;
    slot = &store->slots[slot_index];
    slot->in_use = false;
    slot->queue_id = 0;
    slot->queue_generation = 0;
    slot->pipe = 0;
    /* owner_queue_id/owner_pipe survive: they are the reuse token. */
    slot->freed_seq = ++store->release_counter;
}

static void release_idle_slots(struct ntasi_agx_queue_store *store,
                               struct ntasi_agx_queue_state *queue)
{
    uint32_t pipe;

    if (queue->prepared_record != NTASI_AGX_QUEUE_NO_RECORD)
        return;
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        struct ntasi_agx_queue_pipe_state *p = &queue->pipes[pipe];

        if (p->pending_commands != 0 || p->pending_events != 0 ||
            p->event_slot == NTASI_AGX_QUEUE_NO_SLOT)
            continue;
        release_slot(store, p->event_slot);
        p->event_slot = NTASI_AGX_QUEUE_NO_SLOT;
        /* The event is idle, not the WorkQueue. Linux Asahi drops
         * WorkQueueInner::event here but never resets WorkQueueInner::new;
         * RunWorkQueueMsg.is_new is true exactly once for the lifetime of the
         * persistent QueueInfo. Re-registering the same QueueInfo after every
         * idle outcome leaks firmware queue-registration state and eventually
         * leaves a later pipe-channel message published but unconsumed. */
    }
}

static void clear_record(struct ntasi_agx_queue_record *record)
{
    memset(record, 0, sizeof(*record));
    record->state = NTASI_AGX_QUEUE_RECORD_FREE;
}

void ntasi_agx_queue_store_init(struct ntasi_agx_queue_store *store)
{
    uint32_t i;

    if (store == NULL)
        return;
    memset(store, 0, sizeof(*store));
    for (i = 0; i < NTASI_AGX_QUEUE_EVENT_SLOTS; i++)
        store->slots[i].last_stamp = ntasi_agx_stamp_init((uint8_t)i);
    store->next_token = 1;
}

int ntasi_agx_queue_create(struct ntasi_agx_queue_store *store, uint32_t queue_id,
                           uint32_t ring_count, uint32_t *out_generation)
{
    struct ntasi_agx_queue_state *queue;
    uint32_t generation;
    uint32_t pipe;

    if (store == NULL || out_generation == NULL || queue_id == 0 ||
        queue_id > NTASI_AGX_QUEUE_MAX_LOGICAL || ring_count < 2)
        return NTASI_AGX_QUEUE_ERR_ARGUMENT;
    queue = &store->queues[queue_id - 1u];
    if (queue->in_use)
        return NTASI_AGX_QUEUE_ERR_BUSY;

    generation = queue->generation + 1u;
    if (generation == 0)
        generation = 1;
    memset(queue, 0, sizeof(*queue));
    queue->in_use = true;
    queue->generation = generation;
    queue->prepared_record = NTASI_AGX_QUEUE_NO_RECORD;
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        queue->pipes[pipe].ring_count = ring_count;
        queue->pipes[pipe].event_slot = NTASI_AGX_QUEUE_NO_SLOT;
        queue->pipes[pipe].is_new = true;
    }
    *out_generation = generation;
    return NTASI_AGX_QUEUE_OK;
}

int ntasi_agx_queue_destroy(struct ntasi_agx_queue_store *store, uint32_t queue_id)
{
    struct ntasi_agx_queue_state *queue = get_queue(store, queue_id);
    int rc;

    if (queue == NULL)
        return NTASI_AGX_QUEUE_ERR_NOT_FOUND;
    rc = ntasi_agx_queue_can_destroy(store, queue_id);
    if (rc != NTASI_AGX_QUEUE_OK)
        return rc;
    release_idle_slots(store, queue);
    queue->in_use = false;
    queue->faulted = false;
    return NTASI_AGX_QUEUE_OK;
}

int ntasi_agx_queue_can_destroy(
    const struct ntasi_agx_queue_store *store, uint32_t queue_id)
{
    const struct ntasi_agx_queue_state *queue =
        get_queue_const(store, queue_id);
    uint32_t pipe;

    if (queue == NULL)
        return NTASI_AGX_QUEUE_ERR_NOT_FOUND;
    if (queue->live_records != 0 ||
        queue->prepared_record != NTASI_AGX_QUEUE_NO_RECORD)
        return NTASI_AGX_QUEUE_ERR_BUSY;
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++)
        if (queue->pipes[pipe].pending_commands != 0 ||
            queue->pipes[pipe].pending_events != 0)
            return NTASI_AGX_QUEUE_ERR_BUSY;
    return NTASI_AGX_QUEUE_OK;
}

int ntasi_agx_queue_destroy_blockers(
    const struct ntasi_agx_queue_store *store, uint32_t queue_id,
    uint32_t *out_live_records, uint32_t *out_prepared_record,
    uint32_t *out_pending_commands, uint32_t *out_pending_events)
{
    const struct ntasi_agx_queue_state *queue =
        get_queue_const(store, queue_id);
    uint32_t pipe;
    uint32_t commands = 0;
    uint32_t events = 0;

    if (queue == NULL)
        return NTASI_AGX_QUEUE_ERR_NOT_FOUND;
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        commands += queue->pipes[pipe].pending_commands;
        events += queue->pipes[pipe].pending_events;
    }
    if (out_live_records != NULL)
        *out_live_records = queue->live_records;
    if (out_prepared_record != NULL)
        *out_prepared_record = queue->prepared_record;
    if (out_pending_commands != NULL)
        *out_pending_commands = commands;
    if (out_pending_events != NULL)
        *out_pending_events = events;
    return NTASI_AGX_QUEUE_OK;
}
int ntasi_agx_queue_resume_after_halt(
    struct ntasi_agx_queue_store *store, uint32_t queue_id)
{
    struct ntasi_agx_queue_state *queue = get_queue(store, queue_id);
    uint32_t pipe;

    if (queue == NULL)
        return NTASI_AGX_QUEUE_ERR_NOT_FOUND;
    if (!queue->faulted)
        return NTASI_AGX_QUEUE_ERR_BAD_STATE;
    if (queue->prepared_record != NTASI_AGX_QUEUE_NO_RECORD ||
        queue->live_records != 0)
        return NTASI_AGX_QUEUE_ERR_BUSY;
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        const struct ntasi_agx_queue_pipe_state *p = &queue->pipes[pipe];

        if (p->pending_commands != 0 || p->pending_events != 0 ||
            p->event_slot != NTASI_AGX_QUEUE_NO_SLOT)
            return NTASI_AGX_QUEUE_ERR_BUSY;
    }

    /* queue_fail() already invalidated every event owner and advanced each
     * freed slot through the last published stamp.  Preserve both that stamp
     * continuity and each pipe's current wptr: the retained firmware ring was
     * not recreated, so starting at zero would overwrite commands firmware
     * can still name after resume. */
    queue->faulted = false;
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++)
        queue->pipes[pipe].is_new = true;
    return NTASI_AGX_QUEUE_OK;
}

int ntasi_agx_queue_prepare(struct ntasi_agx_queue_store *store, uint32_t queue_id,
                            const uint32_t command_count[NTASI_AGX_QUEUE_PIPE_COUNT],
                            const uint32_t event_count[NTASI_AGX_QUEUE_PIPE_COUNT],
                            const struct ntasi_agx_queue_sync *out_syncs,
                            uint32_t out_sync_count,
                            struct ntasi_agx_queue_reservation *out_reservation)
{
    struct ntasi_agx_queue_state *queue;
    struct ntasi_agx_queue_record *record = NULL;
    uint8_t allocated_slots[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint32_t allocated_count = 0;
    uint32_t record_index = 0;
    uint32_t pipe;
    uint32_t i;
    uint32_t slots_needed = 0;
    uint32_t slots_available = 0;
    uint8_t pipe_mask = 0;
    bool prior_event_valid[2] = {false, false};
    uint8_t prior_event_slot[2] = {
        NTASI_AGX_QUEUE_NO_SLOT, NTASI_AGX_QUEUE_NO_SLOT};
    uint32_t prior_event_stamp[2] = {0, 0};

    if (store == NULL || command_count == NULL || event_count == NULL ||
        out_reservation == NULL ||
        out_sync_count > NTASI_AGX_QUEUE_MAX_OUT_SYNCS ||
        (out_sync_count != 0 && out_syncs == NULL))
        return NTASI_AGX_QUEUE_ERR_ARGUMENT;
    queue = get_queue(store, queue_id);
    if (queue == NULL)
        return NTASI_AGX_QUEUE_ERR_NOT_FOUND;
    if (queue->faulted)
        return NTASI_AGX_QUEUE_ERR_FAULTED;
    if (queue->prepared_record != NTASI_AGX_QUEUE_NO_RECORD)
        return NTASI_AGX_QUEUE_ERR_BUSY;

    for (i = 0; i < out_sync_count; i++) {
        if (!sync_valid(&out_syncs[i]))
            return NTASI_AGX_QUEUE_ERR_ARGUMENT;
    }
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        const struct ntasi_agx_queue_pipe_state *p = &queue->pipes[pipe];
        uint32_t free_entries;

        if (command_count[pipe] == 0) {
            if (event_count[pipe] != 0)
                return NTASI_AGX_QUEUE_ERR_ARGUMENT;
            continue;
        }
        if (event_count[pipe] == 0 || event_count[pipe] > command_count[pipe])
            return NTASI_AGX_QUEUE_ERR_ARGUMENT;
        pipe_mask |= (uint8_t)(1u << pipe);
        if (p->event_slot == NTASI_AGX_QUEUE_NO_SLOT)
            slots_needed++;
        free_entries = p->ring_count - p->pending_commands - 1u;
        if (command_count[pipe] > free_entries ||
            p->pending_events >= NTASI_AGX_QUEUE_MAX_BUSY_STAMPS ||
            event_count[pipe] >=
                NTASI_AGX_QUEUE_MAX_BUSY_STAMPS - p->pending_events)
            return NTASI_AGX_QUEUE_ERR_BUSY;
    }
    if (pipe_mask == 0)
        return NTASI_AGX_QUEUE_ERR_ARGUMENT;

    /* Snapshot dependencies before allocating any destination slot for this
     * reservation. A newly acquired compute/fragment slot is not a prior
     * event and must never satisfy barrier index zero. */
    for (i = 0; i < 2; i++) {
        uint32_t source_pipe = i == 0 ? 1u : 2u;
        const struct ntasi_agx_queue_pipe_state *source =
            &queue->pipes[source_pipe];

        if (source->event_slot != NTASI_AGX_QUEUE_NO_SLOT) {
            prior_event_valid[i] = true;
            prior_event_slot[i] = source->event_slot;
            prior_event_stamp[i] = source->submitted_stamp;
        }
    }

    for (i = 0; i < NTASI_AGX_QUEUE_EVENT_SLOTS; i++) {
        if (!store->slots[i].in_use)
            slots_available++;
    }
    if (slots_needed > slots_available)
        return NTASI_AGX_QUEUE_ERR_NO_SPACE;

    for (record_index = 0; record_index < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; record_index++) {
        if (store->records[record_index].state == NTASI_AGX_QUEUE_RECORD_FREE) {
            record = &store->records[record_index];
            break;
        }
    }
    if (record == NULL)
        return NTASI_AGX_QUEUE_ERR_NO_SPACE;

    /* Acquire every needed event slot before mutating the record. */
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        struct ntasi_agx_queue_pipe_state *p = &queue->pipes[pipe];
        int rc;

        if ((pipe_mask & (1u << pipe)) == 0 || p->event_slot != NTASI_AGX_QUEUE_NO_SLOT)
            continue;
        rc = allocate_slot(store, queue_id, queue->generation, (uint8_t)pipe,
                           &allocated_slots[allocated_count]);
        /* The free-slot preflight above and single-threaded/externally locked
         * contract make failure impossible here.  Retain rollback anyway so
         * future allocator changes cannot leak partial ownership. */
        if (rc != NTASI_AGX_QUEUE_OK) {
            uint32_t rollback_pipe;
            while (allocated_count != 0)
                release_slot(store, allocated_slots[--allocated_count]);
            for (rollback_pipe = 0; rollback_pipe < NTASI_AGX_QUEUE_PIPE_COUNT;
                 rollback_pipe++) {
                struct ntasi_agx_queue_pipe_state *rollback = &queue->pipes[rollback_pipe];
                if (rollback->pending_commands == 0 && rollback->is_new)
                    rollback->event_slot = NTASI_AGX_QUEUE_NO_SLOT;
            }
            return rc;
        }
        p->event_slot = allocated_slots[allocated_count++];
        p->submitted_stamp = store->slots[p->event_slot].last_stamp;
        p->completed_stamp = p->submitted_stamp;
        /* Reacquiring an Event slot does not recreate the persistent
         * WorkQueue/QueueInfo. Preserve is_new=false after the first accepted
         * RunWorkQueueMsg, matching Asahi WorkQueue::new_job()/run(). */
    }

    clear_record(record);
    record->state = NTASI_AGX_QUEUE_RECORD_PREPARED;
    record->token = allocate_token(store);
    record->queue_id = queue_id;
    record->queue_generation = queue->generation;
    record->pipe_mask = pipe_mask;
    record->fault = NTASI_AGX_QUEUE_FAULT_NONE;
    record->out_sync_count = out_sync_count;
    if (out_sync_count != 0)
        memcpy(record->out_syncs, out_syncs, out_sync_count * sizeof(*out_syncs));

    memset(out_reservation, 0, sizeof(*out_reservation));
    out_reservation->token = record->token;
    out_reservation->queue_id = queue_id;
    out_reservation->queue_generation = queue->generation;
    out_reservation->pipe_mask = pipe_mask;
    for (i = 0; i < 2; i++) {
        out_reservation->prior_event_valid[i] = prior_event_valid[i];
        out_reservation->prior_event_slot[i] = prior_event_slot[i];
        out_reservation->prior_event_stamp[i] = prior_event_stamp[i];
    }
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        struct ntasi_agx_queue_pipe_state *p = &queue->pipes[pipe];

        out_reservation->event_slot[pipe] = NTASI_AGX_QUEUE_NO_SLOT;
        if ((pipe_mask & (1u << pipe)) == 0)
            continue;
        record->command_count[pipe] = command_count[pipe];
        record->event_count[pipe] = event_count[pipe];
        record->start_wptr[pipe] = p->wptr;
        record->end_wptr[pipe] = ring_advance(p->wptr, command_count[pipe], p->ring_count);
        record->start_stamp[pipe] = p->submitted_stamp;
        record->target_stamp[pipe] = stamp_advance(p->submitted_stamp, event_count[pipe]);
        record->start_event_seq[pipe] = p->event_seq;
        out_reservation->event_slot[pipe] = p->event_slot;
        out_reservation->command_count[pipe] = record->command_count[pipe];
        out_reservation->event_count[pipe] = record->event_count[pipe];
        out_reservation->start_wptr[pipe] = record->start_wptr[pipe];
        out_reservation->end_wptr[pipe] = record->end_wptr[pipe];
        out_reservation->start_stamp[pipe] = record->start_stamp[pipe];
        out_reservation->target_stamp[pipe] = record->target_stamp[pipe];
        out_reservation->start_event_seq[pipe] = record->start_event_seq[pipe];
        if (p->is_new)
            out_reservation->new_pipe_mask |= (uint8_t)(1u << pipe);
    }
    queue->prepared_record = record_index;
    queue->live_records++;
    return NTASI_AGX_QUEUE_OK;
}

int ntasi_agx_queue_query_prior_events(
    const struct ntasi_agx_queue_store *store, uint32_t queue_id,
    bool out_prior_event_valid[2])
{
    const struct ntasi_agx_queue_state *queue;
    uint32_t i;

    if (store == NULL || out_prior_event_valid == NULL)
        return NTASI_AGX_QUEUE_ERR_ARGUMENT;
    queue = get_queue_const(store, queue_id);
    if (queue == NULL)
        return NTASI_AGX_QUEUE_ERR_NOT_FOUND;
    if (queue->faulted)
        return NTASI_AGX_QUEUE_ERR_FAULTED;
    for (i = 0; i < 2; i++) {
        uint32_t source_pipe = i == 0 ? 1u : 2u;

        out_prior_event_valid[i] =
            queue->pipes[source_pipe].event_slot !=
            NTASI_AGX_QUEUE_NO_SLOT;
    }
    return NTASI_AGX_QUEUE_OK;
}

int ntasi_agx_queue_arm(struct ntasi_agx_queue_store *store, uint64_t token)
{
    struct ntasi_agx_queue_record *record = get_record(store, token, NULL);

    if (record == NULL)
        return NTASI_AGX_QUEUE_ERR_NOT_FOUND;
    if (record->state != NTASI_AGX_QUEUE_RECORD_PREPARED)
        return NTASI_AGX_QUEUE_ERR_BAD_STATE;
    record->state = NTASI_AGX_QUEUE_RECORD_ARMED;
    return NTASI_AGX_QUEUE_OK;
}

int ntasi_agx_queue_unarm_retained(struct ntasi_agx_queue_store *store,
                                   uint64_t token)
{
    struct ntasi_agx_queue_record *record = get_record(store, token, NULL);

    if (record == NULL)
        return NTASI_AGX_QUEUE_ERR_NOT_FOUND;
    if (record->state != NTASI_AGX_QUEUE_RECORD_ARMED)
        return NTASI_AGX_QUEUE_ERR_BAD_STATE;
    /* This primitive is exclusively for callers whose output references were
     * retained before queue arm and remain owned by a higher-level scheduler.
     * No queue/channel pointer or transport visibility may exist yet. */
    record->state = NTASI_AGX_QUEUE_RECORD_PREPARED;
    return NTASI_AGX_QUEUE_OK;
}
int ntasi_agx_queue_abort(struct ntasi_agx_queue_store *store, uint64_t token)
{
    struct ntasi_agx_queue_record *record;
    struct ntasi_agx_queue_state *queue;
    uint32_t record_index;

    record = get_record(store, token, &record_index);
    if (record == NULL)
        return NTASI_AGX_QUEUE_ERR_NOT_FOUND;
    if (record->state != NTASI_AGX_QUEUE_RECORD_PREPARED)
        return NTASI_AGX_QUEUE_ERR_BAD_STATE;
    queue = get_queue(store, record->queue_id);
    if (queue == NULL || queue->generation != record->queue_generation ||
        queue->prepared_record != record_index)
        return NTASI_AGX_QUEUE_ERR_STALE;

    queue->prepared_record = NTASI_AGX_QUEUE_NO_RECORD;
    queue->live_records--;
    clear_record(record);
    release_idle_slots(store, queue);
    return NTASI_AGX_QUEUE_OK;
}

int ntasi_agx_queue_publish(struct ntasi_agx_queue_store *store, uint64_t token)
{
    struct ntasi_agx_queue_record *record;
    struct ntasi_agx_queue_state *queue;
    uint32_t record_index;
    uint32_t pipe;

    record = get_record(store, token, &record_index);
    if (record == NULL)
        return NTASI_AGX_QUEUE_ERR_NOT_FOUND;
    if (record->state != NTASI_AGX_QUEUE_RECORD_ARMED)
        return NTASI_AGX_QUEUE_ERR_BAD_STATE;
    queue = get_queue(store, record->queue_id);
    if (queue == NULL || queue->generation != record->queue_generation ||
        queue->prepared_record != record_index)
        return NTASI_AGX_QUEUE_ERR_STALE;
    if (queue->faulted)
        return NTASI_AGX_QUEUE_ERR_FAULTED;

    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        struct ntasi_agx_queue_pipe_state *p = &queue->pipes[pipe];

        if ((record->pipe_mask & (1u << pipe)) == 0)
            continue;
        p->wptr = record->end_wptr[pipe];
        p->pending_commands += record->command_count[pipe];
        p->pending_events += record->event_count[pipe];
        p->submitted_stamp = record->target_stamp[pipe];
        p->event_seq += record->event_count[pipe];
        p->is_new = false;
    }
    queue->prepared_record = NTASI_AGX_QUEUE_NO_RECORD;
    record->state = NTASI_AGX_QUEUE_RECORD_PUBLISHED;
    return NTASI_AGX_QUEUE_OK;
}

static void fail_record(struct ntasi_agx_queue_state *queue,
                        struct ntasi_agx_queue_record *record,
                        enum ntasi_agx_queue_fault fault)
{
    uint32_t pipe;

    if (record->state == NTASI_AGX_QUEUE_RECORD_PUBLISHED) {
        for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
            struct ntasi_agx_queue_pipe_state *p = &queue->pipes[pipe];

            if ((record->pipe_mask & (1u << pipe)) == 0 ||
                (record->pipe_done_mask & (1u << pipe)) != 0)
                continue;
            if (p->pending_commands >= record->command_count[pipe])
                p->pending_commands -= record->command_count[pipe];
            else
                p->pending_commands = 0;
            if (p->pending_events >= record->event_count[pipe])
                p->pending_events -= record->event_count[pipe];
            else
                p->pending_events = 0;
            record->pipe_done_mask |= (uint8_t)(1u << pipe);
        }
    }
    record->fault = fault;
    record->state = NTASI_AGX_QUEUE_RECORD_FAILED;
}

int ntasi_agx_queue_fail(struct ntasi_agx_queue_store *store, uint32_t queue_id,
                         enum ntasi_agx_queue_fault fault)
{
    struct ntasi_agx_queue_state *queue = get_queue(store, queue_id);
    uint32_t i;
    uint32_t pipe;

    if (queue == NULL)
        return NTASI_AGX_QUEUE_ERR_NOT_FOUND;
    if (fault == NTASI_AGX_QUEUE_FAULT_NONE || fault > NTASI_AGX_QUEUE_FAULT_INVALID_STAMP)
        return NTASI_AGX_QUEUE_ERR_ARGUMENT;

    queue->faulted = true;
    for (i = 0; i < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; i++) {
        struct ntasi_agx_queue_record *record = &store->records[i];

        if (record->state == NTASI_AGX_QUEUE_RECORD_FREE || record->queue_id != queue_id ||
            record->queue_generation != queue->generation)
            continue;
        if (record->state == NTASI_AGX_QUEUE_RECORD_PREPARED) {
            queue->prepared_record = NTASI_AGX_QUEUE_NO_RECORD;
            queue->live_records--;
            clear_record(record);
        } else if (record->state == NTASI_AGX_QUEUE_RECORD_ARMED) {
            queue->prepared_record = NTASI_AGX_QUEUE_NO_RECORD;
            fail_record(queue, record, fault);
        } else if (record->state == NTASI_AGX_QUEUE_RECORD_PUBLISHED) {
            fail_record(queue, record, fault);
        }
    }

    /* Invalidate ownership immediately so a late IRQ cannot retire failed
     * work after the slot has been reassigned.  Advance the reuse baseline
     * through every stamp that was published, including work that never
     * completed.  A late IRQ from this generation is then at-or-behind the
     * next owner's baseline and cannot complete its first submission. */
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        struct ntasi_agx_queue_pipe_state *p = &queue->pipes[pipe];

        if (p->event_slot != NTASI_AGX_QUEUE_NO_SLOT) {
            store->slots[p->event_slot].last_stamp = p->submitted_stamp;
            release_slot(store, p->event_slot);
            p->event_slot = NTASI_AGX_QUEUE_NO_SLOT;
        }
        p->pending_commands = 0;
        p->pending_events = 0;
        p->is_new = true;
    }
    return NTASI_AGX_QUEUE_OK;
}

int ntasi_agx_queue_channel_error(
    struct ntasi_agx_queue_store *store, uint8_t event_slot,
    uint32_t observed_stamp, uint32_t event_value,
    enum ntasi_agx_queue_fault fault)
{
    struct ntasi_agx_queue_slot_state *slot;
    struct ntasi_agx_queue_state *queue;
    struct ntasi_agx_queue_pipe_state *pipe_state;
    uint32_t i;

    if (store == NULL || event_slot >= NTASI_AGX_QUEUE_EVENT_SLOTS ||
        fault == NTASI_AGX_QUEUE_FAULT_NONE ||
        fault > NTASI_AGX_QUEUE_FAULT_INVALID_STAMP)
        return NTASI_AGX_QUEUE_ERR_ARGUMENT;
    slot = &store->slots[event_slot];
    if (!slot->in_use || slot->queue_id == 0 ||
        slot->queue_id > NTASI_AGX_QUEUE_MAX_LOGICAL ||
        slot->pipe >= NTASI_AGX_QUEUE_PIPE_COUNT)
        return NTASI_AGX_QUEUE_ERR_STALE;
    queue = &store->queues[slot->queue_id - 1u];
    if (!queue->in_use || queue->faulted ||
        queue->generation != slot->queue_generation)
        return NTASI_AGX_QUEUE_ERR_FAULTED;
    pipe_state = &queue->pipes[slot->pipe];
    if (pipe_state->event_slot != event_slot)
        return NTASI_AGX_QUEUE_ERR_STALE;
    if (!ntasi_agx_stamp_reached(pipe_state->submitted_stamp,
                                 observed_stamp) ||
        !ntasi_agx_stamp_reached(pipe_state->submitted_stamp,
                                 event_value))
        return NTASI_AGX_QUEUE_ERR_STALE;

    /* Asahi calls WorkQueue::signal() before marking the failing range. The
     * event-channel stamp is the same shared notification value, so reuse the
     * normal completion primitive to retire any work already observed. */
    if (ntasi_agx_queue_complete_slot(store, event_slot, observed_stamp) !=
        NTASI_AGX_QUEUE_OK)
        return NTASI_AGX_QUEUE_ERR_STALE;
    pipe_state = &queue->pipes[slot->pipe];

    /* A duplicate or an error value already covered by the observed stamp is
     * harmless. Keep the queue live and avoid replaying failed outcomes. */
    if (ntasi_agx_stamp_reached(pipe_state->completed_stamp, event_value))
        return NTASI_AGX_QUEUE_OK;

    for (i = 0; i < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; i++) {
        struct ntasi_agx_queue_record *record = &store->records[i];
        uint8_t pipe_bit = (uint8_t)(1u << slot->pipe);

        if ((record->state != NTASI_AGX_QUEUE_RECORD_ARMED &&
             record->state != NTASI_AGX_QUEUE_RECORD_PUBLISHED) ||
            record->queue_id != slot->queue_id ||
            record->queue_generation != slot->queue_generation ||
            (record->pipe_mask & pipe_bit) == 0 ||
            (record->pipe_done_mask & pipe_bit) != 0 ||
            !ntasi_agx_stamp_reached(event_value,
                                     record->target_stamp[slot->pipe]))
            continue;
        if (record->state == NTASI_AGX_QUEUE_RECORD_ARMED &&
            queue->prepared_record != NTASI_AGX_QUEUE_NO_RECORD)
            queue->prepared_record = NTASI_AGX_QUEUE_NO_RECORD;
        fail_record(queue, record, fault);
    }

    /* The reported error value is now the logical completion boundary for
     * this pipe. Later Flag messages can still advance it to later work after
     * firmware consumes RecoverChannel. */
    pipe_state->completed_stamp = event_value;
    /* If the queue becomes idle after its failed outcome is consumed, the
     * event slot may be reused. Preserve the full error boundary, not merely
     * the last successfully observed stamp, so a late Event message from this
     * generation cannot retire the next owner's first submission. */
    slot->last_stamp = event_value;
    return NTASI_AGX_QUEUE_OK;
}

void ntasi_agx_queue_fail_all(struct ntasi_agx_queue_store *store,
                              enum ntasi_agx_queue_fault fault)
{
    uint32_t queue_id;

    if (store == NULL || fault == NTASI_AGX_QUEUE_FAULT_NONE ||
        fault > NTASI_AGX_QUEUE_FAULT_INVALID_STAMP)
        return;
    for (queue_id = 1; queue_id <= NTASI_AGX_QUEUE_MAX_LOGICAL; queue_id++) {
        if (store->queues[queue_id - 1u].in_use)
            (void)ntasi_agx_queue_fail(store, queue_id, fault);
    }
}

int ntasi_agx_queue_complete_slot(struct ntasi_agx_queue_store *store, uint8_t event_slot,
                                  uint32_t observed_stamp)
{
    struct ntasi_agx_queue_slot_state *slot;
    struct ntasi_agx_queue_state *queue;
    struct ntasi_agx_queue_pipe_state *pipe_state;
    uint32_t i;
    uint8_t pipe_bit;

    if (store == NULL || event_slot >= NTASI_AGX_QUEUE_EVENT_SLOTS)
        return NTASI_AGX_QUEUE_ERR_ARGUMENT;
    slot = &store->slots[event_slot];
    if (!slot->in_use)
        return NTASI_AGX_QUEUE_ERR_STALE;
    queue = get_queue(store, slot->queue_id);
    if (queue == NULL || queue->generation != slot->queue_generation ||
        slot->pipe >= NTASI_AGX_QUEUE_PIPE_COUNT)
        return NTASI_AGX_QUEUE_ERR_STALE;
    if (queue->faulted)
        return NTASI_AGX_QUEUE_ERR_FAULTED;
    pipe_state = &queue->pipes[slot->pipe];
    if (pipe_state->event_slot != event_slot)
        return NTASI_AGX_QUEUE_ERR_STALE;

    if (ntasi_agx_stamp_reached(pipe_state->completed_stamp, observed_stamp))
        return NTASI_AGX_QUEUE_OK; /* duplicate or stale stamp */
    if (!ntasi_agx_stamp_reached(pipe_state->submitted_stamp, observed_stamp)) {
        (void)ntasi_agx_queue_fail(store, slot->queue_id,
                                   NTASI_AGX_QUEUE_FAULT_INVALID_STAMP);
        return NTASI_AGX_QUEUE_ERR_FAULTED;
    }

    pipe_state->completed_stamp = observed_stamp;
    slot->last_stamp = observed_stamp;
    pipe_bit = (uint8_t)(1u << slot->pipe);
    for (i = 0; i < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; i++) {
        struct ntasi_agx_queue_record *record = &store->records[i];

        if (record->state != NTASI_AGX_QUEUE_RECORD_PUBLISHED ||
            record->queue_id != slot->queue_id ||
            record->queue_generation != slot->queue_generation ||
            (record->pipe_mask & pipe_bit) == 0 ||
            (record->pipe_done_mask & pipe_bit) != 0 ||
            !ntasi_agx_stamp_reached(observed_stamp, record->target_stamp[slot->pipe]))
            continue;

        record->pipe_done_mask |= pipe_bit;
        if (pipe_state->pending_commands >= record->command_count[slot->pipe])
            pipe_state->pending_commands -= record->command_count[slot->pipe];
        else {
            (void)ntasi_agx_queue_fail(store, slot->queue_id,
                                       NTASI_AGX_QUEUE_FAULT_INVALID_STAMP);
            return NTASI_AGX_QUEUE_ERR_FAULTED;
        }
        if (pipe_state->pending_events >= record->event_count[slot->pipe])
            pipe_state->pending_events -= record->event_count[slot->pipe];
        else {
            (void)ntasi_agx_queue_fail(store, slot->queue_id,
                                       NTASI_AGX_QUEUE_FAULT_INVALID_STAMP);
            return NTASI_AGX_QUEUE_ERR_FAULTED;
        }
        if (record->pipe_done_mask == record->pipe_mask)
            record->state = NTASI_AGX_QUEUE_RECORD_RETIRED;
    }
    return NTASI_AGX_QUEUE_OK;
}

int ntasi_agx_queue_peek_outcome(
    const struct ntasi_agx_queue_store *store,
    struct ntasi_agx_queue_outcome *outcome)
{
    const struct ntasi_agx_queue_record *best = NULL;
    uint32_t i;

    if (store == NULL || outcome == NULL)
        return NTASI_AGX_QUEUE_ERR_ARGUMENT;
    for (i = 0; i < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; i++) {
        const struct ntasi_agx_queue_record *record = &store->records[i];

        if (record->state != NTASI_AGX_QUEUE_RECORD_RETIRED &&
            record->state != NTASI_AGX_QUEUE_RECORD_FAILED)
            continue;
        if (best == NULL || record->token < best->token)
            best = record;
    }
    if (best == NULL)
        return NTASI_AGX_QUEUE_ERR_NOT_FOUND;
    if (get_queue_const(store, best->queue_id) == NULL ||
        store->queues[best->queue_id - 1u].generation !=
            best->queue_generation)
        return NTASI_AGX_QUEUE_ERR_STALE;

    memset(outcome, 0, sizeof(*outcome));
    outcome->token = best->token;
    outcome->queue_id = best->queue_id;
    outcome->queue_generation = best->queue_generation;
    outcome->succeeded = best->state == NTASI_AGX_QUEUE_RECORD_RETIRED;
    outcome->fault = best->fault;
    outcome->out_sync_count = best->out_sync_count;
    if (best->out_sync_count != 0)
        memcpy(outcome->out_syncs, best->out_syncs,
               best->out_sync_count * sizeof(best->out_syncs[0]));
    return NTASI_AGX_QUEUE_OK;
}

int ntasi_agx_queue_take_outcome(struct ntasi_agx_queue_store *store,
                                 struct ntasi_agx_queue_outcome *outcome)
{
    struct ntasi_agx_queue_record *record;
    struct ntasi_agx_queue_state *queue;
    int rc;

    rc = ntasi_agx_queue_peek_outcome(store, outcome);
    if (rc != NTASI_AGX_QUEUE_OK)
        return rc;
    record = get_record(store, outcome->token, NULL);
    if (record == NULL ||
        (record->state != NTASI_AGX_QUEUE_RECORD_RETIRED &&
         record->state != NTASI_AGX_QUEUE_RECORD_FAILED))
        return NTASI_AGX_QUEUE_ERR_STALE;
    queue = get_queue(store, record->queue_id);
    if (queue == NULL || queue->generation != record->queue_generation)
        return NTASI_AGX_QUEUE_ERR_STALE;

    if (queue->live_records == 0)
        return NTASI_AGX_QUEUE_ERR_BAD_STATE;
    queue->live_records--;
    clear_record(record);
    release_idle_slots(store, queue);
    return NTASI_AGX_QUEUE_OK;
}
