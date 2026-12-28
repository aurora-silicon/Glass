/* SPDX-License-Identifier: MIT */

#include "agx_submission_owner.h"

#include <string.h>

static struct ntasi_agx_submission_owner_record *record_at(
    struct ntasi_agx_submission_owner_store *store, uint32_t slot)
{
    if (store == NULL || slot >= NTASI_AGX_SUBMISSION_OWNER_MAX)
        return NULL;
    return &store->records[slot];
}

static const struct ntasi_agx_submission_owner_record *record_at_const(
    const struct ntasi_agx_submission_owner_store *store, uint32_t slot)
{
    if (store == NULL || slot >= NTASI_AGX_SUBMISSION_OWNER_MAX)
        return NULL;
    return &store->records[slot];
}

static bool valid_identity(uint64_t token, uint32_t queue_id,
                           uint32_t queue_generation)
{
    return token != 0 && queue_id != 0 &&
           queue_id <= NTASI_AGX_QUEUE_MAX_LOGICAL && queue_generation != 0;
}

static bool identity_matches(
    const struct ntasi_agx_submission_owner_record *record, uint64_t token,
    uint32_t queue_id, uint32_t queue_generation)
{
    return record->token == token && record->queue_id == queue_id &&
           record->queue_generation == queue_generation;
}

void ntasi_agx_submission_owner_store_init(
    struct ntasi_agx_submission_owner_store *store)
{
    if (store != NULL)
        memset(store, 0, sizeof(*store));
}

int ntasi_agx_submission_owner_register(
    struct ntasi_agx_submission_owner_store *store, uint64_t token,
    uint32_t queue_id, uint32_t queue_generation, uint32_t *out_slot)
{
    uint32_t free_slot = NTASI_AGX_SUBMISSION_OWNER_NO_SLOT;
    uint32_t i;

    if (store == NULL || out_slot == NULL ||
        !valid_identity(token, queue_id, queue_generation))
        return NTASI_AGX_SUBMISSION_OWNER_ERR_ARGUMENT;
    for (i = 0; i < NTASI_AGX_SUBMISSION_OWNER_MAX; i++) {
        const struct ntasi_agx_submission_owner_record *record =
            &store->records[i];

        if (record->state == NTASI_AGX_SUBMISSION_OWNER_FREE) {
            if (free_slot == NTASI_AGX_SUBMISSION_OWNER_NO_SLOT)
                free_slot = i;
        } else if (record->token == token) {
            return NTASI_AGX_SUBMISSION_OWNER_ERR_STATE;
        }
    }
    if (free_slot == NTASI_AGX_SUBMISSION_OWNER_NO_SLOT)
        return NTASI_AGX_SUBMISSION_OWNER_ERR_NO_SPACE;
    store->records[free_slot] =
        (struct ntasi_agx_submission_owner_record){
            .token = token,
            .queue_id = queue_id,
            .queue_generation = queue_generation,
            .state = NTASI_AGX_SUBMISSION_OWNER_PREPARED,
        };
    *out_slot = free_slot;
    return NTASI_AGX_SUBMISSION_OWNER_OK;
}

int ntasi_agx_submission_owner_validate_prepared(
    const struct ntasi_agx_submission_owner_store *store, uint32_t slot,
    uint64_t token, uint32_t queue_id, uint32_t queue_generation)
{
    const struct ntasi_agx_submission_owner_record *record =
        record_at_const(store, slot);

    if (record == NULL || !valid_identity(token, queue_id, queue_generation))
        return NTASI_AGX_SUBMISSION_OWNER_ERR_ARGUMENT;
    if (record->state == NTASI_AGX_SUBMISSION_OWNER_FREE)
        return NTASI_AGX_SUBMISSION_OWNER_ERR_NOT_FOUND;
    if (!identity_matches(record, token, queue_id, queue_generation))
        return NTASI_AGX_SUBMISSION_OWNER_ERR_STALE;
    if (record->state != NTASI_AGX_SUBMISSION_OWNER_PREPARED)
        return NTASI_AGX_SUBMISSION_OWNER_ERR_STATE;
    return NTASI_AGX_SUBMISSION_OWNER_OK;
}

int ntasi_agx_submission_owner_arm(
    struct ntasi_agx_submission_owner_store *store, uint32_t slot,
    uint64_t token)
{
    struct ntasi_agx_submission_owner_record *record = record_at(store, slot);

    if (record == NULL || token == 0)
        return NTASI_AGX_SUBMISSION_OWNER_ERR_ARGUMENT;
    if (record->state == NTASI_AGX_SUBMISSION_OWNER_FREE)
        return NTASI_AGX_SUBMISSION_OWNER_ERR_NOT_FOUND;
    if (record->token != token)
        return NTASI_AGX_SUBMISSION_OWNER_ERR_STALE;
    if (record->state != NTASI_AGX_SUBMISSION_OWNER_PREPARED)
        return NTASI_AGX_SUBMISSION_OWNER_ERR_STATE;
    record->state = NTASI_AGX_SUBMISSION_OWNER_ARMED;
    return NTASI_AGX_SUBMISSION_OWNER_OK;
}

