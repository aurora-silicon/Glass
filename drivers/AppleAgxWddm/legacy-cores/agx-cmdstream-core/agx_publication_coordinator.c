/* SPDX-License-Identifier: MIT */

#include "agx_publication_coordinator.h"

#include <string.h>

#define NTASI_AGX_COORDINATOR_PREPARED 1u
#define NTASI_AGX_COORDINATOR_READY 2u
#define NTASI_AGX_COORDINATOR_STAGE_NONE 0u
#define NTASI_AGX_COORDINATOR_STAGE_ENTRIES 1u
#define NTASI_AGX_COORDINATOR_STAGE_POINTER 2u

static int validate_owner(
    const struct ntasi_agx_publication_owner_live *owner,
    uint64_t token, uint32_t queue_id, uint32_t queue_generation)
{
    const struct ntasi_agx_submission_owner_record *record;

    if (owner == NULL || owner->store == NULL ||
        owner->slot >= NTASI_AGX_SUBMISSION_OWNER_MAX ||
        owner->completion_identity == 0)
        return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_ARGUMENT;
    record = &owner->store->records[owner->slot];
    if (record->state != NTASI_AGX_SUBMISSION_OWNER_ARMED ||
        record->token != token || record->queue_id != queue_id ||
        record->queue_generation != queue_generation)
        return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_OWNER;
    return NTASI_AGX_PUBLICATION_COORDINATOR_OK;
}

static int validate_binding(
    const struct ntasi_agx_publication_owner_live *owner,
    const struct ntasi_agx_publication_coordinator_transaction *transaction)
{
    int rc;

    if (transaction == NULL)
        return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_ARGUMENT;
    rc = validate_owner(owner, transaction->token, transaction->queue_id,
                        transaction->queue_generation);
    if (rc != NTASI_AGX_PUBLICATION_COORDINATOR_OK)
        return rc;
    if (transaction->owner_store != (uintptr_t)owner->store ||
        transaction->owner_slot != owner->slot ||
        transaction->completion_identity != owner->completion_identity)
        return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_STALE;
    return NTASI_AGX_PUBLICATION_COORDINATOR_OK;
}

static int call_boundary(
    const struct ntasi_agx_publication_platform *platform,
    enum ntasi_agx_publication_boundary boundary, uint8_t pipe_mask)
{
    if (platform == NULL || platform->boundary == NULL)
        return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_ARGUMENT;
    if (platform->boundary(platform->context, boundary, pipe_mask) != 0)
        return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_PLATFORM;
    return NTASI_AGX_PUBLICATION_COORDINATOR_OK;
}

static bool publication_is_zero(
    const struct ntasi_agx_run_cmdqueue_publication *publication)
{
    const uint8_t zero[sizeof(*publication)] = {0};

    return memcmp(publication, zero, sizeof(*publication)) == 0;
}

int ntasi_agx_publication_coordinator_prepare(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_submission_shadow_ring *shadow,
    const struct ntasi_agx_submission_ring_live *rings,
    const struct ntasi_agx_run_cmdqueue_publication
        publications[NTASI_AGX_QUEUE_PIPE_COUNT],
    const struct ntasi_agx_pipe_channel_live
        channels[NTASI_AGX_QUEUE_PIPE_COUNT],
    const struct ntasi_agx_publication_owner_live *owner,
    struct ntasi_agx_publication_coordinator_transaction *transaction,
    struct ntasi_agx_publication_coordinator_transaction *workspace)
{
    uint32_t pipe;
    int rc;

    if (version == NULL || shadow == NULL || rings == NULL ||
        publications == NULL || channels == NULL || transaction == NULL ||
        workspace == NULL || workspace == transaction ||
        shadow->pipe_mask == 0)
        return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_ARGUMENT;
    rc = validate_owner(owner, shadow->token, shadow->queue_id,
                        shadow->queue_generation);
    if (rc != NTASI_AGX_PUBLICATION_COORDINATOR_OK)
        return rc;
    memset(workspace, 0, sizeof(*workspace));
    rc = ntasi_agx_submission_ring_publish_prepare(
        shadow, rings, &workspace->ring);
    if (rc != NTASI_AGX_RING_PUBLISH_OK)
        return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_RING;
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        const struct ntasi_agx_run_cmdqueue_publication *publication =
            &publications[pipe];

