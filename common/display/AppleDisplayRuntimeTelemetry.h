/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_RUNTIME_TELEMETRY_H
#define ASI_APPLE_DISPLAY_RUNTIME_TELEMETRY_H

#include <stdint.h>

/*
 * Durable runtime telemetry for the present/visibility path.
 *
 * WHY.  Start telemetry ends at StartDevice: it can say the driver painted
 * the framebuffer black and is holding SourceVisible = FALSE, and nothing
 * more.  The 2026-08-06 hardware state -- panel dark, DWM and LogonUI
 * compositing, ACPI\NTAS0070 CM_PROB_NONE, start record COMPLETE -- is
 * invisible to it, because the question is what dxgkrnl did NEXT:
 * did CommitVidPn arrive and succeed, did SetVidPnSourceVisibility(TRUE)
 * ever fire, and is PresentDisplayOnly reaching the blit or being swallowed
 * by its silent drop gate (which returns STATUS_SUCCESS for hidden or
 * uncommitted sources, by WDDM contract -- AppleDisplay.c, "nothing
 * displayable; do not fail presents").  This record makes each of those
 * links individually readable from the registry after the fact, which is
 * exactly when the panel being dark means nothing interactive is available.
 *
 * DISCIPLINE (the same two rules as every other telemetry record in this
 * repo, learned expensively):
 *   - every field has a real setter in exactly one DDI path, and
 *   - `sampled` carries a companion bit per group so a zero is never
 *     ambiguous between "measured zero" and "never measured".
 * There is deliberately NO VSync field: this hardware has no VSync source
 * (docs/j414s-display-driver.md SS4) and the driver registers no
 * DxgkDdiControlInterrupt, so a VSync counter would be a field with no
 * setter -- the exact class of lie the sampled-bit rule exists to prevent.
 *
 * The record is REG_BINARY `AppleDisplayRuntimeTelemetryV1` under
 * PLUGPLAY_REGKEY_DEVICE (the `Device Parameters` subkey of the PnP
 * hardware key), beside the start record.  Publishing is throttled on the
 * present hot path (first event of each kind immediately and flushed, then
 * every 128th, unflushed) and immediate for the rare commit/visibility
 * events, so a 120 Hz present stream costs about one registry write per
 * second, from PASSIVE_LEVEL only and never under DcpRuntimeLock.
 *
 * `*_bytes` fields count REQUESTED destination-rect bytes (area x 4), before
 * the present core's clipping.  They answer "are pixels being pushed", not
 * "exactly how many pixels landed"; treating them as exact would overstate
 * writes for rects that clip.
 */

#define APPLE_DISPLAY_RUNTIME_TELEMETRY_SIGNATURE UINT32_C(0x54524441) /* ADRT */
#define APPLE_DISPLAY_RUNTIME_TELEMETRY_VERSION 5u
#define APPLE_DISPLAY_RUNTIME_TELEMETRY_VALUE L"AppleDisplayRuntimeTelemetryV1"

/* Group-sampled bits: set the first time the owning path records anything. */
#define APPLE_DISPLAY_RUNTIME_SAMPLED_COMMIT UINT32_C(0x00000001)
#define APPLE_DISPLAY_RUNTIME_SAMPLED_VISIBILITY UINT32_C(0x00000002)
#define APPLE_DISPLAY_RUNTIME_SAMPLED_PRESENT_BLIT UINT32_C(0x00000004)
#define APPLE_DISPLAY_RUNTIME_SAMPLED_PRESENT_DROP UINT32_C(0x00000008)
#define APPLE_DISPLAY_RUNTIME_SAMPLED_PRESENT_REJECT UINT32_C(0x00000010)
#define APPLE_DISPLAY_RUNTIME_SAMPLED_DMM UINT32_C(0x00000020)
#define APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS UINT32_C(0x00000040)

/* Which internal call of EnumVidPnCofuncModality failed last (v2).  The
 * 2026-08-06 run measured `enum_cofunc last = STATUS_GRAPHICS_INVALID_
 * FREQUENCY` and the single status could not say WHICH of the ~12 fallible
 * calls inside produced it -- target pfnAddMode (signal validation) and
 * pfnAssignTargetModeSet (monitor cofunctionality) mean opposite fixes.
 * The v2 fallback-status field is retained for ABI stability; current full
 * WDDM2 drivers store STATUS_NOT_SUPPORTED there because WDDM2 rejects the
 * BasicDisplay/KMDOD wildcard and the target set uses the explicit timing. */
