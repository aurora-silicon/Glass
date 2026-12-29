/* SPDX-License-Identifier: MIT */
#include "agx_buffer_slot.h"

#include <string.h>

static bool token_valid(const struct ntasi_agx_buffer_slot_token *token)
{
    return token->valid && token->time != 0 &&
           token->slot < NTASI_AGX_BUFFER_SLOT_COUNT;
}

void ntasi_agx_buffer_slot_allocator_init(
    struct ntasi_agx_buffer_slot_allocator *allocator)
{
    if (allocator == NULL)
        return;
    memset(allocator, 0, sizeof(*allocator));
    for (uint32_t i = 0; i < NTASI_AGX_BUFFER_SLOT_COUNT; i++)
        allocator->entries[i].available = true;
}

void ntasi_agx_buffer_slot_queue_init(
    struct ntasi_agx_buffer_slot_queue *queue)
{
    if (queue == NULL)
        return;
    memset(queue, 0, sizeof(*queue));
    queue->last_token.slot = NTASI_AGX_BUFFER_SLOT_NONE;
    queue->active_token.slot = NTASI_AGX_BUFFER_SLOT_NONE;
}

/*
 * Would the NEXT scene_begin on this queue rebind (i.e. take a fresh slot)?
 *
 * WHY A PREDICTOR EXISTS. The submission reservation must know, BEFORE it is
 * taken, whether this submission will emit an InitBuffer command -- because
 * that command occupies a vertex-pipe ring entry and the reservation's
 * command_count is what sizes the ring window and end_wptr. The actual
 * decision is made later, inside the memory prepare, which cannot run until it
 * has the reservation's token. Reserving the wrong count is not a soft error:
 * validate_topology recomputes the count WITH the InitBuffer and refuses the
 * whole submission with ERR_RESERVATION, which is why no render ever reached
 * the firmware.
 *
 * This is a pure read-only mirror of scene_begin's slot decision and must stay
 * exactly in step with it; the prepare path verifies the prediction and fails
 * loudly rather than silently disagreeing.
 */
bool ntasi_agx_buffer_slot_scene_would_rebind(
    const struct ntasi_agx_buffer_slot_allocator *allocator,
    const struct ntasi_agx_buffer_slot_queue *queue)
{
    if (allocator == NULL || queue == NULL)
        return false;
    /* An already-active scene keeps its slot. */
    if (queue->active_scene_count != 0)
        return false;
    /* The queue's previous slot is reusable only if nobody else took it. */
    if (token_valid(&queue->last_token)) {
        const struct ntasi_agx_buffer_slot_entry *entry =
            &allocator->entries[queue->last_token.slot];

        if (entry->available && entry->get_time == queue->last_token.time)
            return false;
    }
    /* Anything else allocates a fresh slot, which is a rebind. */
    return true;
}

