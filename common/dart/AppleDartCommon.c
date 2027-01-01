/* SPDX-License-Identifier: MIT */
#include "AppleDartCommon.h"

#include <string.h>

static int
dart_io_read32(const struct apple_dart_io *io, uint32_t offset, uint32_t *val)
{
    if (io == NULL || io->read32 == NULL || val == NULL)
        return APPLE_DART_ERR_ARGUMENT;
    return io->read32(io->ctx, offset, val) == 0 ? APPLE_DART_OK
                                                 : APPLE_DART_ERR_IO;
}

static int
dart_io_write32(const struct apple_dart_io *io, uint32_t offset, uint32_t val)
{
    if (io == NULL || io->write32 == NULL)
        return APPLE_DART_ERR_ARGUMENT;
    return io->write32(io->ctx, offset, val) == 0 ? APPLE_DART_OK
                                                  : APPLE_DART_ERR_IO;
}

static int
dart_io_barrier(const struct apple_dart_io *io)
{
    if (io == NULL || io->barrier == NULL)
        return APPLE_DART_ERR_ARGUMENT;
    return io->barrier(io->ctx) == 0 ? APPLE_DART_OK : APPLE_DART_ERR_IO;
}

static void
dart_io_delay_1us(const struct apple_dart_io *io)
{
    if (io != NULL && io->delay_us != NULL)
        io->delay_us(io->ctx, 1u);
}

static int
dart_poll_mask_clear(const struct apple_dart_io *io, uint32_t offset,
                     uint32_t busy_mask, uint32_t poll_attempts,
                     uint32_t *poll_reads_out)
{
    uint32_t i;

    for (i = 0u; i < poll_attempts; ++i) {
        uint32_t val = 0u;
        int rc = dart_io_read32(io, offset, &val);

        if (poll_reads_out != NULL)
            *poll_reads_out += 1u;
        if (rc != APPLE_DART_OK)
            return rc;
        if ((val & busy_mask) == 0u)
            return APPLE_DART_OK;
        dart_io_delay_1us(io);
    }
    return APPLE_DART_ERR_TIMEOUT;
}

const char *
apple_dart_gen_name(enum apple_dart_gen gen)
{
    switch (gen) {
    case APPLE_DART_GEN_T8020:
        return "dart,t8020";
    case APPLE_DART_GEN_T6000:
        return "dart,t6000";
    case APPLE_DART_GEN_T8110:
        return "dart,t8110";
    case APPLE_DART_GEN_GEN3:
        return "dart,gen3";
    case APPLE_DART_GEN_CONFLICT:
        return "conflict";
    default:
        return "unknown";
    }
}

int
apple_dart_decode_params(enum apple_dart_gen compat_gen,
                         uint32_t params1,
                         uint32_t params2,
                         uint32_t params3,
                         uint32_t params4,
                         struct apple_dart_hw_info *out)
{
    uint32_t page_shift;

    if (out == NULL)
        return APPLE_DART_ERR_ARGUMENT;
    memset(out, 0, sizeof(*out));

    if (compat_gen == APPLE_DART_GEN_UNKNOWN ||
        compat_gen == APPLE_DART_GEN_CONFLICT)
        return APPLE_DART_ERR_UNSUPPORTED;

    if (params1 == UINT32_MAX || params2 == UINT32_MAX)
        return APPLE_DART_ERR_PARAMS;

    page_shift = (params1 & APPLE_DART_PARAMS1_PAGE_SHIFT_MASK) >>
                 APPLE_DART_PARAMS1_PAGE_SHIFT_SHIFT;

    out->gen = compat_gen;
    out->params1 = params1;
    out->params2 = params2;
    out->supports_bypass = (params2 & APPLE_DART_PARAMS2_BYPASS_SUPPORT) != 0u;

    if (compat_gen == APPLE_DART_GEN_T8020 ||
        compat_gen == APPLE_DART_GEN_T6000) {
        if (compat_gen == APPLE_DART_GEN_T8020) {
            if (page_shift != 12u && page_shift != 14u)
                return APPLE_DART_ERR_PARAMS;
            out->pa_width = 36u;
        } else {
            if (page_shift != 14u)
                return APPLE_DART_ERR_PARAMS;
            out->pa_width = 42u;
        }
        out->page_shift = page_shift;
        out->page_size = UINT32_C(1) << page_shift;
        out->bits_per_level = page_shift - 3u;
        out->entries_per_table = out->page_size / 8u;
        out->va_width = 32u;
        out->sid_count = APPLE_DART_T8020_DEFAULT_SIDS;
        out->ttbr_count = APPLE_DART_T8020_TTBR_COUNT;
        out->table_levels = 2u;
        out->version = 0u;
        return APPLE_DART_OK;
    }

