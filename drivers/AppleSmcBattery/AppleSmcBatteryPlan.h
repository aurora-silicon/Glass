/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_SMC_BATTERY_PLAN_H
#define NTASI_APPLE_SMC_BATTERY_PLAN_H

/*
 * The poll plan: which SMC keys the miniport reads, at what width, how often,
 * and when a new reading is worth waking Windows for.
 *
 * AppleSmcBatteryCore.c decides what a payload *means*.  This module decides
 * what the driver *does*, and it is separated for the same reason: the parts
 * that can be wrong without crashing are the parts that need host tests.
 * Nothing here has a WDK, MMIO or RTKit dependency.
 *
 * WIDTHS ARE NOT INVENTED HERE.  Every entry carries the width the decoder in
 * AppleSmcBatteryCore.c will accept, and a host test asserts the two agree for
 * every key in both directions.  At run time the driver still asks the SMC
 * (GET_KEY_INFO) for the real width once per session and refuses any key whose
 * firmware width disagrees with the catalogue, rather than reading the number
 * of bytes it wished for.  A firmware that changed one of these widths is a
 * firmware whose meaning we no longer know.
 *
 * NOTHING HERE WRITES.  The catalogue is a closed list of read-only telemetry
 * keys; a host test asserts no charge-control 4CC ever appears in it.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleSmcBatteryCore.h"

/*
 * A key the miniport reads every poll.
 *
 * `required` marks the keys whose absence makes the report unpublishable
 * (NTASI_SMC_BATTERY_FATAL_MASK in the core: cell count, full-charge capacity,
 * remaining charge).  Everything else degrades to a BATTERY_UNKNOWN_* sentinel
 * or to a coarser charge state.
 */
struct ntasi_smc_battery_key {
    char name[5]; /* NUL-terminated 4CC, e.g. "B0FC" */
    uint32_t key; /* big-endian packing, ntasi_smc_key_encode() order */
    uint8_t size; /* the one width AppleSmcBatteryCore.c will accept */
    bool required;
};

/* Number of entries in the poll catalogue. */
size_t ntasi_smc_battery_plan_count(void);

/* Entry `index`, or NULL when out of range. */
const struct ntasi_smc_battery_key *ntasi_smc_battery_plan_at(size_t index);

/* Look a catalogue entry up by packed key, or NULL. */
const struct ntasi_smc_battery_key *
ntasi_smc_battery_plan_find(uint32_t key);

/*
 * True for the charge-state and adapter keys that determine
 * BATTERY_STATUS.PowerState (BSFC, CHCE, CHCC, CHSC, CHNC, CH0R, CHIS, ACSt,
 * AC-i).  Between full catalogue polls while the display is on, the driver
 * probes only this small set at NTASI_SMC_BATTERY_FAST_PROBE_MS so MagSafe
 * and USB-C plug/unplug events reach Windows within ~0.5 s without churning
 * the full 22-key catalogue or writing telemetry to the registry.
 */
#define NTASI_SMC_BATTERY_FAST_PROBE_MS     500u

bool ntasi_smc_battery_key_is_power_state(uint32_t key);

/*
 * Per-slot decision for the 500 ms display-on fast probe.
 *
 * Only power-state keys whose cached width is KNOWN and matches entry->size
 * are read.  UNKNOWN (uncached / transient GET_KEY_INFO failure), ABSENT
 * (optional key unsupported by firmware), and width-mismatched slots return
 * NTASI_SMC_BATTERY_FAST_PROBE_SKIP so the caller continues to the next key
 * instead of forcing an immediate full poll (which would otherwise turn an
 * uncached optional key into a 2 Hz full-poll and registry-write storm).
 */
enum ntasi_smc_battery_fast_probe_action {
    NTASI_SMC_BATTERY_FAST_PROBE_SKIP = 0,
    NTASI_SMC_BATTERY_FAST_PROBE_READ = 1,
};

/*
 * Poll cadence.  There is no notification interrupt on this platform and
 * there must not be one (see AppleSmcBatteryCore.h), so every change Windows
 * ever sees is found by polling.
 *
 * Idle is deliberately slow: each poll is ~22 bounded mailbox round trips
 * against the coprocessor that is also the system PMU, and battery state does
 * not move fast.  It tightens when the numbers are moving (charging) or when
 * being late would matter (low charge), which is the same shape macOS and
 * Linux's power_supply pollers use.
 */
