/* SPDX-License-Identifier: MIT */
/*
 * Shared boot/runtime helpers for AppleAgxWddm's 5 GPU backends:
 *   Cluster B: Dekker/Peterson handoff lock + TTBAT publish/replace/redirect.
 *   Cluster C: Clock admission, thermal P-state/power cap, PMGR transition.
 *   Cluster E: Chunked UAT contiguous/list page mapping & VA reservation.
 */

#include "agxw_boot_common.h"

#define AGXW_COMMON_PAGE UINT64_C(0x4000)
#define AGXW_COMMON_TTB_VALID UINT64_C(1)
#define AGXW_COMMON_PMGR_TARGET_MASK 0xfu
#define AGXW_COMMON_PMGR_ACTUAL_SHIFT 4u
#define AGXW_COMMON_PMGR_ACTUAL_MASK 0xfu

/* ---- Cluster B: Dekker / Peterson Handoff Lock ----------------------------- */

static void handoff_write_lock(uint8_t *h, uint32_t off, uint8_t width, uint32_t val)
{
    if (width == 4u)
        agxw_vol_st32(h, off, val);
    else
        agxw_vol_st8(h, off, (uint8_t)val);
}

static uint32_t handoff_read_lock(const uint8_t *h, uint32_t off, uint8_t width)
{
    return (width == 4u) ? agxw_vol_ld32(h, off) : (uint32_t)agxw_vol_ld8(h, off);
}

static uint32_t common_wait_elapsed_us(const struct agxw_g17_boot *b, uint64_t start)
{
    uint64_t now = agxw_boot_ticks(b), us;
    if (now <= start || b->ticks_per_us == 0u)
        return 0u;
    us = (now - start) / b->ticks_per_us;
    return us > UINT32_MAX ? UINT32_MAX : (uint32_t)us;
}

static void common_wait_record(struct agxw_g17_boot *b, uint32_t cls, uint32_t us, uint32_t end)
{
    struct agxw_g17_waits_record *r = &b->waits;
    uint32_t polls = b->wait_polls + (end == AGXW_G17_WAIT_END_CONDITION ? 1u : 0u);

    if (r->magic == 0u) {
        r->magic = AGXW_G17_WAITS_MAGIC;
        r->version = AGXW_G17_WAITS_VERSION;
        r->bytes = (uint32_t)sizeof(*r);
        r->slots = AGXW_G17_WAIT_SLOTS;
    }
    if (cls < AGXW_G17_WAIT_SLOTS) {
        r->last_us[cls] = us;
        r->last_polls[cls] = polls;
        r->last_end[cls] = end;
        if (polls > r->max_polls[cls])
            r->max_polls[cls] = polls;
    }
    b->wait_polls = 0u;
}

static void common_wait_done(struct agxw_g17_boot *b, uint32_t cls, uint64_t start)
{
    struct agxw_g17_wait_record *w = &b->trace.waits;
    uint32_t us = common_wait_elapsed_us(b, start);
    common_wait_record(b, cls, us, AGXW_G17_WAIT_END_CONDITION);
    if (us > w->max_us[cls])
        w->max_us[cls] = us;
    if (w->waits[cls] != UINT32_MAX)
        w->waits[cls]++;
}

static uint64_t common_wait_timeout(struct agxw_g17_boot *b, uint32_t cls, uint64_t start,
                                    int why, uint64_t detail)
{
    struct agxw_g17_wait_record *w = &b->trace.waits;
    w->timeout_us[cls] = common_wait_elapsed_us(b, start);
    common_wait_record(b, cls, w->timeout_us[cls],
                       why == 2 ? AGXW_G17_WAIT_END_BACKSTOP : AGXW_G17_WAIT_END_DEADLINE);
    if (w->timeouts[cls] != UINT32_MAX)
        w->timeouts[cls]++;
    if (why == 2) {
        if (w->backstops[cls] != UINT32_MAX)
            w->backstops[cls]++;
        return AGXW_G17_WAIT_BACKSTOP(cls, detail);
    }
    return detail;
}

