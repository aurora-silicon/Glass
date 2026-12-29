/* SPDX-License-Identifier: MIT */

#include "agx_submission_ring_publish.h"

#include <string.h>

#define NTASI_AGX_RING_PUBLISH_PREPARED 1u
#define NTASI_AGX_RING_PUBLISH_ENTRIES 2u
#define NTASI_AGX_RING_PUBLISH_WPTR 3u

static uint32_t load_u32(const uint8_t *p)
{
    return *(const volatile uint32_t *)(const void *)p;
}

static uint64_t load_u64(const uint8_t *p)
{
    return *(const volatile uint64_t *)(const void *)p;
}

static void store_u32(uint8_t *p, uint32_t value)
{
    *(volatile uint32_t *)(void *)p = value;
}

static void store_u64(uint8_t *p, uint64_t value)
{
    *(volatile uint64_t *)(void *)p = value;
}

static uint32_t ring_subtract(uint32_t end, uint32_t count)
{
    return (uint32_t)(((uint64_t)end +
                       (uint64_t)NTASI_AGX_G14X_WQ_ENTRY_COUNT -
                       (uint64_t)count) %
                      NTASI_AGX_G14X_WQ_ENTRY_COUNT);
}

static int validate_buffers(
    const struct ntasi_agx_submission_ring_live *live)
{
    uint32_t pipe;

    if (live == NULL || live->queue_id == 0 ||
        live->queue_id > NTASI_AGX_QUEUE_MAX_LOGICAL ||
        live->queue_generation == 0)
        return NTASI_AGX_RING_PUBLISH_ERR_ARGUMENT;
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++)
        if (live->ring[pipe].data == NULL ||
            ((uintptr_t)live->ring[pipe].data & (uintptr_t)7u) != 0 ||
            live->ring[pipe].size < NTASI_AGX_G14X_RING_BYTES ||
            live->ring[pipe].dva == 0 ||
            (live->ring[pipe].dva & UINT64_C(7)) != 0 ||
            live->ring_state[pipe].data == NULL ||
            ((uintptr_t)live->ring_state[pipe].data & (uintptr_t)3u) != 0 ||
            live->ring_state[pipe].size <
                NTASI_AGX_G14X_RING_STATE_ALLOC_SIZE ||
            live->ring_state[pipe].dva == 0 ||
            (live->ring_state[pipe].dva & UINT64_C(3)) != 0)
            return NTASI_AGX_RING_PUBLISH_ERR_ARGUMENT;
    return NTASI_AGX_RING_PUBLISH_OK;
}

