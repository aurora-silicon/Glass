/* SPDX-License-Identifier: MIT */
#include "agx_queue_tpc.h"

#include <string.h>

static bool allocation_equal(
    const struct ntasi_agx_vm_heap_transaction_allocation *a,
    const struct ntasi_agx_vm_heap_transaction_allocation *b)
{
    return a->allocation.token.slot == b->allocation.token.slot &&
           a->allocation.token.reserved == b->allocation.token.reserved &&
           a->allocation.token.generation == b->allocation.token.generation &&
           a->allocation.dva == b->allocation.dva &&
           a->allocation.size == b->allocation.size &&
           a->allocation.real_size == b->allocation.real_size &&
           a->allocation.block == b->allocation.block &&
           a->role == b->role && a->heap_class == b->heap_class &&
           a->reserved == b->reserved;
}

static bool allocation_valid(
    const struct ntasi_agx_vm_heap_transaction_allocation *allocation,
    uint64_t required_size)
{
    return allocation != NULL && allocation->reserved == 0 &&
           allocation->heap_class == NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE &&
           allocation->allocation.token.reserved == 0 &&
           allocation->allocation.dva != 0 &&
           allocation->allocation.real_size >= required_size &&
           allocation->allocation.size >= allocation->allocation.real_size;
}

static uint16_t current_generation(
    const struct ntasi_agx_queue_tpc_tracker *tracker)
{
    uint32_t i;

    for (i = 0; i < NTASI_AGX_QUEUE_TPC_MAX_GENERATIONS; i++) {
        if (tracker->generations[i].state ==
                NTASI_AGX_QUEUE_TPC_GENERATION_LIVE &&
            tracker->generations[i].current)
            return (uint16_t)i;
    }
    return NTASI_AGX_QUEUE_TPC_NO_INDEX;
}

static uint16_t binding_for_token(
    const struct ntasi_agx_queue_tpc_tracker *tracker,
    uint64_t submission_token)
{
    uint32_t i;

    for (i = 0; i < NTASI_AGX_QUEUE_TPC_MAX_SUBMISSIONS; i++) {
        if (tracker->bindings[i].state != NTASI_AGX_QUEUE_TPC_BINDING_FREE &&
            tracker->bindings[i].submission_token == submission_token)
            return (uint16_t)i;
    }
    return NTASI_AGX_QUEUE_TPC_NO_INDEX;
}

void ntasi_agx_queue_tpc_init(struct ntasi_agx_queue_tpc_tracker *tracker)
{
    if (tracker == NULL)
        return;
    memset(tracker, 0, sizeof(*tracker));
    tracker->prepared_binding = NTASI_AGX_QUEUE_TPC_NO_INDEX;
}

uint64_t ntasi_agx_queue_tpc_current_size(
    const struct ntasi_agx_queue_tpc_tracker *tracker)
{
    uint16_t index;

    if (tracker == NULL || tracker->shutting_down)
        return 0;
    index = current_generation(tracker);
    if (index == NTASI_AGX_QUEUE_TPC_NO_INDEX)
        return 0;
    return tracker->generations[index].allocation.allocation.real_size;
}