#define NTASI_SMC_BATTERY_POLL_IDLE_MS     30000u
#define NTASI_SMC_BATTERY_POLL_ACTIVE_MS   10000u
#define NTASI_SMC_BATTERY_POLL_LOW_MS       5000u
/* Retry cadence while the report is not publishable or the transport is down.
 * Faster than idle, because this is the state a boot starts in and the battery
 * does not appear until it clears -- but still bounded well away from a spin. */
#define NTASI_SMC_BATTERY_POLL_RETRY_MS     3000u

/* Below this fraction of FullChargedCapacity, poll at the low-charge rate. */
#define NTASI_SMC_BATTERY_LOW_PERCENT 20u

uint32_t ntasi_smc_battery_poll_interval_ms(
    const struct ntasi_smc_battery_report *report, bool publishable);

/*
 * The cadence with the display off.  A SoC sleep in Modern Standby needs every
 * coprocessor quiet, and each pass brings the SMC up again.
 *
 * Ways this goes wrong:
 *   - as fast as with the display on: the SMC and, through its record, the
 *     disk are up every few seconds, and the SoC never sleeps;
 *   - too slow near empty: Windows hears of the critical level too late to
 *     hibernate.  At or below NTASI_SMC_BATTERY_LOW_PERCENT, and while there
 *     is no battery to publish, it stays at the idle rate;
 *   - slower than the staleness limit below: the battery would vanish between
 *     two good passes, so the limit follows the interval in use.
 * The display coming on polls at once, whatever the interval was.
 */
#define NTASI_SMC_BATTERY_POLL_DARK_MS    300000u

uint32_t ntasi_smc_battery_dark_interval_ms(
    const struct ntasi_smc_battery_report *report, bool publishable);

/*
 * True when `next` differs from `previous` in a way Windows must be told
 * about (BatteryClassStatusNotify).  Rate and voltage jitter on their own are
 * deliberately not a notification: they move on every single poll, and waking
 * the whole composite-battery stack 2880 times a day to report a 3 mW change
 * is how a polled battery driver becomes a power regression.
 *
 * `capacity_delta_mwh` is the granularity below which a capacity change is
 * treated as noise.
 */
#define NTASI_SMC_BATTERY_CAPACITY_GRANULARITY_MWH 100u

bool ntasi_smc_battery_status_changed(
    const struct ntasi_smc_battery_report *previous,
    const struct ntasi_smc_battery_report *next,
    uint32_t capacity_delta_mwh);

/*
 * How long a report may go unrefreshed before it stops being an answer.
 *
 * This is the other half of the fail-closed rule.  The gate in
 * AppleSmcBatteryCore.c refuses a report that is INCOMPLETE; this refuses one
 * that is merely OLD, which is the same defect with a delay: a poll loop that
 * stops -- because the SMC link went away, or because it is blocked inside the
 * owning devnode's IOCTL -- leaves a report that was true once and stays on
 * the taskbar forever, updating never.  A frozen charge level and a frozen
 * "plugged in" are exactly the fabricated readings this driver refuses to
 * invent from scratch, arrived at the other way round.
 *
 * Three idle intervals.  With the display on the cadence is at most
 * NTASI_SMC_BATTERY_POLL_IDLE_MS (30 s), so this tolerates two consecutive lost
 * passes and refuses on the third; anything tighter would fire on a single slow
 * SMC round trip, and anything looser leaves a stale battery on screen for
 * longer than a user takes to notice.
 */
#define NTASI_SMC_BATTERY_STALE_LIMIT_MS (3u * NTASI_SMC_BATTERY_POLL_IDLE_MS)

/* The limit while passes come every `interval_ms`: three of them, and never
 * less than the above. */
uint32_t ntasi_smc_battery_stale_limit_ms(uint32_t interval_ms);

/*
 * True when a report last refreshed at `last_good_ms` is too old to present at
 * `now_ms`.  Both are monotonic milliseconds from the same clock.
 *
 *   last_good_ms == 0   no pass has ever refreshed it: stale.
 *   now < last_good     the clock moved backwards; refuse to call that stale,
 *                       because a spurious refusal is a battery that vanishes
 *                       off the taskbar.
 *   limit_ms == 0       staleness disabled (tests only).
 */
bool ntasi_smc_battery_report_is_stale(uint64_t last_good_ms, uint64_t now_ms,
                                       uint32_t limit_ms);

