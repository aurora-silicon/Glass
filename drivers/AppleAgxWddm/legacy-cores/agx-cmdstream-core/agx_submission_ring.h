/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_SUBMISSION_RING_H
#define NTASI_AGX_SUBMISSION_RING_H

/*
 * Non-live ring-span composer for one exact T6020/G14X queue reservation.
 *
 * This converts the materializer's per-pipe WorkCommand DVA lists into
 * explicit firmware-ring indices, including wraparound.  The output owns no
 * firmware-visible memory: copying it into a live ring, publishing cpu_wptr,
 * sending RunCmdQueueMsg, and ringing a doorbell are separate KMD states.
 */

#include "agx_queue_backing.h"
#include "agx_submission_materialize.h"

#include <stdint.h>

enum ntasi_agx_submission_ring_status {
    NTASI_AGX_SUBMISSION_RING_OK = 0,
    NTASI_AGX_SUBMISSION_RING_ERR_ARGUMENT = -1,
    NTASI_AGX_SUBMISSION_RING_ERR_RESERVATION = -2,
    NTASI_AGX_SUBMISSION_RING_ERR_MATERIALIZED = -3,
};

struct ntasi_agx_submission_shadow_entry {
    uint32_t ring_index;
    uint32_t reserved;
    uint64_t work_dva;
};

/* Intentionally pool-sized, not kernel-stack-sized. Only count[pipe]
 * entries in each pipe are meaningful; all remaining records are zero. */
struct ntasi_agx_submission_shadow_ring {
    uint64_t token;
    uint32_t queue_id;
    uint32_t queue_generation;
    uint8_t pipe_mask;
    uint8_t reserved[3];
    uint32_t count[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint32_t end_wptr[NTASI_AGX_QUEUE_PIPE_COUNT];
    struct ntasi_agx_submission_shadow_entry
        entries[NTASI_AGX_QUEUE_PIPE_COUNT]
               [NTASI_AGX_SUBMISSION_MAX_RING_ENTRIES];
};

/* Validates the complete input before changing out. ring_entry_count is
 * required to be the source-pinned G14X 0x500-entry geometry. */
int ntasi_agx_submission_shadow_ring_compose(
    const struct ntasi_agx_queue_reservation *reservation,
    const struct ntasi_agx_submission_materialized *materialized,
    uint32_t ring_entry_count,
    struct ntasi_agx_submission_shadow_ring *out);

#endif /* NTASI_AGX_SUBMISSION_RING_H */
