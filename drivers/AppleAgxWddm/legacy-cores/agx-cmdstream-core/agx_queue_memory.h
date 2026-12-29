/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_QUEUE_MEMORY_H
#define NTASI_AGX_QUEUE_MEMORY_H

/*
 * Exact persistent Queue + Buffer allocation plan for T6020/G14X firmware
 * 13.5, pinned to Linux Asahi 030248d39b401c94695c9f7df2fed630d35120cd
 * queue/mod.rs, workqueue.rs, buffer.rs, and fw/{event,workqueue,buffer}.rs.
 * This plans ownership only; platform backing and materialization are later
 * transactions.
 */

#include "agx_heap_set.h"
#include "agx_queue_backing.h"
#include "agx_vm_heap.h"

#include <stdint.h>

#define NTASI_AGX_QUEUE_MEMORY_GLOBAL_COUNT 21u
#define NTASI_AGX_QUEUE_MEMORY_VM_BASE_COUNT 2u
#define NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS 8u
#define NTASI_AGX_QUEUE_MEMORY_VM_COUNT \
    (NTASI_AGX_QUEUE_MEMORY_VM_BASE_COUNT + \
     NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS)

#define NTASI_AGX_QUEUE_MEMORY_TVB_MAX_SIZE UINT64_C(862322688)
#define NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK_SIZE UINT64_C(0x20000)
#define NTASI_AGX_QUEUE_MEMORY_TVB_MAX_BLOCKS UINT64_C(6579)
#define NTASI_AGX_QUEUE_MEMORY_TVB_MAX_PAGES \
    (NTASI_AGX_QUEUE_MEMORY_TVB_MAX_BLOCKS * UINT64_C(4))
#define NTASI_AGX_QUEUE_MEMORY_PAGE_LIST_SIZE \
    (NTASI_AGX_QUEUE_MEMORY_TVB_MAX_PAGES * sizeof(uint32_t))
#define NTASI_AGX_QUEUE_MEMORY_BLOCK_LIST_SIZE \
    (NTASI_AGX_QUEUE_MEMORY_TVB_MAX_BLOCKS * UINT64_C(2) * sizeof(uint32_t))

#define NTASI_AGX_G14X_BUFFER_INFO_SIZE UINT64_C(0xc0)
#define NTASI_AGX_G14X_BUFFER_BLOCK_CONTROL_SIZE UINT64_C(0x40)
#define NTASI_AGX_G14X_BUFFER_COUNTER_SIZE UINT64_C(0x40)
#define NTASI_AGX_G14X_BUFFER_KERNEL_SIZE UINT64_C(0x40)
#define NTASI_AGX_G14X_BUFFER_STATS_SIZE UINT64_C(0x40)

enum ntasi_agx_queue_memory_status {
    NTASI_AGX_QUEUE_MEMORY_OK = 0,
    NTASI_AGX_QUEUE_MEMORY_ERR_ARGUMENT = -1,
};

enum ntasi_agx_queue_memory_role {
    NTASI_AGX_QUEUE_MEMORY_NOTIFIER_LIST = 1,
    NTASI_AGX_QUEUE_MEMORY_THRESHOLD,
    NTASI_AGX_QUEUE_MEMORY_NOTIFIER,
    NTASI_AGX_QUEUE_MEMORY_BUFFER_BLOCK_CONTROL,
    NTASI_AGX_QUEUE_MEMORY_BUFFER_COUNTER,
    NTASI_AGX_QUEUE_MEMORY_BUFFER_INFO,
    NTASI_AGX_QUEUE_MEMORY_BUFFER_KERNEL,
    NTASI_AGX_QUEUE_MEMORY_BUFFER_STATS,
    NTASI_AGX_QUEUE_MEMORY_GPU_CONTEXT,
    NTASI_AGX_QUEUE_MEMORY_PIPE_GPU_BUFFER,
    NTASI_AGX_QUEUE_MEMORY_PIPE_RING_STATE,
    NTASI_AGX_QUEUE_MEMORY_PIPE_RING,
    NTASI_AGX_QUEUE_MEMORY_PIPE_INFO,
    NTASI_AGX_QUEUE_MEMORY_BUFFER_PAGE_LIST,
    NTASI_AGX_QUEUE_MEMORY_BUFFER_BLOCK_LIST,
    NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK,
};

struct ntasi_agx_queue_global_memory_spec {
    uint64_t size;
    uint64_t alignment;
    uint16_t role;
    uint8_t heap_class;
    uint8_t pipe; /* 0..2 for pipe objects, 0xff otherwise */
    uint16_t instance;
    uint16_t reserved;
};

struct ntasi_agx_queue_vm_memory_spec {
    uint64_t size;
    uint64_t alignment;
    uint16_t role;
    uint8_t heap_class;
    uint8_t pipe;
    uint16_t instance;
    uint16_t reserved;
};

struct ntasi_agx_queue_memory_plan {
    uint32_t global_count;
    uint32_t vm_count;
    uint32_t initial_tvb_blocks;
    uint32_t max_tvb_blocks;
    struct ntasi_agx_queue_global_memory_spec
        global[NTASI_AGX_QUEUE_MEMORY_GLOBAL_COUNT];
    struct ntasi_agx_queue_vm_memory_spec
        vm[NTASI_AGX_QUEUE_MEMORY_VM_COUNT];
};

int ntasi_agx_queue_memory_plan_build(
    struct ntasi_agx_queue_memory_plan *out);

#endif /* NTASI_AGX_QUEUE_MEMORY_H */