    if (compat_gen == APPLE_DART_GEN_T8110 ||
        compat_gen == APPLE_DART_GEN_GEN3) {
        uint32_t pa_width;
        uint32_t va_width;
        uint32_t version;
        uint32_t sid_count;

        if (params3 == UINT32_MAX || params4 == UINT32_MAX)
            return APPLE_DART_ERR_PARAMS;
        if (page_shift != 14u)
            return APPLE_DART_ERR_PARAMS;

        pa_width = (params3 & APPLE_DART_T8110_PARAMS3_PA_WIDTH_MASK) >>
                   APPLE_DART_T8110_PARAMS3_PA_WIDTH_SHIFT;
        va_width = (params3 & APPLE_DART_T8110_PARAMS3_VA_WIDTH_MASK) >>
                   APPLE_DART_T8110_PARAMS3_VA_WIDTH_SHIFT;
        version = params3 & APPLE_DART_T8110_PARAMS3_VERSION_MASK;
        sid_count = params4 & APPLE_DART_T8110_PARAMS4_SID_COUNT_MASK;

        if (compat_gen == APPLE_DART_GEN_T8110) {
            if (version >= APPLE_DART_VERSION_GEN3)
                return APPLE_DART_ERR_PARAMS;
        } else {
            if (version < APPLE_DART_VERSION_GEN3)
                return APPLE_DART_ERR_PARAMS;
        }

        if (pa_width < 14u || pa_width > 42u)
            return APPLE_DART_ERR_PARAMS;
        if (va_width == 0u)
            va_width = 36u;
        if (va_width < 32u || va_width > 42u)
            return APPLE_DART_ERR_PARAMS;
        if (sid_count == 0u || sid_count > APPLE_DART_T8110_MAX_SIDS)
            return APPLE_DART_ERR_PARAMS;

        out->params3 = params3;
        out->params4 = params4;
        out->version = version;
        out->page_shift = page_shift;
        out->page_size = UINT32_C(1) << page_shift;
        out->bits_per_level = page_shift - 3u;
        out->entries_per_table = out->page_size / 8u;
        out->pa_width = pa_width;
        out->va_width = va_width;
        out->sid_count = sid_count;
        out->ttbr_count = 1u;
        out->four_level = (va_width > 36u);
        out->table_levels = out->four_level ? 3u : 2u;
        if (compat_gen == APPLE_DART_GEN_T8110) {
            out->has_v2_tlbi = (version >= APPLE_DART_VERSION_V2_2);
            out->has_block_error = (version >= APPLE_DART_VERSION_V2_3);
            out->has_v24_irq = (version >= APPLE_DART_VERSION_V2_4);
            out->has_ctc_flush = (params2 & APPLE_DART_PARAMS2_CTC) != 0u;
        }
        return APPLE_DART_OK;
    }

    return APPLE_DART_ERR_UNSUPPORTED;
}

int
apple_dart_probe_hw(const struct apple_dart_io *io,
                    enum apple_dart_gen compat_gen,
                    uint32_t aperture_len,
                    struct apple_dart_hw_info *out)
{
    uint32_t p1 = 0u, p2 = 0u, p3 = 0u, p4 = 0u;
    int rc;

    if (io == NULL || io->read32 == NULL || out == NULL)
        return APPLE_DART_ERR_ARGUMENT;
    if (compat_gen == APPLE_DART_GEN_UNKNOWN ||
        compat_gen == APPLE_DART_GEN_CONFLICT)
        return APPLE_DART_ERR_UNSUPPORTED;
    if (aperture_len < APPLE_DART_MIN_APERTURE_SIZE)
        return APPLE_DART_ERR_RANGE;

    rc = dart_io_read32(io, APPLE_DART_REG_PARAMS1, &p1);
    if (rc != APPLE_DART_OK)
        return rc;
    rc = dart_io_read32(io, APPLE_DART_REG_PARAMS2, &p2);
    if (rc != APPLE_DART_OK)
        return rc;

    if (compat_gen == APPLE_DART_GEN_T8110 ||
        compat_gen == APPLE_DART_GEN_GEN3) {
        rc = dart_io_read32(io, APPLE_DART_T8110_REG_PARAMS3, &p3);
        if (rc != APPLE_DART_OK)
            return rc;
        rc = dart_io_read32(io, APPLE_DART_T8110_REG_PARAMS4, &p4);
        if (rc != APPLE_DART_OK)
            return rc;
    }

    return apple_dart_decode_params(compat_gen, p1, p2, p3, p4, out);
}

uint32_t
apple_dart_tcr_offset(enum apple_dart_gen gen, uint32_t sid)
{
    if (gen == APPLE_DART_GEN_T8020 || gen == APPLE_DART_GEN_T6000)
        return APPLE_DART_T8020_REG_TCR_BASE +
               sid * APPLE_DART_T8020_TCR_STRIDE;
    if (gen == APPLE_DART_GEN_T8110 || gen == APPLE_DART_GEN_GEN3)
        return APPLE_DART_T8110_REG_TCR_BASE +
               sid * APPLE_DART_T8110_TCR_STRIDE;
    return 0u;
}

