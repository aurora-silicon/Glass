/* SPDX-License-Identifier: MIT */
#include "AppleDpSioDartCore.h"

#include <string.h>

#include "AppleAdtCore.h"

/* ==========================================================================
 * Live ADT discovery for /arm-io* / dart-sio + mapper-sio
 * ========================================================================== */

struct dp_sio_dart_adt_walk {
    const char            *cur_armio_ptr;
    APPLE_ADT_ARMIO_RANGE  ranges[APPLE_ADT_MAX_ARMIO_RANGES];
    uint32_t               range_count;

    const char            *cur_dart_ptr;
    enum apple_dart_gen    cur_gen;
    uint32_t               cur_bank_count;
    uint64_t               cur_bank_bus[DP_SIO_DART_MAX_BANKS];
    uint64_t               cur_bank_size[DP_SIO_DART_MAX_BANKS];
    uint32_t               cur_sid;
    bool                   cur_has_mapper_sid;
    uint32_t               cur_power_gate_id;
    uint32_t               cur_page_size_hint;

    bool                         found;
    struct dp_sio_dart_adt_info *out;
};

static void
dp_sio_dart_adt_commit(struct dp_sio_dart_adt_walk *w)
{
    uint32_t b;
    uint32_t valid_banks = 0u;
    struct dp_sio_dart_adt_info candidate;

    if (w->cur_dart_ptr == NULL)
        return;

    if (!w->found &&
        w->cur_gen != APPLE_DART_GEN_UNKNOWN &&
        w->cur_gen != APPLE_DART_GEN_CONFLICT &&
        w->cur_bank_count > 0u) {
        /* Only dart,t6000 has a dual-bank dart-sio (reg[0..1]). On dart,t8110
         * (e.g. j700) reg[1] is a shared clock-protection slice, NOT a second
         * DART bank; T8020, T8110, and Gen3 must consume reg[0] only. */
        uint32_t max_banks = (w->cur_gen == APPLE_DART_GEN_T6000)
                                 ? DP_SIO_DART_MAX_BANKS
                                 : 1u;

        memset(&candidate, 0, sizeof(candidate));
        candidate.gen = w->cur_gen;
        candidate.sid = w->cur_sid;
        candidate.has_mapper_sid = w->cur_has_mapper_sid;
        candidate.power_gate_id = w->cur_power_gate_id;
        candidate.page_size_hint = w->cur_page_size_hint;

        for (b = 0u; b < w->cur_bank_count && b < max_banks; ++b) {
            uint64_t pa;
            uint64_t sz = w->cur_bank_size[b];

            if (sz < APPLE_DART_MIN_APERTURE_SIZE)
                continue;
            pa = AppleAdtTranslateArmIoAddr(w->ranges, w->range_count,
                                            w->cur_bank_bus[b], sz);
            if (pa == 0ULL || (pa & UINT64_C(0x3fff)) != 0ULL)
                continue;
            candidate.bank_pa[valid_banks] = pa;
            candidate.bank_size[valid_banks] = sz;
            valid_banks++;
        }

        if (valid_banks > 0u) {
            candidate.bank_count = valid_banks;
            *w->out = candidate;
            w->found = true;
        }
    }

    w->cur_dart_ptr = NULL;
    w->cur_gen = APPLE_DART_GEN_UNKNOWN;
    w->cur_bank_count = 0u;
    memset(w->cur_bank_bus, 0, sizeof(w->cur_bank_bus));
    memset(w->cur_bank_size, 0, sizeof(w->cur_bank_size));
    w->cur_sid = 0u;
    w->cur_has_mapper_sid = false;
    w->cur_power_gate_id = 0u;
    w->cur_page_size_hint = 0u;
}