int agxw_boot_handoff_lock(struct agxw_g17_boot *b, const struct agxw_handoff_lock_desc *desc)
{
    uint8_t *h;
    uint64_t start = 0u;
    uint64_t iters = 0u;

    if (b == NULL || desc == NULL)
        return AGXW_G17_BOOT_ERR_STATE;
    h = (uint8_t *)b->config.regions[AGXW_G17_REGION_HANDOFF].cpu;
    if (h == NULL)
        return AGXW_G17_BOOT_ERR_STATE;

    if (desc->mode == AGXW_HANDOFF_DEKKER) {
        /* Dekker lock (AGX3): pure spin with counter read only on contention. */
        int why;
        handoff_write_lock(h, desc->lock_ap_off, desc->lock_width, 1u);
        agxw_boot_barrier(b);
        while (handoff_read_lock(h, desc->lock_fw_off, desc->lock_width) != 0u) {
            if (iters == 0u)
                start = agxw_boot_ticks(b);
            if (agxw_vol_ld32(h, desc->turn_off) != 0u) {
                handoff_write_lock(h, desc->lock_ap_off, desc->lock_width, 0u);
                while (agxw_vol_ld32(h, desc->turn_off) != 0u) {
                    if (desc->record_waits)
                        b->wait_polls++;
                    iters++;
                    if ((why = agxw_boot_timed_out(b, start, desc->wait_us, iters,
                                                   desc->max_iters)) != 0) {
                        if (desc->record_waits) {
                            return agxw_boot_fail_trace(
                                b, desc->timeout_status,
                                common_wait_timeout(b, AGXW_G17_WAIT_HANDOFF, start, why, 0x10CCu));
                        }
                        return desc->timeout_status;
                    }
                }
                handoff_write_lock(h, desc->lock_ap_off, desc->lock_width, 1u);
                agxw_boot_barrier(b);
            }
            if (desc->record_waits)
                b->wait_polls++;
            iters++;
            if ((why = agxw_boot_timed_out(b, start, desc->wait_us, iters, desc->max_iters)) != 0) {
                handoff_write_lock(h, desc->lock_ap_off, desc->lock_width, 0u);
                if (desc->record_waits) {
                    return agxw_boot_fail_trace(
                        b, desc->timeout_status,
                        common_wait_timeout(b, AGXW_G17_WAIT_HANDOFF, start, why, 0x10CDu));
                }
                return desc->timeout_status;
            }
        }
        if (iters != 0u && desc->record_waits)
            common_wait_done(b, AGXW_G17_WAIT_HANDOFF, start);
        else if (b->trace.waits.waits[AGXW_G17_WAIT_HANDOFF] != UINT32_MAX)
            b->trace.waits.waits[AGXW_G17_WAIT_HANDOFF]++;
        agxw_boot_barrier(b);
        return 0;
    }

    /* Peterson lock (G14 / G15 / G18). */
    handoff_write_lock(h, desc->lock_ap_off, desc->lock_width, 1u);
    if (desc->clean_poc_len != 0u)
        agxw_boot_clean_poc(b, h + desc->lock_ap_off, desc->clean_poc_len);
    agxw_boot_barrier(b);
    agxw_vol_st32(h, desc->turn_off, 1u);
    if (desc->clean_poc_len != 0u)
        agxw_boot_clean_poc(b, h + desc->lock_ap_off, desc->clean_poc_len);
    agxw_boot_barrier(b);

    start = agxw_boot_ticks(b);
    while (handoff_read_lock(h, desc->lock_fw_off, desc->lock_width) != 0u &&
           agxw_vol_ld32(h, desc->turn_off) == 1u) {
        if (agxw_boot_timed_out(b, start, desc->wait_us, iters++, desc->max_iters) != 0) {
            handoff_write_lock(h, desc->lock_ap_off, desc->lock_width, 0u);
            if (desc->clean_poc_len != 0u)
                agxw_boot_clean_poc(b, h + desc->lock_ap_off, desc->clean_poc_len);
            agxw_boot_barrier(b);
            return desc->timeout_status;
        }
        if (desc->stall_on_spin)
            agxw_boot_stall_us(b, 1u);
    }
    return 0;
}

void agxw_boot_handoff_unlock(struct agxw_g17_boot *b, const struct agxw_handoff_lock_desc *desc)
{
    uint8_t *h;

    if (b == NULL || desc == NULL)
        return;
    h = (uint8_t *)b->config.regions[AGXW_G17_REGION_HANDOFF].cpu;
    if (h == NULL)
        return;

    if (desc->mode == AGXW_HANDOFF_DEKKER) {
        agxw_vol_st32(h, desc->turn_off, 1u);
        agxw_boot_barrier(b);
        handoff_write_lock(h, desc->lock_ap_off, desc->lock_width, 0u);
        return;
    }

    agxw_boot_barrier(b);
    handoff_write_lock(h, desc->lock_ap_off, desc->lock_width, 0u);
    if (desc->clean_poc_len != 0u)
        agxw_boot_clean_poc(b, h + desc->lock_ap_off, desc->clean_poc_len);
    agxw_boot_barrier(b);
}

/* ---- Cluster B: TTBAT Context Publish / Replace / Redirect ----------------- */