static int validate_shadow(
    const struct ntasi_agx_submission_shadow_ring *shadow)
{
    uint32_t pipe;

    if (shadow == NULL || shadow->token == 0 || shadow->queue_id == 0 ||
        shadow->queue_id > NTASI_AGX_QUEUE_MAX_LOGICAL ||
        shadow->queue_generation == 0 || shadow->pipe_mask == 0 ||
        (shadow->pipe_mask & ~NTASI_AGX_QUEUE_PIPE_ALL_BITS) != 0 ||
        shadow->reserved[0] != 0 || shadow->reserved[1] != 0 ||
        shadow->reserved[2] != 0)
        return NTASI_AGX_RING_PUBLISH_ERR_SHADOW;
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        uint32_t count = shadow->count[pipe];
        uint32_t start;
        uint32_t i;

        if ((shadow->pipe_mask & (1u << pipe)) == 0) {
            if (count != 0 || shadow->end_wptr[pipe] != 0)
                return NTASI_AGX_RING_PUBLISH_ERR_SHADOW;
            for (i = 0; i < NTASI_AGX_SUBMISSION_MAX_RING_ENTRIES; i++)
                if (shadow->entries[pipe][i].ring_index != 0 ||
                    shadow->entries[pipe][i].reserved != 0 ||
                    shadow->entries[pipe][i].work_dva != 0)
                    return NTASI_AGX_RING_PUBLISH_ERR_SHADOW;
            continue;
        }
        if (count == 0 || count > NTASI_AGX_SUBMISSION_MAX_RING_ENTRIES ||
            count >= NTASI_AGX_G14X_WQ_ENTRY_COUNT ||
            shadow->end_wptr[pipe] >= NTASI_AGX_G14X_WQ_ENTRY_COUNT)
            return NTASI_AGX_RING_PUBLISH_ERR_SHADOW;
        start = ring_subtract(shadow->end_wptr[pipe], count);
        for (i = 0; i < count; i++) {
            const struct ntasi_agx_submission_shadow_entry *entry =
                &shadow->entries[pipe][i];
            uint32_t expected = (start + i) %
                                NTASI_AGX_G14X_WQ_ENTRY_COUNT;

            if (entry->ring_index != expected || entry->reserved != 0 ||
                entry->work_dva == 0 ||
                (entry->work_dva & UINT64_C(7)) != 0)
                return NTASI_AGX_RING_PUBLISH_ERR_SHADOW;
        }
        for (; i < NTASI_AGX_SUBMISSION_MAX_RING_ENTRIES; i++)
            if (shadow->entries[pipe][i].ring_index != 0 ||
                shadow->entries[pipe][i].reserved != 0 ||
                shadow->entries[pipe][i].work_dva != 0)
                return NTASI_AGX_RING_PUBLISH_ERR_SHADOW;
    }
    return NTASI_AGX_RING_PUBLISH_OK;
}

int ntasi_agx_submission_ring_publish_prepare(
    const struct ntasi_agx_submission_shadow_ring *shadow,
    const struct ntasi_agx_submission_ring_live *live,
    struct ntasi_agx_submission_ring_publish_transaction *transaction)
{
    uint32_t pipe;
    int rc;

    if (transaction == NULL)
        return NTASI_AGX_RING_PUBLISH_ERR_ARGUMENT;
    rc = validate_shadow(shadow);
    if (rc != NTASI_AGX_RING_PUBLISH_OK)
        return rc;
    rc = validate_buffers(live);
    if (rc != NTASI_AGX_RING_PUBLISH_OK)
        return rc;
    if (live->queue_id != shadow->queue_id ||
        live->queue_generation != shadow->queue_generation)
        return NTASI_AGX_RING_PUBLISH_ERR_STALE;
    /* Complete every fallible check before touching the caller's pool record.
     * The caller's queue serialization makes the following snapshot stable. */
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        uint32_t count = shadow->count[pipe];
        uint32_t start = count == 0 ? 0 :
            ring_subtract(shadow->end_wptr[pipe], count);

        if (count != 0 && load_u32(
                live->ring_state[pipe].data +
                NTASI_AGX_G14X_RING_CPU_WPTR) != start)
            return NTASI_AGX_RING_PUBLISH_ERR_STALE;
    }

    memset(transaction, 0, sizeof(*transaction));
    transaction->token = shadow->token;
    transaction->queue_id = shadow->queue_id;
    transaction->queue_generation = shadow->queue_generation;
    transaction->pipe_mask = shadow->pipe_mask;
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        uint32_t count = shadow->count[pipe];
        uint32_t start = count == 0 ? 0 :
            ring_subtract(shadow->end_wptr[pipe], count);
        uint32_t i;

        transaction->ring_cpu[pipe] =
            (uintptr_t)live->ring[pipe].data;
        transaction->ring_state_cpu[pipe] =
            (uintptr_t)live->ring_state[pipe].data;
        transaction->ring_dva[pipe] = live->ring[pipe].dva;
        transaction->ring_state_dva[pipe] = live->ring_state[pipe].dva;
        transaction->count[pipe] = count;
        transaction->start_wptr[pipe] = start;
        transaction->end_wptr[pipe] = shadow->end_wptr[pipe];
        for (i = 0; i < count; i++) {
            uint32_t index = shadow->entries[pipe][i].ring_index;

            transaction->before[pipe][i] = load_u64(
                live->ring[pipe].data + (size_t)index * sizeof(uint64_t));
            transaction->after[pipe][i] =
                shadow->entries[pipe][i].work_dva;
        }
    }
    transaction->state = NTASI_AGX_RING_PUBLISH_PREPARED;
    return NTASI_AGX_RING_PUBLISH_OK;
}