        if ((shadow->pipe_mask & (1u << pipe)) == 0) {
            if (!publication_is_zero(publication))
                return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_CHANNEL;
            continue;
        }
        if (publication->token != shadow->token ||
            publication->queue_id != shadow->queue_id ||
            publication->queue_generation != shadow->queue_generation ||
            publication->pipe != pipe ||
            publication->head != shadow->end_wptr[pipe])
            return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_CHANNEL;
        rc = ntasi_agx_channel_publish_prepare(
            version, publication, &channels[pipe],
            &workspace->channels[pipe]);
        if (rc != NTASI_AGX_CHANNEL_PUBLISH_OK)
            return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_CHANNEL;
    }
    workspace->owner_store = (uintptr_t)owner->store;
    workspace->completion_identity = owner->completion_identity;
    workspace->token = shadow->token;
    workspace->queue_id = shadow->queue_id;
    workspace->queue_generation = shadow->queue_generation;
    workspace->owner_slot = owner->slot;
    workspace->pipe_mask = shadow->pipe_mask;
    workspace->state = NTASI_AGX_COORDINATOR_PREPARED;
    *transaction = *workspace;
    memset(workspace, 0, sizeof(*workspace));
    return NTASI_AGX_PUBLICATION_COORDINATOR_OK;
}

static int rollback_channels(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_run_cmdqueue_publication *publications,
    struct ntasi_agx_pipe_channel_live *channels,
    const struct ntasi_agx_publication_platform *platform,
    struct ntasi_agx_publication_coordinator_transaction *transaction)
{
    uint32_t cursor;
    bool changed = false;

    for (cursor = NTASI_AGX_QUEUE_PIPE_COUNT; cursor > 0; cursor--) {
        uint32_t pipe = cursor - 1u;

        if (transaction->channel_stage[pipe] ==
                NTASI_AGX_COORDINATOR_STAGE_NONE)
            continue;
        if (ntasi_agx_channel_publish_rollback(
                version, &publications[pipe], &channels[pipe],
                &transaction->channels[pipe]) !=
            NTASI_AGX_CHANNEL_PUBLISH_OK)
            return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_ROLLBACK;
        transaction->channel_stage[pipe] =
            NTASI_AGX_COORDINATOR_STAGE_NONE;
        changed = true;
    }
    if (changed)
        transaction->channel_restore_pending = 1u;
    if (transaction->channel_restore_pending == 0)
        return NTASI_AGX_PUBLICATION_COORDINATOR_OK;
    if (call_boundary(platform, NTASI_AGX_PUBLICATION_FLUSH_CHANNEL_STATES,
                      transaction->pipe_mask) !=
            NTASI_AGX_PUBLICATION_COORDINATOR_OK ||
        call_boundary(platform, NTASI_AGX_PUBLICATION_FLUSH_CHANNEL_RINGS,
                      transaction->pipe_mask) !=
            NTASI_AGX_PUBLICATION_COORDINATOR_OK ||
        call_boundary(platform, NTASI_AGX_PUBLICATION_RELEASE_BARRIER,
                      transaction->pipe_mask) !=
            NTASI_AGX_PUBLICATION_COORDINATOR_OK)
        return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_ROLLBACK;
    transaction->channel_restore_pending = 0;
    return NTASI_AGX_PUBLICATION_COORDINATOR_OK;
}