static int ttbat_usable(const struct agxw_g17_boot *b, const struct agxw_ttbat_policy *p)
{
    if (b == NULL || !b->running || b->faulted)
        return 0;
    if (p->check_crashed && (b->roles[0].crashed || b->roles[1].crashed))
        return 0;
    if (!p->check_crashed && !p->allow_powered_off_live && b->powered_off)
        return 0;
    if (p->check_soc_held && b->soc_held)
        return 0;
    return 1;
}

static int ttbat_valid_args(const struct agxw_ttbat_policy *p, uint32_t ctx, uint64_t ttb0,
                            uint64_t ttb1, int allow_zero, int is_publish)
{
    if (ctx < p->min_ctx || ctx > p->max_ctx)
        return 0;
    if (!p->validate_ttbs_strict)
        return 1;
    if (allow_zero && ttb0 == 0u && ttb1 == 0u)
        return 1;
    if (is_publish && p->publish_or_valid) {
        if (((ttb0 | ttb1) & AGXW_COMMON_TTB_VALID) == 0u)
            return 0;
    } else {
        if ((ttb0 & AGXW_COMMON_TTB_VALID) == 0u || (ttb1 & AGXW_COMMON_TTB_VALID) == 0u)
            return 0;
    }
    if ((ttb0 >> 48) != ctx || (ttb1 >> 48) != ctx)
        return 0;
    return 1;
}

static int ttbat_write_slot(struct agxw_g17_boot *b, const struct agxw_ttbat_policy *p,
                            uint32_t ctx, uint64_t ttb0, uint64_t ttb1,
                            int require_empty, int use_lock, int tlbi_all_only)
{
    uint8_t *ttbs = (uint8_t *)b->config.regions[AGXW_G17_REGION_TTBS].cpu;
    size_t off = (size_t)ctx * 16u;
    int st;

    if (ttbs == NULL)
        return AGXW_G17_BOOT_ERR_STATE;
    if (p->check_job_contexts && ttb0 == 0u && ttb1 == 0u &&
        ctx < 64u && (b->job_contexts & (UINT64_C(1) << ctx)) != 0u)
        return AGXW_G17_BOOT_ERR_BUSY;

    if (use_lock && p->use_handoff_lock) {
        st = agxw_boot_handoff_lock(b, &p->lock);
        if (st != 0)
            return st;
    }
    if (require_empty &&
        (agxw_vol_ld64(ttbs, off) != 0u || agxw_vol_ld64(ttbs, off + 8u) != 0u)) {
        if (use_lock && p->use_handoff_lock)
            agxw_boot_handoff_unlock(b, &p->lock);
        return AGXW_G17_BOOT_ERR_BUSY;
    }

    agxw_vol_st64(ttbs, off, ttb0);
    if (p->barrier_between_ttbs)
        agxw_boot_barrier(b);
    agxw_vol_st64(ttbs, off + 8u, ttb1);
    if (p->clean_before_barrier) {
        if (p->clean_poc_ttbs)
            agxw_boot_clean_poc(b, ttbs + off, 16u);
        agxw_boot_barrier(b);
    } else {
        agxw_boot_barrier(b);
        if (p->clean_poc_ttbs)
            agxw_boot_clean_poc(b, ttbs + off, 16u);
    }
    if (use_lock && p->use_handoff_lock)
        agxw_boot_handoff_unlock(b, &p->lock);

    if (tlbi_all_only)
        agxw_boot_tlbi_all(b);
    else
        agxw_boot_tlbi_asid(b, ctx);
    return 0;
}

int agxw_boot_publish_context_common(struct agxw_g17_boot *b,
                                     const struct agxw_ttbat_policy *policy,
                                     uint32_t ctx, uint64_t ttb0, uint64_t ttb1)
{
    if (b == NULL || policy == NULL)
        return policy && policy->null_is_state ? AGXW_G17_BOOT_ERR_STATE : AGXW_G17_BOOT_ERR_ARGUMENT;
    if (!ttbat_usable(b, policy))
        return policy->publish_or_valid ? AGXW_G17_BOOT_ERR_ARGUMENT : AGXW_G17_BOOT_ERR_STATE;
    if (!ttbat_valid_args(policy, ctx, ttb0, ttb1, 0, 1))
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    return ttbat_write_slot(b, policy, ctx, ttb0, ttb1, 1, 1, 0);
}

int agxw_boot_replace_context_common(struct agxw_g17_boot *b,
                                     const struct agxw_ttbat_policy *policy,
                                     uint32_t ctx, uint64_t ttb0, uint64_t ttb1)
{
    if (b == NULL || policy == NULL)
        return policy && policy->null_is_state ? AGXW_G17_BOOT_ERR_STATE : AGXW_G17_BOOT_ERR_ARGUMENT;
    if (!ttbat_usable(b, policy))
        return policy->publish_or_valid ? AGXW_G17_BOOT_ERR_ARGUMENT : AGXW_G17_BOOT_ERR_STATE;
    if (!ttbat_valid_args(policy, ctx, ttb0, ttb1, 1, 0))
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    return ttbat_write_slot(b, policy, ctx, ttb0, ttb1, 0, 1, 0);
}

