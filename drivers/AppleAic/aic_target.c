/* SPDX-License-Identifier: MIT */
#include "aic_target.h"

#include <stddef.h>

static int first_cpu(uint64_t candidates, uint32_t *target_cpu)
{
    uint32_t cpu;

    if (candidates == 0)
        return NTASI_AIC_TARGET_ERR_EMPTY;
    for (cpu = 0; cpu < 64; ++cpu) {
        if ((candidates & (UINT64_C(1) << cpu)) != 0) {
            *target_cpu = cpu;
            return NTASI_AIC_TARGET_OK;
        }
    }
    return NTASI_AIC_TARGET_ERR_EMPTY;
}

uint32_t ntasi_aic_compact_mpidr(uint64_t mpidr)
{
    return (uint32_t)(mpidr & UINT64_C(0x00ffffff)) |
           (uint32_t)((mpidr >> 8) & UINT64_C(0xff000000));
}

int ntasi_aic_target_resolve_physical_mpidr(const uint64_t *mpidrs,
                                            uint64_t present_mask,
                                            uint32_t processor_count,
                                            uint32_t physical_target,
                                            uint32_t *target_cpu)
{
    uint32_t cpu;

    if (mpidrs == NULL || target_cpu == NULL || processor_count == 0 ||
        processor_count > 64)
        return NTASI_AIC_TARGET_ERR_ARGUMENT;
    for (cpu = 0; cpu < processor_count; ++cpu) {
        if ((present_mask & (UINT64_C(1) << cpu)) != 0 &&
            ntasi_aic_compact_mpidr(mpidrs[cpu]) == physical_target) {
            *target_cpu = cpu;
            return NTASI_AIC_TARGET_OK;
        }
    }
    return NTASI_AIC_TARGET_ERR_EMPTY;
}

int ntasi_aic_target_resolve_cluster_mpidr(const uint64_t *mpidrs,
                                           uint64_t present_mask,
                                           uint32_t processor_count,
                                           uint32_t cluster_id,
                                           uint32_t cluster_mask,
                                           uint64_t *flat_mask)
{
    uint64_t candidates = 0;
    uint32_t cpu;

    if (mpidrs == NULL || flat_mask == NULL || processor_count == 0 ||
        processor_count > 64)
        return NTASI_AIC_TARGET_ERR_ARGUMENT;
    for (cpu = 0; cpu < processor_count; ++cpu) {
        uint32_t local_id;
        uint32_t local_bit;

        if ((present_mask & (UINT64_C(1) << cpu)) == 0)
            continue;
        local_id = ntasi_aic_compact_mpidr(mpidrs[cpu]);
        local_bit = local_id & UINT32_C(0xf);
        if ((local_id >> 4) == cluster_id &&
            (cluster_mask & (UINT32_C(1) << local_bit)) != 0)
            candidates |= UINT64_C(1) << cpu;
    }
    if (candidates == 0)
        return NTASI_AIC_TARGET_ERR_EMPTY;
    *flat_mask = candidates;
    return NTASI_AIC_TARGET_OK;
}

int ntasi_aic_target_resolve_mask(uint32_t type,
                                  uint32_t value0,
                                  uint32_t value1,
                                  const uint64_t *mpidrs,
                                  uint64_t present_mask,
                                  uint32_t current_cpu,
                                  uint32_t processor_count,
                                  uint64_t *allowed_mask)
{
    uint64_t valid_mask;
    uint64_t candidates;
    uint32_t target_cpu;
    int status;

    if (allowed_mask == NULL || mpidrs == NULL || processor_count == 0 ||
        processor_count > 64)
        return NTASI_AIC_TARGET_ERR_ARGUMENT;
    valid_mask = processor_count == 64
        ? UINT64_MAX
        : (UINT64_C(1) << processor_count) - 1;
    present_mask &= valid_mask;

    switch (type) {
    case NTASI_AIC_TARGET_INVALID:
    case NTASI_AIC_TARGET_SELF_ONLY:
        if (current_cpu >= processor_count ||
            (present_mask & (UINT64_C(1) << current_cpu)) == 0)
            return NTASI_AIC_TARGET_ERR_EMPTY;
        candidates = UINT64_C(1) << current_cpu;
        break;
    case NTASI_AIC_TARGET_ALL_INCLUDING_SELF:
        candidates = present_mask;
        break;
    case NTASI_AIC_TARGET_ALL_EXCLUDING_SELF:
        candidates = present_mask;
        if (current_cpu < 64)
            candidates &= ~(UINT64_C(1) << current_cpu);
        break;
    case NTASI_AIC_TARGET_PHYSICAL:
        /*
         * Windows names the controller-local hardware identifier here, which
         * AppleAicInitializeLocalUnit reports as the compact MPIDR.  Resolve
         * it through the live table; a flat CPU index is only correct while
         * every MPIDR happens to equal its logical number.
         */
        status = ntasi_aic_target_resolve_physical_mpidr(
            mpidrs, present_mask, processor_count, value0, &target_cpu);
        if (status != NTASI_AIC_TARGET_OK)
            return status;
        candidates = UINT64_C(1) << target_cpu;
        break;
    case NTASI_AIC_TARGET_LOGICAL_FLAT:
        candidates = present_mask & (uint64_t)value0;
        break;
    case NTASI_AIC_TARGET_LOGICAL_CLUSTERED:
        status = ntasi_aic_target_resolve_cluster_mpidr(
            mpidrs, present_mask, processor_count, value0, value1,
            &candidates);
        if (status != NTASI_AIC_TARGET_OK)
            return status;
        candidates &= present_mask;
        break;
    case NTASI_AIC_TARGET_REMAP_INDEX:
    case NTASI_AIC_TARGET_HYPERVISOR:
    default:
        return NTASI_AIC_TARGET_ERR_UNSUPPORTED;
    }

    if (candidates == 0)
        return NTASI_AIC_TARGET_ERR_EMPTY;
    *allowed_mask = candidates;
    return NTASI_AIC_TARGET_OK;
}