static int
dp_sio_dart_adt_cb(const char *const *path,
                   const uint32_t *path_len,
                   uint32_t depth,
                   const char *prop_name,
                   const uint8_t *prop_val,
                   uint32_t prop_size,
                   uint32_t prop_raw_size,
                   void *user_ctx)
{
    struct dp_sio_dart_adt_walk *w = (struct dp_sio_dart_adt_walk *)user_ctx;
    (void)prop_raw_size;

    if (depth == 1u) {
        dp_sio_dart_adt_commit(w);
        if (AppleAdtHasPrefix(path[1], path_len[1], "arm-io")) {
            if (path[1] != w->cur_armio_ptr) {
                w->cur_armio_ptr = path[1];
                w->range_count = 0u;
            }
            if (AppleAdtStrEq(prop_name, 32u, "ranges")) {
                w->range_count = AppleAdtParseArmIoRanges(
                    prop_val, prop_size, w->ranges, APPLE_ADT_MAX_ARMIO_RANGES);
            }
        } else {
            w->cur_armio_ptr = NULL;
            w->range_count = 0u;
        }
        return 1;
    }

    if (depth < 2u || !AppleAdtHasPrefix(path[1], path_len[1], "arm-io"))
        return 1;

    if (AppleAdtStrEq(path[2], path_len[2], "dart-sio")) {
        if (path[2] != w->cur_dart_ptr) {
            dp_sio_dart_adt_commit(w);
            w->cur_dart_ptr = path[2];
        }
        if (depth == 2u) {
            if (AppleAdtStrEq(prop_name, 32u, "compatible")) {
                w->cur_gen = apple_dart_classify_compat_list(prop_val, prop_size);
            } else if (AppleAdtStrEq(prop_name, 32u, "reg") && prop_size >= 16u) {
                uint32_t n = prop_size / 16u;
                uint32_t i;

                if (n > DP_SIO_DART_MAX_BANKS)
                    n = DP_SIO_DART_MAX_BANKS;
                w->cur_bank_count = n;
                for (i = 0u; i < n; ++i) {
                    const uint8_t *e = prop_val + (size_t)i * 16u;
                    w->cur_bank_bus[i] = AppleAdtRd64(e + 0u);
                    w->cur_bank_size[i] = AppleAdtRd64(e + 8u);
                }
            } else if (AppleAdtStrEq(prop_name, 32u, "power-gates") && prop_size >= 4u) {
                w->cur_power_gate_id = AppleAdtRd32(prop_val);
            } else if (AppleAdtStrEq(prop_name, 32u, "page-size") && prop_size >= 4u) {
                w->cur_page_size_hint = AppleAdtRd32(prop_val);
            }
        } else if (depth == 3u && AppleAdtStrEq(path[3], path_len[3], "mapper-sio")) {
            if (AppleAdtStrEq(prop_name, 32u, "reg") && prop_size >= 4u) {
                w->cur_sid = AppleAdtRd32(prop_val);
                w->cur_has_mapper_sid = true;
            }
        }
    } else if (w->cur_dart_ptr != NULL) {
        dp_sio_dart_adt_commit(w);
    }

    return 1;
}

bool
dp_sio_dart_discover_from_adt(const uint8_t *adt_buf,
                              uint32_t adt_size,
                              struct dp_sio_dart_adt_info *out)
{
    struct dp_sio_dart_adt_walk w;

    if (adt_buf == NULL || adt_size < 8u || out == NULL)
        return false;

    memset(out, 0, sizeof(*out));
    memset(&w, 0, sizeof(w));
    w.out = out;

    if (!AppleAdtWalkProps(adt_buf, adt_size, dp_sio_dart_adt_cb, &w))
        return false;
    dp_sio_dart_adt_commit(&w);
    return w.found;
}

/* ==========================================================================
 * Multi-generation SIO DART runtime (built on common/dart)
 * ========================================================================== */

static int
dp_sio_dart_barrier_all(const struct dp_sio_dart *dart)
{
    uint32_t b;

    for (b = 0u; b < dart->bank_count; ++b) {
        if (dart->ops.bank_io[b].barrier != NULL) {
            int rc = dart->ops.bank_io[b].barrier(dart->ops.bank_io[b].ctx);
            if (rc != 0)
                return APPLE_DART_ERR_IO;
        }
    }
    return APPLE_DART_OK;
}

static void *
dp_sio_dart_find_pt_va(const struct dp_sio_dart *dart, uint64_t pa)
{
    uint32_t i;

    for (i = 0u; i < dart->pt_pool_used; ++i) {
        if (dart->pt_pool[i].pa == pa)
            return dart->pt_pool[i].va;
    }
    return NULL;
}

