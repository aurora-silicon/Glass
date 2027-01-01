/* SPDX-License-Identifier: MIT */

#include "../AppleNvmeAsyncCore.h"

#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define TEST_SLOTS 8u

struct mock_srb {
    uint32_t id;
    uint32_t completions;
    uint32_t last_status;
};

struct mock_adapter {
    bool hardware_ready;
    bool stopping;
    bool stop_failed;
    bool stop_should_succeed;
    bool stop_clears_in_flight;
    bool start_should_succeed;
    uint32_t stop_calls;
    uint32_t start_calls;
    uint32_t release_calls;
    uint64_t free_mask;
    _Atomic int32_t in_flight;
    void *volatile slots[TEST_SLOTS];
    bool is_flush[TEST_SLOTS];
};

static void *
atomic_xchg_ptr(void *volatile *target, void *value)
{
    _Atomic(void *) *atomic_slot = (_Atomic(void *) *)(void *)target;
    return atomic_exchange_explicit(atomic_slot, value, memory_order_acq_rel);
}

static void
mock_release_tag(void *ctx, uint32_t tag)
{
    struct mock_adapter *a = (struct mock_adapter *)ctx;
    assert(tag < TEST_SLOTS);
    assert((a->free_mask & (UINT64_C(1) << tag)) == 0u);
    a->free_mask |= (UINT64_C(1) << tag);
    a->release_calls++;
}

static void
mock_dec_in_flight(void *ctx)
{
    struct mock_adapter *a = (struct mock_adapter *)ctx;
    int32_t prev = atomic_fetch_sub_explicit(&a->in_flight, 1, memory_order_acq_rel);
    assert(prev > 0);
}

static int32_t
mock_read_in_flight(void *ctx)
{
    struct mock_adapter *a = (struct mock_adapter *)ctx;
    return atomic_load_explicit(&a->in_flight, memory_order_acquire);
}

static bool
mock_stop_hw(void *ctx)
{
    struct mock_adapter *a = (struct mock_adapter *)ctx;
    a->stop_calls++;
    if (a->stopping)
        return ntasi_apple_nvme_stop_already_clean(a->stop_failed, mock_read_in_flight(a));
    a->stopping = true;
    a->stop_failed = false;
    a->hardware_ready = false;

    if (a->stop_clears_in_flight) {
        for (uint32_t tag = 0; tag < TEST_SLOTS; ++tag) {
            struct mock_srb *srb = (struct mock_srb *)ntasi_apple_nvme_async_claim_slot(
                a->slots, a->is_flush, tag, TEST_SLOTS,
                atomic_xchg_ptr, mock_release_tag, mock_dec_in_flight, a, NULL);
            if (srb != NULL) {
                srb->completions++;
                srb->last_status = 2u; /* bus reset */
            }
        }
    }

    if (!a->stop_should_succeed || mock_read_in_flight(a) > 0) {
        a->stop_failed = true;
        return false;
    }
    return true;
}

static bool
mock_start_hw(void *ctx)
{
    struct mock_adapter *a = (struct mock_adapter *)ctx;
    a->start_calls++;
    a->stopping = false;
    a->stop_failed = false;
    memset((void *)a->slots, 0, sizeof(a->slots));
    memset(a->is_flush, 0, sizeof(a->is_flush));
    atomic_store_explicit(&a->in_flight, 0, memory_order_release);
    a->hardware_ready = a->start_should_succeed;
    return a->hardware_ready;
}

static void
init_adapter(struct mock_adapter *a)
{
    memset(a, 0, sizeof(*a));
    a->hardware_ready = true;
    a->stop_should_succeed = true;
    a->stop_clears_in_flight = true;
    a->start_should_succeed = true;
    a->free_mask = (UINT64_C(1) << TEST_SLOTS) - 1u;
    atomic_init(&a->in_flight, 0);
}

static void
submit_mock_srb(struct mock_adapter *a, uint32_t tag, struct mock_srb *srb, bool is_flush)
{
    assert(tag < TEST_SLOTS);
    assert((a->free_mask & (UINT64_C(1) << tag)) != 0u);
    a->free_mask &= ~(UINT64_C(1) << tag);
    a->is_flush[tag] = is_flush;
    a->slots[tag] = srb;
    atomic_fetch_add_explicit(&a->in_flight, 1, memory_order_acq_rel);
}

