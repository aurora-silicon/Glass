/* SPDX-License-Identifier: MIT */
/*
 * Shared mechanical job helpers for AppleAgxWddm's 5 GPU job cores.
 */

#include <string.h>

#include "agxw_job_common.h"
#include "agxw_agx3_uapi.h"

#define AGXW_JOB_PAGE UINT64_C(0x4000)

int agxw_job_alloc_mem(struct agxw_g17_job *job, uint32_t purpose, uint64_t bytes,
                       int clean_poc, struct agxw_g17_job_memory *out)
{
    uint64_t aligned;
    int st;

    if (out != NULL)
        memset(out, 0, sizeof(*out));
    if (job == NULL || out == NULL || job->ops.allocate == NULL || bytes == 0u)
        return AGXW_G17_JOB_ERR_ALLOCATION;
    aligned = agxw_align_up64(bytes, AGXW_JOB_PAGE);
    st = job->ops.allocate(job->ops.context, purpose, aligned, out);
    if (st != 0 || out->cpu == NULL || out->physical == 0u ||
        (out->physical & (AGXW_JOB_PAGE - 1u)) != 0u || out->bytes < aligned)
        return AGXW_G17_JOB_ERR_ALLOCATION;
    if ((job->ops.flags & AGXW_G17_JOB_ZEROED) == 0u)
        memset(out->cpu, 0, (size_t)aligned);
    if (clean_poc && job->boot != NULL)
        agxw_boot_clean_poc(job->boot, out->cpu, (size_t)aligned);
    job->trace.allocations++;
    job->trace.allocated_bytes += aligned;
    return 0;
}

int agxw_job_map_range(struct agxw_g17_job *job, struct agxw_kernel_uat_mapper *mapper,
                       uint64_t va, uint64_t phys, uint64_t bytes,
                       const struct ntasi_agx_uat_prot *prot)
{
    uint32_t total;
    uint32_t done = 0u;

    if (job == NULL || mapper == NULL || prot == NULL || bytes == 0u ||
        ((va | phys) & (AGXW_JOB_PAGE - 1u)) != 0u)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    total = (uint32_t)(agxw_align_up64(bytes, AGXW_JOB_PAGE) / AGXW_JOB_PAGE);
    while (done < total) {
        uint32_t n = total - done;
        if (n > AGXW_G17_JOB_JOURNAL)
            n = AGXW_G17_JOB_JOURNAL;
        for (uint32_t i = 0u; i < n; i++)
            job->pages[i] = phys + (uint64_t)(done + i) * AGXW_JOB_PAGE;
        if (agxw_kernel_uat_map_pages(mapper, va + (uint64_t)done * AGXW_JOB_PAGE,
                                      job->pages, n, prot, job->journal,
                                      AGXW_G17_JOB_JOURNAL) != AGXW_KERNEL_UAT_OK)
            return AGXW_G17_JOB_ERR_MAPPING;
        done += n;
    }
    return 0;
}

void agxw_job_unmap_range(struct agxw_g17_job *job, struct agxw_kernel_uat_mapper *mapper,
                          uint64_t va, uint64_t bytes)
{
    uint32_t total;
    uint32_t done = 0u;

    if (job == NULL || mapper == NULL || bytes == 0u)
        return;
    total = (uint32_t)(agxw_align_up64(bytes, AGXW_JOB_PAGE) / AGXW_JOB_PAGE);
    while (done < total) {
        uint32_t n = total - done;
        if (n > AGXW_G17_JOB_JOURNAL)
            n = AGXW_G17_JOB_JOURNAL;
        (void)agxw_kernel_uat_unmap_pages(mapper, va + (uint64_t)done * AGXW_JOB_PAGE,
                                          n, job->journal, AGXW_G17_JOB_JOURNAL);
        done += n;
    }
}