uint32_t
apple_dart_ttbr_offset(enum apple_dart_gen gen, uint32_t sid, uint32_t ttbr_idx)
{
    if (gen == APPLE_DART_GEN_T8020 || gen == APPLE_DART_GEN_T6000)
        return APPLE_DART_T8020_REG_TTBR_BASE +
               sid * APPLE_DART_T8020_TTBR_STRIDE + ttbr_idx * 4u;
    if (gen == APPLE_DART_GEN_T8110 || gen == APPLE_DART_GEN_GEN3)
        return APPLE_DART_T8110_REG_TTBR_BASE +
               sid * APPLE_DART_T8110_TTBR_STRIDE;
    return 0u;
}

uint32_t
apple_dart_error_offset(enum apple_dart_gen gen)
{
    if (gen == APPLE_DART_GEN_T8020 || gen == APPLE_DART_GEN_T6000)
        return APPLE_DART_T8020_REG_ERROR;
    if (gen == APPLE_DART_GEN_T8110 || gen == APPLE_DART_GEN_GEN3)
        return APPLE_DART_T8110_REG_ERROR;
    return 0u;
}

uint32_t
apple_dart_lock_offset(enum apple_dart_gen gen, uint32_t *lock_bit_out)
{
    if (gen == APPLE_DART_GEN_T8020 || gen == APPLE_DART_GEN_T6000) {
        if (lock_bit_out != NULL)
            *lock_bit_out = APPLE_DART_T8020_CONFIG_LOCK;
        return APPLE_DART_T8020_REG_CONFIG;
    }
    if (gen == APPLE_DART_GEN_T8110 || gen == APPLE_DART_GEN_GEN3) {
        if (lock_bit_out != NULL)
            *lock_bit_out = APPLE_DART_T8110_PROTECT_TTBR_TCR;
        return APPLE_DART_T8110_REG_PROTECT;
    }
    if (lock_bit_out != NULL)
        *lock_bit_out = 0u;
    return 0u;
}

uint32_t
apple_dart_tcr_translate_bits(const struct apple_dart_hw_info *info)
{
    if (info == NULL)
        return 0u;
    if (info->gen == APPLE_DART_GEN_T8020 || info->gen == APPLE_DART_GEN_T6000)
        return APPLE_DART_T8020_TCR_TRANSLATE_ENABLE;
    if (info->gen == APPLE_DART_GEN_T8110 || info->gen == APPLE_DART_GEN_GEN3) {
        return APPLE_DART_T8110_TCR_TRANSLATE_ENABLE |
               (info->four_level ? APPLE_DART_T8110_TCR_FOUR_LEVEL : 0u);
    }
    return 0u;
}

uint32_t
apple_dart_tcr_bypass_bits(const struct apple_dart_hw_info *info)
{
    if (info == NULL)
        return 0u;
    if (info->gen == APPLE_DART_GEN_T8020 || info->gen == APPLE_DART_GEN_T6000)
        return APPLE_DART_T8020_TCR_FULL_BYPASS;
    if (info->gen == APPLE_DART_GEN_T8110)
        return APPLE_DART_T8110_TCR_FULL_BYPASS;
    return 0u;
}

uint32_t
apple_dart_tlb_flush_sid_cmd(const struct apple_dart_hw_info *info,
                             uint32_t sid)
{
    if (info == NULL || info->gen != APPLE_DART_GEN_T8110 ||
        sid >= APPLE_DART_T8110_MAX_SIDS)
        return 0u;
    return APPLE_DART_T8110_TLB_CMD_FLUSH_SID |
           (sid & APPLE_DART_T8110_TLB_STREAM_MASK) |
           (info->has_v2_tlbi ? APPLE_DART_T8110_TLB_V2 : 0u);
}