int ntasi_aic_forward_select(uint64_t allowed_mask,
                             uint64_t present_mask,
                             uint32_t current_cpu,
                             uint32_t *target_cpu)
{
    uint64_t eligible;

    if (target_cpu == NULL || current_cpu >= 64)
        return NTASI_AIC_TARGET_ERR_ARGUMENT;
    /* No recorded admission rule: keep the historical local dispatch. */
    if (allowed_mask == 0)
        return NTASI_AIC_FORWARD_LOCAL;
    eligible = allowed_mask & present_mask;
    /*
     * Never strand a real device interrupt because its recorded set names
     * only processors that are not (or no longer) present.
     */
    if (eligible == 0)
        return NTASI_AIC_FORWARD_LOCAL;
    if ((eligible & (UINT64_C(1) << current_cpu)) != 0)
        return NTASI_AIC_FORWARD_LOCAL;
    if (first_cpu(eligible, target_cpu) != NTASI_AIC_TARGET_OK)
        return NTASI_AIC_FORWARD_LOCAL;
    return NTASI_AIC_FORWARD_REMOTE;
}

int ntasi_aic_line_state_is_expressible(uint32_t trigger_mode,
                                        uint32_t polarity,
                                        int emulate_active_both,
                                        int enabled)
{
    /*
     * A disable programs MASK_SET and nothing else.  There is no polarity in
     * a mask write, and refusing to turn a line off can only strand it.
     */
    if (!enabled)
        return 1;
    /* Both-edge emulation is a software contract this driver does not offer. */
    if (emulate_active_both)
        return 0;
    if (trigger_mode != NTASI_AIC_TRIGGER_LEVEL_SENSITIVE &&
        trigger_mode != NTASI_AIC_TRIGGER_LATCHED)
        return 0;
    /*
     * UNKNOWN is the absence of a request, not a request for something else,
     * and ACTIVE_HIGH is the only polarity this controller has.  The HAL's
     * destination-change path rebuilds an INTERRUPT_LINE_STATE from its own
     * cache rather than from the ACPI descriptor, so this is the value a
     * device restart actually arrives with.
     */
    if (polarity == NTASI_AIC_POLARITY_ACTIVE_HIGH ||
        polarity == NTASI_AIC_POLARITY_UNKNOWN)
        return 1;
    /* ACTIVE_LOW and ACTIVE_BOTH are genuinely inexpressible on AIC. */
    return 0;
}

int ntasi_aic_target_resolve_single(uint32_t type,
                                    uint32_t value0,
                                    uint32_t value1,
                                    uint64_t present_mask,
                                    uint32_t current_cpu,
                                    uint32_t processor_count,
                                    uint32_t *target_cpu)
{
    uint64_t candidates;
    uint64_t valid_mask;

    if (target_cpu == NULL || processor_count == 0 || processor_count > 64)
        return NTASI_AIC_TARGET_ERR_ARGUMENT;
    valid_mask = processor_count == 64
        ? UINT64_MAX
        : (UINT64_C(1) << processor_count) - 1;
    present_mask &= valid_mask;

    switch (type) {
    case NTASI_AIC_TARGET_INVALID:
    case NTASI_AIC_TARGET_SELF_ONLY:
        if (current_cpu >= processor_count ||
            (present_mask & (UINT64_C(1) << current_cpu)) == 0)
            return NTASI_AIC_TARGET_ERR_EMPTY;
        *target_cpu = current_cpu;
        return NTASI_AIC_TARGET_OK;
    case NTASI_AIC_TARGET_PHYSICAL:
        if (value0 >= processor_count ||
            (present_mask & (UINT64_C(1) << value0)) == 0)
            return NTASI_AIC_TARGET_ERR_EMPTY;
        *target_cpu = value0;
        return NTASI_AIC_TARGET_OK;
    case NTASI_AIC_TARGET_ALL_INCLUDING_SELF:
        if (current_cpu < processor_count &&
            (present_mask & (UINT64_C(1) << current_cpu)) != 0) {
            *target_cpu = current_cpu;
            return NTASI_AIC_TARGET_OK;
        }
        return first_cpu(present_mask, target_cpu);
    case NTASI_AIC_TARGET_ALL_EXCLUDING_SELF:
        candidates = present_mask;
        if (current_cpu < 64)
            candidates &= ~(UINT64_C(1) << current_cpu);
        return first_cpu(candidates, target_cpu);
    case NTASI_AIC_TARGET_LOGICAL_FLAT:
        return first_cpu(present_mask & (uint64_t)value0, target_cpu);
    case NTASI_AIC_TARGET_LOGICAL_CLUSTERED:
        /* Legacy single-cluster fallback supports at most one 32-CPU mask. */
        if (value0 != 0)
            return NTASI_AIC_TARGET_ERR_UNSUPPORTED;
        return first_cpu(present_mask & (uint64_t)value1, target_cpu);
    case NTASI_AIC_TARGET_REMAP_INDEX:
    case NTASI_AIC_TARGET_HYPERVISOR:
    default:
        return NTASI_AIC_TARGET_ERR_UNSUPPORTED;
    }
}
