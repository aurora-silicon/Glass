/* SPDX-License-Identifier: MIT */
#include "AppleSartRuntimeCore.h"

#include <stddef.h>

static uint16_t entry_bit(unsigned int entry)
{
    return (uint16_t)(UINT16_C(1) << entry);
}

static uint32_t paddr_offset(const struct ntasi_sart_params *params,
                             unsigned int entry)
{
    return params->gen == NTASI_SART_GEN_V4 ?
        NTASI_SART_V4_PADDR_OFFSET(entry) : NTASI_SART_PADDR_OFFSET(entry);
}

static bool has_size_reg(const struct ntasi_sart_params *params)
{
    return params->gen == NTASI_SART_GEN_V3 ||
           params->gen == NTASI_SART_GEN_V4;
}

static uint32_t size_offset(const struct ntasi_sart_params *params,
                            unsigned int entry)
{
    return params->gen == NTASI_SART_GEN_V4 ?
        NTASI_SART_V4_SIZE_OFFSET(entry) : NTASI_SART_SIZE_OFFSET(entry);
}

static struct ntasi_sart_entry_values read_entry(
    struct ntasi_sart_runtime *runtime, unsigned int entry)
{
    struct ntasi_sart_entry_values values = {
        .config = runtime->ops.read32(
            runtime->opaque, NTASI_SART_CONFIG_OFFSET(entry)),
        .paddr = runtime->ops.read32(
            runtime->opaque, paddr_offset(runtime->params, entry)),
    };

    if (has_size_reg(runtime->params))
        values.size = runtime->ops.read32(
            runtime->opaque, size_offset(runtime->params, entry));
    return values;
}

static void barrier(struct ntasi_sart_runtime *runtime)
{
    if (runtime->ops.write_barrier != NULL)
        runtime->ops.write_barrier(runtime->opaque);
}

/* Publish address/size first and flags last so no partial region is active. */
static void program_entry(struct ntasi_sart_runtime *runtime,
                          const struct ntasi_sart_entry_regs *regs)
{
    runtime->ops.write32(runtime->opaque, regs->paddr.offset,
                         regs->paddr.value);
    if (regs->num_writes == 3)
        runtime->ops.write32(runtime->opaque, regs->size.offset,
                             regs->size.value);
    barrier(runtime);
    runtime->ops.write32(runtime->opaque, regs->config.offset,
                         regs->config.value);
    barrier(runtime);
}

static void clear_entry(struct ntasi_sart_runtime *runtime,
                        unsigned int entry)
{
    /* Revoke permission first; stale address/size values are then harmless. */
    runtime->ops.write32(runtime->opaque, NTASI_SART_CONFIG_OFFSET(entry), 0);
    barrier(runtime);
    runtime->ops.write32(runtime->opaque, paddr_offset(runtime->params, entry),
                         0);
    if (has_size_reg(runtime->params))
        runtime->ops.write32(runtime->opaque,
                             size_offset(runtime->params, entry), 0);
    barrier(runtime);
}

int ntasi_sart_runtime_init(struct ntasi_sart_runtime *runtime,
                            const struct ntasi_sart_params *params,
                            const struct ntasi_sart_runtime_ops *ops,
                            void *opaque)
{
    unsigned int entry;

    if (runtime == NULL || params == NULL || ops == NULL ||
        ops->read32 == NULL || ops->write32 == NULL)
        return NTASI_SART_RUNTIME_ERR_ARGUMENT;
    *runtime = (struct ntasi_sart_runtime){
        .params = params,
        .ops = *ops,
        .opaque = opaque,
    };
    for (entry = 0; entry < NTASI_SART_MAX_ENTRIES; ++entry) {
        struct ntasi_sart_entry_values values = read_entry(runtime, entry);
        uint64_t paddr;
        uint64_t size;
        uint8_t flags;

        if (ntasi_sart_entry_decode(params, &values, &flags, &paddr,
                                    &size) != NTASI_SART_OK)
            return NTASI_SART_RUNTIME_ERR_ARGUMENT;
        if (flags != 0)
            runtime->protected_entries |= entry_bit(entry);
    }
    return NTASI_SART_RUNTIME_OK;
}

