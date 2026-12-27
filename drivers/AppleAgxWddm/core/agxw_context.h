/* SPDX-License-Identifier: MIT */
#ifndef AGXW_CONTEXT_H
#define AGXW_CONTEXT_H

/*
 * WDDM context -> persistent AGX command-queue transaction.
 *
 * One live slot owns exactly one retain on its parent agxw_vm and exactly one
 * backend queue.  A queue is never published in the portable table until the
 * backend has materialized all persistent firmware/UAT state.  Destruction is
 * hardware first and identity second; a failed backend destroy leaves the
 * slot live and retryable.
 *
 * The backend deliberately has no default implementation.  In particular,
 * installing only ntasi_agx_queue_create() is insufficient: the real backend
 * must also own the UAT-backed QueueInfo/Queue/Buffer graph and its firmware
 * DestroyContext retirement.  This core is lock-free; the miniport serializes
 * it and the VM table together at PASSIVE_LEVEL.
 */

#include <stdint.h>

#include "agxw_contract.h"
#include "agxw_diagnostics.h"
#include "agxw_vm.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define AGXW_CONTEXT_VIRTUAL_ADDRESSING_FLAG (1u << 2)

enum agxw_context_status {
    AGXW_CONTEXT_OK = 0,
    AGXW_CONTEXT_ERR_ARGUMENT = -1,
    AGXW_CONTEXT_ERR_BACKEND_UNAVAILABLE = -2,
    AGXW_CONTEXT_ERR_CAPACITY = -3,
    AGXW_CONTEXT_ERR_NOT_FOUND = -4,
    AGXW_CONTEXT_ERR_STALE = -5,
    AGXW_CONTEXT_ERR_BUSY = -6,
    AGXW_CONTEXT_ERR_BACKEND = -7,
    AGXW_CONTEXT_ERR_STATE = -8
};

enum agxw_context_slot_state {
    AGXW_CONTEXT_SLOT_FREE = 0,
    AGXW_CONTEXT_SLOT_CREATING,
    AGXW_CONTEXT_SLOT_LIVE,
    AGXW_CONTEXT_SLOT_DESTROYING
};

enum agxw_set_root_system_context_class {
    AGXW_SET_ROOT_SYSTEM_CONTEXT_UNKNOWN = 0,
    AGXW_SET_ROOT_SYSTEM_CONTEXT_COMPANION,
    AGXW_SET_ROOT_SYSTEM_CONTEXT_GLOBAL
};

/* Portable classification of the WDDM wrapper families that can receive
 * SetRootPageTable. Kernel lifetime/registry validation supplies this exact
 * snapshot while DeviceLock is held; VM/process identity is checked after the
 * shape is admitted. */
struct agxw_set_root_context_shape {
    uint32_t context_id;
    uint32_t generation;
    uint32_t system_context_count;
    uint32_t internal_context_count;
    uint32_t vm_id;
    uint8_t system_context;
    uint8_t internal_context;
    uint8_t gdi_context;
    uint8_t system_device;
    uint8_t gdi_device;
    uint8_t gdi_identity_matches;
    uint8_t system_registry_class;
};

uint32_t agxw_set_root_context_kind_classify(
    const struct agxw_set_root_context_shape *shape);

struct agxw_context_description {
    uint64_t runtime_context_cookie;
    uint64_t usc_exec_base;
    uint32_t vm_id;
    uint32_t node_ordinal;
    uint32_t engine_affinity;
    uint32_t create_flags;
    uint32_t priority;
    uint32_t private_flags;
};

struct agxw_context_slot {
    struct agxw_context_description description;
    uint64_t backend_cookie;
    uint32_t context_id;
    uint32_t generation;
    uint8_t state;
    uint8_t backend_materialized;
};

struct agxw_context_table {
    struct agxw_context_slot slots[AGXW_MAX_CONTEXTS];
    uint32_t last_generation[AGXW_MAX_CONTEXTS];
    uint32_t live_count;
};

typedef int32_t (*agxw_context_backend_create_fn)(
    void *context,
    uint32_t context_id,
    const struct agxw_context_description *description,
    uint64_t *out_backend_cookie);

typedef int32_t (*agxw_context_backend_destroy_fn)(
    void *context,
    uint32_t context_id,
    uint64_t backend_cookie,
    const struct agxw_context_description *description);

struct agxw_context_backend {
    void *context;
    agxw_context_backend_create_fn create_queue;
    agxw_context_backend_destroy_fn destroy_queue;
};

void agxw_context_table_init(struct agxw_context_table *table);
int agxw_context_backend_is_ready(const struct agxw_context_backend *backend);

int agxw_context_create(
    struct agxw_context_table *table,
    struct agxw_vm_table *vm_table,
    const struct agxw_context_backend *backend,
    const struct agxw_context_description *description,
    uint32_t *out_context_id,
    uint32_t *out_generation,
    int32_t *out_backend_status);

/* expected_generation prevents a stale driver handle from destroying a
 * recycled logical id.  A successful backend destroy is remembered before
 * the VM release, so the extremely defensive retry path never sends a second
 * firmware DestroyContext for the same backing. */
int agxw_context_destroy(
    struct agxw_context_table *table,
    struct agxw_vm_table *vm_table,
    const struct agxw_context_backend *backend,
    uint32_t context_id,
    uint32_t expected_generation,
    int32_t *out_backend_status);

int agxw_context_lookup(
    const struct agxw_context_table *table,
    uint32_t context_id,
    uint32_t expected_generation,
    struct agxw_context_slot *out_slot);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_CONTEXT_H */