/*
 * What the transport's own status codes say about WHY every poll fails.
 *
 * The battery's whole visible behaviour is binary -- an icon or an X -- so
 * the difference between "the owner is not there", "the owner is too old"
 * and "the owner can never be reached this way" exists ONLY in these codes,
 * and each of the three has a different owner and a different fix.
 *
 * UNROUTABLE is the one this enum exists for, and it was measured, not
 * guessed: on J414s (Windows 26100 ARM64) msgpioclx.sys dispatches
 * IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION to the miniport's
 * CLIENT_ControllerSpecificFunction ONLY for handles that carry a
 * resource-hub connection context (a _CRS GpioIo/GpioInt connection file).
 * A handle opened through the device interface -- which is the only handle
 * this driver can obtain, BAT0's _CRS being empty by design -- is served by
 * the class extension's non-connection dispatch, which completes
 * GET_STATUS/GET_KEY_INFO/READ_KEY with STATUS_INVALID_DEVICE_REQUEST
 * without ever invoking AppleSmcGpio (its ControllerSpecificFunction
 * telemetry does not move, and a user-mode probe of the same interface
 * reproduces the same refusal).  AppleSmcGpio's own handler never returns
 * that status for a well-formed version-2 call, so the code is unambiguous.
 * No battery-side change can clear it; the diagnostic surface has to be
 * served before GpioClx's queues (an AppleSmcGpio-side change) or from a
 * devnode GpioClx does not own.
 */
enum ntasi_smc_battery_link_verdict {
    /* No open has ever succeeded and no status says why: nothing ran yet. */
    NTASI_SMC_BATTERY_LINK_UNTRIED = 0,
    /* The last GET_STATUS round trip was answered. */
    NTASI_SMC_BATTERY_LINK_ANSWERING,
    /* GUID_DEVINTERFACE_APPLE_SMC is not published: AppleSmcGpio.sys is
     * missing or has not started.  Normal early in boot. */
    NTASI_SMC_BATTERY_LINK_OWNER_ABSENT,
    /* STATUS_REVISION_MISMATCH: the installed AppleSmcGpio.sys speaks a
     * different APPLE_SMCGPIO_DIAG_VERSION than this driver. */
    NTASI_SMC_BATTERY_LINK_CONTRACT_SKEW,
    /* STATUS_INVALID_DEVICE_REQUEST from GET_STATUS: GpioClx refused to
     * route the call, and AppleSmcGpio never saw it.  See above. */
    NTASI_SMC_BATTERY_LINK_UNROUTABLE,
    /* Some other failure; the raw statuses carry the detail. */
    NTASI_SMC_BATTERY_LINK_FAILING,
};

/*
 * The three NTSTATUS values the classifier gives a name to, spelled as
 * int32 constants because this module builds with no WDK headers.  Pinned
 * against ntstatus.h by a host test.
 */
#define NTASI_SMC_BATTERY_STATUS_UNSUCCESSFUL           ((int32_t)0xC0000001)
#define NTASI_SMC_BATTERY_STATUS_INVALID_DEVICE_REQUEST ((int32_t)0xC0000010)
#define NTASI_SMC_BATTERY_STATUS_OBJECT_NAME_NOT_FOUND  ((int32_t)0xC0000034)
#define NTASI_SMC_BATTERY_STATUS_REVISION_MISMATCH      ((int32_t)0xC0000059)
#define NTASI_SMC_BATTERY_STATUS_DEVICE_DOES_NOT_EXIST  ((int32_t)0xC00000C0)
#define NTASI_SMC_BATTERY_STATUS_INVALID_DEVICE_STATE   ((int32_t)0xC0000184)
#define NTASI_SMC_BATTERY_STATUS_NOT_FOUND              ((int32_t)0xC0000225)

/* True when GET_KEY_INFO / READ_KEY reported genuine SMC key absence (as
 * opposed to a transient transport, timeout, crash, or session error). */
bool ntasi_smc_battery_status_is_key_not_found(int32_t status);

/* True when a failed READ_KEY against a cached width means the cached width
 * may no longer match firmware (short/mismatched read length or key absent),
 * so that slot should be cleared for GET_KEY_INFO re-verification on the next
 * full poll.  Transient transport errors (e.g. STATUS_IO_TIMEOUT) return
 * false so the cached width survives transient hiccups. */
bool ntasi_smc_battery_read_status_invalidates_width(int32_t status);

#define NTASI_SMC_BATTERY_LINK_REOPEN_FAILURES 3u

/*
 * Update the link's consecutive transport-failure counter after one diagnostic
 * IOCTL.  Genuine key-not-found (STATUS_UNSUCCESSFUL / NOT_FOUND) proves the
 * SMC session answered and must NOT increment consecutive_failures or trigger
 * a link reopen (which would bump SessionEpoch and wipe WidthCache on every
 * poll when optional trailing keys such as CHIS/ACSt/AC-i are absent).
 * Returns true when consecutive_failures has reached the reopen threshold.
 */