static int validate_transaction(
    const struct ntasi_agx_submission_shadow_ring *shadow,
    const struct ntasi_agx_submission_ring_publish_transaction *transaction,
    uint8_t state)
{
    uint32_t pipe;
    int rc;

    if (shadow == NULL || transaction == NULL || transaction->state != state)
        return NTASI_AGX_RING_PUBLISH_ERR_STATE;
    rc = validate_shadow(shadow);
    if (rc != NTASI_AGX_RING_PUBLISH_OK)
        return rc;
    if (transaction->token != shadow->token ||
        transaction->queue_id != shadow->queue_id ||
        transaction->queue_generation != shadow->queue_generation ||
        transaction->pipe_mask != shadow->pipe_mask ||
        transaction->reserved[0] != 0 || transaction->reserved[1] != 0)
        return NTASI_AGX_RING_PUBLISH_ERR_STALE;
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        uint32_t count = shadow->count[pipe];
        uint32_t start = count == 0 ? 0 :
            ring_subtract(shadow->end_wptr[pipe], count);
        uint32_t i;

        if (transaction->count[pipe] != count ||
            transaction->start_wptr[pipe] != start ||
            transaction->end_wptr[pipe] != shadow->end_wptr[pipe])
            return NTASI_AGX_RING_PUBLISH_ERR_STALE;
        for (i = 0; i < count; i++)
            if (transaction->after[pipe][i] !=
                shadow->entries[pipe][i].work_dva)
                return NTASI_AGX_RING_PUBLISH_ERR_STALE;
        for (; i < NTASI_AGX_SUBMISSION_MAX_RING_ENTRIES; i++)
            if (transaction->before[pipe][i] != 0 ||
                transaction->after[pipe][i] != 0)
                return NTASI_AGX_RING_PUBLISH_ERR_STALE;
    }
    return NTASI_AGX_RING_PUBLISH_OK;
}

static int validate_backing_identity(
    const struct ntasi_agx_submission_ring_live *live,
    const struct ntasi_agx_submission_ring_publish_transaction *transaction)
{
    uint32_t pipe;

    if (live->queue_id != transaction->queue_id ||
        live->queue_generation != transaction->queue_generation)
        return NTASI_AGX_RING_PUBLISH_ERR_STALE;
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        if (transaction->ring_cpu[pipe] !=
                (uintptr_t)live->ring[pipe].data ||
            transaction->ring_state_cpu[pipe] !=
                (uintptr_t)live->ring_state[pipe].data ||
            transaction->ring_dva[pipe] != live->ring[pipe].dva ||
            transaction->ring_state_dva[pipe] !=
                live->ring_state[pipe].dva)
            return NTASI_AGX_RING_PUBLISH_ERR_STALE;
    }
    return NTASI_AGX_RING_PUBLISH_OK;
}

static int validate_entries(
    const struct ntasi_agx_submission_ring_live *live,
    const struct ntasi_agx_submission_shadow_ring *shadow,
    const struct ntasi_agx_submission_ring_publish_transaction *transaction,
    bool after)
{
    uint32_t pipe;

    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        uint32_t count = transaction->count[pipe];
        uint32_t i;

        for (i = 0; i < count; i++) {
            uint32_t index = shadow->entries[pipe][i].ring_index;
            uint64_t expected = after ? transaction->after[pipe][i] :
                                        transaction->before[pipe][i];

            if (load_u64(live->ring[pipe].data +
                         (size_t)index * sizeof(uint64_t)) != expected)
                return NTASI_AGX_RING_PUBLISH_ERR_STALE;
        }
    }
    return NTASI_AGX_RING_PUBLISH_OK;
}

