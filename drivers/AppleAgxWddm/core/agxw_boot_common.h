/* SPDX-License-Identifier: MIT */
#ifndef AGXW_BOOT_COMMON_H
#define AGXW_BOOT_COMMON_H

/*
 * Shared portable primitives for all 5 AppleAgxWddm GPU boot/runtime cores
 * (agxw_g14_v27_2_boot, agxw_g15_boot, agxw_g16x_boot, agxw_agx3_boot,
 * agxw_g18_boot) and shared inline helpers for *_job.c.
 *
 * Clusters factored here:
 *   A: Strict-align LE accessors (agxw_le_*) kept distinct from aligned
 *      volatile shared-memory accessors (agxw_vol_*), plus MMIO/barrier/TLBI/
 *      clock/wait wrappers (preserving agx3_boot's soc_held gating).
 *   B: Dekker/Peterson handoff lock + TTBAT context publish/replace/redirect.
 *   C: Clock admission, thermal P-state/power cap descriptor, and PMGR PS
 *      register transitions (G18 T8152 PMGR2 psd_set_state stays in g18_boot).
 *   E: Chunked UAT contiguous/list page mapping and guarded VA bump allocation.
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "agxw_agx3_boot.h"
#include "agxw_kernel_uat.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Cluster A: Strict-align unaligned LE accessors (memcpy / bytewise) ---- */

static inline uint16_t agxw_le_ld16(const uint8_t *p, size_t off)
{
    uint16_t v;
    memcpy(&v, p + off, sizeof(v));
    return v;
}

static inline uint32_t agxw_le_ld32(const uint8_t *p, size_t off)
{
    uint32_t v;
    memcpy(&v, p + off, sizeof(v));
    return v;
}

static inline uint64_t agxw_le_ld64(const uint8_t *p, size_t off)
{
    uint64_t v;
    memcpy(&v, p + off, sizeof(v));
    return v;
}

static inline void agxw_le_st8(uint8_t *p, size_t off, uint8_t v)
{
    p[off] = v;
}

static inline void agxw_le_st16(uint8_t *p, size_t off, uint16_t v)
{
    memcpy(p + off, &v, sizeof(v));
}

static inline void agxw_le_st32(uint8_t *p, size_t off, uint32_t v)
{
    memcpy(p + off, &v, sizeof(v));
}

static inline void agxw_le_st64(uint8_t *p, size_t off, uint64_t v)
{
    memcpy(p + off, &v, sizeof(v));
}

/* ---- Cluster A: Volatile WC/shared-memory accessors (alignment-safe) ------- */

static inline uint8_t agxw_vol_ld8(const uint8_t *p, size_t off)
{
    return *(const volatile uint8_t *)(p + off);
}

static inline void agxw_vol_st8(uint8_t *p, size_t off, uint8_t v)
{
    *(volatile uint8_t *)(p + off) = v;
}

static inline void agxw_vol_st16(uint8_t *p, size_t off, uint16_t v)
{
    agxw_vol_st8(p, off, (uint8_t)v);
    agxw_vol_st8(p, off + 1u, (uint8_t)(v >> 8));
}

static inline uint32_t agxw_vol_ld32(const uint8_t *p, size_t off)
{
    uint32_t v = 0u;
    if (((uintptr_t)(p + off) & 3u) == 0u)
        return *(const volatile uint32_t *)(const void *)(p + off);
    for (unsigned i = 0u; i < 4u; i++)
        v |= (uint32_t)agxw_vol_ld8(p, off + i) << (8u * i);
    return v;
}

static inline void agxw_vol_st32(uint8_t *p, size_t off, uint32_t v)
{
    if (((uintptr_t)(p + off) & 3u) == 0u)
        *(volatile uint32_t *)(void *)(p + off) = v;
    else
        for (unsigned i = 0u; i < 4u; i++)
            agxw_vol_st8(p, off + i, (uint8_t)(v >> (8u * i)));
}

static inline uint64_t agxw_vol_ld64(const uint8_t *p, size_t off)
{
    if (((uintptr_t)(p + off) & 7u) == 0u)
        return *(const volatile uint64_t *)(const void *)(p + off);
    return (uint64_t)agxw_vol_ld32(p, off) |
           ((uint64_t)agxw_vol_ld32(p, off + 4u) << 32);
}

