/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_SUBMISSION_OWNER_H
#define NTASI_AGX_SUBMISSION_OWNER_H

/* Allocation-free token -> platform completion-owner lifetime registry. */

#include "agx_queue.h"

#include <stdbool.h>
#include <stdint.h>

#define NTASI_AGX_SUBMISSION_OWNER_MAX NTASI_AGX_QUEUE_MAX_SUBMISSIONS
#define NTASI_AGX_SUBMISSION_OWNER_NO_SLOT UINT32_MAX

enum ntasi_agx_submission_owner_status {
    NTASI_AGX_SUBMISSION_OWNER_OK = 0,
    NTASI_AGX_SUBMISSION_OWNER_ERR_ARGUMENT = -1,
    NTASI_AGX_SUBMISSION_OWNER_ERR_NOT_FOUND = -2,
    NTASI_AGX_SUBMISSION_OWNER_ERR_NO_SPACE = -3,
    NTASI_AGX_SUBMISSION_OWNER_ERR_STATE = -4,
    NTASI_AGX_SUBMISSION_OWNER_ERR_STALE = -5,
};

enum ntasi_agx_submission_owner_state {
    NTASI_AGX_SUBMISSION_OWNER_FREE = 0,
    NTASI_AGX_SUBMISSION_OWNER_PREPARED = 1,
    NTASI_AGX_SUBMISSION_OWNER_ARMED = 2,
    NTASI_AGX_SUBMISSION_OWNER_TERMINAL = 3,
};

struct ntasi_agx_submission_owner_record {
    uint64_t token;
    uint32_t queue_id;
    uint32_t queue_generation;
    enum ntasi_agx_submission_owner_state state;
    bool succeeded;
    enum ntasi_agx_queue_fault fault;
};

struct ntasi_agx_submission_owner_store {
    struct ntasi_agx_submission_owner_record
        records[NTASI_AGX_SUBMISSION_OWNER_MAX];
};

void ntasi_agx_submission_owner_store_init(
    struct ntasi_agx_submission_owner_store *store);
int ntasi_agx_submission_owner_register(
    struct ntasi_agx_submission_owner_store *store, uint64_t token,
    uint32_t queue_id, uint32_t queue_generation, uint32_t *out_slot);
int ntasi_agx_submission_owner_validate_prepared(
    const struct ntasi_agx_submission_owner_store *store, uint32_t slot,
    uint64_t token, uint32_t queue_id, uint32_t queue_generation);
int ntasi_agx_submission_owner_arm(
    struct ntasi_agx_submission_owner_store *store, uint32_t slot,
    uint64_t token);
int ntasi_agx_submission_owner_unarm(
    struct ntasi_agx_submission_owner_store *store, uint32_t slot,
    uint64_t token);
int ntasi_agx_submission_owner_abort(
    struct ntasi_agx_submission_owner_store *store, uint32_t slot,
    uint64_t token);

/* ARMED -> TERMINAL. Repeating the exact outcome is idempotent, allowing a
 * dispatcher to retry after signaling fences but before queue-outcome take. */
int ntasi_agx_submission_owner_mark_outcome(
    struct ntasi_agx_submission_owner_store *store, uint64_t token,
    uint32_t queue_id, uint32_t queue_generation, bool succeeded,
    enum ntasi_agx_queue_fault fault, uint32_t *out_slot);
int ntasi_agx_submission_owner_release_terminal(
    struct ntasi_agx_submission_owner_store *store, uint32_t slot,
    uint64_t token);

#endif /* NTASI_AGX_SUBMISSION_OWNER_H */
