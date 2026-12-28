/* SPDX-License-Identifier: MIT */
#include "agx_heap_set.h"

#include <string.h>

static const struct ntasi_agx_heap_class_info class_info[] = {
    {NTASI_AGX_HEAP_PRIVATE_BASE, NTASI_AGX_HEAP_PRIVATE_END,
     UINT64_C(0x100000), NTASI_AGX_HEAP_ACCESS_FW_PRIVATE_RW, true, true},
    {NTASI_AGX_HEAP_GPU_RO_BASE, NTASI_AGX_HEAP_GPU_RO_END,
     UINT64_C(0x100000), NTASI_AGX_HEAP_ACCESS_GPU_RO_FW_PRIVATE_RW, true,
     true},
    {NTASI_AGX_HEAP_SHARED_BASE, NTASI_AGX_HEAP_SHARED_END,
     UINT64_C(0x100000), NTASI_AGX_HEAP_ACCESS_FW_SHARED_RW, false, false},
    {NTASI_AGX_HEAP_SHARED_RO_BASE, NTASI_AGX_HEAP_SHARED_RO_END,
     UINT64_C(0x10000), NTASI_AGX_HEAP_ACCESS_FW_SHARED_RO, false, false},
    {NTASI_AGX_HEAP_GPU_SHARED_BASE, NTASI_AGX_HEAP_GPU_SHARED_END,
     UINT64_C(0x10000), NTASI_AGX_HEAP_ACCESS_GPU_FW_SHARED_RW, false, false},
};

static bool class_valid(enum ntasi_agx_heap_class heap_class)
{
    return heap_class >= NTASI_AGX_HEAP_PRIVATE &&
           heap_class < NTASI_AGX_HEAP_CLASS_COUNT;
}
int ntasi_agx_heap_set_init(
    struct ntasi_agx_heap_set *set,
    const struct ntasi_agx_heap_runtime_starts *starts)
{
    struct ntasi_agx_heap_config configs[NTASI_AGX_HEAP_CLASS_COUNT];
    uint32_t i;

    if (set == NULL)
        return NTASI_AGX_HEAP_SET_ERR_ARGUMENT;
    /* Five heap objects make this temporary about 0x20aa0 bytes.  That is a
     * fatal kernel-stack allocation on Windows and was the direct source of
     * the PAGE_FAULT_IN_NONPAGED_AREA stack-probe bugcheck during GPU start.
     * The driver already owns the destination from nonpaged pool, so build it
     * in place instead. */
    /* Validate every small descriptor before touching the caller-owned set,
     * preserving the old all-or-nothing initialization contract without
     * recreating the oversized heap-set temporary. */
    memset(configs, 0, sizeof(configs));
    for (i = 0; i < NTASI_AGX_HEAP_CLASS_COUNT; i++) {
        uint64_t start = starts == NULL ? 0 : starts->dva[i];

        configs[i].base = start == 0 ? class_info[i].range_base : start;
        configs[i].end = class_info[i].range_end;
        configs[i].page_size = NTASI_AGX_HEAP_PAGE_SIZE;
        configs[i].min_alignment = 0x80;
        configs[i].block_size = class_info[i].block_size;
        configs[i].cpu_mapped = true;
        configs[i].keep_garbage = class_info[i].keep_garbage;
        if (configs[i].base < class_info[i].range_base ||
            configs[i].base >= configs[i].end ||
            (configs[i].base & (NTASI_AGX_HEAP_PAGE_SIZE - 1u)) != 0)
            return NTASI_AGX_HEAP_SET_ERR_ARGUMENT;
    }

    memset(set, 0, sizeof(*set));
    for (i = 0; i < NTASI_AGX_HEAP_CLASS_COUNT; i++)
        if (ntasi_agx_heap_init(&set->heaps[i], &configs[i]) !=
            NTASI_AGX_HEAP_OK)
            return NTASI_AGX_HEAP_SET_ERR_ARGUMENT;
    return NTASI_AGX_HEAP_SET_OK;
}

int ntasi_agx_heap_transaction_begin(
    const struct ntasi_agx_heap_set *set,
    struct ntasi_agx_heap_transaction *transaction)
{
    struct ntasi_agx_heap_checkpoint checkpoints[NTASI_AGX_HEAP_CLASS_COUNT];
    uint32_t i;

    if (set == NULL || transaction == NULL)
        return NTASI_AGX_HEAP_SET_ERR_ARGUMENT;
    /* Snapshot only the small checkpoints; the full transaction is retained
     * by the caller and must not be copied through a kernel-stack temporary.
     */
    memset(checkpoints, 0, sizeof(checkpoints));
    for (i = 0; i < NTASI_AGX_HEAP_CLASS_COUNT; i++) {
        if (ntasi_agx_heap_checkpoint(&set->heaps[i],
                                      &checkpoints[i]) !=
            NTASI_AGX_HEAP_OK)
            return NTASI_AGX_HEAP_SET_ERR_HEAP;
    }
    memset(transaction, 0, sizeof(*transaction));
    memcpy(transaction->checkpoints, checkpoints, sizeof(checkpoints));
    transaction->state = NTASI_AGX_HEAP_TX_OPEN;
    return NTASI_AGX_HEAP_SET_OK;
}

