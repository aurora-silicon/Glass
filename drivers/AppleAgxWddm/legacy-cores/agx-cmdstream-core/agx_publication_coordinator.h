/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_PUBLICATION_COORDINATOR_H
#define NTASI_AGX_PUBLICATION_COORDINATOR_H

/* Pre-doorbell coordinator for retained queue, channel, and owner backing. */

#include "agx_channel_publish.h"
#include "agx_submission_owner.h"
#include "agx_submission_ring_publish.h"
#include "agx_transport_commit.h"

#include <stdint.h>

enum ntasi_agx_publication_coordinator_status {
    NTASI_AGX_PUBLICATION_COORDINATOR_OK = 0,
    NTASI_AGX_PUBLICATION_COORDINATOR_ERR_ARGUMENT = -1,
    NTASI_AGX_PUBLICATION_COORDINATOR_ERR_OWNER = -2,
    NTASI_AGX_PUBLICATION_COORDINATOR_ERR_RING = -3,
    NTASI_AGX_PUBLICATION_COORDINATOR_ERR_CHANNEL = -4,
    NTASI_AGX_PUBLICATION_COORDINATOR_ERR_PLATFORM = -5,
    NTASI_AGX_PUBLICATION_COORDINATOR_ERR_ROLLBACK = -6,
    NTASI_AGX_PUBLICATION_COORDINATOR_ERR_STATE = -7,
    NTASI_AGX_PUBLICATION_COORDINATOR_ERR_STALE = -8,
    NTASI_AGX_PUBLICATION_COORDINATOR_ERR_TRANSPORT = -9,
};

enum ntasi_agx_publication_boundary {
    NTASI_AGX_PUBLICATION_FLUSH_QUEUE_RINGS = 1,
    NTASI_AGX_PUBLICATION_FLUSH_QUEUE_STATES = 2,
    NTASI_AGX_PUBLICATION_FLUSH_CHANNEL_RINGS = 3,
    NTASI_AGX_PUBLICATION_FLUSH_CHANNEL_STATES = 4,
    NTASI_AGX_PUBLICATION_RELEASE_BARRIER = 5,
};

struct ntasi_agx_publication_platform {
    void *context;
    int (*boundary)(void *context,
                    enum ntasi_agx_publication_boundary boundary,
                    uint8_t pipe_mask);
};

/* `completion_identity` is the retained platform completion pointer/cookie
 * paired with the portable owner slot. The caller validates that mapping
 * under its owner lock before constructing this view. */
struct ntasi_agx_publication_owner_live {
    const struct ntasi_agx_submission_owner_store *store;
    uint32_t slot;
    uintptr_t completion_identity;
};

struct ntasi_agx_publication_coordinator_transaction {
    struct ntasi_agx_submission_ring_publish_transaction ring;
    struct ntasi_agx_channel_publish_transaction
        channels[NTASI_AGX_QUEUE_PIPE_COUNT];
    uintptr_t owner_store;
    uintptr_t completion_identity;
    uint64_t token;
    uint32_t queue_id;
    uint32_t queue_generation;
    uint32_t owner_slot;
    uint8_t pipe_mask;
    uint8_t ring_stage;
    uint8_t channel_stage[NTASI_AGX_QUEUE_PIPE_COUNT];
    /* A backing restore and its platform visibility are one retryable
     * operation.  These bits stay set after the bytes/pointer are restored
     * until every required flush and release barrier has succeeded. */
    uint8_t channel_restore_pending;
    uint8_t ring_wptr_restore_pending;
    uint8_t ring_entries_restore_pending;
    uint8_t state;
};

/* All backing and the ARMED completion owner must remain serialized from
 * prepare through consume/rollback. Stage stops before any RTKit/MMIO send. */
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
    struct ntasi_agx_publication_coordinator_transaction *workspace);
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
    struct ntasi_agx_publication_coordinator_transaction *transaction);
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
    struct ntasi_agx_publication_coordinator_transaction *transaction);
/* Consume transaction metadata without restoring backing only when the exact
 * paired transport transaction proves that firmware visibility is already
 * irreversible. The staged bytes and producer pointers remain live. This
 * performs no I/O, flush, barrier, RTKit send, or doorbell operation. */
int ntasi_agx_publication_coordinator_consume_irreversible(
    const struct ntasi_agx_publication_owner_live *owner,
    const struct ntasi_agx_transport_identity *transport_identity,
    const struct ntasi_agx_transport_transaction *transport,
    struct ntasi_agx_publication_coordinator_transaction *transaction,
    struct ntasi_agx_publication_coordinator_transaction *workspace);
int ntasi_agx_publication_coordinator_abort(
    const struct ntasi_agx_publication_owner_live *owner,
    struct ntasi_agx_publication_coordinator_transaction *transaction);

#endif /* NTASI_AGX_PUBLICATION_COORDINATOR_H */
