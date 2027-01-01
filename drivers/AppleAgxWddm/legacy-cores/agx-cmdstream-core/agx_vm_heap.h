/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_VM_HEAP_H
#define NTASI_AGX_VM_HEAP_H

/*
 * Exact Linux Asahi per-VM kernel-range split from file.rs at
 * 030248d39b401c94695c9f7df2fed630d35120cd. Both halves are CPU-mapped
 * DVA heaps; the platform owns physical backing and the selected VM's UAT.
 */

#include "agx_heap.h"

#include <stdbool.h>
#include <stdint.h>

#define NTASI_AGX_VM_HEAP_CLASS_COUNT 2u
#define NTASI_AGX_VM_HEAP_MAX_ALLOCATIONS 512u
#define NTASI_AGX_VM_HEAP_UAT_PAGE_SIZE UINT64_C(0x4000)
#define NTASI_AGX_VM_HEAP_MIN_ALIGNMENT UINT64_C(0x8000)
#define NTASI_AGX_VM_HEAP_GPU_BLOCK_SIZE UINT64_C(0x80000)
#define NTASI_AGX_VM_HEAP_GPU_FW_BLOCK_SIZE UINT64_C(0x10000)

enum ntasi_agx_vm_heap_class {
    NTASI_AGX_VM_HEAP_GPU_SHARED = 0,
    NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE = 1,
};

enum ntasi_agx_vm_heap_access {
    NTASI_AGX_VM_HEAP_ACCESS_GPU_SHARED_RW = 0,
    NTASI_AGX_VM_HEAP_ACCESS_GPU_FW_PRIVATE_RW = 1,
};

enum ntasi_agx_vm_heap_transaction_state {
    NTASI_AGX_VM_HEAP_TX_IDLE = 0,
    NTASI_AGX_VM_HEAP_TX_OPEN = 1,
    NTASI_AGX_VM_HEAP_TX_PUBLISHED = 2,
    NTASI_AGX_VM_HEAP_TX_RETIRED = 3,
    NTASI_AGX_VM_HEAP_TX_ROLLED_BACK = 4,
};

enum ntasi_agx_vm_heap_status {
    NTASI_AGX_VM_HEAP_OK = 0,
    NTASI_AGX_VM_HEAP_ERR_ARGUMENT = -1,
    NTASI_AGX_VM_HEAP_ERR_HEAP = -2,
    NTASI_AGX_VM_HEAP_ERR_CAPACITY = -3,
    NTASI_AGX_VM_HEAP_ERR_STATE = -4,
    /* Heap pressure, distinct from exceeding a single transaction's limit. */
    NTASI_AGX_VM_HEAP_ERR_FULL = -5,
};

struct ntasi_agx_vm_heap_class_info {
    uint64_t range_base;
    uint64_t range_end;
    uint64_t block_size;
    enum ntasi_agx_vm_heap_access access;
    bool cached;
};

struct ntasi_agx_vm_heap_set {
    struct ntasi_agx_heap heaps[NTASI_AGX_VM_HEAP_CLASS_COUNT];
    struct ntasi_agx_vm_heap_class_info
        info[NTASI_AGX_VM_HEAP_CLASS_COUNT];
};

struct ntasi_agx_vm_heap_transaction_allocation {
    struct ntasi_agx_heap_allocation allocation;
    uint16_t role;
    uint8_t heap_class;
    uint8_t reserved;
};

/* This record is intentionally non-stack-sized. */
struct ntasi_agx_vm_heap_transaction {
    struct ntasi_agx_heap_checkpoint
        checkpoints[NTASI_AGX_VM_HEAP_CLASS_COUNT];
    struct ntasi_agx_heap_token
        tokens[NTASI_AGX_VM_HEAP_CLASS_COUNT][NTASI_AGX_HEAP_MAX_NODES];
    uint32_t token_count[NTASI_AGX_VM_HEAP_CLASS_COUNT];
    struct ntasi_agx_vm_heap_transaction_allocation
        allocations[NTASI_AGX_VM_HEAP_MAX_ALLOCATIONS];
    uint32_t allocation_count;
    uint8_t state;
};

struct ntasi_agx_vm_heap_backing_request {
    uint64_t dva;
    uint64_t size;
    uint16_t block_index;
    uint8_t heap_class;
    uint8_t access;
    bool cached;
};

int ntasi_agx_vm_heap_set_init(struct ntasi_agx_vm_heap_set *set,
                               uint64_t kernel_start,
                               uint64_t kernel_end);
int ntasi_agx_vm_heap_transaction_begin(
    const struct ntasi_agx_vm_heap_set *set,
    struct ntasi_agx_vm_heap_transaction *transaction);
int ntasi_agx_vm_heap_transaction_reserve(
    struct ntasi_agx_vm_heap_set *set,
    struct ntasi_agx_vm_heap_transaction *transaction,
    enum ntasi_agx_vm_heap_class heap_class,
    uint16_t role,
    uint64_t size,
    uint64_t alignment,
    struct ntasi_agx_vm_heap_transaction_allocation *out);
uint32_t ntasi_agx_vm_heap_transaction_new_backing_count(
    const struct ntasi_agx_vm_heap_set *set,
    const struct ntasi_agx_vm_heap_transaction *transaction);
int ntasi_agx_vm_heap_transaction_new_backing(
    const struct ntasi_agx_vm_heap_set *set,
    const struct ntasi_agx_vm_heap_transaction *transaction,
    uint32_t index,
    struct ntasi_agx_vm_heap_backing_request *out);
int ntasi_agx_vm_heap_transaction_publish(
    struct ntasi_agx_vm_heap_set *set,
    struct ntasi_agx_vm_heap_transaction *transaction);
int ntasi_agx_vm_heap_transaction_rollback(
    struct ntasi_agx_vm_heap_set *set,
    struct ntasi_agx_vm_heap_transaction *transaction);
int ntasi_agx_vm_heap_transaction_abort(
    struct ntasi_agx_vm_heap_set *set,
    struct ntasi_agx_vm_heap_transaction *transaction);
int ntasi_agx_vm_heap_transaction_retire(
    struct ntasi_agx_vm_heap_set *set,
    struct ntasi_agx_vm_heap_transaction *transaction);
/* Retires one published allocation from a compact copied record. This lets a
 * queue retain a long-lived Buffer allocation (notably TPC) without retaining
 * the non-stack-sized preparation transaction that originally published it. */
int ntasi_agx_vm_heap_allocation_retire(
    struct ntasi_agx_vm_heap_set *set,
    const struct ntasi_agx_vm_heap_transaction_allocation *allocation);

#endif /* NTASI_AGX_VM_HEAP_H */
