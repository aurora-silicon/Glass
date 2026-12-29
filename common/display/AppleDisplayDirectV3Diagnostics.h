/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_DIRECT_V3_DIAGNOSTICS_H
#define ASI_APPLE_DISPLAY_DIRECT_V3_DIAGNOSTICS_H

/* Host/kernel-shared, read-only DIRECT_V3 transaction diagnostics. */
#include <stddef.h>
#include <stdint.h>

#define APPLE_DISPLAY_DIRECT_V3_DIAGNOSTICS_SIGNATURE 0x44335644u /* "DV3D" */
#define APPLE_DISPLAY_DIRECT_V3_DIAGNOSTICS_VERSION   1u
#define APPLE_DISPLAY_TRANSACTION_OUTCOME_UNAVAILABLE 0xffffffffu

enum apple_display_transaction_origin {
    APPLE_DISPLAY_TRANSACTION_ORIGIN_NONE = 0,
    APPLE_DISPLAY_TRANSACTION_ORIGIN_PROBE = 1,
    APPLE_DISPLAY_TRANSACTION_ORIGIN_BRIGHTNESS = 2,
    APPLE_DISPLAY_TRANSACTION_ORIGIN_CURSOR = 3,
    APPLE_DISPLAY_TRANSACTION_ORIGIN_LEGACY = 4,
    APPLE_DISPLAY_TRANSACTION_ORIGIN_VISIBILITY = 5,
    APPLE_DISPLAY_TRANSACTION_ORIGIN_V3 = 6,
};

enum apple_display_present_event_drop_reason {
    APPLE_DISPLAY_PRESENT_EVENT_DROP_NONE = 0,
    APPLE_DISPLAY_PRESENT_EVENT_DROP_NO_CALLBACK = 1,
    APPLE_DISPLAY_PRESENT_EVENT_DROP_QUEUE_FULL = 2,
};

/*
 * Fixed-size diagnostic state, stored outside APPLE_DISPLAY_DEVICE and
 * APPLE_DISPLAY_RTKIT_PLATFORM so neither embedded layout moves. Writers use
 * interlocked operations for every mutable field. Counters saturate instead
 * of wrapping. Keep additions append-only and bump version for any semantic
 * change to an existing field.
 *
 * The transaction observer samples dcpep outstanding depth, the prior shared
 * context, and the active token pair before writing any of them for the new
 * A407. first_overlap_valid is published last, after a memory barrier, and
 * its associated fields are immutable afterwards.
 */
struct apple_display_direct_v3_diagnostics_v1 {
    uint32_t signature;
    uint32_t version;
    uint32_t size;
    uint32_t reserved;

    uint64_t transaction_serial;
    uint64_t transaction_probe_count;
    uint64_t transaction_brightness_count;
    uint64_t transaction_cursor_count;
    uint64_t transaction_legacy_count;
    uint64_t transaction_visibility_count;
    uint64_t transaction_v3_count;
    uint64_t independent_top_level_overlap_count;
    uint64_t submission_context_overwrite_count;
    uint64_t token_pair_overwrite_count;
    uint64_t raw_d589_count;
    uint64_t tracker_match_count;
    uint64_t tracker_miss_count;
    uint64_t token_map_hit_count;
    uint64_t token_map_miss_count;
    uint64_t event_enqueue_count;
    uint64_t event_drop_count;
    uint64_t event_drop_no_callback_count;
    uint64_t event_drop_queue_full_count;
    uint64_t first_overlap_prior_serial;
    uint64_t first_overlap_new_serial;

    uint32_t transaction_last_origin;
    uint32_t outstanding_depth_before_push;
    uint32_t outstanding_depth_max;
    uint32_t first_overlap_valid;
    uint32_t first_overlap_prior_origin;
    uint32_t first_overlap_new_origin;
    uint32_t first_overlap_depth_before_push;
    uint32_t first_overlap_prior_token;
    uint32_t first_overlap_prior_dcp_id;
    uint32_t raw_d589_last_wire_id;
    uint32_t token_map_last_input_id;
    uint32_t current_token;
    uint32_t current_dcp_id;
    uint32_t event_last_drop_reason;

    uint64_t a407_push_success_count;
    uint64_t a407_push_failure_count;
    int32_t a407_last_core_status;
    int32_t first_overlap_push_status;
    uint32_t first_overlap_push_result_valid;
    uint32_t reserved_tail;