bool ntasi_smc_battery_link_record_call_status(uint32_t *consecutive_failures,
                                               int32_t status);

/* -- per-SMC-session-epoch GET_KEY_INFO width cache ------------------------ *
 *
 * The firmware's key table is fixed for the lifetime of an SMC session, so
 * querying GET_KEY_INFO for all 22 keys on every 30 s poll doubles SMC mailbox
 * traffic needlessly.  Cache each key's firmware-declared width per session
 * epoch and invalidate the entire cache whenever the transport reopens or the
 * SMC session bounces (D0Exit, shmem address change, SessionUp drop/crash).
 *
 * Invariants:
 *  - Present keys (both matching and mismatched widths) cache KNOWN(width) so
 *    mismatched widths remain refused fail-closed without extra RTTs.
 *  - Genuinely absent optional keys cache ABSENT; required keys stay UNKNOWN
 *    so transient boot anomalies never permanently hide the battery.
 *  - Transient transport errors never populate the cache.
 */
#define NTASI_SMC_BATTERY_WIDTH_CACHE_SLOTS 32u

enum ntasi_smc_battery_width_state {
    NTASI_SMC_BATTERY_WIDTH_UNKNOWN = 0,
    NTASI_SMC_BATTERY_WIDTH_KNOWN = 1,
    NTASI_SMC_BATTERY_WIDTH_ABSENT = 2,
};

struct ntasi_smc_battery_width_entry {
    uint8_t state;
    uint8_t width;
};

struct ntasi_smc_battery_width_cache {
    uint32_t epoch;
    bool epoch_valid;
    struct ntasi_smc_battery_width_entry
        slots[NTASI_SMC_BATTERY_WIDTH_CACHE_SLOTS];
};

void ntasi_smc_battery_width_cache_init(
    struct ntasi_smc_battery_width_cache *cache);

void ntasi_smc_battery_width_cache_invalidate(
    struct ntasi_smc_battery_width_cache *cache);

/* Align cache to `epoch`; clears all slots and returns true when changed. */
bool ntasi_smc_battery_width_cache_sync_epoch(
    struct ntasi_smc_battery_width_cache *cache, uint32_t epoch);

enum ntasi_smc_battery_width_state ntasi_smc_battery_width_cache_get(
    const struct ntasi_smc_battery_width_cache *cache, size_t index,
    uint8_t *width_out);

void ntasi_smc_battery_width_cache_set_known(
    struct ntasi_smc_battery_width_cache *cache, size_t index, uint8_t width);

void ntasi_smc_battery_width_cache_set_absent(
    struct ntasi_smc_battery_width_cache *cache, size_t index, bool required);

void ntasi_smc_battery_width_cache_clear_slot(
    struct ntasi_smc_battery_width_cache *cache, size_t index);

enum ntasi_smc_battery_fast_probe_action
ntasi_smc_battery_fast_probe_slot_action(
    enum ntasi_smc_battery_width_state width_state,
    uint8_t cached_width,
    const struct ntasi_smc_battery_key *entry);

/*
 * Classify the link's recorded statuses.  `open_count` is how many opens have
 * ever succeeded, `open_status` / `query_status` are the last open and
 * GET_STATUS results, exactly as APPLE_SMC_BATTERY_LINK keeps them.
 */
enum ntasi_smc_battery_link_verdict
ntasi_smc_battery_link_classify(uint32_t open_count, int32_t open_status,
                                int32_t query_status);

/*
 * Per-key read outcome, recorded so the driver can report *why* it refused to
 * publish a battery instead of just failing quietly.  Every field is a count
 * over one poll pass.
 */
struct ntasi_smc_battery_poll_stats {
    uint32_t attempted;
    uint32_t decoded;      /* read and accepted by the core's decoder */
    uint32_t unreadable;   /* transport refused the key */
    uint32_t width_refused;/* firmware width disagreed with the catalogue */
    uint32_t required_missing;
};

void ntasi_smc_battery_poll_stats_init(
    struct ntasi_smc_battery_poll_stats *stats);

/*
 * Record one key's outcome.  `ok` is the transport result, `firmware_size` is
 * what GET_KEY_INFO reported (0 when it was not consulted), `accepted` is what
 * ntasi_smc_battery_ingest() returned.  Keeps the bookkeeping in one place so
 * the driver's poll loop stays a straight line.
 */
void ntasi_smc_battery_poll_stats_record(
    struct ntasi_smc_battery_poll_stats *stats,
    const struct ntasi_smc_battery_key *entry, bool ok, uint8_t firmware_size,
    bool accepted);

#endif
