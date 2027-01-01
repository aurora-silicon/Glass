/* SPDX-License-Identifier: MIT */

/*
 * Host tests for the battery miniport's poll plan.
 *
 * The plan is the part of the driver that decides *what it does*: which keys
 * it reads, at what width, how often, and when it wakes Windows.  None of that
 * can crash a machine, which is exactly why it needs tests -- a plan that is
 * quietly wrong produces a battery that is quietly wrong.
 *
 * The load-bearing test here is the catalogue/decoder agreement, checked in
 * both directions: every catalogue width is a width AppleSmcBatteryCore.c
 * accepts, and (over a generous 4CC alphabet) every key the decoder accepts is
 * in the catalogue.  A key added to one file and forgotten in the other is the
 * failure this suite exists to catch.
 */

#include "../AppleSmcBatteryPlan.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            failures++;                                                      \
        }                                                                    \
    } while (0)

/* -- catalogue <-> decoder agreement -------------------------------------- */

static void test_every_catalogue_width_is_the_decoder_width(void)
{
    uint8_t raw[16];
    size_t index;

    memset(raw, 0x5A, sizeof(raw));
    CHECK(ntasi_smc_battery_plan_count() > 0);

    for (index = 0; index < ntasi_smc_battery_plan_count(); index++) {
        const struct ntasi_smc_battery_key *entry =
            ntasi_smc_battery_plan_at(index);
        struct ntasi_smc_battery_sample sample;
        unsigned width;

        CHECK(entry != NULL);
        if (entry == NULL)
            continue;

        /* The catalogued width is accepted. */
        ntasi_smc_battery_sample_init(&sample);
        CHECK(ntasi_smc_battery_ingest(&sample, entry->key, raw, entry->size));

        /* Every other width in 1..8 is refused, not truncated or padded. */
        for (width = 1; width <= 8; width++) {
            if (width == entry->size)
                continue;
            ntasi_smc_battery_sample_init(&sample);
            CHECK(!ntasi_smc_battery_ingest(&sample, entry->key, raw,
                                            (uint8_t)width));
        }

        /* The 4CC text and the packed key are the same key. */
        CHECK(entry->name[4] == '\0');
        CHECK(entry->key ==
              (((uint32_t)(unsigned char)entry->name[0] << 24) |
               ((uint32_t)(unsigned char)entry->name[1] << 16) |
               ((uint32_t)(unsigned char)entry->name[2] << 8) |
               ((uint32_t)(unsigned char)entry->name[3])));
        CHECK(ntasi_smc_battery_plan_find(entry->key) == entry);
    }

    CHECK(ntasi_smc_battery_plan_at(ntasi_smc_battery_plan_count()) == NULL);
}

/*
 * The reverse direction.  A brute force over the whole 4CC space would be 81M
 * keys; over the alphabet the SMC battery family actually draws from -- plus
 * the characters of "#KEY" and a couple of near misses -- it is 160k, which is
 * fast even under ASan and still covers every key either file could plausibly
 * grow.  Anything the decoder accepts must be something the driver knows to
 * read; otherwise the key exists only in the decoder and is never populated.
 */
static void test_decoder_accepts_nothing_outside_the_catalogue(void)
{
    static const char alphabet[] = {
        'A', 'B', 'C', 'D', 'E', 'F', 'H', 'I', 'K', 'M', 'N', 'P',
        'R', 'S', 'T', 'V', 'W', 'Y', '0', '1', '-', '#', 'c', 'i',
        't',
    };
    const size_t alphabet_size = sizeof(alphabet) / sizeof(alphabet[0]);
    static const uint8_t widths[] = { 1, 2, 4, 8 };
    uint8_t raw[16];
    size_t a, b, c, d, w;
    size_t accepted = 0;

    memset(raw, 0x11, sizeof(raw));

    for (a = 0; a < alphabet_size; a++)
    for (b = 0; b < alphabet_size; b++)
    for (c = 0; c < alphabet_size; c++)
    for (d = 0; d < alphabet_size; d++) {
        uint32_t key = ((uint32_t)(unsigned char)alphabet[a] << 24) |
                       ((uint32_t)(unsigned char)alphabet[b] << 16) |
                       ((uint32_t)(unsigned char)alphabet[c] << 8) |
                       ((uint32_t)(unsigned char)alphabet[d]);

        for (w = 0; w < sizeof(widths) / sizeof(widths[0]); w++) {
            struct ntasi_smc_battery_sample sample;
            const struct ntasi_smc_battery_key *entry;

            ntasi_smc_battery_sample_init(&sample);
            if (!ntasi_smc_battery_ingest(&sample, key, raw, widths[w]))
                continue;
            accepted++;
            entry = ntasi_smc_battery_plan_find(key);
            CHECK(entry != NULL);
            if (entry != NULL)
                CHECK(entry->size == widths[w]);
        }
    }

    /* Sanity: the sweep really did reach the catalogue. */
    CHECK(accepted == ntasi_smc_battery_plan_count());
}

/* -- read-only by construction -------------------------------------------- */

static void test_no_charge_control_key_is_ever_polled(void)
{
    /* Every key that changes real power hardware, plus the SMC GPIO family
     * (which drives reset lines) and the notification-arming key.  Battery
     * *reporting* needs no write and no side-effecting read. */
    static const char *const forbidden[] = {
        "CH0I", "CH0C", "CHTE", "CH0B", "CH0K", "CHWA", "CHLS", "NTAP",
        "BCF0", "CH0J", "CH0P",
    };
    size_t i, index;

    for (i = 0; i < sizeof(forbidden) / sizeof(forbidden[0]); i++) {
        uint32_t key = ((uint32_t)(unsigned char)forbidden[i][0] << 24) |
                       ((uint32_t)(unsigned char)forbidden[i][1] << 16) |
                       ((uint32_t)(unsigned char)forbidden[i][2] << 8) |
                       ((uint32_t)(unsigned char)forbidden[i][3]);
        CHECK(ntasi_smc_battery_plan_find(key) == NULL);
    }

    /* And no SMC GPIO pin key ("gP%02x") can appear either. */
    for (index = 0; index < ntasi_smc_battery_plan_count(); index++) {
        const struct ntasi_smc_battery_key *entry =
            ntasi_smc_battery_plan_at(index);
        CHECK(entry->name[0] != 'g' || entry->name[1] != 'P');
    }
}

/* -- the required set is exactly the fatal set ---------------------------- */

static void fill_full_sample(struct ntasi_smc_battery_sample *sample,
                             uint32_t skip_key)
{
    static const uint8_t payload[8] = { 0x10, 0x00, 0, 0, 0, 0, 0, 0 };
    size_t index;

    ntasi_smc_battery_sample_init(sample);
    for (index = 0; index < ntasi_smc_battery_plan_count(); index++) {
        const struct ntasi_smc_battery_key *entry =
            ntasi_smc_battery_plan_at(index);
        uint8_t raw[8];

        if (entry->key == skip_key)
            continue;
        memcpy(raw, payload, sizeof(raw));
        /* BNCB is a cell count: 3 for a J414s pack (docs/j414s-battery-power
         * .md section 3).  0x10 would be refused as an implausible scale. */
        if (strcmp(entry->name, "BNCB") == 0)
            raw[0] = 3;
        (void)ntasi_smc_battery_ingest(sample, entry->key, raw, entry->size);
    }
}

