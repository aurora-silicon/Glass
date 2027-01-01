/* SPDX-License-Identifier: MIT */
/*
 * Host model of the HAL extension's cross-processor line-forwarding queue.
 *
 * AIC2 cannot pin a peripheral IRQ to a processor, so hardware may accept one
 * on a CPU whose Windows ISR slot is absent. The HAL forwards the already
 * acknowledged raw token to an admissible CPU. This model exercises the same
 * ownership protocol as the production queue:
 *
 *   FREE -> CLAIM -> READY -> CLAIM -> FREE
 *
 * The control word combines state and a per-slot generation. That generation
 * is what prevents a failed wake from reclaiming a slot after the target has
 * consumed it and the producer has reused it for another event. Producers
 * claim slots independently; the hardware-active bitmap, not a queue-wide
 * lock or duplicate scan, guarantees one live owner per AIC source.
 */
#include "../aic_target.h"

#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>

#define FORWARD_DEPTH 16u
#define MAX_CPUS 32u
#define SLOT_FREE 0u
#define SLOT_CLAIM 1u
#define SLOT_READY 2u
#define CONTROL_GENERATION_MASK UINT64_C(0x3fffffff)
#define CONTROL_STATE_MASK UINT64_C(0x3)
#define MAX_FLAT_IRQS 1961u
#define ACTIVE_WORDS ((MAX_FLAT_IRQS + 31u) / 32u)

struct slot {
    _Atomic uint64_t control;
    uint32_t raw_event;
    uint32_t flat_irq;
};

struct queue {
    struct slot slots[FORWARD_DEPTH];
    atomic_uint ready;
    atomic_uint hardware_active[ACTIVE_WORDS];
};

static struct queue g_forward;

static uint64_t control_value(uint32_t generation, uint32_t state)
{
    return ((uint64_t)generation & CONTROL_GENERATION_MASK) << 2 |
           (uint64_t)state;
}

static uint32_t control_state(uint64_t control)
{
    return (uint32_t)(control & CONTROL_STATE_MASK);
}

static uint32_t control_generation(uint64_t control)
{
    return (uint32_t)((control >> 2) & CONTROL_GENERATION_MASK);
}

static uint64_t control_load(const struct slot *entry)
{
    return atomic_load_explicit(&entry->control, memory_order_acquire);
}

static int claim_hardware_line(uint32_t flat_irq)
{
    uint32_t bit;

    assert(flat_irq < MAX_FLAT_IRQS);
    bit = UINT32_C(1) << (flat_irq & 31u);
    return (atomic_fetch_or_explicit(
                &g_forward.hardware_active[flat_irq >> 5], bit,
                memory_order_acq_rel) & bit) == 0;
}

static int release_hardware_line(uint32_t flat_irq)
{
    uint32_t bit;

    assert(flat_irq < MAX_FLAT_IRQS);
    bit = UINT32_C(1) << (flat_irq & 31u);
    return (atomic_fetch_and_explicit(
                &g_forward.hardware_active[flat_irq >> 5], ~bit,
                memory_order_acq_rel) & bit) != 0;
}

static void forward_reset(void)
{
    uint32_t slot;

    atomic_init(&g_forward.ready, 0u);
    for (slot = 0; slot < ACTIVE_WORDS; ++slot)
        atomic_init(&g_forward.hardware_active[slot], 0u);
    for (slot = 0; slot < FORWARD_DEPTH; ++slot) {
        atomic_init(&g_forward.slots[slot].control, 0);
        g_forward.slots[slot].raw_event = 0;
        g_forward.slots[slot].flat_irq = 0;
    }
}