static int
dart_encode_pa_field(const struct apple_dart_hw_info *info, uint64_t pa,
                     uint64_t *field_out)
{
    uint64_t page_mask;

    if (info == NULL || field_out == NULL || info->page_size == 0u ||
        info->pa_width < info->page_shift || info->pa_width > 42u)
        return APPLE_DART_ERR_ARGUMENT;

    page_mask = (uint64_t)info->page_size - UINT64_C(1);
    if ((pa & page_mask) != 0u)
        return APPLE_DART_ERR_ALIGN;
    if ((pa >> info->pa_width) != 0u)
        return APPLE_DART_ERR_RANGE;

    if (info->gen == APPLE_DART_GEN_T8020) {
        uint64_t pa_mask = (info->page_shift == 12u)
                               ? APPLE_DART_T8020_PTE_PA_MASK_4K
                               : APPLE_DART_T8020_PTE_PA_MASK_16K;
        if ((pa & ~pa_mask) != 0u)
            return APPLE_DART_ERR_RANGE;
        *field_out = pa;
        return APPLE_DART_OK;
    }

    if (info->gen == APPLE_DART_GEN_T6000 ||
        info->gen == APPLE_DART_GEN_T8110 ||
        info->gen == APPLE_DART_GEN_GEN3) {
        uint64_t shifted = pa >> APPLE_DART_DART2_PTE_PA_SHIFT;
        if ((shifted & ~APPLE_DART_DART2_PTE_PA_MASK) != 0u ||
            (shifted << APPLE_DART_DART2_PTE_PA_SHIFT) != pa)
            return APPLE_DART_ERR_RANGE;
        *field_out = shifted;
        return APPLE_DART_OK;
    }

    return APPLE_DART_ERR_UNSUPPORTED;
}

int
apple_dart_encode_leaf_pte(const struct apple_dart_hw_info *info,
                           uint64_t pa,
                           uint64_t extra_flags,
                           uint64_t *pte_out)
{
    uint64_t field = 0u;
    uint64_t flags;
    int rc;

    if (info == NULL || pte_out == NULL)
        return APPLE_DART_ERR_ARGUMENT;

    rc = dart_encode_pa_field(info, pa, &field);
    if (rc != APPLE_DART_OK)
        return rc;

    flags = APPLE_DART_PTE_SP_END_FULL | APPLE_DART_PTE_VALID;
    if (info->gen == APPLE_DART_GEN_T8020)
        flags |= APPLE_DART_T8020_PTE_DISABLE_SP;

    *pte_out = field | flags | extra_flags;
    return APPLE_DART_OK;
}

int
apple_dart_encode_table_pte(const struct apple_dart_hw_info *info,
                            uint64_t table_pa,
                            bool include_sp_end,
                            uint64_t *pte_out)
{
    uint64_t field = 0u;
    uint64_t flags;
    int rc;

    if (info == NULL || pte_out == NULL)
        return APPLE_DART_ERR_ARGUMENT;

    rc = dart_encode_pa_field(info, table_pa, &field);
    if (rc != APPLE_DART_OK)
        return rc;

    flags = APPLE_DART_PTE_VALID;
    if (include_sp_end)
        flags |= APPLE_DART_PTE_SP_END_FULL;

    *pte_out = field | flags;
    return APPLE_DART_OK;
}

int
apple_dart_decode_pte(const struct apple_dart_hw_info *info,
                      uint64_t pte,
                      uint64_t *pa_out)
{
    if (info == NULL || pa_out == NULL)
        return APPLE_DART_ERR_ARGUMENT;
    if ((pte & APPLE_DART_PTE_VALID) == 0u)
        return APPLE_DART_ERR_INVALID;

    if (info->gen == APPLE_DART_GEN_T8020) {
        uint64_t pa_mask = (info->page_shift == 12u)
                               ? APPLE_DART_T8020_PTE_PA_MASK_4K
                               : APPLE_DART_T8020_PTE_PA_MASK_16K;
        *pa_out = pte & pa_mask;
        return APPLE_DART_OK;
    }

    if (info->gen == APPLE_DART_GEN_T6000 ||
        info->gen == APPLE_DART_GEN_T8110 ||
        info->gen == APPLE_DART_GEN_GEN3) {
        *pa_out = (pte & APPLE_DART_DART2_PTE_PA_MASK)
                  << APPLE_DART_DART2_PTE_PA_SHIFT;
        return APPLE_DART_OK;
    }

    return APPLE_DART_ERR_UNSUPPORTED;
}

int
apple_dart_encode_ttbr(const struct apple_dart_hw_info *info,
                       uint64_t root_pa,
                       uint32_t *ttbr_out)
{
    uint64_t page_mask;

    if (info == NULL || ttbr_out == NULL || info->page_size == 0u ||
        info->pa_width < info->page_shift || info->pa_width > 42u)
        return APPLE_DART_ERR_ARGUMENT;

    page_mask = (uint64_t)info->page_size - UINT64_C(1);
    if ((root_pa & page_mask) != 0u)
        return APPLE_DART_ERR_ALIGN;
    if ((root_pa >> info->pa_width) != 0u)
        return APPLE_DART_ERR_RANGE;

    if (info->gen == APPLE_DART_GEN_T8020 ||
        info->gen == APPLE_DART_GEN_T6000) {
        uint64_t shifted = root_pa >> APPLE_DART_T8020_TTBR_SHIFT;
        if (shifted > APPLE_DART_T8020_TTBR_ADDR_MASK)
            return APPLE_DART_ERR_RANGE;
        *ttbr_out = (uint32_t)shifted | APPLE_DART_T8020_TTBR_VALID;
        return APPLE_DART_OK;
    }

    if (info->gen == APPLE_DART_GEN_T8110 ||
        info->gen == APPLE_DART_GEN_GEN3) {
        uint64_t page = root_pa >> APPLE_DART_T8110_TTBR_PA_SHIFT;
        uint64_t max_page =
            (uint64_t)(APPLE_DART_T8110_TTBR_ADDR_MASK >>
                       APPLE_DART_T8110_TTBR_FIELD_SHIFT);
        if (page > max_page)
            return APPLE_DART_ERR_RANGE;
        *ttbr_out = ((uint32_t)page << APPLE_DART_T8110_TTBR_FIELD_SHIFT) |
                    APPLE_DART_T8110_TTBR_VALID;
        return APPLE_DART_OK;
    }

    return APPLE_DART_ERR_UNSUPPORTED;
}

