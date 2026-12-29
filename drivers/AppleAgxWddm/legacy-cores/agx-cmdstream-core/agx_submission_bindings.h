/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_SUBMISSION_BINDINGS_H
#define NTASI_AGX_SUBMISSION_BINDINGS_H

#include "agx_submission_memory.h"

#include <stdbool.h>
#include <stdint.h>

enum ntasi_agx_submission_bindings_status {
    NTASI_AGX_SUBMISSION_BINDINGS_OK = 0,
    NTASI_AGX_SUBMISSION_BINDINGS_ERR_ARGUMENT = -1,
    NTASI_AGX_SUBMISSION_BINDINGS_ERR_COUNT = -2,
    NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH = -3,
    NTASI_AGX_SUBMISSION_BINDINGS_ERR_RANGE = -4,
    NTASI_AGX_SUBMISSION_BINDINGS_ERR_OVERLAP = -5,
    NTASI_AGX_SUBMISSION_BINDINGS_ERR_NOT_FOUND = -6,
};

struct ntasi_agx_submission_binding {
    uint64_t dva;
    uint64_t reserved_size;
    uint64_t size;
    uintptr_t cpu_address;
    uint16_t role;
    uint16_t command_index;
    uint8_t memory_class;
    uint8_t lifetime;
    uint16_t reserved;
};

struct ntasi_agx_submission_indexed_binding {
    struct ntasi_agx_submission_binding binding;
    uint16_t plan_index;
    uint16_t reserved;
};

/* Intentionally pool-sized, not kernel-stack-sized. */
struct ntasi_agx_submission_binding_set {
    uint32_t command_count;
    uint32_t global_count;
    uint32_t vm_count;
    bool has_tpc;
    uint64_t render_command_mask;
    struct ntasi_agx_submission_binding tpc;
    struct ntasi_agx_submission_binding
        global[NTASI_AGX_HEAP_SET_MAX_ALLOCATIONS];
    struct ntasi_agx_submission_indexed_binding
        vm[NTASI_AGX_SUBMISSION_MAX_VM_ALLOCATIONS];
};

/* vm contains submission-lifetime records only. tpc is required for any
 * render command and represents either the newly reserved queue generation
 * or the current retained generation. Inputs must not alias out. No output
 * changes on failure. */
int ntasi_agx_submission_binding_set_build(
    const struct ntasi_agx_submission_memory_plan *plan,
    const struct ntasi_agx_submission_binding *global,
    uint32_t global_count,
    const struct ntasi_agx_submission_indexed_binding *vm,
    uint32_t vm_count,
    const struct ntasi_agx_submission_binding *tpc,
    struct ntasi_agx_submission_binding_set *out);

int ntasi_agx_submission_binding_find(
    const struct ntasi_agx_submission_binding_set *set,
    uint16_t command_index,
    uint16_t role,
    struct ntasi_agx_submission_binding *out);

#endif /* NTASI_AGX_SUBMISSION_BINDINGS_H */