static int push_forwarded(uint32_t raw_event, uint32_t flat_irq,
                          uint32_t *slot_index, uint32_t *generation)
{
    uint32_t slot;

    if (raw_event == 0 || slot_index == NULL || generation == NULL) {
        return 0;
    }
    for (slot = 0; slot < FORWARD_DEPTH; ++slot) {
        struct slot *entry = &g_forward.slots[slot];
        uint64_t control = control_load(entry);
        uint32_t old_generation;
        uint32_t next_generation;
        uint64_t expected;

        if (control_state(control) != SLOT_FREE)
            continue;
        old_generation = control_generation(control);
        next_generation =
            (old_generation + 1u) & (uint32_t)CONTROL_GENERATION_MASK;
        if (next_generation == 0)
            next_generation = 1;
        expected = control_value(old_generation, SLOT_FREE);
        if (!atomic_compare_exchange_strong_explicit(
                &entry->control, &expected,
                control_value(next_generation, SLOT_CLAIM),
                memory_order_acquire, memory_order_relaxed)) {
            continue;
        }
        entry->raw_event = raw_event;
        entry->flat_irq = flat_irq;
        atomic_thread_fence(memory_order_release);
        /* READY is visible only after the payload is complete. */
        atomic_fetch_add_explicit(&g_forward.ready, 1u,
                                  memory_order_relaxed);
        atomic_store_explicit(&entry->control,
                              control_value(next_generation, SLOT_READY),
                              memory_order_release);
        *slot_index = slot;
        *generation = next_generation;
        return 1;
    }
    return 0;
}

static int pop_forwarded(uint32_t *raw_event, uint32_t *flat_irq,
                         uint32_t *generation)
{
    uint32_t slot;

    if (raw_event == NULL || flat_irq == NULL)
        return 0;
    for (slot = 0; slot < FORWARD_DEPTH; ++slot) {
        struct slot *entry = &g_forward.slots[slot];
        uint64_t control = control_load(entry);
        uint32_t entry_generation;
        uint64_t expected;

        if (control_state(control) != SLOT_READY)
            continue;
        entry_generation = control_generation(control);
        expected = control_value(entry_generation, SLOT_READY);
        if (!atomic_compare_exchange_strong_explicit(
                &entry->control, &expected,
                control_value(entry_generation, SLOT_CLAIM),
                memory_order_acquire, memory_order_relaxed)) {
            continue;
        }
        *raw_event = entry->raw_event;
        *flat_irq = entry->flat_irq;
        if (generation != NULL)
            *generation = entry_generation;
        atomic_store_explicit(&entry->control,
                              control_value(entry_generation, SLOT_FREE),
                              memory_order_release);
        atomic_fetch_sub_explicit(&g_forward.ready, 1u,
                                  memory_order_relaxed);
        return 1;
    }
    return 0;
}

static int reclaim_forwarded(uint32_t slot_index, uint32_t raw_event,
                             uint32_t generation)
{
    struct slot *entry;
    uint64_t expected;

    if (slot_index >= FORWARD_DEPTH || raw_event == 0 || generation == 0)
        return 0;
    entry = &g_forward.slots[slot_index];
    expected = control_value(generation, SLOT_READY);
    if (control_load(entry) != expected || entry->raw_event != raw_event)
        return 0;
    if (!atomic_compare_exchange_strong_explicit(
            &entry->control, &expected,
            control_value(generation, SLOT_FREE),
            memory_order_acquire, memory_order_relaxed)) {
        return 0;
    }
    atomic_fetch_sub_explicit(&g_forward.ready, 1u,
                              memory_order_relaxed);
    return 1;
}

static int forward_pending(void)
{
    return atomic_load_explicit(&g_forward.ready, memory_order_acquire) != 0;
}

static void test_round_trip(void)
{
    uint32_t slot = UINT32_MAX;
    uint32_t generation = 0;
    uint32_t raw = 0;
    uint32_t irq = 0;
    uint32_t consumed_generation = 0;

    forward_reset();
    /* Exact J414s xHCI event: hardware type 1, physical AIC line 1274. */
    assert(push_forwarded(UINT32_C(0x000104fa), UINT32_C(1274), &slot,
                          &generation));
    assert(slot == 0 && generation == 1);
    assert(pop_forwarded(&raw, &irq, &consumed_generation));
    assert(raw == UINT32_C(0x000104fa));
    assert(irq == UINT32_C(1274));
    assert(consumed_generation == generation);
    assert(!forward_pending());
    /* Exactly one consumer may take an entry. */
    assert(!pop_forwarded(&raw, &irq, NULL));
}