int ntasi_agx_queue_tpc_prepare(
    struct ntasi_agx_queue_tpc_tracker *tracker,
    uint64_t submission_token,
    uint64_t required_size,
    const struct ntasi_agx_vm_heap_transaction_allocation *new_allocation)
{
    uint16_t generation_index;
    uint16_t binding_index = NTASI_AGX_QUEUE_TPC_NO_INDEX;
    uint64_t current_size;
    uint32_t i;

    if (tracker == NULL || submission_token == 0 || required_size == 0)
        return NTASI_AGX_QUEUE_TPC_ERR_ARGUMENT;
    if (tracker->shutting_down)
        return NTASI_AGX_QUEUE_TPC_ERR_STATE;
    if (tracker->prepared_binding != NTASI_AGX_QUEUE_TPC_NO_INDEX ||
        binding_for_token(tracker, submission_token) !=
            NTASI_AGX_QUEUE_TPC_NO_INDEX)
        return NTASI_AGX_QUEUE_TPC_ERR_BUSY;

    current_size = ntasi_agx_queue_tpc_current_size(tracker);
    generation_index = current_generation(tracker);
    if (required_size <= current_size) {
        if (new_allocation != NULL ||
            generation_index == NTASI_AGX_QUEUE_TPC_NO_INDEX)
            return NTASI_AGX_QUEUE_TPC_ERR_ARGUMENT;
    } else {
        if (!allocation_valid(new_allocation, required_size))
            return NTASI_AGX_QUEUE_TPC_ERR_ARGUMENT;
        generation_index = NTASI_AGX_QUEUE_TPC_NO_INDEX;
        for (i = 0; i < NTASI_AGX_QUEUE_TPC_MAX_GENERATIONS; i++) {
            if (tracker->generations[i].state ==
                NTASI_AGX_QUEUE_TPC_GENERATION_FREE) {
                generation_index = (uint16_t)i;
                break;
            }
        }
        if (generation_index == NTASI_AGX_QUEUE_TPC_NO_INDEX)
            return NTASI_AGX_QUEUE_TPC_ERR_CAPACITY;
    }
    for (i = 0; i < NTASI_AGX_QUEUE_TPC_MAX_SUBMISSIONS; i++) {
        if (tracker->bindings[i].state == NTASI_AGX_QUEUE_TPC_BINDING_FREE) {
            binding_index = (uint16_t)i;
            break;
        }
    }
    if (binding_index == NTASI_AGX_QUEUE_TPC_NO_INDEX)
        return NTASI_AGX_QUEUE_TPC_ERR_CAPACITY;

    if (required_size > current_size) {
        struct ntasi_agx_queue_tpc_generation *generation =
            &tracker->generations[generation_index];

        memset(generation, 0, sizeof(*generation));
        generation->allocation = *new_allocation;
        generation->state = NTASI_AGX_QUEUE_TPC_GENERATION_PREPARED;
    }
    tracker->bindings[binding_index].submission_token = submission_token;
    tracker->bindings[binding_index].generation_index = generation_index;
    tracker->bindings[binding_index].state =
        NTASI_AGX_QUEUE_TPC_BINDING_PREPARED;
    tracker->prepared_binding = binding_index;
    return NTASI_AGX_QUEUE_TPC_OK;
}

int ntasi_agx_queue_tpc_abort(struct ntasi_agx_queue_tpc_tracker *tracker,
                              uint64_t submission_token)
{
    struct ntasi_agx_queue_tpc_binding *binding;
    struct ntasi_agx_queue_tpc_generation *generation;
    uint16_t index;

    if (tracker == NULL || submission_token == 0)
        return NTASI_AGX_QUEUE_TPC_ERR_ARGUMENT;
    index = binding_for_token(tracker, submission_token);
    if (index == NTASI_AGX_QUEUE_TPC_NO_INDEX)
        return NTASI_AGX_QUEUE_TPC_ERR_NOT_FOUND;
    binding = &tracker->bindings[index];
    if (binding->state != NTASI_AGX_QUEUE_TPC_BINDING_PREPARED ||
        tracker->prepared_binding != index)
        return NTASI_AGX_QUEUE_TPC_ERR_STATE;
    generation = &tracker->generations[binding->generation_index];
    if (generation->state == NTASI_AGX_QUEUE_TPC_GENERATION_PREPARED)
        memset(generation, 0, sizeof(*generation));
    memset(binding, 0, sizeof(*binding));
    tracker->prepared_binding = NTASI_AGX_QUEUE_TPC_NO_INDEX;
    return NTASI_AGX_QUEUE_TPC_OK;
}

int ntasi_agx_queue_tpc_prepared_allocation(
    const struct ntasi_agx_queue_tpc_tracker *tracker,
    uint64_t submission_token,
    struct ntasi_agx_vm_heap_transaction_allocation *out)
{
    const struct ntasi_agx_queue_tpc_binding *binding;
    const struct ntasi_agx_queue_tpc_generation *generation;
    uint16_t index;

