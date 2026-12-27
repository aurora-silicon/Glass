/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_QUEUE_TPC_H
#define NTASI_AGX_QUEUE_TPC_H

/*
 * Queue-owned TPC generation lifetime model. Linux Asahi retains the current
 * TPC allocation in BufferInner, replaces it only when a larger scene needs
 * one, and lets already-created scenes retain the older allocation. This
 * fixed-capacity ledger supplies the same ownership boundary without any
 * allocation, MMIO, WDK, or threading.
 */

#include "agx_vm_heap.h"

#include <stdbool.h>
#include <stdint.h>

#define NTASI_AGX_QUEUE_TPC_MAX_SUBMISSIONS 256u
#define NTASI_AGX_QUEUE_TPC_MAX_GENERATIONS \
    (NTASI_AGX_QUEUE_TPC_MAX_SUBMISSIONS + 1u)
#define NTASI_AGX_QUEUE_TPC_NO_INDEX UINT16_MAX

enum ntasi_agx_queue_tpc_status {
    NTASI_AGX_QUEUE_TPC_OK = 0,
    NTASI_AGX_QUEUE_TPC_ERR_ARGUMENT = -1,
    NTASI_AGX_QUEUE_TPC_ERR_NOT_FOUND = -2,
    NTASI_AGX_QUEUE_TPC_ERR_CAPACITY = -3,
    NTASI_AGX_QUEUE_TPC_ERR_BUSY = -4,
    NTASI_AGX_QUEUE_TPC_ERR_STATE = -5,
};

enum ntasi_agx_queue_tpc_binding_state {
    NTASI_AGX_QUEUE_TPC_BINDING_FREE = 0,
    NTASI_AGX_QUEUE_TPC_BINDING_PREPARED = 1,
    NTASI_AGX_QUEUE_TPC_BINDING_PUBLISHED = 2,
};

enum ntasi_agx_queue_tpc_generation_state {
    NTASI_AGX_QUEUE_TPC_GENERATION_FREE = 0,
    NTASI_AGX_QUEUE_TPC_GENERATION_PREPARED = 1,
    NTASI_AGX_QUEUE_TPC_GENERATION_LIVE = 2,
};

struct ntasi_agx_queue_tpc_generation {
    struct ntasi_agx_vm_heap_transaction_allocation allocation;
    uint32_t reference_count;
    uint8_t state;
    bool current;
};

struct ntasi_agx_queue_tpc_binding {
    uint64_t submission_token;
    uint16_t generation_index;
    uint8_t state;
};

struct ntasi_agx_queue_tpc_tracker {
    struct ntasi_agx_queue_tpc_generation
        generations[NTASI_AGX_QUEUE_TPC_MAX_GENERATIONS];
    struct ntasi_agx_queue_tpc_binding
        bindings[NTASI_AGX_QUEUE_TPC_MAX_SUBMISSIONS];
    uint16_t prepared_binding;
    bool shutting_down;
};

void ntasi_agx_queue_tpc_init(struct ntasi_agx_queue_tpc_tracker *tracker);
uint64_t ntasi_agx_queue_tpc_current_size(
    const struct ntasi_agx_queue_tpc_tracker *tracker);

/* Exactly one submission may be PREPARED at a time, matching agx_queue.
 * new_allocation must be supplied iff required_size exceeds the current TPC.
 * It remains externally RESERVED until the VM transaction is published. */
int ntasi_agx_queue_tpc_prepare(
    struct ntasi_agx_queue_tpc_tracker *tracker,
    uint64_t submission_token,
    uint64_t required_size,
    const struct ntasi_agx_vm_heap_transaction_allocation *new_allocation);
/* Returns the exact retained/new generation selected by prepare(). */
int ntasi_agx_queue_tpc_prepared_allocation(
    const struct ntasi_agx_queue_tpc_tracker *tracker,
    uint64_t submission_token,
    struct ntasi_agx_vm_heap_transaction_allocation *out);
int ntasi_agx_queue_tpc_abort(struct ntasi_agx_queue_tpc_tracker *tracker,
                              uint64_t submission_token);

/* Call only after a new allocation's VM transaction has published. Once a
 * binding publishes, complete() is required for both success and failure. */
int ntasi_agx_queue_tpc_publish(struct ntasi_agx_queue_tpc_tracker *tracker,
                                uint64_t submission_token);
int ntasi_agx_queue_tpc_complete(struct ntasi_agx_queue_tpc_tracker *tracker,
                                 uint64_t submission_token);

/* Retirement is two-phase so a failed passive UAT/heap teardown never loses
 * the allocation record. peek returns a stable non-current, unreferenced
 * generation; confirm removes only that exact record after platform success. */
int ntasi_agx_queue_tpc_retirement_peek(
    const struct ntasi_agx_queue_tpc_tracker *tracker,
    struct ntasi_agx_vm_heap_transaction_allocation *out);
int ntasi_agx_queue_tpc_retirement_confirm(
    struct ntasi_agx_queue_tpc_tracker *tracker,
    const struct ntasi_agx_vm_heap_transaction_allocation *allocation);

/* Prevents new preparation and makes the unreferenced current generation
 * retireable. All bindings must already have completed or been aborted. */
int ntasi_agx_queue_tpc_shutdown(struct ntasi_agx_queue_tpc_tracker *tracker);
bool ntasi_agx_queue_tpc_drained(
    const struct ntasi_agx_queue_tpc_tracker *tracker);

#endif /* NTASI_AGX_QUEUE_TPC_H */
