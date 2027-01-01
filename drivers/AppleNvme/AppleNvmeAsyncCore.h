/* SPDX-License-Identifier: MIT */

/*
 * Host-testable async slot ownership and fail-closed reset/restart policy
 * for AppleNvme.
 *
 * Failure modes guarded here:
 *   1. Calling StartHardware() after StopHardware() failed or while
 *      AsyncInFlightCount > 0 zeroes AsyncSlotSrb[] and AsyncInFlightCount
 *      while ANS still holds DMA references to live SRBs.
 *   2. Re-entering StopHardware() after an earlier stop failed must not
 *      treat Adapter->Stopping == TRUE as a clean stop.
 *   3. Concurrent DrainCompRing() and AbortAsyncIoAfterStop() (or submit
 *      failure unwind) reading/clearing AsyncSlotSrb[tag] non-atomically
 *      can double-complete the same SRB and underflow AsyncInFlightCount.
 */

#ifndef NTASI_APPLE_NVME_ASYNC_CORE_H
#define NTASI_APPLE_NVME_ASYNC_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

static inline bool
ntasi_apple_nvme_stop_already_clean(bool stop_failed, int32_t async_in_flight)
{
    return !stop_failed && async_in_flight == 0;
}

static inline bool
ntasi_apple_nvme_may_start_after_stop(bool stop_ok, int32_t async_in_flight)
{
    return stop_ok && async_in_flight == 0;
}

static inline bool
ntasi_apple_nvme_may_restart_after_power_down(
    bool stop_failed,
    int32_t async_in_flight)
{
    return !stop_failed && async_in_flight == 0;
}

typedef bool (*ntasi_apple_nvme_stop_fn)(void *ctx);
typedef bool (*ntasi_apple_nvme_start_fn)(void *ctx);
typedef int32_t (*ntasi_apple_nvme_in_flight_fn)(void *ctx);
typedef void *(*ntasi_apple_nvme_xchg_ptr_fn)(void *volatile *target, void *value);
typedef void (*ntasi_apple_nvme_release_tag_fn)(void *ctx, uint32_t tag);
typedef void (*ntasi_apple_nvme_dec_in_flight_fn)(void *ctx);

static inline bool
ntasi_apple_nvme_reset_bus_transition(
    ntasi_apple_nvme_stop_fn stop_hw,
    ntasi_apple_nvme_in_flight_fn read_in_flight,
    ntasi_apple_nvme_start_fn start_hw,
    void *ctx,
    bool *hardware_ready)
{
    bool stop_ok;
    int32_t in_flight;

    if (stop_hw == NULL || read_in_flight == NULL || start_hw == NULL ||
        hardware_ready == NULL)
        return false;

    stop_ok = stop_hw(ctx);
    in_flight = read_in_flight(ctx);
    if (!ntasi_apple_nvme_may_start_after_stop(stop_ok, in_flight)) {
        *hardware_ready = false;
        return false;
    }

    *hardware_ready = start_hw(ctx);
    return *hardware_ready;
}

/*
 * Atomically claim an async slot's SRB pointer. Only the caller that
 * transitions slot[tag] from non-NULL to NULL clears the flush flag,
 * releases the tag, and decrements AsyncInFlightCount.
 */
static inline void *
ntasi_apple_nvme_async_claim_slot(
    void *volatile *slots,
    bool *flush_flags,
    uint32_t tag,
    uint32_t slot_count,
    ntasi_apple_nvme_xchg_ptr_fn xchg_ptr,
    ntasi_apple_nvme_release_tag_fn release_tag,
    ntasi_apple_nvme_dec_in_flight_fn dec_in_flight,
    void *ctx,
    bool *out_is_flush)
{
    void *srb;

    if (out_is_flush != NULL)
        *out_is_flush = false;
    if (slots == NULL || xchg_ptr == NULL || tag >= slot_count)
        return NULL;

    srb = xchg_ptr(&slots[tag], NULL);
    if (srb == NULL)
        return NULL;

    if (flush_flags != NULL) {
        if (out_is_flush != NULL)
            *out_is_flush = flush_flags[tag];
        flush_flags[tag] = false;
    }
    if (release_tag != NULL)
        release_tag(ctx, tag);
    if (dec_in_flight != NULL)
        dec_in_flight(ctx);
    return srb;
}

#endif