    if (tracker == NULL || submission_token == 0 || out == NULL)
        return NTASI_AGX_QUEUE_TPC_ERR_ARGUMENT;
    index = binding_for_token(tracker, submission_token);
    if (index == NTASI_AGX_QUEUE_TPC_NO_INDEX)
        return NTASI_AGX_QUEUE_TPC_ERR_NOT_FOUND;
    binding = &tracker->bindings[index];
    if (binding->state != NTASI_AGX_QUEUE_TPC_BINDING_PREPARED ||
        tracker->prepared_binding != index ||
        binding->generation_index >= NTASI_AGX_QUEUE_TPC_MAX_GENERATIONS)
        return NTASI_AGX_QUEUE_TPC_ERR_STATE;
    generation = &tracker->generations[binding->generation_index];
    if ((generation->state != NTASI_AGX_QUEUE_TPC_GENERATION_PREPARED &&
         generation->state != NTASI_AGX_QUEUE_TPC_GENERATION_LIVE) ||
        (generation->state == NTASI_AGX_QUEUE_TPC_GENERATION_LIVE &&
         !generation->current))
        return NTASI_AGX_QUEUE_TPC_ERR_STATE;
    *out = generation->allocation;
    return NTASI_AGX_QUEUE_TPC_OK;
}

int ntasi_agx_queue_tpc_publish(struct ntasi_agx_queue_tpc_tracker *tracker,
                                uint64_t submission_token)
{
    struct ntasi_agx_queue_tpc_binding *binding;
    struct ntasi_agx_queue_tpc_generation *generation;
    uint16_t index;
    uint16_t old_current;

    if (tracker == NULL || submission_token == 0)
        return NTASI_AGX_QUEUE_TPC_ERR_ARGUMENT;
    index = binding_for_token(tracker, submission_token);
    if (index == NTASI_AGX_QUEUE_TPC_NO_INDEX)
        return NTASI_AGX_QUEUE_TPC_ERR_NOT_FOUND;
    binding = &tracker->bindings[index];
    if (binding->state != NTASI_AGX_QUEUE_TPC_BINDING_PREPARED ||
        tracker->prepared_binding != index)
        return NTASI_AGX_QUEUE_TPC_ERR_STATE;
    generation = &tracker->generations[binding->generation_index];
    if (generation->reference_count == UINT32_MAX)
        return NTASI_AGX_QUEUE_TPC_ERR_CAPACITY;
    if (generation->state == NTASI_AGX_QUEUE_TPC_GENERATION_PREPARED) {
        old_current = current_generation(tracker);
        if (old_current != NTASI_AGX_QUEUE_TPC_NO_INDEX)
            tracker->generations[old_current].current = false;
        generation->state = NTASI_AGX_QUEUE_TPC_GENERATION_LIVE;
        generation->current = true;
    } else if (generation->state != NTASI_AGX_QUEUE_TPC_GENERATION_LIVE ||
               !generation->current) {
        return NTASI_AGX_QUEUE_TPC_ERR_STATE;
    }
    generation->reference_count++;
    binding->state = NTASI_AGX_QUEUE_TPC_BINDING_PUBLISHED;
    tracker->prepared_binding = NTASI_AGX_QUEUE_TPC_NO_INDEX;
    return NTASI_AGX_QUEUE_TPC_OK;
}

int ntasi_agx_queue_tpc_complete(struct ntasi_agx_queue_tpc_tracker *tracker,
                                 uint64_t submission_token)
{
    struct ntasi_agx_queue_tpc_binding *binding;
    struct ntasi_agx_queue_tpc_generation *generation;
    uint16_t index;

    if (tracker == NULL || submission_token == 0)
        return NTASI_AGX_QUEUE_TPC_ERR_ARGUMENT;
    index = binding_for_token(tracker, submission_token);
    if (index == NTASI_AGX_QUEUE_TPC_NO_INDEX)
        return NTASI_AGX_QUEUE_TPC_ERR_NOT_FOUND;
    binding = &tracker->bindings[index];
    if (binding->state != NTASI_AGX_QUEUE_TPC_BINDING_PUBLISHED)
        return NTASI_AGX_QUEUE_TPC_ERR_STATE;
    generation = &tracker->generations[binding->generation_index];
    if (generation->state != NTASI_AGX_QUEUE_TPC_GENERATION_LIVE ||
        generation->reference_count == 0)
        return NTASI_AGX_QUEUE_TPC_ERR_STATE;
    generation->reference_count--;
    memset(binding, 0, sizeof(*binding));
    return NTASI_AGX_QUEUE_TPC_OK;
}