static int
dp_sio_dart_ensure_child_table(struct dp_sio_dart *dart,
                               uint64_t *parent_entry,
                               uint64_t **child_va_out)
{
    uint64_t cur = *parent_entry;
    uint64_t child_pa = 0u;
    uint64_t pte = 0u;
    struct dp_sio_dart_page *slot;
    int rc;

    if ((cur & APPLE_DART_PTE_VALID) != 0u) {
        void *va;

        rc = apple_dart_decode_pte(&dart->hw, cur, &child_pa);
        if (rc != APPLE_DART_OK)
            return rc;
        va = dp_sio_dart_find_pt_va(dart, child_pa);
        if (va == NULL)
            return APPLE_DART_ERR_INVALID;
        *child_va_out = (uint64_t *)va;
        return APPLE_DART_OK;
    }

    if (dart->pt_pool_used >= DP_SIO_DART_MAX_PT_PAGES)
        return APPLE_DART_ERR_RANGE;

    slot = &dart->pt_pool[dart->pt_pool_used];
    memset(slot, 0, sizeof(*slot));
    if (!dart->ops.alloc_page(dart->ops.ctx, dart->hw.page_size,
                              dart->hw.pa_width, slot)) {
        memset(slot, 0, sizeof(*slot));
        return APPLE_DART_ERR_IO;
    }
    if (slot->va == NULL) {
        dart->ops.free_page(dart->ops.ctx, slot);
        memset(slot, 0, sizeof(*slot));
        return APPLE_DART_ERR_IO;
    }
    memset(slot->va, 0, dart->hw.page_size);

    rc = apple_dart_encode_table_pte(&dart->hw, slot->pa, false, &pte);
    if (rc != APPLE_DART_OK) {
        dart->ops.free_page(dart->ops.ctx, slot);
        memset(slot, 0, sizeof(*slot));
        return rc;
    }

    dart->pt_pool_used++;
    (void)dp_sio_dart_barrier_all(dart);
    *parent_entry = pte;
    (void)dp_sio_dart_barrier_all(dart);
    *child_va_out = (uint64_t *)slot->va;
    return APPLE_DART_OK;
}

int
dp_sio_dart_init(struct dp_sio_dart *dart,
                 const struct dp_sio_dart_ops *ops,
                 enum apple_dart_gen compat_gen,
                 uint32_t sid)
{
    struct apple_dart_hw_info hw0;
    uint32_t b;
    int rc;

    if (dart == NULL || ops == NULL ||
        ops->alloc_page == NULL || ops->free_page == NULL ||
        ops->bank_count == 0u || ops->bank_count > DP_SIO_DART_MAX_BANKS) {
        return APPLE_DART_ERR_ARGUMENT;
    }

    memset(dart, 0, sizeof(*dart));

    /* Fail closed on Gen3 / unknown / conflicting compatibles before any MMIO. */
    if (compat_gen != APPLE_DART_GEN_T8020 &&
        compat_gen != APPLE_DART_GEN_T6000 &&
        compat_gen != APPLE_DART_GEN_T8110) {
        return APPLE_DART_ERR_UNSUPPORTED;
    }

    rc = apple_dart_probe_hw(&ops->bank_io[0], compat_gen,
                             ops->bank_aperture[0], &hw0);
    if (rc != APPLE_DART_OK)
        return rc;

    for (b = 1u; b < ops->bank_count; ++b) {
        struct apple_dart_hw_info hw_b;

        rc = apple_dart_probe_hw(&ops->bank_io[b], compat_gen,
                                 ops->bank_aperture[b], &hw_b);
        if (rc != APPLE_DART_OK)
            return rc;
        if (hw_b.gen != hw0.gen ||
            hw_b.page_shift != hw0.page_shift ||
            hw_b.pa_width != hw0.pa_width ||
            hw_b.va_width != hw0.va_width ||
            hw_b.sid_count != hw0.sid_count ||
            hw_b.four_level != hw0.four_level ||
            hw_b.has_v2_tlbi != hw0.has_v2_tlbi) {
            return APPLE_DART_ERR_PARAMS;
        }
    }

    if (sid >= hw0.sid_count)
        return APPLE_DART_ERR_RANGE;

    for (b = 0u; b < ops->bank_count; ++b) {
        bool locked = true;

        rc = apple_dart_is_locked(&hw0, &ops->bank_io[b], &locked);
        if (rc != APPLE_DART_OK)
            return rc;
        if (locked)
            return APPLE_DART_ERR_PROTECTED;
    }

    dart->hw = hw0;
    dart->ops = *ops;
    dart->bank_count = ops->bank_count;
    dart->sid = sid;
    dart->initialized = true;
    dart->installed = false;
    return APPLE_DART_OK;
}