#define APPLE_DISPLAY_ENUM_STEP_NONE 0u
#define APPLE_DISPLAY_ENUM_STEP_QUERY_VIDPN_INTERFACE 1u
#define APPLE_DISPLAY_ENUM_STEP_GET_TOPOLOGY 2u
#define APPLE_DISPLAY_ENUM_STEP_VALIDATE_PATH 3u
#define APPLE_DISPLAY_ENUM_STEP_SOURCE_ACQUIRE 4u
#define APPLE_DISPLAY_ENUM_STEP_SOURCE_PINNED_QUERY 5u
#define APPLE_DISPLAY_ENUM_STEP_SOURCE_RELEASE_OLD 6u
#define APPLE_DISPLAY_ENUM_STEP_SOURCE_CREATE 7u
#define APPLE_DISPLAY_ENUM_STEP_SOURCE_ADD_MODE 8u
#define APPLE_DISPLAY_ENUM_STEP_SOURCE_ASSIGN 9u
#define APPLE_DISPLAY_ENUM_STEP_SOURCE_RELEASE 10u
#define APPLE_DISPLAY_ENUM_STEP_TARGET_ACQUIRE 11u
#define APPLE_DISPLAY_ENUM_STEP_TARGET_PINNED_QUERY 12u
#define APPLE_DISPLAY_ENUM_STEP_TARGET_RELEASE_OLD 13u
#define APPLE_DISPLAY_ENUM_STEP_TARGET_CREATE 14u
#define APPLE_DISPLAY_ENUM_STEP_TARGET_ADD_MODE 15u
#define APPLE_DISPLAY_ENUM_STEP_TARGET_ASSIGN 16u
#define APPLE_DISPLAY_ENUM_STEP_TARGET_RELEASE 17u
#define APPLE_DISPLAY_ENUM_STEP_PATH_UPDATE 18u
#define APPLE_DISPLAY_ENUM_STEP_PATH_NEXT 19u

struct apple_display_runtime_telemetry_v1 {
    uint32_t signature;
    uint32_t version;
    uint32_t size;
    uint32_t sampled; /* APPLE_DISPLAY_RUNTIME_SAMPLED_* */

    uint64_t bytes_blitted_total; /* requested dest bytes, all executed presents */
    uint64_t last_present_bytes;  /* requested dest bytes, last executed present */

    /* DxgkDdiCommitVidPn.  committed/committed_source_id mirror the device
     * state at the last publish, so a stale mirror cannot outlive the next
     * event. */
    uint32_t commit_calls;
    uint32_t commit_failures;
    int32_t last_commit_status;
    uint32_t committed;
    uint32_t committed_source_id;

    /* DxgkDdiSetVidPnSourceVisibility.  last_visibility_value is the value
     * dxgkrnl PASSED; source_visible is what the device holds after the
     * call.  They differ exactly when the call failed. */
    uint32_t visibility_calls;
    uint32_t visibility_on_calls;
    uint32_t visibility_off_calls;
    int32_t last_visibility_status;
    uint32_t last_visibility_value;
    uint32_t source_visible;

    /* DxgkDdiPresentDisplayOnly -- the executed path. */
    uint32_t present_calls; /* entered the DDI with valid parameters */
    uint32_t present_blits; /* passed the gate and executed the copy */
    uint32_t present_failures;
    int32_t last_present_status;
    uint32_t last_present_fullscreen;
    uint32_t last_present_dirty_rects;
    uint32_t last_present_moves;
    int32_t last_present_rect_left; /* last executed dest rect */
    int32_t last_present_rect_top;
    int32_t last_present_rect_right;
    int32_t last_present_rect_bottom;

    /* The silent drop gate, counted PER REASON in gate order.  The gate
     * returns STATUS_SUCCESS by WDDM contract, so these counters are the
     * only place a dropped present is visible at all.  One read names the
     * failing precondition. */
    uint32_t present_dropped_total;
    uint32_t present_dropped_not_started;
    uint32_t present_dropped_not_committed;
    uint32_t present_dropped_not_visible;
    uint32_t present_dropped_no_framebuffer;
    uint32_t present_dropped_wrong_source;
    uint32_t present_rejected_bpp; /* BytesPerPixel != 4; the one failing gate */

    /* DMM/monitor probe path, counts plus last status.  If commit_calls is
     * zero these are what separate "DMM tried to build a VidPN and gave up"
     * from "DMM never even asked" -- each is set by exactly one DDI:
     * IsSupportedVidPn, EnumVidPnCofuncModality, RecommendMonitorModes,
     * UpdateActiveVidPnPresentPath, QueryChildRelations, QueryChildStatus,
     * QueryDeviceDescriptor. */
    uint32_t is_supported_vidpn_calls;
    int32_t last_is_supported_vidpn_status;
    uint32_t is_supported_vidpn_no; /* answered "not supported" */
    uint32_t enum_cofunc_calls;
    int32_t last_enum_cofunc_status;
    uint32_t recommend_monitor_modes_calls;
    int32_t last_recommend_monitor_modes_status;
    uint32_t update_active_path_calls;
    int32_t last_update_active_path_status;
    uint32_t query_child_relations_calls;
    uint32_t query_child_status_calls;
    uint32_t query_device_descriptor_calls;
    int32_t last_query_device_descriptor_status;

