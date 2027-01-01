/* SPDX-License-Identifier: MIT */

#include "AppleSmcBatteryPlan.h"

#include <string.h>

#define SMC_KEY4(a, b, c, d)                              \
    (((uint32_t)(unsigned char)(a) << 24) |               \
     ((uint32_t)(unsigned char)(b) << 16) |               \
     ((uint32_t)(unsigned char)(c) << 8) |                \
     ((uint32_t)(unsigned char)(d)))

#define PLAN_KEY(a, b, c, d, width, req)                                     \
    { { (a), (b), (c), (d), '\0' }, SMC_KEY4((a), (b), (c), (d)), (width),   \
      (req) }

/*
 * Read order matters only for legibility; the decoder is order-independent.
 * Grouped as identity, capacity, instantaneous, time, charge state, adapter,
 * matching the table in drivers/AppleSmcBattery/README.md section 3.
 *
 * Every width here is the width AppleSmcBatteryCore.c's ingest switch accepts,
 * and AppleSmcBatteryPlanTests.c asserts that correspondence key by key so a
 * change to one file cannot silently outrun the other.
 */
static const struct ntasi_smc_battery_key plan[] = {
    /* identity -- BNCB is the mAh->mWh scale, so without it nothing is
     * publishable (macsmc-power.c:1017-1018). */
    PLAN_KEY('B', 'N', 'C', 'B', 1, true),
    PLAN_KEY('B', '0', 'C', 'T', 2, false),
    PLAN_KEY('B', 'B', 'A', 'D', 1, false),

    /* capacity */
    PLAN_KEY('B', '0', 'D', 'C', 2, false),
    PLAN_KEY('B', '0', 'F', 'C', 2, true),
    PLAN_KEY('B', '0', 'R', 'M', 2, true),

    /* instantaneous */
    PLAN_KEY('B', '0', 'A', 'V', 2, false),
    PLAN_KEY('B', '0', 'A', 'C', 2, false),
    PLAN_KEY('B', '0', 'A', 'P', 4, false),
    PLAN_KEY('B', '0', 'A', 'T', 2, false),
    PLAN_KEY('B', 'I', 'T', 'V', 2, false),

    /* time */
    PLAN_KEY('B', '0', 'T', 'E', 2, false),
    PLAN_KEY('B', '0', 'T', 'F', 2, false),

    /* charge state (macsmc_battery_get_status, :190-297) */
    PLAN_KEY('B', 'S', 'F', 'C', 1, false),
    PLAN_KEY('C', 'H', 'C', 'E', 1, false),
    PLAN_KEY('C', 'H', 'C', 'C', 1, false),
    PLAN_KEY('C', 'H', 'S', 'C', 1, false),
    PLAN_KEY('C', 'H', 'N', 'C', 8, false),
    PLAN_KEY('C', 'H', '0', 'R', 4, false),

    /* adapter */
    PLAN_KEY('C', 'H', 'I', 'S', 4, false),
    PLAN_KEY('A', 'C', 'S', 't', 4, false),
    PLAN_KEY('A', 'C', '-', 'i', 2, false),
};

_Static_assert(sizeof(plan) / sizeof(plan[0]) <=
                   NTASI_SMC_BATTERY_WIDTH_CACHE_SLOTS,
               "width cache slot table smaller than battery poll plan");

size_t ntasi_smc_battery_plan_count(void)
{
    return sizeof(plan) / sizeof(plan[0]);
}

const struct ntasi_smc_battery_key *ntasi_smc_battery_plan_at(size_t index)
{
    if (index >= ntasi_smc_battery_plan_count())
        return NULL;
    return &plan[index];
}

const struct ntasi_smc_battery_key *ntasi_smc_battery_plan_find(uint32_t key)
{
    size_t index;

    for (index = 0; index < ntasi_smc_battery_plan_count(); index++) {
        if (plan[index].key == key)
            return &plan[index];
    }
    return NULL;
}