    uint64_t raw_d589_m1n1_length_count;
    uint64_t raw_d589_asahi_length_count;
    uint64_t raw_d589_other_prefix_count;
    uint64_t raw_d589_short_parse_failure_count;
    uint32_t raw_d589_last_input_length;
    uint32_t reserved_d589_length;

    uint64_t tracker_notify_attempt_count;
    uint64_t tracker_notify_delivery_count;
    uint64_t tracker_notify_drop_null_count;

    uint64_t token_pair_overwrite_cmd_busy_count;
    uint64_t token_pair_overwrite_swap_pending_count;
    uint64_t first_token_overwrite_prior_serial;
    uint64_t first_token_overwrite_new_serial;
    uint32_t first_token_overwrite_valid;
    uint32_t first_token_overwrite_prior_origin;
    uint32_t first_token_overwrite_new_origin;
    uint32_t first_token_overwrite_depth_before_push;
    uint32_t first_token_overwrite_prior_token;
    uint32_t first_token_overwrite_prior_dcp_id;
    uint32_t first_token_overwrite_prior_outcome;
    int32_t first_token_overwrite_push_status;
    uint32_t first_token_overwrite_push_result_valid;
    uint32_t current_origin;
    uint32_t token_map_last_origin;
    uint32_t reserved_token_lifetime;

    uint64_t a407_done_success_count;
    uint64_t a407_done_failure_count;
    uint64_t a408_push_success_count;
    uint64_t a408_push_failure_count;
    uint64_t a408_reply_accepted_count;
    uint64_t a408_reply_rejected_count;
    uint64_t a408_reply_malformed_count;
    uint32_t a407_done_last_dcp_id;
    int32_t a408_push_last_status;
    uint32_t a408_reply_last_ret;
    uint32_t a408_reply_last_ret_valid;
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(offsetof(struct apple_display_direct_v3_diagnostics_v1,
                        transaction_serial) == 16u,
               "DV3D counter offset changed");
_Static_assert(offsetof(struct apple_display_direct_v3_diagnostics_v1,
                        first_overlap_prior_serial) == 168u,
               "DV3D overlap serial offset changed");
_Static_assert(offsetof(struct apple_display_direct_v3_diagnostics_v1,
                        transaction_last_origin) == 184u,
               "DV3D latch offset changed");
_Static_assert(offsetof(struct apple_display_direct_v3_diagnostics_v1,
                        event_last_drop_reason) == 236u,
               "DV3D original tail offset changed");
_Static_assert(offsetof(struct apple_display_direct_v3_diagnostics_v1,
                        a407_push_success_count) == 240u,
               "DV3D A407 result offset changed");
_Static_assert(offsetof(struct apple_display_direct_v3_diagnostics_v1,
                        first_overlap_push_result_valid) == 264u,
               "DV3D overlap-result offset changed");
_Static_assert(offsetof(struct apple_display_direct_v3_diagnostics_v1,
                        raw_d589_m1n1_length_count) == 272u,
               "DV3D D589 length-class offset changed");
_Static_assert(offsetof(struct apple_display_direct_v3_diagnostics_v1,
                        raw_d589_last_input_length) == 304u,
               "DV3D D589 input-length offset changed");
_Static_assert(offsetof(struct apple_display_direct_v3_diagnostics_v1,
                        tracker_notify_attempt_count) == 312u,
               "DV3D tracker-notify offset changed");
_Static_assert(offsetof(struct apple_display_direct_v3_diagnostics_v1,
                        token_pair_overwrite_cmd_busy_count) == 336u,
               "DV3D token-lifetime offset changed");
_Static_assert(offsetof(struct apple_display_direct_v3_diagnostics_v1,
                        first_token_overwrite_valid) == 368u,
               "DV3D token-overwrite latch offset changed");
_Static_assert(offsetof(struct apple_display_direct_v3_diagnostics_v1,
                        current_origin) == 404u,
               "DV3D current-origin offset changed");
_Static_assert(offsetof(struct apple_display_direct_v3_diagnostics_v1,
                        a407_done_success_count) == 416u,
               "DV3D async-verdict offset changed");
_Static_assert(offsetof(struct apple_display_direct_v3_diagnostics_v1,
                        a408_reply_last_ret_valid) == 484u,
               "DV3D async-verdict tail offset changed");
_Static_assert(sizeof(struct apple_display_direct_v3_diagnostics_v1) == 488u,
               "DV3D ABI size changed without a version bump");
#endif

#endif