int
apple_dart_decode_ttbr(const struct apple_dart_hw_info *info,
                       uint32_t ttbr,
                       uint64_t *root_pa_out)
{
    if (info == NULL || root_pa_out == NULL)
        return APPLE_DART_ERR_ARGUMENT;

    if (info->gen == APPLE_DART_GEN_T8020 ||
        info->gen == APPLE_DART_GEN_T6000) {
        if ((ttbr & APPLE_DART_T8020_TTBR_VALID) == 0u)
            return APPLE_DART_ERR_INVALID;
        *root_pa_out = (uint64_t)(ttbr & APPLE_DART_T8020_TTBR_ADDR_MASK)
                       << APPLE_DART_T8020_TTBR_SHIFT;
        return APPLE_DART_OK;
    }

    if (info->gen == APPLE_DART_GEN_T8110 ||
        info->gen == APPLE_DART_GEN_GEN3) {
        if ((ttbr & APPLE_DART_T8110_TTBR_VALID) == 0u)
            return APPLE_DART_ERR_INVALID;
        *root_pa_out =
            (uint64_t)((ttbr & APPLE_DART_T8110_TTBR_ADDR_MASK) >>
                       APPLE_DART_T8110_TTBR_FIELD_SHIFT)
            << APPLE_DART_T8110_TTBR_PA_SHIFT;
        return APPLE_DART_OK;
    }

    return APPLE_DART_ERR_UNSUPPORTED;
}

int
apple_dart_iova_indices(const struct apple_dart_hw_info *info,
                        uint64_t iova,
                        struct apple_dart_iova_walk *out)
{
    uint64_t page_mask;
    uint32_t bpl;
    uint32_t idx_mask;

    if (info == NULL || out == NULL || info->page_size == 0u ||
        info->bits_per_level == 0u || info->va_width < info->page_shift ||
        info->va_width > 42u)
        return APPLE_DART_ERR_ARGUMENT;

    memset(out, 0, sizeof(*out));
    page_mask = (uint64_t)info->page_size - UINT64_C(1);
    if ((iova & page_mask) != 0u)
        return APPLE_DART_ERR_ALIGN;
    if ((iova >> info->va_width) != 0u)
        return APPLE_DART_ERR_RANGE;

    bpl = info->bits_per_level;
    idx_mask = (UINT32_C(1) << bpl) - 1u;

    out->l2_idx = (uint32_t)((iova >> info->page_shift) & idx_mask);
    out->l1_idx = (uint32_t)((iova >> (info->page_shift + bpl)) & idx_mask);

    if (info->four_level) {
        uint32_t l0_shift = info->page_shift + 2u * bpl;
        out->ttbr_idx = 0u;
        out->l0_idx = (uint32_t)(iova >> l0_shift);
        out->table_levels = 3u;
        if (out->l0_idx >= info->entries_per_table)
            return APPLE_DART_ERR_RANGE;
    } else {
        uint32_t ttbr_shift = info->page_shift + 2u * bpl;
        uint32_t ttbr_idx = (uint32_t)(iova >> ttbr_shift);
        if (ttbr_idx >= info->ttbr_count)
            return APPLE_DART_ERR_RANGE;
        out->ttbr_idx = ttbr_idx;
        out->l0_idx = 0u;
        out->table_levels = 2u;
    }

    return APPLE_DART_OK;
}

int
apple_dart_is_locked(const struct apple_dart_hw_info *info,
                     const struct apple_dart_io *io,
                     bool *locked_out)
{
    uint32_t lock_bit = 0u;
    uint32_t lock_off;
    uint32_t val = 0u;
    int rc;

    if (info == NULL || io == NULL || locked_out == NULL)
        return APPLE_DART_ERR_ARGUMENT;

    lock_off = apple_dart_lock_offset(info->gen, &lock_bit);
    if (lock_bit == 0u)
        return APPLE_DART_ERR_UNSUPPORTED;

    rc = dart_io_read32(io, lock_off, &val);
    if (rc != APPLE_DART_OK)
        return rc;

    *locked_out = (val & lock_bit) != 0u;
    return APPLE_DART_OK;
}