int
dp_sio_dart_map_range(struct dp_sio_dart *dart,
                      uint64_t iova,
                      uint64_t pa,
                      uint64_t size)
{
    uint64_t page_size;
    uint64_t page_mask;
    uint64_t aligned_size;
    uint64_t off;
    uint64_t dummy_pte = 0u;
    struct apple_dart_iova_walk check_walk;
    bool new_root[DP_SIO_DART_MAX_ROOTS];
    uint32_t t;
    int rc;

    if (dart == NULL || !dart->initialized || size == 0ULL)
        return APPLE_DART_ERR_ARGUMENT;

    page_size = (uint64_t)dart->hw.page_size;
    page_mask = page_size - UINT64_C(1);

    if ((iova & page_mask) != 0ULL || (pa & page_mask) != 0ULL)
        return APPLE_DART_ERR_ALIGN;
    if (size > UINT64_MAX - page_mask)
        return APPLE_DART_ERR_RANGE;
    aligned_size = (size + page_mask) & ~page_mask;
    if (iova > UINT64_MAX - aligned_size || pa > UINT64_MAX - aligned_size)
        return APPLE_DART_ERR_RANGE;

    /* Pre-validate first and last page before allocating any page tables. */
    rc = apple_dart_iova_indices(&dart->hw, iova, &check_walk);
    if (rc != APPLE_DART_OK)
        return rc;
    rc = apple_dart_iova_indices(&dart->hw, iova + aligned_size - page_size, &check_walk);
    if (rc != APPLE_DART_OK)
        return rc;
    rc = apple_dart_encode_leaf_pte(&dart->hw, pa, 0u, &dummy_pte);
    if (rc != APPLE_DART_OK)
        return rc;
    rc = apple_dart_encode_leaf_pte(&dart->hw, pa + aligned_size - page_size, 0u, &dummy_pte);
    if (rc != APPLE_DART_OK)
        return rc;

    memset(new_root, 0, sizeof(new_root));

    for (off = 0ULL; off < aligned_size; off += page_size) {
        struct apple_dart_iova_walk walk;
        uint64_t cur_iova = iova + off;
        uint64_t cur_pa = pa + off;
        uint64_t *root_tbl;
        uint64_t *l1_tbl;
        uint64_t *l2_tbl;
        uint64_t leaf_pte = 0u;

        rc = apple_dart_iova_indices(&dart->hw, cur_iova, &walk);
        if (rc != APPLE_DART_OK)
            return rc;
        if (walk.ttbr_idx >= DP_SIO_DART_MAX_ROOTS)
            return APPLE_DART_ERR_RANGE;

        if (dart->roots[walk.ttbr_idx].va == NULL) {
            struct dp_sio_dart_page *root = &dart->roots[walk.ttbr_idx];
            uint32_t dummy_ttbr = 0u;

            memset(root, 0, sizeof(*root));
            if (!dart->ops.alloc_page(dart->ops.ctx, dart->hw.page_size,
                                      dart->hw.pa_width, root) ||
                root->va == NULL) {
                dart->ops.free_page(dart->ops.ctx, root);
                memset(root, 0, sizeof(*root));
                return APPLE_DART_ERR_IO;
            }
            rc = apple_dart_encode_ttbr(&dart->hw, root->pa, &dummy_ttbr);
            if (rc != APPLE_DART_OK) {
                dart->ops.free_page(dart->ops.ctx, root);
                memset(root, 0, sizeof(*root));
                return rc;
            }
            memset(root->va, 0, dart->hw.page_size);
            new_root[walk.ttbr_idx] = true;
        }

        root_tbl = (uint64_t *)dart->roots[walk.ttbr_idx].va;
        if (walk.table_levels == 3u) {
            rc = dp_sio_dart_ensure_child_table(dart, &root_tbl[walk.l0_idx], &l1_tbl);
            if (rc != APPLE_DART_OK)
                return rc;
            rc = dp_sio_dart_ensure_child_table(dart, &l1_tbl[walk.l1_idx], &l2_tbl);
            if (rc != APPLE_DART_OK)
                return rc;
        } else {
            rc = dp_sio_dart_ensure_child_table(dart, &root_tbl[walk.l1_idx], &l2_tbl);
            if (rc != APPLE_DART_OK)
                return rc;
        }

        rc = apple_dart_encode_leaf_pte(&dart->hw, cur_pa, 0u, &leaf_pte);
        if (rc != APPLE_DART_OK)
            return rc;
        l2_tbl[walk.l2_idx] = leaf_pte;
    }

    rc = dp_sio_dart_barrier_all(dart);
    if (rc != APPLE_DART_OK)
        return rc;

    /* If already installed and a new TTBR slot (e.g. T8020/T6000 TTBR[1..3])
     * was lazily populated, program that TTBR register across all banks. */
    if (dart->installed) {
        for (t = 0u; t < dart->hw.ttbr_count && t < DP_SIO_DART_MAX_ROOTS; ++t) {
            uint32_t ttbr = 0u;
            uint32_t ttbr_off;
            uint32_t b;

            if (!new_root[t])
                continue;
            rc = apple_dart_encode_ttbr(&dart->hw, dart->roots[t].pa, &ttbr);
            if (rc != APPLE_DART_OK)
                return rc;
            ttbr_off = apple_dart_ttbr_offset(dart->hw.gen, dart->sid, t);
            for (b = 0u; b < dart->bank_count; ++b) {
                if (dart->ops.bank_io[b].write32(dart->ops.bank_io[b].ctx,
                                                 ttbr_off, ttbr) != 0) {
                    return APPLE_DART_ERR_IO;
                }
            }
        }
        rc = dp_sio_dart_barrier_all(dart);
        if (rc != APPLE_DART_OK)
            return rc;
    }

    return APPLE_DART_OK;
}