bool ntasi_smc_battery_key_is_power_state(uint32_t key)
{
    switch (key) {
    case SMC_KEY4('B', 'S', 'F', 'C'):
    case SMC_KEY4('C', 'H', 'C', 'E'):
    case SMC_KEY4('C', 'H', 'C', 'C'):
    case SMC_KEY4('C', 'H', 'S', 'C'):
    case SMC_KEY4('C', 'H', 'N', 'C'):
    case SMC_KEY4('C', 'H', '0', 'R'):
    case SMC_KEY4('C', 'H', 'I', 'S'):
    case SMC_KEY4('A', 'C', 'S', 't'):
    case SMC_KEY4('A', 'C', '-', 'i'):
        return true;
    default:
        return false;
    }
}

uint32_t ntasi_smc_battery_poll_interval_ms(
    const struct ntasi_smc_battery_report *report, bool publishable)
{
    uint32_t full;
    uint32_t threshold;

    /*
     * Not publishable means the battery is not registered with Windows at all
     * yet.  That is the state every boot starts in, and it is the one state
     * where polling faster is worth it: the transport may simply not have come
     * up yet, and until it does there is no battery on the taskbar.
     */
    if (report == NULL || !publishable)
        return NTASI_SMC_BATTERY_POLL_RETRY_MS;

    full = report->full_charged_capacity_mwh;
    if (full != 0u && full != NTASI_BATTERY_UNKNOWN_CAPACITY &&
        report->capacity_mwh != NTASI_BATTERY_UNKNOWN_CAPACITY) {
        /* Computed in the wide direction so a ~70 Wh pack (70e6 uWh is not in
         * play here -- mWh keeps this comfortably inside 32 bits) cannot
         * overflow the percentage. */
        threshold = full / 100u * NTASI_SMC_BATTERY_LOW_PERCENT;
        if (report->capacity_mwh <= threshold)
            return NTASI_SMC_BATTERY_POLL_LOW_MS;
    }

    if ((report->power_state & NTASI_BATTERY_CHARGING) != 0u)
        return NTASI_SMC_BATTERY_POLL_ACTIVE_MS;

    return NTASI_SMC_BATTERY_POLL_IDLE_MS;
}

uint32_t ntasi_smc_battery_dark_interval_ms(
    const struct ntasi_smc_battery_report *report, bool publishable)
{
    switch (ntasi_smc_battery_poll_interval_ms(report, publishable)) {
    case NTASI_SMC_BATTERY_POLL_RETRY_MS:
    case NTASI_SMC_BATTERY_POLL_LOW_MS:
        return NTASI_SMC_BATTERY_POLL_IDLE_MS;
    default:
        return NTASI_SMC_BATTERY_POLL_DARK_MS;
    }
}

uint32_t ntasi_smc_battery_stale_limit_ms(uint32_t interval_ms)
{
    if (interval_ms <= NTASI_SMC_BATTERY_POLL_IDLE_MS)
        return NTASI_SMC_BATTERY_STALE_LIMIT_MS;
    return interval_ms > UINT32_MAX / 3u ? UINT32_MAX : 3u * interval_ms;
}

static uint32_t abs_diff_u32(uint32_t a, uint32_t b)
{
    return a > b ? a - b : b - a;
}

bool ntasi_smc_battery_status_changed(
    const struct ntasi_smc_battery_report *previous,
    const struct ntasi_smc_battery_report *next,
    uint32_t capacity_delta_mwh)
{
    if (previous == NULL || next == NULL)
        return true;

    /* Any PowerState bit -- ON_LINE, CHARGING, DISCHARGING, CRITICAL -- is a
     * user-visible state transition and is always worth a notification. */
    if (previous->power_state != next->power_state)
        return true;

    /*
     * A transition into or out of "unknown" is a real change even when the
     * numeric delta is small, because Windows renders the two differently.
     */
    if ((previous->capacity_mwh == NTASI_BATTERY_UNKNOWN_CAPACITY) !=
        (next->capacity_mwh == NTASI_BATTERY_UNKNOWN_CAPACITY))
        return true;
    if (next->capacity_mwh == NTASI_BATTERY_UNKNOWN_CAPACITY)
        return false;

    /* FullChargedCapacity moving means the percentage moved even if the
     * absolute charge did not. */
    if (previous->full_charged_capacity_mwh !=
        next->full_charged_capacity_mwh)
        return true;

    return abs_diff_u32(previous->capacity_mwh, next->capacity_mwh) >=
           capacity_delta_mwh;
}