static inline void agxw_vol_st64(uint8_t *p, size_t off, uint64_t v)
{
    if (((uintptr_t)(p + off) & 7u) == 0u)
        *(volatile uint64_t *)(void *)(p + off) = v;
    else
    {
        agxw_vol_st32(p, off, (uint32_t)v);
        agxw_vol_st32(p, off + 4u, (uint32_t)(v >> 32));
    }
}

/* ---- Cluster A: Scalar & buffer math helpers ------------------------------- */

static inline uint32_t agxw_popcount32(uint32_t v)
{
    uint32_t n = 0u;
    for (; v != 0u; v &= v - 1u)
        n++;
    return n;
}

static inline uint32_t agxw_align_up32(uint32_t v, uint32_t a)
{
    return (v + a - 1u) & ~(a - 1u);
}

static inline uint64_t agxw_align_up64(uint64_t v, uint64_t a)
{
    return (v + a - 1u) & ~(a - 1u);
}

static inline uint32_t agxw_div_ceil32(uint32_t a, uint32_t b)
{
    return (a + b - 1u) / b;
}

/* Firmware-visible memory requires volatile, naturally aligned reads. */
static inline int agxw_vol_all_zero(const uint8_t *p, size_t n)
{
    while (n && ((uintptr_t)p & 7u)) {
        if (agxw_vol_ld8(p++, 0u))
            return 0;
        n--;
    }
    while (n >= 8u) {
        if (agxw_vol_ld64(p, 0u))
            return 0;
        p += 8u;
        n -= 8u;
    }
    while (n) {
        if (agxw_vol_ld8(p++, 0u))
            return 0;
        n--;
    }
    return 1;
}

static inline int agxw_bytes_all_zero(const uint8_t *p, size_t n)
{
    for (size_t i = 0u; i < n; i++) {
        if (p[i] != 0u)
            return 0;
    }
    return 1;
}

static inline int agxw_stamp_reached(uint32_t current, uint32_t want)
{
    return (int32_t)(current - want) >= 0;
}

/* ---- Cluster A: Boot platform callback wrappers ---------------------------- */

static inline int agxw_boot_hw_held(struct agxw_g17_boot *b)
{
    if (!b->soc_held)
        return 0;
    if (b->refused_held != UINT32_MAX)
        b->refused_held++;
    return 1;
}

static inline int agxw_boot_tlb_off(struct agxw_g17_boot *b)
{
    if (!b->powered_off)
        return 0;
    if (b->refused_after_off != UINT32_MAX)
        b->refused_after_off++;
    return 1;
}

static inline int agxw_boot_hw_off(struct agxw_g17_boot *b)
{
    return agxw_boot_hw_held(b) || agxw_boot_tlb_off(b);
}

static inline uint32_t agxw_boot_r32(struct agxw_g17_boot *b, uint32_t win, uint32_t off)
{
    return agxw_boot_hw_off(b) ? 0xffffffffu : b->ops.read32(b->ops.context, win, off);
}

static inline void agxw_boot_w32(struct agxw_g17_boot *b, uint32_t win, uint32_t off, uint32_t val)
{
    if (!agxw_boot_hw_off(b))
        b->ops.write32(b->ops.context, win, off, val);
}

static inline uint64_t agxw_boot_r64(struct agxw_g17_boot *b, uint32_t win, uint32_t off)
{
    return agxw_boot_hw_off(b) ? UINT64_MAX : b->ops.read64(b->ops.context, win, off);
}

static inline void agxw_boot_w64(struct agxw_g17_boot *b, uint32_t win, uint32_t off, uint64_t val)
{
    if (!agxw_boot_hw_off(b))
        b->ops.write64(b->ops.context, win, off, val);
}

static inline void agxw_boot_barrier(const struct agxw_g17_boot *b)
{
    if (b->ops.barrier != NULL)
        b->ops.barrier(b->ops.context);
}

static inline void agxw_boot_clean_poc(const struct agxw_g17_boot *b, const void *ptr, size_t len)
{
    if (b->ops.clean_poc != NULL && ptr != NULL && len != 0u)
        b->ops.clean_poc(b->ops.context, ptr, len);
}