static void test_required_keys_are_exactly_the_unpublishable_ones(void)
{
    struct ntasi_smc_battery_sample sample;
    struct ntasi_smc_battery_report report;
    size_t index;
    size_t required_count = 0;

    /* Baseline: with everything present the report publishes. */
    fill_full_sample(&sample, 0);
    ntasi_smc_battery_derive(&sample, &report);
    CHECK(ntasi_smc_battery_report_is_publishable(&report));

    for (index = 0; index < ntasi_smc_battery_plan_count(); index++) {
        const struct ntasi_smc_battery_key *entry =
            ntasi_smc_battery_plan_at(index);
        bool publishable;

        fill_full_sample(&sample, entry->key);
        ntasi_smc_battery_derive(&sample, &report);
        publishable = ntasi_smc_battery_report_is_publishable(&report);

        /* required <=> dropping this key alone makes the report
         * unpublishable.  This is what stops the catalogue's `required` flag
         * from drifting away from NTASI_SMC_BATTERY_FATAL_MASK. */
        CHECK(entry->required == !publishable);
        if (entry->required)
            required_count++;
    }
    CHECK(required_count == 3); /* BNCB, B0FC, B0RM */
}

/* -- poll cadence ---------------------------------------------------------- */

static void test_poll_interval_policy(void)
{
    struct ntasi_smc_battery_report report;

    memset(&report, 0, sizeof(report));
    report.full_charged_capacity_mwh = 70000;
    report.capacity_mwh = 50000;

    /* Not publishable: retry fast, because until it clears there is no
     * battery on the taskbar at all. */
    CHECK(ntasi_smc_battery_poll_interval_ms(&report, false) ==
          NTASI_SMC_BATTERY_POLL_RETRY_MS);
    CHECK(ntasi_smc_battery_poll_interval_ms(NULL, true) ==
          NTASI_SMC_BATTERY_POLL_RETRY_MS);

    /* Idle: discharging, comfortably charged. */
    report.power_state = NTASI_BATTERY_DISCHARGING;
    CHECK(ntasi_smc_battery_poll_interval_ms(&report, true) ==
          NTASI_SMC_BATTERY_POLL_IDLE_MS);

    /* Charging tightens the cadence. */
    report.power_state = NTASI_BATTERY_POWER_ON_LINE | NTASI_BATTERY_CHARGING;
    CHECK(ntasi_smc_battery_poll_interval_ms(&report, true) ==
          NTASI_SMC_BATTERY_POLL_ACTIVE_MS);

    /* Low charge wins over charging: being late matters most here. */
    report.capacity_mwh = 14000; /* exactly 20% of 70000 */
    CHECK(ntasi_smc_battery_poll_interval_ms(&report, true) ==
          NTASI_SMC_BATTERY_POLL_LOW_MS);
    report.capacity_mwh = 1000;
    report.power_state = NTASI_BATTERY_DISCHARGING;
    CHECK(ntasi_smc_battery_poll_interval_ms(&report, true) ==
          NTASI_SMC_BATTERY_POLL_LOW_MS);

    /* Unknown capacity cannot be compared to a threshold; fall through. */
    report.capacity_mwh = NTASI_BATTERY_UNKNOWN_CAPACITY;
    CHECK(ntasi_smc_battery_poll_interval_ms(&report, true) ==
          NTASI_SMC_BATTERY_POLL_IDLE_MS);

    /* No interval is ever zero: a zero-period timer is a spin against the
     * coprocessor that is also the system PMU. */
    CHECK(NTASI_SMC_BATTERY_POLL_RETRY_MS > 0);
    CHECK(NTASI_SMC_BATTERY_POLL_LOW_MS > 0);
    CHECK(NTASI_SMC_BATTERY_POLL_ACTIVE_MS > 0);
    CHECK(NTASI_SMC_BATTERY_POLL_IDLE_MS > 0);
}

/* With the display off: slow, but not where being late matters, and never
 * slower than the staleness limit that goes with it. */
static void test_dark_interval_policy(void)
{
    struct ntasi_smc_battery_report report;

    memset(&report, 0, sizeof(report));
    report.full_charged_capacity_mwh = 70000;
    report.capacity_mwh = 50000;
    report.power_state = NTASI_BATTERY_DISCHARGING;
    CHECK(ntasi_smc_battery_dark_interval_ms(&report, true) ==
          NTASI_SMC_BATTERY_POLL_DARK_MS);
    report.power_state = NTASI_BATTERY_POWER_ON_LINE | NTASI_BATTERY_CHARGING;
    CHECK(ntasi_smc_battery_dark_interval_ms(&report, true) ==
          NTASI_SMC_BATTERY_POLL_DARK_MS);
    report.capacity_mwh = 14000; /* exactly 20% */
    CHECK(ntasi_smc_battery_dark_interval_ms(&report, true) ==
          NTASI_SMC_BATTERY_POLL_IDLE_MS);
    report.capacity_mwh = 50000;
    CHECK(ntasi_smc_battery_dark_interval_ms(&report, false) ==
          NTASI_SMC_BATTERY_POLL_IDLE_MS);
    CHECK(ntasi_smc_battery_dark_interval_ms(NULL, true) ==
          NTASI_SMC_BATTERY_POLL_IDLE_MS);

    CHECK(ntasi_smc_battery_stale_limit_ms(0) ==
          NTASI_SMC_BATTERY_STALE_LIMIT_MS);
    CHECK(ntasi_smc_battery_stale_limit_ms(NTASI_SMC_BATTERY_POLL_LOW_MS) ==
          NTASI_SMC_BATTERY_STALE_LIMIT_MS);
    CHECK(ntasi_smc_battery_stale_limit_ms(NTASI_SMC_BATTERY_POLL_IDLE_MS) ==
          NTASI_SMC_BATTERY_STALE_LIMIT_MS);
    CHECK(ntasi_smc_battery_stale_limit_ms(NTASI_SMC_BATTERY_POLL_DARK_MS) ==
          3u * NTASI_SMC_BATTERY_POLL_DARK_MS);
    CHECK(ntasi_smc_battery_stale_limit_ms(UINT32_MAX) == UINT32_MAX);
}

/* -- notification policy --------------------------------------------------- */