int agxw_job_map_user_object(struct agxw_g17_job *job, struct agxw_kernel_uat_mapper *mapper,
                             const struct agxw_g17_job_object *obj,
                             const struct ntasi_agx_uat_params *geometry,
                             const struct ntasi_agx_uat_prot *prot, int allow_aliased)
{
    uint32_t pages;
    int st;

    if (job == NULL || mapper == NULL || obj == NULL || geometry == NULL || prot == NULL ||
        obj->va == 0u || obj->memory.physical == 0u)
        return AGXW_G17_JOB_ERR_MAPPING;
    pages = (uint32_t)(obj->bytes / AGXW_JOB_PAGE);
    if (pages == 0u || pages > AGXW_G17_JOB_JOURNAL)
        return AGXW_G17_JOB_ERR_MAPPING;

    for (uint32_t p = 0u; p < pages; p++)
        job->pages[p] = obj->memory.physical + (uint64_t)p * AGXW_JOB_PAGE;

    if (allow_aliased) {
        int all_match = 1;
        for (uint32_t p = 0u; p < pages; p++) {
            uint64_t va = obj->va + (uint64_t)p * AGXW_JOB_PAGE;
            uint64_t pa = 0u, pte = 0u, expected_pte = 0u;
            if (ntasi_agx_uat_pte_encode(geometry, job->pages[p], prot, &expected_pte) != 0)
                return AGXW_G17_JOB_ERR_MAPPING;
            if (agxw_kernel_uat_translate(mapper, va, &pa, &pte) != AGXW_KERNEL_UAT_OK ||
                pa != job->pages[p] || pte != expected_pte) {
                all_match = 0;
                break;
            }
        }
        if (all_match)
            return agxw_kernel_uat_adopt_mapping(mapper, obj->va, pages) == 0
                       ? 0 : AGXW_G17_JOB_ERR_MAPPING;
    }

    st = agxw_kernel_uat_map_pages(mapper, obj->va, job->pages, pages, prot, job->journal, pages);
    if (st == AGXW_KERNEL_UAT_ERR_CONFLICT && allow_aliased) {
        st = agxw_kernel_uat_adopt_mapping(mapper, obj->va, pages);
        if (st == 0)
            st = agxw_kernel_uat_reconcile_pages(mapper, obj->va, job->pages, pages, prot,
                                                 job->journal, pages);
    }
    return st == 0 ? 0 : AGXW_G17_JOB_ERR_MAPPING;
}

int agxw_job_parse_render_base(const void *payload, size_t bytes, size_t max_bytes,
                               struct agxw_g17_render_command *out,
                               struct agxw_g17_job_refusal *refusal)
{
    const uint8_t *raw = (const uint8_t *)payload;
    size_t base_bytes;
    int st;