static int rollback_ring(
    const struct ntasi_agx_submission_shadow_ring *shadow,
    struct ntasi_agx_submission_ring_live *rings,
    const struct ntasi_agx_publication_platform *platform,
    struct ntasi_agx_publication_coordinator_transaction *transaction)
{
    if (transaction->ring_stage == NTASI_AGX_COORDINATOR_STAGE_POINTER) {
        if (ntasi_agx_submission_ring_rollback_wptr(
                shadow, rings, &transaction->ring) !=
            NTASI_AGX_RING_PUBLISH_OK)
            return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_ROLLBACK;
        transaction->ring_stage = NTASI_AGX_COORDINATOR_STAGE_ENTRIES;
        transaction->ring_wptr_restore_pending = 1u;
    }
    if (transaction->ring_wptr_restore_pending != 0) {
        if (call_boundary(platform, NTASI_AGX_PUBLICATION_FLUSH_QUEUE_STATES,
                          transaction->pipe_mask) !=
                NTASI_AGX_PUBLICATION_COORDINATOR_OK ||
            call_boundary(platform, NTASI_AGX_PUBLICATION_RELEASE_BARRIER,
                          transaction->pipe_mask) !=
                NTASI_AGX_PUBLICATION_COORDINATOR_OK)
            return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_ROLLBACK;
        transaction->ring_wptr_restore_pending = 0;
    }
    if (transaction->ring_stage == NTASI_AGX_COORDINATOR_STAGE_ENTRIES) {
        if (ntasi_agx_submission_ring_rollback_entries(
                shadow, rings, &transaction->ring) !=
            NTASI_AGX_RING_PUBLISH_OK)
            return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_ROLLBACK;
        transaction->ring_stage = NTASI_AGX_COORDINATOR_STAGE_NONE;
        transaction->ring_entries_restore_pending = 1u;
    }
    if (transaction->ring_entries_restore_pending != 0) {
        if (call_boundary(platform, NTASI_AGX_PUBLICATION_FLUSH_QUEUE_RINGS,
                          transaction->pipe_mask) !=
                NTASI_AGX_PUBLICATION_COORDINATOR_OK ||
            call_boundary(platform, NTASI_AGX_PUBLICATION_RELEASE_BARRIER,
                          transaction->pipe_mask) !=
                NTASI_AGX_PUBLICATION_COORDINATOR_OK)
            return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_ROLLBACK;
        transaction->ring_entries_restore_pending = 0;
    }
    return NTASI_AGX_PUBLICATION_COORDINATOR_OK;
}

int ntasi_agx_publication_coordinator_rollback(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_submission_shadow_ring *shadow,
    struct ntasi_agx_submission_ring_live *rings,
    const struct ntasi_agx_run_cmdqueue_publication
        publications[NTASI_AGX_QUEUE_PIPE_COUNT],
    struct ntasi_agx_pipe_channel_live
        channels[NTASI_AGX_QUEUE_PIPE_COUNT],
    const struct ntasi_agx_publication_owner_live *owner,
    const struct ntasi_agx_publication_platform *platform,
    struct ntasi_agx_publication_coordinator_transaction *transaction)
{
    int rc;

    if (version == NULL || shadow == NULL || rings == NULL ||
        publications == NULL || channels == NULL || platform == NULL ||
        transaction == NULL ||
        (transaction->state != NTASI_AGX_COORDINATOR_PREPARED &&
         transaction->state != NTASI_AGX_COORDINATOR_READY))
        return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_STATE;
    rc = validate_binding(owner, transaction);
    if (rc != NTASI_AGX_PUBLICATION_COORDINATOR_OK)
        return rc;
    rc = rollback_channels(version, publications, channels, platform,
                           transaction);
    if (rc == NTASI_AGX_PUBLICATION_COORDINATOR_OK)
        rc = rollback_ring(shadow, rings, platform, transaction);
    if (rc != NTASI_AGX_PUBLICATION_COORDINATOR_OK)
        return rc;
    transaction->state = NTASI_AGX_COORDINATOR_PREPARED;
    return NTASI_AGX_PUBLICATION_COORDINATOR_OK;
}

int ntasi_agx_publication_coordinator_stage(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_submission_shadow_ring *shadow,
    struct ntasi_agx_submission_ring_live *rings,
    const struct ntasi_agx_run_cmdqueue_publication
        publications[NTASI_AGX_QUEUE_PIPE_COUNT],
    struct ntasi_agx_pipe_channel_live
        channels[NTASI_AGX_QUEUE_PIPE_COUNT],
    const struct ntasi_agx_publication_owner_live *owner,
    const struct ntasi_agx_publication_platform *platform,
    struct ntasi_agx_publication_coordinator_transaction *transaction)
{
    uint32_t pipe;
    int rc;