int ntasi_agx_buffer_slot_scene_begin(
    struct ntasi_agx_buffer_slot_allocator *allocator,
    struct ntasi_agx_buffer_slot_queue *queue,
    uint32_t *slot,
    bool *rebind)
{
    struct ntasi_agx_buffer_slot_token token;
    uint64_t oldest_time = UINT64_MAX;
    uint32_t oldest_slot = NTASI_AGX_BUFFER_SLOT_NONE;

    if (allocator == NULL || queue == NULL || slot == NULL || rebind == NULL)
        return NTASI_AGX_BUFFER_SLOT_ERR_ARGUMENT;
    if (queue->active_scene_count != 0) {
        if (!token_valid(&queue->active_token))
            return NTASI_AGX_BUFFER_SLOT_ERR_STATE;
        if (queue->active_scene_count == UINT32_MAX)
            return NTASI_AGX_BUFFER_SLOT_ERR_CAPACITY;
        queue->active_scene_count++;
        *slot = queue->active_token.slot;
        *rebind = false;
        return NTASI_AGX_BUFFER_SLOT_OK;
    }
    if (token_valid(&queue->active_token))
        return NTASI_AGX_BUFFER_SLOT_ERR_STATE;

    if (token_valid(&queue->last_token)) {
        struct ntasi_agx_buffer_slot_entry *entry =
            &allocator->entries[queue->last_token.slot];

        if (entry->available && entry->get_time == queue->last_token.time) {
            entry->available = false;
            queue->active_token = queue->last_token;
            queue->active_scene_count = 1;
            *slot = queue->active_token.slot;
            *rebind = false;
            return NTASI_AGX_BUFFER_SLOT_OK;
        }
    }

    for (uint32_t i = 0; i < NTASI_AGX_BUFFER_SLOT_COUNT; i++) {
        const struct ntasi_agx_buffer_slot_entry *entry =
            &allocator->entries[i];

        if (entry->available && entry->drop_time < oldest_time) {
            oldest_time = entry->drop_time;
            oldest_slot = i;
        }
    }
    if (oldest_slot == NTASI_AGX_BUFFER_SLOT_NONE)
        return NTASI_AGX_BUFFER_SLOT_ERR_BUSY;
    if (allocator->get_count == UINT64_MAX)
        return NTASI_AGX_BUFFER_SLOT_ERR_CAPACITY;

    memset(&token, 0, sizeof(token));
    token.time = ++allocator->get_count;
    token.slot = oldest_slot;
    token.valid = true;
    allocator->entries[oldest_slot].available = false;
    allocator->entries[oldest_slot].get_time = token.time;
    queue->last_token = token;
    queue->active_token = token;
    queue->active_scene_count = 1;
    *slot = oldest_slot;
    *rebind = true;
    return NTASI_AGX_BUFFER_SLOT_OK;
}

int ntasi_agx_buffer_slot_scene_complete(
    struct ntasi_agx_buffer_slot_allocator *allocator,
    struct ntasi_agx_buffer_slot_queue *queue,
    uint32_t slot)
{
    struct ntasi_agx_buffer_slot_entry *entry;

    if (allocator == NULL || queue == NULL ||
        slot >= NTASI_AGX_BUFFER_SLOT_COUNT)
        return NTASI_AGX_BUFFER_SLOT_ERR_ARGUMENT;
    if (queue->active_scene_count == 0 ||
        !token_valid(&queue->active_token) ||
        queue->active_token.slot != slot)
        return NTASI_AGX_BUFFER_SLOT_ERR_STATE;
    if (queue->active_scene_count > 1) {
        queue->active_scene_count--;
        return NTASI_AGX_BUFFER_SLOT_OK;
    }
    entry = &allocator->entries[slot];
    if (entry->available || entry->get_time != queue->active_token.time)
        return NTASI_AGX_BUFFER_SLOT_ERR_STATE;
    if (allocator->drop_count == UINT64_MAX)
        return NTASI_AGX_BUFFER_SLOT_ERR_CAPACITY;

    entry->available = true;
    entry->drop_time = ++allocator->drop_count;
    queue->last_token = queue->active_token;
    memset(&queue->active_token, 0, sizeof(queue->active_token));
    queue->active_token.slot = NTASI_AGX_BUFFER_SLOT_NONE;
    queue->active_scene_count = 0;
    return NTASI_AGX_BUFFER_SLOT_OK;
}

int ntasi_agx_buffer_slot_queue_shutdown(
    struct ntasi_agx_buffer_slot_queue *queue)
{
    if (queue == NULL)
        return NTASI_AGX_BUFFER_SLOT_ERR_ARGUMENT;
    if (queue->active_scene_count != 0 || token_valid(&queue->active_token))
        return NTASI_AGX_BUFFER_SLOT_ERR_BUSY;
    ntasi_agx_buffer_slot_queue_init(queue);
    return NTASI_AGX_BUFFER_SLOT_OK;
}

int ntasi_agx_buffer_slot_queue_invalidate(
    struct ntasi_agx_buffer_slot_queue *queue)
{
    if (queue == NULL)
        return NTASI_AGX_BUFFER_SLOT_ERR_ARGUMENT;
    if (queue->active_scene_count != 0 || token_valid(&queue->active_token))
        return NTASI_AGX_BUFFER_SLOT_ERR_BUSY;
    memset(&queue->last_token, 0, sizeof(queue->last_token));
    queue->last_token.slot = NTASI_AGX_BUFFER_SLOT_NONE;
    return NTASI_AGX_BUFFER_SLOT_OK;
}