int
apple_dart_stream_enable(const struct apple_dart_hw_info *info,
                         const struct apple_dart_io *io,
                         uint32_t sid)
{
    if (info == NULL || io == NULL || sid >= info->sid_count)
        return APPLE_DART_ERR_ARGUMENT;

    if (info->gen == APPLE_DART_GEN_T8020 ||
        info->gen == APPLE_DART_GEN_T6000) {
        uint32_t cur = 0u;
        int rc;

        if (sid >= APPLE_DART_T8020_MAX_SIDS)
            return APPLE_DART_ERR_ARGUMENT;
        rc = dart_io_read32(io, APPLE_DART_T8020_REG_ENABLED_STREAMS, &cur);
        if (rc != APPLE_DART_OK)
            return rc;
        return dart_io_write32(io, APPLE_DART_T8020_REG_ENABLED_STREAMS,
                               cur | (UINT32_C(1) << sid));
    }

    if (info->gen == APPLE_DART_GEN_T8110) {
        return dart_io_write32(
            io, APPLE_DART_T8110_REG_ENABLE_STREAMS + (sid >> 5) * 4u,
            UINT32_C(1) << (sid & 31u));
    }

    return APPLE_DART_ERR_UNSUPPORTED;
}

int
apple_dart_stream_disable(const struct apple_dart_hw_info *info,
                          const struct apple_dart_io *io,
                          uint32_t sid)
{
    if (info == NULL || io == NULL || sid >= info->sid_count)
        return APPLE_DART_ERR_ARGUMENT;

    if (info->gen == APPLE_DART_GEN_T8020 ||
        info->gen == APPLE_DART_GEN_T6000) {
        uint32_t cur = 0u;
        int rc;

        if (sid >= APPLE_DART_T8020_MAX_SIDS)
            return APPLE_DART_ERR_ARGUMENT;
        rc = dart_io_read32(io, APPLE_DART_T8020_REG_ENABLED_STREAMS, &cur);
        if (rc != APPLE_DART_OK)
            return rc;
        return dart_io_write32(io, APPLE_DART_T8020_REG_ENABLED_STREAMS,
                               cur & ~(UINT32_C(1) << sid));
    }

    if (info->gen == APPLE_DART_GEN_T8110) {
        return dart_io_write32(
            io, APPLE_DART_T8110_REG_DISABLE_STREAMS + (sid >> 5) * 4u,
            UINT32_C(1) << (sid & 31u));
    }

    return APPLE_DART_ERR_UNSUPPORTED;
}

int
apple_dart_tlb_flush_sid(const struct apple_dart_hw_info *info,
                         const struct apple_dart_io *io,
                         uint32_t sid,
                         uint32_t poll_attempts,
                         uint32_t *poll_reads_out)
{
    int rc;

    if (poll_reads_out != NULL)
        *poll_reads_out = 0u;

    if (info == NULL || io == NULL || sid >= info->sid_count ||
        poll_attempts == 0u || poll_attempts > APPLE_DART_MAX_POLL_ATTEMPTS)
        return APPLE_DART_ERR_ARGUMENT;

    if (info->gen == APPLE_DART_GEN_GEN3) {
        if (io->gen3_tlbi == NULL)
            return APPLE_DART_ERR_UNSUPPORTED;
        rc = dart_io_barrier(io);
        if (rc != APPLE_DART_OK)
            return rc;
        return io->gen3_tlbi(io->ctx, sid) == 0 ? APPLE_DART_OK
                                                : APPLE_DART_ERR_IO;
    }

    if (info->gen == APPLE_DART_GEN_T8020 ||
        info->gen == APPLE_DART_GEN_T6000) {
        if (sid >= APPLE_DART_T8020_MAX_SIDS)
            return APPLE_DART_ERR_ARGUMENT;

        rc = dart_io_barrier(io);
        if (rc != APPLE_DART_OK)
            return rc;
        rc = dart_poll_mask_clear(io, APPLE_DART_T8020_REG_STREAM_COMMAND,
                                  APPLE_DART_T8020_CMD_BUSY, poll_attempts,
                                  poll_reads_out);
        if (rc != APPLE_DART_OK)
            return rc;
        rc = dart_io_write32(io, APPLE_DART_T8020_REG_STREAM_SELECT,
                             UINT32_C(1) << sid);
        if (rc != APPLE_DART_OK)
            return rc;
        rc = dart_io_barrier(io);
        if (rc != APPLE_DART_OK)
            return rc;
        rc = dart_io_write32(io, APPLE_DART_T8020_REG_STREAM_COMMAND,
                             APPLE_DART_T8020_CMD_INVALIDATE);
        if (rc != APPLE_DART_OK)
            return rc;
        return dart_poll_mask_clear(io, APPLE_DART_T8020_REG_STREAM_COMMAND,
                                    APPLE_DART_T8020_CMD_BUSY, poll_attempts,
                                    poll_reads_out);
    }

    if (info->gen == APPLE_DART_GEN_T8110) {
        uint32_t cmd = apple_dart_tlb_flush_sid_cmd(info, sid);

        rc = dart_io_barrier(io);
        if (rc != APPLE_DART_OK)
            return rc;
        if (info->has_ctc_flush) {
            rc = dart_io_write32(io, APPLE_DART_T8110_REG_CTC_FLUSH, 1u);
            if (rc != APPLE_DART_OK)
                return rc;
            rc = dart_io_barrier(io);
            if (rc != APPLE_DART_OK)
                return rc;
            rc = dart_poll_mask_clear(io, APPLE_DART_T8110_REG_CTC_FLUSH,
                                      1u, poll_attempts, poll_reads_out);
            if (rc != APPLE_DART_OK)
                return rc;
        }
        rc = dart_poll_mask_clear(io, APPLE_DART_T8110_REG_TLB_CMD,
                                  APPLE_DART_T8110_TLB_BUSY, poll_attempts,
                                  poll_reads_out);
        if (rc != APPLE_DART_OK)
            return rc;
        rc = dart_io_write32(io, APPLE_DART_T8110_REG_TLB_CMD, cmd);
        if (rc != APPLE_DART_OK)
            return rc;
        return dart_poll_mask_clear(io, APPLE_DART_T8110_REG_TLB_CMD,
                                    APPLE_DART_T8110_TLB_BUSY, poll_attempts,
                                    poll_reads_out);
    }

    return APPLE_DART_ERR_UNSUPPORTED;
}