static inline void agxw_boot_tlbi_all(struct agxw_g17_boot *b)
{
    if (!agxw_boot_tlb_off(b) && b->ops.tlbi_all != NULL)
        b->ops.tlbi_all(b->ops.context);
}

static inline void agxw_boot_tlbi_asid(struct agxw_g17_boot *b, uint32_t asid)
{
    if (agxw_boot_tlb_off(b))
        return;
    if (b->ops.tlbi_asid != NULL)
        b->ops.tlbi_asid(b->ops.context, asid);
    else if (b->ops.tlbi_all != NULL)
        b->ops.tlbi_all(b->ops.context);
}

static inline uint64_t agxw_boot_ticks(const struct agxw_g17_boot *b)
{
    return b->ops.counter != NULL ? b->ops.counter(b->ops.context) : 0u;
}

static inline uint32_t agxw_boot_tpu(const struct agxw_g17_boot *b)
{
    return b->ticks_per_us != 0u ? b->ticks_per_us : 24u;
}

static inline uint64_t agxw_boot_elapsed_us(const struct agxw_g17_boot *b, uint64_t start)
{
    uint64_t cur = agxw_boot_ticks(b);
    uint64_t tpu = (uint64_t)agxw_boot_tpu(b);
    return cur > start ? (cur - start) / tpu : 0u;
}

static inline int agxw_boot_timed_out(const struct agxw_g17_boot *b, uint64_t start,
                                      uint32_t us, uint64_t iters, uint64_t max_iters)
{
    uint64_t now = agxw_boot_ticks(b);
    if (b->ticks_per_us != 0u && now > start &&
        now - start >= (uint64_t)us * (uint64_t)b->ticks_per_us)
        return 1;
    return iters >= max_iters ? 2 : 0;
}

static inline void agxw_boot_sleep_us(const struct agxw_g17_boot *b, uint32_t us)
{
    if (b->ops.sleep_us != NULL)
        b->ops.sleep_us(b->ops.context, us);
}

static inline void agxw_boot_stall_us(const struct agxw_g17_boot *b, uint32_t us)
{
    if (b->ops.stall_us != NULL)
        b->ops.stall_us(b->ops.context, us);
    else if (b->ops.sleep_us != NULL)
        b->ops.sleep_us(b->ops.context, us);
}

static inline void agxw_boot_enter(struct agxw_g17_boot *b, enum agxw_g17_stage stage)
{
    b->trace.stage = (uint32_t)stage;
}

static inline int agxw_boot_fail_trace(struct agxw_g17_boot *b, int status, uint64_t detail)
{
    if (b->trace.failed_stage == 0u) {
        b->trace.failed_stage = b->trace.stage;
        b->trace.status = status;
        b->trace.detail = detail;
    }
    return status;
}

/* ---- Cluster B: Handoff lock & TTBAT context management -------------------- */

enum agxw_handoff_lock_mode {
    AGXW_HANDOFF_PETERSON = 0,
    AGXW_HANDOFF_DEKKER = 1,
};

struct agxw_handoff_lock_desc {
    uint32_t lock_ap_off;
    uint32_t lock_fw_off;
    uint32_t turn_off;
    uint32_t wait_us;
    uint64_t max_iters;
    uint8_t lock_width;    /* 1 = byte (G14/G15/AGX3), 4 = u32 (G18) */
    uint8_t clean_poc_len; /* 0 = none, 8 = G15, 16 = G14 */
    uint8_t mode;          /* enum agxw_handoff_lock_mode */
    uint8_t stall_on_spin; /* 1 = stall_us(1) on contention (Peterson) */
    uint8_t record_waits;  /* 1 = update b->waits & b->trace.waits[WAIT_HANDOFF] + fail_trace */
    int timeout_status;    /* AGXW_G17_BOOT_ERR_TIMEOUT or _ERR_UAT */
};

