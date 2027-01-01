/* SPDX-License-Identifier: MIT */
#include "agx_vm_heap.h"

#include <string.h>

static bool class_valid(enum ntasi_agx_vm_heap_class heap_class)
{
    return heap_class >= NTASI_AGX_VM_HEAP_GPU_SHARED &&
           (uint32_t)heap_class < NTASI_AGX_VM_HEAP_CLASS_COUNT;
}

static bool align_up(uint64_t value, uint64_t alignment, uint64_t *out)
{
    uint64_t mask = alignment - 1u;

    if (value > UINT64_MAX - mask)
        return false;
    *out = (value + mask) & ~mask;
    return true;
}

static int ntasi_agx_vm_heap_split(
    uint64_t kernel_start,
    uint64_t kernel_end,
    struct ntasi_agx_vm_heap_class_info
        out[NTASI_AGX_VM_HEAP_CLASS_COUNT])
{
    struct ntasi_agx_vm_heap_class_info
        result[NTASI_AGX_VM_HEAP_CLASS_COUNT];
    uint64_t aligned_start;
    uint64_t aligned_end;
    uint64_t half_size;
    uint64_t split;

    if (out == NULL || kernel_start >= kernel_end ||
        ((kernel_start | kernel_end) &
         (NTASI_AGX_VM_HEAP_UAT_PAGE_SIZE - 1u)) != 0 ||
        !align_up(kernel_start, NTASI_AGX_VM_HEAP_MIN_ALIGNMENT,
                  &aligned_start))
        return NTASI_AGX_VM_HEAP_ERR_ARGUMENT;
    aligned_end = kernel_end & ~(NTASI_AGX_VM_HEAP_MIN_ALIGNMENT - 1u);
    if (aligned_start >= aligned_end)
        return NTASI_AGX_VM_HEAP_ERR_ARGUMENT;
    half_size = ((aligned_end - aligned_start) >> 1) &
                ~(NTASI_AGX_VM_HEAP_MIN_ALIGNMENT - 1u);
    if (half_size == 0 || aligned_start > UINT64_MAX - half_size)
        return NTASI_AGX_VM_HEAP_ERR_ARGUMENT;
    split = aligned_start + half_size;
    if (split >= aligned_end)
        return NTASI_AGX_VM_HEAP_ERR_ARGUMENT;

    memset(result, 0, sizeof(result));
    result[NTASI_AGX_VM_HEAP_GPU_SHARED].range_base = aligned_start;
    result[NTASI_AGX_VM_HEAP_GPU_SHARED].range_end = split;
    result[NTASI_AGX_VM_HEAP_GPU_SHARED].block_size =
        NTASI_AGX_VM_HEAP_GPU_BLOCK_SIZE;
    result[NTASI_AGX_VM_HEAP_GPU_SHARED].access =
        NTASI_AGX_VM_HEAP_ACCESS_GPU_SHARED_RW;
    result[NTASI_AGX_VM_HEAP_GPU_SHARED].cached = false;
    result[NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE].range_base = split;
    result[NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE].range_end = aligned_end;
    result[NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE].block_size =
        NTASI_AGX_VM_HEAP_GPU_FW_BLOCK_SIZE;
    result[NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE].access =
        NTASI_AGX_VM_HEAP_ACCESS_GPU_FW_PRIVATE_RW;
    result[NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE].cached = true;
    memcpy(out, result, sizeof(result));
    return NTASI_AGX_VM_HEAP_OK;
}