bool ntasi_smc_battery_report_is_stale(uint64_t last_good_ms, uint64_t now_ms,
                                       uint32_t limit_ms)
{
    if (limit_ms == 0u)
        return false;
    /* Never refreshed.  Distinct from "refreshed at time zero": the driver
     * takes its first timestamp after its first successful pass, so zero can
     * only mean there has not been one. */
    if (last_good_ms == 0u)
        return true;
    if (now_ms < last_good_ms)
        return false;
    return (now_ms - last_good_ms) > (uint64_t)limit_ms;
}

enum ntasi_smc_battery_link_verdict
ntasi_smc_battery_link_classify(uint32_t open_count, int32_t open_status,
                                int32_t query_status)
{
    /*
     * The query-derived verdicts win over the open-derived ones: a query
     * status can only have been produced through an open that succeeded, so
     * it is the later and more specific observation.  UNROUTABLE is checked
     * first because it is the verdict with no battery-side fix -- see the
     * header for the measured GpioClx routing behaviour behind it.
     */
    if (query_status == NTASI_SMC_BATTERY_STATUS_INVALID_DEVICE_REQUEST)
        return NTASI_SMC_BATTERY_LINK_UNROUTABLE;
    if (query_status == NTASI_SMC_BATTERY_STATUS_REVISION_MISMATCH)
        return NTASI_SMC_BATTERY_LINK_CONTRACT_SKEW;
    if (open_status == NTASI_SMC_BATTERY_STATUS_DEVICE_DOES_NOT_EXIST)
        return NTASI_SMC_BATTERY_LINK_OWNER_ABSENT;
    if (open_status != 0)
        return NTASI_SMC_BATTERY_LINK_FAILING;
    if (open_count == 0u)
        return NTASI_SMC_BATTERY_LINK_UNTRIED;
    if (query_status != 0)
        return NTASI_SMC_BATTERY_LINK_FAILING;
    return NTASI_SMC_BATTERY_LINK_ANSWERING;
}

void ntasi_smc_battery_poll_stats_init(
    struct ntasi_smc_battery_poll_stats *stats)
{
    if (stats == NULL)
        return;
    memset(stats, 0, sizeof(*stats));
}

void ntasi_smc_battery_poll_stats_record(
    struct ntasi_smc_battery_poll_stats *stats,
    const struct ntasi_smc_battery_key *entry, bool ok, uint8_t firmware_size,
    bool accepted)
{
    if (stats == NULL || entry == NULL)
        return;

    stats->attempted++;
    if (accepted) {
        stats->decoded++;
        return;
    }

    if (!ok)
        stats->unreadable++;
    else if (firmware_size != 0u && firmware_size != entry->size)
        stats->width_refused++;
    else
        stats->unreadable++;

    if (entry->required)
        stats->required_missing++;
}

bool ntasi_smc_battery_status_is_key_not_found(int32_t status)
{
    return status == NTASI_SMC_BATTERY_STATUS_UNSUCCESSFUL ||
           status == NTASI_SMC_BATTERY_STATUS_OBJECT_NAME_NOT_FOUND ||
           status == NTASI_SMC_BATTERY_STATUS_NOT_FOUND;
}

bool ntasi_smc_battery_read_status_invalidates_width(int32_t status)
{
    return status == NTASI_SMC_BATTERY_STATUS_INVALID_DEVICE_STATE ||
           ntasi_smc_battery_status_is_key_not_found(status);
}

bool ntasi_smc_battery_link_record_call_status(uint32_t *consecutive_failures,
                                               int32_t status)
{
    if (consecutive_failures == NULL)
        return false;
    if (status >= 0) {
        *consecutive_failures = 0u;
        return false;
    }
    if (ntasi_smc_battery_status_is_key_not_found(status))
        return *consecutive_failures >= NTASI_SMC_BATTERY_LINK_REOPEN_FAILURES;
    if (*consecutive_failures < UINT32_MAX)
        (*consecutive_failures)++;
    return *consecutive_failures >= NTASI_SMC_BATTERY_LINK_REOPEN_FAILURES;
}

void ntasi_smc_battery_width_cache_init(
    struct ntasi_smc_battery_width_cache *cache)
{
    if (cache == NULL)
        return;
    memset(cache, 0, sizeof(*cache));
}