int ntasi_agx_submission_owner_unarm(
    struct ntasi_agx_submission_owner_store *store, uint32_t slot,
    uint64_t token)
{
    struct ntasi_agx_submission_owner_record *record = record_at(store, slot);

    if (record == NULL || token == 0)
        return NTASI_AGX_SUBMISSION_OWNER_ERR_ARGUMENT;
    if (record->state == NTASI_AGX_SUBMISSION_OWNER_FREE)
        return NTASI_AGX_SUBMISSION_OWNER_ERR_NOT_FOUND;
    if (record->token != token)
        return NTASI_AGX_SUBMISSION_OWNER_ERR_STALE;
    if (record->state != NTASI_AGX_SUBMISSION_OWNER_ARMED)
        return NTASI_AGX_SUBMISSION_OWNER_ERR_STATE;
    record->state = NTASI_AGX_SUBMISSION_OWNER_PREPARED;
    return NTASI_AGX_SUBMISSION_OWNER_OK;
}

int ntasi_agx_submission_owner_abort(
    struct ntasi_agx_submission_owner_store *store, uint32_t slot,
    uint64_t token)
{
    struct ntasi_agx_submission_owner_record *record = record_at(store, slot);

    if (record == NULL || token == 0)
        return NTASI_AGX_SUBMISSION_OWNER_ERR_ARGUMENT;
    if (record->state == NTASI_AGX_SUBMISSION_OWNER_FREE)
        return NTASI_AGX_SUBMISSION_OWNER_ERR_NOT_FOUND;
    if (record->token != token)
        return NTASI_AGX_SUBMISSION_OWNER_ERR_STALE;
    if (record->state != NTASI_AGX_SUBMISSION_OWNER_PREPARED)
        return NTASI_AGX_SUBMISSION_OWNER_ERR_STATE;
    memset(record, 0, sizeof(*record));
    return NTASI_AGX_SUBMISSION_OWNER_OK;
}

int ntasi_agx_submission_owner_mark_outcome(
    struct ntasi_agx_submission_owner_store *store, uint64_t token,
    uint32_t queue_id, uint32_t queue_generation, bool succeeded,
    enum ntasi_agx_queue_fault fault, uint32_t *out_slot)
{
    struct ntasi_agx_submission_owner_record *record = NULL;
    uint32_t slot;

    if (store == NULL || out_slot == NULL ||
        !valid_identity(token, queue_id, queue_generation) ||
        (succeeded && fault != NTASI_AGX_QUEUE_FAULT_NONE) ||
        (!succeeded && (fault == NTASI_AGX_QUEUE_FAULT_NONE ||
                       fault > NTASI_AGX_QUEUE_FAULT_INVALID_STAMP)))
        return NTASI_AGX_SUBMISSION_OWNER_ERR_ARGUMENT;
    for (slot = 0; slot < NTASI_AGX_SUBMISSION_OWNER_MAX; slot++) {
        if (store->records[slot].state != NTASI_AGX_SUBMISSION_OWNER_FREE &&
            store->records[slot].token == token) {
            record = &store->records[slot];
            break;
        }
    }
    if (record == NULL)
        return NTASI_AGX_SUBMISSION_OWNER_ERR_NOT_FOUND;
    if (!identity_matches(record, token, queue_id, queue_generation))
        return NTASI_AGX_SUBMISSION_OWNER_ERR_STALE;
    if (record->state == NTASI_AGX_SUBMISSION_OWNER_TERMINAL) {
        if (record->succeeded != succeeded || record->fault != fault)
            return NTASI_AGX_SUBMISSION_OWNER_ERR_STALE;
        *out_slot = slot;
        return NTASI_AGX_SUBMISSION_OWNER_OK;
    }
    if (record->state != NTASI_AGX_SUBMISSION_OWNER_ARMED)
        return NTASI_AGX_SUBMISSION_OWNER_ERR_STATE;
    record->succeeded = succeeded;
    record->fault = fault;
    record->state = NTASI_AGX_SUBMISSION_OWNER_TERMINAL;
    *out_slot = slot;
    return NTASI_AGX_SUBMISSION_OWNER_OK;
}

int ntasi_agx_submission_owner_release_terminal(
    struct ntasi_agx_submission_owner_store *store, uint32_t slot,
    uint64_t token)
{
    struct ntasi_agx_submission_owner_record *record = record_at(store, slot);

    if (record == NULL || token == 0)
        return NTASI_AGX_SUBMISSION_OWNER_ERR_ARGUMENT;
    if (record->state == NTASI_AGX_SUBMISSION_OWNER_FREE)
        return NTASI_AGX_SUBMISSION_OWNER_ERR_NOT_FOUND;
    if (record->token != token)
        return NTASI_AGX_SUBMISSION_OWNER_ERR_STALE;
    if (record->state != NTASI_AGX_SUBMISSION_OWNER_TERMINAL)
        return NTASI_AGX_SUBMISSION_OWNER_ERR_STATE;
    memset(record, 0, sizeof(*record));
    return NTASI_AGX_SUBMISSION_OWNER_OK;
}