static void test_status_change_policy(void)
{
    struct ntasi_smc_battery_report previous;
    struct ntasi_smc_battery_report next;
    const uint32_t granularity = NTASI_SMC_BATTERY_CAPACITY_GRANULARITY_MWH;

    memset(&previous, 0, sizeof(previous));
    previous.power_state = NTASI_BATTERY_DISCHARGING;
    previous.capacity_mwh = 50000;
    previous.full_charged_capacity_mwh = 70000;
    previous.voltage_mv = 11400;
    previous.rate_mw = -8000;
    next = previous;

    /* Identical reading: no notification. */
    CHECK(!ntasi_smc_battery_status_changed(&previous, &next, granularity));

    /* Rate and voltage jitter alone: still no notification.  These move on
     * every poll and would wake the composite battery stack constantly. */
    next.rate_mw = -8123;
    next.voltage_mv = 11390;
    CHECK(!ntasi_smc_battery_status_changed(&previous, &next, granularity));

    /* A sub-granularity capacity change is noise. */
    next = previous;
    next.capacity_mwh = previous.capacity_mwh - (granularity - 1u);
    CHECK(!ntasi_smc_battery_status_changed(&previous, &next, granularity));

    /* At granularity it is real. */
    next.capacity_mwh = previous.capacity_mwh - granularity;
    CHECK(ntasi_smc_battery_status_changed(&previous, &next, granularity));

    /* Any PowerState bit change is always reported. */
    next = previous;
    next.power_state |= NTASI_BATTERY_POWER_ON_LINE;
    CHECK(ntasi_smc_battery_status_changed(&previous, &next, granularity));
    next = previous;
    next.power_state = NTASI_BATTERY_DISCHARGING | NTASI_BATTERY_CRITICAL;
    CHECK(ntasi_smc_battery_status_changed(&previous, &next, granularity));

    /* FullChargedCapacity moving changes the percentage even at constant
     * charge. */
    next = previous;
    next.full_charged_capacity_mwh = 69000;
    CHECK(ntasi_smc_battery_status_changed(&previous, &next, granularity));

    /* Crossing into and out of "unknown" is a real, renderable change. */
    next = previous;
    next.capacity_mwh = NTASI_BATTERY_UNKNOWN_CAPACITY;
    CHECK(ntasi_smc_battery_status_changed(&previous, &next, granularity));
    CHECK(ntasi_smc_battery_status_changed(&next, &previous, granularity));
    /* Unknown to unknown is not. */
    CHECK(!ntasi_smc_battery_status_changed(&next, &next, granularity));

    /* A missing baseline always notifies: the first reading is news. */
    CHECK(ntasi_smc_battery_status_changed(NULL, &next, granularity));
    CHECK(ntasi_smc_battery_status_changed(&previous, NULL, granularity));
}

/* -- staleness ------------------------------------------------------------- *
 *
 * The other half of the fail-closed rule, and the one that answers the live
 * defect this was written for: the charger came out and Windows kept showing
 * the old state.  A report that stopped being refreshed is a fabricated
 * reading arrived at slowly, and this predicate is what refuses it.
 */

static void test_staleness_policy(void)
{
    const uint32_t limit = NTASI_SMC_BATTERY_STALE_LIMIT_MS;

    /* Never refreshed is stale, and is distinguishable from "refreshed at
     * time zero" only because the driver never stamps zero on success. */
    CHECK(ntasi_smc_battery_report_is_stale(0, 0, limit));
    CHECK(ntasi_smc_battery_report_is_stale(0, 1000000, limit));

    /* Fresh, and still fresh exactly at the limit: the rule is "older than",
     * so a poll that lands on the deadline does not drop the battery. */
    CHECK(!ntasi_smc_battery_report_is_stale(1000, 1000, limit));
    CHECK(!ntasi_smc_battery_report_is_stale(1000, 1000 + limit, limit));
    CHECK(ntasi_smc_battery_report_is_stale(1000, 1000 + limit + 1, limit));

    /*
     * The limit must sit above the idle cadence, or an idle machine would
     * lose its battery between two perfectly normal polls.  Three idle
     * intervals: two consecutive lost passes are tolerated, the third is not.
     */
    CHECK(limit > NTASI_SMC_BATTERY_POLL_IDLE_MS);
    CHECK(limit == 3u * NTASI_SMC_BATTERY_POLL_IDLE_MS);
    CHECK(!ntasi_smc_battery_report_is_stale(
        0 + 1, 1 + 2u * NTASI_SMC_BATTERY_POLL_IDLE_MS, limit));

    /*
     * A clock that moved backwards must not be read as staleness.  A spurious
     * refusal is a battery that vanishes off the taskbar, which is worse than
     * one extra interval of tolerance.
     */
    CHECK(!ntasi_smc_battery_report_is_stale(5000000, 1000, limit));

    /* Disabled. */
    CHECK(!ntasi_smc_battery_report_is_stale(0, 0xFFFFFFFFull, 0));

    /* No overflow near the top of the range. */
    CHECK(!ntasi_smc_battery_report_is_stale(UINT64_MAX - 1u, UINT64_MAX,
                                             limit));
    CHECK(ntasi_smc_battery_report_is_stale(1, UINT64_MAX, limit));
}

/* -- poll bookkeeping ------------------------------------------------------ */

static void test_poll_stats(void)
{
    struct ntasi_smc_battery_poll_stats stats;
    const struct ntasi_smc_battery_key *required = NULL;
    const struct ntasi_smc_battery_key *optional = NULL;
    size_t index;

    for (index = 0; index < ntasi_smc_battery_plan_count(); index++) {
        const struct ntasi_smc_battery_key *entry =
            ntasi_smc_battery_plan_at(index);
        if (entry->required && required == NULL)
            required = entry;
        if (!entry->required && optional == NULL)
            optional = entry;
    }
    CHECK(required != NULL);
    CHECK(optional != NULL);
    if (required == NULL || optional == NULL)
        return;

    ntasi_smc_battery_poll_stats_init(&stats);
    CHECK(stats.attempted == 0 && stats.decoded == 0);

    /* Decoded. */
    ntasi_smc_battery_poll_stats_record(&stats, required, true, required->size,
                                        true);
    CHECK(stats.attempted == 1 && stats.decoded == 1 &&
          stats.required_missing == 0);

    /* Transport refused a required key. */
    ntasi_smc_battery_poll_stats_record(&stats, required, false, 0, false);
    CHECK(stats.unreadable == 1 && stats.required_missing == 1);

    /* Firmware width disagreed with the catalogue: a distinct, louder
     * failure than "the key is not there". */
    ntasi_smc_battery_poll_stats_record(&stats, optional, true,
                                        (uint8_t)(optional->size + 1u), false);
    CHECK(stats.width_refused == 1 && stats.required_missing == 1);
    CHECK(stats.attempted == 3);

    /* NULL-tolerant, like every other entry point here. */
    ntasi_smc_battery_poll_stats_record(NULL, required, true, 1, true);
    ntasi_smc_battery_poll_stats_record(&stats, NULL, true, 1, true);
    CHECK(stats.attempted == 3);
}

/* -- link verdicts --------------------------------------------------------- *
 *
 * The three named statuses are three different owners and three different
 * fixes, and the J414s outage this classifier was written for -- GpioClx
 * refusing to route the diagnostic IOCTL on an interface handle, measured as
 * 0xC0000010 from GET_STATUS with AppleSmcGpio's own telemetry untouched --
 * was misread for a while precisely because the driver had no name for it.
 */
