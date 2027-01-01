/* SPDX-License-Identifier: MIT */
#ifndef AGXW_SCHEDULER_NOTIFICATION_H
#define AGXW_SCHEDULER_NOTIFICATION_H

/*
 * Allocation-free scheduler-terminal encoding shared by the WDDM platform
 * layer and its host tests.  Paging terminals are CPU-completed VidMm work,
 * not firmware outcomes: they survive an adapter-reset fence-epoch discard.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AGXW_SCHEDULER_NOTIFICATION_VALID  (UINT64_C(1) << 63)
#define AGXW_SCHEDULER_NOTIFICATION_PAGING (UINT64_C(1) << 33)
#define AGXW_SCHEDULER_NOTIFICATION_FAULT  (UINT64_C(1) << 32)

/*
 * Preemption admission is one 64-bit rundown word.  The high dword is the
 * scheduler-boundary epoch.  The low dword contains a closed bit and a
 * 31-bit reference count.  Closing, acquiring and reopening all compare the
 * same word, so a submit cannot slip between a separate "zero references"
 * observation and reopening the gate.
 */
#define AGXW_PREEMPT_ADMISSION_CLOSED UINT64_C(1)
#define AGXW_PREEMPT_ADMISSION_REFERENCE UINT64_C(2)
#define AGXW_PREEMPT_ADMISSION_REFERENCE_MASK UINT64_C(0xfffffffe)

static inline uint64_t agxw_preempt_admission_pack(
    uint32_t epoch, bool closed, uint32_t references)
{
    return ((uint64_t)epoch << 32) |
           ((uint64_t)references << 1) |
           (closed ? AGXW_PREEMPT_ADMISSION_CLOSED : UINT64_C(0));
}

static inline bool agxw_preempt_admission_is_closed(uint64_t state)
{
    return (state & AGXW_PREEMPT_ADMISSION_CLOSED) != 0u;
}

static inline uint32_t agxw_preempt_admission_epoch(uint64_t state)
{
    return (uint32_t)(state >> 32);
}

static inline uint32_t agxw_preempt_admission_references(uint64_t state)
{
    return (uint32_t)(state & AGXW_PREEMPT_ADMISSION_REFERENCE_MASK) >> 1;
}

static inline uint64_t agxw_preempt_admission_close(uint64_t state)
{
    return agxw_preempt_admission_pack(
        agxw_preempt_admission_epoch(state) + 1u, true,
        agxw_preempt_admission_references(state));
}

static inline uint64_t agxw_preempt_admission_acquire(uint64_t state)
{
    return state + AGXW_PREEMPT_ADMISSION_REFERENCE;
}

static inline uint64_t agxw_preempt_admission_release(uint64_t state)
{
    return state - AGXW_PREEMPT_ADMISSION_REFERENCE;
}

static inline uint64_t agxw_preempt_admission_reopen(uint64_t state)
{
    return state & ~AGXW_PREEMPT_ADMISSION_CLOSED;
}

static inline bool agxw_preempt_admission_can_reopen(
    uint64_t state, uint32_t boundary_epoch, bool held_empty)
{
    return held_empty && agxw_preempt_admission_is_closed(state) &&
           agxw_preempt_admission_epoch(state) == boundary_epoch &&
           agxw_preempt_admission_references(state) == 0u;
}

/* True only for work accepted before BoundaryEpoch.  At most a tiny number
 * of preempt epochs can coexist, so the half-sequence modular rule is exact. */
static inline bool agxw_preempt_epoch_before(
    uint32_t candidate_epoch, uint32_t boundary_epoch)
{
    uint32_t delta =
        boundary_epoch - candidate_epoch;

    return delta != 0u && delta < UINT32_C(0x80000000);
}

/* Scheduler DPC generations are wrapping LONGs.  A transaction never leaves
 * 2^31 callbacks outstanding, making signed modular comparison unambiguous. */