int agxw_boot_redirect_context_common(struct agxw_g17_boot *b,
                                      const struct agxw_ttbat_policy *policy,
                                      uint32_t ctx, uint64_t ttb0, uint64_t ttb1)
{
    int live;

    if (b == NULL || policy == NULL)
        return policy && policy->null_is_state ? AGXW_G17_BOOT_ERR_STATE : AGXW_G17_BOOT_ERR_ARGUMENT;
    if (ctx < policy->min_ctx || ctx > policy->max_ctx)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    live = ttbat_usable(b, policy);
    if (live && policy->redirect_needs_stop)
        return agxw_boot_replace_context_common(b, policy, ctx, ttb0, ttb1);
    if (!ttbat_valid_args(policy, ctx, ttb0, ttb1, 1, 0))
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    if (!live && policy->redirect_needs_stop) {
        if (policy->check_job_contexts && ttb0 == 0u && ttb1 == 0u &&
            ctx < 64u && (b->job_contexts & (UINT64_C(1) << ctx)) != 0u)
            return AGXW_G17_BOOT_ERR_BUSY;
        if (!b->attempted ||
            (policy->require_redirect_ops && (b->ops.barrier == NULL || b->ops.tlbi_all == NULL)) ||
            !(b->faulted || b->trace.retained))
            return AGXW_G17_BOOT_ERR_STATE;
        return ttbat_write_slot(b, policy, ctx, ttb0, ttb1, 0, 0, policy->redirect_tlbi_all);
    }
    if (b->powered_off && !policy->validate_ttbs_strict)
        return AGXW_G17_BOOT_ERR_STATE;
    return ttbat_write_slot(b, policy, ctx, ttb0, ttb1, 0, live, 0);
}

/* ---- Cluster C: Clock Admission -------------------------------------------- */