int ntasi_agx_vm_heap_set_init(struct ntasi_agx_vm_heap_set *set,
                               uint64_t kernel_start,
                               uint64_t kernel_end)
{
    struct ntasi_agx_vm_heap_class_info info[
        NTASI_AGX_VM_HEAP_CLASS_COUNT];

    if (set == NULL)
        return NTASI_AGX_VM_HEAP_ERR_ARGUMENT;
    /* Keep only the two small descriptors on the stack.  The old temporary
     * contained two large heaps and reserved roughly 53 KiB of kernel stack
     * during VM creation. */
    if (ntasi_agx_vm_heap_split(kernel_start, kernel_end, info) !=
        NTASI_AGX_VM_HEAP_OK)
        return NTASI_AGX_VM_HEAP_ERR_ARGUMENT;
    memset(set, 0, sizeof(*set));

    for (uint32_t i = 0; i < NTASI_AGX_VM_HEAP_CLASS_COUNT; i++) {
        struct ntasi_agx_heap_config config;

        memset(&config, 0, sizeof(config));
        config.base = info[i].range_base;
        config.end = info[i].range_end;
        config.page_size = NTASI_AGX_VM_HEAP_UAT_PAGE_SIZE;
        config.min_alignment = NTASI_AGX_VM_HEAP_MIN_ALIGNMENT;
        config.block_size = info[i].block_size;
        config.cpu_mapped = true;
        config.keep_garbage = false;
        if (ntasi_agx_heap_init(&set->heaps[i], &config) !=
            NTASI_AGX_HEAP_OK)
            return NTASI_AGX_VM_HEAP_ERR_ARGUMENT;
        set->info[i] = info[i];
    }
    return NTASI_AGX_VM_HEAP_OK;
}
int ntasi_agx_vm_heap_transaction_begin(
    const struct ntasi_agx_vm_heap_set *set,
    struct ntasi_agx_vm_heap_transaction *transaction)
{
    struct ntasi_agx_heap_checkpoint checkpoints[
        NTASI_AGX_VM_HEAP_CLASS_COUNT];

    if (set == NULL || transaction == NULL)
        return NTASI_AGX_VM_HEAP_ERR_ARGUMENT;
    memset(checkpoints, 0, sizeof(checkpoints));
    for (uint32_t i = 0; i < NTASI_AGX_VM_HEAP_CLASS_COUNT; i++) {
        if (ntasi_agx_heap_checkpoint(&set->heaps[i],
                                      &checkpoints[i]) !=
            NTASI_AGX_HEAP_OK)
            return NTASI_AGX_VM_HEAP_ERR_HEAP;
    }
    memset(transaction, 0, sizeof(*transaction));
    memcpy(transaction->checkpoints, checkpoints, sizeof(checkpoints));
    transaction->state = NTASI_AGX_VM_HEAP_TX_OPEN;
    return NTASI_AGX_VM_HEAP_OK;
}

int ntasi_agx_vm_heap_transaction_reserve(
    struct ntasi_agx_vm_heap_set *set,
    struct ntasi_agx_vm_heap_transaction *transaction,
    enum ntasi_agx_vm_heap_class heap_class,
    uint16_t role,
    uint64_t size,
    uint64_t alignment,
    struct ntasi_agx_vm_heap_transaction_allocation *out)
{
    struct ntasi_agx_vm_heap_transaction_allocation record;
    struct ntasi_agx_heap_allocation allocation;
    uint32_t class_index;
    uint32_t token_index;
    int result;

    if (set == NULL || transaction == NULL || out == NULL ||
        !class_valid(heap_class) ||
        transaction->state != NTASI_AGX_VM_HEAP_TX_OPEN)
        return NTASI_AGX_VM_HEAP_ERR_ARGUMENT;
    class_index = (uint32_t)heap_class;
    token_index = transaction->token_count[class_index];
    if (transaction->allocation_count >=
            NTASI_AGX_VM_HEAP_MAX_ALLOCATIONS ||
        token_index >= NTASI_AGX_HEAP_MAX_NODES)
        return NTASI_AGX_VM_HEAP_ERR_CAPACITY;
    result = ntasi_agx_heap_reserve(&set->heaps[class_index], size, alignment,
                                    &allocation);
    if (result == NTASI_AGX_HEAP_ERR_CAPACITY)
        return NTASI_AGX_VM_HEAP_ERR_FULL;
    if (result != NTASI_AGX_HEAP_OK)
        return NTASI_AGX_VM_HEAP_ERR_HEAP;

    memset(&record, 0, sizeof(record));
    record.allocation = allocation;
    record.role = role;
    record.heap_class = (uint8_t)heap_class;
    transaction->tokens[class_index][token_index] = allocation.token;
    transaction->token_count[class_index]++;
    transaction->allocations[transaction->allocation_count++] = record;
    *out = record;
    return NTASI_AGX_VM_HEAP_OK;
}