static int validate_wptrs(
    const struct ntasi_agx_submission_ring_live *live,
    const struct ntasi_agx_submission_ring_publish_transaction *transaction,
    bool after)
{
    uint32_t pipe;

    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        uint32_t expected_wptr;

        if (transaction->count[pipe] == 0)
            continue;
        expected_wptr = after ? transaction->end_wptr[pipe] :
                                transaction->start_wptr[pipe];
        if (load_u32(live->ring_state[pipe].data +
                     NTASI_AGX_G14X_RING_CPU_WPTR) != expected_wptr)
            return NTASI_AGX_RING_PUBLISH_ERR_STALE;
    }
    return NTASI_AGX_RING_PUBLISH_OK;
}

static void write_entries(
    struct ntasi_agx_submission_ring_live *live,
    const struct ntasi_agx_submission_shadow_ring *shadow,
    const struct ntasi_agx_submission_ring_publish_transaction *transaction,
    bool after)
{
    uint32_t pipe;

    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        uint32_t count = transaction->count[pipe];
        uint32_t i;

        for (i = 0; i < count; i++) {
            uint32_t index = shadow->entries[pipe][i].ring_index;
            uint64_t value = after ? transaction->after[pipe][i] :
                                     transaction->before[pipe][i];

            store_u64(live->ring[pipe].data +
                      (size_t)index * sizeof(uint64_t), value);
        }
    }
}

static void write_wptrs(
    struct ntasi_agx_submission_ring_live *live,
    const struct ntasi_agx_submission_ring_publish_transaction *transaction,
    bool after)
{
    uint32_t pipe;

    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++)
        if (transaction->count[pipe] != 0)
            store_u32(live->ring_state[pipe].data +
                      NTASI_AGX_G14X_RING_CPU_WPTR,
                      after ? transaction->end_wptr[pipe] :
                              transaction->start_wptr[pipe]);
}

int ntasi_agx_submission_ring_publish_apply_entries(
    const struct ntasi_agx_submission_shadow_ring *shadow,
    struct ntasi_agx_submission_ring_live *live,
    struct ntasi_agx_submission_ring_publish_transaction *transaction)
{
    int rc = validate_transaction(
        shadow, transaction, NTASI_AGX_RING_PUBLISH_PREPARED);

    if (rc != NTASI_AGX_RING_PUBLISH_OK)
        return rc;
    if (validate_buffers(live) != NTASI_AGX_RING_PUBLISH_OK)
        return NTASI_AGX_RING_PUBLISH_ERR_ARGUMENT;
    rc = validate_backing_identity(live, transaction);
    if (rc == NTASI_AGX_RING_PUBLISH_OK)
        rc = validate_wptrs(live, transaction, false);
    if (rc == NTASI_AGX_RING_PUBLISH_OK)
        rc = validate_entries(live, shadow, transaction, false);
    if (rc != NTASI_AGX_RING_PUBLISH_OK)
        return rc;
    write_entries(live, shadow, transaction, true);
    transaction->state = NTASI_AGX_RING_PUBLISH_ENTRIES;
    return NTASI_AGX_RING_PUBLISH_OK;
}

int ntasi_agx_submission_ring_publish_wptr(
    const struct ntasi_agx_submission_shadow_ring *shadow,
    struct ntasi_agx_submission_ring_live *live,
    struct ntasi_agx_submission_ring_publish_transaction *transaction)
{
    int rc = validate_transaction(
        shadow, transaction, NTASI_AGX_RING_PUBLISH_ENTRIES);

