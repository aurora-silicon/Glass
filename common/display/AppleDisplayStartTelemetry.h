/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_START_TELEMETRY_H
#define ASI_APPLE_DISPLAY_START_TELEMETRY_H

#include <stdint.h>

#define APPLE_DISPLAY_START_TELEMETRY_SIGNATURE UINT32_C(0x54534441) /* ADST */
#define APPLE_DISPLAY_START_TELEMETRY_VERSION 6u
#define APPLE_DISPLAY_START_TELEMETRY_VALUE L"AppleDisplayStartTelemetryV1"
#define APPLE_DISPLAY_DCPEP_CORE_NOT_ATTEMPTED INT32_C(0x7fffffff)

enum apple_display_start_stage {
    APPLE_DISPLAY_START_STAGE_NONE = 0,
    APPLE_DISPLAY_START_STAGE_ENTERED = 1,
    APPLE_DISPLAY_START_STAGE_DEVICE_INFO = 2,
    APPLE_DISPLAY_START_STAGE_DCP_PREPARE = 3,
    APPLE_DISPLAY_START_STAGE_POST_ACQUIRE = 4,
    APPLE_DISPLAY_START_STAGE_RETAINED_DISCOVERY = 5,
    APPLE_DISPLAY_START_STAGE_FRAMEBUFFER_MAP = 6,
    APPLE_DISPLAY_START_STAGE_INITIAL_BLACK = 7,
    APPLE_DISPLAY_START_STAGE_DART_ADOPT = 8,
    APPLE_DISPLAY_START_STAGE_EDID = 9,
    APPLE_DISPLAY_START_STAGE_TIMING = 10,
    APPLE_DISPLAY_START_STAGE_COMPLETE = 11,
};

enum apple_display_start_source {
    APPLE_DISPLAY_START_SOURCE_NONE = 0,
    APPLE_DISPLAY_START_SOURCE_POST = 1,
    APPLE_DISPLAY_START_SOURCE_RETAINED_DART = 2,
};

#define APPLE_DISPLAY_START_FLAG_POST_OWNED UINT32_C(0x00000001)
#define APPLE_DISPLAY_START_FLAG_FALLBACK_ACTIVE UINT32_C(0x00000002)
#define APPLE_DISPLAY_START_FLAG_START_WROTE_PIXELS UINT32_C(0x00000004)

/* Fixed-width REG_BINARY record written under the PnP device key. Status
 * values are signed NTSTATUS mirrors; every DXGK_DISPLAY_INFORMATION field
 * and retained-discovery result needed for offline diagnosis is explicit. */
struct apple_display_start_telemetry_v1 {
    uint32_t signature;
    uint32_t version;
    uint32_t size;
    uint32_t stage;
    uint32_t source;
    uint32_t flags;
    int32_t terminal_status;
    int32_t device_info_status;
    int32_t dcp_prepare_status;
    int32_t acquire_post_status;
    int32_t retained_discovery_status;
    int32_t framebuffer_map_status;
    int32_t initial_black_status;
    int32_t dart_adopt_status;
    uint64_t physical_address;
    uint64_t retained_device_address;
    uint64_t retained_mapped_length;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t color_format;
    uint32_t target_id;
    uint32_t acpi_id;
    uint32_t reserved0;
    uint32_t reserved1;

    /* v2: the DCP takeover (rung b) evidence, synced from the RTKit
     * platform on every publish so the record survives a takeover that
     * hangs or crashes the guest.  dcp_boot_stage is the monotonic
     * APPLE_DISPLAY_DCP_BOOT_* enum (AppleDisplayRtkitPlatform.h); 0 means
     * the takeover never ran (gate off) -- its own honest sentinel.
     * swap_complete_input_size is the observed D589 in_len, THE datum that
     * resolves the m1n1-vs-Asahi payload conflict (architecture doc
     * SS9.2); 0 means no D589 was ever seen. */
    uint32_t dcp_boot_stage;
    uint32_t dcp_takeover_active;
    uint32_t dcp_rtkit_crashed;
    uint32_t dcp_panel_powered;
    uint32_t dcp_timing_count;
    uint32_t dcpep_callbacks_seen;
    uint32_t dcpep_callbacks_declined;
    uint32_t dcpep_last_declined_tag; /* 4 tag chars, e.g. 'D110' */
    uint32_t swaps_submitted;
    uint32_t swaps_completed;
    uint32_t swap_complete_input_size;
    uint32_t swap_complete_layout;

    /* v3: exact result of the opt-in takeover attempt and its rollback.
     * v2 stopped its durable record at DART_ADOPT/STATUS_PENDING before
     * calling AppleDisplayRtkitPlatformBoot.  A boot or cleanup failure
     * therefore discarded the only two statuses that identify the failing
     * side of that boundary.  STATUS_NOT_SUPPORTED means the gate was off
     * or the retained surface was unavailable, so no attempt was made. */
    int32_t dcp_takeover_status;
    int32_t dcp_cleanup_status;

    /* v4: endpoint 0x37 initialization is optional, so a successful DCP/iBoot
     * takeover does not prove that exact swap retirement is available.
     * dcpep_init_status is the terminal NTSTATUS for that optional handshake;
     * STATUS_NOT_SUPPORTED means it was never attempted. */
    uint32_t dcpep_ready;
    int32_t dcpep_init_status;

    /* v5: exact endpoint-0x37 SetShmem transcript.  v4 collapsed the three
     * distinct runtime failures (protocol/range/firmware) into one NTSTATUS
     * and did not preserve the offending wire word, so hardware could prove
     * only "failed before callback accounting".  The raw 64-bit words keep
     * this append-only record useful across future protocol discoveries;
     * message type/context/ACK/offset/length are decoded offline rather than
     * being irreversibly pre-interpreted here. */
    int32_t dcpep_core_status;
    uint32_t dcpep_init_poll_count;
    uint64_t dcpep_init_elapsed_us;
    uint64_t dcpep_shmem_dva;
    uint64_t dcpep_set_shmem_payload;
    uint64_t dcpep_first_payload;
    uint64_t dcpep_last_payload;
    uint32_t dcpep_init_message_count;
    uint32_t dcpep_init_ignored_count;

    /* v6: IOMFB AP-client bring-up evidence.  dcp_client_mode is the knob as
     * READ at this start (0 iboot / 1 iomfb) -- distinct from
     * iomfb_client_open, which is the mode ACHIEVED.  iomfb_open_status is
     * the core chain status (0 OK; ASI_DCP_IOMFB_* negatives; the
     * NOT_ATTEMPTED sentinel when the mode was iboot or dcpep never
     * initialized) and iomfb_open_step names the A401..A411 step reached.
     * The storm counters answer the first hardware question outright: did
     * the boot storm arrive, was every callback modeled, and if not, which
     * id was the first stranger. */
    uint32_t dcp_client_mode;
    uint32_t iomfb_client_open;
    int32_t iomfb_open_status;
    uint32_t iomfb_open_step;
    int32_t iomfb_boot1_status;
    uint32_t iomfb_storm_handled;
    uint32_t iomfb_storm_unknown;
    uint32_t iomfb_last_unknown_id;
};

#define APPLE_DISPLAY_IOMFB_OPEN_NOT_ATTEMPTED INT32_C(0x7fffffff)

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct apple_display_start_telemetry_v1) == 264u,
               "ADST ABI size changed without a version bump");
#endif

#endif
