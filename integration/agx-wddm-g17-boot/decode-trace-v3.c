/* SPDX-License-Identifier: MIT */
/* Decode AgxwBootTrace (struct agxw_g17_boot_trace) version 1, 2 or 3 as JSON.
 * usage: decode-trace-v3 <trace.bin>
 * Version 2 (stage B, measured waits) appends struct agxw_g17_wait_record;
 * version 3 appends struct agxw_kmd_wait_record (the KMD's stop/teardown
 * drains). Every earlier field keeps its offset. A version 1 blob is exactly
 * AGXW_G17_TRACE_V1_SIZE bytes, version 2 AGXW_G17_TRACE_V2_SIZE, version 3
 * sizeof(the struct); version and size must agree with the blob length.
 * decode-trace.c and decode-trace-v2.c are kept unchanged.
 * The structure uses fixed-width fields only, so the Windows ARM64 layout
 * equals the host layout. */
#include "agxw_agx3_boot.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static const char *stage_name(uint32_t s)
{
    static const char *names[] = {"NONE", "ADMIT", "POWER", "IDENTITY", "UAT_PREPARE",
                                  "PMGR_BOOT_CONTROL", "CPU_START_GFX1", "RTKIT_GFX1",
                                  "CPU_START_GFX", "RTKIT_GFX", "ADOPT_ROOTS", "GRAPH_BUILD",
                                  "GRAPH_BIND", "CONFIRM_ROOTS", "MIRROR_ROOT", "GATING",
                                  "INITDATA_GFX1", "INITDATA_GFX", "OPENINGS", "IDLE_POLICY",
                                  "RUNNING", "SOC_RAISE", "SOC_RESTART_GFX1",
                                  "SOC_RESTART_GFX"};
    return s < sizeof(names) / sizeof(names[0]) ? names[s] : "?";
}

static const char *kmd_wait_name(uint32_t c)
{
    static const char *names[AGXW_KMD_WAIT_CLASSES] = {
        "stop_retire", "submit_drain", "prewarm", "poll_worker", "scheduler_dpc",
        "flip_drain", "context_destroy"};
    return c < AGXW_KMD_WAIT_CLASSES ? names[c] : "?";
}

static const char *wait_name(uint32_t c)
{
    static const char *names[AGXW_G17_WAIT_CLASSES] = {
        "tx_boot", "tx_run", "epmap", "iop", "ap", "initdata", "counters",
        "power", "handoff", "retained_stop", "readback"};
    return c < AGXW_G17_WAIT_CLASSES ? names[c] : "?";
}

#define X32(f) printf("  \"%s\": \"0x%08" PRIx32 "\",\n", #f, t.f)
#define X64(f) printf("  \"%s\": \"0x%016" PRIx64 "\",\n", #f, t.f)
#define U32(f) printf("  \"%s\": %" PRIu32 ",\n", #f, t.f)