struct agxw_ttbat_policy {
    uint32_t min_ctx;
    uint32_t max_ctx;              /* inclusive */
    uint8_t use_handoff_lock;      /* 1 = take lock on live writes */
    uint8_t barrier_between_ttbs;  /* 1 = barrier after ttb0 and after ttb1 */
    uint8_t clean_poc_ttbs;        /* 1 = clean_poc(ttbs + ctx*16, 16) */
    uint8_t clean_before_barrier;  /* 1 = clean_poc then barrier (G14/G15/G16X), 0 = barrier then clean (AGX3) */
    uint8_t validate_ttbs_strict;  /* 1 = enforce TTB_VALID + ASID bits */
    uint8_t publish_or_valid;      /* 1 = ((ttb0 | ttb1) & VALID) on publish (AGX3/G18) */
    uint8_t check_soc_held;        /* 1 = usable() rejects soc_held */
    uint8_t check_crashed;         /* 1 = usable() rejects roles[0..1].crashed (AGX3) */
    uint8_t require_redirect_ops; /* AGX3 requires barrier and invalidate callbacks */
    uint8_t allow_powered_off_live; /* G18 uses running/faulted for the live lock decision */
    uint8_t null_is_state;         /* G14/G15 report a missing context as ERR_STATE */
    uint8_t redirect_needs_stop;   /* 1 = redirect while stopped needs attempted && (faulted||retained) */
    uint8_t redirect_tlbi_all;     /* 1 = stopped redirect uses tlbi_all (G18) */
    uint8_t check_job_contexts;    /* 1 = clear checks b->job_contexts */
    struct agxw_handoff_lock_desc lock;
};

int agxw_boot_handoff_lock(struct agxw_g17_boot *b, const struct agxw_handoff_lock_desc *desc);
void agxw_boot_handoff_unlock(struct agxw_g17_boot *b, const struct agxw_handoff_lock_desc *desc);

int agxw_boot_publish_context_common(struct agxw_g17_boot *b,
                                     const struct agxw_ttbat_policy *policy,
                                     uint32_t ctx, uint64_t ttb0, uint64_t ttb1);
int agxw_boot_replace_context_common(struct agxw_g17_boot *b,
                                     const struct agxw_ttbat_policy *policy,
                                     uint32_t ctx, uint64_t ttb0, uint64_t ttb1);
int agxw_boot_redirect_context_common(struct agxw_g17_boot *b,
                                      const struct agxw_ttbat_policy *policy,
                                      uint32_t ctx, uint64_t ttb0, uint64_t ttb1);

/* ---- Cluster C: Clock admission, P-state cap, PMGR transition -------------- */

enum agxw_clock_policy {
    AGXW_CLOCK_COUNTER_ONLY, /* G14 records QPC windows for diagnostics only. */
    AGXW_CLOCK_QPC_IF_PRESENT,
    AGXW_CLOCK_QPC_REQUIRED,
};

int agxw_boot_admit_clock(struct agxw_g17_boot *b, enum agxw_clock_policy policy);

typedef uint32_t (*agxw_effort_ceiling_fn)(uint32_t effort, uint32_t max_cap, uint32_t thermal_cap);

struct agxw_pstate_cap_desc {
    uint8_t *base;
    uint32_t off_cap_a;
    uint32_t off_cap_b;
    uint32_t off_cap_c;
    uint32_t off_max_power;
    uint32_t fallback_cap_a;
    uint32_t fallback_max_power_mw;
    uint32_t clean_off;
    uint32_t clean_len;
    /* Optional secondary mirrors (J516c PP+0x2220 cap mirror; G14 pw+0x12c power mirror). */
    uint8_t *mirror_cap_base;
    uint32_t mirror_cap_off;
    uint8_t *mirror_pwr_base;
    uint32_t mirror_pwr_off;
    uint32_t mirror_pwr_clean_off;
    uint32_t mirror_pwr_clean_len;
    /* Optional backend shadow variables (NULL for direct RegionC AGX3/G16X/G18). */
    uint32_t *thermal_cap_io;
    uint32_t *active_cap_io;
    uint32_t *def_pwr_io;
    uint32_t *cur_pwr_io;
    agxw_effort_ceiling_fn effort_fn;
    uint8_t has_power_cap;         /* 0 disables max_power writes (non-legacy G15) */
    uint8_t use_effort_clamping;   /* 1 for G14/G15 effort+thermal interaction */
    uint8_t effort_zero_uses_cap;  /* 1 for G15: effort==0 targets thermal_cap/max_cap */
    uint8_t fixed_max_cap;         /* 1 for G15: always use fallback_cap_a as max_cap */
    uint8_t update_perf_counters;  /* 1 for G15: bump b->perf.updates/last_state */
};