int ntasi_agx_heap_transaction_reserve(
    struct ntasi_agx_heap_set *set,
    struct ntasi_agx_heap_transaction *transaction,
    enum ntasi_agx_heap_class heap_class,
    uint16_t role,
    uint64_t size,
    uint64_t alignment,
    struct ntasi_agx_heap_transaction_allocation *out)
{
    struct ntasi_agx_heap_transaction_allocation record;
    struct ntasi_agx_heap_allocation allocation;
    uint32_t class_index;
    uint32_t token_index;

    if (set == NULL || transaction == NULL || out == NULL ||
        !class_valid(heap_class) ||
        transaction->state != NTASI_AGX_HEAP_TX_OPEN)
        return NTASI_AGX_HEAP_SET_ERR_ARGUMENT;
    class_index = (uint32_t)heap_class;
    token_index = transaction->token_count[class_index];
    if (transaction->allocation_count >= NTASI_AGX_HEAP_SET_MAX_ALLOCATIONS ||
        token_index >= NTASI_AGX_HEAP_MAX_NODES)
        return NTASI_AGX_HEAP_SET_ERR_CAPACITY;
    if (ntasi_agx_heap_reserve(&set->heaps[class_index], size, alignment,
                               &allocation) != NTASI_AGX_HEAP_OK)
        return NTASI_AGX_HEAP_SET_ERR_HEAP;

    memset(&record, 0, sizeof(record));
    record.allocation = allocation;
    record.role = role;
    record.heap_class = (uint8_t)heap_class;
    transaction->tokens[class_index][token_index] = allocation.token;
    transaction->token_count[class_index]++;
    transaction->allocations[transaction->allocation_count++] = record;
    *out = record;
    return NTASI_AGX_HEAP_SET_OK;
}

uint32_t ntasi_agx_heap_transaction_new_backing_count(
    const struct ntasi_agx_heap_set *set,
    const struct ntasi_agx_heap_transaction *transaction)
{
    uint32_t count = 0;
    uint32_t i;

    if (set == NULL || transaction == NULL ||
        transaction->state != NTASI_AGX_HEAP_TX_OPEN)
        return 0;
    for (i = 0; i < NTASI_AGX_HEAP_CLASS_COUNT; i++) {
        if (set->heaps[i].block_count < transaction->checkpoints[i].block_count)
            return 0;
        count += set->heaps[i].block_count -
                 transaction->checkpoints[i].block_count;
    }
    return count;
}

int ntasi_agx_heap_transaction_new_backing(
    const struct ntasi_agx_heap_set *set,
    const struct ntasi_agx_heap_transaction *transaction,
    uint32_t index,
    struct ntasi_agx_heap_backing_request *out)
{
    uint32_t i;

    if (set == NULL || transaction == NULL || out == NULL ||
        transaction->state != NTASI_AGX_HEAP_TX_OPEN)
        return NTASI_AGX_HEAP_SET_ERR_ARGUMENT;
    for (i = 0; i < NTASI_AGX_HEAP_CLASS_COUNT; i++) {
        uint32_t first = transaction->checkpoints[i].block_count;
        uint32_t count;

        if (set->heaps[i].block_count < first)
            return NTASI_AGX_HEAP_SET_ERR_STATE;
        count = set->heaps[i].block_count - first;
        if (index < count) {
            const struct ntasi_agx_heap_block *block =
                &set->heaps[i].blocks[first + index];
            struct ntasi_agx_heap_backing_request request;

            memset(&request, 0, sizeof(request));
            request.dva = block->dva;
            request.size = block->size;
            request.block_index = (uint16_t)(first + index);
            request.heap_class = (uint8_t)i;
            request.access = (uint8_t)class_info[i].access;
            request.cached = class_info[i].cached;
            *out = request;
            return NTASI_AGX_HEAP_SET_OK;
        }
        index -= count;
    }
    return NTASI_AGX_HEAP_SET_ERR_ARGUMENT;
}

static int validate_state(const struct ntasi_agx_heap_set *set,
                          const struct ntasi_agx_heap_transaction *transaction,
                          enum ntasi_agx_heap_node_state state)
{
    uint32_t i;