int ntasi_agx_queue_tpc_retirement_peek(
    const struct ntasi_agx_queue_tpc_tracker *tracker,
    struct ntasi_agx_vm_heap_transaction_allocation *out)
{
    uint32_t i;

    if (tracker == NULL || out == NULL)
        return NTASI_AGX_QUEUE_TPC_ERR_ARGUMENT;
    for (i = 0; i < NTASI_AGX_QUEUE_TPC_MAX_GENERATIONS; i++) {
        const struct ntasi_agx_queue_tpc_generation *generation =
            &tracker->generations[i];

        if (generation->state == NTASI_AGX_QUEUE_TPC_GENERATION_LIVE &&
            !generation->current && generation->reference_count == 0) {
            *out = generation->allocation;
            return NTASI_AGX_QUEUE_TPC_OK;
        }
    }
    return NTASI_AGX_QUEUE_TPC_ERR_NOT_FOUND;
}

int ntasi_agx_queue_tpc_retirement_confirm(
    struct ntasi_agx_queue_tpc_tracker *tracker,
    const struct ntasi_agx_vm_heap_transaction_allocation *allocation)
{
    uint32_t i;

    if (tracker == NULL || allocation == NULL)
        return NTASI_AGX_QUEUE_TPC_ERR_ARGUMENT;
    for (i = 0; i < NTASI_AGX_QUEUE_TPC_MAX_GENERATIONS; i++) {
        struct ntasi_agx_queue_tpc_generation *generation =
            &tracker->generations[i];

        if (generation->state != NTASI_AGX_QUEUE_TPC_GENERATION_LIVE ||
            generation->current || generation->reference_count != 0 ||
            !allocation_equal(&generation->allocation, allocation))
            continue;
        memset(generation, 0, sizeof(*generation));
        return NTASI_AGX_QUEUE_TPC_OK;
    }
    return NTASI_AGX_QUEUE_TPC_ERR_NOT_FOUND;
}

int ntasi_agx_queue_tpc_shutdown(struct ntasi_agx_queue_tpc_tracker *tracker)
{
    uint16_t current;
    uint32_t i;

    if (tracker == NULL)
        return NTASI_AGX_QUEUE_TPC_ERR_ARGUMENT;
    if (tracker->prepared_binding != NTASI_AGX_QUEUE_TPC_NO_INDEX)
        return NTASI_AGX_QUEUE_TPC_ERR_BUSY;
    for (i = 0; i < NTASI_AGX_QUEUE_TPC_MAX_SUBMISSIONS; i++) {
        if (tracker->bindings[i].state != NTASI_AGX_QUEUE_TPC_BINDING_FREE)
            return NTASI_AGX_QUEUE_TPC_ERR_BUSY;
    }
    current = current_generation(tracker);
    if (current != NTASI_AGX_QUEUE_TPC_NO_INDEX)
        tracker->generations[current].current = false;
    tracker->shutting_down = true;
    return NTASI_AGX_QUEUE_TPC_OK;
}

bool ntasi_agx_queue_tpc_drained(
    const struct ntasi_agx_queue_tpc_tracker *tracker)
{
    uint32_t i;

    if (tracker == NULL || !tracker->shutting_down)
        return false;
    for (i = 0; i < NTASI_AGX_QUEUE_TPC_MAX_GENERATIONS; i++) {
        if (tracker->generations[i].state !=
            NTASI_AGX_QUEUE_TPC_GENERATION_FREE)
            return false;
    }
    return true;
}