    if (transaction == NULL ||
        transaction->state != NTASI_AGX_COORDINATOR_PREPARED)
        return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_STATE;
    rc = validate_binding(owner, transaction);
    if (rc != NTASI_AGX_PUBLICATION_COORDINATOR_OK)
        return rc;
    if (transaction->ring_stage != NTASI_AGX_COORDINATOR_STAGE_NONE)
        return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_STATE;
    rc = ntasi_agx_submission_ring_publish_apply_entries(
        shadow, rings, &transaction->ring);
    if (rc != NTASI_AGX_RING_PUBLISH_OK)
        return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_RING;
    transaction->ring_stage = NTASI_AGX_COORDINATOR_STAGE_ENTRIES;
    rc = call_boundary(platform, NTASI_AGX_PUBLICATION_FLUSH_QUEUE_RINGS,
                       transaction->pipe_mask);
    if (rc == NTASI_AGX_PUBLICATION_COORDINATOR_OK)
        rc = call_boundary(platform, NTASI_AGX_PUBLICATION_RELEASE_BARRIER,
                           transaction->pipe_mask);
    if (rc == NTASI_AGX_PUBLICATION_COORDINATOR_OK &&
        ntasi_agx_submission_ring_publish_wptr(
            shadow, rings, &transaction->ring) != NTASI_AGX_RING_PUBLISH_OK)
        rc = NTASI_AGX_PUBLICATION_COORDINATOR_ERR_RING;
    if (rc == NTASI_AGX_PUBLICATION_COORDINATOR_OK)
        transaction->ring_stage = NTASI_AGX_COORDINATOR_STAGE_POINTER;
    if (rc == NTASI_AGX_PUBLICATION_COORDINATOR_OK)
        rc = call_boundary(platform, NTASI_AGX_PUBLICATION_FLUSH_QUEUE_STATES,
                           transaction->pipe_mask);
    if (rc == NTASI_AGX_PUBLICATION_COORDINATOR_OK)
        rc = call_boundary(platform, NTASI_AGX_PUBLICATION_RELEASE_BARRIER,
                           transaction->pipe_mask);

    for (pipe = 0;
         rc == NTASI_AGX_PUBLICATION_COORDINATOR_OK &&
         pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        if ((transaction->pipe_mask & (1u << pipe)) == 0)
            continue;
        if (ntasi_agx_channel_publish_write(
                version, &publications[pipe], &channels[pipe],
                &transaction->channels[pipe]) !=
            NTASI_AGX_CHANNEL_PUBLISH_OK) {
            rc = NTASI_AGX_PUBLICATION_COORDINATOR_ERR_CHANNEL;
            break;
        }
        transaction->channel_stage[pipe] =
            NTASI_AGX_COORDINATOR_STAGE_ENTRIES;
    }
    if (rc == NTASI_AGX_PUBLICATION_COORDINATOR_OK)
        rc = call_boundary(platform, NTASI_AGX_PUBLICATION_FLUSH_CHANNEL_RINGS,
                           transaction->pipe_mask);
    if (rc == NTASI_AGX_PUBLICATION_COORDINATOR_OK)
        rc = call_boundary(platform, NTASI_AGX_PUBLICATION_RELEASE_BARRIER,
                           transaction->pipe_mask);
    for (pipe = 0;
         rc == NTASI_AGX_PUBLICATION_COORDINATOR_OK &&
         pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        if ((transaction->pipe_mask & (1u << pipe)) == 0)
            continue;
        if (ntasi_agx_channel_publish_advance(
                version, &publications[pipe], &channels[pipe],
                &transaction->channels[pipe]) !=
            NTASI_AGX_CHANNEL_PUBLISH_OK) {
            rc = NTASI_AGX_PUBLICATION_COORDINATOR_ERR_CHANNEL;
            break;
        }
        transaction->channel_stage[pipe] =
            NTASI_AGX_COORDINATOR_STAGE_POINTER;
    }
    if (rc == NTASI_AGX_PUBLICATION_COORDINATOR_OK)
        rc = call_boundary(platform, NTASI_AGX_PUBLICATION_FLUSH_CHANNEL_STATES,
                           transaction->pipe_mask);
    if (rc == NTASI_AGX_PUBLICATION_COORDINATOR_OK)
        rc = call_boundary(platform, NTASI_AGX_PUBLICATION_RELEASE_BARRIER,
                           transaction->pipe_mask);
    if (rc == NTASI_AGX_PUBLICATION_COORDINATOR_OK) {
        transaction->state = NTASI_AGX_COORDINATOR_READY;
        return NTASI_AGX_PUBLICATION_COORDINATOR_OK;
    }
    if (ntasi_agx_publication_coordinator_rollback(
            version, shadow, rings, publications, channels, owner, platform,
            transaction) != NTASI_AGX_PUBLICATION_COORDINATOR_OK)
        return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_ROLLBACK;
    return rc;
}

