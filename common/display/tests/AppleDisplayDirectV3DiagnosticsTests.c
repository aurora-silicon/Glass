/* SPDX-License-Identifier: MIT */
#include "../AppleDisplayDirectV3Diagnostics.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

struct field_offset {
    size_t actual;
    size_t expected;
};

#define FIELD_OFFSET(field, expected_offset) \
    { offsetof(struct apple_display_direct_v3_diagnostics_v1, field), \
      (expected_offset) }

int main(void)
{
    static const struct field_offset offsets[] = {
        FIELD_OFFSET(signature, 0u),
        FIELD_OFFSET(version, 4u),
        FIELD_OFFSET(size, 8u),
        FIELD_OFFSET(reserved, 12u),
        FIELD_OFFSET(transaction_serial, 16u),
        FIELD_OFFSET(transaction_probe_count, 24u),
        FIELD_OFFSET(transaction_brightness_count, 32u),
        FIELD_OFFSET(transaction_cursor_count, 40u),
        FIELD_OFFSET(transaction_legacy_count, 48u),
        FIELD_OFFSET(transaction_visibility_count, 56u),
        FIELD_OFFSET(transaction_v3_count, 64u),
        FIELD_OFFSET(independent_top_level_overlap_count, 72u),
        FIELD_OFFSET(submission_context_overwrite_count, 80u),
        FIELD_OFFSET(token_pair_overwrite_count, 88u),
        FIELD_OFFSET(raw_d589_count, 96u),
        FIELD_OFFSET(tracker_match_count, 104u),
        FIELD_OFFSET(tracker_miss_count, 112u),
        FIELD_OFFSET(token_map_hit_count, 120u),
        FIELD_OFFSET(token_map_miss_count, 128u),
        FIELD_OFFSET(event_enqueue_count, 136u),
        FIELD_OFFSET(event_drop_count, 144u),
        FIELD_OFFSET(event_drop_no_callback_count, 152u),
        FIELD_OFFSET(event_drop_queue_full_count, 160u),
        FIELD_OFFSET(first_overlap_prior_serial, 168u),
        FIELD_OFFSET(first_overlap_new_serial, 176u),
        FIELD_OFFSET(transaction_last_origin, 184u),
        FIELD_OFFSET(outstanding_depth_before_push, 188u),
        FIELD_OFFSET(outstanding_depth_max, 192u),
        FIELD_OFFSET(first_overlap_valid, 196u),
        FIELD_OFFSET(first_overlap_prior_origin, 200u),
        FIELD_OFFSET(first_overlap_new_origin, 204u),
        FIELD_OFFSET(first_overlap_depth_before_push, 208u),
        FIELD_OFFSET(first_overlap_prior_token, 212u),
        FIELD_OFFSET(first_overlap_prior_dcp_id, 216u),
        FIELD_OFFSET(raw_d589_last_wire_id, 220u),
        FIELD_OFFSET(token_map_last_input_id, 224u),
        FIELD_OFFSET(current_token, 228u),
        FIELD_OFFSET(current_dcp_id, 232u),
        FIELD_OFFSET(event_last_drop_reason, 236u),
        FIELD_OFFSET(a407_push_success_count, 240u),
        FIELD_OFFSET(a407_push_failure_count, 248u),
        FIELD_OFFSET(a407_last_core_status, 256u),
        FIELD_OFFSET(first_overlap_push_status, 260u),
        FIELD_OFFSET(first_overlap_push_result_valid, 264u),
        FIELD_OFFSET(reserved_tail, 268u),
        FIELD_OFFSET(raw_d589_m1n1_length_count, 272u),
        FIELD_OFFSET(raw_d589_asahi_length_count, 280u),
        FIELD_OFFSET(raw_d589_other_prefix_count, 288u),
        FIELD_OFFSET(raw_d589_short_parse_failure_count, 296u),
        FIELD_OFFSET(raw_d589_last_input_length, 304u),
        FIELD_OFFSET(reserved_d589_length, 308u),
        FIELD_OFFSET(tracker_notify_attempt_count, 312u),
        FIELD_OFFSET(tracker_notify_delivery_count, 320u),
        FIELD_OFFSET(tracker_notify_drop_null_count, 328u),
        FIELD_OFFSET(token_pair_overwrite_cmd_busy_count, 336u),
        FIELD_OFFSET(token_pair_overwrite_swap_pending_count, 344u),
        FIELD_OFFSET(first_token_overwrite_prior_serial, 352u),
        FIELD_OFFSET(first_token_overwrite_new_serial, 360u),
        FIELD_OFFSET(first_token_overwrite_valid, 368u),
        FIELD_OFFSET(first_token_overwrite_prior_origin, 372u),
        FIELD_OFFSET(first_token_overwrite_new_origin, 376u),
        FIELD_OFFSET(first_token_overwrite_depth_before_push, 380u),
        FIELD_OFFSET(first_token_overwrite_prior_token, 384u),
        FIELD_OFFSET(first_token_overwrite_prior_dcp_id, 388u),
        FIELD_OFFSET(first_token_overwrite_prior_outcome, 392u),
        FIELD_OFFSET(first_token_overwrite_push_status, 396u),
        FIELD_OFFSET(first_token_overwrite_push_result_valid, 400u),
        FIELD_OFFSET(current_origin, 404u),
        FIELD_OFFSET(token_map_last_origin, 408u),
        FIELD_OFFSET(reserved_token_lifetime, 412u),
        FIELD_OFFSET(a407_done_success_count, 416u),
        FIELD_OFFSET(a407_done_failure_count, 424u),
        FIELD_OFFSET(a408_push_success_count, 432u),
        FIELD_OFFSET(a408_push_failure_count, 440u),
        FIELD_OFFSET(a408_reply_accepted_count, 448u),
        FIELD_OFFSET(a408_reply_rejected_count, 456u),
        FIELD_OFFSET(a408_reply_malformed_count, 464u),
        FIELD_OFFSET(a407_done_last_dcp_id, 472u),
        FIELD_OFFSET(a408_push_last_status, 476u),
        FIELD_OFFSET(a408_reply_last_ret, 480u),
        FIELD_OFFSET(a408_reply_last_ret_valid, 484u),
    };
    size_t index;

    if (APPLE_DISPLAY_DIRECT_V3_DIAGNOSTICS_SIGNATURE != UINT32_C(0x44335644) ||
        APPLE_DISPLAY_DIRECT_V3_DIAGNOSTICS_VERSION != 1u ||
        APPLE_DISPLAY_TRANSACTION_OUTCOME_UNAVAILABLE != UINT32_MAX ||
        sizeof(struct apple_display_direct_v3_diagnostics_v1) != 488u) {
        fputs("AppleDisplay DIRECT_V3 diagnostic identity drift\n", stderr);
        return 1;
    }
    for (index = 0; index < sizeof(offsets) / sizeof(offsets[0]); ++index) {
        if (offsets[index].actual != offsets[index].expected) {
            fprintf(stderr,
                    "AppleDisplay DIRECT_V3 diagnostic offset %zu: %zu != %zu\n",
                    index, offsets[index].actual, offsets[index].expected);
            return 1;
        }
    }
    if (APPLE_DISPLAY_TRANSACTION_ORIGIN_NONE != 0 ||
        APPLE_DISPLAY_TRANSACTION_ORIGIN_PROBE != 1 ||
        APPLE_DISPLAY_TRANSACTION_ORIGIN_BRIGHTNESS != 2 ||
        APPLE_DISPLAY_TRANSACTION_ORIGIN_CURSOR != 3 ||
        APPLE_DISPLAY_TRANSACTION_ORIGIN_LEGACY != 4 ||
        APPLE_DISPLAY_TRANSACTION_ORIGIN_VISIBILITY != 5 ||
        APPLE_DISPLAY_TRANSACTION_ORIGIN_V3 != 6 ||
        APPLE_DISPLAY_PRESENT_EVENT_DROP_NONE != 0 ||
        APPLE_DISPLAY_PRESENT_EVENT_DROP_NO_CALLBACK != 1 ||
        APPLE_DISPLAY_PRESENT_EVENT_DROP_QUEUE_FULL != 2) {
        fputs("AppleDisplay DIRECT_V3 diagnostic enum drift\n", stderr);
        return 1;
    }

    puts("AppleDisplay DIRECT_V3 diagnostic ABI: PASS");
    return 0;
}