static inline bool agxw_scheduler_dpc_generation_reached(
    uint32_t acknowledged, uint32_t target)
{
    return (int32_t)(acknowledged - target) >= 0;
}

/* A DxgkCbQueueDpc callback is also the adapter's ISR-to-PASSIVE service
 * carrier, but only a callback paired with DxgkCbNotifyInterrupt may notify
 * dxgkrnl.  Keep that second obligation as an exact request/ack generation;
 * coalescing several scheduler notifications into one DPC is intentional. */
static inline bool agxw_scheduler_dpc_notify_required(
    uint32_t requested, uint32_t acknowledged)
{
    return requested != acknowledged;
}

/* The raw mailbox producer publishes its ring tail before it increments the
 * scheduler-DPC generation.  A DPC which snapshots that generation first may
 * therefore service the mailbox only on actual ring demand: a producer is
 * either visible in the current pass or necessarily creates a later
 * generation which forces another pass. */
static inline bool agxw_scheduler_dpc_mailbox_has_demand(
    uint32_t raw_head, uint32_t raw_tail)
{
    return raw_head != raw_tail;
}

/* RTKit changes ownership before the public WDDM adapter does.  Once the AGX
 * hardware transaction has published initdata and left its transition, the
 * runtime mailbox owner must run even while an unrelated display transaction
 * is still inside StartDevice.  Public command admission remains separately
 * gated by Started. */
static inline bool agxw_mailbox_runtime_service_ready(
    bool hardware_prepared, bool firmware_booted, bool rtkit_initialized,
    bool asc_cpu_started, bool transition_active, bool initdata_graph_ready,
    bool initdata_published, bool event_channel_ready)
{
    return hardware_prepared && firmware_booted && rtkit_initialized &&
           asc_cpu_started && !transition_active && initdata_graph_ready &&
           initdata_published && event_channel_ready;
}

/* An application-doorbell or an accepted hardware submission is the complete
 * demand set for the application completion drain.  Raw mailbox messages are
 * converted to application entries by the mailbox worker before it calls the
 * drain, and a newly accepted submission owns its independent poll wake. */
static inline bool agxw_completion_drain_has_demand(
    uint32_t application_head, uint32_t application_tail,
    uint32_t accepted_submissions)
{
    return application_head != application_tail ||
           accepted_submissions != 0u;
}

enum agxw_preempt_transaction_state {
    AGXW_PREEMPT_TRANSACTION_DRAINING = 0,
    AGXW_PREEMPT_TRANSACTION_NEEDS_DPC = 1,
    AGXW_PREEMPT_TRANSACTION_WAIT_DPC = 2,
    AGXW_PREEMPT_TRANSACTION_REPLAYING = 3,
};

static inline bool agxw_preempt_dpc_bind_allowed(
    uint32_t state, bool explicit_post_notification_request)
{
    return explicit_post_notification_request &&
           state == AGXW_PREEMPT_TRANSACTION_NEEDS_DPC;
}

static inline bool agxw_preempt_transaction_requires_service(
    uint32_t state, bool admission_closed, uint32_t held_count)
{
    return state == AGXW_PREEMPT_TRANSACTION_REPLAYING &&
           (admission_closed || held_count != 0u);
}

static inline bool agxw_preempt_transaction_can_retire(
    uint32_t state, uint32_t acknowledged_generation,
    uint32_t target_generation)
{
    return state == AGXW_PREEMPT_TRANSACTION_WAIT_DPC &&
           agxw_scheduler_dpc_generation_reached(
               acknowledged_generation, target_generation);
}

/* NEEDS_DPC is synchronously followed by the exact queue request and
 * WAIT_DPC is woken by that callback's acknowledgement. Polling either state
 * creates redundant PASSIVE workers without adding a recovery path:
 * DxgkCbQueueDpc(FALSE) already arms the scheduler retry timer. */
static inline bool agxw_preempt_transaction_needs_timer(
    uint32_t state, bool pending)
{
    return pending && state != AGXW_PREEMPT_TRANSACTION_NEEDS_DPC &&
           state != AGXW_PREEMPT_TRANSACTION_WAIT_DPC;
}