int
dp_sio_dart_flush(struct dp_sio_dart *dart)
{
    uint32_t b;

    if (dart == NULL || !dart->initialized)
        return APPLE_DART_ERR_ARGUMENT;

    for (b = 0u; b < dart->bank_count; ++b) {
        int rc = apple_dart_tlb_flush_sid(&dart->hw, &dart->ops.bank_io[b],
                                          dart->sid, DP_SIO_DART_POLL_LIMIT, NULL);
        if (rc != APPLE_DART_OK)
            return rc;
    }
    return APPLE_DART_OK;
}

static int
dp_sio_dart_disarm_bank(struct dp_sio_dart *dart, uint32_t b)
{
    const struct apple_dart_io *io = &dart->ops.bank_io[b];
    uint32_t t;
    int first_err = APPLE_DART_OK;
    int rc;

    rc = apple_dart_stream_disable(&dart->hw, io, dart->sid);
    if (rc != APPLE_DART_OK && first_err == APPLE_DART_OK)
        first_err = rc;

    if (io->write32(io->ctx, apple_dart_tcr_offset(dart->hw.gen, dart->sid), 0u) != 0 &&
        first_err == APPLE_DART_OK) {
        first_err = APPLE_DART_ERR_IO;
    }
    for (t = 0u; t < dart->hw.ttbr_count && t < DP_SIO_DART_MAX_ROOTS; ++t) {
        uint32_t off = apple_dart_ttbr_offset(dart->hw.gen, dart->sid, t);
        if (io->write32(io->ctx, off, 0u) != 0 && first_err == APPLE_DART_OK)
            first_err = APPLE_DART_ERR_IO;
    }
    rc = apple_dart_tlb_flush_sid(&dart->hw, io, dart->sid,
                                  DP_SIO_DART_POLL_LIMIT, NULL);
    if (rc != APPLE_DART_OK && first_err == APPLE_DART_OK)
        first_err = rc;

    dart->armed_banks_mask &= ~(UINT32_C(1) << b);
    return first_err;
}