    if (payload == NULL && bytes != 0u) {
        if (refusal != NULL)
            refusal->status = AGXW_G17_JOB_ERR_TRANSLATE;
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    if (bytes > max_bytes && !agxw_bytes_all_zero(raw + max_bytes, bytes - max_bytes)) {
        if (refusal != NULL) {
            refusal->status = AGXW_G17_JOB_ERR_TRANSLATE;
            refusal->translate_status = AGXW_G17_TRANSLATE_PAYLOAD_TAIL;
            refusal->detail.step = AGXW_G17_TRANSLATE_STEP_PARSE;
        }
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    base_bytes = bytes > AGXW_G17_UAPI_RENDER_RAY_QUERY ? AGXW_G17_UAPI_RENDER_RAY_QUERY : bytes;
    st = agxw_g17_parse_render_command(raw, base_bytes, out);
    if (st != 0) {
        if (refusal != NULL) {
            refusal->status = AGXW_G17_JOB_ERR_TRANSLATE;
            refusal->translate_status = st;
            refusal->detail.step = AGXW_G17_TRANSLATE_STEP_PARSE;
        }
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    return 0;
}

int agxw_job_parse_compute_base(const struct agxw_g17_job *job, const void *payload, size_t bytes,
                                uint32_t admitted_flags, struct agxw_g17_compute_command *out,
                                struct agxw_g17_job_refusal *refusal)
{
    const uint8_t *raw = (const uint8_t *)payload;
    size_t base_bytes;
    int st;

    if (refusal != NULL)
        memset(refusal, 0, sizeof(*refusal));
    if (payload == NULL && bytes != 0u)
        return AGXW_G17_JOB_ERR_TRANSLATE;
    if (bytes > AGXW_G17_UAPI_COMPUTE_SIZE &&
        !agxw_bytes_all_zero(raw + AGXW_G17_UAPI_COMPUTE_SIZE,
                             bytes - AGXW_G17_UAPI_COMPUTE_SIZE)) {
        if (refusal != NULL)
            agxw_g17_job_compute_evidence(job, payload, bytes, AGXW_G17_JOB_COMPUTE_STEP_PARSE,
                                          AGXW_G17_JOB_ERR_TRANSLATE,
                                          AGXW_G17_TRANSLATE_PAYLOAD_TAIL, refusal);
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    base_bytes = bytes > AGXW_G17_UAPI_COMPUTE_UNSUPPORTED ? AGXW_G17_UAPI_COMPUTE_UNSUPPORTED
                                                           : bytes;
    st = agxw_g17_parse_compute_command(raw, base_bytes, out);
    if (st != 0) {
        if (refusal != NULL)
            agxw_g17_job_compute_evidence(job, payload, bytes, AGXW_G17_JOB_COMPUTE_STEP_PARSE,
                                          AGXW_G17_JOB_ERR_TRANSLATE, st, refusal);
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    if ((out->flags & ~admitted_flags) != 0u) {
        if (refusal != NULL)
            agxw_g17_job_compute_evidence(job, payload, bytes, AGXW_G17_JOB_COMPUTE_STEP_TRANSLATE,
                                          AGXW_G17_JOB_ERR_TRANSLATE,
                                          AGXW_G17_TRANSLATE_FLAGS_UNKNOWN_BITS, refusal);
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    return 0;
}

int agxw_job_check_range(struct agxw_g17_job *job, struct agxw_kernel_uat_mapper *mapper,
                         uint64_t vm_start, uint64_t vm_end, uint64_t va, uint64_t size,
                         int write)
{
    uint64_t cur, end;

    if (size == 0u || va > UINT64_MAX - size)
        return 0;
    if (job != NULL && job->vm_covers != NULL)
        return job->vm_covers(job->vm_covers_context, va, size, write) != 0;
    if (mapper == NULL || va < vm_start || va >= vm_end || size > vm_end - va)
        return 0;
    cur = va & ~(AGXW_JOB_PAGE - 1u);
    end = agxw_align_up64(va + size, AGXW_JOB_PAGE);
    if (end < cur || end > vm_end + AGXW_JOB_PAGE)
        return 0;
    while (cur < end) {
        uint64_t pa = 0u, pte = 0u;
        if (agxw_kernel_uat_translate(mapper, cur, &pa, &pte) != AGXW_KERNEL_UAT_OK ||
            ((pte >> 6) & 3u) != 2u || ((pte >> 55) & 1u) == 0u || ((pte >> 11) & 1u) == 0u)
            return 0;
        if (write && ((pte >> 54) & 1u) == 0u && ((pte >> 53) & 1u) == 0u)
            return 0;
        cur += AGXW_JOB_PAGE;
    }
    return 1;
}

int agxw_job_check_ranges(struct agxw_g17_job *job, struct agxw_kernel_uat_mapper *mapper,
                          uint64_t vm_start, uint64_t vm_end,
                          const struct agxw_job_va_check *checks, size_t count,
                          uint32_t refusal_step, struct agxw_g17_job_refusal *refusal)
{
    for (size_t i = 0u; i < count; i++) {
        if (checks[i].va == 0u)
            continue;
        if (!agxw_job_check_range(job, mapper, vm_start, vm_end, checks[i].va, checks[i].size,
                                  checks[i].write)) {
            if (refusal != NULL) {
                refusal->status = AGXW_G17_JOB_ERR_TRANSLATE;
                refusal->translate_status = AGXW_G17_TRANSLATE_ADDRESS_RANGE;
                if (refusal_step != 0u)
                    refusal->detail.step = refusal_step;
                refusal->detail.range_refused = 1u;
                refusal->detail.range_address = checks[i].va;
                refusal->detail.range_size = checks[i].size;
            }
            return AGXW_G17_JOB_ERR_TRANSLATE;
        }
    }
    return 0;
}

int agxw_job_check_compute_stream_and_samplers(struct agxw_g17_job *job,
                                               struct agxw_kernel_uat_mapper *mapper,
                                               uint64_t vm_start, uint64_t vm_end,
                                               const void *payload, size_t bytes,
                                               const struct agxw_g17_compute_command *cmd,
                                               int check_samplers,
                                               struct agxw_g17_job_refusal *refusal)
{
    uint64_t stream_len;

    if (cmd == NULL)
        return AGXW_G17_JOB_ERR_TRANSLATE;
    if ((cmd->control_stream_base & 3u) != 0u || (cmd->control_stream_end & 3u) != 0u ||
        cmd->control_stream_end <= cmd->control_stream_base ||
        cmd->control_stream_end - cmd->control_stream_base < 4u ||
        cmd->control_stream_end - cmd->control_stream_base > (UINT64_C(1) << 31)) {
        if (refusal != NULL) {
            agxw_g17_job_compute_evidence(job, payload, bytes,
                                          AGXW_G17_JOB_COMPUTE_STEP_TRANSLATE,
                                          AGXW_G17_JOB_ERR_TRANSLATE,
                                          AGXW_G17_TRANSLATE_ADDRESS_RANGE, refusal);
        }
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    stream_len = cmd->control_stream_end - cmd->control_stream_base;
    if (!agxw_job_check_range(job, mapper, vm_start, vm_end, cmd->control_stream_base, stream_len,
                              0)) {
        if (refusal != NULL) {
            agxw_g17_job_compute_evidence(job, payload, bytes,
                                          AGXW_G17_JOB_COMPUTE_STEP_TRANSLATE,
                                          AGXW_G17_JOB_ERR_TRANSLATE,
                                          AGXW_G17_TRANSLATE_ADDRESS_RANGE, refusal);
            refusal->detail.range_refused = 1u;
            refusal->detail.range_address = cmd->control_stream_base;
            refusal->detail.range_size = stream_len;
        }
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    if (check_samplers) {
        if (cmd->sampler_count > 1024u ||
            ((cmd->sampler_count != 0u) != (cmd->sampler_heap != 0u))) {
            if (refusal != NULL) {
                agxw_g17_job_compute_evidence(job, payload, bytes,
                                              AGXW_G17_JOB_COMPUTE_STEP_TRANSLATE,
                                              AGXW_G17_JOB_ERR_TRANSLATE,
                                              AGXW_G17_TRANSLATE_SAMPLER_COUNT, refusal);
            }
            return AGXW_G17_JOB_ERR_TRANSLATE;
        }
        if (cmd->sampler_heap != 0u &&
            !agxw_job_check_range(job, mapper, vm_start, vm_end, cmd->sampler_heap,
                                  (uint64_t)cmd->sampler_count * 16u, 0))
            return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    return 0;
}

int agxw_job_read_ts_direct4(const uint64_t ts[4], uint64_t *ta_start, uint64_t *ta_end,
                             uint64_t *frag_start, uint64_t *frag_end)
{
    if (ta_start != NULL)
        *ta_start = ts[0];
    if (ta_end != NULL)
        *ta_end = ts[1];
    if (frag_start != NULL)
        *frag_start = ts[2];
    if (frag_end != NULL)
        *frag_end = ts[3];
    return 0;
}

int agxw_job_read_ts_direct2(const uint64_t ts[2], uint64_t *start_out, uint64_t *end_out)
{
    if (start_out != NULL)
        *start_out = ts[0];
    if (end_out != NULL)
        *end_out = ts[1];
    return 0;
}

int agxw_job_read_ts_ring4(const void *ring_base, size_t stride, uint32_t mask,
                           size_t gen_off, size_t ts_off, uint32_t generation,
                           uint64_t *ta_start, uint64_t *ta_end,
                           uint64_t *frag_start, uint64_t *frag_end)
{
    const uint8_t *slot;
    uint32_t slot_gen;
    uint64_t ts[4];

    if (ring_base == NULL || generation == 0u)
        return 0;
    slot = (const uint8_t *)ring_base + (size_t)(generation & mask) * stride;
    memcpy(&slot_gen, slot + gen_off, sizeof(slot_gen));
    if (slot_gen != generation)
        return 0;
    memcpy(ts, slot + ts_off, sizeof(ts));
    (void)agxw_job_read_ts_direct4(ts, ta_start, ta_end, frag_start, frag_end);
    return 1;
}

int agxw_job_read_ts_ring2(const void *ring_base, size_t stride, uint32_t mask,
                           size_t gen_off, size_t ts_off, uint32_t generation,
                           uint64_t *start_out, uint64_t *end_out)
{
    const uint8_t *slot;
    uint32_t slot_gen;
    uint64_t ts[2];

    if (ring_base == NULL || generation == 0u)
        return 0;
    slot = (const uint8_t *)ring_base + (size_t)(generation & mask) * stride;
    memcpy(&slot_gen, slot + gen_off, sizeof(slot_gen));
    if (slot_gen != generation)
        return 0;
    memcpy(ts, slot + ts_off, sizeof(ts));
    (void)agxw_job_read_ts_direct2(ts, start_out, end_out);
    return 1;
}

uint32_t agxw_job_collect_object_ptrs(const struct agxw_g17_job_object *const *src,
                                      uint32_t count, const struct agxw_g17_job_object **out,
                                      uint32_t capacity, int require_fit_all)
{
    uint32_t n;

    if (src == NULL || out == NULL || count == 0u)
        return 0u;
    if (require_fit_all && count > capacity)
        return 0u;
    n = count < capacity ? count : capacity;
    for (uint32_t i = 0u; i < n; i++)
        out[i] = src[i];
    return n;
}

uint32_t agxw_job_collect_object_array(const struct agxw_g17_job_object *src, uint32_t count,
                                       const struct agxw_g17_job_object **out, uint32_t capacity)
{
    uint32_t n;

    if (src == NULL || out == NULL || count == 0u)
        return 0u;
    n = count < capacity ? count : capacity;
    for (uint32_t i = 0u; i < n; i++)
        out[i] = &src[i];
    return n;
}

void agxw_job_rebind_commit_vm(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm,
                               int update_context, int update_trace_ttbat,
                               int set_needs_command, int invalidate_asid)
{
    job->vm = vm->mapper;
    if (update_context)
        job->context = vm->context;
    job->vm_ttb[0] = vm->ttb0;
    job->vm_ttb[1] = vm->ttb1;
    if (update_trace_ttbat) {
        job->trace.ttbat[0] = vm->ttb0;
        job->trace.ttbat[1] = vm->ttb1;
    }
    job->handoffs++;
    if (set_needs_command)
        job->needs_command = 1u;
    job->scrubbed = 0u;
    job->handoff_detail = 0u;
    if (invalidate_asid) {
        agxw_boot_barrier(job->boot);
        agxw_g17_boot_invalidate_asid(job->boot, job->context);
    }
}