static void test_reclaim_after_failed_wake(void)
{
    uint32_t slot = UINT32_MAX;
    uint32_t generation = 0;
    uint32_t raw = 0;
    uint32_t irq = 0;

    forward_reset();
    assert(push_forwarded(UINT32_C(0x0001050c), UINT32_C(1292), &slot,
                          &generation));
    /* The wake failed and the target has not looked yet: reclaim the exact
     * slot/token and dispatch locally rather than stranding the line. */
    assert(reclaim_forwarded(slot, UINT32_C(0x0001050c), generation));
    assert(!pop_forwarded(&raw, &irq, NULL));

    /* A wrong token or generation cannot reclaim a live entry. */
    assert(push_forwarded(UINT32_C(0x0001050c), UINT32_C(1292), &slot,
                          &generation));
    assert(!reclaim_forwarded(slot, UINT32_C(0x0001050d), generation));
    assert(!reclaim_forwarded(slot, UINT32_C(0x0001050c), generation + 1));

    /* If the target already consumed it, the producer must not reclaim it --
     * that is what would dispatch one interrupt twice. */
    assert(pop_forwarded(&raw, &irq, NULL));
    assert(!reclaim_forwarded(slot, raw, generation));

    /* Reusing the same slot with the same raw token still gets a new epoch. A
     * stale failed-wake cleanup from the prior owner cannot steal it. */
    {
        uint32_t old_generation = generation;

        assert(push_forwarded(raw, irq, &slot, &generation));
        assert(generation != old_generation);
        assert(!reclaim_forwarded(slot, raw, old_generation));
        assert(pop_forwarded(&raw, &irq, NULL));
    }
}

static void test_hardware_claim_is_the_duplicate_authority(void)
{
    const uint32_t irq = UINT32_C(1274);

    forward_reset();
    assert(claim_hardware_line(irq));
    /* A second EVENT for one auto-masked source cannot create another queue
     * owner while the first acknowledged token is live. */
    assert(!claim_hardware_line(irq));
    assert(release_hardware_line(irq));
    assert(!release_hardware_line(irq));
    assert(claim_hardware_line(irq));
    assert(release_hardware_line(irq));
}

static void test_depth_is_bounded_and_reusable(void)
{
    uint32_t slot = UINT32_MAX;
    uint32_t generation = 0;
    uint32_t raw = 0;
    uint32_t irq = 0;
    uint32_t index;

    forward_reset();
    for (index = 0; index < FORWARD_DEPTH; ++index)
        assert(push_forwarded(UINT32_C(0x00010000) + index,
                              UINT32_C(100) + index, &slot, &generation));
    /* Full: the producer must fail open to a local dispatch instead of
     * silently overwriting a queued token. */
    assert(!push_forwarded(UINT32_C(0xdeadbeef), UINT32_C(999), &slot,
                           &generation));
    assert(forward_pending());
    for (index = 0; index < FORWARD_DEPTH; ++index) {
        assert(pop_forwarded(&raw, &irq, NULL));
        assert(raw == UINT32_C(0x00010000) + index);
        assert(irq == UINT32_C(100) + index);
    }
    assert(!forward_pending());
    assert(push_forwarded(UINT32_C(0x00010001), UINT32_C(1274), &slot,
                          &generation));
    assert(pop_forwarded(&raw, &irq, NULL));
    assert(irq == UINT32_C(1274));
}

static void test_forward_target_is_inside_connection_affinity(void)
{
    const uint64_t j414s_mpidrs[10] = {
        UINT64_C(0x00000), UINT64_C(0x00001), UINT64_C(0x00002),
        UINT64_C(0x00003), UINT64_C(0x10100), UINT64_C(0x10101),
        UINT64_C(0x10102), UINT64_C(0x10200), UINT64_C(0x10201),
        UINT64_C(0x10202),
    };
    uint64_t allowed = 0;
    uint32_t cpu;

    assert(ntasi_aic_target_resolve_mask(
               NTASI_AIC_TARGET_LOGICAL_CLUSTERED, UINT32_C(0x1010),
               UINT32_C(0x7), j414s_mpidrs, UINT64_C(0x3ff), 0, 10,
               &allowed) == NTASI_AIC_TARGET_OK);
    assert(allowed == UINT64_C(0x70));
    for (cpu = 0; cpu < 10; ++cpu) {
        uint32_t target = UINT32_MAX;
        int decision = ntasi_aic_forward_select(allowed, UINT64_C(0x3ff), cpu,
                                                &target);

        if ((allowed & (UINT64_C(1) << cpu)) != 0) {
            assert(decision == NTASI_AIC_FORWARD_LOCAL);
            continue;
        }
        assert(decision == NTASI_AIC_FORWARD_REMOTE);
        assert((allowed & (UINT64_C(1) << target)) != 0);
        assert(target != cpu);
    }
}