    if (rc != NTASI_AGX_RING_PUBLISH_OK)
        return rc;
    if (validate_buffers(live) != NTASI_AGX_RING_PUBLISH_OK)
        return NTASI_AGX_RING_PUBLISH_ERR_ARGUMENT;
    rc = validate_backing_identity(live, transaction);
    if (rc == NTASI_AGX_RING_PUBLISH_OK)
        rc = validate_wptrs(live, transaction, false);
    if (rc == NTASI_AGX_RING_PUBLISH_OK)
        rc = validate_entries(live, shadow, transaction, true);
    if (rc != NTASI_AGX_RING_PUBLISH_OK)
        return rc;
    write_wptrs(live, transaction, true);
    transaction->state = NTASI_AGX_RING_PUBLISH_WPTR;
    return NTASI_AGX_RING_PUBLISH_OK;
}

int ntasi_agx_submission_ring_rollback_wptr(
    const struct ntasi_agx_submission_shadow_ring *shadow,
    struct ntasi_agx_submission_ring_live *live,
    struct ntasi_agx_submission_ring_publish_transaction *transaction)
{
    int rc = validate_transaction(
        shadow, transaction, NTASI_AGX_RING_PUBLISH_WPTR);

    if (rc != NTASI_AGX_RING_PUBLISH_OK)
        return rc;
    if (validate_buffers(live) != NTASI_AGX_RING_PUBLISH_OK)
        return NTASI_AGX_RING_PUBLISH_ERR_ARGUMENT;
    rc = validate_backing_identity(live, transaction);
    if (rc == NTASI_AGX_RING_PUBLISH_OK)
        rc = validate_wptrs(live, transaction, true);
    if (rc == NTASI_AGX_RING_PUBLISH_OK)
        rc = validate_entries(live, shadow, transaction, true);
    if (rc != NTASI_AGX_RING_PUBLISH_OK)
        return rc;
    write_wptrs(live, transaction, false);
    transaction->state = NTASI_AGX_RING_PUBLISH_ENTRIES;
    return NTASI_AGX_RING_PUBLISH_OK;
}

int ntasi_agx_submission_ring_rollback_entries(
    const struct ntasi_agx_submission_shadow_ring *shadow,
    struct ntasi_agx_submission_ring_live *live,
    struct ntasi_agx_submission_ring_publish_transaction *transaction)
{
    int rc = validate_transaction(
        shadow, transaction, NTASI_AGX_RING_PUBLISH_ENTRIES);

    if (rc != NTASI_AGX_RING_PUBLISH_OK)
        return rc;
    if (validate_buffers(live) != NTASI_AGX_RING_PUBLISH_OK)
        return NTASI_AGX_RING_PUBLISH_ERR_ARGUMENT;
    rc = validate_backing_identity(live, transaction);
    if (rc == NTASI_AGX_RING_PUBLISH_OK)
        rc = validate_wptrs(live, transaction, false);
    if (rc == NTASI_AGX_RING_PUBLISH_OK)
        rc = validate_entries(live, shadow, transaction, true);
    if (rc != NTASI_AGX_RING_PUBLISH_OK)
        return rc;
    write_entries(live, shadow, transaction, false);
    transaction->state = NTASI_AGX_RING_PUBLISH_PREPARED;
    return NTASI_AGX_RING_PUBLISH_OK;
}

int ntasi_agx_submission_ring_publish_commit(
    struct ntasi_agx_submission_ring_publish_transaction *transaction)
{
    if (transaction == NULL ||
        transaction->state != NTASI_AGX_RING_PUBLISH_WPTR)
        return NTASI_AGX_RING_PUBLISH_ERR_STATE;
    memset(transaction, 0, sizeof(*transaction));
    return NTASI_AGX_RING_PUBLISH_OK;
}

int ntasi_agx_submission_ring_publish_abort(
    struct ntasi_agx_submission_ring_publish_transaction *transaction)
{
    if (transaction == NULL ||
        transaction->state != NTASI_AGX_RING_PUBLISH_PREPARED)
        return NTASI_AGX_RING_PUBLISH_ERR_STATE;
    memset(transaction, 0, sizeof(*transaction));
    return NTASI_AGX_RING_PUBLISH_OK;
}