/* The DPC only acknowledges dxgkrnl's notification batch. A PASSIVE owner
 * must still pop the matching preempt FIFO entry and reopen admission. Treat
 * a reached WAIT_DPC target as work even when the GPU and every other
 * scheduler queue are idle, otherwise the final preempt in a burst has no
 * producer left to queue that owner. */
static inline bool agxw_preempt_transaction_requires_passive_service(
    uint32_t state, uint32_t acknowledged_generation,
    uint32_t target_generation, bool admission_closed, uint32_t held_count)
{
    return agxw_preempt_transaction_can_retire(
               state, acknowledged_generation, target_generation) ||
           agxw_preempt_transaction_requires_service(
               state, admission_closed, held_count);
}

static inline uint32_t agxw_preempt_diagnostic_state(
    uint32_t transaction_state, uint64_t admission_state,
    bool boundary_ready)
{
    uint32_t admission_in_flight =
        agxw_preempt_admission_references(admission_state);

    if (admission_in_flight > UINT32_C(0xffff))
        admission_in_flight = UINT32_C(0xffff);
    return (transaction_state & UINT32_C(0x3)) |
           (agxw_preempt_admission_is_closed(admission_state) ?
                UINT32_C(1) << 2 : 0u) |
           (boundary_ready ? UINT32_C(1) << 3 : 0u) |
           (admission_in_flight << 16);
}

/* A nonpaging, non-context-switch resubmission contains GPU work and must
 * traverse the normal materialization/publication path. */
static inline bool agxw_submit_resubmission_requires_execution(
    bool paging, bool context_switch, bool resubmission)
{
    return resubmission && !paging && !context_switch;
}

static inline uint64_t agxw_scheduler_notification_pack(
    uint32_t fence_id, bool fault, bool paging)
{
    return AGXW_SCHEDULER_NOTIFICATION_VALID |
           (paging ? AGXW_SCHEDULER_NOTIFICATION_PAGING : UINT64_C(0)) |
           (fault ? AGXW_SCHEDULER_NOTIFICATION_FAULT : UINT64_C(0)) |
           (uint64_t)fence_id;
}

static inline bool agxw_scheduler_notification_is_paging(uint64_t packed)
{
    return (packed & (AGXW_SCHEDULER_NOTIFICATION_VALID |
                      AGXW_SCHEDULER_NOTIFICATION_PAGING)) ==
           (AGXW_SCHEDULER_NOTIFICATION_VALID |
            AGXW_SCHEDULER_NOTIFICATION_PAGING);
}

/* Compact the logical ring in place, retaining only paging terminals and
 * preserving their FIFO order.  Starting the write cursor at head makes the
 * transformation safe even when the occupied interval wraps: write never
 * advances beyond the current read position in logical ring order. */
static inline bool agxw_scheduler_notification_retain_paging(
    uint64_t *entries, uint32_t capacity, uint32_t head, uint32_t count,
    uint32_t *retained_head, uint32_t *retained_tail,
    uint32_t *retained_count)
{
    uint32_t read_index;
    uint32_t write_index;
    uint32_t retained;
    uint32_t offset;

    if (entries == NULL || capacity == 0u || head >= capacity ||
        count > capacity || retained_head == NULL || retained_tail == NULL ||
        retained_count == NULL)
        return false;

    read_index = head;
    write_index = head;
    retained = 0u;
    for (offset = 0u; offset < count; offset++) {
        uint64_t packed = entries[read_index];

        read_index = (read_index + 1u) % capacity;
        if (!agxw_scheduler_notification_is_paging(packed))
            continue;
        entries[write_index] = packed;
        write_index = (write_index + 1u) % capacity;
        retained++;
    }
    read_index = write_index;
    for (offset = retained; offset < count; offset++) {
        entries[read_index] = UINT64_C(0);
        read_index = (read_index + 1u) % capacity;
    }

    *retained_head = retained != 0u ? head : 0u;
    *retained_tail = retained != 0u ? write_index : 0u;
    *retained_count = retained;
    return true;
}