static void test_link_verdicts(void)
{
    /* The status constants are transcribed from ntstatus.h; pin the bytes. */
    CHECK(NTASI_SMC_BATTERY_STATUS_INVALID_DEVICE_REQUEST ==
          (int32_t)0xC0000010);
    CHECK(NTASI_SMC_BATTERY_STATUS_REVISION_MISMATCH == (int32_t)0xC0000059);
    CHECK(NTASI_SMC_BATTERY_STATUS_DEVICE_DOES_NOT_EXIST ==
          (int32_t)0xC00000C0);

    /* Nothing has run: no open ever succeeded and no status was recorded. */
    CHECK(ntasi_smc_battery_link_classify(0, 0, 0) ==
          NTASI_SMC_BATTERY_LINK_UNTRIED);

    /* The normal early-boot state: AppleSmcGpio has not published yet. */
    CHECK(ntasi_smc_battery_link_classify(
              0, NTASI_SMC_BATTERY_STATUS_DEVICE_DOES_NOT_EXIST, 0) ==
          NTASI_SMC_BATTERY_LINK_OWNER_ABSENT);

    /* A healthy link: opened at least once, last GET_STATUS answered. */
    CHECK(ntasi_smc_battery_link_classify(1, 0, 0) ==
          NTASI_SMC_BATTERY_LINK_ANSWERING);

    /* Deployment skew: the installed owner speaks another DIAG_VERSION. */
    CHECK(ntasi_smc_battery_link_classify(
              1, 0, NTASI_SMC_BATTERY_STATUS_REVISION_MISMATCH) ==
          NTASI_SMC_BATTERY_LINK_CONTRACT_SKEW);

    /* The J414s outage: GpioClx refused to route; the owner never ran. */
    CHECK(ntasi_smc_battery_link_classify(
              1, 0, NTASI_SMC_BATTERY_STATUS_INVALID_DEVICE_REQUEST) ==
          NTASI_SMC_BATTERY_LINK_UNROUTABLE);

    /*
     * The query verdicts outrank the open verdicts: a query status can only
     * exist because an open succeeded, so it is the later observation.  A
     * link that got UNROUTABLE and was then torn down and found the owner
     * gone must still say UNROUTABLE -- the recorded query status is the
     * fact that explains the outage.
     */
    CHECK(ntasi_smc_battery_link_classify(
              1, NTASI_SMC_BATTERY_STATUS_DEVICE_DOES_NOT_EXIST,
              NTASI_SMC_BATTERY_STATUS_INVALID_DEVICE_REQUEST) ==
          NTASI_SMC_BATTERY_LINK_UNROUTABLE);

    /* Anything else is a plain failure; the raw statuses carry the rest. */
    CHECK(ntasi_smc_battery_link_classify(1, 0, (int32_t)0xC0000001) ==
          NTASI_SMC_BATTERY_LINK_FAILING);
    CHECK(ntasi_smc_battery_link_classify(0, (int32_t)0xC0000022, 0) ==
          NTASI_SMC_BATTERY_LINK_FAILING);
}

/* -- per-session-epoch GET_KEY_INFO width cache (P2-15) -------------------- */