int ntasi_sart_runtime_add(struct ntasi_sart_runtime *runtime,
                           uint64_t paddr, uint64_t size,
                           unsigned int *entry_out)
{
    struct ntasi_sart_entry_regs regs;
    unsigned int entry;
    int status;

    if (runtime == NULL || runtime->params == NULL || size == 0)
        return NTASI_SART_RUNTIME_ERR_ARGUMENT;
    for (entry = 0; entry < NTASI_SART_MAX_ENTRIES; ++entry) {
        uint16_t bit = entry_bit(entry);

        if ((runtime->protected_entries & bit) != 0 ||
            (runtime->used_entries & bit) != 0)
            continue;
        status = ntasi_sart_entry_encode(runtime->params, entry,
                                         runtime->params->flags_allow,
                                         paddr, size, &regs);
        if (status != NTASI_SART_OK)
            return status;
        runtime->used_entries |= bit;
        program_entry(runtime, &regs);
        if (entry_out != NULL)
            *entry_out = entry;
        return NTASI_SART_RUNTIME_OK;
    }
    return NTASI_SART_RUNTIME_ERR_NO_SPACE;
}

int ntasi_sart_runtime_remove(struct ntasi_sart_runtime *runtime,
                              uint64_t paddr, uint64_t size)
{
    unsigned int entry;

    if (runtime == NULL || runtime->params == NULL || size == 0)
        return NTASI_SART_RUNTIME_ERR_ARGUMENT;
    for (entry = 0; entry < NTASI_SART_MAX_ENTRIES; ++entry) {
        struct ntasi_sart_entry_values values;
        uint64_t entry_paddr;
        uint64_t entry_size;
        uint8_t flags;
        uint16_t bit = entry_bit(entry);

        if ((runtime->used_entries & bit) == 0)
            continue;
        values = read_entry(runtime, entry);
        if (ntasi_sart_entry_decode(runtime->params, &values, &flags,
                                    &entry_paddr, &entry_size) !=
            NTASI_SART_OK)
            continue;
        if (entry_paddr != paddr || entry_size != size)
            continue;
        clear_entry(runtime, entry);
        runtime->used_entries &= (uint16_t)~bit;
        return NTASI_SART_RUNTIME_OK;
    }
    return NTASI_SART_RUNTIME_ERR_NOT_FOUND;
}

void ntasi_sart_runtime_clear_owned(struct ntasi_sart_runtime *runtime)
{
    unsigned int entry;

    if (runtime == NULL || runtime->params == NULL)
        return;
    for (entry = 0; entry < NTASI_SART_MAX_ENTRIES; ++entry) {
        uint16_t bit = entry_bit(entry);

        if ((runtime->used_entries & bit) == 0)
            continue;
        clear_entry(runtime, entry);
    }
    runtime->used_entries = 0;
}

int ntasi_sart_runtime_read(struct ntasi_sart_runtime *runtime,
                            unsigned int entry, uint8_t *flags,
                            uint64_t *paddr, uint64_t *size)
{
    struct ntasi_sart_entry_values values;

    if (runtime == NULL || runtime->params == NULL || flags == NULL ||
        paddr == NULL || size == NULL)
        return NTASI_SART_RUNTIME_ERR_ARGUMENT;
    if (entry >= NTASI_SART_MAX_ENTRIES)
        return NTASI_SART_RUNTIME_ERR_ARGUMENT;

    values = read_entry(runtime, entry);
    return ntasi_sart_entry_decode(runtime->params, &values, flags, paddr,
                                   size) == NTASI_SART_OK
               ? NTASI_SART_RUNTIME_OK
               : NTASI_SART_RUNTIME_ERR_ARGUMENT;
}

int ntasi_sart_runtime_close_all(struct ntasi_sart_runtime *runtime,
                                 unsigned int *still_armed)
{
    unsigned int entry;
    unsigned int armed = 0;

    if (still_armed != NULL)
        *still_armed = 0;
    if (runtime == NULL || runtime->params == NULL)
        return NTASI_SART_RUNTIME_ERR_ARGUMENT;

    for (entry = 0; entry < NTASI_SART_MAX_ENTRIES; ++entry) {
        struct ntasi_sart_entry_values values;
        uint64_t paddr;
        uint64_t size;
        uint8_t flags;

        /*
         * Unconditional.  An entry this runtime never added -- iBoot's, in
         * particular -- is exactly the kind that must still be closed.
         */
        clear_entry(runtime, entry);

        /*
         * Verify.  A revoked permission the hardware did not take is a window
         * that is still open, and must not be reported as shut.
         */
        values = read_entry(runtime, entry);
        if (ntasi_sart_entry_decode(runtime->params, &values, &flags, &paddr,
                                    &size) != NTASI_SART_OK) {
            ++armed;
            continue;
        }
        if (flags != 0)
            ++armed;
    }

    runtime->used_entries = 0;
    runtime->protected_entries = 0;
    if (still_armed != NULL)
        *still_armed = armed;
    return armed == 0 ? NTASI_SART_RUNTIME_OK
                      : NTASI_SART_RUNTIME_ERR_NOT_CLEARED;
}