    /* v2: the first failing internal call of the last failing
     * EnumVidPnCofuncModality, and the status it returned.  Gated by the
     * DMM sampled bit. */
    uint32_t enum_cofunc_fail_step; /* APPLE_DISPLAY_ENUM_STEP_* */
    int32_t enum_cofunc_fail_substatus;

    /* v2: pfnAddMode evidence for the target mode.  native_add_status is the
     * fully specified WDDM2 target timing; fallback_add_status is
     * STATUS_NOT_SUPPORTED in current drivers and retained for ABI stability.
     * The monitor set carries the same fully specified timing. */
    int32_t target_native_add_status;
    int32_t target_fallback_add_status;

    /* v3: the HW-capability query that DMM performs while functionalizing a
     * VidPN.  Rotation plus color conversion is the contract used by the
     * Microsoft KMDOD samples and the working UTM/Neptune display driver.
     * Keeping the exact query IDs and returned bits in the durable record
     * distinguishes "DMM never asked" from a rejected capability shape. */
    uint32_t query_vidpn_hwcap_calls;
    int32_t last_query_vidpn_hwcap_status;
    uint32_t last_query_vidpn_hwcap_source_id;
    uint32_t last_query_vidpn_hwcap_target_id;
    uint32_t last_query_vidpn_hwcap_rotation;
    uint32_t last_query_vidpn_hwcap_color_convert;

    /* v4: enough state to distinguish a productive DMM cofunctionality
     * search from a pivot cycle that keeps rebuilding the same one-path
     * VidPN.  The *_seen/rebuilds/update fields are cumulative across this
     * StartDevice epoch; the last-* fields describe the most recent path
     * passed to EnumVidPnCofuncModality.  Support masks use the WDK bit
     * positions (scaling: identity..custom bits 0..4, rotation:
     * identity..offset270 bits 0..7). */
    uint32_t recommend_functional_calls;
    int32_t last_recommend_functional_status;
    uint32_t enum_pivot_uninitialized_calls;
    uint32_t enum_pivot_source_calls;
    uint32_t enum_pivot_target_calls;
    uint32_t enum_pivot_scaling_calls;
    uint32_t enum_pivot_rotation_calls;
    uint32_t enum_pivot_no_pivot_calls;
    uint32_t enum_last_pivot_type;
    uint32_t enum_last_pivot_source_id;
    uint32_t enum_last_pivot_target_id;
    uint32_t enum_paths_seen;
    uint32_t enum_last_path_source_id;
    uint32_t enum_last_path_target_id;
    uint32_t enum_source_pinned_seen;
    uint32_t enum_source_unpinned_seen;
    uint32_t enum_source_rebuilds;
    uint32_t enum_target_pinned_seen;
    uint32_t enum_target_unpinned_seen;
    uint32_t enum_target_rebuilds;
    uint32_t enum_path_updates;
    uint32_t enum_last_scaling;
    uint32_t enum_last_scaling_support_before;
    uint32_t enum_last_scaling_support_after;
    uint32_t enum_last_rotation;
    uint32_t enum_last_rotation_support_before;
    uint32_t enum_last_rotation_support_after;
    uint32_t enum_last_target_color_basis;

    /* Publish bookkeeping.  publish_failures is incremented in memory when a
     * registry write fails and becomes visible in the NEXT successful
     * publish -- it can never be exact at the moment of failure, only
     * cumulative after recovery. */
    uint32_t publish_count;
    uint32_t publish_failures;

    /* v4 ended at an 8-byte-aligned size and carried four bytes of implicit
     * tail padding.  Name that slot before appending v5 so old field offsets
     * and the decoder's padding-free wire-layout invariant both remain true. */
    uint32_t reserved0;

    /* v5: Windows brightness v1 and the A408 transport.  Desired state is
     * durable across D3/D0 and RTKit reboot. applied_* advances only after a
     * successful A408 carrying the desired DAC; pending remains set after a
     * transport/protocol failure so the next present or resume retries it. */
    uint32_t brightness_interface_queries;
    uint32_t brightness_interface_rejections;
    uint32_t brightness_get_possible_calls;
    uint32_t brightness_get_calls;
    uint32_t brightness_set_calls;
    uint32_t brightness_set_failures;
    int32_t last_brightness_status;
    uint32_t desired_brightness_percent;
    uint32_t desired_brightness_nits;
    uint32_t desired_brightness_dac;
    uint32_t applied_brightness_percent;
    uint32_t applied_brightness_nits;
    uint32_t applied_brightness_dac;
    uint32_t brightness_update_pending;
    uint32_t brightness_apply_count;
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct apple_display_runtime_telemetry_v1) == 424u,
               "ADRT ABI size changed without a version bump");
#endif

#endif