/*
 * Complete a drain-to-idle scheduler boundary without handing the preempt
 * FIFO to a timer.  The platform publish callback publishes the ready FIFO
 * head and returns before the one scheduler-DPC request is issued.  The
 * admission transaction keeps later heads closed until that exact DPC is
 * acknowledged.  A non-idle completion still requests its ordinary DPC but
 * must not inspect the preempt FIFO.
 *
 * The callbacks make the ordering executable in host tests while keeping the
 * coordinator allocation-free.  `publish_ready` reports both whether work is
 * still pending and how many PREEMPTED notifications it published.  A FALSE
 * DPC result means the platform coalesced or deferred the request; the request
 * itself was nevertheless made exactly once.
 */
typedef bool (*agxw_preempt_tail_publish_ready_fn)(
    void *context, uint32_t *published_count);
typedef bool (*agxw_preempt_tail_request_dpc_fn)(void *context);

struct agxw_preempt_tail_result {
    uint32_t published_count;
    bool publish_attempted;
    bool pending_after_publish;
    bool dpc_request_result;
};

static inline bool agxw_preempt_tail_dispatch(
    bool became_idle, void *context,
    agxw_preempt_tail_publish_ready_fn publish_ready,
    agxw_preempt_tail_request_dpc_fn request_dpc,
    struct agxw_preempt_tail_result *result)
{
    struct agxw_preempt_tail_result next = {0};

    if (request_dpc == NULL || result == NULL ||
        (became_idle && publish_ready == NULL))
        return false;

    if (became_idle) {
        next.publish_attempted = true;
        next.pending_after_publish =
            publish_ready(context, &next.published_count);
    }
    next.dpc_request_result = request_dpc(context);
    *result = next;
    return true;
}

typedef void (*agxw_scheduler_worker_service_fn)(void *context);

struct agxw_scheduler_worker_result {
    uint32_t legacy_published_count;
    uint32_t preempt_published_count;
    bool legacy_pending;
    bool preempt_pending;
    bool dpc_request_attempted;
    bool dpc_request_result;
};

/* The PASSIVE scheduler worker owns the only legal fallback delivery context.
 * Drain CPU-completed legacy terminals first because their FIFO is part of
 * the preempt-ready predicate, service hardware/fence progress, then publish
 * ready preempts.  All synthetic notifications share one DPC request. */
static inline bool agxw_scheduler_worker_dispatch(
    void *context,
    agxw_preempt_tail_publish_ready_fn drain_legacy,
    agxw_scheduler_worker_service_fn service,
    agxw_preempt_tail_publish_ready_fn drain_preempt,
    agxw_preempt_tail_request_dpc_fn request_dpc,
    struct agxw_scheduler_worker_result *result)
{
    struct agxw_scheduler_worker_result next = {0};

    if (drain_legacy == NULL || service == NULL ||
        drain_preempt == NULL || request_dpc == NULL || result == NULL)
        return false;

    next.legacy_pending =
        drain_legacy(context, &next.legacy_published_count);
    service(context);
    next.preempt_pending =
        drain_preempt(context, &next.preempt_published_count);
    if (next.legacy_published_count != 0u ||
        next.preempt_published_count != 0u) {
        next.dpc_request_attempted = true;
        next.dpc_request_result = request_dpc(context);
    }
    *result = next;
    return true;
}

struct agxw_scheduler_timer_plan {
    bool retry_residual_dpc;
    bool queue_passive_worker;
};

/* A residual DPC generation and pending synthetic terminals are independent
 * work.  Retrying the former must not consume the timer firing that hands the
 * latter to PASSIVE_LEVEL. */