static void test_width_cache_per_session_epoch(void)
{
    struct ntasi_smc_battery_width_cache cache;
    uint8_t width = 99;

    /* Key-not-found vs transient status classification. */
    CHECK(ntasi_smc_battery_status_is_key_not_found(
        NTASI_SMC_BATTERY_STATUS_UNSUCCESSFUL));
    CHECK(ntasi_smc_battery_status_is_key_not_found(
        NTASI_SMC_BATTERY_STATUS_OBJECT_NAME_NOT_FOUND));
    CHECK(ntasi_smc_battery_status_is_key_not_found(
        NTASI_SMC_BATTERY_STATUS_NOT_FOUND));
    CHECK(!ntasi_smc_battery_status_is_key_not_found((int32_t)0xC00000A3));
    CHECK(!ntasi_smc_battery_status_is_key_not_found((int32_t)0xC00000B5));

    /* Uninitialized / unsynced cache returns UNKNOWN and refuses writes. */
    ntasi_smc_battery_width_cache_init(&cache);
    CHECK(ntasi_smc_battery_width_cache_get(&cache, 0, &width) ==
          NTASI_SMC_BATTERY_WIDTH_UNKNOWN);
    CHECK(width == 0);
    ntasi_smc_battery_width_cache_set_known(&cache, 0, 2);
    CHECK(ntasi_smc_battery_width_cache_get(&cache, 0, &width) ==
          NTASI_SMC_BATTERY_WIDTH_UNKNOWN);

    /* Syncing to epoch 1 activates cache; re-syncing same epoch preserves it. */
    CHECK(ntasi_smc_battery_width_cache_sync_epoch(&cache, 1u));
    CHECK(!ntasi_smc_battery_width_cache_sync_epoch(&cache, 1u));

    /* FM-BATT-1 & FM-BATT-4: Cache both matching and mismatched widths. */
    ntasi_smc_battery_width_cache_set_known(&cache, 0, 1);
    ntasi_smc_battery_width_cache_set_known(&cache, 4, 4); /* mismatch for 2-byte key */
    CHECK(ntasi_smc_battery_width_cache_get(&cache, 0, &width) ==
          NTASI_SMC_BATTERY_WIDTH_KNOWN && width == 1);
    CHECK(ntasi_smc_battery_width_cache_get(&cache, 4, &width) ==
          NTASI_SMC_BATTERY_WIDTH_KNOWN && width == 4);

    /* Width 0 is never stored as KNOWN. */
    ntasi_smc_battery_width_cache_set_known(&cache, 1, 0);
    CHECK(ntasi_smc_battery_width_cache_get(&cache, 1, &width) ==
          NTASI_SMC_BATTERY_WIDTH_UNKNOWN);

    /* FM-BATT-3: Optional absent keys cache ABSENT; required keys stay UNKNOWN. */
    ntasi_smc_battery_width_cache_set_absent(&cache, 2, false);
    ntasi_smc_battery_width_cache_set_absent(&cache, 3, true);
    CHECK(ntasi_smc_battery_width_cache_get(&cache, 2, &width) ==
          NTASI_SMC_BATTERY_WIDTH_ABSENT && width == 0);
    CHECK(ntasi_smc_battery_width_cache_get(&cache, 3, &width) ==
          NTASI_SMC_BATTERY_WIDTH_UNKNOWN);

    /* FM-BATT-5: Single-slot invalidation clears only that slot. */
    ntasi_smc_battery_width_cache_clear_slot(&cache, 0);
    CHECK(ntasi_smc_battery_width_cache_get(&cache, 0, &width) ==
          NTASI_SMC_BATTERY_WIDTH_UNKNOWN);
    CHECK(ntasi_smc_battery_width_cache_get(&cache, 4, &width) ==
          NTASI_SMC_BATTERY_WIDTH_KNOWN && width == 4);
    CHECK(ntasi_smc_battery_width_cache_get(&cache, 2, &width) ==
          NTASI_SMC_BATTERY_WIDTH_ABSENT);

    /* FM-BATT-2: Session epoch bump (reopen/bounce) clears every slot. */
    CHECK(ntasi_smc_battery_width_cache_sync_epoch(&cache, 2u));
    CHECK(ntasi_smc_battery_width_cache_get(&cache, 4, &width) ==
          NTASI_SMC_BATTERY_WIDTH_UNKNOWN);
    CHECK(ntasi_smc_battery_width_cache_get(&cache, 2, &width) ==
          NTASI_SMC_BATTERY_WIDTH_UNKNOWN);

    /* Explicit invalidate (D0Exit) clears slots and requires next sync. */
    ntasi_smc_battery_width_cache_set_known(&cache, 0, 1);
    ntasi_smc_battery_width_cache_invalidate(&cache);
    CHECK(ntasi_smc_battery_width_cache_get(&cache, 0, &width) ==
          NTASI_SMC_BATTERY_WIDTH_UNKNOWN);
    CHECK(ntasi_smc_battery_width_cache_sync_epoch(&cache, 2u));

    /* Bounds & NULL tolerance. */
    CHECK(ntasi_smc_battery_width_cache_get(NULL, 0, &width) ==
          NTASI_SMC_BATTERY_WIDTH_UNKNOWN);
    CHECK(ntasi_smc_battery_width_cache_get(
              &cache, NTASI_SMC_BATTERY_WIDTH_CACHE_SLOTS, &width) ==
          NTASI_SMC_BATTERY_WIDTH_UNKNOWN);
    ntasi_smc_battery_width_cache_set_known(
        &cache, NTASI_SMC_BATTERY_WIDTH_CACHE_SLOTS, 2);
    ntasi_smc_battery_width_cache_set_absent(
        &cache, NTASI_SMC_BATTERY_WIDTH_CACHE_SLOTS, false);
    ntasi_smc_battery_width_cache_clear_slot(
        &cache, NTASI_SMC_BATTERY_WIDTH_CACHE_SLOTS);
    ntasi_smc_battery_width_cache_invalidate(NULL);
    CHECK(!ntasi_smc_battery_width_cache_sync_epoch(NULL, 1u));

    /*
     * Regression guard: 3+ consecutive key-not-found responses (e.g. absent
     * trailing optional keys CHIS/ACSt/AC-i on Poll 1, or a desktop Mac) must
     * NOT increment ConsecutiveFailures, trigger link reopen, bump epoch, or
     * wipe WidthCache.  Only real transport/session errors accumulate toward
     * NTASI_SMC_BATTERY_LINK_REOPEN_FAILURES.
     */
    {
        uint32_t failures_count = 0u;
        uint32_t epoch = 1u;
        unsigned i;

        ntasi_smc_battery_width_cache_init(&cache);
        CHECK(ntasi_smc_battery_width_cache_sync_epoch(&cache, epoch));
        ntasi_smc_battery_width_cache_set_known(&cache, 0, 1);

        for (i = 0u; i < 6u; i++) {
            bool reopen = ntasi_smc_battery_link_record_call_status(
                &failures_count, NTASI_SMC_BATTERY_STATUS_UNSUCCESSFUL);
            CHECK(!reopen);
            CHECK(failures_count == 0u);
        }
        CHECK(!ntasi_smc_battery_link_record_call_status(
            &failures_count, NTASI_SMC_BATTERY_STATUS_OBJECT_NAME_NOT_FOUND));
        CHECK(!ntasi_smc_battery_link_record_call_status(
            &failures_count, NTASI_SMC_BATTERY_STATUS_NOT_FOUND));
        CHECK(failures_count == 0u);
        /* Epoch did not bump, so WidthCache stays warm. */
        CHECK(!ntasi_smc_battery_width_cache_sync_epoch(&cache, epoch));
        CHECK(ntasi_smc_battery_width_cache_get(&cache, 0, &width) ==
              NTASI_SMC_BATTERY_WIDTH_KNOWN && width == 1);

        /* Real transport errors (e.g. STATUS_IO_TIMEOUT) still trigger reopen at 3. */
        CHECK(!ntasi_smc_battery_link_record_call_status(
            &failures_count, (int32_t)0xC00000B5));
        CHECK(failures_count == 1u);
        /* Interleaved key-not-found does not advance or clear the counter. */
        CHECK(!ntasi_smc_battery_link_record_call_status(
            &failures_count, NTASI_SMC_BATTERY_STATUS_UNSUCCESSFUL));
        CHECK(failures_count == 1u);
        CHECK(!ntasi_smc_battery_link_record_call_status(
            &failures_count, (int32_t)0xC00000A3));
        CHECK(failures_count == 2u);
        CHECK(ntasi_smc_battery_link_record_call_status(
            &failures_count, (int32_t)0xC00000B5));
        CHECK(failures_count == NTASI_SMC_BATTERY_LINK_REOPEN_FAILURES);
        /* Reopen bumps epoch and wipes cache; next success resets counter. */
        epoch++;
        CHECK(ntasi_smc_battery_width_cache_sync_epoch(&cache, epoch));
        CHECK(ntasi_smc_battery_width_cache_get(&cache, 0, &width) ==
              NTASI_SMC_BATTERY_WIDTH_UNKNOWN);
        CHECK(!ntasi_smc_battery_link_record_call_status(&failures_count, 0));
        CHECK(failures_count == 0u);
        CHECK(!ntasi_smc_battery_link_record_call_status(NULL, (int32_t)0xC00000B5));
    }
}

/* -- fast power-state probe parity ---------------------------------------- */