int
apple_dart_v2_clear_fault_and_unlock(const struct apple_dart_hw_info *info,
                                     const struct apple_dart_io *io,
                                     uint32_t sid,
                                     uint32_t aperture_len,
                                     uint32_t poll_attempts,
                                     struct apple_dart_v2_fault_info *out)
{
    uint32_t words;
    uint32_t sid_word;
    uint32_t sid_bit;
    uint32_t i;
    int rc;

    if (out != NULL)
        memset(out, 0, sizeof(*out));

    if (info == NULL || io == NULL || sid >= info->sid_count ||
        poll_attempts == 0u || poll_attempts > APPLE_DART_MAX_POLL_ATTEMPTS)
        return APPLE_DART_ERR_ARGUMENT;

    if (info->gen != APPLE_DART_GEN_T8110)
        return APPLE_DART_ERR_UNSUPPORTED;
    if (!info->has_v2_tlbi)
        return APPLE_DART_OK;

    words = (info->sid_count + 31u) / 32u;
    if (words == 0u || words > APPLE_DART_T8110_MAX_EXCEPTION_WORDS)
        return APPLE_DART_ERR_PARAMS;
    if (aperture_len < APPLE_DART_T8110_REG_EXCEPTION_BASE + words * 4u)
        return APPLE_DART_ERR_RANGE;

    sid_word = sid >> 5;
    sid_bit = UINT32_C(1) << (sid & 31u);

    if (out != NULL)
        out->exception_words = words;

    {
        uint32_t owned_pending = 0u;

        for (i = 0u; i < words; ++i) {
            uint32_t word_val = 0u;
            rc = dart_io_read32(io, APPLE_DART_T8110_REG_EXCEPTION_BASE + i * 4u,
                                &word_val);
            if (rc != APPLE_DART_OK)
                return rc;
            if (out != NULL)
                out->exception_bitmap[i] = word_val;
            /* Reject foreign or out-of-ownership exception bits before any W1C. */
            if (i == sid_word) {
                if ((word_val & ~sid_bit) != 0u)
                    return APPLE_DART_ERR_FAULT;
                owned_pending = word_val & sid_bit;
            } else if (word_val != 0u) {
                return APPLE_DART_ERR_FAULT;
            }
        }

        if (out != NULL && owned_pending != 0u)
            out->sid_fault_observed = true;

        if (owned_pending != 0u) {
            uint32_t sid_base = APPLE_DART_T8110_REG_ERR_SID_BASE +
                                sid * APPLE_DART_T8110_ERR_SID_STRIDE;

            if (out != NULL &&
                aperture_len >= sid_base + APPLE_DART_T8110_ERR_SID_STRIDE) {
                uint32_t lo = 0u, hi = 0u;
                rc = dart_io_read32(
                    io, sid_base + APPLE_DART_T8110_ERR_SID_STATUS_OFF,
                    &out->sid_status);
                if (rc != APPLE_DART_OK)
                    return rc;
                rc = dart_io_read32(
                    io, sid_base + APPLE_DART_T8110_ERR_SID_ADDR_LO_OFF, &lo);
                if (rc != APPLE_DART_OK)
                    return rc;
                rc = dart_io_read32(
                    io, sid_base + APPLE_DART_T8110_ERR_SID_ADDR_HI_OFF, &hi);
                if (rc != APPLE_DART_OK)
                    return rc;
                out->sid_fault_addr = ((uint64_t)hi << 32) | (uint64_t)lo;
            }

            rc = dart_io_write32(
                io, APPLE_DART_T8110_REG_EXCEPTION_BASE + sid_word * 4u,
                sid_bit);
            if (rc != APPLE_DART_OK)
                return rc;
            rc = dart_io_barrier(io);
            if (rc != APPLE_DART_OK)
                return rc;

            for (i = 0u; i < words; ++i) {
                uint32_t pending = 0u;
                rc = dart_io_read32(
                    io, APPLE_DART_T8110_REG_EXCEPTION_BASE + i * 4u, &pending);
                if (rc != APPLE_DART_OK)
                    return rc;
                if (pending != 0u)
                    return APPLE_DART_ERR_FAULT;
            }
            if (out != NULL)
                out->sid_fault_acked = true;
        }
    }