static inline struct agxw_scheduler_timer_plan agxw_scheduler_timer_plan(
    bool residual_generation, bool started, bool display_started,
    bool stopping, bool retained_stop)
{
    struct agxw_scheduler_timer_plan plan;

    plan.retry_residual_dpc =
        residual_generation && ((!retained_stop && started) ||
                                display_started);
    plan.queue_passive_worker = !stopping && !retained_stop && started;
    return plan;
}

/*
 * Auxiliary video-node early-completion tag ring.
 *
 * UMD callers bracket synchronous hardware decode/encode work with an
 * asynchronous WDDM Node 1/2 DMA packet (BEGIN + tag) followed by a
 * synchronous D3DKMTEscape(AGXW_ESC_VIDEO_COMPLETE, tag).  When the escape
 * arrives before VidSch's worker thread dispatches SubmitCommandVirtual (for
 * example under heavy Node 0 3D load), dropping the unmatched tag strands the
 * packet on its 1.5 s watchdog timer, fills the 2-slot HW queue, and causes
 * every subsequent frame's escape to miss as well.  Retaining unmatched tags
 * in a bounded ring lets SubmitCommandVirtual consume them immediately so
 * packets never park or build a multi-minute drain backlog.
 */
#define AGXW_VIDEO_EARLY_TAG_CAPACITY 512u

struct agxw_video_early_tags {
    uint64_t tags[AGXW_VIDEO_EARLY_TAG_CAPACITY];
    uint32_t head;
    uint32_t count;
};

static inline void agxw_video_early_tags_reset(
    struct agxw_video_early_tags *ring)
{
    uint32_t i;

    if (ring == NULL)
        return;
    for (i = 0u; i < AGXW_VIDEO_EARLY_TAG_CAPACITY; i++)
        ring->tags[i] = 0u;
    ring->head = 0u;
    ring->count = 0u;
}

static inline bool agxw_video_early_tags_record(
    struct agxw_video_early_tags *ring, uint64_t tag)
{
    uint32_t seen = 0u;
    uint32_t i;
    uint32_t idx;

    if (ring == NULL || tag == 0u)
        return false;

    if (ring->count > 0u) {
        idx = ring->head;
        for (i = 0u; i < AGXW_VIDEO_EARLY_TAG_CAPACITY && seen < ring->count;
             i++) {
            idx = (idx == 0u) ? (AGXW_VIDEO_EARLY_TAG_CAPACITY - 1u)
                              : (idx - 1u);
            if (ring->tags[idx] != 0u) {
                if (ring->tags[idx] == tag)
                    return false;
                seen++;
            }
        }
    }

    if (ring->tags[ring->head] == 0u)
        ring->count++;
    ring->tags[ring->head] = tag;
    ring->head = (ring->head + 1u) % AGXW_VIDEO_EARLY_TAG_CAPACITY;
    return true;
}

static inline bool agxw_video_early_tags_consume(
    struct agxw_video_early_tags *ring, uint64_t tag)
{
    uint32_t seen = 0u;
    uint32_t i;
    uint32_t idx;

    if (ring == NULL || tag == 0u || ring->count == 0u)
        return false;

    idx = ring->head;
    for (i = 0u; i < AGXW_VIDEO_EARLY_TAG_CAPACITY && seen < ring->count;
         i++) {
        idx = (idx == 0u) ? (AGXW_VIDEO_EARLY_TAG_CAPACITY - 1u)
                          : (idx - 1u);
        if (ring->tags[idx] != 0u) {
            if (ring->tags[idx] == tag) {
                ring->tags[idx] = 0u;
                ring->count--;
                return true;
            }
            seen++;
        }
    }
    return false;
}

/* Preempt fences on auxiliary nodes are wrapping UINT32s just like DMA
 * submission fences; a racing passive notifier must never re-send an older
 * preemption fence after a newer one has already been reported. */
static inline bool agxw_video_preempt_fence_should_notify(
    bool has_preempted, uint32_t candidate, uint32_t last_preempted)
{
    return !has_preempted || (int32_t)(candidate - last_preempted) > 0;
}

#endif /* AGXW_SCHEDULER_NOTIFICATION_H */
