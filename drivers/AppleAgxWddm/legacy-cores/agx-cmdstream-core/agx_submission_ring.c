/* SPDX-License-Identifier: MIT */

#include "agx_submission_ring.h"

#include <stddef.h>
#include <string.h>

static uint32_t ring_advance(uint32_t start, uint32_t count,
                             uint32_t ring_count)
{
    return (uint32_t)(((uint64_t)start + (uint64_t)count) % ring_count);
}

int ntasi_agx_submission_shadow_ring_compose(
    const struct ntasi_agx_queue_reservation *reservation,
    const struct ntasi_agx_submission_materialized *materialized,
    uint32_t ring_entry_count,
    struct ntasi_agx_submission_shadow_ring *out)
{
    uint32_t pipe;

    if (reservation == NULL || materialized == NULL || out == NULL ||
        ring_entry_count != NTASI_AGX_G14X_WQ_ENTRY_COUNT)
        return NTASI_AGX_SUBMISSION_RING_ERR_ARGUMENT;
    if (reservation->token == 0 || reservation->queue_id == 0 ||
        reservation->queue_id > NTASI_AGX_QUEUE_MAX_LOGICAL ||
        reservation->queue_generation == 0 || reservation->pipe_mask == 0 ||
        (reservation->pipe_mask & ~NTASI_AGX_QUEUE_PIPE_ALL_BITS) != 0 ||
        (reservation->new_pipe_mask & ~reservation->pipe_mask) != 0)
        return NTASI_AGX_SUBMISSION_RING_ERR_RESERVATION;

    /* Full preflight makes the function atomic with respect to out. */
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        uint32_t count = reservation->command_count[pipe];
        uint32_t i;
        int used = (reservation->pipe_mask & (1u << pipe)) != 0;

        if (!used) {
            if (count != 0 || reservation->event_count[pipe] != 0 ||
                reservation->start_wptr[pipe] != 0 ||
                reservation->end_wptr[pipe] != 0 ||
                materialized->ring_count[pipe] != 0)
                return NTASI_AGX_SUBMISSION_RING_ERR_RESERVATION;
            for (i = 0; i < NTASI_AGX_SUBMISSION_MAX_RING_ENTRIES; i++)
                if (materialized->ring_dva[pipe][i] != 0)
                    return NTASI_AGX_SUBMISSION_RING_ERR_MATERIALIZED;
            continue;
        }
        if (count == 0 ||
            count > NTASI_AGX_SUBMISSION_MAX_RING_ENTRIES ||
            count >= ring_entry_count ||
            reservation->event_count[pipe] == 0 ||
            reservation->event_count[pipe] > count ||
            reservation->event_slot[pipe] >=
                NTASI_AGX_QUEUE_EVENT_SLOTS ||
            reservation->start_wptr[pipe] >= ring_entry_count ||
            reservation->end_wptr[pipe] >= ring_entry_count ||
            reservation->end_wptr[pipe] !=
                ring_advance(reservation->start_wptr[pipe], count,
                             ring_entry_count))
            return NTASI_AGX_SUBMISSION_RING_ERR_RESERVATION;
        if (materialized->ring_count[pipe] != count)
            return NTASI_AGX_SUBMISSION_RING_ERR_MATERIALIZED;
        for (i = 0; i < count; i++) {
            uint64_t dva = materialized->ring_dva[pipe][i];

            if (dva == 0 || (dva & (uint64_t)(sizeof(uint64_t) - 1u)) != 0)
                return NTASI_AGX_SUBMISSION_RING_ERR_MATERIALIZED;
        }
        for (; i < NTASI_AGX_SUBMISSION_MAX_RING_ENTRIES; i++)
            if (materialized->ring_dva[pipe][i] != 0)
                return NTASI_AGX_SUBMISSION_RING_ERR_MATERIALIZED;
    }

    memset(out, 0, sizeof(*out));
    out->token = reservation->token;
    out->queue_id = reservation->queue_id;
    out->queue_generation = reservation->queue_generation;
    out->pipe_mask = reservation->pipe_mask;
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        uint32_t count = reservation->command_count[pipe];
        uint32_t i;

        out->count[pipe] = count;
        out->end_wptr[pipe] = reservation->end_wptr[pipe];
        for (i = 0; i < count; i++) {
            out->entries[pipe][i].ring_index = ring_advance(
                reservation->start_wptr[pipe], i, ring_entry_count);
            out->entries[pipe][i].work_dva =
                materialized->ring_dva[pipe][i];
        }
    }
    return NTASI_AGX_SUBMISSION_RING_OK;
}