/* The bits of the config word that are the entry's: v3 and v4 keep the flags alone in it. */
static uint32_t config_bits(const struct ntasi_sart_params *params)
{
    return has_size_reg(params) ?
        UINT32_C(0xff) : params->config_flags_mask | params->config_size_mask;
}

static bool same_entry(const struct ntasi_sart_params *params,
                       const struct ntasi_sart_entry_values *left,
                       const struct ntasi_sart_entry_values *right)
{
    return ((left->config ^ right->config) & config_bits(params)) == 0 &&
           left->paddr == right->paddr &&
           (!has_size_reg(params) || left->size == right->size);
}

int ntasi_sart_runtime_save(struct ntasi_sart_runtime *runtime, uint16_t mask,
                            struct ntasi_sart_saved *saved)
{
    unsigned int entry;

    if (runtime == NULL || runtime->params == NULL || saved == NULL)
        return NTASI_SART_RUNTIME_ERR_ARGUMENT;
    *saved = (struct ntasi_sart_saved){.mask = mask};
    for (entry = 0; entry < NTASI_SART_MAX_ENTRIES; ++entry)
        if ((mask & entry_bit(entry)) != 0)
            saved->entries[entry] = read_entry(runtime, entry);
    return NTASI_SART_RUNTIME_OK;
}

int ntasi_sart_runtime_replay(struct ntasi_sart_runtime *runtime,
                              const struct ntasi_sart_saved *saved,
                              struct ntasi_sart_replay *report)
{
    struct ntasi_sart_replay seen = {0};
    unsigned int entry;

    if (report != NULL)
        *report = seen;
    if (runtime == NULL || runtime->params == NULL || saved == NULL)
        return NTASI_SART_RUNTIME_ERR_ARGUMENT;

    /*
     * Clear every non-protected slot not in saved->mask before the saved
     * entries come back: unsaved own grants go (R7), and after SoC power loss
     * SARTv3 resets idle slots to non-zero hardware defaults (cfg=0x000000c0,
     * paddr=0, size=0) which would otherwise make a later
     * ntasi_sart_runtime_init() (such as S4 dump-stack init) classify every
     * slot as protected and fail with NO_SPACE.
     */
    for (entry = 0; entry < NTASI_SART_MAX_ENTRIES; ++entry)
        if ((saved->mask & entry_bit(entry)) == 0 &&
            (runtime->protected_entries & entry_bit(entry)) == 0)
            clear_entry(runtime, entry);
    runtime->used_entries &= saved->mask;

    for (entry = 0; entry < NTASI_SART_MAX_ENTRIES; ++entry) {
        const struct ntasi_sart_entry_values *values = &saved->entries[entry];
        struct ntasi_sart_entry_values found;
        struct ntasi_sart_entry_values back;
        uint64_t paddr;
        uint64_t size;
        uint8_t flags;

        if ((saved->mask & entry_bit(entry)) == 0)
            continue;
        found = read_entry(runtime, entry);
        if (!same_entry(runtime->params, &found, values)) {
            if (seen.changed == 0) {
                seen.slot = (uint16_t)entry;
                seen.found = found;
            }
            seen.changed |= entry_bit(entry);
            if (ntasi_sart_entry_decode(runtime->params, &found, &flags, &paddr,
                                        &size) != NTASI_SART_OK || flags != 0)
                seen.armed |= entry_bit(entry);
        }
        /* R4: whatever it read. */
        runtime->ops.write32(runtime->opaque,
                             paddr_offset(runtime->params, entry),
                             values->paddr);
        if (has_size_reg(runtime->params))
            runtime->ops.write32(runtime->opaque,
                                 size_offset(runtime->params, entry),
                                 values->size);
        barrier(runtime);
        runtime->ops.write32(runtime->opaque, NTASI_SART_CONFIG_OFFSET(entry),
                             values->config & config_bits(runtime->params));
        barrier(runtime);
        seen.written++;
        back = read_entry(runtime, entry);
        if (!same_entry(runtime->params, &back, values)) { /* R17 */
            if (seen.refused == 0) {
                seen.slot = (uint16_t)entry;
                seen.found = back;
            }
            seen.refused |= entry_bit(entry);
        }
    }
    if (report != NULL)
        *report = seen;
    return NTASI_SART_RUNTIME_OK;
}