int agxw_boot_apply_pstate_cap(struct agxw_g17_boot *b, const struct agxw_pstate_cap_desc *desc,
                               uint32_t cap_x100, uint32_t power_cap_mw);

/* Unified GPU thermal DVFS & completion pacing policy (FM-TH1..FM-TH10).
 * Pure WDK-free helpers shared by AppleAgxWddmUnifiedRender.c and host tests. */
struct agxw_thermal_policy_input {
    uint32_t thermal_level;         /* 0=Normal, 1=Warm, 2=Hot, 3=Critical */
    uint32_t active_fans;           /* 1 iff real fan hardware detected via SMC */
    uint32_t is_m5_regionc_dvfs;    /* agxw_boot_backend_ops.is_m5_regionc_dvfs */
    uint32_t g17p_regs;             /* T8140 A18 Pro 6-core (10-OPP, 9.55 W default) */
    uint32_t board_j704;            /* J704 M5 MBP 14" (13-OPP, 38.1 W default) */
    uint32_t m5_graph;              /* T6050/T6051 M5 Pro/Max/Ultra (13-OPP) */
    uint32_t default_pstate_cap_a;  /* Boot->default_pstate_cap_a (x100) */
    uint32_t default_max_power_mw;  /* Boot->default_max_power_mw (mW) */
    uint32_t fallback_pstate_cap_a; /* backend default_pstate_cap_fallback (x100) */
};

struct agxw_thermal_policy_output {
    uint32_t pstate_cap_x100;       /* 0 = uncapped/default */
    uint32_t power_cap_mw;          /* 0 = uncapped/default */
};

/* Determine active fan presence strictly from SMC fan telemetry (F0Mx/F1Mx
 * max rated RPM or live F0Ac/F1Ac RPM), NEVER from backend selector flags
 * such as config.is_g15c. */
uint32_t agxw_boot_has_active_fans(int32_t smc_max_fan_rpm, int32_t smc_fan_rpm);

/* Compute thermal DVFS P-state and power caps across G13-G18 backends. */
void agxw_boot_compute_thermal_caps(const struct agxw_thermal_policy_input *in,
                                    struct agxw_thermal_policy_output *out);

/* Compute completion-thread EX_TIMER pacing delay (negative 100ns relative
 * interval, or 0 for no delay). Gates fanless Hot pre-pace strictly on
 * !active_fans and verifies RegionC DVFS holds the commanded P-state cap. */
int64_t agxw_boot_thermal_cool_delay_100ns(int32_t thermal_level, int32_t die_deci_c,
                                           int32_t actual_pstate,
                                           uint32_t thermal_pstate_cap_x100,
                                           uint32_t is_m5_regionc_dvfs,
                                           uint32_t active_fans);

/* Shared PMGR PS register transition (G14/G15/G16X/AGX3).
 * NOTE: T8152 G18 PMGR2 psd_set_state has an ACK-before-STATE invariant and
 * MUST NOT call this helper. */
int agxw_boot_pmgr_transition(struct agxw_g17_boot *b, uint32_t win, uint32_t offset,
                              uint32_t target, uint32_t clear_mask, uint32_t set_after_mask,
                              uint32_t wait_us, uint32_t step_us, uint64_t max_iters,
                              uint32_t *before_out, uint32_t *after_out);

/* ---- Cluster E: Chunked UAT mapping & VA reservation ----------------------- */

int agxw_boot_map_contiguous_pages(struct agxw_g17_boot *b, uint64_t va, uint64_t phys,
                                   uint32_t pages, const struct ntasi_agx_uat_prot *prot,
                                   uint32_t chunk_max, uint64_t *failed_va);

int agxw_boot_map_pages_list(struct agxw_g17_boot *b, uint64_t va, const uint64_t *pa_list,
                             uint32_t pages, const struct ntasi_agx_uat_prot *prot,
                             int record_uat_status);

uint64_t agxw_boot_reserve_va(uint64_t *cursor, uint64_t end, uint64_t bytes,
                              uint64_t guard_bytes);

#ifdef __cplusplus
}
#endif

#endif /* AGXW_BOOT_COMMON_H */
