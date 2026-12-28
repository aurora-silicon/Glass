/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_SUBMISSION_RING_PUBLISH_H
#define NTASI_AGX_SUBMISSION_RING_PUBLISH_H

/* Reversible CPU write transaction for persistent ring/RingState backing. */

#include "agx_submission_ring.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum ntasi_agx_submission_ring_publish_status {
    NTASI_AGX_RING_PUBLISH_OK = 0,
    NTASI_AGX_RING_PUBLISH_ERR_ARGUMENT = -1,
    NTASI_AGX_RING_PUBLISH_ERR_SHADOW = -2,
    NTASI_AGX_RING_PUBLISH_ERR_STALE = -3,
    NTASI_AGX_RING_PUBLISH_ERR_STATE = -4,
};

struct ntasi_agx_submission_ring_buffer {
    uint8_t *data;
    size_t size;
    uint64_t dva;
};

struct ntasi_agx_submission_ring_live {
    uint32_t queue_id;
    uint32_t queue_generation;
    struct ntasi_agx_submission_ring_buffer
        ring[NTASI_AGX_QUEUE_PIPE_COUNT];
    struct ntasi_agx_submission_ring_buffer
        ring_state[NTASI_AGX_QUEUE_PIPE_COUNT];
};

struct ntasi_agx_submission_ring_publish_transaction {
    uint64_t token;
    uint32_t queue_id;
    uint32_t queue_generation;
    uint8_t pipe_mask;
    uint8_t state;
    uint8_t reserved[2];
    uint32_t count[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint32_t start_wptr[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint32_t end_wptr[NTASI_AGX_QUEUE_PIPE_COUNT];
    uintptr_t ring_cpu[NTASI_AGX_QUEUE_PIPE_COUNT];
    uintptr_t ring_state_cpu[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint64_t ring_dva[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint64_t ring_state_dva[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint64_t before[NTASI_AGX_QUEUE_PIPE_COUNT]
                   [NTASI_AGX_SUBMISSION_MAX_RING_ENTRIES];
    uint64_t after[NTASI_AGX_QUEUE_PIPE_COUNT]
                  [NTASI_AGX_SUBMISSION_MAX_RING_ENTRIES];
};

/* These routines only manipulate CPU bytes. The caller pool-allocates the
 * transaction and serializes the backing across prepare/apply/rollback. A
 * platform that later makes the backing firmware-visible must flush each ring
 * after apply, issue its release barrier, then flush RingState before
 * publishing a firmware message. No such firmware publication occurs here. */
int ntasi_agx_submission_ring_publish_prepare(
    const struct ntasi_agx_submission_shadow_ring *shadow,
    const struct ntasi_agx_submission_ring_live *live,
    struct ntasi_agx_submission_ring_publish_transaction *transaction);
int ntasi_agx_submission_ring_publish_apply_entries(
    const struct ntasi_agx_submission_shadow_ring *shadow,
    struct ntasi_agx_submission_ring_live *live,
    struct ntasi_agx_submission_ring_publish_transaction *transaction);
int ntasi_agx_submission_ring_publish_wptr(
    const struct ntasi_agx_submission_shadow_ring *shadow,
    struct ntasi_agx_submission_ring_live *live,
    struct ntasi_agx_submission_ring_publish_transaction *transaction);
int ntasi_agx_submission_ring_rollback_wptr(
    const struct ntasi_agx_submission_shadow_ring *shadow,
    struct ntasi_agx_submission_ring_live *live,
    struct ntasi_agx_submission_ring_publish_transaction *transaction);
int ntasi_agx_submission_ring_rollback_entries(
    const struct ntasi_agx_submission_shadow_ring *shadow,
    struct ntasi_agx_submission_ring_live *live,
    struct ntasi_agx_submission_ring_publish_transaction *transaction);
int ntasi_agx_submission_ring_publish_commit(
    struct ntasi_agx_submission_ring_publish_transaction *transaction);
int ntasi_agx_submission_ring_publish_abort(
    struct ntasi_agx_submission_ring_publish_transaction *transaction);

#endif /* NTASI_AGX_SUBMISSION_RING_PUBLISH_H */