static void test_fast_probe_keys_match_full_power_state(void)
{
    size_t index;
    size_t fast_count = 0;

    CHECK(NTASI_SMC_BATTERY_FAST_PROBE_MS > 0u);
    CHECK(NTASI_SMC_BATTERY_FAST_PROBE_MS < NTASI_SMC_BATTERY_POLL_LOW_MS);

    /* Every fast-probe key is in the catalogue and never a required capacity
     * key; feeding ONLY fast-probe keys yields the exact same PowerState as a
     * full catalogue sweep across discharging, charging, full, and critical. */
    for (index = 0; index < ntasi_smc_battery_plan_count(); index++) {
        const struct ntasi_smc_battery_key *entry =
            ntasi_smc_battery_plan_at(index);
        if (ntasi_smc_battery_key_is_power_state(entry->key)) {
            CHECK(!entry->required);
            fast_count++;
        }
    }
    CHECK(fast_count == 9u);

    /* Compare full derive() vs fast-probe-only derive_power_state() over
     * representative states: discharging, charging, full on AC, critical. */
    for (int scenario = 0; scenario < 4; scenario++) {
        struct ntasi_smc_battery_sample full_s;
        struct ntasi_smc_battery_sample fast_s;
        struct ntasi_smc_battery_report full_r;
        uint16_t fast_warn = 0u;
        uint32_t fast_ps;

        ntasi_smc_battery_sample_init(&full_s);
        ntasi_smc_battery_sample_init(&fast_s);

        for (index = 0; index < ntasi_smc_battery_plan_count(); index++) {
            const struct ntasi_smc_battery_key *entry =
                ntasi_smc_battery_plan_at(index);
            uint8_t raw[8];

            memset(raw, 0, sizeof(raw));
            if (strcmp(entry->name, "BNCB") == 0) {
                raw[0] = 3;
            } else if (strcmp(entry->name, "B0FC") == 0 ||
                       strcmp(entry->name, "B0RM") == 0) {
                raw[0] = 0x10;
            } else if (strcmp(entry->name, "CHCE") == 0 ||
                       strcmp(entry->name, "CHCC") == 0 ||
                       strcmp(entry->name, "CHIS") == 0) {
                raw[0] = (uint8_t)((scenario == 0 || scenario == 3) ? 0u : 1u);
            } else if (strcmp(entry->name, "BSFC") == 0) {
                raw[0] = (uint8_t)((scenario == 2) ? 1u : 0u);
            } else if (strcmp(entry->name, "CHSC") == 0) {
                raw[0] = (uint8_t)((scenario == 1) ? 1u : 0u);
            } else if (strcmp(entry->name, "ACSt") == 0) {
                raw[0] = (uint8_t)((scenario == 3)
                                       ? 0u
                                       : NTASI_SMC_ACST_CAN_BOOT_IBOOT);
            } else if (strcmp(entry->name, "AC-i") == 0) {
                raw[0] =
                    (uint8_t)((scenario == 0 || scenario == 3) ? 0u : 0xE8u);
                raw[1] =
                    (uint8_t)((scenario == 0 || scenario == 3) ? 0u : 0x03u);
            }

            CHECK(ntasi_smc_battery_ingest(&full_s, entry->key, raw,
                                           entry->size));
            if (ntasi_smc_battery_key_is_power_state(entry->key)) {
                CHECK(ntasi_smc_battery_ingest(&fast_s, entry->key, raw,
                                               entry->size));
            }
        }

        ntasi_smc_battery_derive(&full_s, &full_r);
        fast_ps = ntasi_smc_battery_derive_power_state(&fast_s, &fast_warn);
        CHECK(fast_ps == full_r.power_state);
        CHECK(fast_warn ==
              (full_r.warnings & NTASI_SMC_BATTERY_WARN_AC_DERIVED));
        CHECK(((fast_ps & NTASI_BATTERY_CRITICAL) != 0u) == (scenario == 3));
    }
}

/*
 * Simulated fast-probe pass matching AppleSmcBatteryFastProbePowerStateChanged:
 * syncs WidthCache to session_epoch, consults
 * ntasi_smc_battery_fast_probe_slot_action(), reads only KNOWN matching
 * power-state keys, invalidates slots via
 * ntasi_smc_battery_read_status_invalidates_width() on read errors, and
 * compares ntasi_smc_battery_derive_power_state() against expected_power_state.
 */
struct fast_probe_mock_key {
    uint8_t raw[8];
    int32_t read_status;
    uint32_t read_count;
};

static size_t find_plan_index(const char *name)
{
    size_t index;

    for (index = 0; index < ntasi_smc_battery_plan_count(); index++) {
        const struct ntasi_smc_battery_key *entry =
            ntasi_smc_battery_plan_at(index);
        if (strcmp(entry->name, name) == 0)
            return index;
    }
    CHECK(false);
    return 0;
}

static bool run_simulated_fast_probe(
    struct ntasi_smc_battery_width_cache *cache,
    uint32_t session_epoch,
    struct fast_probe_mock_key *keys,
    uint32_t expected_power_state)
{
    struct ntasi_smc_battery_sample sample;
    size_t index;

    ntasi_smc_battery_sample_init(&sample);
    (void)ntasi_smc_battery_width_cache_sync_epoch(cache, session_epoch);

    for (index = 0; index < ntasi_smc_battery_plan_count(); index++) {
        const struct ntasi_smc_battery_key *entry =
            ntasi_smc_battery_plan_at(index);
        uint8_t cached_width = 0u;
        enum ntasi_smc_battery_width_state width_state;
        int32_t status;

        if (!ntasi_smc_battery_key_is_power_state(entry->key))
            continue;

        (void)ntasi_smc_battery_width_cache_sync_epoch(cache, session_epoch);
        width_state = ntasi_smc_battery_width_cache_get(cache, index,
                                                        &cached_width);
        if (ntasi_smc_battery_fast_probe_slot_action(
                width_state, cached_width, entry) !=
            NTASI_SMC_BATTERY_FAST_PROBE_READ)
            continue;

        keys[index].read_count++;
        status = keys[index].read_status;
        if (status < 0) {
            if (ntasi_smc_battery_read_status_invalidates_width(status))
                ntasi_smc_battery_width_cache_clear_slot(cache, index);
            return true;
        }
        CHECK(ntasi_smc_battery_ingest(&sample, entry->key, keys[index].raw,
                                       entry->size));
    }

    return ntasi_smc_battery_derive_power_state(&sample, NULL) !=
           expected_power_state;
}