    if (info->has_block_error) {
        uint32_t blk = 0u;
        rc = dart_io_read32(io, APPLE_DART_T8110_REG_BLOCK_ERROR, &blk);
        if (rc != APPLE_DART_OK)
            return rc;
        if (out != NULL)
            out->block_error = blk;
        if ((blk & APPLE_DART_T8110_BLOCK_ERROR_MASK) != 0u)
            return APPLE_DART_ERR_FAULT;
    }

    {
        uint32_t diag = 0u;
        rc = dart_io_read32(io, APPLE_DART_T8110_REG_DIAG_LOCK, &diag);
        if (rc != APPLE_DART_OK)
            return rc;
        if (out != NULL)
            out->diag_lock = diag;
        if ((diag & APPLE_DART_T8110_DIAG_LOCK_ON_ERR) != 0u) {
            rc = dart_io_barrier(io);
            if (rc != APPLE_DART_OK)
                return rc;
            rc = dart_poll_mask_clear(io, APPLE_DART_T8110_REG_TLB_CMD,
                                      APPLE_DART_T8110_TLB_BUSY, poll_attempts,
                                      NULL);
            if (rc != APPLE_DART_OK)
                return rc;
            /* FLUSH_UNLOCK is opcode 4 (0x400) with NO v2 bit 15. */
            rc = dart_io_write32(io, APPLE_DART_T8110_REG_TLB_CMD,
                                 APPLE_DART_T8110_TLB_CMD_FLUSH_UNLOCK);
            if (rc != APPLE_DART_OK)
                return rc;
            rc = dart_poll_mask_clear(io, APPLE_DART_T8110_REG_TLB_CMD,
                                      APPLE_DART_T8110_TLB_BUSY, poll_attempts,
                                      NULL);
            if (rc != APPLE_DART_OK)
                return rc;
            if (out != NULL)
                out->unlock_issued = true;
        }
    }

    return APPLE_DART_OK;
}

bool
apple_dart_client_write_is_permitted(const struct apple_dart_hw_info *info,
                                     uint32_t bound_sid,
                                     uint32_t aperture_len,
                                     uint32_t offset,
                                     uint32_t value)
{
    if (info == NULL || bound_sid >= info->sid_count)
        return false;
    if ((offset & 3u) != 0u || offset > aperture_len ||
        aperture_len - offset < 4u)
        return false;

    if (info->gen == APPLE_DART_GEN_T8020 ||
        info->gen == APPLE_DART_GEN_T6000) {
        if (bound_sid >= APPLE_DART_T8020_MAX_SIDS)
            return false;
        if (offset == APPLE_DART_T8020_REG_STREAM_SELECT)
            return value == (UINT32_C(1) << bound_sid);
        if (offset == APPLE_DART_T8020_REG_STREAM_COMMAND)
            return value == APPLE_DART_T8020_CMD_INVALIDATE;
        return false;
    }

    if (info->gen == APPLE_DART_GEN_T8110) {
        if (offset == APPLE_DART_T8110_REG_TLB_CMD) {
            if (value == apple_dart_tlb_flush_sid_cmd(info, bound_sid))
                return true;
            if (info->has_v2_tlbi &&
                value == APPLE_DART_T8110_TLB_CMD_FLUSH_UNLOCK)
                return true;
            return false;
        }
        if (info->has_v2_tlbi) {
            uint32_t exc_off = APPLE_DART_T8110_REG_EXCEPTION_BASE +
                               (bound_sid >> 5) * 4u;
            if (offset == exc_off &&
                value == (UINT32_C(1) << (bound_sid & 31u)))
                return true;
        }
        return false;
    }

    /* Gen3 and unknown/conflicting generations never permit legacy MMIO writes. */
    return false;
}