void ntasi_smc_battery_width_cache_invalidate(
    struct ntasi_smc_battery_width_cache *cache)
{
    if (cache == NULL)
        return;
    memset(cache->slots, 0, sizeof(cache->slots));
    cache->epoch_valid = false;
}

bool ntasi_smc_battery_width_cache_sync_epoch(
    struct ntasi_smc_battery_width_cache *cache, uint32_t epoch)
{
    if (cache == NULL)
        return false;
    if (cache->epoch_valid && cache->epoch == epoch)
        return false;
    memset(cache->slots, 0, sizeof(cache->slots));
    cache->epoch = epoch;
    cache->epoch_valid = true;
    return true;
}

enum ntasi_smc_battery_width_state ntasi_smc_battery_width_cache_get(
    const struct ntasi_smc_battery_width_cache *cache, size_t index,
    uint8_t *width_out)
{
    enum ntasi_smc_battery_width_state state;

    if (width_out != NULL)
        *width_out = 0u;
    if (cache == NULL || !cache->epoch_valid ||
        index >= NTASI_SMC_BATTERY_WIDTH_CACHE_SLOTS)
        return NTASI_SMC_BATTERY_WIDTH_UNKNOWN;

    state = (enum ntasi_smc_battery_width_state)cache->slots[index].state;
    if (state == NTASI_SMC_BATTERY_WIDTH_KNOWN) {
        if (cache->slots[index].width == 0u)
            return NTASI_SMC_BATTERY_WIDTH_UNKNOWN;
        if (width_out != NULL)
            *width_out = cache->slots[index].width;
        return NTASI_SMC_BATTERY_WIDTH_KNOWN;
    }
    if (state == NTASI_SMC_BATTERY_WIDTH_ABSENT)
        return NTASI_SMC_BATTERY_WIDTH_ABSENT;
    return NTASI_SMC_BATTERY_WIDTH_UNKNOWN;
}

void ntasi_smc_battery_width_cache_set_known(
    struct ntasi_smc_battery_width_cache *cache, size_t index, uint8_t width)
{
    if (cache == NULL || !cache->epoch_valid ||
        index >= NTASI_SMC_BATTERY_WIDTH_CACHE_SLOTS)
        return;
    if (width == 0u) {
        cache->slots[index].state = (uint8_t)NTASI_SMC_BATTERY_WIDTH_UNKNOWN;
        cache->slots[index].width = 0u;
        return;
    }
    cache->slots[index].state = (uint8_t)NTASI_SMC_BATTERY_WIDTH_KNOWN;
    cache->slots[index].width = width;
}

void ntasi_smc_battery_width_cache_set_absent(
    struct ntasi_smc_battery_width_cache *cache, size_t index, bool required)
{
    if (cache == NULL || !cache->epoch_valid ||
        index >= NTASI_SMC_BATTERY_WIDTH_CACHE_SLOTS || required)
        return;
    cache->slots[index].state = (uint8_t)NTASI_SMC_BATTERY_WIDTH_ABSENT;
    cache->slots[index].width = 0u;
}

void ntasi_smc_battery_width_cache_clear_slot(
    struct ntasi_smc_battery_width_cache *cache, size_t index)
{
    if (cache == NULL || index >= NTASI_SMC_BATTERY_WIDTH_CACHE_SLOTS)
        return;
    cache->slots[index].state = (uint8_t)NTASI_SMC_BATTERY_WIDTH_UNKNOWN;
    cache->slots[index].width = 0u;
}

enum ntasi_smc_battery_fast_probe_action
ntasi_smc_battery_fast_probe_slot_action(
    enum ntasi_smc_battery_width_state width_state,
    uint8_t cached_width,
    const struct ntasi_smc_battery_key *entry)
{
    if (entry == NULL || !ntasi_smc_battery_key_is_power_state(entry->key))
        return NTASI_SMC_BATTERY_FAST_PROBE_SKIP;
    if (width_state != NTASI_SMC_BATTERY_WIDTH_KNOWN ||
        cached_width != entry->size)
        return NTASI_SMC_BATTERY_FAST_PROBE_SKIP;
    return NTASI_SMC_BATTERY_FAST_PROBE_READ;
}