    for (i = 0; i < NTASI_AGX_HEAP_CLASS_COUNT; i++) {
        if (ntasi_agx_heap_validate_tokens(
                &set->heaps[i], transaction->tokens[i],
                transaction->token_count[i], state) != NTASI_AGX_HEAP_OK)
            return NTASI_AGX_HEAP_SET_ERR_HEAP;
    }
    return NTASI_AGX_HEAP_SET_OK;
}

int ntasi_agx_heap_transaction_publish(
    struct ntasi_agx_heap_set *set,
    struct ntasi_agx_heap_transaction *transaction)
{
    uint32_t i;

    if (set == NULL || transaction == NULL ||
        transaction->state != NTASI_AGX_HEAP_TX_OPEN)
        return NTASI_AGX_HEAP_SET_ERR_STATE;
    if (validate_state(set, transaction, NTASI_AGX_HEAP_NODE_RESERVED) !=
        NTASI_AGX_HEAP_SET_OK)
        return NTASI_AGX_HEAP_SET_ERR_HEAP;
    for (i = 0; i < NTASI_AGX_HEAP_CLASS_COUNT; i++) {
        (void)ntasi_agx_heap_publish_many(
            &set->heaps[i], transaction->tokens[i],
            transaction->token_count[i]);
    }
    transaction->state = NTASI_AGX_HEAP_TX_PUBLISHED;
    return NTASI_AGX_HEAP_SET_OK;
}

int ntasi_agx_heap_transaction_rollback(
    struct ntasi_agx_heap_set *set,
    struct ntasi_agx_heap_transaction *transaction)
{
    uint32_t i;

    if (set == NULL || transaction == NULL ||
        transaction->state != NTASI_AGX_HEAP_TX_OPEN)
        return NTASI_AGX_HEAP_SET_ERR_STATE;
    for (i = 0; i < NTASI_AGX_HEAP_CLASS_COUNT; i++) {
        if (ntasi_agx_heap_validate_rollback(
                &set->heaps[i], &transaction->checkpoints[i],
                transaction->tokens[i], transaction->token_count[i]) !=
            NTASI_AGX_HEAP_OK)
            return NTASI_AGX_HEAP_SET_ERR_HEAP;
    }
    for (i = 0; i < NTASI_AGX_HEAP_CLASS_COUNT; i++) {
        (void)ntasi_agx_heap_rollback_to_checkpoint(
            &set->heaps[i], &transaction->checkpoints[i],
            transaction->tokens[i], transaction->token_count[i]);
    }
    transaction->state = NTASI_AGX_HEAP_TX_ROLLED_BACK;
    return NTASI_AGX_HEAP_SET_OK;
}

int ntasi_agx_heap_transaction_abort(
    struct ntasi_agx_heap_set *set,
    struct ntasi_agx_heap_transaction *transaction)
{
    uint32_t i;

    if (set == NULL || transaction == NULL ||
        transaction->state != NTASI_AGX_HEAP_TX_OPEN)
        return NTASI_AGX_HEAP_SET_ERR_STATE;
    if (validate_state(set, transaction, NTASI_AGX_HEAP_NODE_RESERVED) !=
        NTASI_AGX_HEAP_SET_OK)
        return NTASI_AGX_HEAP_SET_ERR_HEAP;
    for (i = 0; i < NTASI_AGX_HEAP_CLASS_COUNT; i++) {
        (void)ntasi_agx_heap_abort_many(
            &set->heaps[i], transaction->tokens[i],
            transaction->token_count[i]);
    }
    transaction->state = NTASI_AGX_HEAP_TX_ROLLED_BACK;
    return NTASI_AGX_HEAP_SET_OK;
}

int ntasi_agx_heap_transaction_retire(
    struct ntasi_agx_heap_set *set,
    struct ntasi_agx_heap_transaction *transaction)
{
    uint32_t i;
    uint32_t j;

    if (set == NULL || transaction == NULL ||
        transaction->state != NTASI_AGX_HEAP_TX_PUBLISHED)
        return NTASI_AGX_HEAP_SET_ERR_STATE;
    if (validate_state(set, transaction, NTASI_AGX_HEAP_NODE_PUBLISHED) !=
        NTASI_AGX_HEAP_SET_OK)
        return NTASI_AGX_HEAP_SET_ERR_HEAP;
    for (i = 0; i < NTASI_AGX_HEAP_CLASS_COUNT; i++) {
        for (j = 0; j < transaction->token_count[i]; j++) {
            (void)ntasi_agx_heap_retire(&set->heaps[i],
                                        transaction->tokens[i][j]);
        }
    }
    transaction->state = NTASI_AGX_HEAP_TX_RETIRED;
    return NTASI_AGX_HEAP_SET_OK;
}

int ntasi_agx_heap_transaction_discard_unobserved(
    struct ntasi_agx_heap_set *set,
    struct ntasi_agx_heap_transaction *transaction)
{
    uint32_t i;

