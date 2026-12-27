/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_DIAGNOSTICS_H
#define ASI_APPLE_DISPLAY_DIAGNOSTICS_H

/* Host/user/kernel-shared, read-only AppleDisplay diagnostic ABI. */
#include <stdint.h>

#define APPLE_DISPLAY_DEBUG_SIGNATURE 0x5053444Au /* "JDSP" */
#define APPLE_DISPLAY_DEBUG_VERSION   5u
#define APPLE_DISPLAY_ESCAPE_SIGNATURE 0x5345444Au /* "JDES" */
#define APPLE_DISPLAY_ESCAPE_VERSION   1u
#define APPLE_DISPLAY_ESCAPE_QUERY_SNAPSHOT 1u

/* Stable, bounded state snapshot. Keep additions append-only and bump the
 * version if the interpretation of any existing field changes. */
struct apple_display_debug_snapshot {
    uint32_t signature;
    uint32_t version;
    uint32_t size;
    uint32_t reason;
    uint32_t started;
    uint32_t post_display_owned;
    uint32_t dcp_present;
    uint32_t dcp_takeover_active;
    uint32_t inherited_framebuffer_ready;
    uint32_t iboot_ready;
    uint32_t panel_powered;
    uint32_t rtkit_crashed;
    uint32_t boot_stage;
    uint32_t timing_count;
    uint32_t color_count;
    uint32_t mapped_scanout_count;
    uint32_t external_scanout_active;
    uint32_t runtime_lock_acquired;
    uint64_t scanout_ownership_epoch;
    uint64_t post_framebuffer_physical;
    uint64_t inherited_framebuffer_dva;
    uint64_t dcp_dart_root_physical;
    uint64_t scanout_dart_root_physical;
    uint32_t retained_fallback_active;
    uint32_t start_source;
    /*
     * v3: present-completion evidence.
     *
     * swap_complete_input_size is the highest-value field here. It is the
     * observed in_len of a D589 swap_complete_ap_gated callback, and it
     * resolves the unresolved m1n1/Asahi payload conflict outright
     * (docs/j414s-display-driver.md SS9.2): 0x6F0 means m1n1's V13_5 layout,
     * 0x6D7 means Asahi's >= 13.2 layout, anything else means neither source
     * describes this firmware. Zero means no D589 has ever arrived, which is
     * itself the answer to "is the completion path live?".
     */
    uint32_t swap_complete_input_size;
    uint32_t swap_complete_layout;
    uint32_t swaps_submitted;
    uint32_t swaps_completed;
    uint32_t swaps_abandoned;
    /*
     * dcpep_callbacks_seen == 0 after a successful takeover means DCP never
     * called back at all and the completion path is untested regardless of
     * what else succeeded. dcpep_callbacks_declined climbing names callbacks
     * this driver does not model; dcpep_last_declined_tag holds the first
     * one's four ASCII bytes, little-endian packed (e.g. "D411").
     */
    uint32_t dcpep_callbacks_seen;
    uint32_t dcpep_callbacks_declined;
    uint32_t dcpep_last_declined_tag;
    /* Phase-model health. resyncs climbing in steady state means the phase
     * estimate is being rebuilt rather than tracked. */
    uint32_t swap_phase_resyncs;
    /*
     * Interrupt-delivery evidence. Only ever non-zero on a firmware build with
     * NTASI_ENABLE_DISPLAY_INTERRUPTS=1; see docs/j414s-display-driver.md SS8.3.
     *
     * isr_entries != 0 is the one fact no offline work can establish: that
     * these AIC lines reach a display-only miniport at all. isr_messages
     * additionally says inbound DCP data arrived by interrupt rather than by
     * polling. isr_dropped != 0 means the DPC fell behind the ISR.
     */
    uint32_t isr_entries;
    uint32_t isr_entries_not_ours;
    uint32_t isr_messages;
    uint32_t isr_dropped;
    /* v5: brightness-v1 policy and accepted A408 truth.  Interface-enabled
     * is a per-start capability gate; pending means desired survived a power
     * transition or failed/busy transaction and still needs an accepted A408. */
    uint32_t brightness_v1_configured;
    uint32_t brightness_interface_enabled;
    uint32_t brightness_maximum_nits;
    uint32_t desired_brightness_percent;
    uint32_t desired_brightness_nits;
    uint32_t desired_brightness_dac;
    uint32_t applied_brightness_percent;
    uint32_t applied_brightness_nits;
    uint32_t applied_brightness_dac;
    uint32_t brightness_update_pending;
    uint32_t brightness_interface_queries;
    uint32_t brightness_interface_rejections;
    uint32_t brightness_get_possible_calls;
    uint32_t brightness_get_calls;
    uint32_t brightness_set_calls;
    uint32_t brightness_set_failures;
    int32_t last_brightness_status;
    uint32_t brightness_apply_count;
};

/* D3DKMT_ESCAPE_DRIVERPRIVATE request/response. The caller initializes the
 * four leading fields; the driver fills snapshot without changing them. */
struct apple_display_escape_v1 {
    uint32_t signature;
    uint32_t version;
    uint32_t size;
    uint32_t operation;
    struct apple_display_debug_snapshot snapshot;
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct apple_display_debug_snapshot) == 248u,
               "JDSP ABI size changed without a version bump");
_Static_assert(sizeof(struct apple_display_escape_v1) == 264u,
               "JDES ABI size changed without a version bump");
#endif

#endif
