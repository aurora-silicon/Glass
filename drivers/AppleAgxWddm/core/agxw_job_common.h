/* SPDX-License-Identifier: MIT */
#ifndef AGXW_JOB_COMMON_H
#define AGXW_JOB_COMMON_H

/*
 * Shared mechanical helpers for AppleAgxWddm's 5 GPU job cores
 * (agxw_g14_v27_2_job, agxw_g15_job, agxw_g16x_job, agxw_agx3_job,
 * agxw_g18_job):
 *   - Job memory allocation, chunked UAT map/unmap, VA range check
 *   - Render & compute command mechanical validation helpers
 *   - Render & compute timestamp readout helpers
 *   - Driver-object collection and VM slot-swap rebind bookkeeping
 *
 * Intentionally NOT shared: G15C SOFT_FAULTS/work encoders and G14/G15 4-phase
 * recovery state machines stay in their own files.
 */

#include <stddef.h>
#include <stdint.h>

#include "agxw_agx3_job.h"
#include "agxw_boot_common.h"

#ifdef __cplusplus
extern "C" {
#endif

struct agxw_job_va_check {
    uint64_t va;
    uint64_t size;
    int write;
};

struct agxw_job_ts_ring4 {
    uint32_t gen;
    uint64_t ts[4];
};

struct agxw_job_ts_ring2 {
    uint32_t gen;
    uint64_t ts[2];
};

/* Allocate zeroed page-aligned job memory through job->ops.allocate, bumping
 * trace.allocations and trace.allocated_bytes (with optional clean_poc). */
int agxw_job_alloc_mem(struct agxw_g17_job *job, uint32_t purpose, uint64_t bytes,
                       int clean_poc, struct agxw_g17_job_memory *out);

/* Chunked UAT map / unmap into a kernel or client mapper, and aliased client
 * driver-object adopt/reconcile mapping (shared by G14/G15). */
int agxw_job_map_range(struct agxw_g17_job *job, struct agxw_kernel_uat_mapper *mapper,
                       uint64_t va, uint64_t phys, uint64_t bytes,
                       const struct ntasi_agx_uat_prot *prot);
void agxw_job_unmap_range(struct agxw_g17_job *job, struct agxw_kernel_uat_mapper *mapper,
                          uint64_t va, uint64_t bytes);
int agxw_job_map_user_object(struct agxw_g17_job *job, struct agxw_kernel_uat_mapper *mapper,
                             const struct agxw_g17_job_object *obj,
                             const struct ntasi_agx_uat_params *geometry,
                             const struct ntasi_agx_uat_prot *prot, int allow_aliased);

/* Verify every page of [va, va + size) within [vm_start, vm_end) is mapped with
 * Apple AGX user-VM PTE permissions (AP=2, GPU_R=1, nG=1, and write if write!=0). */
int agxw_job_check_range(struct agxw_g17_job *job, struct agxw_kernel_uat_mapper *mapper,
                         uint64_t vm_start, uint64_t vm_end, uint64_t va, uint64_t size,
                         int write);

/* Verify a batch of optional (va != 0) ranges; populates refusal on first miss. */
int agxw_job_check_ranges(struct agxw_g17_job *job, struct agxw_kernel_uat_mapper *mapper,
                          uint64_t vm_start, uint64_t vm_end,
                          const struct agxw_job_va_check *checks, size_t count,
                          uint32_t refusal_step, struct agxw_g17_job_refusal *refusal);

/* Validate common render/compute payload null-check, trailing-zero cap, and
 * base UAPI parse (filling refusal on error). */
int agxw_job_parse_render_base(const void *payload, size_t bytes, size_t max_bytes,
                               struct agxw_g17_render_command *out,
                               struct agxw_g17_job_refusal *refusal);
int agxw_job_parse_compute_base(const struct agxw_g17_job *job, const void *payload, size_t bytes,
                                uint32_t admitted_flags, struct agxw_g17_compute_command *out,
                                struct agxw_g17_job_refusal *refusal);

/* Validate compute control stream alignment/bounds, VM mapping, and optional
 * sampler heap (shared across G14/G15/G16X/G18). */
int agxw_job_check_compute_stream_and_samplers(struct agxw_g17_job *job,
                                               struct agxw_kernel_uat_mapper *mapper,
                                               uint64_t vm_start, uint64_t vm_end,
                                               const void *payload, size_t bytes,
                                               const struct agxw_g17_compute_command *cmd,
                                               int check_samplers,
                                               struct agxw_g17_job_refusal *refusal);

/* Render / compute timestamp readout (direct arrays or 64-slot rings). */
int agxw_job_read_ts_direct4(const uint64_t ts[4], uint64_t *ta_start, uint64_t *ta_end,
                             uint64_t *frag_start, uint64_t *frag_end);
int agxw_job_read_ts_direct2(const uint64_t ts[2], uint64_t *start_out, uint64_t *end_out);
int agxw_job_read_ts_ring4(const void *ring_base, size_t stride, uint32_t mask,
                           size_t gen_off, size_t ts_off, uint32_t generation,
                           uint64_t *ta_start, uint64_t *ta_end,
                           uint64_t *frag_start, uint64_t *frag_end);
int agxw_job_read_ts_ring2(const void *ring_base, size_t stride, uint32_t mask,
                           size_t gen_off, size_t ts_off, uint32_t generation,
                           uint64_t *start_out, uint64_t *end_out);

/* Driver-object collection helpers (pointer list or flat object array). */
uint32_t agxw_job_collect_object_ptrs(const struct agxw_g17_job_object *const *src,
                                      uint32_t count, const struct agxw_g17_job_object **out,
                                      uint32_t capacity, int require_fit_all);
uint32_t agxw_job_collect_object_array(const struct agxw_g17_job_object *src, uint32_t count,
                                       const struct agxw_g17_job_object **out, uint32_t capacity);

/* Rebind VM slot-swap bookkeeping (updates job->vm, vm_ttb, trace.ttbat,
 * handoffs, needs_command, scrubbed, handoff_detail, and optional ASID TLBI). */
void agxw_job_rebind_commit_vm(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm,
                               int update_context, int update_trace_ttbat,
                               int set_needs_command, int invalidate_asid);

#ifdef __cplusplus
}
#endif

#endif /* AGXW_JOB_COMMON_H */