    if (set == NULL || transaction == NULL ||
        transaction->state != NTASI_AGX_HEAP_TX_PUBLISHED)
        return NTASI_AGX_HEAP_SET_ERR_STATE;
    if (validate_state(set, transaction, NTASI_AGX_HEAP_NODE_PUBLISHED) !=
        NTASI_AGX_HEAP_SET_OK)
        return NTASI_AGX_HEAP_SET_ERR_HEAP;
    for (i = 0; i < NTASI_AGX_HEAP_CLASS_COUNT; i++) {
        (void)ntasi_agx_heap_discard_published_unobserved_many(
            &set->heaps[i], transaction->tokens[i],
            transaction->token_count[i]);
    }
    transaction->state = NTASI_AGX_HEAP_TX_RETIRED;
    return NTASI_AGX_HEAP_SET_OK;
}
int ntasi_agx_heap_garbage_snapshot(
    const struct ntasi_agx_heap_set *set,
    struct ntasi_agx_heap_garbage_snapshot *out)
{
    const struct ntasi_agx_heap *private_heap;
    const struct ntasi_agx_heap *gpu_ro_heap;

    if (set == NULL || out == NULL)
        return NTASI_AGX_HEAP_SET_ERR_ARGUMENT;
    private_heap = &set->heaps[NTASI_AGX_HEAP_PRIVATE];
    gpu_ro_heap = &set->heaps[NTASI_AGX_HEAP_GPU_RO];
    if (!private_heap->config.keep_garbage ||
        !gpu_ro_heap->config.keep_garbage)
        return NTASI_AGX_HEAP_SET_ERR_STATE;

    out->private_count = private_heap->quarantine_count;
    out->gpu_ro_count = gpu_ro_heap->quarantine_count;
    out->private_bytes = private_heap->quarantined_bytes;
    out->gpu_ro_bytes = gpu_ro_heap->quarantined_bytes;
    return NTASI_AGX_HEAP_SET_OK;
}

int ntasi_agx_heap_garbage_flush_required(
    const struct ntasi_agx_heap_set *set,
    const uint32_t required[NTASI_AGX_HEAP_CLASS_COUNT],
    bool *flush_required)
{
    uint32_t i;

    if (set == NULL || required == NULL || flush_required == NULL)
        return NTASI_AGX_HEAP_SET_ERR_ARGUMENT;
    *flush_required = false;
    for (i = 0; i < NTASI_AGX_HEAP_CLASS_COUNT; i++) {
        const struct ntasi_agx_heap *heap = &set->heaps[i];
        uint32_t used;
        uint32_t free_nodes;

        if (heap->active_count > NTASI_AGX_HEAP_MAX_NODES ||
            heap->quarantine_count >
                NTASI_AGX_HEAP_MAX_NODES - heap->active_count)
            return NTASI_AGX_HEAP_SET_ERR_STATE;
        used = heap->active_count + heap->quarantine_count;
        free_nodes = NTASI_AGX_HEAP_MAX_NODES - used;
        if (required[i] > free_nodes && heap->quarantine_count != 0u)
            *flush_required = true;
    }
    return NTASI_AGX_HEAP_SET_OK;
}

int ntasi_agx_heap_garbage_collect(
    struct ntasi_agx_heap_set *set,
    const struct ntasi_agx_heap_garbage_snapshot *snapshot)
{
    struct ntasi_agx_heap *private_heap;
    struct ntasi_agx_heap *gpu_ro_heap;
    uint32_t private_collected;
    uint32_t gpu_ro_collected;

    if (set == NULL || snapshot == NULL)
        return NTASI_AGX_HEAP_SET_ERR_ARGUMENT;
    private_heap = &set->heaps[NTASI_AGX_HEAP_PRIVATE];
    gpu_ro_heap = &set->heaps[NTASI_AGX_HEAP_GPU_RO];
    if (!private_heap->config.keep_garbage ||
        !gpu_ro_heap->config.keep_garbage ||
        snapshot->private_count > private_heap->quarantine_count ||
        snapshot->gpu_ro_count > gpu_ro_heap->quarantine_count ||
        snapshot->private_bytes > private_heap->quarantined_bytes ||
        snapshot->gpu_ro_bytes > gpu_ro_heap->quarantined_bytes)
        return NTASI_AGX_HEAP_SET_ERR_STATE;

    private_collected = ntasi_agx_heap_collect_garbage(
        private_heap, snapshot->private_count);
    gpu_ro_collected = ntasi_agx_heap_collect_garbage(
        gpu_ro_heap, snapshot->gpu_ro_count);
    if (private_collected != snapshot->private_count ||
        gpu_ro_collected != snapshot->gpu_ro_count)
        return NTASI_AGX_HEAP_SET_ERR_HEAP;
    return NTASI_AGX_HEAP_SET_OK;
}