uint32_t ntasi_agx_vm_heap_transaction_new_backing_count(
    const struct ntasi_agx_vm_heap_set *set,
    const struct ntasi_agx_vm_heap_transaction *transaction)
{
    uint32_t count = 0;

    if (set == NULL || transaction == NULL ||
        transaction->state != NTASI_AGX_VM_HEAP_TX_OPEN)
        return 0;
    for (uint32_t i = 0; i < NTASI_AGX_VM_HEAP_CLASS_COUNT; i++) {
        if (set->heaps[i].block_count <
            transaction->checkpoints[i].block_count)
            return 0;
        count += set->heaps[i].block_count -
                 transaction->checkpoints[i].block_count;
    }
    return count;
}

int ntasi_agx_vm_heap_transaction_new_backing(
    const struct ntasi_agx_vm_heap_set *set,
    const struct ntasi_agx_vm_heap_transaction *transaction,
    uint32_t index,
    struct ntasi_agx_vm_heap_backing_request *out)
{
    if (set == NULL || transaction == NULL || out == NULL ||
        transaction->state != NTASI_AGX_VM_HEAP_TX_OPEN)
        return NTASI_AGX_VM_HEAP_ERR_ARGUMENT;
    for (uint32_t i = 0; i < NTASI_AGX_VM_HEAP_CLASS_COUNT; i++) {
        uint32_t first = transaction->checkpoints[i].block_count;
        uint32_t count;

        if (set->heaps[i].block_count < first)
            return NTASI_AGX_VM_HEAP_ERR_STATE;
        count = set->heaps[i].block_count - first;
        if (index < count) {
            const struct ntasi_agx_heap_block *block =
                &set->heaps[i].blocks[first + index];
            struct ntasi_agx_vm_heap_backing_request request;

            memset(&request, 0, sizeof(request));
            request.dva = block->dva;
            request.size = block->size;
            request.block_index = (uint16_t)(first + index);
            request.heap_class = (uint8_t)i;
            request.access = (uint8_t)set->info[i].access;
            request.cached = set->info[i].cached;
            *out = request;
            return NTASI_AGX_VM_HEAP_OK;
        }
        index -= count;
    }
    return NTASI_AGX_VM_HEAP_ERR_ARGUMENT;
}

static int validate_state(
    const struct ntasi_agx_vm_heap_set *set,
    const struct ntasi_agx_vm_heap_transaction *transaction,
    enum ntasi_agx_heap_node_state state)
{
    for (uint32_t i = 0; i < NTASI_AGX_VM_HEAP_CLASS_COUNT; i++) {
        if (ntasi_agx_heap_validate_tokens(
                &set->heaps[i], transaction->tokens[i],
                transaction->token_count[i], state) != NTASI_AGX_HEAP_OK)
            return NTASI_AGX_VM_HEAP_ERR_HEAP;
    }
    return NTASI_AGX_VM_HEAP_OK;
}

int ntasi_agx_vm_heap_transaction_publish(
    struct ntasi_agx_vm_heap_set *set,
    struct ntasi_agx_vm_heap_transaction *transaction)
{
    if (set == NULL || transaction == NULL ||
        transaction->state != NTASI_AGX_VM_HEAP_TX_OPEN)
        return NTASI_AGX_VM_HEAP_ERR_STATE;
    if (validate_state(set, transaction, NTASI_AGX_HEAP_NODE_RESERVED) !=
        NTASI_AGX_VM_HEAP_OK)
        return NTASI_AGX_VM_HEAP_ERR_HEAP;
    for (uint32_t i = 0; i < NTASI_AGX_VM_HEAP_CLASS_COUNT; i++) {
        (void)ntasi_agx_heap_publish_many(
            &set->heaps[i], transaction->tokens[i],
            transaction->token_count[i]);
    }
    transaction->state = NTASI_AGX_VM_HEAP_TX_PUBLISHED;
    return NTASI_AGX_VM_HEAP_OK;
}