int
dp_sio_dart_install(struct dp_sio_dart *dart)
{
    uint32_t ttbr_vals[DP_SIO_DART_MAX_ROOTS];
    uint32_t tcr_val;
    uint32_t t, b;
    int rc;

    if (dart == NULL || !dart->initialized)
        return APPLE_DART_ERR_ARGUMENT;

    for (b = 0u; b < dart->bank_count; ++b) {
        bool locked = true;

        rc = apple_dart_is_locked(&dart->hw, &dart->ops.bank_io[b], &locked);
        if (rc != APPLE_DART_OK)
            return rc;
        if (locked)
            return APPLE_DART_ERR_PROTECTED;
    }

    memset(ttbr_vals, 0, sizeof(ttbr_vals));
    for (t = 0u; t < dart->hw.ttbr_count && t < DP_SIO_DART_MAX_ROOTS; ++t) {
        if (dart->roots[t].va != NULL) {
            rc = apple_dart_encode_ttbr(&dart->hw, dart->roots[t].pa, &ttbr_vals[t]);
            if (rc != APPLE_DART_OK)
                return rc;
        }
    }

    tcr_val = apple_dart_tcr_translate_bits(&dart->hw);
    if (tcr_val == 0u)
        return APPLE_DART_ERR_UNSUPPORTED;

    rc = dp_sio_dart_barrier_all(dart);
    if (rc != APPLE_DART_OK)
        return rc;

    for (b = 0u; b < dart->bank_count; ++b) {
        const struct apple_dart_io *io = &dart->ops.bank_io[b];

        /* Mark bank touched before its first write so any mid-install error
         * rolls back every bank that may have live TTBR/TCR/stream state. */
        dart->armed_banks_mask |= (UINT32_C(1) << b);

        for (t = 0u; t < dart->hw.ttbr_count && t < DP_SIO_DART_MAX_ROOTS; ++t) {
            uint32_t off = apple_dart_ttbr_offset(dart->hw.gen, dart->sid, t);
            if (io->write32(io->ctx, off, ttbr_vals[t]) != 0) {
                rc = APPLE_DART_ERR_IO;
                goto rollback;
            }
        }
        if (io->write32(io->ctx, apple_dart_tcr_offset(dart->hw.gen, dart->sid),
                        tcr_val) != 0) {
            rc = APPLE_DART_ERR_IO;
            goto rollback;
        }
        rc = apple_dart_stream_enable(&dart->hw, io, dart->sid);
        if (rc != APPLE_DART_OK)
            goto rollback;
    }

    rc = dp_sio_dart_flush(dart);
    if (rc != APPLE_DART_OK)
        goto rollback;

    dart->installed = true;
    return APPLE_DART_OK;

rollback:
    for (b = 0u; b < dart->bank_count; ++b) {
        if ((dart->armed_banks_mask & (UINT32_C(1) << b)) != 0u)
            (void)dp_sio_dart_disarm_bank(dart, b);
    }
    dart->installed = false;
    return rc;
}

int
dp_sio_dart_uninstall(struct dp_sio_dart *dart)
{
    uint32_t b;
    int first_err = APPLE_DART_OK;

    if (dart == NULL || !dart->initialized ||
        (!dart->installed && dart->armed_banks_mask == 0u)) {
        return APPLE_DART_OK;
    }

    for (b = 0u; b < dart->bank_count; ++b) {
        if (dart->installed || (dart->armed_banks_mask & (UINT32_C(1) << b)) != 0u) {
            int rc = dp_sio_dart_disarm_bank(dart, b);
            if (rc != APPLE_DART_OK && first_err == APPLE_DART_OK)
                first_err = rc;
        }
    }

    dart->installed = false;
    dart->armed_banks_mask = 0u;
    return first_err;
}

uint32_t
dp_sio_dart_read_error(const struct dp_sio_dart *dart)
{
    uint32_t err_off;
    uint32_t b;

    if (dart == NULL || !dart->initialized)
        return 0u;

    err_off = apple_dart_error_offset(dart->hw.gen);
    if (err_off == 0u)
        return 0u;

    for (b = 0u; b < dart->bank_count; ++b) {
        uint32_t val = 0u;

        if (dart->ops.bank_io[b].read32 != NULL &&
            dart->ops.bank_io[b].read32(dart->ops.bank_io[b].ctx, err_off, &val) == 0 &&
            val != 0u) {
            return val;
        }
    }
    return 0u;
}

void
dp_sio_dart_mark_hw_reset(struct dp_sio_dart *dart)
{
    if (dart != NULL) {
        dart->installed = false;
        dart->armed_banks_mask = 0u;
    }
}

void
dp_sio_dart_destroy(struct dp_sio_dart *dart)
{
    uint32_t i;

    if (dart == NULL)
        return;

    if (dart->initialized && (dart->installed || dart->armed_banks_mask != 0u))
        (void)dp_sio_dart_uninstall(dart);

    if (dart->ops.free_page != NULL) {
        for (i = 0u; i < dart->pt_pool_used && i < DP_SIO_DART_MAX_PT_PAGES; ++i)
            dart->ops.free_page(dart->ops.ctx, &dart->pt_pool[i]);
        for (i = 0u; i < DP_SIO_DART_MAX_ROOTS; ++i) {
            if (dart->roots[i].va != NULL || dart->roots[i].handle != NULL)
                dart->ops.free_page(dart->ops.ctx, &dart->roots[i]);
        }
    }

    memset(dart, 0, sizeof(*dart));
}