#define PRODUCER_COUNT 4u
#define ITEMS_PER_PRODUCER 512u
#define CONCURRENT_TOTAL (PRODUCER_COUNT * ITEMS_PER_PRODUCER)
#define CONCURRENT_RAW_BASE UINT32_C(0x10000000)

struct producer_args {
    uint32_t id;
};

struct consumer_args {
    uint8_t *seen;
    atomic_uint consumed;
};

static void *producer_thread(void *opaque)
{
    const struct producer_args *args = opaque;
    uint32_t index;

    for (index = 0; index < ITEMS_PER_PRODUCER; ++index) {
        uint32_t raw = CONCURRENT_RAW_BASE +
                       args->id * ITEMS_PER_PRODUCER + index;
        uint32_t slot;
        uint32_t generation;

        while (!push_forwarded(raw, UINT32_C(1200) + index, &slot,
                               &generation)) {
            sched_yield();
        }
    }
    return NULL;
}

static void *consumer_thread(void *opaque)
{
    struct consumer_args *args = opaque;

    while (atomic_load_explicit(&args->consumed, memory_order_acquire) <
           CONCURRENT_TOTAL) {
        uint32_t raw;
        uint32_t irq;
        uint32_t index;

        if (!pop_forwarded(&raw, &irq, NULL)) {
            sched_yield();
            continue;
        }
        (void)irq;
        assert(raw >= CONCURRENT_RAW_BASE);
        index = raw - CONCURRENT_RAW_BASE;
        assert(index < CONCURRENT_TOTAL);
        assert(args->seen[index] == 0);
        args->seen[index] = 1;
        atomic_fetch_add_explicit(&args->consumed, 1u, memory_order_release);
    }
    return NULL;
}

static void test_concurrent_producer_consumer_ownership(void)
{
    pthread_t producers[PRODUCER_COUNT];
    pthread_t consumer;
    struct producer_args producer_args[PRODUCER_COUNT];
    struct consumer_args consumer_args;
    uint8_t seen[CONCURRENT_TOTAL] = {0};
    uint32_t producer;
    uint32_t index;

    forward_reset();
    consumer_args.seen = seen;
    atomic_init(&consumer_args.consumed, 0u);
    assert(pthread_create(&consumer, NULL, consumer_thread,
                          &consumer_args) == 0);
    for (producer = 0; producer < PRODUCER_COUNT; ++producer) {
        producer_args[producer].id = producer;
        assert(pthread_create(&producers[producer], NULL, producer_thread,
                              &producer_args[producer]) == 0);
    }
    for (producer = 0; producer < PRODUCER_COUNT; ++producer)
        assert(pthread_join(producers[producer], NULL) == 0);
    assert(pthread_join(consumer, NULL) == 0);
    assert(atomic_load_explicit(&consumer_args.consumed,
                                memory_order_acquire) == CONCURRENT_TOTAL);
    assert(!forward_pending());
    for (index = 0; index < CONCURRENT_TOTAL; ++index)
        assert(seen[index] == 1);
}

int main(void)
{
    test_round_trip();
    test_reclaim_after_failed_wake();
    test_hardware_claim_is_the_duplicate_authority();
    test_depth_is_bounded_and_reusable();
    test_forward_target_is_inside_connection_affinity();
    test_concurrent_producer_consumer_ownership();
    puts("aic_forward_queue: exact ownership, generations, affinity, and SMP concurrency passed");
    return 0;
}