int main(int argc, char **argv)
{
    struct agxw_g17_boot_trace t;
    unsigned char extra;
    FILE *f;
    size_t n;
    int v2, v3;
    if (argc != 2 || !(f = fopen(argv[1], "rb")))
        return 2;
    memset(&t, 0, sizeof(t));
    n = fread(&t, 1, sizeof(t), f);
    if (fread(&extra, 1, 1, f) != 0)
        n = sizeof(t) + 1u; /* longer than any known version */
    fclose(f);
    v3 = n == sizeof(t) && t.version == 3u && t.size == sizeof(t);
    v2 = v3 || (n == AGXW_G17_TRACE_V2_SIZE && t.version == 2u && t.size == AGXW_G17_TRACE_V2_SIZE);
    if (t.magic != AGXW_G17_TRACE_MAGIC ||
        !(v2 || (n == AGXW_G17_TRACE_V1_SIZE && t.version == 1u && t.size == AGXW_G17_TRACE_V1_SIZE)))
    {
        fprintf(stderr, "bad trace: %zu bytes, magic %08x, version %u, size %u (expected %u, %u or %zu)\n",
                n, t.magic, t.version, t.size, AGXW_G17_TRACE_V1_SIZE, AGXW_G17_TRACE_V2_SIZE, sizeof(t));
        return 1;
    }
    if (!v2)
        memset(&t.waits, 0, sizeof(t.waits));
    if (!v3)
        memset(&t.kmd_waits, 0, sizeof(t.kmd_waits));
    printf("{\n  \"version\": %u,\n  \"size\": %u,\n", t.version, t.size);
    printf("  \"stage\": \"%s\",\n  \"failed_stage\": \"%s\",\n  \"status\": %d,\n",
           stage_name(t.stage), stage_name(t.failed_stage), t.status);
    X64(detail);
    U32(cpu_started_mask);
    U32(cpu_stop_requested_mask);
    U32(retained);
    X32(power_before[0]);
    X32(power_before[1]);
    X32(power_after[0]);
    X32(power_after[1]);
    X32(id_version);
    X32(id_counts_1);
    X32(core_masks[0]);
    X32(core_masks[1]);
    X32(core_masks[2]);
    U32(total_cores);
    X32(boot_control_before);
    X32(boot_control_after);
    X32(gating_before);
    X32(gating_after);
    for (int i = 0; i < 3; i++)
        printf("  \"root[%d]\": {\"before_start\": \"0x%016" PRIx64 "\", \"adopted\": \"0x%016" PRIx64
               "\", \"secondary_before_mirror\": \"0x%016" PRIx64 "\"},\n",
               i, t.root_before_start[i], t.root_adopted[i], t.secondary_before_mirror[i]);
    U32(secondary_mirrored);
    X64(lower_root);
    X64(upper_root);
    X64(crash_view_va[0]);
    X64(crash_view_va[1]);
    X64(timestamp);
    printf("  \"counters\": {\"before_openings\": [%u,%u,%u,%u,%u,%u], \"after_openings\": "
           "[%u,%u,%u,%u,%u,%u], \"after_idle\": [%u,%u,%u,%u,%u,%u]},\n",
           t.counters_before_openings[0], t.counters_before_openings[1],
           t.counters_before_openings[2], t.counters_before_openings[3],
           t.counters_before_openings[4], t.counters_before_openings[5],
           t.counters_after_openings[0], t.counters_after_openings[1],
           t.counters_after_openings[2], t.counters_after_openings[3],
           t.counters_after_openings[4], t.counters_after_openings[5], t.counters_after_idle[0],
           t.counters_after_idle[1], t.counters_after_idle[2], t.counters_after_idle[3],
           t.counters_after_idle[4], t.counters_after_idle[5]);
    U32(reports_drained);
    U32(trace_records);
    U32(recovery_events);
    U32(graph_state);
    printf("  \"graph_error\": %d,\n  \"uat_status\": %d,\n", t.graph_error, t.uat_status);
    printf("  \"roles\": [\n");
    for (int r = 0; r < 2; r++)
    {
        const struct agxw_g17_role_trace *x = &t.role[r];
        printf("   {\"role\": \"%s\", \"hello\": \"0x%016" PRIx64 "\", \"version\": %u, "
               "\"endpoints0\": \"0x%08x\", \"endpoints1\": \"0x%08x\", \"epmap_messages\": %u, "
               "\"started_system_endpoints\": \"0x%08x\", \"iop_power\": \"0x%x\", \"ap_power\": \"0x%x\", "
               "\"crashlog_request\": \"0x%016" PRIx64 "\", \"crashlog_matches_view\": %u, "
               "\"crashed\": %u, \"initdata_acked\": %u, \"ack_polls\": %u, \"received\": %u, "
               "\"sent\": %u, \"dma_requests\": %u, \"last_dma_request\": \"0x%016" PRIx64 "\", "
               "\"last_dma_physical\": \"0x%016" PRIx64 "\", \"refused_requests\": %u, "
               "\"unexpected\": %u, \"last_unexpected\": \"0x%016" PRIx64 "\", "
               "\"last_unexpected_endpoint\": \"0x%x\", \"syslog_logs\": %u, \"oslog_logs\": %u, "
               "\"app_count\": %u, \"app\": [",
               r ? "GFX1" : "GFX", x->hello, x->version, x->endpoint_bitmap[0], x->endpoint_bitmap[1],
               x->epmap_messages, x->started_system_endpoints, x->iop_power, x->ap_power,
               x->crashlog_request, x->crashlog_matches_view, x->crashed, x->initdata_acked,
               x->ack_polls, x->received, x->sent, x->dma_requests, x->last_dma_request,
               x->last_dma_physical, x->refused_requests, x->unexpected, x->last_unexpected,
               x->last_unexpected_endpoint, x->syslog_logs, x->oslog_logs, x->app_count);
        for (uint32_t i = 0; i < x->app_count && i < AGXW_G17_TRACE_APP_MESSAGES; i++)
            printf("%s{\"ep\": \"0x%02x\", \"msg\": \"0x%016" PRIx64 "\"}", i ? ", " : "",
                   x->app_endpoint[i], x->app[i]);
        printf("]}%s\n", r ? "" : ",");
    }
    printf("  ]%s\n", v2 ? "," : "");
    if (v2)
    {
        printf("  \"waits\": {\n");
        for (uint32_t c = 0; c < AGXW_G17_WAIT_CLASSES; c++)
            printf("   \"%s\": {\"max_us\": %u, \"timeout_us\": %u, \"waits\": %u, \"timeouts\": %u, "
                   "\"backstops\": %u}%s\n",
                   wait_name(c), t.waits.max_us[c], t.waits.timeout_us[c], t.waits.waits[c],
                   t.waits.timeouts[c], t.waits.backstops[c],
                   c + 1u < AGXW_G17_WAIT_CLASSES ? "," : "");
        printf("  }%s\n", v3 ? "," : "");
    }
    if (v3)
    {
        printf("  \"kmd_waits\": {\n");
        for (uint32_t c = 0; c < AGXW_KMD_WAIT_CLASSES; c++)
            printf("   \"%s\": {\"max_us\": %u, \"timeout_us\": %u, \"waits\": %u, \"timeouts\": %u, "
                   "\"backstops\": %u}%s\n",
                   kmd_wait_name(c), t.kmd_waits.max_us[c], t.kmd_waits.timeout_us[c],
                   t.kmd_waits.waits[c], t.kmd_waits.timeouts[c], t.kmd_waits.backstops[c],
                   c + 1u < AGXW_KMD_WAIT_CLASSES ? "," : "");
        printf("  }\n");
    }
    printf("}\n");
    return 0;
}