static void
test_fail_closed_reset_when_stop_fails(void)
{
    struct mock_adapter a;
    struct mock_srb srb = { 1u, 0u, 0u };

    /* Case 1: StopHardware fails while ANS still holds an in-flight SRB. */
    init_adapter(&a);
    submit_mock_srb(&a, 2u, &srb, false);
    a.stop_should_succeed = false;
    a.stop_clears_in_flight = false;

    assert(!ntasi_apple_nvme_reset_bus_transition(
        mock_stop_hw, mock_read_in_flight, mock_start_hw, &a, &a.hardware_ready));
    assert(!a.hardware_ready);
    assert(a.stop_calls == 1u);
    assert(a.start_calls == 0u);
    assert(a.stop_failed);
    assert(mock_read_in_flight(&a) == 1);
    assert(a.slots[2] == &srb);
    assert(srb.completions == 0u);

    /* A re-entered StopHardware after failure must STILL report failure. */
    assert(!mock_stop_hw(&a));
    assert(!ntasi_apple_nvme_may_restart_after_power_down(
        a.stop_failed, mock_read_in_flight(&a)));

    /* Case 2: StopHardware returns true-equivalent but an async I/O remains in flight. */
    init_adapter(&a);
    submit_mock_srb(&a, 4u, &srb, false);
    a.stop_should_succeed = true;
    a.stop_clears_in_flight = false;

    assert(!ntasi_apple_nvme_reset_bus_transition(
        mock_stop_hw, mock_read_in_flight, mock_start_hw, &a, &a.hardware_ready));
    assert(!a.hardware_ready);
    assert(a.start_calls == 0u);
    assert(a.stop_failed);
    assert(mock_read_in_flight(&a) == 1);
    assert(a.slots[4] == &srb);

    /* Case 3: StopHardware fails even with 0 in-flight I/Os (e.g. RTKit sleep or SART close failed). */
    init_adapter(&a);
    a.stop_should_succeed = false;
    a.stop_clears_in_flight = true;

    assert(!ntasi_apple_nvme_reset_bus_transition(
        mock_stop_hw, mock_read_in_flight, mock_start_hw, &a, &a.hardware_ready));
    assert(!a.hardware_ready);
    assert(a.start_calls == 0u);
    assert(a.stop_failed);
    assert(!ntasi_apple_nvme_may_restart_after_power_down(a.stop_failed, 0));

    /* Case 4: Clean stop with in-flight I/O aborted permits StartHardware. */
    init_adapter(&a);
    submit_mock_srb(&a, 1u, &srb, false);
    a.stop_should_succeed = true;
    a.stop_clears_in_flight = true;

    assert(ntasi_apple_nvme_reset_bus_transition(
        mock_stop_hw, mock_read_in_flight, mock_start_hw, &a, &a.hardware_ready));
    assert(a.hardware_ready);
    assert(a.stop_calls == 1u);
    assert(a.start_calls == 1u);
    assert(!a.stop_failed);
    assert(mock_read_in_flight(&a) == 0);
    assert(srb.completions == 1u);
    assert(ntasi_apple_nvme_may_restart_after_power_down(false, 0));
}

static void
test_single_completion_ownership(void)
{
    struct mock_adapter a;
    struct mock_srb srbs[TEST_SLOTS];

    init_adapter(&a);
    memset(srbs, 0, sizeof(srbs));
    for (uint32_t i = 0; i < TEST_SLOTS; ++i)
        srbs[i].id = i + 1u;

    /* Submit flush on tag 3 and normal RW on tag 5. */
    submit_mock_srb(&a, 3u, &srbs[3], true);
    submit_mock_srb(&a, 5u, &srbs[5], false);
    assert(mock_read_in_flight(&a) == 2);

    /* DrainCompRing claims tag 3 first -> AbortAsyncIoAfterStop must see NULL. */
    bool is_flush = false;
    struct mock_srb *claimed = (struct mock_srb *)ntasi_apple_nvme_async_claim_slot(
        a.slots, a.is_flush, 3u, TEST_SLOTS,
        atomic_xchg_ptr, mock_release_tag, mock_dec_in_flight, &a, &is_flush);
    assert(claimed == &srbs[3]);
    assert(is_flush);
    claimed->completions++;
    assert(mock_read_in_flight(&a) == 1);
    assert(a.release_calls == 1u);
    assert((a.free_mask & (UINT64_C(1) << 3)) != 0u);

    /* Second claimer (AbortAsyncIoAfterStop) on tag 3 must claim nothing and not decrement. */
    is_flush = true;
    claimed = (struct mock_srb *)ntasi_apple_nvme_async_claim_slot(
        a.slots, a.is_flush, 3u, TEST_SLOTS,
        atomic_xchg_ptr, mock_release_tag, mock_dec_in_flight, &a, &is_flush);
    assert(claimed == NULL);
    assert(!is_flush);
    assert(mock_read_in_flight(&a) == 1);
    assert(a.release_calls == 1u);
    assert(srbs[3].completions == 1u);

    /* AbortAsyncIoAfterStop claims tag 5 first -> late DrainCompRing CQE must see NULL. */
    claimed = (struct mock_srb *)ntasi_apple_nvme_async_claim_slot(
        a.slots, a.is_flush, 5u, TEST_SLOTS,
        atomic_xchg_ptr, mock_release_tag, mock_dec_in_flight, &a, &is_flush);
    assert(claimed == &srbs[5]);
    assert(!is_flush);
    claimed->completions++;
    assert(mock_read_in_flight(&a) == 0);
    assert(a.release_calls == 2u);

    claimed = (struct mock_srb *)ntasi_apple_nvme_async_claim_slot(
        a.slots, a.is_flush, 5u, TEST_SLOTS,
        atomic_xchg_ptr, mock_release_tag, mock_dec_in_flight, &a, &is_flush);
    assert(claimed == NULL);
    assert(mock_read_in_flight(&a) == 0);
    assert(a.release_calls == 2u);
    assert(srbs[5].completions == 1u);

    /* Empty slot and out-of-range tag are safe no-ops. */
    assert(ntasi_apple_nvme_async_claim_slot(
               a.slots, a.is_flush, 0u, TEST_SLOTS,
               atomic_xchg_ptr, mock_release_tag, mock_dec_in_flight, &a, &is_flush) == NULL);
    assert(ntasi_apple_nvme_async_claim_slot(
               a.slots, a.is_flush, TEST_SLOTS, TEST_SLOTS,
               atomic_xchg_ptr, mock_release_tag, mock_dec_in_flight, &a, &is_flush) == NULL);
    assert(mock_read_in_flight(&a) == 0);
    assert(a.release_calls == 2u);
}

int
main(void)
{
    test_fail_closed_reset_when_stop_fails();
    test_single_completion_ownership();
    printf("apple-nvme-async-reset: all tests passed\n");
    return 0;
}
