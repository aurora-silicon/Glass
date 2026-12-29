/* SPDX-License-Identifier: MIT */
#include "../AppleDisplayStartTelemetry.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-display-start-telemetry: FAIL: %s\n", what);
        exit(1);
    }
}

int main(void)
{
    check(APPLE_DISPLAY_START_TELEMETRY_VERSION == 6u,
          "v6 identity accompanies the appended IOMFB client record");
    check(sizeof(struct apple_display_start_telemetry_v1) == 264u,
          "fixed record size");
    check(offsetof(struct apple_display_start_telemetry_v1, terminal_status) ==
              24u,
          "status block offset");
    check(offsetof(struct apple_display_start_telemetry_v1, physical_address) ==
              56u,
          "physical block offset");
    check(offsetof(struct apple_display_start_telemetry_v1, width) == 80u,
          "display information offset");
    check(APPLE_DISPLAY_START_STAGE_COMPLETE == 11,
          "append-only stage numbering");
    check(offsetof(struct apple_display_start_telemetry_v1,
                   dcp_takeover_status) == 160u,
          "v3 takeover result appended after the v2 prefix");
    check(offsetof(struct apple_display_start_telemetry_v1,
                   dcp_cleanup_status) == 164u,
          "v3 cleanup result follows takeover result");
    check(offsetof(struct apple_display_start_telemetry_v1,
                   dcpep_ready) == 168u,
          "v4 dcpep readiness appended after the v3 prefix");
    check(offsetof(struct apple_display_start_telemetry_v1,
                   dcpep_init_status) == 172u,
          "v4 dcpep terminal status follows readiness");
    check(offsetof(struct apple_display_start_telemetry_v1,
                   dcpep_core_status) == 176u,
          "v5 exact core status preserves the v4 prefix");
    check(offsetof(struct apple_display_start_telemetry_v1,
                   dcpep_init_elapsed_us) == 184u,
          "v5 elapsed-time transcript is naturally packed");
    check(offsetof(struct apple_display_start_telemetry_v1,
                   dcpep_set_shmem_payload) == 200u,
          "v5 outgoing SetShmem word is retained exactly");
    check(offsetof(struct apple_display_start_telemetry_v1,
                   dcpep_first_payload) == 208u,
          "v5 first endpoint word follows SetShmem");
    check(offsetof(struct apple_display_start_telemetry_v1,
                   dcpep_init_ignored_count) == 228u,
          "v5 ignored-message count keeps its position");
    check(APPLE_DISPLAY_DCPEP_CORE_NOT_ATTEMPTED == INT32_C(0x7fffffff),
          "not-attempted core status has an unambiguous sentinel");
    check(offsetof(struct apple_display_start_telemetry_v1,
                   dcp_client_mode) == 232u,
          "v6 client mode appended after the v5 prefix");
    check(offsetof(struct apple_display_start_telemetry_v1,
                   iomfb_client_open) == 236u,
          "v6 achieved-mode flag follows the selected mode");
    check(offsetof(struct apple_display_start_telemetry_v1,
                   iomfb_open_status) == 240u,
          "v6 open status follows the flags");
    check(offsetof(struct apple_display_start_telemetry_v1,
                   iomfb_last_unknown_id) == 260u,
          "v6 first-stranger id closes the record");
    check(APPLE_DISPLAY_IOMFB_OPEN_NOT_ATTEMPTED == INT32_C(0x7fffffff),
          "not-attempted IOMFB open has an unambiguous sentinel");
    check(APPLE_DISPLAY_START_SOURCE_RETAINED_DART == 2,
          "source numbering");
    puts("apple-display-start-telemetry: fixed registry ABI passed");
    return 0;
}