int ntasi_agx_vm_heap_transaction_rollback(
    struct ntasi_agx_vm_heap_set *set,
    struct ntasi_agx_vm_heap_transaction *transaction)
{
    if (set == NULL || transaction == NULL ||
        transaction->state != NTASI_AGX_VM_HEAP_TX_OPEN)
        return NTASI_AGX_VM_HEAP_ERR_STATE;
    for (uint32_t i = 0; i < NTASI_AGX_VM_HEAP_CLASS_COUNT; i++) {
        if (ntasi_agx_heap_validate_rollback(
                &set->heaps[i], &transaction->checkpoints[i],
                transaction->tokens[i], transaction->token_count[i]) !=
            NTASI_AGX_HEAP_OK)
            return NTASI_AGX_VM_HEAP_ERR_HEAP;
    }
    for (uint32_t i = 0; i < NTASI_AGX_VM_HEAP_CLASS_COUNT; i++) {
        (void)ntasi_agx_heap_rollback_to_checkpoint(
            &set->heaps[i], &transaction->checkpoints[i],
            transaction->tokens[i], transaction->token_count[i]);
    }
    transaction->state = NTASI_AGX_VM_HEAP_TX_ROLLED_BACK;
    return NTASI_AGX_VM_HEAP_OK;
}

int ntasi_agx_vm_heap_transaction_abort(
    struct ntasi_agx_vm_heap_set *set,
    struct ntasi_agx_vm_heap_transaction *transaction)
{
    if (set == NULL || transaction == NULL ||
        transaction->state != NTASI_AGX_VM_HEAP_TX_OPEN)
        return NTASI_AGX_VM_HEAP_ERR_STATE;
    if (validate_state(set, transaction, NTASI_AGX_HEAP_NODE_RESERVED) !=
        NTASI_AGX_VM_HEAP_OK)
        return NTASI_AGX_VM_HEAP_ERR_HEAP;
    for (uint32_t i = 0; i < NTASI_AGX_VM_HEAP_CLASS_COUNT; i++) {
        (void)ntasi_agx_heap_abort_many(
            &set->heaps[i], transaction->tokens[i],
            transaction->token_count[i]);
    }
    transaction->state = NTASI_AGX_VM_HEAP_TX_ROLLED_BACK;
    return NTASI_AGX_VM_HEAP_OK;
}

int ntasi_agx_vm_heap_transaction_retire(
    struct ntasi_agx_vm_heap_set *set,
    struct ntasi_agx_vm_heap_transaction *transaction)
{
    if (set == NULL || transaction == NULL ||
        transaction->state != NTASI_AGX_VM_HEAP_TX_PUBLISHED)
        return NTASI_AGX_VM_HEAP_ERR_STATE;
    if (validate_state(set, transaction, NTASI_AGX_HEAP_NODE_PUBLISHED) !=
        NTASI_AGX_VM_HEAP_OK)
        return NTASI_AGX_VM_HEAP_ERR_HEAP;
    for (uint32_t i = 0; i < NTASI_AGX_VM_HEAP_CLASS_COUNT; i++) {
        for (uint32_t j = 0; j < transaction->token_count[i]; j++) {
            (void)ntasi_agx_heap_retire(&set->heaps[i],
                                        transaction->tokens[i][j]);
        }
    }
    transaction->state = NTASI_AGX_VM_HEAP_TX_RETIRED;
    return NTASI_AGX_VM_HEAP_OK;
}

int ntasi_agx_vm_heap_allocation_retire(
    struct ntasi_agx_vm_heap_set *set,
    const struct ntasi_agx_vm_heap_transaction_allocation *allocation)
{
    struct ntasi_agx_heap_allocation actual;
    enum ntasi_agx_heap_node_state state;
    uint32_t class_index;

    if (set == NULL || allocation == NULL ||
        allocation->reserved != 0 ||
        !class_valid((enum ntasi_agx_vm_heap_class)allocation->heap_class))
        return NTASI_AGX_VM_HEAP_ERR_ARGUMENT;
    class_index = allocation->heap_class;
    if (ntasi_agx_heap_lookup(&set->heaps[class_index],
                              allocation->allocation.token, &actual,
                              &state) != NTASI_AGX_HEAP_OK)
        return NTASI_AGX_VM_HEAP_ERR_HEAP;
    if (state != NTASI_AGX_HEAP_NODE_PUBLISHED ||
        actual.dva != allocation->allocation.dva ||
        actual.size != allocation->allocation.size ||
        actual.real_size != allocation->allocation.real_size ||
        actual.block != allocation->allocation.block)
        return NTASI_AGX_VM_HEAP_ERR_STATE;
    if (ntasi_agx_heap_retire(&set->heaps[class_index],
                              allocation->allocation.token) !=
        NTASI_AGX_HEAP_OK)
        return NTASI_AGX_VM_HEAP_ERR_HEAP;
    return NTASI_AGX_VM_HEAP_OK;
}