int ntasi_agx_publication_coordinator_consume_irreversible(
    const struct ntasi_agx_publication_owner_live *owner,
    const struct ntasi_agx_transport_identity *transport_identity,
    const struct ntasi_agx_transport_transaction *transport,
    struct ntasi_agx_publication_coordinator_transaction *transaction,
    struct ntasi_agx_publication_coordinator_transaction *workspace)
{
    uint32_t pipe;
    int rc;

    if (transaction == NULL || workspace == NULL ||
        workspace == transaction || transport_identity == NULL ||
        transport == NULL ||
        transaction->state != NTASI_AGX_COORDINATOR_READY)
        return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_STATE;
    rc = validate_binding(owner, transaction);
    if (rc != NTASI_AGX_PUBLICATION_COORDINATOR_OK)
        return rc;
    if (transport_identity->token != transaction->token ||
        transport_identity->queue_id != transaction->queue_id ||
        transport_identity->queue_generation != transaction->queue_generation ||
        transport_identity->pipe_mask != transaction->pipe_mask)
        return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_STALE;
    if (transaction->ring_stage != NTASI_AGX_COORDINATOR_STAGE_POINTER ||
        transaction->ring.token != transaction->token ||
        transaction->ring.queue_id != transaction->queue_id ||
        transaction->ring.queue_generation != transaction->queue_generation ||
        transaction->ring.pipe_mask != transaction->pipe_mask ||
        transaction->channel_restore_pending != 0 ||
        transaction->ring_wptr_restore_pending != 0 ||
        transaction->ring_entries_restore_pending != 0)
        return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_STALE;
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        if ((transaction->pipe_mask & (1u << pipe)) == 0)
            continue;
        if (transaction->channel_stage[pipe] !=
                NTASI_AGX_COORDINATOR_STAGE_POINTER ||
            transaction->channels[pipe].token != transaction->token ||
            transaction->channels[pipe].queue_id != transaction->queue_id ||
            transaction->channels[pipe].queue_generation !=
                transaction->queue_generation ||
            transaction->channels[pipe].pipe != pipe ||
            transaction->channels[pipe].priority !=
                transport_identity->priority)
            return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_STALE;
    }
    if (!ntasi_agx_transport_is_irreversible(transport_identity, transport))
        return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_TRANSPORT;

    /* Child commit operations only validate their state and clear transaction
     * metadata. Prove every child on a copy first so a corrupt late channel
     * cannot partially consume the caller's rollback record. */
    *workspace = *transaction;
    if (ntasi_agx_submission_ring_publish_commit(&workspace->ring) !=
        NTASI_AGX_RING_PUBLISH_OK)
        return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_RING;
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        if ((transaction->pipe_mask & (1u << pipe)) == 0)
            continue;
        if (ntasi_agx_channel_publish_commit(
                &workspace->channels[pipe]) !=
            NTASI_AGX_CHANNEL_PUBLISH_OK)
            return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_CHANNEL;
    }
    memset(transaction, 0, sizeof(*transaction));
    memset(workspace, 0, sizeof(*workspace));
    return NTASI_AGX_PUBLICATION_COORDINATOR_OK;
}

int ntasi_agx_publication_coordinator_abort(
    const struct ntasi_agx_publication_owner_live *owner,
    struct ntasi_agx_publication_coordinator_transaction *transaction)
{
    uint32_t pipe;
    int rc;

    if (transaction == NULL ||
        transaction->state != NTASI_AGX_COORDINATOR_PREPARED ||
        transaction->ring_stage != NTASI_AGX_COORDINATOR_STAGE_NONE ||
        transaction->channel_restore_pending != 0 ||
        transaction->ring_wptr_restore_pending != 0 ||
        transaction->ring_entries_restore_pending != 0)
        return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_STATE;
    rc = validate_binding(owner, transaction);
    if (rc != NTASI_AGX_PUBLICATION_COORDINATOR_OK)
        return rc;
    if (ntasi_agx_submission_ring_publish_abort(&transaction->ring) !=
        NTASI_AGX_RING_PUBLISH_OK)
        return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_RING;
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        if ((transaction->pipe_mask & (1u << pipe)) == 0)
            continue;
        if (ntasi_agx_channel_publish_abort(
                &transaction->channels[pipe]) !=
            NTASI_AGX_CHANNEL_PUBLISH_OK)
            return NTASI_AGX_PUBLICATION_COORDINATOR_ERR_CHANNEL;
    }
    memset(transaction, 0, sizeof(*transaction));
    return NTASI_AGX_PUBLICATION_COORDINATOR_OK;
}