static void test_fast_probe_no_poll_storm_on_missing_or_unknown_keys(void)
{
    struct ntasi_smc_battery_width_cache cache;
    struct fast_probe_mock_key keys[NTASI_SMC_BATTERY_WIDTH_CACHE_SLOTS];
    size_t idx_bsfc = find_plan_index("BSFC");
    size_t idx_chce = find_plan_index("CHCE");
    size_t idx_chcc = find_plan_index("CHCC");
    size_t idx_chsc = find_plan_index("CHSC");
    size_t idx_chnc = find_plan_index("CHNC");
    size_t idx_ch0r = find_plan_index("CH0R");
    size_t idx_chis = find_plan_index("CHIS");
    size_t idx_acst = find_plan_index("ACSt");
    size_t idx_aci = find_plan_index("AC-i");
    size_t idx_bncb = find_plan_index("BNCB");
    size_t index;
    uint8_t width = 0u;

    /* 1. Per-slot action rules and read-failure invalidation constants. */
    CHECK(NTASI_SMC_BATTERY_STATUS_INVALID_DEVICE_STATE ==
          (int32_t)0xC0000184);
    CHECK(ntasi_smc_battery_read_status_invalidates_width(
        NTASI_SMC_BATTERY_STATUS_INVALID_DEVICE_STATE));
    CHECK(ntasi_smc_battery_read_status_invalidates_width(
        NTASI_SMC_BATTERY_STATUS_UNSUCCESSFUL));
    CHECK(ntasi_smc_battery_read_status_invalidates_width(
        NTASI_SMC_BATTERY_STATUS_OBJECT_NAME_NOT_FOUND));
    CHECK(ntasi_smc_battery_read_status_invalidates_width(
        NTASI_SMC_BATTERY_STATUS_NOT_FOUND));
    CHECK(!ntasi_smc_battery_read_status_invalidates_width(0));
    CHECK(!ntasi_smc_battery_read_status_invalidates_width(
        (int32_t)0xC00000B5)); /* STATUS_IO_TIMEOUT */
    CHECK(!ntasi_smc_battery_read_status_invalidates_width(
        (int32_t)0xC00000A3)); /* STATUS_DEVICE_NOT_READY */
    CHECK(!ntasi_smc_battery_read_status_invalidates_width(
        NTASI_SMC_BATTERY_STATUS_INVALID_DEVICE_REQUEST));

    CHECK(ntasi_smc_battery_fast_probe_slot_action(
              NTASI_SMC_BATTERY_WIDTH_KNOWN, 1u, NULL) ==
          NTASI_SMC_BATTERY_FAST_PROBE_SKIP);
    CHECK(ntasi_smc_battery_fast_probe_slot_action(
              NTASI_SMC_BATTERY_WIDTH_KNOWN,
              ntasi_smc_battery_plan_at(idx_bncb)->size,
              ntasi_smc_battery_plan_at(idx_bncb)) ==
          NTASI_SMC_BATTERY_FAST_PROBE_SKIP);

    for (index = 0; index < ntasi_smc_battery_plan_count(); index++) {
        const struct ntasi_smc_battery_key *entry =
            ntasi_smc_battery_plan_at(index);
        uint8_t wrong_width = (uint8_t)(entry->size + 1u);

        CHECK(ntasi_smc_battery_fast_probe_slot_action(
                  NTASI_SMC_BATTERY_WIDTH_UNKNOWN, 0u, entry) ==
              NTASI_SMC_BATTERY_FAST_PROBE_SKIP);
        CHECK(ntasi_smc_battery_fast_probe_slot_action(
                  NTASI_SMC_BATTERY_WIDTH_ABSENT, 0u, entry) ==
              NTASI_SMC_BATTERY_FAST_PROBE_SKIP);
        CHECK(ntasi_smc_battery_fast_probe_slot_action(
                  NTASI_SMC_BATTERY_WIDTH_KNOWN, wrong_width, entry) ==
              NTASI_SMC_BATTERY_FAST_PROBE_SKIP);

        if (ntasi_smc_battery_key_is_power_state(entry->key)) {
            CHECK(ntasi_smc_battery_fast_probe_slot_action(
                      NTASI_SMC_BATTERY_WIDTH_KNOWN, entry->size, entry) ==
                  NTASI_SMC_BATTERY_FAST_PROBE_READ);
        } else {
            CHECK(ntasi_smc_battery_fast_probe_slot_action(
                      NTASI_SMC_BATTERY_WIDTH_KNOWN, entry->size, entry) ==
                  NTASI_SMC_BATTERY_FAST_PROBE_SKIP);
        }
    }

    /* 2. Regression: uncached (UNKNOWN), absent (ABSENT), and width-mismatched
     * optional power-state keys MUST NOT trigger a 2 Hz full-poll storm while
     * the known keys still report charger transitions immediately. */
    ntasi_smc_battery_width_cache_init(&cache);
    CHECK(ntasi_smc_battery_width_cache_sync_epoch(&cache, 1u));
    memset(keys, 0, sizeof(keys));

    /* Known charging keys: BSFC, CHCE, CHCC, CHSC, CHIS, ACSt.
     * Uncached/missing/mismatched: AC-i (UNKNOWN), CHNC (ABSENT),
     * CH0R (KNOWN with wrong width 8 != 4). */
    ntasi_smc_battery_width_cache_set_known(
        &cache, idx_bsfc, ntasi_smc_battery_plan_at(idx_bsfc)->size);
    ntasi_smc_battery_width_cache_set_known(
        &cache, idx_chce, ntasi_smc_battery_plan_at(idx_chce)->size);
    ntasi_smc_battery_width_cache_set_known(
        &cache, idx_chcc, ntasi_smc_battery_plan_at(idx_chcc)->size);
    ntasi_smc_battery_width_cache_set_known(
        &cache, idx_chsc, ntasi_smc_battery_plan_at(idx_chsc)->size);
    ntasi_smc_battery_width_cache_set_absent(&cache, idx_chnc, false);
    ntasi_smc_battery_width_cache_set_known(&cache, idx_ch0r, 8u);
    ntasi_smc_battery_width_cache_set_known(
        &cache, idx_chis, ntasi_smc_battery_plan_at(idx_chis)->size);
    ntasi_smc_battery_width_cache_set_known(
        &cache, idx_acst, ntasi_smc_battery_plan_at(idx_acst)->size);
    /* idx_aci intentionally left NTASI_SMC_BATTERY_WIDTH_UNKNOWN. */

    keys[idx_chce].raw[0] = 1u;
    keys[idx_chcc].raw[0] = 1u;
    keys[idx_chsc].raw[0] = 1u;
    keys[idx_chis].raw[0] = 1u;
    keys[idx_acst].raw[0] = (uint8_t)NTASI_SMC_ACST_CAN_BOOT_IBOOT;

    {
        uint32_t expected =
            NTASI_BATTERY_POWER_ON_LINE | NTASI_BATTERY_CHARGING;
        unsigned tick;

        for (tick = 0u; tick < 10u; tick++) {
            CHECK(!run_simulated_fast_probe(&cache, 1u, keys, expected));
        }
        /* Skipped slots were never read; known slots were read once per tick. */
        CHECK(keys[idx_aci].read_count == 0u);
        CHECK(keys[idx_chnc].read_count == 0u);
        CHECK(keys[idx_ch0r].read_count == 0u);
        CHECK(keys[idx_bncb].read_count == 0u);
        CHECK(keys[idx_chce].read_count == 10u);
        CHECK(keys[idx_chis].read_count == 10u);

        /* Real charger unplug on known keys IS detected on the very next tick. */
        keys[idx_chce].raw[0] = 0u;
        keys[idx_chis].raw[0] = 0u;
        keys[idx_chsc].raw[0] = 0u;
        CHECK(run_simulated_fast_probe(&cache, 1u, keys, expected));
    }

    /* 3. All 9 power-state keys missing or unknown -> 0 reads, no 2 Hz storm. */
    ntasi_smc_battery_width_cache_init(&cache);
    CHECK(ntasi_smc_battery_width_cache_sync_epoch(&cache, 1u));
    memset(keys, 0, sizeof(keys));
    ntasi_smc_battery_width_cache_set_absent(&cache, idx_chnc, false);
    ntasi_smc_battery_width_cache_set_absent(&cache, idx_ch0r, false);
    ntasi_smc_battery_width_cache_set_absent(&cache, idx_aci, false);
    /* Remaining 6 power-state keys stay UNKNOWN. */
    for (unsigned tick = 0u; tick < 10u; tick++) {
        CHECK(!run_simulated_fast_probe(&cache, 1u, keys, 0u));
    }
    for (index = 0; index < ntasi_smc_battery_plan_count(); index++) {
        CHECK(keys[index].read_count == 0u);
    }

    /* 4. CHIS absent + CHCE fallback: steady state silent, unplug detected. */
    ntasi_smc_battery_width_cache_init(&cache);
    CHECK(ntasi_smc_battery_width_cache_sync_epoch(&cache, 1u));
    memset(keys, 0, sizeof(keys));
    ntasi_smc_battery_width_cache_set_known(
        &cache, idx_bsfc, ntasi_smc_battery_plan_at(idx_bsfc)->size);
    ntasi_smc_battery_width_cache_set_known(
        &cache, idx_chce, ntasi_smc_battery_plan_at(idx_chce)->size);
    ntasi_smc_battery_width_cache_set_known(
        &cache, idx_chcc, ntasi_smc_battery_plan_at(idx_chcc)->size);
    ntasi_smc_battery_width_cache_set_known(
        &cache, idx_chsc, ntasi_smc_battery_plan_at(idx_chsc)->size);
    ntasi_smc_battery_width_cache_set_absent(&cache, idx_chis, false);
    ntasi_smc_battery_width_cache_set_known(
        &cache, idx_acst, ntasi_smc_battery_plan_at(idx_acst)->size);
    keys[idx_chce].raw[0] = 1u;
    keys[idx_chcc].raw[0] = 1u;
    keys[idx_chsc].raw[0] = 1u;
    keys[idx_acst].raw[0] = (uint8_t)NTASI_SMC_ACST_CAN_BOOT_IBOOT;
    CHECK(!run_simulated_fast_probe(
        &cache, 1u, keys,
        NTASI_BATTERY_POWER_ON_LINE | NTASI_BATTERY_CHARGING));
    CHECK(keys[idx_chis].read_count == 0u);
    keys[idx_chce].raw[0] = 0u;
    CHECK(run_simulated_fast_probe(
        &cache, 1u, keys,
        NTASI_BATTERY_POWER_ON_LINE | NTASI_BATTERY_CHARGING));

    /* 5. Read failure handling:
     *    - STATUS_INVALID_DEVICE_STATE / key-not-found clears slot and triggers
     *      one full poll; subsequent fast probes skip the cleared slot instead
     *      of storming at 2 Hz.
     *    - Transient timeout triggers full poll WITHOUT clearing cached width. */
    ntasi_smc_battery_width_cache_init(&cache);
    CHECK(ntasi_smc_battery_width_cache_sync_epoch(&cache, 1u));
    memset(keys, 0, sizeof(keys));
    ntasi_smc_battery_width_cache_set_known(
        &cache, idx_bsfc, ntasi_smc_battery_plan_at(idx_bsfc)->size);
    ntasi_smc_battery_width_cache_set_known(
        &cache, idx_chce, ntasi_smc_battery_plan_at(idx_chce)->size);
    ntasi_smc_battery_width_cache_set_known(
        &cache, idx_chcc, ntasi_smc_battery_plan_at(idx_chcc)->size);
    ntasi_smc_battery_width_cache_set_known(
        &cache, idx_chsc, ntasi_smc_battery_plan_at(idx_chsc)->size);
    ntasi_smc_battery_width_cache_set_known(
        &cache, idx_chis, ntasi_smc_battery_plan_at(idx_chis)->size);
    ntasi_smc_battery_width_cache_set_known(
        &cache, idx_acst, ntasi_smc_battery_plan_at(idx_acst)->size);
    ntasi_smc_battery_width_cache_set_known(
        &cache, idx_aci, ntasi_smc_battery_plan_at(idx_aci)->size);
    keys[idx_chce].raw[0] = 1u;
    keys[idx_chcc].raw[0] = 1u;
    keys[idx_chsc].raw[0] = 1u;
    keys[idx_chis].raw[0] = 1u;
    keys[idx_acst].raw[0] = (uint8_t)NTASI_SMC_ACST_CAN_BOOT_IBOOT;
    keys[idx_aci].raw[0] = 0xE8u;
    keys[idx_aci].raw[1] = 0x03u;

    /* Key disappears on live read -> clears slot, returns true once. */
    keys[idx_aci].read_status = NTASI_SMC_BATTERY_STATUS_OBJECT_NAME_NOT_FOUND;
    CHECK(run_simulated_fast_probe(
        &cache, 1u, keys,
        NTASI_BATTERY_POWER_ON_LINE | NTASI_BATTERY_CHARGING));
    CHECK(ntasi_smc_battery_width_cache_get(&cache, idx_aci, &width) ==
          NTASI_SMC_BATTERY_WIDTH_UNKNOWN);
    /* Even if full poll leaves AC-i UNKNOWN, subsequent fast probes stay calm. */
    CHECK(!run_simulated_fast_probe(
        &cache, 1u, keys,
        NTASI_BATTERY_POWER_ON_LINE | NTASI_BATTERY_CHARGING));

    /* Same for STATUS_INVALID_DEVICE_STATE on cached read. */
    ntasi_smc_battery_width_cache_set_known(
        &cache, idx_aci, ntasi_smc_battery_plan_at(idx_aci)->size);
    keys[idx_aci].read_status = NTASI_SMC_BATTERY_STATUS_INVALID_DEVICE_STATE;
    CHECK(run_simulated_fast_probe(
        &cache, 1u, keys,
        NTASI_BATTERY_POWER_ON_LINE | NTASI_BATTERY_CHARGING));
    CHECK(ntasi_smc_battery_width_cache_get(&cache, idx_aci, &width) ==
          NTASI_SMC_BATTERY_WIDTH_UNKNOWN);

    /* Transient timeout triggers full poll but preserves cached width. */
    keys[idx_chis].read_status = (int32_t)0xC00000B5; /* STATUS_IO_TIMEOUT */
    CHECK(run_simulated_fast_probe(
        &cache, 1u, keys,
        NTASI_BATTERY_POWER_ON_LINE | NTASI_BATTERY_CHARGING));
    CHECK(ntasi_smc_battery_width_cache_get(&cache, idx_chis, &width) ==
              NTASI_SMC_BATTERY_WIDTH_KNOWN &&
          width == ntasi_smc_battery_plan_at(idx_chis)->size);

    /* 6. Session epoch bump wipes WidthCache; non-zero expected PowerState
     *    triggers an immediate full poll to re-discover widths. */
    keys[idx_chis].read_status = 0;
    CHECK(run_simulated_fast_probe(&cache, 2u, keys,
                                   NTASI_BATTERY_DISCHARGING));
    CHECK(ntasi_smc_battery_width_cache_get(&cache, idx_chis, &width) ==
          NTASI_SMC_BATTERY_WIDTH_UNKNOWN);
}

int main(void)
{
    test_every_catalogue_width_is_the_decoder_width();
    test_decoder_accepts_nothing_outside_the_catalogue();
    test_no_charge_control_key_is_ever_polled();
    test_required_keys_are_exactly_the_unpublishable_ones();
    test_poll_interval_policy();
    test_dark_interval_policy();
    test_status_change_policy();
    test_staleness_policy();
    test_poll_stats();
    test_link_verdicts();
    test_width_cache_per_session_epoch();
    test_fast_probe_keys_match_full_power_state();
    test_fast_probe_no_poll_storm_on_missing_or_unknown_keys();

    if (failures != 0) {
        printf("AppleSmcBatteryPlan: %d check(s) failed\n", failures);
        return EXIT_FAILURE;
    }
    printf("AppleSmcBatteryPlan: poll catalogue/cadence contract passed\n");
    return EXIT_SUCCESS;
}