int agxw_boot_admit_clock(struct agxw_g17_boot *b, enum agxw_clock_policy policy)
{
    struct agxw_g17_clock_record *c;
    uint64_t hz, qhz;
    uint64_t measured = 0u, best_error = UINT64_MAX;
    uint32_t best_idx = UINT32_MAX;

    if (b == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    c = &b->clock;
    hz = b->config.counter_hz;
    qhz = b->config.qpc_hz;

    memset(c, 0, sizeof(*c));
    c->magic = AGXW_G17_CLOCK_MAGIC;
    c->version = AGXW_G17_CLOCK_VERSION;
    c->bytes = (uint32_t)sizeof(*c);
    c->counter_hz = hz;
    c->qpc_hz = qhz;
    c->best_window = UINT32_MAX;
    memcpy(c->windows, b->config.counter_windows, sizeof(c->windows));
    b->ticks_per_us = 0u;

    if (policy != AGXW_CLOCK_COUNTER_ONLY && qhz != 0u) {
        for (uint32_t w = 0u; w < AGXW_G17_CLOCK_WINDOWS; w++) {
            const uint64_t ct = c->windows[w].counter_ticks;
            const uint64_t qt = c->windows[w].qpc_ticks;
            uint64_t rate, error;
            if (ct == 0u || qt == 0u || qt > UINT64_MAX / qhz || ct / qt > UINT64_MAX / qhz)
                continue;
            rate = (ct / qt) * qhz + ((ct % qt) * qhz) / qt;
            error = rate > hz ? rate - hz : hz - rate;
            if (error < best_error) {
                best_error = error;
                measured = rate;
                best_idx = w;
            }
        }
    }
    c->measured_hz = measured;
    c->best_window = best_idx;

    if (hz == 0u || (hz % 1000000u) != 0u ||
        hz / 1000000u > AGXW_G17_COUNTER_MAX_TICKS_PER_US) {
        c->check = AGXW_G17_CLOCK_UNSUPPORTED;
        if (policy == AGXW_CLOCK_COUNTER_ONLY)
            return AGXW_G17_BOOT_ERR_ARGUMENT;
        return agxw_boot_fail_trace(
            b, AGXW_G17_BOOT_ERR_ARGUMENT,
            policy == AGXW_CLOCK_QPC_REQUIRED ? (UINT64_C(0xC0F0000000000000) | (hz & 0xffffffffu)) : hz);
    }

    if (policy == AGXW_CLOCK_QPC_REQUIRED ||
        (policy == AGXW_CLOCK_QPC_IF_PRESENT && qhz != 0u)) {
        if (best_idx == UINT32_MAX || measured == 0u) {
            c->check = AGXW_G17_CLOCK_NOT_MEASURED;
            return agxw_boot_fail_trace(
                b, AGXW_G17_BOOT_ERR_ARGUMENT,
                policy == AGXW_CLOCK_QPC_REQUIRED ? (UINT64_C(0xC0F2000000000000) | (hz & 0xffffffffu)) : 0u);
        }
        if (measured < hz / 2u || measured > hz * 2u) {
            c->check = AGXW_G17_CLOCK_MISMATCH;
            return agxw_boot_fail_trace(
                b, AGXW_G17_BOOT_ERR_ARGUMENT,
                policy == AGXW_CLOCK_QPC_REQUIRED
                    ? (UINT64_C(0xC0F1000000000000) | ((hz / 1000000u) << 32) |
                       ((measured / 1000u) & 0xffffffffu))
                    : measured);
        }
    } else {
        c->measured_hz = hz;
        c->best_window = 0u;
    }

    c->ticks_per_us = (uint32_t)(hz / 1000000u);
    c->check = AGXW_G17_CLOCK_OK;
    b->ticks_per_us = c->ticks_per_us;
    return 0;
}

/* ---- Cluster C: Thermal P-State & Power Cap -------------------------------- */

int agxw_boot_apply_pstate_cap(struct agxw_g17_boot *b, const struct agxw_pstate_cap_desc *desc,
                               uint32_t cap_x100, uint32_t power_cap_mw)
{
    uint32_t def_a, def_c, def_pwr;
    uint32_t cap_a, cap_c, pwr_mw;
    uint32_t thermal_cap = 0u;

    if (b == NULL || desc == NULL || !b->running || b->faulted || b->powered_off ||
        desc->base == NULL)
        return AGXW_G17_BOOT_ERR_STATE;

    if (desc->fixed_max_cap) {
        def_a = desc->fallback_cap_a;
        def_c = def_a;
        if (b->default_pstate_cap_a == 0u) {
            b->default_pstate_cap_a = def_a;
            b->default_pstate_cap_c = def_c;
        }
    } else {
        def_a = b->default_pstate_cap_a;
        def_c = b->default_pstate_cap_c;
        if (def_a == 0u) {
            def_a = agxw_vol_ld32(desc->base, desc->off_cap_a);
            def_c = agxw_vol_ld32(desc->base, desc->off_cap_c);
            if (def_a == 0u)
                def_a = desc->fallback_cap_a;
            if (def_c == 0u)
                def_c = def_a;
            b->default_pstate_cap_a = def_a;
            b->default_pstate_cap_c = def_c;
            if (!desc->use_effort_clamping && b->current_pstate_cap == 0u)
                b->current_pstate_cap = def_a;
        }
    }

    def_pwr = desc->def_pwr_io != NULL ? *desc->def_pwr_io : b->default_max_power_mw;
    if (desc->has_power_cap && def_pwr == 0u) {
        def_pwr = agxw_vol_ld32(desc->base, desc->off_max_power);
        if (def_pwr == 0u)
            def_pwr = desc->fallback_max_power_mw;
        if (desc->def_pwr_io != NULL)
            *desc->def_pwr_io = def_pwr;
        if (desc->cur_pwr_io != NULL)
            *desc->cur_pwr_io = def_pwr;
        b->default_max_power_mw = def_pwr;
        if (b->current_max_power_mw == 0u || desc->def_pwr_io != NULL)
            b->current_max_power_mw = def_pwr;
    }

    if (desc->use_effort_clamping) {
        if (cap_x100 == 0u || cap_x100 >= def_a) {
            thermal_cap = 0u;
        } else {
            thermal_cap = ((cap_x100 + 50u) / 100u) * 100u;
            if (thermal_cap < 100u)
                thermal_cap = 100u;
            if (thermal_cap > def_a)
                thermal_cap = def_a;
        }
        if (desc->thermal_cap_io != NULL)
            *desc->thermal_cap_io = thermal_cap;

        if (desc->effort_zero_uses_cap && b->current_effort == 0u)
            cap_a = (thermal_cap != 0u) ? thermal_cap : def_a;
        else if (desc->effort_fn != NULL)
            cap_a = desc->effort_fn(b->current_effort, def_a, thermal_cap);
        else
            cap_a = (thermal_cap != 0u) ? thermal_cap : def_a;
        cap_c = cap_a;
    } else {
        if (cap_x100 == 0u || cap_x100 >= def_a) {
            cap_a = def_a;
            cap_c = def_c;
        } else {
            cap_a = ((cap_x100 + 50u) / 100u) * 100u;
            if (cap_a < 100u)
                cap_a = 100u;
            if (cap_a > def_a)
                cap_a = def_a;
            cap_c = cap_a < def_c ? cap_a : def_c;
        }
    }

    if (!desc->has_power_cap || def_pwr == 0u || power_cap_mw == 0u || power_cap_mw >= def_pwr)
        pwr_mw = def_pwr;
    else
        pwr_mw = power_cap_mw < 3000u ? 3000u : power_cap_mw;

    {
        uint32_t cur_cap = desc->active_cap_io != NULL ? *desc->active_cap_io : b->current_pstate_cap;
        uint32_t cur_pwr = desc->cur_pwr_io != NULL ? *desc->cur_pwr_io : b->current_max_power_mw;
        if (cap_a == cur_cap && (!desc->has_power_cap || pwr_mw == cur_pwr)) {
            if (desc->use_effort_clamping)
                b->current_pstate_cap = (thermal_cap != 0u) ? thermal_cap : def_a;
            b->current_max_power_mw = pwr_mw;
            return AGXW_G17_BOOT_OK;
        }
    }

    agxw_vol_st32(desc->base, desc->off_cap_a, cap_a);
    agxw_vol_st32(desc->base, desc->off_cap_b, cap_a);
    agxw_vol_st32(desc->base, desc->off_cap_c, cap_c);
    if (desc->has_power_cap && def_pwr != 0u)
        agxw_vol_st32(desc->base, desc->off_max_power, pwr_mw);
    if (desc->mirror_cap_base != NULL)
        agxw_vol_st32(desc->mirror_cap_base, desc->mirror_cap_off, cap_a);
    if (desc->clean_len != 0u)
        agxw_boot_clean_poc(b, desc->base + desc->clean_off, desc->clean_len);
    if (desc->mirror_pwr_base != NULL && desc->has_power_cap && def_pwr != 0u) {
        agxw_vol_st32(desc->mirror_pwr_base, desc->mirror_pwr_off, pwr_mw);
        if (desc->mirror_pwr_clean_len != 0u) {
            agxw_boot_clean_poc(b, desc->mirror_pwr_base + desc->mirror_pwr_clean_off,
                                desc->mirror_pwr_clean_len);
        }
    }
    agxw_boot_barrier(b);

    if (desc->active_cap_io != NULL)
        *desc->active_cap_io = cap_a;
    if (desc->cur_pwr_io != NULL)
        *desc->cur_pwr_io = pwr_mw;
    b->current_pstate_cap = desc->use_effort_clamping ? ((thermal_cap != 0u) ? thermal_cap : def_a)
                                                      : cap_a;
    b->current_max_power_mw = pwr_mw;
    if (desc->update_perf_counters) {
        b->perf.updates++;
        b->perf.last_state = cap_a / 100u;
    }
    return AGXW_G17_BOOT_OK;
}

uint32_t agxw_boot_has_active_fans(int32_t smc_max_fan_rpm, int32_t smc_fan_rpm)
{
    return (smc_max_fan_rpm > 0 || smc_fan_rpm > 0) ? 1u : 0u;
}

void agxw_boot_compute_thermal_caps(const struct agxw_thermal_policy_input *in,
                                    struct agxw_thermal_policy_output *out)
{
    uint32_t lvl;

    if (out == NULL)
        return;
    out->pstate_cap_x100 = 0u;
    out->power_cap_mw = 0u;
    if (in == NULL)
        return;

    lvl = in->thermal_level > 3u ? 3u : in->thermal_level;
    if (lvl == 0u)
        return;

    /* Fanless 10-core M5 MacBook Air (J813/J815): preserve live-verified
     * empirical thermal table. Fanned M5 (J704, T6050_S/C/D) and 6-core
     * T8140 (A18 Pro / J700 Neo) must NOT use this 10-core J813 table; they
     * flow into the proportional per-profile scaling below. */
    if (in->is_m5_regionc_dvfs != 0u && in->active_fans == 0u &&
        in->g17p_regs == 0u && in->board_j704 == 0u && in->m5_graph == 0u) {
        static const uint32_t kJ813PstateCap[4] = { 0u, 1100u, 1000u, 900u };
        static const uint32_t kJ813PowerCapMw[4] = { 0u, 11500u, 9500u, 7800u };
        out->pstate_cap_x100 = kJ813PstateCap[lvl];
        out->power_cap_mw = kJ813PowerCapMw[lvl];
        return;
    }

    /* Proportional curves across all remaining profiles:
     *   - Fanless (T8140 A18 Pro, M1/M2/M3/M4 Air, or failed-fan fallback):
     *     scales smoothly at Warm/Hot/Critical from the profile's own RegionC/
     *     GLOBALS default P-state ceiling and power budget.
     *   - Fanned (J704, T6050_S/C/D, J516C, J514S, G16X, G18G, etc.):
     *     leaves Warm uncapped so fans ramp first, then engages a proportional
     *     Hot/Critical safety-net ceiling when fans saturate. */
    {
        static const uint32_t kFanlessPstatePct[4] = { 100u, 85u, 75u, 60u };
        static const uint32_t kFannedPstatePct[4]  = { 100u, 100u, 85u, 70u };
        static const uint32_t kFanlessPowerPct[4]  = { 100u, 80u, 68u, 55u };
        static const uint32_t kFannedPowerPct[4]   = { 100u, 100u, 80u, 65u };
        uint32_t ps_pct = in->active_fans != 0u ? kFannedPstatePct[lvl] : kFanlessPstatePct[lvl];
        uint32_t pw_pct = in->active_fans != 0u ? kFannedPowerPct[lvl] : kFanlessPowerPct[lvl];
        uint32_t base_ps = in->default_pstate_cap_a;
        uint32_t base_pwr = in->default_max_power_mw;

        if (base_ps == 0u) {
            if (in->g17p_regs != 0u)
                base_ps = 1000u;
            else if (in->board_j704 != 0u || in->m5_graph != 0u)
                base_ps = 1300u;
            else if (in->fallback_pstate_cap_a != 0u)
                base_ps = in->fallback_pstate_cap_a;
            else
                base_ps = 1200u;
        }
        if (base_pwr == 0u && in->g17p_regs != 0u)
            base_pwr = 9550u;

        if (ps_pct < 100u) {
            uint32_t p_cap =
                (uint32_t)((((uint64_t)base_ps * ps_pct) / 100u + 50u) / 100u) * 100u;
            if (p_cap < 200u)
                p_cap = 200u;
            if (p_cap > base_ps)
                p_cap = base_ps;
            out->pstate_cap_x100 = p_cap;
        }
        if (base_pwr != 0u && pw_pct < 100u) {
            uint32_t pwr_cap = (uint32_t)(((uint64_t)base_pwr * pw_pct) / 100u);
            uint32_t min_floor = base_pwr < 4000u ? base_pwr : 4000u;
            if (pwr_cap < min_floor)
                pwr_cap = min_floor;
            out->power_cap_mw = pwr_cap;
        }
    }
}

int64_t agxw_boot_thermal_cool_delay_100ns(int32_t thermal_level, int32_t die_deci_c,
                                           int32_t actual_pstate,
                                           uint32_t thermal_pstate_cap_x100,
                                           uint32_t is_m5_regionc_dvfs,
                                           uint32_t active_fans)
{
    int32_t cap_ps = 0;
    int m5_dvfs_holding;

    if (thermal_pstate_cap_x100 > 0u) {
        uint32_t rounded = (thermal_pstate_cap_x100 + 50u) / 100u;
        cap_ps = (int32_t)(rounded < 1u ? 1u : rounded);
    }
    m5_dvfs_holding = (thermal_level >= 1 && is_m5_regionc_dvfs != 0u &&
                       cap_ps > 0 && actual_pstate > 0 &&
                       actual_pstate <= cap_ps);

    if (m5_dvfs_holding) {
        /* RegionC DVFS is actively holding the commanded P-state cap:
         * keep 0 ms duty-cycle pauses during Warm/Hot/Critical and retain
         * EX_TIMER strictly as an emergency thermal rail below 105 C _CRT. */
        if (die_deci_c >= 1035)
            return -120000ll; /* 12.0 ms emergency rail */
        if (die_deci_c >= 1025)
            return -40000ll;  /*  4.0 ms pre-emergency rail */
        return 0ll;
    }
    if (die_deci_c >= 1035)
        return -140000ll;     /* 14.0 ms emergency rail below 105 C _CRT */
    if (thermal_level >= 3 && die_deci_c >= 1015)
        return -100000ll;     /* 10.0 ms high-critical rail (~8.5 W) */
    if (thermal_level >= 3)
        return -65000ll;      /*  6.5 ms critical rail (~9.5-10 W) */
    if (thermal_level == 2 && active_fans == 0u)
        return -25000ll;      /*  2.5 ms smooth fanless Hot pre-pace */
    return 0ll;
}

/* ---- Cluster C: PMGR PS Register Transition -------------------------------- */

int agxw_boot_pmgr_transition(struct agxw_g17_boot *b, uint32_t win, uint32_t offset,
                              uint32_t target, uint32_t clear_mask, uint32_t set_after_mask,
                              uint32_t wait_us, uint32_t step_us, uint64_t max_iters,
                              uint32_t *before_out, uint32_t *after_out)
{
    uint32_t v = agxw_boot_r32(b, win, offset);
    uint32_t reg;
    uint64_t start;
    uint64_t iter;

    if (before_out != NULL)
        *before_out = v;
    reg = (v & ~(AGXW_COMMON_PMGR_TARGET_MASK | clear_mask)) |
          (target & AGXW_COMMON_PMGR_TARGET_MASK);
    agxw_boot_w32(b, win, offset, reg);

    start = agxw_boot_ticks(b);
    for (iter = 0u;; iter++) {
        uint32_t cur = agxw_boot_r32(b, win, offset);
        if (((cur >> AGXW_COMMON_PMGR_ACTUAL_SHIFT) & AGXW_COMMON_PMGR_ACTUAL_MASK) == target) {
            if (set_after_mask != 0u) {
                agxw_boot_w32(b, win, offset, reg | set_after_mask);
                cur = agxw_boot_r32(b, win, offset);
            }
            if (after_out != NULL)
                *after_out = cur;
            return 0;
        }
        if (agxw_boot_timed_out(b, start, wait_us, iter, max_iters) != 0) {
            if (after_out != NULL)
                *after_out = cur;
            return AGXW_G17_BOOT_ERR_POWER;
        }
        agxw_boot_stall_us(b, step_us);
    }
}

/* ---- Cluster E: Chunked UAT Mapping & Guarded VA Reservation --------------- */

int agxw_boot_map_contiguous_pages(struct agxw_g17_boot *b, uint64_t va, uint64_t phys,
                                   uint32_t pages, const struct ntasi_agx_uat_prot *prot,
                                   uint32_t chunk_max, uint64_t *failed_va)
{
    uint64_t pa_list[AGXW_G17_MAX_OBJECT_PAGES];
    uint32_t done = 0u;

    if (b == NULL || prot == NULL || pages == 0u ||
        ((va | phys) & (AGXW_COMMON_PAGE - 1u)) != 0u)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    if (chunk_max == 0u || chunk_max > AGXW_G17_MAX_OBJECT_PAGES)
        chunk_max = AGXW_G17_MAX_OBJECT_PAGES;

    while (done < pages) {
        uint32_t n = pages - done;
        if (n > chunk_max)
            n = chunk_max;
        for (uint32_t i = 0u; i < n; i++)
            pa_list[i] = phys + (uint64_t)(done + i) * AGXW_COMMON_PAGE;
        {
            int st = agxw_kernel_uat_map_pages(&b->mapper,
                                               va + (uint64_t)done * AGXW_COMMON_PAGE,
                                               pa_list, n, prot, b->journal,
                                               AGXW_G17_MAX_OBJECT_PAGES);
            if (st != AGXW_KERNEL_UAT_OK) {
                b->trace.uat_status = st;
                if (failed_va != NULL)
                    *failed_va = va + (uint64_t)done * AGXW_COMMON_PAGE;
                return AGXW_G17_BOOT_ERR_UAT;
            }
        }
        done += n;
    }
    return 0;
}

int agxw_boot_map_pages_list(struct agxw_g17_boot *b, uint64_t va, const uint64_t *pa_list,
                             uint32_t pages, const struct ntasi_agx_uat_prot *prot,
                             int record_uat_status)
{
    uint32_t done = 0u;

    if (b == NULL || pa_list == NULL || prot == NULL || pages == 0u ||
        (va & (AGXW_COMMON_PAGE - 1u)) != 0u)
        return AGXW_G17_BOOT_ERR_ARGUMENT;

    while (done < pages) {
        uint32_t n = pages - done;
        if (n > AGXW_G17_MAX_OBJECT_PAGES)
            n = AGXW_G17_MAX_OBJECT_PAGES;
        {
            int st = agxw_kernel_uat_map_pages(&b->mapper,
                                               va + (uint64_t)done * AGXW_COMMON_PAGE,
                                               pa_list + done, n, prot, b->journal,
                                               AGXW_G17_MAX_OBJECT_PAGES);
            if (st != AGXW_KERNEL_UAT_OK) {
                if (record_uat_status)
                    b->trace.uat_status = st;
                return AGXW_G17_BOOT_ERR_UAT;
            }
        }
        done += n;
    }
    return 0;
}

uint64_t agxw_boot_reserve_va(uint64_t *cursor, uint64_t end, uint64_t bytes,
                              uint64_t guard_bytes)
{
    uint64_t aligned, total, va;

    if (cursor == NULL || bytes == 0u)
        return 0u;
    aligned = agxw_align_up64(bytes, AGXW_COMMON_PAGE);
    total = aligned + guard_bytes;
    if (total < aligned || *cursor > end || total > end - *cursor)
        return 0u;
    va = *cursor;
    *cursor += total;
    return va;
}
