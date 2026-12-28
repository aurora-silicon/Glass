/* SPDX-License-Identifier: MIT */
/*
 * Minimal D3DKMT Stage-2 memory probe for AppleAgxWddm.
 *
 * This deliberately bypasses D3D, DXGI and Vulkan. It answers the two hardware
 * questions that gate the D3DKMT Honeykrisp winsys:
 *
 *   1. Does VidMm accept the miniport's native 16 KiB UAT geometry?
 *   2. Does ReserveGpuVirtualAddress honour an exact non-zero BaseAddress?
 *
 * Success additionally proves CreateDevice, CreatePagingQueue,
 * CreateAllocation2, MakeResident, MapGpuVirtualAddress, Lock2/Unlock2 and
 * teardown all route through dxgkrnl without falling back to a private render
 * node.
 */

#include <windows.h>
#include <d3dkmthk.h>

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_contract.h"
#include "agxw_diagnostics.h"
#include "../../../common/display/AppleDisplayDirectV3Diagnostics.h"

#define PROBE_BYTES UINT64_C(0x10000)
#define PROBE_GPU_VA UINT64_C(0x0000000100000000)
#define PROBE_TIMEOUT_MS UINT64_C(5000)
#define HONEYKRISP_KERNEL_HEAP_SIZE UINT64_C(0x0000000800000000)
#define HONEYKRISP_KERNEL_START \
    (AGXW_VM_USER_END - HONEYKRISP_KERNEL_HEAP_SIZE)

struct probe_va_range {
    UINT64 base;
    UINT64 size;
};

static int
status_failed(const char *stage, NTSTATUS status)
{
    fprintf(stderr, "FAIL stage=%s status=0x%08" PRIx32 "\n",
            stage, (uint32_t)status);
    return 0;
}

static int
wait_paging_fence(const volatile UINT64 *cpu_fence, UINT64 value,
                  const char *stage)
{
    const ULONGLONG deadline = GetTickCount64() + PROBE_TIMEOUT_MS;

    if (value == 0)
        return 1;
    if (cpu_fence == NULL) {
        fprintf(stderr, "FAIL stage=%s reason=no_cpu_fence\n", stage);
        return 0;
    }

    while (*cpu_fence < value) {
        if (GetTickCount64() >= deadline) {
            fprintf(stderr,
                    "FAIL stage=%s reason=timeout expected=%" PRIu64
                    " observed=%" PRIu64 "\n",
                    stage, (uint64_t)value, (uint64_t)*cpu_fence);
            return 0;
        }
        Sleep(1);
    }

    return 1;
}

static int
reserve_exact(D3DKMT_HANDLE paging_queue,
              const volatile UINT64 *paging_fence,
              const struct probe_va_range *range,
              const char *stage,
              UINT64 *reserved_va)
{
    D3DDDI_RESERVEGPUVIRTUALADDRESS reserve = {0};
    NTSTATUS status;

    if (range == NULL || reserved_va == NULL || range->size == 0 ||
        range->base > UINT64_MAX - range->size) {
        fprintf(stderr, "FAIL stage=%s reason=bad_range\n", stage);
        return 0;
    }

    reserve.hPagingQueue = paging_queue;
    reserve.BaseAddress = range->base;
    reserve.MinimumAddress = range->base;
    reserve.MaximumAddress = range->base + range->size;
    reserve.Size = range->size;
    reserve.ReservationType = D3DDDIGPUVIRTUALADDRESS_RESERVE_NO_ACCESS;

    status = D3DKMTReserveGpuVirtualAddress(&reserve);
    if (status < 0) {
        status_failed(stage, status);
        return 0;
    }
    *reserved_va = reserve.VirtualAddress;
    if (!wait_paging_fence(paging_fence, reserve.PagingFenceValue, stage))
        return 0;
    if (*reserved_va != range->base) {
        fprintf(stderr,
                "FAIL stage=%s reason=base_relocated requested=0x%016" PRIx64
                " returned=0x%016" PRIx64 "\n",
                stage, (uint64_t)range->base, (uint64_t)*reserved_va);
        return 0;
    }
    printf("PASS stage=%s base=0x%016" PRIx64 " size=0x%016" PRIx64
           " fence=%" PRIu64 "\n",
           stage, (uint64_t)*reserved_va, (uint64_t)range->size,
           (uint64_t)reserve.PagingFenceValue);
    return 1;
}

static int
identity_is_ours(const struct agxw_adapter_identity *identity,
                 int allow_extended_params)
{
    int params_ok;

    if (identity == NULL)
        return 0;
    params_ok = identity->params_blob_size == AGXW_PARAMS_GLOBAL_SIZE ||
                (allow_extended_params &&
                 identity->params_blob_size == AGXW_PARAMS_GLOBAL_G17_SIZE);
    return identity->magic == AGXW_ADAPTER_IDENTITY_MAGIC &&
           identity->version == AGXW_ADAPTER_IDENTITY_VERSION &&
           identity->struct_size == sizeof(*identity) &&
           identity->contract_version == AGXW_CONTRACT_VERSION &&
           params_ok &&
           identity->submit_private_max_version >=
               AGXW_SUBMIT_PRIVATE_VERSION_V3;
}

static int
query_paging_diagnostics(D3DKMT_HANDLE adapter,
                         struct agxw_paging_diagnostics *diagnostics,
                         UINT *out_query_size)
{
    static const UINT sizes[] = {
        (UINT)sizeof(struct agxw_paging_diagnostics),
        (UINT)AGXW_PAGING_DIAGNOSTICS_V142_SIZE
    };
    size_t index;

    if (diagnostics == NULL)
        return 0;
    for (index = 0u; index < sizeof(sizes) / sizeof(sizes[0]); index++) {
        D3DKMT_QUERYADAPTERINFO query = {0};
        NTSTATUS status;

        memset(diagnostics, 0, sizeof(*diagnostics));
        query.hAdapter = adapter;
        query.Type = KMTQAITYPE_UMDRIVERPRIVATE;
        query.pPrivateDriverData = diagnostics;
        query.PrivateDriverDataSize = sizes[index];
        status = D3DKMTQueryAdapterInfo(&query);
        if (status < 0) {
            status_failed("paging_diagnostics", status);
            return 0;
        }
        uint32_t expected_version;
        if (diagnostics->magic == AGXW_PAGING_DIAGNOSTICS_MAGIC &&
            agxw_diag_output_version_for_size(sizes[index], &expected_version) &&
            diagnostics->version == expected_version &&
            diagnostics->struct_size == sizes[index]) {
            if (out_query_size != NULL)
                *out_query_size = sizes[index];
            return 1;
        }
        if (diagnostics->magic != AGXW_ADAPTER_IDENTITY_MAGIC)
            break;
    }
    fprintf(stderr,
            "FAIL stage=paging_diagnostics reason=unexpected_record "
            "magic=0x%08" PRIx32 " version=%" PRIu32 " size=%" PRIu32 "\n",
            diagnostics->magic, diagnostics->version,
            diagnostics->struct_size);
    return 0;
}

static void
print_primary_diagnostics(const struct agxw_paging_diagnostics *d)
{
    const char *snap_mode =
        d->primary_pool_snapshot_mode == AGXW_PRIMARY_POOL_SNAPSHOT_POOL_BACKED
            ? "pool"
            : (d->primary_pool_snapshot_mode == AGXW_PRIMARY_POOL_SNAPSHOT_OWN_WC
                   ? "own-wc"
                   : "none");

    printf("PRIMARY_POOL ready=%" PRIu32
           " page_size=%" PRIu32
           " leased=%" PRIu32 "/%" PRIu32
           " free=%" PRIu32
           " high_water=%" PRIu32
           " largest_free_run=%" PRIu32
           " snapshot_pages=%" PRIu32
           " snapshot_mode=%s"
           " active_leases=%" PRIu32
           " lease_ops=%" PRIu32 "/%" PRIu32
           " noncontiguous=%" PRIu32
           " failures=%" PRIu32 "/0x%08" PRIx32 "/%" PRIu32 "\n",
           d->primary_pool_ready,
           d->primary_pool_page_size,
           d->primary_pool_leased_pages,
           d->primary_pool_total_pages,
           d->primary_pool_free_pages,
           d->primary_pool_high_water_pages,
           d->primary_pool_largest_free_run,
           d->primary_pool_snapshot_pages,
           snap_mode,
           d->primary_pool_active_leases,
           d->primary_pool_lease_successes,
           d->primary_pool_lease_releases,
           d->primary_pool_noncontiguous_leases,
           d->primary_pool_lease_failures,
           (uint32_t)d->primary_pool_last_failure_status,
           d->primary_pool_last_failure_pages);
    printf("PRIMARY_ALLOC count=%" PRIu32
           " pages=%" PRIu32
           " direct_scanout=%" PRIu32
           " resource=%" PRIu32
           " open=%" PRIu32
           " open_refs=%" PRIu32
           " busy=%" PRIu32
           " active_busy=%" PRIu32
           " idle_open=%" PRIu32
           " pending_retire=%" PRIu32
           " (busy=%" PRIu32 " quiescent=%" PRIu32 ")\n",
           d->primary_allocation_count,
           d->primary_allocation_pages,
           d->primary_direct_scanout_count,
           d->primary_resource_count,
           d->primary_open_count,
           d->primary_open_refs,
           d->primary_busy_count,
           d->primary_active_busy_count,
           d->primary_idle_open_count,
           d->primary_pending_destroy_count,
           d->primary_pending_destroy_busy_count,
           d->primary_pending_destroy_quiescent_count);
    printf("PRIMARY_PINS display=%" PRIu32
           " submission=%" PRIu32
           " read_map=%" PRIu32
           " quarantined=%" PRIu32 "\n",
           d->primary_display_pinned_count,
           d->primary_submission_pinned_count,
           d->primary_read_pinned_count,
           d->primary_quarantined_count);
    printf("PRIMARY_LIFECYCLE created=%" PRIu32
           " destroy_calls=%" PRIu32
           " freed=%" PRIu32
           " deferred=%" PRIu32
           " reaped=%" PRIu32
           " close_calls=%" PRIu32
           " close_primary=%" PRIu32 "\n",
           d->primary_create_count,
           d->primary_destroy_calls,
           d->primary_destroy_freed,
           d->primary_destroy_deferred,
           d->primary_destroy_reaped,
           d->close_allocation_calls,
           d->close_allocation_primary_calls);
    printf("ALLOC_DDI_ERRORS open=%" PRIu32 "/0x%08" PRIx32 "/0x%08" PRIx32
           " close=%" PRIu32 "/0x%08" PRIx32 "/0x%08" PRIx32
           " destroy=%" PRIu32 "/0x%08" PRIx32 "/0x%08" PRIx32 "\n",
           d->open_allocation_error_count,
           (uint32_t)d->open_allocation_last_error_status,
           d->open_allocation_last_error_args,
           d->close_allocation_error_count,
           (uint32_t)d->close_allocation_last_error_status,
           d->close_allocation_last_error_args,
           d->destroy_allocation_error_count,
           (uint32_t)d->destroy_allocation_last_error_status,
           d->destroy_allocation_last_error_args);
}

static void
print_paging_header(const struct agxw_paging_diagnostics *d)
{
    /* Print the gate before anything it gates.  A v88+ record whose
     * diagnostics_level is below 2 was captured with the expensive
     * submit/render diagnostics switched off: every capture field in it
     * reads AGXW_DIAG_NOT_CAPTURED (0xeeeeeeee) and none of them is a
     * measurement.  A pre-v88 record has no field, so say so rather than
     * printing a zero that would read as "off". */
    if (d->version >= 88u) {
        printf("PAGING_DIAG_LEVEL level=%" PRIu32 " capture=%s\n",
               d->diagnostics_level,
               d->diagnostics_level >= AGXW_DIAG_LEVEL_FULL ?
                   "full" :
                   (d->diagnostics_level ==
                        AGXW_DIAG_LEVEL_COUNTERS ?
                        "counters-only" : "off"));
    } else {
        printf("PAGING_DIAG_LEVEL level=unknown capture=assumed-full\n");
    }
    printf("PAGING_DIAG magic=0x%08" PRIx32
           " version=%" PRIu32 " size=%" PRIu32
           " failure=%" PRIu32 "/0x%08" PRIx32 "/%" PRId32
           " poison=%" PRIu32 " aperture=%" PRIu32
           " shadows=%" PRIu32 " uat=%" PRIu32
           " fence=%" PRIu32 " legacy=%" PRIu32
           " timer=%" PRIu32 " completion_poison=%" PRIu32
           " accepted=%" PRIu32 " publishing=%" PRIu32
           " allocations=%" PRIu32 " shadow_bound=%" PRIu32
           " shadow_dirty=%" PRIu32 " shadow_failures=%" PRIu32
           " shadow_in=%" PRIu64 " shadow_out=%" PRIu64
           " hw_poll=%" PRIu32 "/%" PRIu32 "/%" PRIu32
           "/%" PRIu32 "\n",
           d->magic, d->version,
           d->struct_size, d->failure_count,
           (uint32_t)d->failure_status,
           d->failure_operation, d->poisoned,
           d->aperture_mapping_count,
           d->page_table_shadow_count,
           d->user_uat_live_count,
           d->last_completed_fence,
           d->legacy_notification_count,
           d->scheduler_timer_armed,
           d->completion_poisoned,
           d->accepted_submission_count,
           d->publication_in_flight,
           d->allocation_count,
           d->allocation_shadow_bound_pages,
           d->allocation_shadow_dirty_pages,
           d->allocation_shadow_sync_failures,
           d->allocation_shadow_copy_in_bytes,
           d->allocation_shadow_copy_out_bytes,
           d->hardware_completion_poll_armed,
           d->hardware_completion_poll_arm_count,
           d->hardware_completion_poll_fire_count,
           d->hardware_completion_poll_drain_count);
}

static void
print_allocation_diagnostics(const struct agxw_paging_diagnostics *d)
{
    printf("PAGING_FALLBACK capacity=%" PRIu32 " in_use=%" PRIu32
           " high_water=%" PRIu32 " exhaustions=%" PRIu32
           " lookup=%" PRIu32 " generation=0x%08" PRIx32
           "%08" PRIx32 "\n",
           d->allocation_fallback_capacity,
           d->allocation_fallback_in_use,
           d->allocation_fallback_high_water,
           d->allocation_fallback_exhaustions,
           d->allocation_shadow_lookup_count,
           d->allocation_shadow_lookup_generation_high,
           d->allocation_shadow_lookup_generation_low);
    if (d->version >= 52u) {
        printf("BACKING_POOL leases=%" PRIu32 " leased_pages=%" PRIu32
               " high_water=%" PRIu32 " failures=%" PRIu32
               " cached=%" PRIu32 "/%" PRIu32 "/%" PRIu32
               " noncached=%" PRIu32 "/%" PRIu32 "/%" PRIu32 "\n",
               d->backing_pool_lease_count,
               d->backing_pool_leased_pages,
               d->backing_pool_high_water_pages,
               d->backing_pool_lease_failures,
               d->backing_pool_cached_used_pages,
               d->backing_pool_cached_free_pages,
               d->backing_pool_cached_largest_free_run,
               d->backing_pool_noncached_used_pages,
               d->backing_pool_noncached_free_pages,
               d->backing_pool_noncached_largest_free_run);
        printf("ALIAS_MAP_FAIL count=%" PRIu32 " mdl_bytes=%" PRIu32
               " mdl_offset=%" PRIu32 "\n",
               d->alias_map_null_map_failed,
               d->alias_map_fail_byte_count,
               d->alias_map_fail_byte_offset);
        printf("CDD_FB_ROW_REFUSE bad_param=%" PRIu32 " bad_address=%" PRIu32 "\n",
               d->cdd_fallback_row_bad_param,
               d->cdd_fallback_row_bad_address);
        printf("ALIAS_MAP_NULL no_mdl=%" PRIu32 " slot_busy=%" PRIu32 "\n",
               d->alias_map_null_no_mdl,
               d->alias_map_null_slot_busy);
        printf("BACKING_POOL_ELASTIC pages=%" PRIu32
               " failures=%" PRIu32 " cached_spills=%" PRIu32 "\n",
               d->backing_pool_elastic_pages,
               d->backing_pool_elastic_failures,
               d->backing_pool_cached_spill_count);
        printf("CREATE_ALLOCATION_FAILURE count=%" PRIu32
               " stage=%" PRIu32 " status=0x%08" PRIx32
               " requested=0x%08" PRIx32 "%08" PRIx32
               " cache_class=%" PRIu32 "\n",
               d->create_allocation_failure_count,
               d->create_allocation_failure_stage,
               (uint32_t)d->create_allocation_failure_status,
               d->create_allocation_failure_requested_size_high,
               d->create_allocation_failure_requested_size_low,
               d->create_allocation_failure_cache_class);
        printf("RECLAIM destroy_calls=%" PRIu32 " freed=%" PRIu32
               " deferred=%" PRIu32 " pending=%" PRIu32 " reaped=%" PRIu32
               "\n",
               d->destroy_allocation_calls,
               d->destroy_allocation_freed,
               d->destroy_allocation_deferred_count,
               d->destroy_allocation_pending_count,
               d->destroy_allocation_reaped_count);
        printf("FLIP_POISON poisoned=%" PRIu32 " reason=%" PRIu32
               " (1=reset 2=stop 3=noslot 4=uncorrelated 5=incompat"
               " 6=not_completed)\n",
               d->display_flip_poisoned,
               d->display_flip_poison_reason);
        printf("CREATE_ALLOC_DDI_FLAGS value=0x%08" PRIx32
               " resource=%" PRIu32 "\n",
               d->create_allocation_last_ddi_flags,
               d->create_allocation_last_ddi_flags & 1u);
        printf("CDD_COPY_SOURCE byte_or=0x%02" PRIx32
               " nonzero_chunks=%" PRIu32 " chunks=%" PRIu32 "\n",
               d->cdd_copy_source_byte_or,
               d->cdd_copy_source_nonzero_chunks,
               d->cdd_copy_source_chunks);
        printf("DESTROY_ALLOCATION busy=%" PRIu32 " deferred=%" PRIu32
               " pending=%" PRIu32 " reaped=%" PRIu32 "\n",
               d->destroy_allocation_busy_count,
               d->destroy_allocation_deferred_count,
               d->destroy_allocation_pending_count,
               d->destroy_allocation_reaped_count);
        if (d->version >= 143u) {
            print_primary_diagnostics(d);
        }
    }
}

static int
read_paging_diagnostics_from_class_key(
    HKEY class_key, struct agxw_paging_diagnostics *diagnostics,
    LONG *out_error, DWORD *out_type, DWORD *out_bytes)
{
    static const char value_name[] = "AgxwPagingDiagnostics";
    DWORD type = 0;
    DWORD bytes = (DWORD)sizeof(*diagnostics);
    LONG error;

    RtlZeroMemory(diagnostics, sizeof(*diagnostics));
    error = RegQueryValueExA(
        class_key, value_name, NULL, &type, (BYTE *)diagnostics, &bytes);
    if (out_error != NULL)
        *out_error = error;
    if (out_type != NULL)
        *out_type = type;
    if (out_bytes != NULL)
        *out_bytes = bytes;
    return error == ERROR_SUCCESS && type == REG_BINARY &&
           bytes >= 4u * sizeof(uint32_t) && bytes <= sizeof(*diagnostics) &&
           diagnostics->magic == AGXW_PAGING_DIAGNOSTICS_MAGIC &&
           diagnostics->version != 0u &&
           diagnostics->version <= AGXW_PAGING_DIAGNOSTICS_VERSION &&
           (diagnostics->version < 143u || bytes >= sizeof(*diagnostics)) &&
           diagnostics->struct_size == bytes;
}

static int
load_paging_diagnostics_registry(
    struct agxw_paging_diagnostics *diagnostics)
{
    static const char enum_path[] =
        "SYSTEM\\CurrentControlSet\\Enum\\ACPI\\NTAS0024\\0";
    static const char display_class_root[] =
        "SYSTEM\\CurrentControlSet\\Control\\Class\\"
        "{4d36e968-e325-11ce-bfc1-08002be10318}";
    HKEY enum_key = NULL;
    HKEY class_key = NULL;
    HKEY display_root = NULL;
    char driver_relative[256] = {0};
    char class_path[512] = {0};
    DWORD type = 0;
    DWORD bytes = sizeof(driver_relative);
    LONG error;
    int path_length;

    if (diagnostics == NULL)
        return 0;
    error = RegOpenKeyExA(
        HKEY_LOCAL_MACHINE, enum_path, 0, KEY_QUERY_VALUE, &enum_key);
    if (error == ERROR_SUCCESS) {
        error = RegQueryValueExA(
            enum_key, "Driver", NULL, &type,
            (BYTE *)driver_relative, &bytes);
        RegCloseKey(enum_key);
        if (error != ERROR_SUCCESS || type != REG_SZ || bytes < 2u ||
            bytes > sizeof(driver_relative) ||
            driver_relative[sizeof(driver_relative) - 1u] != '\0') {
            fprintf(stderr,
                    "FAIL stage=registry_driver_path error=%ld type=%lu bytes=%lu\n",
                    error, type, bytes);
            return 0;
        }
        path_length = snprintf(
            class_path, sizeof(class_path),
            "SYSTEM\\CurrentControlSet\\Control\\Class\\%s",
            driver_relative);
        if (path_length < 0 || (size_t)path_length >= sizeof(class_path)) {
            fprintf(stderr, "FAIL stage=registry_class_path reason=overflow\n");
            return 0;
        }
        error = RegOpenKeyExA(
            HKEY_LOCAL_MACHINE, class_path, 0, KEY_QUERY_VALUE, &class_key);
        if (error != ERROR_SUCCESS) {
            fprintf(stderr, "FAIL stage=registry_class_open error=%ld\n", error);
            return 0;
        }
        if (read_paging_diagnostics_from_class_key(
                class_key, diagnostics, &error, &type, &bytes)) {
            RegCloseKey(class_key);
            return 1;
        }
        RegCloseKey(class_key);
        fprintf(stderr,
                "FAIL stage=registry_paging_diagnostics error=%ld "
                "type=%lu bytes=%lu maximum=%zu magic=0x%08" PRIx32
                " version=%" PRIu32 " declared=%" PRIu32 "\n",
                error, type, bytes, sizeof(*diagnostics),
                diagnostics->magic, diagnostics->version,
                diagnostics->struct_size);
        return 0;
    }

    /* Unified G13-G18 targets enumerate under ACPI\AURA* rather than NTAS0024.
     * Fall back to scanning the Display adapter class subkeys for a valid
     * AgxwPagingDiagnostics record. */
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, display_class_root, 0,
                      KEY_ENUMERATE_SUB_KEYS, &display_root) == ERROR_SUCCESS) {
        DWORD sub_index = 0u;
        char sub_name[64];
        DWORD sub_len;

        for (;;) {
            sub_len = (DWORD)sizeof(sub_name);
            if (RegEnumKeyExA(display_root, sub_index++, sub_name, &sub_len,
                              NULL, NULL, NULL, NULL) != ERROR_SUCCESS) {
                break;
            }
            if (RegOpenKeyExA(display_root, sub_name, 0, KEY_QUERY_VALUE,
                              &class_key) != ERROR_SUCCESS) {
                continue;
            }
            if (read_paging_diagnostics_from_class_key(
                    class_key, diagnostics, NULL, NULL, NULL)) {
                RegCloseKey(class_key);
                RegCloseKey(display_root);
                return 1;
            }
            RegCloseKey(class_key);
        }
        RegCloseKey(display_root);
    }

    fprintf(stderr, "FAIL stage=registry_enum_open error=%ld\n", error);
    return 0;
}

int
main(int argc, char **argv)
{
    D3DKMT_ENUMADAPTERS2 enumeration = {0};
    D3DKMT_ADAPTERINFO *adapters = NULL;
    D3DKMT_HANDLE adapter = 0;
    D3DKMT_HANDLE device = 0;
    D3DKMT_HANDLE paging_queue = 0;
    D3DKMT_HANDLE allocation = 0;
    LUID adapter_luid = {0};
    volatile UINT64 *paging_fence = NULL;
    UINT64 reserved_va = 0;
    UINT64 reserved_size = 0;
    struct probe_va_range diagnostic_range = {0, 0};
    struct probe_va_range honeykrisp_ranges[2] = {
        {AGXW_VM_USER_START,
         AGXW_VM_KERNEL_CARVEOUT_BASE - AGXW_VM_USER_START},
        {AGXW_VM_KERNEL_CARVEOUT_BASE + AGXW_VM_KERNEL_CARVEOUT_SIZE,
         HONEYKRISP_KERNEL_START -
             (AGXW_VM_KERNEL_CARVEOUT_BASE + AGXW_VM_KERNEL_CARVEOUT_SIZE)}
    };
    UINT64 honeykrisp_reserved[2] = {0, 0};
    int honeykrisp_vm = 0;
    int get_params_only = 0;
    int get_pool_only = 0;
    int display_config_only = 0;
    int scheduler_stats_only = 0;
    int paging_diagnostics_only = 0;
    int primary_diagnostics_only = 0;
    int registry_paging_diagnostics_only = 0;
    int watch_fullscreen = 0;
    int allow_extended_params = 0;
    struct agxw_adapter_identity matched_identity = {0};
    int locked = 0;
    int result = 0;
    NTSTATUS status;

    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    if (argc == 2 && strcmp(argv[1], "--honeykrisp-vm") == 0) {
        honeykrisp_vm = 1;
    } else if (argc == 2 && strcmp(argv[1], "--get-params") == 0) {
        get_params_only = 1;
    } else if (argc == 2 && strcmp(argv[1], "--get-pool") == 0) {
        get_pool_only = 1;
    } else if (argc == 2 && strcmp(argv[1], "--display-config") == 0) {
        display_config_only = 1;
    } else if (argc == 2 && strcmp(argv[1], "--scheduler-stats") == 0) {
        scheduler_stats_only = 1;
    } else if (argc == 2 && strcmp(argv[1], "--paging-diagnostics") == 0) {
        paging_diagnostics_only = 1;
    } else if (argc == 2 && strcmp(argv[1], "--primary-diagnostics") == 0) {
        primary_diagnostics_only = 1;
    } else if (argc == 2 && strcmp(argv[1], "--watch-fullscreen") == 0) {
        watch_fullscreen = 1;
    } else if (argc == 2 &&
               strcmp(argv[1], "--registry-paging-diagnostics") == 0) {
        registry_paging_diagnostics_only = 1;
    } else if (argc == 4 && strcmp(argv[1], "--reserve-range") == 0) {
        char *base_end = NULL;
        char *size_end = NULL;

        diagnostic_range.base = strtoull(argv[2], &base_end, 0);
        diagnostic_range.size = strtoull(argv[3], &size_end, 0);
        if (base_end == argv[2] || *base_end != '\0' ||
            size_end == argv[3] || *size_end != '\0' ||
            diagnostic_range.size == 0) {
            fprintf(stderr, "FAIL stage=arguments reason=bad_reserve_range\n");
            return 2;
        }
    } else if (argc != 1) {
        fprintf(stderr,
                "usage: agxw-memory-probe "
                "[--honeykrisp-vm|--get-params|--get-pool|--display-config|"
                "--scheduler-stats|"
                "--paging-diagnostics|--primary-diagnostics|--watch-fullscreen|"
                "--registry-paging-diagnostics|"
                "--reserve-range BASE SIZE]\n");
        return 2;
    }

    /* Read-only diagnostic modes do not allocate a 592-byte GET_PARAMS buffer
     * and must work on J516c (chip 0x6031, gen 15, params_blob_size=616) and
     * all unified G13-G18 targets. Paths with 592-byte buffers keep the strict
     * AGXW_PARAMS_GLOBAL_SIZE check. */
    allow_extended_params =
        (paging_diagnostics_only || primary_diagnostics_only ||
         watch_fullscreen || scheduler_stats_only);

    if (registry_paging_diagnostics_only)
        goto paging_diagnostics;

    if (display_config_only) {
        DISPLAYCONFIG_PATH_INFO *paths = NULL;
        DISPLAYCONFIG_MODE_INFO *modes = NULL;
        UINT32 path_count = 0;
        UINT32 mode_count = 0;
        DWORD session_id = 0;
        LONG display_status;

        (VOID)ProcessIdToSessionId(GetCurrentProcessId(), &session_id);
        display_status = GetDisplayConfigBufferSizes(
            QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count);
        printf("DISPLAY_CONFIG session=%" PRIu32
               " size_status=%ld paths=%" PRIu32 " modes=%" PRIu32 "\n",
               (uint32_t)session_id, (long)display_status,
               (uint32_t)path_count, (uint32_t)mode_count);
        if (display_status != ERROR_SUCCESS) {
            return 3;
        }
        if (path_count == 0 || mode_count == 0) {
            fprintf(stderr,
                    "FAIL stage=display_config reason=no_active_paths\n");
            return 3;
        }
        paths = (DISPLAYCONFIG_PATH_INFO *)calloc(path_count, sizeof(*paths));
        modes = (DISPLAYCONFIG_MODE_INFO *)calloc(mode_count, sizeof(*modes));
        if (paths == NULL || modes == NULL) {
            free(paths);
            free(modes);
            fprintf(stderr,
                    "FAIL stage=display_config reason=out_of_memory\n");
            return 3;
        }
        display_status = QueryDisplayConfig(
            QDC_ONLY_ACTIVE_PATHS, &path_count, paths, &mode_count, modes,
            NULL);
        printf("DISPLAY_CONFIG query_status=%ld paths=%" PRIu32
               " modes=%" PRIu32 "\n",
               (long)display_status, (uint32_t)path_count,
               (uint32_t)mode_count);
        if (display_status == ERROR_SUCCESS) {
            UINT32 i;

            for (i = 0; i < path_count; ++i) {
                printf("DISPLAY_PATH index=%" PRIu32
                       " source=%" PRIu32 " target=%" PRIu32
                       " flags=0x%08" PRIx32 " active=%u\n",
                       (uint32_t)i,
                       (uint32_t)paths[i].sourceInfo.id,
                       (uint32_t)paths[i].targetInfo.id,
                       (uint32_t)paths[i].flags,
                       (unsigned)((paths[i].flags &
                                   DISPLAYCONFIG_PATH_ACTIVE) != 0));
            }
            printf("AGXW_DISPLAY_CONFIG_PROBE_PASS\n");
        }
        free(paths);
        free(modes);
        return display_status == ERROR_SUCCESS ? 0 : 3;
    }

    status = D3DKMTEnumAdapters2(&enumeration);
    if (status < 0) {
        status_failed("enum_count", status);
        return 2;
    }
    if (enumeration.NumAdapters == 0) {
        fprintf(stderr, "FAIL stage=enum_count reason=no_adapters\n");
        return 2;
    }

    adapters = (D3DKMT_ADAPTERINFO *)calloc(enumeration.NumAdapters,
                                             sizeof(*adapters));
    if (adapters == NULL) {
        fprintf(stderr, "FAIL stage=enum_alloc reason=out_of_memory\n");
        return 2;
    }
    enumeration.pAdapters = adapters;
    status = D3DKMTEnumAdapters2(&enumeration);
    if (status < 0) {
        status_failed("enum_fill", status);
        result = 2;
        goto cleanup;
    }

    for (UINT i = 0; i < enumeration.NumAdapters; ++i) {
        struct agxw_adapter_identity identity = {0};
        D3DKMT_QUERYADAPTERINFO query = {0};

        query.hAdapter = adapters[i].hAdapter;
        query.Type = KMTQAITYPE_UMDRIVERPRIVATE;
        query.pPrivateDriverData = &identity;
        query.PrivateDriverDataSize = sizeof(identity);

        status = D3DKMTQueryAdapterInfo(&query);
        if (status >= 0 && identity_is_ours(&identity, allow_extended_params)) {
            if (adapter != 0) {
                fprintf(stderr,
                        "FAIL stage=identity reason=multiple_agxw_adapters\n");
                result = 2;
                goto cleanup;
            }
            adapter = adapters[i].hAdapter;
            adapter_luid = adapters[i].AdapterLuid;
            matched_identity = identity;
            printf("PASS stage=identity luid=%08" PRIx32 ":%08" PRIx32
                   " chip=0x%04" PRIx32 " generation=%" PRIu32
                   " variant=%c revision=0x%02" PRIx32 "\n",
                   (uint32_t)adapters[i].AdapterLuid.HighPart,
                   (uint32_t)adapters[i].AdapterLuid.LowPart,
                   identity.chip_id, identity.gpu_generation,
                   (char)identity.gpu_variant, identity.gpu_revision);
        }
    }
    if (adapter == 0) {
        fprintf(stderr, "FAIL stage=identity reason=agxw_not_found\n");
        result = 2;
        goto cleanup;
    }

    if (get_params_only) {
        struct {
            struct agxw_escape_header header;
            uint8_t payload[AGXW_PARAMS_GLOBAL_SIZE];
        } blob = {0};
        D3DKMT_ESCAPE escape = {0};

        if (matched_identity.params_blob_size != AGXW_PARAMS_GLOBAL_SIZE) {
            fprintf(stderr,
                    "FAIL stage=get_params reason=params_size_mismatch "
                    "expected=%" PRIu32 " observed=%" PRIu32 "\n",
                    (uint32_t)AGXW_PARAMS_GLOBAL_SIZE,
                    matched_identity.params_blob_size);
            result = 3;
            goto cleanup;
        }

        blob.header.magic = AGXW_ESCAPE_MAGIC;
        blob.header.version = AGXW_ESCAPE_VERSION;
        blob.header.op = AGXW_ESC_GET_PARAMS;
        blob.header.payload_size = AGXW_PARAMS_GLOBAL_SIZE;
        escape.hAdapter = adapter;
        escape.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
        escape.pPrivateDriverData = &blob;
        escape.PrivateDriverDataSize = sizeof(blob);

        status = D3DKMTEscape(&escape);
        printf("INFO stage=get_params ntstatus=0x%08" PRIx32
               " escape_status=%" PRId32 " bytes=%zu\n",
               (uint32_t)status, blob.header.status, sizeof(blob.payload));
        if (status < 0) {
            result = 3;
            goto cleanup;
        }
        if (blob.header.status != 0) {
            fprintf(stderr,
                    "FAIL stage=get_params reason=provider_status status=%" PRId32
                    "\n",
                    blob.header.status);
            result = 3;
            goto cleanup;
        }
        printf("AGXW_GET_PARAMS_PROBE_PASS\n");
        goto cleanup;
    }

    if (get_pool_only) {
        struct {
            struct agxw_escape_header header;
            struct agxw_escape_pool pool;
        } blob = {0};
        D3DKMT_ESCAPE escape = {0};

        blob.header.magic = AGXW_ESCAPE_MAGIC;
        blob.header.version = AGXW_ESCAPE_VERSION;
        blob.header.op = AGXW_ESC_GET_POOL;
        blob.header.payload_size = sizeof(blob.pool);
        escape.hAdapter = adapter;
        escape.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
        escape.pPrivateDriverData = &blob;
        escape.PrivateDriverDataSize = sizeof(blob);

        status = D3DKMTEscape(&escape);
        printf("POOL ntstatus=0x%08" PRIx32
               " escape_status=%" PRId32
               " leased=%" PRIu32 "/%" PRIu32
               " cached_free=%" PRIu32
               " noncached_free=%" PRIu32
               " noncached_largest=%" PRIu32
               " page_size=%" PRIu32 "\n",
               (uint32_t)status, blob.header.status,
               blob.pool.leased_pages, blob.pool.total_pages,
               blob.pool.cached_free_pages,
               blob.pool.noncached_free_pages,
               blob.pool.noncached_largest_free_run,
               blob.pool.page_size);
        if (status < 0 || blob.header.status != 0) {
            result = 3;
            goto cleanup;
        }
        printf("AGXW_GET_POOL_PROBE_PASS\n");
        goto cleanup;
    }

    if (scheduler_stats_only) {
        D3DKMT_QUERYSTATISTICS query = {0};
        const D3DKMT_QUERYSTATISTICS_PROCESS_NODE_INFORMATION *global;
        const D3DKMT_QUERYSTATISTICS_PROCESS_NODE_INFORMATION *system;
        UINT packet;

        query.Type = D3DKMT_QUERYSTATISTICS_NODE;
        query.AdapterLuid = adapter_luid;
        query.QueryNode.NodeId = 0u;
        status = D3DKMTQueryStatistics(&query);
        if (status < 0) {
            status_failed("scheduler_stats", status);
            result = 3;
            goto cleanup;
        }
        global = &query.QueryResult.NodeInformation.GlobalInformation;
        system = &query.QueryResult.NodeInformation.SystemInformation;
        for (packet = 0u;
             packet < D3DKMT_QUERYSTATISTICS_DMA_PACKET_TYPE_MAX;
             packet++) {
            printf("SCHED_DMA packet=%u global=%lu/%lu/%lu/%lu "
                   "system=%lu/%lu/%lu/%lu\n",
                   packet,
                   global->PacketStatistics.DmaPacket[packet].PacketSubmited,
                   global->PacketStatistics.DmaPacket[packet].PacketCompleted,
                   global->PacketStatistics.DmaPacket[packet].PacketPreempted,
                   global->PacketStatistics.DmaPacket[packet].PacketFaulted,
                   system->PacketStatistics.DmaPacket[packet].PacketSubmited,
                   system->PacketStatistics.DmaPacket[packet].PacketCompleted,
                   system->PacketStatistics.DmaPacket[packet].PacketPreempted,
                   system->PacketStatistics.DmaPacket[packet].PacketFaulted);
        }
        printf("AGXW_SCHEDULER_STATS_PASS\n");
        goto cleanup;
    }

paging_diagnostics:
    if (paging_diagnostics_only || primary_diagnostics_only ||
        registry_paging_diagnostics_only || watch_fullscreen) {
        struct agxw_paging_diagnostics diagnostics = {0};
        D3DKMT_QUERYADAPTERINFO query = {0};
        UINT diag_query_size = (UINT)sizeof(diagnostics);
        static const char *const compute_pointer_name[
            AGXW_COMPUTE_DIAG_POINTER_COUNT] = {
            "work", "micro", "notifier", "queue_info", "stats",
            "preempt", "timestamps", "driver_stamp", "firmware_stamp",
            "shader", "helper_data", "sampler_heap"
        };
        static const char *const render_pointer_name[
            AGXW_RENDER_DIAG_POINTER_COUNT] = {
            "vdm", "vertex_shader", "fragment_shader", "bg", "eot",
            "partial_bg", "partial_eot", "vertex_helper_data",
            "fragment_helper_data", "sampler_heap", "depth", "stencil",
            "scene", "tilemap", "heapmeta", "preempt"
        };
        static const char *const render_zero_name[
            AGXW_RENDER_DIAG_ZERO_ROLE_COUNT] = {
            "control", "user", "tilemap", "heapmeta", "preempt",
            "cluster_tilemaps", "cluster_meta"
        };
        static const char *const render_block_name[
            AGXW_RENDER_DIAG_BLOCK_COUNT] = {
            "pipeline", "bg_pipeline", "eot_pipeline", "ppp0", "ppp1", "ppp2",
            "vertex_code", "fragment_pipeline", "fragment_code",
            "root_push", "vertex_uniform", "fragment_uniform",
            "cf_bindings", "bg_pipeline_full", "eot_pipeline_full",
            "bg_code", "eot_code", "eot_pbe", "eot_pbe_target",
            "bg_source_shadow"
        };
        static const char *const render_post_name[
            AGXW_RENDER_DIAG_POST_ROLE_COUNT] = {
            "scene", "tilemap", "heapmeta", "cluster_tilemaps",
            "cluster_meta", "preempt", "tpc"
        };

        if (registry_paging_diagnostics_only) {
            if (!load_paging_diagnostics_registry(&diagnostics)) {
                result = 3;
                goto cleanup;
            }
        } else {
            if (!query_paging_diagnostics(
                    adapter, &diagnostics, &diag_query_size)) {
                result = 3;
                goto cleanup;
            }
            query.hAdapter = adapter;
            query.Type = KMTQAITYPE_UMDRIVERPRIVATE;
            query.pPrivateDriverData = &diagnostics;
            query.PrivateDriverDataSize = diag_query_size;
        }
        if (primary_diagnostics_only) {
            if (diagnostics.version < 143u) {
                fprintf(stderr,
                        "FAIL stage=primary_diagnostics "
                        "reason=kmd_version_too_old observed=%" PRIu32
                        " required=143\n",
                        diagnostics.version);
                result = 3;
                goto cleanup;
            }
            print_paging_header(&diagnostics);
            print_allocation_diagnostics(&diagnostics);
            printf("AGXW_PRIMARY_DIAGNOSTICS_PASS\n");
            goto cleanup;
        }
        if (watch_fullscreen) {
            uint32_t last_render = UINT32_MAX;
            uint32_t last_scanout = UINT32_MAX;
            unsigned sample;

            for (sample = 0u; sample < 1000u; sample++) {
                if (sample != 0u) {
                    memset(&diagnostics, 0, sizeof(diagnostics));
                    status = D3DKMTQueryAdapterInfo(&query);
                    if (status < 0) {
                        status_failed("watch_fullscreen", status);
                        result = 3;
                        goto cleanup;
                    }
                }
                if (diagnostics.fullscreen_render_count != last_render ||
                    diagnostics.scanout_sample_generation != last_scanout) {
                    printf("FULLSCREEN_WATCH sample=%u render_count=%" PRIu32
                           " render_generation=%" PRIu32
                           " submit_generation=%" PRIu32
                           " scheduler_fence=0x%08" PRIx32 "%08" PRIx32
                           " completed_fence=%" PRIu32
                           " size=%" PRIu32 "x%" PRIu32
                           " target_dva=0x%08" PRIx32 "%08" PRIx32
                           " target_pa=0x%08" PRIx32 "%08" PRIx32
                           " walk=%" PRId32
                           " scanout_generation=%" PRIu32
                           " scanout_pa=0x%08" PRIx32 "%08" PRIx32
                           " scanout_nonzero=%" PRIu32
                           " reference_kind=%" PRIu32 "\n",
                           sample, diagnostics.fullscreen_render_count,
                           diagnostics.fullscreen_render_generation,
                           diagnostics.submit_generation,
                           diagnostics.render_scheduler_fence_high,
                           diagnostics.render_scheduler_fence_low,
                           diagnostics.last_completed_fence,
                           diagnostics.fullscreen_render_width,
                           diagnostics.fullscreen_render_height,
                           diagnostics.fullscreen_render_target_dva_high,
                           diagnostics.fullscreen_render_target_dva_low,
                           diagnostics.fullscreen_render_target_pa_high,
                           diagnostics.fullscreen_render_target_pa_low,
                           diagnostics.fullscreen_render_target_walk_status,
                           diagnostics.scanout_sample_generation,
                           diagnostics.scanout_base_high,
                           diagnostics.scanout_base_low,
                           diagnostics.scanout_sample_nonzero_pages,
                           diagnostics.display_scanout_reference_kind);
                    last_render = diagnostics.fullscreen_render_count;
                    last_scanout = diagnostics.scanout_sample_generation;
                }
                Sleep(10u);
            }
            printf("FULLSCREEN_WATCH_PASS\n");
            goto cleanup;
        }
        print_paging_header(&diagnostics);
        if (diagnostics.version >= 103u) {
            printf("SUBMIT_PERF qpc=%" PRIu64
                   " calls=%" PRIu64 " ticks=%" PRIu64 "\n",
                   diagnostics.submit_perf_qpc_frequency,
                   diagnostics.submit_perf_calls,
                   diagnostics.submit_perf_ticks);
            printf("SUBMIT_PERF_READ sync=%" PRIu64 "/%" PRIu64
                   "/%" PRIu64 "/%" PRIu64
                   " shadow=%" PRIu64 " direct=%" PRIu64
                   " unmapped=%" PRIu64 " ticks=%" PRIu64
                   " retain=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                   " ticks=%" PRIu64 "\n",
                   diagnostics.submit_perf_read_set_calls,
                   diagnostics.submit_perf_read_set_ranges,
                   diagnostics.submit_perf_read_set_bytes,
                   diagnostics.submit_perf_read_set_pages,
                   diagnostics.submit_perf_read_set_shadow_pages,
                   diagnostics.submit_perf_read_set_direct_pages,
                   diagnostics.submit_perf_read_set_unmapped_pages,
                   diagnostics.submit_perf_read_set_ticks,
                   diagnostics.submit_perf_read_retain_calls,
                   diagnostics.submit_perf_read_retain_pages,
                   diagnostics.submit_perf_read_retain_refs,
                   diagnostics.submit_perf_read_retain_ticks);
            printf("SUBMIT_PERF_WRITE retain=%" PRIu64 "/%" PRIu64
                   "/%" PRIu64 " ticks=%" PRIu64
                   " finalize=%" PRIu64 "/%" PRIu64
                   " ticks=%" PRIu64 "\n",
                   diagnostics.submit_perf_write_retain_calls,
                   diagnostics.submit_perf_write_retain_pages,
                   diagnostics.submit_perf_write_retain_refs,
                   diagnostics.submit_perf_write_retain_ticks,
                   diagnostics.submit_perf_writeback_calls,
                   diagnostics.submit_perf_writeback_refs,
                   diagnostics.submit_perf_writeback_ticks);
            if (diagnostics.version >= 104u) {
                printf("SUBMIT_PERF_WRITE_BATCH attempts=%" PRIu64
                       " successes=%" PRIu64 " refs=%" PRIu64
                       " fallbacks=%" PRIu64 "\n",
                       diagnostics.submit_perf_writeback_batch_attempts,
                       diagnostics.submit_perf_writeback_batch_successes,
                       diagnostics.submit_perf_writeback_batch_refs,
                       diagnostics.submit_perf_writeback_batch_fallbacks);
            }
            if (diagnostics.version >= 105u) {
                printf("SUBMIT_PERF_WRITE_AUTHORITY deferred=%" PRIu64
                       " canonical=%" PRIu64 " copied=%" PRIu64 "\n",
                       diagnostics.submit_perf_writeback_deferred_refs,
                       diagnostics.submit_perf_writeback_canonical_refs,
                       diagnostics.submit_perf_writeback_refs >=
                               diagnostics.submit_perf_writeback_deferred_refs +
                               diagnostics.submit_perf_writeback_canonical_refs
                           ? diagnostics.submit_perf_writeback_refs -
                                 diagnostics.submit_perf_writeback_deferred_refs -
                                 diagnostics.submit_perf_writeback_canonical_refs
                           : 0u);
            }
            if (diagnostics.version >= 106u) {
                /* enabled= is what dxgkrnl subscribed to; notify= is what the
                 * worker actually published.  Only the legacy payload can
                 * retire a SetVidPnSourceAddress flip, so legacy enabled with
                 * legacy notify at zero is the sub-1 fps desktop. */
                printf("VSYNC_NOTIFY enabled=%u/%u/%u notify=%" PRIu64
                       "/%" PRIu64 "/%" PRIu64
                       " reported_address=0x%016" PRIx64 "\n",
                       diagnostics.display_vsync_legacy_enabled,
                       diagnostics.display_vsync_mpo_enabled,
                       diagnostics.display_vsync_mpo2_enabled,
                       diagnostics.display_vsync_notify_legacy_count,
                       diagnostics.display_vsync_notify_mpo_count,
                       diagnostics.display_vsync_notify_mpo2_count,
                       diagnostics.display_vsync_last_reported_address);
            }
            if (diagnostics.version >= 107u) {
                /* flush ticks against the read-set total says whether the cost
                 * is cache maintenance or the page-table walk in front of it.
                 * runs/pages prove the batch engaged; fallback counts pages
                 * that still took the single-page window. */
                printf("SUBMIT_PERF_READ_FLUSH ticks=%" PRIu64
                       " runs=%" PRIu64 " pages=%" PRIu64
                       " fallback=%" PRIu64 "\n",
                       diagnostics.submit_perf_read_set_flush_ticks,
                       diagnostics.submit_perf_read_set_flush_runs,
                       diagnostics.submit_perf_read_set_flush_pages,
                       diagnostics.submit_perf_read_set_flush_fallback_pages);
                printf("SUBMIT_PERF_WAIT barrier=%" PRIu64 "/%" PRIu64
                       " transport=%" PRIu64 "/%" PRIu64 " (ticks/sleeps)\n",
                       diagnostics.submit_perf_barrier_wait_ticks,
                       diagnostics.submit_perf_barrier_wait_sleeps,
                       diagnostics.submit_perf_transport_wait_ticks,
                       diagnostics.submit_perf_transport_wait_sleeps);
            }
            if (diagnostics.version >= 108u) {
                printf("DISPLAY_FIRST_FRAME held=%" PRIu64
                       " forced=%" PRIu64 "\n",
                       diagnostics.display_first_frame_held_count,
                       diagnostics.display_first_frame_forced_count);
            }
            if (diagnostics.version >= 109u) {
                /* wait tracking the submit count means the unaccounted submit
                 * time is this gate blocking on the previous submission's
                 * copy-out. */
                printf("SHADOW_GATE bypass=%" PRIu32 " acquire=%" PRIu32
                       " wait=%" PRIu32 " high_water=%" PRIu32 "\n",
                       diagnostics.allocation_shadow_gate_bypass_count,
                       diagnostics.allocation_shadow_gate_acquire_count,
                       diagnostics.allocation_shadow_gate_wait_count,
                       diagnostics.allocation_shadow_gate_high_water);
            }
            if (diagnostics.version >= 110u) {
                printf("PRESENT_PHASE lock=%" PRIu64 "/%" PRIu64
                       "/%" PRIu64 " drain=%" PRIu64 "/%" PRIu64
                       "/%" PRIu64 "\n",
                       diagnostics.display_present_lock_ticks,
                       diagnostics.display_present_lock_count,
                       diagnostics.display_present_lock_max_ticks,
                       diagnostics.display_present_drain_ticks,
                       diagnostics.display_present_drain_count,
                       diagnostics.display_present_drain_max_ticks);
                printf("SWAP_PHASE start=%" PRIu64 "/%" PRIu64
                       "/%" PRIu64 " submit=%" PRIu64 "/%" PRIu64
                       "/%" PRIu64 "\n",
                       diagnostics.display_swap_start_ticks,
                       diagnostics.display_swap_start_count,
                       diagnostics.display_swap_start_max_ticks,
                       diagnostics.display_swap_submit_ticks,
                       diagnostics.display_swap_submit_count,
                       diagnostics.display_swap_submit_max_ticks);
                printf("SWAP_START_FAIL count=%" PRIu64 " reason=%" PRIu32
                       " (1=reply 2=validate 3=reserve)"
                       " isr_ring_backpressure=%" PRIu32 "\n",
                       diagnostics.display_swap_start_failures,
                       diagnostics.display_swap_start_fail_reason,
                       diagnostics.display_isr_ring_backpressure);
                printf("DISPLAY_ISR_GATE reason=%" PRIu32
                       " (1=not_ready 2=no_regs 3=ring_unarmed)"
                       " gated=%" PRIu32 " discards=%" PRIu32 "\n",
                       diagnostics.display_isr_gate_reason,
                       diagnostics.display_isr_gated_entries,
                       diagnostics.display_isr_gate_discards);
                printf("DISPLAY_SEED policy=%" PRIu32 " seeds=%" PRIu64
                       " pages=%" PRIu64 " failures=%" PRIu64 "\n",
                       diagnostics.display_seed_policy,
                       diagnostics.display_seed_count,
                       diagnostics.display_seed_pages,
                       diagnostics.display_seed_failure_count);
            }
            if (diagnostics.version >= 111u) {
                printf("PRESENT_SCANOUT ticks=%" PRIu64 " count=%" PRIu64
                       " max=%" PRIu64 "\n",
                       diagnostics.display_present_scanout_ticks,
                       diagnostics.display_present_scanout_count,
                       diagnostics.display_present_scanout_max_ticks);
                printf("SET_ADDRESS segment=%" PRIu32
                       " primary=0x%08" PRIx32 "%08" PRIx32
                       " flags=0x%08" PRIx32 "\n",
                       diagnostics.set_address_primary_segment,
                       diagnostics.set_address_primary_address_high,
                       diagnostics.set_address_primary_address_low,
                       diagnostics.set_address_flags);
                printf("SUBMIT_SCRATCH hits=%" PRIu64 " misses=%" PRIu64 "\n",
                       diagnostics.submit_scratch_hit_count,
                       diagnostics.submit_scratch_miss_count);
            }
            if (diagnostics.version >= 139u) {
                /* One present, stage by stage.  Every value is a WAIT: the
                 * gap between publishing work and the consumer running it.
                 * queue+map+scanout+dcp+drain+retire+turnaround == round_trip;
                 * anything that dominates is where the frame time went. */
                printf("PRESENT_RT round=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                       " queue=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                       " map=%" PRIu64 "/%" PRIu64 "/%" PRIu64 "\n",
                       diagnostics.present_round_trip_ticks,
                       diagnostics.present_round_trip_count,
                       diagnostics.present_round_trip_max_ticks,
                       diagnostics.present_stage_queue_ticks,
                       diagnostics.present_stage_queue_count,
                       diagnostics.present_stage_queue_max_ticks,
                       diagnostics.present_stage_map_ticks,
                       diagnostics.present_stage_map_count,
                       diagnostics.present_stage_map_max_ticks);
                printf("PRESENT_RT dcp=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                       " drain=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                       " retire=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                       " retire_vblanks=%" PRIu64 "\n",
                       diagnostics.present_stage_dcp_ticks,
                       diagnostics.present_stage_dcp_count,
                       diagnostics.present_stage_dcp_max_ticks,
                       diagnostics.present_stage_drain_ticks,
                       diagnostics.present_stage_drain_count,
                       diagnostics.present_stage_drain_max_ticks,
                       diagnostics.present_stage_retire_ticks,
                       diagnostics.present_stage_retire_count,
                       diagnostics.present_stage_retire_max_ticks,
                       diagnostics.present_stage_retire_vsync_ticks);
                printf("PRESENT_RT turnaround=%" PRIu64 "/%" PRIu64
                       "/%" PRIu64 "\n",
                       diagnostics.present_stage_turnaround_ticks,
                       diagnostics.present_stage_turnaround_count,
                       diagnostics.present_stage_turnaround_max_ticks);
                printf("PRESENT_WAKE flip=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                       " vsync=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                       " dpc=%" PRIu64 "/%" PRIu64 "/%" PRIu64 "\n",
                       diagnostics.present_wake_flip_worker_ticks,
                       diagnostics.present_wake_flip_worker_count,
                       diagnostics.present_wake_flip_worker_max_ticks,
                       diagnostics.present_wake_vsync_worker_ticks,
                       diagnostics.present_wake_vsync_worker_count,
                       diagnostics.present_wake_vsync_worker_max_ticks,
                       diagnostics.present_wake_dpc_ticks,
                       diagnostics.present_wake_dpc_count,
                       diagnostics.present_wake_dpc_max_ticks);
                printf("PRESENT_VSYNC notify=%" PRIu64 "/%" PRIu64
                       "/%" PRIu64 " coalesced=%" PRIu64
                       " sync_busy=%" PRIu64 "\n",
                       diagnostics.present_vsync_notify_ticks,
                       diagnostics.present_vsync_notify_count,
                       diagnostics.present_vsync_notify_max_ticks,
                       diagnostics.present_vsync_tick_coalesced,
                       diagnostics.present_vsync_synchronize_busy);
        }
        if (diagnostics.version >= 140u) {
            printf("SUBMIT_COMPLETION_LATENCY ticks=%" PRIu64
                   " count=%" PRIu64
                   " max=%" PRIu64
                   " unmatched=%" PRIu64 "\n",
                   diagnostics.submit_to_completion_ticks,
                   diagnostics.submit_to_completion_count,
                   diagnostics.submit_to_completion_max_ticks,
                   diagnostics.submit_to_completion_unmatched);
                printf("DCP_WAKE ring=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                       " src_present=%" PRIu64 " src_dpc=%" PRIu64
                       " src_watchdog=%" PRIu64 "\n",
                       diagnostics.display_ring_worker_wake_ticks,
                       diagnostics.display_ring_worker_wake_count,
                       diagnostics.display_ring_worker_wake_max_ticks,
                       diagnostics.display_ring_worker_wake_present,
                       diagnostics.display_ring_worker_wake_dpc,
                       diagnostics.display_ring_worker_wake_watchdog);
                printf("DCP_RPC a407=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                       " a408=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                       " d589=%" PRIu64 "/%" PRIu64 "/%" PRIu64 "\n",
                       diagnostics.display_swap_a407_ack_ticks,
                       diagnostics.display_swap_a407_ack_count,
                       diagnostics.display_swap_a407_ack_max_ticks,
                       diagnostics.display_swap_a408_ack_ticks,
                       diagnostics.display_swap_a408_ack_count,
                       diagnostics.display_swap_a408_ack_max_ticks,
                       diagnostics.display_swap_d589_ticks,
                       diagnostics.display_swap_d589_count,
                       diagnostics.display_swap_d589_max_ticks);
            }
        }
        if (diagnostics.version >= 141u) {
            printf("SUBMIT_EXEC_FAIL count=%" PRIu32
                   " boundary=%" PRIu32
                   " command=%" PRIu32 " pipeline=%" PRIu32
                   " sync=%" PRIu32 " clean=%" PRIu32 "/%" PRIu32
                   "\n",
                   diagnostics.submit_exec_failure_count,
                   diagnostics.submit_exec_failure_boundary,
                   diagnostics.submit_exec_failure_command_index,
                   diagnostics.submit_exec_failure_pipeline_index,
                   diagnostics.submit_exec_failure_sync_mode,
                   diagnostics.submit_exec_failure_clean_pipeline_covered,
                   diagnostics.submit_exec_failure_clean_code_covered);
            printf("SUBMIT_EXEC_BOUNDARY_KEY 1=map 2=owner 3=republish"
                   " 4=shadow_publish 5=clean_publish 6=clean_omit"
                   " 7=readback 8=producer_or_plan_zero"
                   " 9=direct_publish\n");
            printf("SUBMIT_EXEC_STATUS walk=0x%08" PRIx32
                   "/0x%08" PRIx32
                   " republish=0x%08" PRIx32
                   " post_copy=0x%08" PRIx32
                   " shadow=0x%08" PRIx32
                   " direct=0x%08" PRIx32
                   " cache=%" PRIu32 "\n",
                   (uint32_t)diagnostics.submit_exec_failure_pipeline_walk_status,
                   (uint32_t)diagnostics.submit_exec_failure_code_walk_status,
                   (uint32_t)diagnostics.submit_exec_failure_republish_status,
                   (uint32_t)diagnostics.submit_exec_failure_post_copy_status,
                   (uint32_t)diagnostics.submit_exec_failure_shadow_status,
                   (uint32_t)diagnostics.submit_exec_failure_direct_status,
                   diagnostics.submit_exec_failure_direct_cache_class);
            printf("SUBMIT_EXEC_BYTES source=%" PRIu32 "/%08" PRIx32
                   " shadow=%" PRIu32 "/%08" PRIx32
                   " post=%" PRIu32 "/%" PRIu32 "/%08" PRIx32 "\n",
                   diagnostics.submit_exec_failure_source_nonzero_words,
                   diagnostics.submit_exec_failure_source_hash,
                   diagnostics.submit_exec_failure_shadow_nonzero_words,
                   diagnostics.submit_exec_failure_shadow_hash,
                   diagnostics.submit_exec_failure_post_nonzero_words,
                   diagnostics.submit_exec_failure_post_first_nonzero_word,
                   diagnostics.submit_exec_failure_post_hash);
            printf("SUBMIT_EXEC_RANGE pipeline=0x%016" PRIx64
                   "/0x%016" PRIx64 "/0x%016" PRIx64
                   " code=0x%016" PRIx64 "/0x%016" PRIx64
                   "/0x%016" PRIx64
                   " source_pa=0x%016" PRIx64 "\n",
                   diagnostics.submit_exec_failure_pipeline_va,
                   diagnostics.submit_exec_failure_pipeline_physical,
                   diagnostics.submit_exec_failure_pipeline_leaf,
                   diagnostics.submit_exec_failure_code_va,
                   diagnostics.submit_exec_failure_code_physical,
                   diagnostics.submit_exec_failure_code_leaf,
                   diagnostics.submit_exec_failure_shadow_source_physical);
            printf("SUBMIT_EXEC_GENERATION mapping=%" PRIu64
                   " direct=%" PRIu64 " conflict=%" PRIu64
                   " shadow=%" PRIu64 "\n",
                   diagnostics.submit_exec_failure_mapping_generation,
                   diagnostics.submit_exec_failure_direct_binding_generation,
                   diagnostics.submit_exec_failure_pfn_conflict_generation,
                   diagnostics.submit_exec_failure_shadow_generation);
        }
        if (diagnostics.version >= 142u) {
            static const char *const range_name[
                AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT] = {
                    "cdm", "pipeline", "code"};

            printf("SUBMIT_COMPUTE_EXEC_FAIL count=%" PRIu32
                   " boundary=%" PRIu32 " status=0x%08" PRIx32
                   " command=%" PRIu32 " sync=%" PRIu32
                   " cdm_type=%" PRIu32 " code_offset=0x%08" PRIx32
                   " attribution=%" PRIu32 "\n",
                   diagnostics.submit_compute_exec_failure_count,
                   diagnostics.submit_compute_exec_failure_boundary,
                   (uint32_t)diagnostics.submit_compute_exec_failure_status,
                   diagnostics.submit_compute_exec_failure_command_index,
                   diagnostics.submit_compute_exec_failure_sync_mode,
                   diagnostics.submit_compute_exec_failure_cdm_block_type,
                   diagnostics.submit_compute_exec_failure_code_offset,
                   diagnostics.submit_compute_exec_failure_zero_attribution);
            printf("SUBMIT_COMPUTE_EXEC_BOUNDARY_KEY"
                   " 1=cdm_head_truncated 2=cdm_head_read"
                   " 3=cdm_block_type 4=cdm_launch_truncated"
                   " 5=cdm_launch_read 6=pipeline_offset_zero"
                   " 7=pipeline_offset_overflow 8=pipeline_sync"
                   " 9=pipeline_read 10=code_offset_zero"
                   " 11=code_offset_overflow 12=code_sync"
                   " 13=code_read 14=code_all_zero\n");
            printf("SUBMIT_COMPUTE_EXEC_STATUS copy=0x%08" PRIx32
                   "/0x%08" PRIx32 "/0x%08" PRIx32
                   " snapshot=0x%08" PRIx32 "/0x%08" PRIx32
                   "/0x%08" PRIx32
                   " shadow_capture=0x%08" PRIx32
                   " republish=0x%08" PRIx32
                   " post_copy=0x%08" PRIx32 "\n",
                   (uint32_t)diagnostics.submit_compute_exec_failure_cdm_copy_status,
                   (uint32_t)diagnostics.submit_compute_exec_failure_pipeline_copy_status,
                   (uint32_t)diagnostics.submit_compute_exec_failure_code_copy_status,
                   (uint32_t)diagnostics.submit_compute_exec_failure_cdm_snapshot_status,
                   (uint32_t)diagnostics.submit_compute_exec_failure_pipeline_snapshot_status,
                   (uint32_t)diagnostics.submit_compute_exec_failure_code_snapshot_status,
                   (uint32_t)diagnostics.submit_compute_exec_failure_shadow_capture_status,
                   (uint32_t)diagnostics.submit_compute_exec_failure_republish_status,
                   (uint32_t)diagnostics.submit_compute_exec_failure_post_copy_status);
            printf("SUBMIT_COMPUTE_EXEC_CDM cursor=0x%016" PRIx64
                   " end=0x%016" PRIx64 " words=%08" PRIx32
                   "/%08" PRIx32 "\n",
                   diagnostics.submit_compute_exec_failure_cdm_cursor,
                   diagnostics.submit_compute_exec_failure_cdm_end,
                   diagnostics.submit_compute_exec_failure_cdm_words[0],
                   diagnostics.submit_compute_exec_failure_cdm_words[1]);
            for (uint32_t index = 0u;
                 index < AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT; index++) {
                printf("SUBMIT_COMPUTE_EXEC_RANGE name=%s"
                       " va=0x%016" PRIx64 " pa=0x%016" PRIx64
                       " leaf=0x%016" PRIx64
                       " walk=0x%08" PRIx32
                       " shadow=0x%08" PRIx32
                       " direct=0x%08" PRIx32
                       " cache=%" PRIu32 " clean=%" PRIu32 "\n",
                       range_name[index],
                       diagnostics.submit_compute_exec_failure_range_va[index],
                       diagnostics.submit_compute_exec_failure_range_physical[index],
                       diagnostics.submit_compute_exec_failure_range_leaf[index],
                       (uint32_t)diagnostics.submit_compute_exec_failure_range_walk_status[index],
                       (uint32_t)diagnostics.submit_compute_exec_failure_range_shadow_status[index],
                       (uint32_t)diagnostics.submit_compute_exec_failure_range_direct_status[index],
                       diagnostics.submit_compute_exec_failure_range_cache_class[index],
                       diagnostics.submit_compute_exec_failure_range_clean_covered[index]);
            }
            printf("SUBMIT_COMPUTE_EXEC_PIPELINE_WORDS");
            for (uint32_t index = 0u;
                 index < AGXW_COMPUTE_DIAG_PIPELINE_WORDS; index++)
                printf(" %08" PRIx32,
                       diagnostics.submit_compute_exec_failure_pipeline_words[index]);
            printf("\nSUBMIT_COMPUTE_EXEC_CODE_WORDS");
            for (uint32_t index = 0u;
                 index < AGXW_COMPUTE_DIAG_CODE_WORDS; index++)
                printf(" %08" PRIx32,
                       diagnostics.submit_compute_exec_failure_code_words[index]);
            printf("\nSUBMIT_COMPUTE_EXEC_POST_WORDS");
            for (uint32_t index = 0u;
                 index < AGXW_COMPUTE_DIAG_CODE_WORDS; index++)
                printf(" %08" PRIx32,
                       diagnostics.submit_compute_exec_failure_post_words[index]);
            printf("\nSUBMIT_COMPUTE_EXEC_BYTES source=%" PRIu32
                   "/%08" PRIx32 " shadow=%" PRIu32 "/%08" PRIx32
                   " post=%" PRIu32 "/%" PRIu32 "/%08" PRIx32
                   " source_pa=0x%016" PRIx64 "\n",
                   diagnostics.submit_compute_exec_failure_source_nonzero_words,
                   diagnostics.submit_compute_exec_failure_source_hash,
                   diagnostics.submit_compute_exec_failure_shadow_nonzero_words,
                   diagnostics.submit_compute_exec_failure_shadow_hash,
                   diagnostics.submit_compute_exec_failure_post_nonzero_words,
                   diagnostics.submit_compute_exec_failure_post_first_nonzero_word,
                   diagnostics.submit_compute_exec_failure_post_hash,
                   diagnostics.submit_compute_exec_failure_shadow_source_physical);
            printf("SUBMIT_COMPUTE_EXEC_GENERATION mapping=%" PRIu64
                   " direct=%" PRIu64 " conflict=%" PRIu64
                   " shadow=%" PRIu64 "\n",
                   diagnostics.submit_compute_exec_failure_mapping_generation,
                   diagnostics.submit_compute_exec_failure_direct_binding_generation,
                   diagnostics.submit_compute_exec_failure_pfn_conflict_generation,
                   diagnostics.submit_compute_exec_failure_shadow_generation);
        }
        if (diagnostics.version >= 36u) {
            printf("COMPLETION_POLL_WORK request=%" PRIu32
                   " enqueue=%" PRIu32 " coalesced=%" PRIu32
                   " queued=%" PRIu32 " followup=%" PRIu32
                   " active=%" PRIu32 " peak=%" PRIu32
                   " entry=%" PRIu32 " exit=%" PRIu32
                   " status=0x%08" PRIx32
                   " drain=%" PRIu32 "/%" PRIu32 "/%" PRIu32
                   "/%" PRIu32 "\n",
                   diagnostics.hardware_completion_poll_work_requests,
                   diagnostics.hardware_completion_poll_work_enqueued,
                   diagnostics.hardware_completion_poll_work_coalesced,
                   diagnostics.hardware_completion_poll_work_queued,
                   diagnostics.hardware_completion_poll_work_followup,
                   diagnostics.hardware_completion_poll_work_active,
                   diagnostics.hardware_completion_poll_work_active_peak,
                   diagnostics.hardware_completion_poll_work_entries,
                   diagnostics.hardware_completion_poll_work_exits,
                   (uint32_t)
                       diagnostics.hardware_completion_poll_work_last_status,
                   diagnostics.application_completion_drain_entries,
                   diagnostics.application_completion_drain_owner_busy,
                   diagnostics.application_completion_drain_owned,
                   diagnostics.application_completion_drain_exits);
        }
        if (diagnostics.version >= 37u) {
            printf("SCHEDULER_DPC generation=%" PRIu32 "/%" PRIu32
                   " active=%" PRIu32 " request=%" PRIu32
                   " queue=%" PRIu32 "/%" PRIu32 "/%" PRIu32
                   " coalesced=%" PRIu32
                   " entry=%" PRIu32 " exit=%" PRIu32
                   " notify=%" PRIu32 " rerun=%" PRIu32
                   " retry=%" PRIu32 "/%" PRIu32 "/%" PRIu32
                   "/%" PRIu32 "\n",
                   diagnostics.scheduler_dpc_request_generation,
                   diagnostics.scheduler_dpc_ack_generation,
                   diagnostics.scheduler_dpc_active,
                   diagnostics.scheduler_dpc_requests,
                   diagnostics.scheduler_dpc_queue_attempts,
                   diagnostics.scheduler_dpc_queue_successes,
                   diagnostics.scheduler_dpc_queue_false,
                   diagnostics.scheduler_dpc_coalesced,
                   diagnostics.scheduler_dpc_entries,
                   diagnostics.scheduler_dpc_exits,
                   diagnostics.scheduler_dpc_notifies,
                   diagnostics.scheduler_dpc_reruns,
                   diagnostics.scheduler_dpc_retry_attempts,
                   diagnostics.scheduler_dpc_retry_queued,
                   diagnostics.scheduler_dpc_retry_coalesced,
                   diagnostics.scheduler_dpc_retry_fires);
        }
        if (diagnostics.version >= 38u) {
            printf("CDD_PRESENT entry=%" PRIu32 " blt=%" PRIu32
                   " fill=%" PRIu32 " accepted=%" PRIu32
                   " executed=%" PRIu32 " failures=%" PRIu32
                   " status=0x%08" PRIx32 " refresh=%" PRIu32
                   " refresh_status=0x%08" PRIx32 "\n",
                   diagnostics.cdd_present_entries,
                   diagnostics.cdd_present_blts,
                   diagnostics.cdd_present_color_fills,
                   diagnostics.cdd_present_packets_accepted,
                   diagnostics.cdd_present_packets_executed,
                   diagnostics.cdd_present_failures,
                   (uint32_t)diagnostics.cdd_present_last_status,
                   diagnostics.cdd_present_diagnostic_refreshes,
                   (uint32_t)
                       diagnostics.cdd_present_diagnostic_refresh_status);
        }
        if (diagnostics.version >= 39u) {
            printf("CDD_ADMISSION reject=%" PRIu32 " flags=0x%08" PRIx32
                   " context=0x%08" PRIx32 " source=0x%08" PRIx32
                   " destination=0x%08" PRIx32 " allocations=%" PRIu32
                   "/%" PRIu32 " subrects=%" PRIu32
                   " multipass=%" PRIu32 "\n",
                   diagnostics.cdd_present_last_reject_reason,
                   diagnostics.cdd_present_last_flags,
                   diagnostics.cdd_present_last_context_flags,
                   diagnostics.cdd_present_last_source_shape,
                   diagnostics.cdd_present_last_destination_shape,
                   diagnostics.cdd_present_last_num_src_allocations,
                   diagnostics.cdd_present_last_num_dst_allocations,
                   diagnostics.cdd_present_last_subrect_count,
                   diagnostics.cdd_present_last_multipass_offset);
        }
        if (diagnostics.version >= 40u) {
            printf("CDD_EXECUTE stage=%" PRIu32
                   " raw_status=0x%08" PRIx32
                   " state=0x%08" PRIx32 "/0x%08" PRIx32
                   " format=%" PRIu32 "/%" PRIu32
                   " surface=%" PRIu32 "x%" PRIu32
                   "/%" PRIu32 "x%" PRIu32
                   " rect=%" PRId32 "x%" PRId32
                   "/%" PRId32 "x%" PRId32
                   " resolver=0x%08" PRIx32 "/0x%08" PRIx32 "\n",
                   diagnostics.cdd_present_execute_stage,
                   (uint32_t)diagnostics.cdd_present_execute_raw_status,
                   diagnostics.cdd_present_execute_source_state,
                   diagnostics.cdd_present_execute_destination_state,
                   diagnostics.cdd_present_execute_source_format,
                   diagnostics.cdd_present_execute_destination_format,
                   diagnostics.cdd_present_execute_source_width,
                   diagnostics.cdd_present_execute_source_height,
                   diagnostics.cdd_present_execute_destination_width,
                   diagnostics.cdd_present_execute_destination_height,
                   diagnostics.cdd_present_execute_source_rect_width,
                   diagnostics.cdd_present_execute_source_rect_height,
                   diagnostics.cdd_present_execute_destination_rect_width,
                   diagnostics.cdd_present_execute_destination_rect_height,
                   (uint32_t)
                       diagnostics.cdd_present_execute_source_resolve_status,
                   (uint32_t)diagnostics
                       .cdd_present_execute_destination_resolve_status);
        }
        printf("PAGING_UPDATE detail=%" PRIu32 " flags=0x%08" PRIx32
               " level=%" PRIu32 " start=%" PRIu32 " count=%" PRIu32
               " allocation=%" PRIu32 " mode=%" PRIu32
               " pte_pagesize=%" PRIu32 " pte_valid=%" PRIu32
               " pte_segment=%" PRIu32 " first_va=0x%08" PRIx32
               "%08" PRIx32 " allocation_offset=0x%08" PRIx32
               "%08" PRIx32 " allocation_size=0x%08" PRIx32
               "%08" PRIx32 " pte_address=0x%08" PRIx32
               "%08" PRIx32 " driver_protection=0x%08" PRIx32
               "%08" PRIx32 " effective_protection=0x%08" PRIx32
               "%08" PRIx32 " canonicalized=%" PRIu32
               " canonical_reason=%" PRIu32
               " pte_flags=0x%08" PRIx32 "%08" PRIx32
               " nx=%" PRIu32 " ro=%" PRIu32 " zero=%" PRIu32
               " large=%" PRIu32 "\n",
               diagnostics.failure_detail, diagnostics.update_flags,
               diagnostics.page_table_level, diagnostics.start_index,
               diagnostics.entry_count, diagnostics.allocation_present,
               diagnostics.update_mode,
               diagnostics.pte_page_table_page_size,
               diagnostics.pte_valid, diagnostics.pte_segment,
               diagnostics.first_pte_va_high,
               diagnostics.first_pte_va_low,
               diagnostics.allocation_offset_high,
               diagnostics.allocation_offset_low,
               diagnostics.update_allocation_size_high,
               diagnostics.update_allocation_size_low,
               diagnostics.pte_page_address_high,
               diagnostics.pte_page_address_low,
               diagnostics.update_driver_protection_high,
               diagnostics.update_driver_protection_low,
               diagnostics.update_effective_driver_protection_high,
               diagnostics.update_effective_driver_protection_low,
               diagnostics.update_protection_canonicalization_count,
               diagnostics.update_protection_canonicalization_reason,
               diagnostics.update_first_pte_flags_high,
               diagnostics.update_first_pte_flags_low,
               diagnostics.update_first_pte_no_execute,
               diagnostics.update_first_pte_read_only,
               diagnostics.update_first_pte_zero,
               diagnostics.update_first_pte_large_page);
        print_allocation_diagnostics(&diagnostics);
        printf("DISPLAY_SCANOUT mode=%" PRIu32 " caps=%" PRIu32
               " completion_source=%" PRIu32 " retirement_model=%" PRIu32
               " maps=%" PRIu32 " presents=%" PRIu32 "/%" PRIu32
               " uncertain=%" PRIu32 " completions=%" PRIu32
               " completed=%" PRIu32 " abandoned=%" PRIu32
               " retirements=%" PRIu32 "\n",
               diagnostics.display_scanout_mode,
               diagnostics.display_scanout_caps_version,
               diagnostics.display_completion_source,
               diagnostics.display_retirement_model,
               diagnostics.display_map_count,
               diagnostics.display_present_attempt_count,
               diagnostics.display_present_submitted_count,
               diagnostics.display_present_uncertain_count,
               diagnostics.display_completion_count,
               diagnostics.display_completion_completed_count,
               diagnostics.display_completion_abandoned_count,
               diagnostics.display_retirement_count);
        printf("DISPLAY_OCCLUDED seen=%" PRIu32
               " immediate=%" PRIu32
               " defer=%" PRIu32 "/%" PRIu32 "/%" PRIu32
               " retry_ref=%" PRIu32 "/%" PRIu32 "/%" PRIu32 "\n",
               diagnostics.display_occluded_status_count,
               diagnostics.display_occluded_immediate_retire_count,
               diagnostics.display_occluded_defer_attempt_count,
               diagnostics.display_occluded_defer_success_count,
               diagnostics.display_occluded_defer_failure_count,
               diagnostics.display_occluded_retry_reference_acquired_count,
               diagnostics
                   .display_occluded_retry_reference_validation_released_count,
               diagnostics
                   .display_occluded_retry_reference_acquired_transferred_count);
        if (diagnostics.version >= 118u) {
            struct apple_display_direct_v3_diagnostics_v1 display_dcp;
            uint32_t first;
            uint32_t serial;

            printf("DISPLAY_CALLBACK entry=%" PRIu32
                   " entry_pending=%" PRIu32
                   " entry_no_pending=%" PRIu32
                   " drops=%" PRIu32
                   " enqueue=%" PRIu64 " dequeue=%" PRIu64 "\n",
                   diagnostics.display_callback_entry_count,
                   diagnostics.display_callback_entry_pending_count,
                   diagnostics.display_callback_entry_no_pending_count,
                   diagnostics.display_callback_drop_count,
                   diagnostics.display_callback_enqueue_sequence,
                   diagnostics.display_callback_dequeue_sequence);
            printf("DISPLAY_COMPLETION exact=%" PRIu32
                   " mismatch=%" PRIu32
                   " uncorrelated=%" PRIu32
                   " no_pending=%" PRIu32
                   " token_mismatch=%" PRIu32
                   " overflow=%" PRIu32 "\n",
                   diagnostics.display_completion_match_count,
                   diagnostics.display_completion_mismatch_count,
                   diagnostics.display_completion_uncorrelated_count,
                   diagnostics.display_completion_no_pending_count,
                   diagnostics.display_completion_token_mismatch_count,
                   diagnostics.display_completion_overflow);
            printf("DISPLAY_COMPLETION_FIRST reason=%" PRIu32
                   " expected_token=%" PRIu32
                   " received_token=%" PRIu32
                   " pending_flip_generation=%" PRIu64
                   " received_completion_generation=%" PRIu64 "\n",
                   diagnostics.display_completion_first_mismatch_reason,
                   diagnostics.display_completion_first_expected_token,
                   diagnostics.display_completion_first_received_token,
                   diagnostics
                       .display_completion_first_pending_flip_generation,
                   diagnostics
                       .display_completion_first_received_completion_generation);
            printf("DISPLAY_PENDING in_use=%" PRIu32
                   " token=%" PRIu32
                   " generation=%" PRIu64
                   " age_ticks=%" PRIu64 "\n",
                   diagnostics.display_pending_present_in_use,
                   diagnostics.display_pending_present_token,
                   diagnostics.display_pending_present_generation,
                   diagnostics.display_pending_present_age_ticks);
            printf("DISPLAY_FLIP_SLOTS busy=0x%08" PRIx32
                   " ready=0x%08" PRIx32
                   " deferred=0x%08" PRIx32
                   " generations=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                   "/%" PRIu64 "/%" PRIu64 "/%" PRIu64 "/%" PRIu64
                   "/%" PRIu64 "\n",
                   diagnostics.display_flip_slot_busy_bitmap,
                   diagnostics.display_flip_slot_ready_bitmap,
                   diagnostics.display_flip_slot_deferred_bitmap,
                   diagnostics.display_flip_slot_generation[0],
                   diagnostics.display_flip_slot_generation[1],
                   diagnostics.display_flip_slot_generation[2],
                   diagnostics.display_flip_slot_generation[3],
                   diagnostics.display_flip_slot_generation[4],
                   diagnostics.display_flip_slot_generation[5],
                   diagnostics.display_flip_slot_generation[6],
                   diagnostics.display_flip_slot_generation[7]);
            printf("DISPLAY_WORKER_BREAK last=%" PRIu32
                   " poisoned=%" PRIu32
                   " power_wake=%" PRIu32
                   " overflow=%" PRIu32
                   " pending_present=%" PRIu32
                   " mpo_completion=%" PRIu32
                   " no_slot=%" PRIu32
                   " gpu_write=%" PRIu32 "\n",
                   diagnostics.display_worker_last_break_reason,
                   diagnostics.display_worker_break_count[
                       AGXW_DISPLAY_WORKER_BREAK_POISONED],
                   diagnostics.display_worker_break_count[
                       AGXW_DISPLAY_WORKER_BREAK_POWER_WAKE],
                   diagnostics.display_worker_break_count[
                       AGXW_DISPLAY_WORKER_BREAK_COMPLETION_OVERFLOW],
                   diagnostics.display_worker_break_count[
                       AGXW_DISPLAY_WORKER_BREAK_PENDING_PRESENT],
                   diagnostics.display_worker_break_count[
                       AGXW_DISPLAY_WORKER_BREAK_MPO_COMPLETION],
                   diagnostics.display_worker_break_count[
                       AGXW_DISPLAY_WORKER_BREAK_NO_READY_SLOT],
                   diagnostics.display_worker_break_count[
                       AGXW_DISPLAY_WORKER_BREAK_GPU_WRITE_PENDING]);
            printf("SET_ADDRESS_LIFECYCLE calls=%" PRIu32
                   " context_count=%" PRId32
                   " flags=0x%08" PRIx32
                   " accepted=%" PRIu32
                   " rejected=%" PRIu32
                   " reject_reason=%" PRIu32
                   " status=0x%08" PRIx32
                   " accepted_generation=%" PRIu64 "\n",
                   diagnostics.display_set_address_calls,
                   diagnostics.display_set_address_last_context_count,
                   diagnostics.display_set_address_last_flags,
                   diagnostics.display_set_address_accepted_count,
                   diagnostics.display_set_address_rejected_count,
                   diagnostics.display_set_address_last_reject_reason,
                   (uint32_t)diagnostics.display_set_address_last_status,
                   diagnostics.display_set_address_last_accepted_generation);
            printf("VIDPN_VISIBILITY_ORDER transitions=%" PRIu32
                   " duplicates=%" PRIu32
                   " events=%" PRIu32 "\n",
                   diagnostics.vidpn_visibility_transition_count,
                   diagnostics.vidpn_visibility_duplicate_count,
                   diagnostics.vidpn_visibility_event_count);

            first = diagnostics.vidpn_visibility_event_count >
                            AGXW_VISIBILITY_EVENT_RING_COUNT
                        ? diagnostics.vidpn_visibility_event_count -
                              AGXW_VISIBILITY_EVENT_RING_COUNT + 1u
                        : 1u;
            for (serial = first;
                 serial <= diagnostics.vidpn_visibility_event_count;
                 serial++) {
                const struct agxw_visibility_event *event =
                    &diagnostics.vidpn_visibility_events[
                        (serial - 1u) % AGXW_VISIBILITY_EVENT_RING_COUNT];

                if (event->serial != serial)
                    continue;
                printf("VIDPN_VISIBILITY_EVENT serial=%" PRIu32
                       " source=%" PRIu32
                       " visible=%" PRIu32
                       " duplicate=%" PRIu32
                       " qpc=%" PRIu64 "\n",
                       event->serial, event->source_id, event->visible,
                       event->duplicate, event->qpc);
            }

            memcpy(&display_dcp,
                   diagnostics.display_direct_v3_diagnostics,
                   sizeof(display_dcp));
            printf("DISPLAY_DCP_DIAGNOSTICS signature=0x%08" PRIx32
                   " version=%" PRIu32 " size=%" PRIu32
                   " valid=%" PRIu32 "\n",
                   display_dcp.signature, display_dcp.version,
                   display_dcp.size,
                   display_dcp.signature ==
                               APPLE_DISPLAY_DIRECT_V3_DIAGNOSTICS_SIGNATURE &&
                           display_dcp.version ==
                               APPLE_DISPLAY_DIRECT_V3_DIAGNOSTICS_VERSION &&
                           display_dcp.size == sizeof(display_dcp)
                       ? 1u
                       : 0u);
            if (display_dcp.signature ==
                    APPLE_DISPLAY_DIRECT_V3_DIAGNOSTICS_SIGNATURE &&
                display_dcp.version ==
                    APPLE_DISPLAY_DIRECT_V3_DIAGNOSTICS_VERSION &&
                display_dcp.size == sizeof(display_dcp)) {
                printf("DISPLAY_DCP_TX serial=%" PRIu64
                       " last_origin=%" PRIu32
                       " origins=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                       "/%" PRIu64 "/%" PRIu64 "/%" PRIu64
                       " depth=%" PRIu32 "/%" PRIu32
                       " overlap=%" PRIu64
                       " context_overwrite=%" PRIu64
                       " token_overwrite=%" PRIu64 "\n",
                       display_dcp.transaction_serial,
                       display_dcp.transaction_last_origin,
                       display_dcp.transaction_probe_count,
                       display_dcp.transaction_brightness_count,
                       display_dcp.transaction_cursor_count,
                       display_dcp.transaction_legacy_count,
                       display_dcp.transaction_visibility_count,
                       display_dcp.transaction_v3_count,
                       display_dcp.outstanding_depth_before_push,
                       display_dcp.outstanding_depth_max,
                       display_dcp.independent_top_level_overlap_count,
                       display_dcp.submission_context_overwrite_count,
                       display_dcp.token_pair_overwrite_count);
                printf("DISPLAY_DCP_FIRST_OVERLAP valid=%" PRIu32
                       " serial=%" PRIu64 "/%" PRIu64
                       " origin=%" PRIu32 "/%" PRIu32
                       " depth=%" PRIu32
                       " token=%" PRIu32 " dcp_id=%" PRIu32
                       " push_valid=%" PRIu32
                       " push_status=%" PRId32 "\n",
                       display_dcp.first_overlap_valid,
                       display_dcp.first_overlap_prior_serial,
                       display_dcp.first_overlap_new_serial,
                       display_dcp.first_overlap_prior_origin,
                       display_dcp.first_overlap_new_origin,
                       display_dcp.first_overlap_depth_before_push,
                       display_dcp.first_overlap_prior_token,
                       display_dcp.first_overlap_prior_dcp_id,
                       display_dcp.first_overlap_push_result_valid,
                       display_dcp.first_overlap_push_status);
                printf("DISPLAY_DCP_FIRST_TOKEN_OVERWRITE valid=%" PRIu32
                       " serial=%" PRIu64 "/%" PRIu64
                       " origin=%" PRIu32 "/%" PRIu32
                       " depth=%" PRIu32
                       " token=%" PRIu32 " dcp_id=%" PRIu32
                       " outcome=%" PRIu32
                       " cmd_busy=%" PRIu64
                       " swap_pending=%" PRIu64
                       " push_valid=%" PRIu32
                       " push_status=%" PRId32 "\n",
                       display_dcp.first_token_overwrite_valid,
                       display_dcp.first_token_overwrite_prior_serial,
                       display_dcp.first_token_overwrite_new_serial,
                       display_dcp.first_token_overwrite_prior_origin,
                       display_dcp.first_token_overwrite_new_origin,
                       display_dcp
                           .first_token_overwrite_depth_before_push,
                       display_dcp.first_token_overwrite_prior_token,
                       display_dcp.first_token_overwrite_prior_dcp_id,
                       display_dcp.first_token_overwrite_prior_outcome,
                       display_dcp.token_pair_overwrite_cmd_busy_count,
                       display_dcp.token_pair_overwrite_swap_pending_count,
                       display_dcp
                           .first_token_overwrite_push_result_valid,
                       display_dcp.first_token_overwrite_push_status);
                printf("DISPLAY_DCP_A407 push=%" PRIu64 "/%" PRIu64
                       " push_status=%" PRId32
                       " done=%" PRIu64 "/%" PRIu64
                       " dcp_id=%" PRIu32 "\n",
                       display_dcp.a407_push_success_count,
                       display_dcp.a407_push_failure_count,
                       display_dcp.a407_last_core_status,
                       display_dcp.a407_done_success_count,
                       display_dcp.a407_done_failure_count,
                       display_dcp.a407_done_last_dcp_id);
                printf("DISPLAY_DCP_A408 push=%" PRIu64 "/%" PRIu64
                       " push_status=%" PRId32
                       " reply=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                       " ret_valid=%" PRIu32 " ret=%" PRIu32 "\n",
                       display_dcp.a408_push_success_count,
                       display_dcp.a408_push_failure_count,
                       display_dcp.a408_push_last_status,
                       display_dcp.a408_reply_accepted_count,
                       display_dcp.a408_reply_rejected_count,
                       display_dcp.a408_reply_malformed_count,
                       display_dcp.a408_reply_last_ret_valid,
                       display_dcp.a408_reply_last_ret);
                printf("DISPLAY_DCP_D589 raw=%" PRIu64
                       " lengths=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                       "/%" PRIu64
                       " last_length=%" PRIu32
                       " last_id=%" PRIu32
                       " tracker=%" PRIu64 "/%" PRIu64
                       " notify=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                       "\n",
                       display_dcp.raw_d589_count,
                       display_dcp.raw_d589_m1n1_length_count,
                       display_dcp.raw_d589_asahi_length_count,
                       display_dcp.raw_d589_other_prefix_count,
                       display_dcp.raw_d589_short_parse_failure_count,
                       display_dcp.raw_d589_last_input_length,
                       display_dcp.raw_d589_last_wire_id,
                       display_dcp.tracker_match_count,
                       display_dcp.tracker_miss_count,
                       display_dcp.tracker_notify_attempt_count,
                       display_dcp.tracker_notify_delivery_count,
                       display_dcp.tracker_notify_drop_null_count);
                printf("DISPLAY_DCP_TOKEN map=%" PRIu64 "/%" PRIu64
                       " last_input=%" PRIu32
                       " current=%" PRIu32 "/%" PRIu32
                       " origin=%" PRIu32 "/%" PRIu32 "\n",
                       display_dcp.token_map_hit_count,
                       display_dcp.token_map_miss_count,
                       display_dcp.token_map_last_input_id,
                       display_dcp.current_token,
                       display_dcp.current_dcp_id,
                       display_dcp.current_origin,
                       display_dcp.token_map_last_origin);
                printf("DISPLAY_DCP_EVENT enqueue=%" PRIu64
                       " drops=%" PRIu64
                       " no_callback=%" PRIu64
                       " queue_full=%" PRIu64
                       " last_reason=%" PRIu32 "\n",
                       display_dcp.event_enqueue_count,
                       display_dcp.event_drop_count,
                       display_dcp.event_drop_no_callback_count,
                       display_dcp.event_drop_queue_full_count,
                       display_dcp.event_last_drop_reason);
            }
        }
        printf("DISPLAY_FLIP generation=%" PRIu32 ":%08" PRIx32
               " dequeued=%" PRIu32 ":%08" PRIx32
               " completed=%" PRIu32 ":%08" PRIx32
               " status=0x%08" PRIx32
               " get_or_map=%" PRIu32 "/%" PRIu32 "/0x%08" PRIx32
               " map_scanout=%" PRIu32 "/%" PRIu32 "/0x%08" PRIx32
               "\n",
               diagnostics.display_flip_generation_high,
               diagnostics.display_flip_generation_low,
               diagnostics.display_flip_dequeued_generation_high,
               diagnostics.display_flip_dequeued_generation_low,
               diagnostics.display_flip_completed_generation_high,
               diagnostics.display_flip_completed_generation_low,
               (uint32_t)diagnostics.display_flip_last_status,
               diagnostics.display_get_or_map_attempts,
               diagnostics.display_get_or_map_last_stage,
               (uint32_t)diagnostics.display_get_or_map_last_status,
               diagnostics.display_map_scanout_attempts,
               diagnostics.display_map_scanout_last_stage,
               (uint32_t)diagnostics.display_map_scanout_last_status);
        printf("DISPLAY_COMPAT_COPY attempts=%" PRIu32
               " successes=%" PRIu32 " stage=%" PRIu32
               " status=0x%08" PRIx32 " page=%" PRId32
               " state=0x%08" PRIx32 " source=%" PRIu32
               " length=%" PRIu32 "\n",
               diagnostics.display_compatibility_copy_attempts,
               diagnostics.display_compatibility_copy_successes,
               diagnostics.display_compatibility_copy_last_stage,
               (uint32_t)diagnostics.display_compatibility_copy_last_status,
               diagnostics.display_compatibility_copy_last_page_index,
               diagnostics.display_compatibility_copy_last_page_state,
               diagnostics.display_compatibility_copy_last_source,
               diagnostics.display_compatibility_copy_last_length);
        printf("SET_ROOT calls=%" PRIu32 " successes=%" PRIu32
               " failures=%" PRIu32 " stage=%" PRIu32
               " detail=%" PRIu32 " context=%" PRIu32 ":%08" PRIx32
               " segment=%" PRIu32 " offset=%" PRIu32 ":%08" PRIx32
               " entries=%" PRIu32 " vm=%" PRIu32
               " process=%" PRIu32 ":%08" PRIx32
               " desired=%" PRIu32 ":%08" PRIx32
               " current=%" PRIu32 ":%08" PRIx32
               " resolved=%" PRIu32 ":%08" PRIx32
               " historical=%" PRIu32 " backend=%" PRId32
               " platform=0x%08" PRIx32 " mapper=0x%08" PRIx32
               " kind=%" PRIu32 " device=%" PRIu32 ":%08" PRIx32
               " device_flags=0x%08" PRIx32 "\n",
               diagnostics.set_root_calls,
               diagnostics.set_root_successes,
               diagnostics.set_root_failures,
               diagnostics.set_root_last_stage,
               diagnostics.set_root_last_detail,
               diagnostics.set_root_context_high,
               diagnostics.set_root_context_low,
               diagnostics.set_root_segment_id,
               diagnostics.set_root_offset_high,
               diagnostics.set_root_offset_low,
               diagnostics.set_root_num_entries,
               diagnostics.set_root_vm_id,
               diagnostics.set_root_process_high,
               diagnostics.set_root_process_low,
               diagnostics.set_root_desired_high,
               diagnostics.set_root_desired_low,
               diagnostics.set_root_current_high,
               diagnostics.set_root_current_low,
               diagnostics.set_root_resolved_high,
               diagnostics.set_root_resolved_low,
               diagnostics.set_root_historical_match,
               diagnostics.set_root_backend_result,
               (uint32_t)diagnostics.set_root_platform_status,
               (uint32_t)diagnostics.set_root_mapper_status,
               diagnostics.set_root_context_kind,
               diagnostics.set_root_device_high,
               diagnostics.set_root_device_low,
               diagnostics.set_root_device_flags);
        printf("DISPLAY_REFRESH hz=%" PRIu32 " millihz=%" PRIu32
               " dcp_fps_16_16=0x%08" PRIx32
               " period_100ns=%" PRIu32 " enabled=%" PRIu32
               " callbacks=%" PRIu32 ":%08" PRIx32
               " notified=%" PRIu32 ":%08" PRIx32
               " resume_ok=%" PRIu32 " resume_mismatch=%" PRIu32
               " resume_status=0x%08" PRIx32
               " resume_fps_16_16=0x%08" PRIx32
               " fixed_120_enabled=%" PRIu32 "\n",
               diagnostics.display_refresh_hz,
               diagnostics.display_refresh_millihz,
               diagnostics.display_dcp_timing_fps_16_16,
               diagnostics.display_vsync_period_100ns,
               diagnostics.display_vsync_enabled,
               diagnostics.display_vsync_callback_count_high,
               diagnostics.display_vsync_callback_count_low,
               diagnostics.display_vsync_notify_count_high,
               diagnostics.display_vsync_notify_count_low,
               diagnostics.display_resume_success_count,
               diagnostics.display_resume_rate_mismatch_count,
               (uint32_t)diagnostics.display_resume_last_status,
               diagnostics.display_resume_selected_fps_16_16,
               diagnostics.display_fixed_120_enabled);
        /* v50: knob vs achievement.  mode=1 open=0 = IOMFB requested but the
         * first_client_open chain failed and the iboot path is carrying the
         * panel (check the display start telemetry for the failing step). */
        printf("DCP_CLIENT mode=%" PRIu32 " iomfb_open=%" PRIu32 "\n",
               diagnostics.display_dcp_client_mode,
               diagnostics.display_iomfb_client_open);
        printf("QUEUE_CREATE step=%" PRIu32 " status=0x%08" PRIx32 "\n",
               diagnostics.queue_create_failure_step,
               (uint32_t)diagnostics.queue_create_failure_status);
        printf("ROOT_PUBLISH reason=%" PRIu32 " refs=%" PRIu32
               " vms=%" PRIu32 " old=0x%08" PRIx32 "%08" PRIx32
               " new=0x%08" PRIx32 "%08" PRIx32 "\n",
               diagnostics.root_publish_failure_reason,
               diagnostics.root_publish_device_references,
               diagnostics.root_publish_matching_vm_count,
               diagnostics.root_publish_old_root_high,
               diagnostics.root_publish_old_root_low,
               diagnostics.root_publish_new_root_high,
               diagnostics.root_publish_new_root_low);
        printf("SUBMIT gen=%" PRIu32 " phase=%" PRIu32 " vm=%" PRIu32
               " queue=%" PRIu32 " hw=%" PRIu32 " notify=%" PRIu32
               " cmds=%" PRIu32 "/%" PRIu32 "/%" PRIu32
               " events=%" PRIu32 "/%" PRIu32 "/%" PRIu32
               " pipes=0x%08" PRIx32 "\n",
               diagnostics.submit_generation, diagnostics.submit_phase,
               diagnostics.submit_vm_id, diagnostics.submit_queue_id,
               diagnostics.submit_hardware_command_count,
               diagnostics.submit_notification_count,
               diagnostics.submit_command_count[0],
               diagnostics.submit_command_count[1],
               diagnostics.submit_command_count[2],
               diagnostics.submit_event_count[0],
               diagnostics.submit_event_count[1],
               diagnostics.submit_event_count[2],
               diagnostics.submit_pipe_mask);
        printf("SUBMIT_EXEC cdm=0x%08" PRIx32 "%08" PRIx32
               "..0x%08" PRIx32 "%08" PRIx32
               " walk=%" PRId32 " pa=0x%08" PRIx32 "%08" PRIx32
               " words=%08" PRIx32 "/%08" PRIx32 "/%08" PRIx32
               "/%08" PRIx32 " usc=0x%08" PRIx32 "%08" PRIx32
               " walk=%" PRId32 " pa=0x%08" PRIx32 "%08" PRIx32
               " work=0x%08" PRIx32 "%08" PRIx32
               " ring=%" PRIu32 " target=0x%08" PRIx32 "\n",
               diagnostics.submit_cdm_base_high,
               diagnostics.submit_cdm_base_low,
               diagnostics.submit_cdm_end_high,
               diagnostics.submit_cdm_end_low,
               diagnostics.submit_cdm_walk_status,
               diagnostics.submit_cdm_physical_high,
               diagnostics.submit_cdm_physical_low,
               diagnostics.submit_cdm_word[0],
               diagnostics.submit_cdm_word[1],
               diagnostics.submit_cdm_word[2],
               diagnostics.submit_cdm_word[3],
               diagnostics.submit_usc_base_high,
               diagnostics.submit_usc_base_low,
               diagnostics.submit_usc_walk_status,
               diagnostics.submit_usc_physical_high,
               diagnostics.submit_usc_physical_low,
               diagnostics.submit_work_dva_high,
               diagnostics.submit_work_dva_low,
               diagnostics.submit_compute_ring_count,
               diagnostics.submit_target_stamp);
        printf("SUBMIT_COMPUTE helper=0x%08" PRIx32
               " cfg=0x%08" PRIx32 " sampler_count=%" PRIu32
               " data=0x%08" PRIx32 "%08" PRIx32
               " sampler=0x%08" PRIx32 "%08" PRIx32
               " shader=0x%08" PRIx32 "%08" PRIx32 "\n",
               diagnostics.submit_compute_helper_binary,
               diagnostics.submit_compute_helper_cfg,
               diagnostics.submit_compute_sampler_count,
               diagnostics.submit_compute_helper_data_high,
               diagnostics.submit_compute_helper_data_low,
               diagnostics.submit_compute_sampler_heap_high,
               diagnostics.submit_compute_sampler_heap_low,
               diagnostics.submit_compute_shader_dva_high,
               diagnostics.submit_compute_shader_dva_low);
        for (uint32_t index = 0u;
             index < AGXW_COMPUTE_DIAG_POINTER_COUNT; index++) {
            printf("SUBMIT_COMPUTE_PTR role=%s dva=0x%08" PRIx32
                   "%08" PRIx32 " walk=%" PRId32
                   " pa=0x%08" PRIx32 "%08" PRIx32 "\n",
                   compute_pointer_name[index],
                   diagnostics.submit_compute_pointer_dva_high[index],
                   diagnostics.submit_compute_pointer_dva_low[index],
                   diagnostics.submit_compute_pointer_walk_status[index],
                   diagnostics.submit_compute_pointer_physical_high[index],
                   diagnostics.submit_compute_pointer_physical_low[index]);
        }
        printf("SUBMIT_COMPUTE_WORK_HEAD");
        for (uint32_t index = 0u;
             index < AGXW_COMPUTE_DIAG_WORK_HEAD_WORDS; index++)
            printf(" %08" PRIx32,
                   diagnostics.submit_compute_work_head[index]);
        printf("\nSUBMIT_COMPUTE_WORK_TAIL");
        for (uint32_t index = 0u;
             index < AGXW_COMPUTE_DIAG_WORK_TAIL_WORDS; index++)
            printf(" %08" PRIx32,
                   diagnostics.submit_compute_work_tail[index]);
        printf("\nSUBMIT_COMPUTE_WORK_META");
        for (uint32_t index = 0u;
             index < AGXW_COMPUTE_DIAG_WORK_META_WORDS; index++)
            printf(" %08" PRIx32,
                   diagnostics.submit_compute_work_meta[index]);
        printf("\nSUBMIT_COMPUTE_MICRO_HEAD");
        for (uint32_t index = 0u;
             index < AGXW_COMPUTE_DIAG_MICRO_HEAD_WORDS; index++)
            printf(" %08" PRIx32,
                   diagnostics.submit_compute_micro_head[index]);
        printf("\nSUBMIT_COMPUTE_PIPELINE copy=%" PRId32,
               diagnostics.submit_compute_pipeline_copy_status);
        for (uint32_t index = 0u;
             index < AGXW_COMPUTE_DIAG_PIPELINE_WORDS; index++)
            printf(" %08" PRIx32,
                   diagnostics.submit_compute_pipeline_word[index]);
        printf("\nSUBMIT_COMPUTE_CODE offset=0x%08" PRIx32
               " dva=0x%08" PRIx32 "%08" PRIx32
               " walk=%" PRId32 " pa=0x%08" PRIx32 "%08" PRIx32
               " copy=%" PRId32 " nonzero=%" PRIu32,
               diagnostics.submit_compute_code_offset,
               diagnostics.submit_compute_code_dva_high,
               diagnostics.submit_compute_code_dva_low,
               diagnostics.submit_compute_code_walk_status,
               diagnostics.submit_compute_code_physical_high,
               diagnostics.submit_compute_code_physical_low,
               diagnostics.submit_compute_code_copy_status,
               diagnostics.submit_compute_code_nonzero_words);
        for (uint32_t index = 0u;
             index < AGXW_COMPUTE_DIAG_CODE_WORDS; index++)
            printf(" %08" PRIx32,
                   diagnostics.submit_compute_code_word[index]);
        printf("\n");
        printf("SUBMIT_RENDER gen=%" PRIu32 " vm=%" PRIu32
               " queue=%" PRIu32 " pipes=0x%08" PRIx32
               " events=%" PRIu32 "/%" PRIu32 "/%" PRIu32
               " stamps=%08" PRIx32 "-%08" PRIx32
               "/%08" PRIx32 "-%08" PRIx32
               "/%08" PRIx32 "-%08" PRIx32 "\n",
               diagnostics.render_generation, diagnostics.render_vm_id,
               diagnostics.render_queue_id, diagnostics.render_pipe_mask,
               diagnostics.render_event_slot[0],
               diagnostics.render_event_slot[1],
               diagnostics.render_event_slot[2],
               diagnostics.render_start_stamp[0],
               diagnostics.render_target_stamp[0],
               diagnostics.render_start_stamp[1],
               diagnostics.render_target_stamp[1],
               diagnostics.render_start_stamp[2],
               diagnostics.render_target_stamp[2]);
        printf("SUBMIT_RENDER_PAYLOAD flags=0x%08" PRIx32
               " vdm=0x%08" PRIx32 "%08" PRIx32
               " vertex=%08" PRIx32 "/%08" PRIx32
               "/0x%08" PRIx32 "%08" PRIx32
               " fragment=%08" PRIx32 "/%08" PRIx32
               "/0x%08" PRIx32 "%08" PRIx32
               " bg=%08" PRIx32 "/%08" PRIx32
               " eot=%08" PRIx32 "/%08" PRIx32
               " partial_bg=%08" PRIx32 "/%08" PRIx32
               " partial_eot=%08" PRIx32 "/%08" PRIx32 "\n",
               diagnostics.render_flags,
               diagnostics.render_vdm_base_high,
               diagnostics.render_vdm_base_low,
               diagnostics.render_vertex_helper_binary,
               diagnostics.render_vertex_helper_cfg,
               diagnostics.render_vertex_helper_data_high,
               diagnostics.render_vertex_helper_data_low,
               diagnostics.render_fragment_helper_binary,
               diagnostics.render_fragment_helper_cfg,
               diagnostics.render_fragment_helper_data_high,
               diagnostics.render_fragment_helper_data_low,
               diagnostics.render_bg_usc,
               diagnostics.render_bg_rsrc_spec,
               diagnostics.render_eot_usc,
               diagnostics.render_eot_rsrc_spec,
               diagnostics.render_partial_bg_usc,
               diagnostics.render_partial_bg_rsrc_spec,
               diagnostics.render_partial_eot_usc,
               diagnostics.render_partial_eot_rsrc_spec);
        printf("SUBMIT_RENDER_TARGET size=%" PRIu32 "x%" PRIu32
               " layers=%" PRIu32 " samples=%" PRIu32 "/%" PRIu32
               " isp_zls=0x%08" PRIx32
               " zls=0x%08" PRIx32 "%08" PRIx32
               " depth=0x%08" PRIx32 "%08" PRIx32 "/%" PRIu32
               " stencil=0x%08" PRIx32 "%08" PRIx32 "/%" PRIu32
               " usc=0x%08" PRIx32 "%08" PRIx32
               " tvb=%" PRIu32 " cluster=%" PRIu32
               " tiles=%" PRIu32 " (%" PRIu32 "x%" PRIu32 ")\n",
               diagnostics.render_width_px, diagnostics.render_height_px,
               diagnostics.render_layers, diagnostics.render_samples,
               diagnostics.render_sample_size_b,
               diagnostics.render_isp_zls_pixels,
               diagnostics.render_zls_ctrl_high,
               diagnostics.render_zls_ctrl_low,
               diagnostics.render_depth_base_high,
               diagnostics.render_depth_base_low,
               diagnostics.render_depth_stride,
               diagnostics.render_stencil_base_high,
               diagnostics.render_stencil_base_low,
               diagnostics.render_stencil_stride,
               diagnostics.render_usc_base_high,
               diagnostics.render_usc_base_low,
               diagnostics.render_tvb_block_count,
               diagnostics.render_clustering,
               diagnostics.render_tile_count,
               diagnostics.render_tiles_x,
               diagnostics.render_tiles_y);
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_POINTER_COUNT; index++) {
            printf("SUBMIT_RENDER_PTR role=%s dva=0x%08" PRIx32
                   "%08" PRIx32 " walk=%" PRId32
                   " pa=0x%08" PRIx32 "%08" PRIx32 "\n",
                   render_pointer_name[index],
                   diagnostics.render_pointer_dva_high[index],
                   diagnostics.render_pointer_dva_low[index],
                   diagnostics.render_pointer_walk_status[index],
                   diagnostics.render_pointer_physical_high[index],
                   diagnostics.render_pointer_physical_low[index]);
        }
        printf("SUBMIT_RENDER_VDM copy=%" PRId32,
               diagnostics.render_vdm_copy_status);
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_VDM_WORDS; index++)
            printf(" %08" PRIx32, diagnostics.render_vdm_word[index]);
        printf("\nSUBMIT_RENDER_ZERO");
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_ZERO_ROLE_COUNT; index++)
            printf(" %s=%08" PRIx32, render_zero_name[index],
                   diagnostics.render_zero_first_nonzero[index]);
        printf("\nSUBMIT_RENDER_WORK vertex=0x%08" PRIx32 "%08" PRIx32,
               diagnostics.render_vertex_work_dva_high,
               diagnostics.render_vertex_work_dva_low);
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_WORK_HEAD_WORDS; index++)
            printf(" %08" PRIx32,
                   diagnostics.render_vertex_work_head[index]);
        printf("\nSUBMIT_RENDER_WORK fragment=0x%08" PRIx32 "%08" PRIx32,
               diagnostics.render_fragment_work_dva_high,
               diagnostics.render_fragment_work_dva_low);
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_WORK_HEAD_WORDS; index++)
            printf(" %08" PRIx32,
                   diagnostics.render_fragment_work_head[index]);
        printf("\nSUBMIT_RENDER_MICRO vertex");
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_MICRO_HEAD_WORDS; index++)
            printf(" %08" PRIx32,
                   diagnostics.render_vertex_micro_head[index]);
        printf("\nSUBMIT_RENDER_MICRO fragment");
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_MICRO_HEAD_WORDS; index++)
            printf(" %08" PRIx32,
                   diagnostics.render_fragment_micro_head[index]);
        printf("\n");
        for (uint32_t block = 0u;
             block < AGXW_RENDER_DIAG_BLOCK_COUNT; block++) {
            printf("SUBMIT_RENDER_BLOCK role=%s"
                   " dva=0x%08" PRIx32 "%08" PRIx32
                   " walk=%" PRId32
                   " pa=0x%08" PRIx32 "%08" PRIx32
                   " leaf=0x%08" PRIx32 "%08" PRIx32
                   " copy=%" PRId32 " declared=%" PRIu32,
                   render_block_name[block],
                   diagnostics.render_block_dva_high[block],
                   diagnostics.render_block_dva_low[block],
                   diagnostics.render_block_walk_status[block],
                   diagnostics.render_block_physical_high[block],
                   diagnostics.render_block_physical_low[block],
                   diagnostics.render_block_leaf_high[block],
                   diagnostics.render_block_leaf_low[block],
                   diagnostics.render_block_copy_status[block],
                   diagnostics.render_block_declared_words[block]);
            for (uint32_t index = 0u;
                 index < AGXW_RENDER_DIAG_BLOCK_WORDS; index++)
                printf(" %08" PRIx32,
                       diagnostics.render_block_word[block][index]);
            printf("\n");
        }
        printf("SUBMIT_RENDER_POST generation=%" PRIu32 "\n",
               diagnostics.render_post_generation);
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_POST_ROLE_COUNT; index++) {
            printf("SUBMIT_RENDER_POST_SUMMARY role=%s"
                   " size=0x%08" PRIx32 "%08" PRIx32
                   " nonzero=%" PRIu32 " first=%08" PRIx32
                   " last=%08" PRIx32 " xor=%08" PRIx32
                   " hash=%08" PRIx32 "\n",
                   render_post_name[index],
                   diagnostics.render_post_size_high[index],
                   diagnostics.render_post_size_low[index],
                   diagnostics.render_post_nonzero_words[index],
                   diagnostics.render_post_first_nonzero[index],
                   diagnostics.render_post_last_nonzero[index],
                   diagnostics.render_post_xor[index],
                   diagnostics.render_post_hash[index]);
        }
        if (diagnostics.version >= 29u) {
            printf("SUBMIT_RENDER_FRAGMENT_ATTACHMENT count=%" PRIu32
                   " dva=0x%08" PRIx32 "%08" PRIx32
                   " cache_lines=%" PRIu32 " flags=0x%08" PRIx32
                   " walk=%" PRId32
                   " pa=0x%08" PRIx32 "%08" PRIx32
                   " leaf=0x%08" PRIx32 "%08" PRIx32
                   " copy=%" PRId32,
                   diagnostics.render_fragment_attachment_count,
                   diagnostics.render_fragment_attachment_dva_high,
                   diagnostics.render_fragment_attachment_dva_low,
                   diagnostics.render_fragment_attachment_cache_lines,
                   diagnostics.render_fragment_attachment_flags,
                   diagnostics.render_fragment_attachment_walk_status,
                   diagnostics.render_fragment_attachment_physical_high,
                   diagnostics.render_fragment_attachment_physical_low,
                   diagnostics.render_fragment_attachment_leaf_high,
                   diagnostics.render_fragment_attachment_leaf_low,
                   diagnostics.render_fragment_attachment_copy_status);
            for (uint32_t index = 0u;
                 index < AGXW_RENDER_DIAG_ATTACHMENT_WORDS; index++) {
                printf(" %08" PRIx32,
                       diagnostics.render_fragment_attachment_word[index]);
            }
            printf("\n");
        }
        if (diagnostics.version >= 30u) {
            printf("SUBMIT_RENDER_TOPOLOGY command=%" PRIu32
                   " barrier_mask=0x%08" PRIx32
                   " barrier_index=%" PRIu32 "/%" PRIu32
                   " init_valid=%" PRIu32 " init_predicted=%" PRIu32
                   " init_actual=0x%08" PRIx32 "%08" PRIx32
                   " init_emitted=%" PRIu32
                   " reserved=%" PRIu32 "/%" PRIu32 "/%" PRIu32
                   " materialized=%" PRIu32 "/%" PRIu32 "/%" PRIu32
                   " fence=0x%08" PRIx32 "%08" PRIx32 "\n",
                   diagnostics.render_plan_command_index,
                   diagnostics.render_plan_explicit_barrier_mask,
                   diagnostics.render_plan_explicit_barrier_index[0],
                   diagnostics.render_plan_explicit_barrier_index[1],
                   diagnostics.render_init_prediction_valid,
                   diagnostics.render_init_predicted,
                   diagnostics.render_init_actual_mask_high,
                   diagnostics.render_init_actual_mask_low,
                   diagnostics.render_init_emitted,
                   diagnostics.render_reserved_ring_count[0],
                   diagnostics.render_reserved_ring_count[1],
                   diagnostics.render_reserved_ring_count[2],
                   diagnostics.render_materialized_ring_count[0],
                   diagnostics.render_materialized_ring_count[1],
                   diagnostics.render_materialized_ring_count[2],
                   diagnostics.render_scheduler_fence_high,
                   diagnostics.render_scheduler_fence_low);
            for (uint32_t index = 0u;
                 index < AGXW_RENDER_DIAG_VERTEX_RING_HEAD_COUNT; index++) {
                printf("SUBMIT_RENDER_VERTEX_RING index=%" PRIu32
                       " role=%" PRIu32
                       " dva=0x%08" PRIx32 "%08" PRIx32 "\n",
                       index, diagnostics.render_vertex_ring_role[index],
                       diagnostics.render_vertex_ring_dva_high[index],
                       diagnostics.render_vertex_ring_dva_low[index]);
            }
            for (uint32_t index = 0u;
                 index < AGXW_RENDER_DIAG_BARRIER_KIND_COUNT; index++) {
                printf("SUBMIT_RENDER_BARRIER kind=%s"
                       " owner=%" PRIu32 "/%" PRIu32
                       " source_pipe=%" PRIu32
                       " source_slot=%" PRIu32
                       " source_target=%08" PRIx32
                       " stamp_status=0x%08" PRIx32
                       " driver=%08" PRIx32
                       " firmware=%08" PRIx32
                       " destination_pipe=%" PRIu32
                       " destination_slot=%" PRIu32
                       " destination_start=%08" PRIx32
                       " destination_target=%08" PRIx32
                       " barrier_stamp=%08" PRIx32 "\n",
                       index == 0u ? "vdm" : "cdm",
                       diagnostics.render_barrier_source_owner_queue[index],
                       diagnostics
                           .render_barrier_source_owner_generation[index],
                       diagnostics.render_barrier_source_pipe[index],
                       diagnostics.render_barrier_source_slot[index],
                       diagnostics.render_barrier_source_target_stamp[index],
                       (uint32_t)diagnostics
                           .render_barrier_source_stamp_status[index],
                       diagnostics.render_barrier_source_driver_stamp[index],
                       diagnostics
                           .render_barrier_source_firmware_stamp[index],
                       diagnostics.render_barrier_destination_pipe[index],
                       diagnostics.render_barrier_destination_slot[index],
                       diagnostics
                           .render_barrier_destination_start_stamp[index],
                       diagnostics
                           .render_barrier_destination_target_stamp[index],
                       diagnostics
                           .render_barrier_destination_barrier_stamp[index]);
            }
        }
        if (diagnostics.version >= 31u) {
            printf("TDR_RECOVERY attempts=%" PRIu32
                   " stage=%" PRIu32
                   " status=0x%08" PRIx32
                   " halt_count=0x%08" PRIx32 "%08" PRIx32
                   "->0x%08" PRIx32 "%08" PRIx32
                   " halted_entry=%" PRIu32
                   " polls=%" PRIu32
                   " boundary=0x%08" PRIx32
                   " abandon=0x%08" PRIx32
                   " event_discard=0x%08" PRIx32
                   " queue_prepare=0x%08" PRIx32
                   " ready=%" PRIu32
                   " successes=%" PRIu32
                   " fallback=%" PRIu32 "/%" PRIu32
                   " fallback_status=0x%08" PRIx32
                   " restart_status=0x%08" PRIx32 "\n",
                   diagnostics.tdr_recovery_attempts,
                   diagnostics.tdr_recovery_stage,
                   (uint32_t)diagnostics.tdr_recovery_status,
                   diagnostics.tdr_recovery_halt_count_entry_high,
                   diagnostics.tdr_recovery_halt_count_entry_low,
                   diagnostics.tdr_recovery_halt_count_exit_high,
                   diagnostics.tdr_recovery_halt_count_exit_low,
                   diagnostics.tdr_recovery_halted_at_entry,
                   diagnostics.tdr_recovery_poll_count,
                   (uint32_t)diagnostics.tdr_recovery_boundary_status,
                   (uint32_t)diagnostics.tdr_recovery_abandon_status,
                   (uint32_t)diagnostics.tdr_recovery_event_discard_status,
                   (uint32_t)diagnostics.tdr_recovery_queue_prepare_status,
                   diagnostics.tdr_recovery_ready,
                   diagnostics.tdr_recovery_successes,
                   diagnostics.tdr_recovery_fallback_attempts,
                   diagnostics.tdr_recovery_fallback_successes,
                   (uint32_t)diagnostics.tdr_recovery_fallback_status,
                   (uint32_t)diagnostics.tdr_recovery_restart_status);
        }
        if (diagnostics.version >= 32u) {
            printf("BARRIER_ELISION attempts=%" PRIu32
                   " elided=%" PRIu32
                   " original=0x%08" PRIx32
                   " post=0x%08" PRIx32
                   " reason=%" PRIu32
                   " command=%" PRIu32
                   " kind=%s"
                   " source=%" PRIu32 "/%" PRIu32
                   " pipe=%" PRIu32
                   " slot=%" PRIu32
                   " target=%08" PRIx32
                   " driver=%08" PRIx32
                   " firmware=%08" PRIx32 "\n",
                   diagnostics.barrier_elision_attempt_count,
                   diagnostics.barrier_elision_count,
                   diagnostics.barrier_elision_original_mask,
                   diagnostics.barrier_elision_post_mask,
                   diagnostics.barrier_elision_last_reason,
                   diagnostics.barrier_elision_last_command_index,
                   diagnostics.barrier_elision_last_kind == 0u ?
                       "vdm" : "cdm",
                   diagnostics.barrier_elision_source_queue,
                   diagnostics.barrier_elision_source_generation,
                   diagnostics.barrier_elision_source_pipe,
                   diagnostics.barrier_elision_source_slot,
                   diagnostics.barrier_elision_source_target_stamp,
                   diagnostics.barrier_elision_source_driver_stamp,
                   diagnostics.barrier_elision_source_firmware_stamp);
        }
        if (diagnostics.version >= 33u) {
            printf("BARRIER_ELISION_TERMINAL token=0x%08" PRIx32
                   "%08" PRIx32
                   " scheduler_fence=%" PRIu32 "\n",
                   diagnostics.barrier_elision_source_token_high,
                   diagnostics.barrier_elision_source_token_low,
                   diagnostics.barrier_elision_source_scheduler_fence);
        }
        if (diagnostics.version >= 34u) {
            printf("SUBMIT_RENDER_TDR generation=%" PRIu32
                   " progress=0x%08" PRIx32
                   " fragment_micro=0x%08" PRIx32 "%08" PRIx32
                   " work_copy=%" PRId32
                   " attachment_copy=%" PRId32
                   " count_copy=%" PRId32 " count=%" PRIu32
                   " finalize_copy=%" PRId32 " finalize_has=%" PRIu32
                   "\n",
                   diagnostics.render_tdr_generation,
                   (uint32_t)diagnostics.render_tdr_progress_status,
                   diagnostics.render_tdr_fragment_micro_dva_high,
                   diagnostics.render_tdr_fragment_micro_dva_low,
                   diagnostics.render_tdr_fragment_work_copy_status,
                   diagnostics.render_tdr_fragment_attachment_copy_status,
                   diagnostics.render_tdr_fragment_count_copy_status,
                   diagnostics.render_tdr_fragment_count,
                   diagnostics.render_tdr_fragment_finalize_copy_status,
                   diagnostics
                       .render_tdr_fragment_finalize_has_attachments);
            /* -2 ERR_RANGE, -7 ERR_NOT_RETAINED. retained is how many
             * published submission backings the capture could search, which
             * is what separates "wrong address" from "ledger already gone". */
            printf("SUBMIT_RENDER_TDR_TARGET work_dva=0x%08" PRIx32 "%08" PRIx32
                   " retained=%" PRIu32 "\n",
                   diagnostics.render_tdr_fragment_work_dva_high,
                   diagnostics.render_tdr_fragment_work_dva_low,
                   diagnostics.render_tdr_retained_backing_count);
            printf("SUBMIT_RENDER_TDR_WORK_TAIL offset=0x%03x",
                   AGXW_RENDER_TDR_FRAGMENT_WORK_TAIL_OFFSET);
            for (uint32_t index = 0u;
                 index < AGXW_RENDER_TDR_FRAGMENT_WORK_TAIL_WORDS;
                 index++) {
                printf(" %08" PRIx32,
                       diagnostics.render_tdr_fragment_work_tail[index]);
            }
            printf("\nSUBMIT_RENDER_TDR_ATTACHMENT");
            for (uint32_t index = 0u;
                 index < AGXW_RENDER_TDR_FRAGMENT_ATTACHMENT_WORDS;
                 index++) {
                printf(" %08" PRIx32,
                       diagnostics
                           .render_tdr_fragment_attachment_word[index]);
            }
            printf("\n");
        }
        if (diagnostics.version >= 79u) {
            printf("TDR_FENCE_CENSUS outstanding=%" PRIu32
                   " notifying=%" PRIu32
                   " oldest_slot=%" PRIu32
                   " oldest_fence=%" PRIu32
                   " oldest_queue=%" PRIu32
                   " oldest_token=0x%08" PRIx32 "%08" PRIx32 "\n",
                   diagnostics.tdr_fence_census_outstanding,
                   diagnostics.tdr_fence_census_notify_in_progress,
                   diagnostics.tdr_fence_census_oldest_slot,
                   diagnostics.tdr_fence_census_oldest_fence,
                   diagnostics.tdr_fence_census_oldest_queue,
                   diagnostics.tdr_fence_census_oldest_token_high,
                   diagnostics.tdr_fence_census_oldest_token_low);
        }
        if (diagnostics.version >= 80u) {
            printf("TDR_LEGACY_NOTIFY enqueued=%" PRIu32
                   " refused=%" PRIu32
                   " depth=%" PRIu32
                   " head_fence=%" PRIu32 "\n",
                   diagnostics.legacy_notify_enqueued,
                   diagnostics.legacy_notify_refused,
                   diagnostics.tdr_legacy_notify_depth,
                   diagnostics.tdr_legacy_notify_head_fence);
        }
        if (diagnostics.version >= 81u) {
            printf("TDR_PREEMPT commands=%" PRIu32
                   " last_fence=%" PRIu32
                   " refused=%" PRIu32
                   " depth=%" PRIu32
                   " head_fence=%" PRIu32
                   " query_engine=%" PRIu32
                   " responsive=%" PRIu32 "\n",
                   diagnostics.preempt_command_count,
                   diagnostics.preempt_last_fence,
                   diagnostics.preempt_enqueue_refused,
                   diagnostics.tdr_preempt_depth,
                   diagnostics.tdr_preempt_head_fence,
                   diagnostics.query_engine_status_count,
                   diagnostics.query_engine_status_last_responsive);
        }
        if (diagnostics.version >= 82u) {
            printf("TDR_FAULT_REPORTS count=%" PRIu32
                   " first_fence=%" PRIu32
                   " first_reason=%" PRIu32 "\n",
                   diagnostics.completion_fault_reports,
                   diagnostics.completion_first_fault_fence,
                   diagnostics.completion_first_fault_reason);
        }
        if (diagnostics.version >= 85u) {
            printf("SUBMIT_POLICY resubmissions=%" PRIu32
                   " write_set_skipped=%" PRIu32
                   " write_set_flags=0x%08" PRIx32
                   " gate_faults=%" PRIu32 "\n",
                   diagnostics.resubmission_completed_count,
                   diagnostics.write_set_fault_count,
                   diagnostics.write_set_fault_last_flags,
                   diagnostics.gate_fault_count);
        }
        if (diagnostics.version >= 98u) {
            printf("PREEMPT_IMMEDIATE attempts=%" PRIu32
                   " can_ack=%" PRIu32
                   " irql=%" PRIu32
                   " accepted=%" PRIu32
                   " publishing=%" PRIu32
                   " legacy_depth=%" PRIu32
                   " drain_busy=%" PRIu32
                   " sync=%" PRIu32 "/0x%08" PRIx32
                   " callback=%" PRIu32
                   " notified=%" PRIu32
                   " pop_fail=%" PRIu32 "\n",
                   diagnostics.preempt_immediate_attempts,
                   diagnostics.preempt_immediate_can_acknowledge,
                   diagnostics.preempt_immediate_irql,
                   diagnostics.preempt_immediate_accepted,
                   diagnostics.preempt_immediate_publishing,
                   diagnostics.preempt_immediate_legacy_depth,
                   diagnostics.preempt_immediate_drain_busy,
                   diagnostics.preempt_immediate_sync_attempts,
                   diagnostics.preempt_immediate_sync_status,
                   diagnostics.preempt_immediate_callback_result,
                   diagnostics.preempt_immediate_notified,
                   diagnostics.preempt_immediate_pop_failures);
            printf("PREEMPT_DEFERRED attempts=%" PRIu32
                   " can_ack=%" PRIu32
                   " status=0x%08" PRIx32
                   " successes=%" PRIu32 "\n",
                   diagnostics.preempt_deferred_attempts,
                   diagnostics.preempt_deferred_can_acknowledge,
                   diagnostics.preempt_deferred_sync_status,
                   diagnostics.preempt_deferred_successes);
        }
        if (diagnostics.version >= 99u) {
            printf("COMPLETION_POST_NOTIFY marked=%" PRIu32
                   " resumes=%" PRIu32
                   " retire_failures=%" PRIu32
                   " retire_status=0x%08" PRIx32 "\n",
                   diagnostics.completion_post_notify_marked,
                   diagnostics.completion_post_notify_resume_attempts,
                   diagnostics.completion_post_notify_retire_failures,
                   diagnostics.completion_post_notify_retire_status);
        }
        if (diagnostics.version >= 121u) {
            printf("PREEMPT_TAIL attempts=%" PRIu32
                   " events=%" PRIu32
                   " published=%" PRIu32
                   " pending=%" PRIu32
                   " dpc=%" PRIu32
                   " before_dpc=%" PRIu32
                   " order_fail=%" PRIu32
                   " transaction=%" PRIu32
                   " closed=%" PRIu32
                   " detached=%" PRIu32
                   " admission_refs=%" PRIu32 "\n",
                   diagnostics.preempt_completion_tail_attempts,
                   diagnostics.preempt_completion_tail_publish_events,
                   diagnostics.preempt_completion_tail_published_count,
                   diagnostics.preempt_completion_tail_pending_after_publish,
                   diagnostics.preempt_completion_tail_dpc_requests,
                   diagnostics.preempt_completion_tail_publish_before_dpc,
                   diagnostics.preempt_completion_tail_order_failures,
                   diagnostics.preempt_completion_tail_reserved & 0x3u,
                   (diagnostics.preempt_completion_tail_reserved >> 2) & 1u,
                   (diagnostics.preempt_completion_tail_reserved >> 3) & 1u,
                   diagnostics.preempt_completion_tail_reserved >> 16);
            printf("SCHEDULER_WORKER dispatches=%" PRIu32
                   " legacy=%" PRIu32 "/%" PRIu32
                   " preempt=%" PRIu32 "/%" PRIu32
                   " dpc=%" PRIu32
                   " before_dpc=%" PRIu32
                   " order_fail=%" PRIu32 "\n",
                   diagnostics.scheduler_worker_dispatches,
                   diagnostics.scheduler_worker_legacy_published,
                   diagnostics.scheduler_worker_legacy_pending,
                   diagnostics.scheduler_worker_preempt_published,
                   diagnostics.scheduler_worker_preempt_pending,
                   diagnostics.scheduler_worker_dpc_requests,
                   diagnostics.scheduler_worker_published_before_dpc,
                   diagnostics.scheduler_worker_order_failures);
        }
        if (diagnostics.version >= 35u) {
            printf("PNP_RESTART stop=%" PRIu32 "/%" PRIu32
                   " restart=%" PRIu32 "/%" PRIu32
                   " restart_status=0x%08" PRIx32
                   " stage=%" PRIu32
                   " status=0x%08" PRIx32
                   " owner_mask=0x%08" PRIx32
                   " owner_polls=%" PRIu32 "\n",
                   diagnostics.pnp_stop_successes,
                   diagnostics.pnp_stop_attempts,
                   diagnostics.pnp_restart_successes,
                   diagnostics.pnp_restart_attempts,
                   (uint32_t)diagnostics.pnp_restart_status,
                   diagnostics.lifecycle_restart_stage,
                   (uint32_t)diagnostics.lifecycle_restart_status,
                   diagnostics.lifecycle_owner_mask,
                   diagnostics.lifecycle_owner_polls);
        }
        printf("SUBMIT_DDI entries=%" PRIu32 " stage=%" PRIu32
               " status=0x%08" PRIx32 " flags=0x%08" PRIx32
               " node=%" PRIu32 " engine=%" PRIu32
               " dma=%" PRIu32 " umd_private=%" PRIu32
               " private=%" PRIu32 " va=0x%08" PRIx32 "%08" PRIx32
               " context=0x%08" PRIx32 "%08" PRIx32 "\n",
               diagnostics.submit_ddi_entry_count,
               diagnostics.submit_ddi_stage,
               (uint32_t)diagnostics.submit_ddi_status,
               diagnostics.submit_ddi_flags,
               diagnostics.submit_ddi_node,
               diagnostics.submit_ddi_engine,
               diagnostics.submit_ddi_dma_size,
               diagnostics.submit_ddi_umd_private_size,
               diagnostics.submit_ddi_private_size,
               diagnostics.submit_ddi_va_high,
               diagnostics.submit_ddi_va_low,
               diagnostics.submit_ddi_context_high,
               diagnostics.submit_ddi_context_low);
        printf("SUBMIT_DDI_FAIL failures=%" PRIu32
               " first_stage=%" PRIu32 " first_status=0x%08" PRIx32
               " first_entry=%" PRIu32 " pid=%" PRIu32
               " context=0x%08" PRIx32 "%08" PRIx32
               " fence=%" PRIu32 ":%" PRIu32 " vm=%" PRIu32
               " owner_pid=%" PRIu32
               " plan_va=0x%08" PRIx32 "%08" PRIx32
               " last_success_entry=%" PRIu32 "\n",
               diagnostics.submit_ddi_failure_count,
               diagnostics.submit_ddi_first_failure_stage,
               (uint32_t)diagnostics.submit_ddi_first_failure_status,
               diagnostics.submit_ddi_first_failure_entry,
               diagnostics.submit_ddi_first_failure_pid,
               diagnostics.submit_ddi_first_failure_context_high,
               diagnostics.submit_ddi_first_failure_context_low,
               diagnostics.submit_ddi_first_failure_fence_high,
               diagnostics.submit_ddi_first_failure_fence_low,
               diagnostics.submit_ddi_first_failure_vm,
               diagnostics.submit_ddi_first_failure_owner_pid,
               diagnostics.submit_ddi_first_failure_plan_va_high,
               diagnostics.submit_ddi_first_failure_plan_va_low,
               diagnostics.submit_ddi_last_success_entry);
        printf("BLT_FLIP queued=%" PRIu32 " no_slot=%" PRIu32
               " refused=%" PRIu32 "\n",
               diagnostics.display_blt_flip_queued,
               diagnostics.display_blt_flip_no_slot,
               diagnostics.display_blt_flip_refused);
        printf("DISPLAY_RESYNC queued=%" PRIu32 " bail=%" PRIu32
               " (1=not_fallback 3=no_alloc 4=no_addr)\n",
               diagnostics.display_resync_flip_queued,
               diagnostics.display_resync_bail_reason);
        printf("VIDPN_VISIBILITY on=%" PRIu32 " off=%" PRIu32
               " last=%" PRIu32 " source=%" PRIu32 "\n",
               diagnostics.vidpn_visibility_on_count,
               diagnostics.vidpn_visibility_off_count,
               diagnostics.vidpn_visibility_last,
               diagnostics.vidpn_visibility_last_source);
        printf("MPO checks=%" PRIu32 " supported=%" PRIu32
               " last_reject=%" PRIu32 " setaddr=%" PRIu32
               " (1=plane_count 2=post_comp 3=source/layer)\n",
               diagnostics.mpo_check_count,
               diagnostics.mpo_check_supported_count,
               diagnostics.mpo_check_last_reject,
               diagnostics.mpo_set_address_count);
        printf("FIRMWARE_DOWN count=%" PRIu32 " first_site=AppleAgxWddm*.c:%"
               PRIu32 " mailbox_poisoned=%" PRIu32 " mailbox_overflow=%"
               PRIu32 "\n",
               diagnostics.firmware_down_count,
               diagnostics.firmware_down_first_site,
               diagnostics.mailbox_poisoned,
               diagnostics.mailbox_overflow);
        printf("DRAIN_NOT_READY deferred=%" PRIu32 " streak=%" PRIu32
               " mailbox_drain_fail_status=0x%08" PRIx32 "\n",
               diagnostics.completion_drain_not_ready_count,
               diagnostics.completion_drain_not_ready_streak,
               (uint32_t)diagnostics.mailbox_drain_fail_status);
        printf("MAILBOX_FLOW app_high_water=%" PRIu32
               " drains=%" PRIu32 "/%" PRIu32 "/%" PRIu32 "/%" PRIu32
               " worker_wake=%" PRIu32 " retry_park=%" PRIu32
               " retry_arm_fail=%" PRIu32 "\n",
               diagnostics.mailbox_application_ring_high_water,
               diagnostics.mailbox_application_drain_count,
               diagnostics.mailbox_application_drain_success_count,
               diagnostics.mailbox_application_drain_retry_count,
               diagnostics.mailbox_application_drain_failure_count,
               diagnostics.mailbox_worker_rerun_request_count,
               diagnostics.mailbox_worker_retry_park_count,
               diagnostics.mailbox_worker_retry_arm_failure_count);
        if (diagnostics.version >= 120u) {
            printf("SUBMIT_READSET_REUSE samples=%" PRIu64
                   " primed=%" PRIu64
                   " logical=%" PRIu64 "/%" PRIu64
                   " repeated=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                   " direct=%" PRIu64 " shadow=%" PRIu64
                   " max_streak=%" PRIu64 "\n",
                   diagnostics.submit_read_set_reuse_samples,
                   diagnostics.submit_read_set_reuse_primed,
                   diagnostics.submit_read_set_logical_matches,
                   diagnostics.submit_read_set_logical_changes,
                   diagnostics.submit_read_set_repeated_ranges,
                   diagnostics.submit_read_set_repeated_pages,
                   diagnostics.submit_read_set_repeated_bytes,
                   diagnostics.submit_read_set_repeated_direct_pages,
                   diagnostics.submit_read_set_repeated_shadow_pages,
                   diagnostics.submit_read_set_max_logical_streak);
            printf("SUBMIT_BACKING_REUSE logical_matches=%" PRIu64
                   " backing=%" PRIu64 "/%" PRIu64
                   " stable_pages=%" PRIu64
                   " direct=%" PRIu64 " shadow=%" PRIu64 "\n",
                   diagnostics.submit_read_set_logical_matches,
                   diagnostics.submit_read_set_backing_matches,
                   diagnostics.submit_read_set_backing_changes,
                   diagnostics.submit_read_set_stable_backing_pages,
                   diagnostics.submit_read_set_stable_backing_direct_pages,
                   diagnostics.submit_read_set_stable_backing_shadow_pages);
        }
        if (diagnostics.version >= 122u) {
#define AGXW_PHASE_CALLS(Phase) \
            diagnostics.submit_perf_phase_calls[(Phase)]
#define AGXW_PHASE_TICKS(Phase) \
            diagnostics.submit_perf_phase_ticks[(Phase)]
            printf("SUBMIT_PHASE_A setup=%" PRIu64 "/%" PRIu64
                   " lock_wait=%" PRIu64 "/%" PRIu64
                   " preflight_plan=%" PRIu64 "/%" PRIu64
                   " backing_retention=%" PRIu64 "/%" PRIu64
                   " shadow_gate=%" PRIu64 "/%" PRIu64
                   " (calls/ticks)\n",
                   AGXW_PHASE_CALLS(AGXW_SUBMIT_PERF_PHASE_SETUP),
                   AGXW_PHASE_TICKS(AGXW_SUBMIT_PERF_PHASE_SETUP),
                   AGXW_PHASE_CALLS(
                       AGXW_SUBMIT_PERF_PHASE_DEVICE_LOCK_WAIT),
                   AGXW_PHASE_TICKS(
                       AGXW_SUBMIT_PERF_PHASE_DEVICE_LOCK_WAIT),
                   AGXW_PHASE_CALLS(
                       AGXW_SUBMIT_PERF_PHASE_PREFLIGHT_PLAN),
                   AGXW_PHASE_TICKS(
                       AGXW_SUBMIT_PERF_PHASE_PREFLIGHT_PLAN),
                   AGXW_PHASE_CALLS(
                       AGXW_SUBMIT_PERF_PHASE_BACKING_RETENTION),
                   AGXW_PHASE_TICKS(
                       AGXW_SUBMIT_PERF_PHASE_BACKING_RETENTION),
                   AGXW_PHASE_CALLS(
                       AGXW_SUBMIT_PERF_PHASE_SHADOW_GATE_WAIT),
                   AGXW_PHASE_TICKS(
                       AGXW_SUBMIT_PERF_PHASE_SHADOW_GATE_WAIT));
            printf("SUBMIT_PHASE_B lock_reacquire=%" PRIu64 "/%" PRIu64
                   " final_sync=%" PRIu64 "/%" PRIu64
                   " materialize=%" PRIu64 "/%" PRIu64
                   " publication=%" PRIu64 "/%" PRIu64
                   " cleanup=%" PRIu64 "/%" PRIu64
                   " (calls/ticks)\n",
                   AGXW_PHASE_CALLS(
                       AGXW_SUBMIT_PERF_PHASE_DEVICE_LOCK_REACQUIRE_WAIT),
                   AGXW_PHASE_TICKS(
                       AGXW_SUBMIT_PERF_PHASE_DEVICE_LOCK_REACQUIRE_WAIT),
                   AGXW_PHASE_CALLS(AGXW_SUBMIT_PERF_PHASE_FINAL_SYNC),
                   AGXW_PHASE_TICKS(AGXW_SUBMIT_PERF_PHASE_FINAL_SYNC),
                   AGXW_PHASE_CALLS(
                       AGXW_SUBMIT_PERF_PHASE_MATERIALIZATION),
                   AGXW_PHASE_TICKS(
                       AGXW_SUBMIT_PERF_PHASE_MATERIALIZATION),
                   AGXW_PHASE_CALLS(AGXW_SUBMIT_PERF_PHASE_PUBLICATION),
                   AGXW_PHASE_TICKS(AGXW_SUBMIT_PERF_PHASE_PUBLICATION),
                   AGXW_PHASE_CALLS(AGXW_SUBMIT_PERF_PHASE_CLEANUP),
                   AGXW_PHASE_TICKS(AGXW_SUBMIT_PERF_PHASE_CLEANUP));
#undef AGXW_PHASE_TICKS
#undef AGXW_PHASE_CALLS
            printf("DEVICE_LOCK_PERF submit_hold=%" PRIu64 "/%" PRIu64
                   " completion_wait=%" PRIu64 "/%" PRIu64
                   " completion_hold=%" PRIu64 "/%" PRIu64
                   " (segments-or-calls/ticks)\n",
                   diagnostics.submit_perf_device_lock_hold_segments,
                   diagnostics.submit_perf_device_lock_hold_ticks,
                   diagnostics.completion_perf_device_lock_wait_calls,
                   diagnostics.completion_perf_device_lock_wait_ticks,
                   diagnostics.completion_perf_device_lock_hold_calls,
                   diagnostics.completion_perf_device_lock_hold_ticks);
            printf("READ_RETENTION_RELEASE calls=%" PRIu64
                   " refs=%" PRIu64 " slots=%" PRIu64
                   " ticks=%" PRIu64 "\n",
                   diagnostics.read_retention_release_calls,
                   diagnostics.read_retention_release_refs,
                   diagnostics.read_retention_release_slots,
                   diagnostics.read_retention_release_ticks);
        }
        if (diagnostics.version >= 123u) {
            printf("MATERIALIZE_CORE core=%" PRIu64 "/%" PRIu64
                   " capture=%" PRIu64 "/%" PRIu64
                   " (calls/ticks)\n",
                   diagnostics.materialize_core_calls,
                   diagnostics.materialize_core_ticks,
                   diagnostics.materialize_capture_calls,
                   diagnostics.materialize_capture_ticks);
            printf("MATERIALIZE_SPLIT validate=%" PRIu64
                   " dry_run=%" PRIu64
                   " global_clear=%" PRIu64
                   " vm_clear=%" PRIu64
                   " write_run=%" PRIu64
                   " global_bytes=%" PRIu64
                   " vm_bytes=%" PRIu64 "\n",
                   diagnostics.materialize_validate_ticks,
                   diagnostics.materialize_dry_run_ticks,
                   diagnostics.materialize_global_clear_ticks,
                   diagnostics.materialize_vm_clear_ticks,
                   diagnostics.materialize_write_run_ticks,
                   diagnostics.materialize_global_clear_bytes,
                   diagnostics.materialize_vm_clear_bytes);
        }
        if (diagnostics.version >= 124u) {
            printf("VM_PUBLICATION shared=%" PRIu64 "/%" PRIu64
                   "/%" PRIu64
                   " private=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                   "/%" PRIu64 "/%" PRIu64 "/%" PRIu64
                   " (calls/bytes/pages; calls/ticks/bytes/pages/runs/fallback)\n",
                   diagnostics.vm_shared_publish_calls,
                   diagnostics.vm_shared_publish_bytes,
                   diagnostics.vm_shared_publish_pages,
                   diagnostics.vm_private_clean_calls,
                   diagnostics.vm_private_clean_ticks,
                   diagnostics.vm_private_clean_bytes,
                   diagnostics.vm_private_clean_pages,
                   diagnostics.vm_private_clean_runs,
                   diagnostics.vm_private_clean_fallback_pages);
        }
        if (diagnostics.version >= 125u) {
#define AGXW_BACKING_STAGE(Stage) \
            diagnostics.submit_backing_stage_calls[(Stage)], \
            diagnostics.submit_backing_stage_ticks[(Stage)]
            printf("SUBMIT_BACKING_SPLIT_A allocation=%" PRIu64 "/%" PRIu64
                   " capacity=%" PRIu64 "/%" PRIu64
                   " global_reserve=%" PRIu64 "/%" PRIu64
                   " vm_reserve=%" PRIu64 "/%" PRIu64
                   " tpc=%" PRIu64 "/%" PRIu64
                   " provision=%" PRIu64 "/%" PRIu64
                   " (calls/ticks)\n",
                   AGXW_BACKING_STAGE(
                       AGXW_SUBMIT_BACKING_PERF_ALLOCATION),
                   AGXW_BACKING_STAGE(
                       AGXW_SUBMIT_BACKING_PERF_CAPACITY),
                   AGXW_BACKING_STAGE(
                       AGXW_SUBMIT_BACKING_PERF_GLOBAL_RESERVE),
                   AGXW_BACKING_STAGE(
                       AGXW_SUBMIT_BACKING_PERF_VM_RESERVE),
                   AGXW_BACKING_STAGE(
                       AGXW_SUBMIT_BACKING_PERF_TPC),
                   AGXW_BACKING_STAGE(
                       AGXW_SUBMIT_BACKING_PERF_PROVISION));
            printf("SUBMIT_BACKING_SPLIT_B binding=%" PRIu64 "/%" PRIu64
                   " read_retention=%" PRIu64 "/%" PRIu64
                   " write_retention=%" PRIu64 "/%" PRIu64
                   " validation=%" PRIu64 "/%" PRIu64
                   " rebuild=%" PRIu64 "/%" PRIu64
                   " (calls/ticks)\n",
                   AGXW_BACKING_STAGE(
                       AGXW_SUBMIT_BACKING_PERF_BINDING_BUILD),
                   AGXW_BACKING_STAGE(
                       AGXW_SUBMIT_BACKING_PERF_READ_RETENTION),
                   AGXW_BACKING_STAGE(
                       AGXW_SUBMIT_BACKING_PERF_WRITE_RETENTION),
                   AGXW_BACKING_STAGE(
                       AGXW_SUBMIT_BACKING_PERF_VALIDATION),
                   AGXW_BACKING_STAGE(
                       AGXW_SUBMIT_BACKING_PERF_REBUILD));
#undef AGXW_BACKING_STAGE
            printf("HEAP_RESERVE calls=%" PRIu64
                   " node_scans=%" PRIu64
                   " gap_scans=%" PRIu64
                   " free_slot_scans=%" PRIu64 "\n",
                   diagnostics.heap_reserve_calls,
                   diagnostics.heap_reserve_node_scans,
                   diagnostics.heap_reserve_gap_scans,
                   diagnostics.heap_reserve_free_slot_scans);
            printf("HEAP_FIRMWARE_FLUSH calls=%" PRIu64
                   " completions=%" PRIu64
                   " ticks=%" PRIu64
                   " polls=%" PRIu64
                   " objects=%" PRIu64
                   " bytes=%" PRIu64 "\n",
                   diagnostics.heap_firmware_flush_calls,
                   diagnostics.heap_firmware_flush_completions,
                   diagnostics.heap_firmware_flush_ticks,
                   diagnostics.heap_firmware_flush_polls,
                   diagnostics.heap_firmware_flush_objects,
                   diagnostics.heap_firmware_flush_bytes);
            printf("FINAL_SYNC_DIRECT candidate=%" PRIu64
                   " unique=%" PRIu64
                   " duplicate=%" PRIu64
                   " overflow=%" PRIu64 "\n",
                   diagnostics.final_sync_direct_candidate_pages,
                   diagnostics.final_sync_direct_unique_pages,
                   diagnostics.final_sync_direct_duplicate_pages,
                   diagnostics.final_sync_direct_overflow_pages);
#define AGXW_FINAL_SOURCE(Source) \
            diagnostics.final_sync_source_calls[(Source)], \
            diagnostics.final_sync_source_ticks[(Source)]
            printf("FINAL_SYNC_SOURCE declared=%" PRIu64 "/%" PRIu64
                   " plan=%" PRIu64 "/%" PRIu64
                   " compute_exec=%" PRIu64 "/%" PRIu64
                   " render_exec=%" PRIu64 "/%" PRIu64
                   " direct_publish=%" PRIu64 "/%" PRIu64
                   " (calls/ticks)\n",
                   AGXW_FINAL_SOURCE(AGXW_FINAL_SYNC_PERF_DECLARED),
                   AGXW_FINAL_SOURCE(AGXW_FINAL_SYNC_PERF_PLAN),
                   AGXW_FINAL_SOURCE(
                       AGXW_FINAL_SYNC_PERF_COMPUTE_EXECUTABLES),
                   AGXW_FINAL_SOURCE(
                       AGXW_FINAL_SYNC_PERF_RENDER_EXECUTABLES),
                   AGXW_FINAL_SOURCE(
                       AGXW_FINAL_SYNC_PERF_DIRECT_PUBLISH));
#undef AGXW_FINAL_SOURCE
        }
        if (diagnostics.version >= 126u) {
            printf("READ_RETENTION_CACHE lookup=%" PRIu64
                   " hit=%" PRIu64
                   " miss=%" PRIu64
                   " build=%" PRIu64
                   " publish=%" PRIu64
                   " build_fail=%" PRIu64
                   " fallback=%" PRIu64
                   " acquire_fail=%" PRIu64
                   " saved_ranges=%" PRIu64
                   " saved_pages=%" PRIu64
                   " saved_allocations=%" PRIu64
                   " invalidations=%" PRIu64
                   " validation_retry=%" PRIu64 "\n",
                   diagnostics.read_retention_cache_lookups,
                   diagnostics.read_retention_cache_hits,
                   diagnostics.read_retention_cache_misses,
                   diagnostics.read_retention_cache_builds,
                   diagnostics.read_retention_cache_publishes,
                   diagnostics.read_retention_cache_build_failures,
                   diagnostics.read_retention_cache_legacy_fallbacks,
                   diagnostics.read_retention_cache_acquire_failures,
                   diagnostics.read_retention_cache_hit_ranges,
                   diagnostics.read_retention_cache_hit_pages,
                   diagnostics.read_retention_cache_hit_allocations,
                   diagnostics.read_retention_cache_invalidations,
                   diagnostics.read_retention_cache_validation_retries);
        }
        if (diagnostics.version >= 128u) {
            printf("AUX_RX calls=%" PRIu64 " empty=%" PRIu64
                   " messages=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                   " failure=%" PRId32 "/%" PRIu32 "/%" PRIu32
                   " rptr=%" PRIu32 " wptr=%" PRIu32
                   " (fwlog/ktrace/stats)\n",
                   diagnostics.auxiliary_rx_drain_calls,
                   diagnostics.auxiliary_rx_empty_calls,
                   diagnostics.auxiliary_rx_fwlog_messages,
                   diagnostics.auxiliary_rx_ktrace_messages,
                   diagnostics.auxiliary_rx_stats_messages,
                   diagnostics.auxiliary_rx_last_failure_status,
                   diagnostics.auxiliary_rx_last_failure_channel,
                   diagnostics.auxiliary_rx_last_failure_subchannel,
                   diagnostics.auxiliary_rx_last_failure_rptr,
                   diagnostics.auxiliary_rx_last_failure_wptr);
        }
        if (diagnostics.version >= 129u) {
            uint64_t notify_ticks = 0u;
            uint64_t dpc_ticks = 0u;
            uint64_t retire_ticks = 0u;
            uint64_t reset_after_command_ticks = 0u;
            uint64_t reset_after_retire_ticks = 0u;
            uint64_t reset_after_gpu_ticks = 0u;

            if (diagnostics.preempt_timing_command_qpc != 0u &&
                diagnostics.preempt_timing_notify_qpc >=
                diagnostics.preempt_timing_command_qpc) {
                notify_ticks = diagnostics.preempt_timing_notify_qpc -
                               diagnostics.preempt_timing_command_qpc;
            }
            if (diagnostics.preempt_timing_command_qpc != 0u &&
                diagnostics.preempt_timing_dpc_ack_qpc >=
                diagnostics.preempt_timing_command_qpc) {
                dpc_ticks = diagnostics.preempt_timing_dpc_ack_qpc -
                            diagnostics.preempt_timing_command_qpc;
            }
            if (diagnostics.preempt_timing_command_qpc != 0u &&
                diagnostics.preempt_timing_retire_qpc >=
                diagnostics.preempt_timing_command_qpc) {
                retire_ticks = diagnostics.preempt_timing_retire_qpc -
                               diagnostics.preempt_timing_command_qpc;
            }
            if (diagnostics.preempt_timing_command_qpc != 0u &&
                diagnostics.tdr_reset_entry_qpc >=
                diagnostics.preempt_timing_command_qpc) {
                reset_after_command_ticks = diagnostics.tdr_reset_entry_qpc -
                    diagnostics.preempt_timing_command_qpc;
            }
            if (diagnostics.preempt_timing_retire_qpc != 0u &&
                diagnostics.tdr_reset_entry_qpc >=
                diagnostics.preempt_timing_retire_qpc) {
                reset_after_retire_ticks = diagnostics.tdr_reset_entry_qpc -
                    diagnostics.preempt_timing_retire_qpc;
            }
            if (diagnostics.last_gpu_completion_qpc != 0u &&
                diagnostics.tdr_reset_entry_qpc >=
                diagnostics.last_gpu_completion_qpc) {
                reset_after_gpu_ticks = diagnostics.tdr_reset_entry_qpc -
                    diagnostics.last_gpu_completion_qpc;
            }
            printf("PREEMPT_TIMING fence=%" PRIu32
                   " epoch=%" PRIu32
                   " qpc=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                   "/%" PRIu64
                   " latency=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                   " max=%" PRIu64 "/%" PRIu64 " ticks\n",
                   diagnostics.preempt_timing_last_fence,
                   diagnostics.preempt_timing_last_epoch,
                   diagnostics.preempt_timing_command_qpc,
                   diagnostics.preempt_timing_notify_qpc,
                   diagnostics.preempt_timing_dpc_ack_qpc,
                   diagnostics.preempt_timing_retire_qpc,
                   notify_ticks, dpc_ticks, retire_ticks,
                   diagnostics.preempt_timing_max_notify_ticks,
                   diagnostics.preempt_timing_max_retire_ticks);
            printf("TDR_TIMING reset_qpc=%" PRIu64
                   " last_gpu_qpc=%" PRIu64
                   " after_command=%" PRIu64
                   " after_retire=%" PRIu64
                   " after_gpu=%" PRIu64 " ticks\n",
                   diagnostics.tdr_reset_entry_qpc,
                   diagnostics.last_gpu_completion_qpc,
                   reset_after_command_ticks,
                   reset_after_retire_ticks,
                   reset_after_gpu_ticks);
        }
        if (diagnostics.version >= 130u) {
            printf("DIRECT_BINDING publish=%" PRIu64
                   " remove=%" PRIu64
                   " growth=%" PRIu64
                   " publish_fail=%" PRIu64
                   " lookup=%" PRIu64
                   " wb=%" PRIu64
                   " wc=%" PRIu64
                   " missing=%" PRIu64
                   " stale=%" PRIu64
                   " conflict=%" PRIu64
                   " wc_publish=%" PRIu64
                   " wc_ordered=%" PRIu64
                   " physical_dedup=%" PRIu64 "\n",
                   diagnostics.direct_binding_registry_publish_pages,
                   diagnostics.direct_binding_registry_remove_pages,
                   diagnostics.direct_binding_registry_growths,
                   diagnostics.direct_binding_registry_publish_failures,
                   diagnostics.direct_binding_lookup_pages,
                   diagnostics.direct_binding_lookup_writeback,
                   diagnostics.direct_binding_lookup_write_combined,
                   diagnostics.direct_binding_lookup_missing,
                   diagnostics.direct_binding_lookup_stale,
                   diagnostics.direct_binding_lookup_conflicts,
                   diagnostics.direct_binding_wc_publication_calls,
                   diagnostics.direct_binding_wc_ordered_pages,
                   diagnostics.direct_binding_physical_dedup_pages);
        }
        if (diagnostics.version >= 131u) {
            printf("FINAL_SYNC_SHADOW candidate=%" PRIu64
                   " unique=%" PRIu64
                   " same_sync_skips=%" PRIu64
                   " skip_bytes=%" PRIu64
                   " epochs=%" PRIu64 "\n",
                   diagnostics.allocation_shadow_copy_in_candidate_pages,
                   diagnostics.allocation_shadow_copy_in_unique_pages,
                   diagnostics.allocation_shadow_copy_in_same_sync_skips,
                   diagnostics.allocation_shadow_copy_in_same_sync_skip_bytes,
                   diagnostics.allocation_shadow_copy_epochs);
        }
        if (diagnostics.version >= 132u) {
            printf("SUBMIT_RESOLUTION uat=%" PRIu64 "/%" PRIu64
                   " epoch_stale=%" PRIu64
                   " ownership=%" PRIu64 "/%" PRIu64
                   "/%" PRIu64 "/%" PRIu64
                   " bypass=%" PRIu64
                   " epoch_restart=%" PRIu64
                   " (hit/miss[/stale/overflow])\n",
                   diagnostics.submit_uat_walk_cache_hits,
                   diagnostics.submit_uat_walk_cache_misses,
                   diagnostics.submit_resolution_cache_epoch_stale,
                   diagnostics.submit_ownership_cache_hits,
                   diagnostics.submit_ownership_cache_misses,
                   diagnostics.submit_ownership_cache_stale,
                   diagnostics.submit_ownership_cache_overflows,
                   diagnostics.submit_resolution_cache_bypass_pages,
                   diagnostics.submit_resolution_cache_epoch_restarts);
        }
        if (diagnostics.version >= 133u) {
            printf("WC_PUBLICATION local=%" PRIu64
                   " broadcast=%" PRIu64 "\n",
                   diagnostics.direct_binding_wc_local_publications,
                   diagnostics.direct_binding_wc_broadcast_publications);
        }
        if (diagnostics.version >= 134u) {
            printf("SUBMIT_VA_CACHE translation=%" PRIu64 "/%" PRIu64
                   "/%" PRIu64 " publish=%" PRIu64
                   " exact_walk=%" PRIu64
                   " probes=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                   " exhaust=%" PRIu64 "/%" PRIu64
                   " load_reject=%" PRIu64
                   " cached_unmapped=%" PRIu64
                   " class=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                   " publish=%" PRIu64 " slot_validate=%" PRIu64
                   " exact_classify=%" PRIu64
                   " occupancy=%" PRIu64
                   " epoch=%" PRIu64 "/%" PRIu64
                   " lock_restart=%" PRIu64 "\n",
                   diagnostics.submit_va_cache_hits,
                   diagnostics.submit_va_cache_misses,
                   diagnostics.submit_va_cache_bypasses,
                   diagnostics.submit_va_cache_publishes,
                   diagnostics.submit_va_cache_exact_walks,
                   diagnostics.submit_va_cache_lookup_probes,
                   diagnostics.submit_va_cache_publish_probes,
                   diagnostics.submit_va_cache_max_probe,
                   diagnostics.submit_va_cache_lookup_probe_exhaustions,
                   diagnostics.submit_va_cache_publish_probe_exhaustions,
                   diagnostics.submit_va_cache_load_rejects,
                   diagnostics.submit_va_cache_cached_unmapped_hits,
                   diagnostics.submit_va_cache_direct_class_hits,
                   diagnostics.submit_va_cache_direct_class_misses,
                   diagnostics.submit_va_cache_direct_class_bypasses,
                   diagnostics.submit_va_cache_direct_class_publishes,
                   diagnostics.submit_va_cache_direct_class_slot_validations,
                   diagnostics.submit_va_cache_exact_classifies,
                   diagnostics.submit_va_cache_occupancy_high_water,
                   diagnostics.submit_va_cache_epoch_starts,
                   diagnostics.submit_va_cache_epoch_ends,
                   diagnostics.submit_va_cache_lock_restarts);
        }
        if (diagnostics.version >= 135u) {
            printf("WC_BINDING_CERTIFICATE lookup=%" PRIu64
                   " hit=%" PRIu64
                   " miss=%" PRIu64
                   " publish=%" PRIu64
                   " publish_fail=%" PRIu64
                   " invalidate=%" PRIu64
                   " hit_ranges=%" PRIu64
                   " hit_pages=%" PRIu64
                   " epoch_miss=%" PRIu64 "/%" PRIu64
                   " range_miss=%" PRIu64
                   " eligibility_reject=%" PRIu64 "\n",
                   diagnostics.wc_binding_certificate_lookups,
                   diagnostics.wc_binding_certificate_hits,
                   diagnostics.wc_binding_certificate_misses,
                   diagnostics.wc_binding_certificate_publishes,
                   diagnostics.wc_binding_certificate_publish_failures,
                   diagnostics.wc_binding_certificate_invalidations,
                   diagnostics.wc_binding_certificate_hit_ranges,
                   diagnostics.wc_binding_certificate_hit_pages,
                   diagnostics.wc_binding_certificate_uat_epoch_misses,
                   diagnostics.wc_binding_certificate_binding_epoch_misses,
                   diagnostics.wc_binding_certificate_range_misses,
                   diagnostics.wc_binding_certificate_eligibility_rejects);
        }
        if (diagnostics.version >= 136u) {
            /* hit_pages against SUBMIT_PERF_READ pages is the fraction of
             * the read-set census replayed in O(1) per range. full_hits
             * counts submits whose declared walk was skipped entirely.
             * shadow_epoch_miss counts table retirements forced by a new
             * allocation-shadow owner (the census reruns exactly once). */
            printf("READ_RANGE_CERT lookup=%" PRIu64
                   " hit=%" PRIu64
                   " hit_pages=%" PRIu64
                   " miss=%" PRIu64
                   " publish=%" PRIu64
                   " publish_fail=%" PRIu64
                   " invalidate=%" PRIu64
                   " shadow_epoch_miss=%" PRIu64
                   " submit_hits=%" PRIu64
                   " full_hits=%" PRIu64
                   " stale_drop=%" PRIu64
                   " occupancy_hw=%" PRIu64 "\n",
                   diagnostics.read_range_certificate_lookups,
                   diagnostics.read_range_certificate_hits,
                   diagnostics.read_range_certificate_hit_pages,
                   diagnostics.read_range_certificate_misses,
                   diagnostics.read_range_certificate_publishes,
                   diagnostics.read_range_certificate_publish_failures,
                   diagnostics.read_range_certificate_invalidations,
                   diagnostics.read_range_certificate_shadow_epoch_misses,
                   diagnostics.read_range_certificate_submit_hits,
                   diagnostics.read_range_certificate_full_submit_hits,
                   diagnostics.read_range_certificate_stale_drops,
                   diagnostics.read_range_certificate_occupancy_high_water);
        }
        if (diagnostics.version >= 138u) {
            printf("LOCAL_SEGMENT eligible=%" PRIu64
                   "/%" PRIu64
                   " direct_native=%" PRIu64
                   " unexpected_shadow=%" PRIu64
                   " mixed_native=%" PRIu64
                   " transfer_out=%" PRIu64
                   " transfer_in=%" PRIu64
                   " transfer_maps=%" PRIu64
                   " busy_reject=%" PRIu64
                   " range_reject=%" PRIu64 "\n",
                   diagnostics.local_segment_eligible_allocation_count,
                   diagnostics.local_segment_eligible_allocation_bytes,
                   diagnostics.local_segment_native_leaf_pages,
                   diagnostics.local_segment_unexpected_shadow_pages,
                   diagnostics.local_segment_mixed_native_pages,
                   diagnostics.local_segment_transfer_out_bytes,
                   diagnostics.local_segment_transfer_in_bytes,
                   diagnostics.local_segment_transfer_map_count,
                   diagnostics.local_segment_transfer_busy_rejects,
                   diagnostics.local_segment_range_rejects);
        }
        printf("CREATE_ALLOC_ENTRY_REASON 0x%02" PRIx32
               " (1=null_args 2=stopping 4=not_started 8=no_hardware"
               " 16=no_firmware 32=no_uat 64=no_pool 128=bad_flags)\n",
               diagnostics.create_allocation_entry_reason);
        printf("SUBMIT_WALK_FAIL site=%" PRIu32
               " (1=shadow_sync 2=retain_write 3=retain_read)"
               " vm=%" PRIu32 " va=0x%08" PRIx32 "%08" PRIx32
               " advisory_unmapped=%" PRIu32 "\n",
               diagnostics.submit_walk_fail_site,
               diagnostics.submit_walk_fail_vm,
               diagnostics.submit_walk_fail_va_high,
               diagnostics.submit_walk_fail_va_low,
               diagnostics.submit_advisory_unmapped_count);
        printf("QUEUE_DESTROY_BLOCK live_records=%" PRIu32
               " prepared_record=%" PRIu32 " pending_commands=%" PRIu32
               " pending_events=%" PRIu32 "\n",
               diagnostics.queue_destroy_live_records,
               diagnostics.queue_destroy_prepared_record,
               diagnostics.queue_destroy_pending_commands,
               diagnostics.queue_destroy_pending_events);
        printf("LEGACY_SUBMIT entries=%" PRIu32 " flags=0x%08" PRIx32
               " node=%" PRIu32 " engine=%" PRIu32 " segment=%" PRIu32
               " dma=%" PRIu32 " range=%" PRIu32 "..%" PRIu32
               " private=%" PRIu32 " range=%" PRIu32 "..%" PRIu32
               " va=0x%08" PRIx32 "%08" PRIx32
               " pa=0x%08" PRIx32 "%08" PRIx32
               " context=0x%08" PRIx32 "%08" PRIx32
               " fence=%" PRIu32 "\n",
               diagnostics.legacy_submit_entry_count,
               diagnostics.legacy_submit_flags,
               diagnostics.legacy_submit_node,
               diagnostics.legacy_submit_engine,
               diagnostics.legacy_submit_segment,
               diagnostics.legacy_submit_dma_size,
               diagnostics.legacy_submit_start,
               diagnostics.legacy_submit_end,
               diagnostics.legacy_submit_private_size,
               diagnostics.legacy_submit_private_start,
               diagnostics.legacy_submit_private_end,
               diagnostics.legacy_submit_va_high,
               diagnostics.legacy_submit_va_low,
               diagnostics.legacy_submit_physical_high,
               diagnostics.legacy_submit_physical_low,
               diagnostics.legacy_submit_context_high,
               diagnostics.legacy_submit_context_low,
               diagnostics.legacy_submit_fence);
        printf("SUBMIT_DMA vm=%" PRIu32 " fetch=%" PRId32
               " walk=%" PRId32 " path=%" PRId32
               " failure_va=0x%08" PRIx32 "%08" PRIx32
               " ttbr0=0x%08" PRIx32 "%08" PRIx32
               " ttbr1=0x%08" PRIx32 "%08" PRIx32
               " count=%" PRIu32 "\n",
               diagnostics.submit_dma_vm_id,
               diagnostics.submit_dma_fetch_status,
               diagnostics.submit_dma_walk_status,
               diagnostics.submit_dma_path_status,
               diagnostics.submit_dma_failure_va_high,
               diagnostics.submit_dma_failure_va_low,
               diagnostics.submit_dma_ttbr0_high,
               diagnostics.submit_dma_ttbr0_low,
               diagnostics.submit_dma_ttbr1_high,
               diagnostics.submit_dma_ttbr1_low,
               diagnostics.submit_dma_path_count);
        for (uint32_t index = 0u;
             index < diagnostics.submit_dma_path_count && index < 3u;
             index++) {
            printf("SUBMIT_DMA_PATH level=%" PRIu32
                   " pa=0x%08" PRIx32 "%08" PRIx32
                   " value=0x%08" PRIx32 "%08" PRIx32 "\n",
                   index + 1u,
                   diagnostics.submit_dma_path_pa_high[index],
                   diagnostics.submit_dma_path_pa_low[index],
                   diagnostics.submit_dma_path_value_high[index],
                   diagnostics.submit_dma_path_value_low[index]);
        }
        printf("SUBMIT_TRANSPORT attempts=%" PRIu32
               " status=0x%08" PRIx32 " committed=%" PRIu32
               " irreversible=%" PRIu32 " terminal=%" PRIu32
               " publish_status=0x%08" PRIx32 "\n",
               diagnostics.submit_transport_attempts,
               (uint32_t)diagnostics.submit_transport_status,
               diagnostics.submit_transport_committed,
               diagnostics.submit_transport_irreversible,
               diagnostics.submit_terminal_faulted,
               (uint32_t)diagnostics.submit_publish_status);
        printf("COMPLETION_NOTIFY count=%" PRIu32
               " success=%" PRIu32 " fault=%" PRIu32
               " fence=%" PRIu32 " type=%" PRIu32
               " flags=0x%08" PRIx32 " status=0x%08" PRIx32
               " tdr_deferred=%" PRIu32 "\n",
               diagnostics.completion_notify_count,
               diagnostics.completion_notify_succeeded,
               diagnostics.completion_notify_fault,
               diagnostics.completion_notify_fence,
               diagnostics.completion_notify_interrupt_type,
               diagnostics.completion_notify_page_fault_flags,
               (uint32_t)diagnostics.completion_notify_status,
               diagnostics.tdr_deferred_abandon);
        printf("COMPLETION_EVENT endpoint=%" PRIu32
               " payload=0x%08" PRIx32 "%08" PRIx32
               " prepare=%" PRId32 " kind=%" PRIu32
               " timeout=%" PRIu32 "/0x%08" PRIx32 "/%" PRId32
               " event=%" PRIu32 "/%" PRIu32
               " actions=%" PRIu32 " token=0x%08" PRIx32 "%08" PRIx32
               " progress=0x%08" PRIx32
               " queue=%" PRIu32 "/%" PRIu32
               " priority=%" PRIu32 "\n",
               diagnostics.completion_message_endpoint,
               diagnostics.completion_message_payload_high,
               diagnostics.completion_message_payload_low,
               diagnostics.completion_event_prepare_result,
               diagnostics.completion_event_kind,
               diagnostics.completion_event_timeout_counter,
               diagnostics.completion_event_timeout_unk,
               diagnostics.completion_event_timeout_slot,
               diagnostics.completion_event_before_rptr,
               diagnostics.completion_event_before_wptr,
               diagnostics.completion_event_action_count,
               diagnostics.completion_event_action_token_high,
               diagnostics.completion_event_action_token_low,
               (uint32_t)diagnostics.completion_progress_status,
               diagnostics.completion_progress_queue_id,
               diagnostics.completion_progress_queue_generation,
               diagnostics.completion_progress_priority);
        for (uint32_t index = 0u; index < 3u; index++) {
            printf("COMPLETION_PROGRESS pipe=%" PRIu32
                   " channel=%" PRIu32 "/%" PRIu32
                   " work=%" PRIu32 "/%" PRIu32 "/%" PRIu32 "\n",
                   index,
                   diagnostics.completion_pipe_channel_rptr[index],
                   diagnostics.completion_pipe_channel_wptr[index],
                   diagnostics.completion_work_queue_doneptr[index],
                   diagnostics.completion_work_queue_rptr[index],
                   diagnostics.completion_work_queue_wptr[index]);
        }
        printf("TEARDOWN context=%" PRIu32 "/%" PRIu32 "/%" PRIu32
               " last=0x%08" PRIx32 "/0x%08" PRIx32 "/%" PRId32
               " device=%" PRIu32 "/%" PRIu32 "/%" PRIu32
               " last=0x%08" PRIx32 "/%" PRIu32 "/%" PRId32
               "/0x%08" PRIx32
               " process=%" PRIu32 "/%" PRIu32 "/%" PRIu32
               " last=0x%08" PRIx32 "/%" PRIu32
               " live=%" PRIu32 "/%" PRIu32 "\n",
               diagnostics.context_destroy_entry_count,
               diagnostics.context_destroy_success_count,
               diagnostics.context_destroy_failure_count,
               (uint32_t)diagnostics.context_destroy_last_status,
               (uint32_t)diagnostics.context_destroy_last_backend_status,
               diagnostics.context_destroy_last_result,
               diagnostics.device_destroy_entry_count,
               diagnostics.device_destroy_success_count,
               diagnostics.device_destroy_failure_count,
               (uint32_t)diagnostics.device_destroy_last_status,
               diagnostics.device_destroy_last_detail,
               diagnostics.device_destroy_last_vm_result,
               (uint32_t)diagnostics.device_destroy_last_backend_status,
               diagnostics.process_destroy_entry_count,
               diagnostics.process_destroy_success_count,
               diagnostics.process_destroy_failure_count,
               (uint32_t)diagnostics.process_destroy_last_status,
               diagnostics.process_destroy_last_detail,
               diagnostics.vm_live_count,
               diagnostics.context_live_count);
        printf("QUEUE_DESTROY entry=%" PRIu32 " success=%" PRIu32
               " failure=%" PRIu32 " context=%" PRIu32
               " stage=%" PRIu32 " status=0x%08" PRIx32 "\n",
               diagnostics.queue_destroy_entry_count,
               diagnostics.queue_destroy_success_count,
               diagnostics.queue_destroy_failure_count,
               diagnostics.queue_destroy_last_context_id,
               diagnostics.queue_destroy_last_stage,
               (uint32_t)diagnostics.queue_destroy_last_status);
        printf("ISR_SOURCE last=%" PRIu32 " unclaimed=%" PRIu32
               " msg0=%" PRIu32 " msg1=%" PRIu32 " msg2=%" PRIu32
               " msg3=%" PRIu32 " msg4=%" PRIu32 " msg5=%" PRIu32
               " msg6=%" PRIu32 " msg7+=%" PRIu32 "\n",
               diagnostics.isr_last_message,
               diagnostics.isr_unclaimed_entries,
               diagnostics.isr_message_counts[0],
               diagnostics.isr_message_counts[1],
               diagnostics.isr_message_counts[2],
               diagnostics.isr_message_counts[3],
               diagnostics.isr_message_counts[4],
               diagnostics.isr_message_counts[5],
               diagnostics.isr_message_counts[6],
               diagnostics.isr_message_counts[7]);
        printf("POISON_SITE site=%" PRIu32 " status=0x%08" PRIx32
               " (1=not_doorbell 2=drain_failed 3=commit_failed"
               " 4=poll_drain)\n",
               diagnostics.completion_poison_site,
               diagnostics.completion_poison_status);
        printf("ISR_GATE mask=0x%02" PRIx32 " gated=%" PRIu32
               " (1=msg!=0 2=no_ring 4=!fw_booted 8=!rtkit 16=!asc_cpu"
               " 32=boot_polling 64=transition 128=quiescing)\n",
               diagnostics.isr_last_gate_mask,
               diagnostics.isr_gated_entries);
        printf("FLIP_PRESENT entry=%" PRIu32 " ready=%" PRIu32
               " reject=%" PRIu32 " reject_reason=%" PRIu32
               " (1=ctx_kind 2=not_flip 3=flags 4=no_source 5=ctx_state"
               " 6=adapter_state 7=ctx_table 8=paging_plan 9=not_shareable)\n",
               diagnostics.flip_present_entry,
               diagnostics.flip_present_ready,
               diagnostics.flip_present_reject,
               diagnostics.flip_present_reject_reason);
        printf("CDD_SRC_RESOLVE alloc_pages=%" PRIu32
               " matches=%" PRIu32 " mapped_pages=%" PRIu32
               " base_found=%" PRIu32 " base_offset=%" PRIu32
               " base_pages=%" PRIu32 " contiguous=%" PRIu32
               " reject_partial=%" PRIu32 " reject_align=%" PRIu32
               " reject_discontig=%" PRIu32 "\n",
               diagnostics.cdd_source_resolve_allocation_pages,
               diagnostics.cdd_source_resolve_mapping_matches,
               diagnostics.cdd_source_resolve_mapped_pages,
               diagnostics.cdd_source_resolve_base_found,
               diagnostics.cdd_source_resolve_base_offset_pages,
               diagnostics.cdd_source_resolve_base_page_count,
               diagnostics.cdd_source_resolve_contiguous_pages,
               diagnostics.cdd_source_resolve_reject_partial,
               diagnostics.cdd_source_resolve_reject_align,
               diagnostics.cdd_source_resolve_reject_discontiguous);
        printf("CDD_FALLBACK_FAIL page=%" PRId32
               " predicate=%" PRIu32 " record_state=0x%08" PRIx32 "\n",
               diagnostics.cdd_fallback_fail_page_index,
               diagnostics.cdd_fallback_fail_predicate,
               diagnostics.cdd_fallback_fail_record_state);
        /* like_count/last vs scanned says whether the unprovisioned pages are
         * a contiguous tail or scattered; first alone cannot. */
        printf("UAT_HANDOFF magic_fw_ok=%" PRIu32 " cur_slot=0x%08" PRIx32
               " flush_pending=%" PRIu32 " first_index=%" PRId32
               " first_state=%" PRIu32 "\n",
               diagnostics.uat_handoff_magic_fw_ok,
               diagnostics.uat_handoff_cur_slot,
               diagnostics.uat_handoff_flush_pending_count,
               (int32_t)diagnostics.uat_handoff_flush_first_index,
               diagnostics.uat_handoff_flush_first_state);
        printf("CDD_FALLBACK_SHAPE like_count=%" PRId32 " last_page=%" PRId32
               " scanned=%" PRId32 "\n",
               (int32_t)diagnostics.cdd_fallback_fail_like_count,
               (int32_t)diagnostics.cdd_fallback_fail_last_page,
               (int32_t)diagnostics.cdd_fallback_scanned_pages);
        printf("CDD_PATCH calls=%" PRIu32 " paging=%" PRIu32
               " record_null=%" PRIu32 " rejected=%" PRIu32
               " promoted=%" PRIu32 " last_patch_list_len=%" PRIu32 "\n",
               diagnostics.cdd_patch_call_count,
               diagnostics.cdd_patch_paging_count,
               diagnostics.cdd_patch_record_null_count,
               diagnostics.cdd_patch_reject_count,
               diagnostics.cdd_patch_promoted_count,
               diagnostics.cdd_patch_last_patch_list_length);
        printf("CDD_VA source=0x%08" PRIx32 "%08" PRIx32
               " destination=0x%08" PRIx32 "%08" PRIx32
               " copy=%" PRIu32 "/%" PRIu32
               " status=0x%08" PRIx32
               " failure_va=0x%08" PRIx32 "%08" PRIx32 "\n",
               diagnostics.cdd_source_va_high,
               diagnostics.cdd_source_va_low,
               diagnostics.cdd_destination_va_high,
               diagnostics.cdd_destination_va_low,
               diagnostics.cdd_va_copy_successes,
               diagnostics.cdd_va_copy_attempts,
               (uint32_t)diagnostics.cdd_va_copy_last_status,
               diagnostics.cdd_va_copy_failure_va_high,
               diagnostics.cdd_va_copy_failure_va_low);
        printf("CDD_VA_CONTENT(first-4096-chunks,latched) byte_or=0x%02" PRIx32
               " nonzero_pages=%" PRIu32 "/%" PRIu32
               " first_nonzero_offset=%" PRIu32 "\n",
               diagnostics.cdd_va_copy_byte_or,
               diagnostics.cdd_va_copy_nonzero_pages,
               diagnostics.cdd_va_copy_pages_copied,
               diagnostics.cdd_va_copy_first_nonzero_offset);
        printf("CDD_PITCH source=%" PRIu32 " destination=%" PRIu32 "\n",
               diagnostics.cdd_source_pitch,
               diagnostics.cdd_destination_pitch);
        printf("ISR entries=%" PRIu32 " claims=%" PRIu32
               " display_claims=%" PRIu32 " mailbox_messages=%" PRIu32 "\n",
               diagnostics.isr_entries, diagnostics.isr_claims,
               diagnostics.isr_display_claims,
               diagnostics.isr_mailbox_messages);
        /* v51 scanout-donor adoption.  ONE-BOOT VERDICT:
         *   ADOPT success>=1 failure=0 active>=1
         *   SCANOUT_CONTENT adopted=1 byte_or!=0x00
         * means DWM's Honeykrisp rendering IS the panel-source memory.
         * ADOPT latch=0 means the deployed ICD does not mark donors (stale
         * Honeykrisp build); failure_reason decodes per enum
         * agxw_adopt_failure_reason in agxw_contract.h. */
        printf("ADOPT latch=%" PRIu32 " overwrites=%" PRIu32
               " success=%" PRIu32 " failure=%" PRIu32
               " failure_reason=%" PRIu32 " active=%" PRIu32
               " severed=%" PRIu32 "\n",
               diagnostics.adopt_donor_latch_count,
               diagnostics.adopt_donor_latch_overwrites,
               diagnostics.adopt_success_count,
               diagnostics.adopt_failure_count,
               diagnostics.adopt_last_failure_reason,
               diagnostics.adopt_active_count,
               diagnostics.adopt_severed_count);
        printf("ADOPT_DISPLAY references=%" PRIu32 " failures=%" PRIu32
               " cdd_touches=%" PRIu32 "\n",
               diagnostics.adopt_display_references,
               diagnostics.adopt_display_reference_failures,
               diagnostics.adopt_cdd_touch_count);
        printf("SCANOUT_CONTENT status=0x%08" PRIx32
               " adopted=%" PRIu32 " generation=%" PRIu32
               " byte_or=0x%02" PRIx32 " nonzero_pages=%" PRIu32
               "/%" PRIu32 "\n",
               (uint32_t)diagnostics.scanout_sample_status,
               diagnostics.scanout_sample_adopted,
               diagnostics.scanout_sample_generation,
               diagnostics.scanout_sample_byte_or,
               diagnostics.scanout_sample_nonzero_pages,
               diagnostics.scanout_sample_pages);
        printf("SCANOUT_FULL byte_or=0x%02" PRIx32
               " nonzero_pages=%" PRIu32 "/%" PRIu32
               " retained=%" PRIu32 "\n",
               diagnostics.scanout_accum_byte_or,
               diagnostics.scanout_accum_nonzero_pages,
               diagnostics.scanout_accum_pages,
               diagnostics.scanout_accum_generations);
        if (diagnostics.version >= 89u) {
            printf("FLIP_GATE21 checks=%" PRIu32 " setaddr=%" PRIu32
                   " scanout_stride=%" PRIu32
                   " mpo3_completed=%" PRIu32 "\n",
                   diagnostics.mpo_check21_count,
                   diagnostics.mpo_set_address21_count,
                   diagnostics.display_scanout_stride,
                   diagnostics.reserved_v89_tail);
        }
        if (diagnostics.version >= 90u) {
            printf("MPO_POLICY allow_flip=%" PRIu32
                   " ctrl_int_last=0x%" PRIx32 "/%" PRIu32
                   " refused=%" PRIu32 " vsync_disables=%" PRIu32
                   " typed_failures=%" PRIu32 "\n",
                   diagnostics.mpo_flip_policy,
                   diagnostics.control_interrupt_last_type,
                   diagnostics.control_interrupt_last_enable,
                   diagnostics.control_interrupt_refused_count,
                   diagnostics.control_interrupt_vsync_disable_count,
                   diagnostics.reserved_v90_tail);
        }
        if (diagnostics.version >= 91u) {
            /* THE live panel source: the exact retained 16 KiB pages the
             * display transport scans, re-read per query.  contiguous=1
             * means base..base+pages*16KiB is one physical run and a linear
             * capture from base is the true screen; contiguous=0 means the
             * list is scattered and a linear read is invalid past the first
             * break.  Row pitch is FLIP_GATE21 scanout_stride. */
            printf("SCANOUT_BASE pa=0x%08" PRIx32 "%08" PRIx32
                   " pages=%" PRIu32 " contiguous=%" PRIu32 "\n",
                   diagnostics.scanout_base_high,
                   diagnostics.scanout_base_low,
                   diagnostics.scanout_base_pages,
                   diagnostics.scanout_base_contiguous);
            printf("ALIAS_MAP_FAIL_AT page=%" PRId32 " site=%" PRIu32
                   " (site: 1=linear-dest 2=rowva-dest 3=rowva-srcprobe"
                   " 4=row-src 5=row-dest 6=fill 7=refresh 8=linear-overlay)\n",
                   (int32_t)diagnostics.cdd_alias_map_fail_page,
                   diagnostics.cdd_alias_map_fail_site);
        }
        if (diagnostics.version >= 92u) {
            /* CreateAllocation scanout-candidate census -- the kmd-side
             * fingerprint of the user-mode composition-surface export fix.
             * candidate>0 first boot the winsys exports DWM's full-screen
             * surface shareable; while it stays 0 with FLIP_PRESENT entry 0
             * and CDD_PRESENT climbing, the blt path is forced ABOVE the
             * driver (UMD export / runtime), not by any cap or the kmd. */
            printf("CREATE_SCANOUT shareable=%" PRIu32
                   " candidate=%" PRIu32 " donor=%" PRIu32
                   " adopt=%" PRIu32 " primary=%" PRIu32 "\n",
                   diagnostics.create_shareable_count,
                   diagnostics.create_scanout_candidate_count,
                   diagnostics.create_scanout_donor_count,
                   diagnostics.create_adopt_content_count,
                   diagnostics.create_primary_count);
        }
        if (diagnostics.version >= 94u) {
            /* Adoption attempts and the exact cookie reported at vsync.  A
             * zero cookie is valid when SetVidPnSourceAddress queued zero. */
            printf("ADOPT_CHAIN donor_attempts=%" PRIu32
                   " adopt_attempts=%" PRIu32
                   " reserve_pages=%" PRIu32
                   " spill_reserve_refusals=%" PRIu32
                   " flip_vsync_cookie=0x%08" PRIx32 "%08" PRIx32 "\n",
                   diagnostics.create_scanout_donor_attempts,
                   diagnostics.create_adopt_attempts,
                   diagnostics.backing_pool_donor_reserve_pages,
                   diagnostics.backing_pool_spill_reserve_refusals,
                   diagnostics.flip_reported_pa_high,
                   diagnostics.flip_reported_pa_low);
            printf("FULLSCREEN_RENDER count=%" PRIu32
                   " generation=%" PRIu32 " size=%" PRIu32 "x%" PRIu32
                   " target_dva=0x%08" PRIx32 "%08" PRIx32
                   " target_pa=0x%08" PRIx32 "%08" PRIx32
                   " walk=%" PRId32 " scanout_reference_kind=%" PRIu32
                   "\n",
                   diagnostics.fullscreen_render_count,
                   diagnostics.fullscreen_render_generation,
                   diagnostics.fullscreen_render_width,
                   diagnostics.fullscreen_render_height,
                   diagnostics.fullscreen_render_target_dva_high,
                   diagnostics.fullscreen_render_target_dva_low,
                   diagnostics.fullscreen_render_target_pa_high,
                   diagnostics.fullscreen_render_target_pa_low,
                   diagnostics.fullscreen_render_target_walk_status,
                   diagnostics.display_scanout_reference_kind);
            if (diagnostics.version >= 96u) {
                uint32_t first;
                uint32_t serial;

                first = diagnostics.fullscreen_render_event_count >
                                AGXW_SCANOUT_EVENT_RING_COUNT
                            ? diagnostics.fullscreen_render_event_count -
                                  AGXW_SCANOUT_EVENT_RING_COUNT + 1u
                            : 1u;
                for (serial = first;
                     serial <= diagnostics.fullscreen_render_event_count;
                     serial++) {
                    const struct agxw_fullscreen_render_event *event =
                        &diagnostics.fullscreen_render_events[
                            (serial - 1u) % AGXW_SCANOUT_EVENT_RING_COUNT];
                    if (event->serial != serial)
                        continue;
                    printf("FULLSCREEN_EVENT serial=%" PRIu32
                           " submit=%" PRIu32 " size=%" PRIu32 "x%" PRIu32
                           " dva=0x%08" PRIx32 "%08" PRIx32
                           " pa=0x%08" PRIx32 "%08" PRIx32
                           " walk=%" PRId32 "\n",
                           event->serial, event->submit_generation,
                           event->width, event->height,
                           event->target_dva_high, event->target_dva_low,
                           event->target_pa_high, event->target_pa_low,
                           event->walk_status);
                    if (diagnostics.version >= 102u) {
                        if (event->completion_serial == event->serial) {
                            printf("FULLSCREEN_COMPLETION serial=%" PRIu32
                                   " state=%" PRIu32
                                   " allocation=0x%08" PRIx32 "%08" PRIx32
                                   " page=%" PRIu32
                                   " sample=%" PRIu32
                                   " nonzero=%" PRIu32
                                   " byte_or=0x%02" PRIx32 "\n",
                                   event->serial, event->completion_state,
                                   event->allocation_high,
                                   event->allocation_low,
                                   event->allocation_page_index,
                                   event->completion_sample_pages,
                                   event->completion_nonzero_pages,
                                   event->completion_byte_or);
                        } else {
                            printf("FULLSCREEN_COMPLETION serial=%" PRIu32
                                   " state=pending\n",
                                   event->serial);
                        }
                    }
                }
                first = diagnostics.scanout_event_count >
                                AGXW_SCANOUT_EVENT_RING_COUNT
                            ? diagnostics.scanout_event_count -
                                  AGXW_SCANOUT_EVENT_RING_COUNT + 1u
                            : 1u;
                for (serial = first;
                     serial <= diagnostics.scanout_event_count; serial++) {
                    const struct agxw_scanout_event *event =
                        &diagnostics.scanout_events[
                            (serial - 1u) % AGXW_SCANOUT_EVENT_RING_COUNT];
                    if (event->serial != serial)
                        continue;
                    printf("SCANOUT_EVENT serial=%" PRIu32
                           " phase=%" PRIu32
                           " flip=0x%08" PRIx32 "%08" PRIx32
                           " allocation=0x%08" PRIx32 "%08" PRIx32
                           " primary=0x%08" PRIx32 "%08" PRIx32
                           " scanout=0x%08" PRIx32 "%08" PRIx32
                           " kind=%" PRIu32 "\n",
                           event->serial, event->phase,
                           event->flip_generation_high,
                           event->flip_generation_low,
                           event->allocation_high, event->allocation_low,
                           event->primary_address_high,
                           event->primary_address_low,
                           event->scanout_pa_high, event->scanout_pa_low,
                           event->reference_kind);
                }
            }
            if (diagnostics.version >= 97u) {
                printf("SCANOUT_GPU_WRITEBACK sample_pages=%" PRIu32
                       " nonzero_pages=%" PRIu32
                       " byte_or=0x%02" PRIx32
                       " last_page_or=0x%02" PRIx32 "\n",
                       diagnostics.scanout_writeback_sample_pages,
                       diagnostics.scanout_writeback_nonzero_pages,
                       diagnostics.scanout_writeback_byte_or,
                       diagnostics.scanout_writeback_last_page_or);
            }
        }
        if (diagnostics.version >= 93u) {
            /* The fourth alias-map NULL cause: alias exists, never bound.
             * Nonzero here with ALIAS_MAP_FAIL_AT site=4 is the incomplete
             * source shadow (bound-prefix) signature, not window contention. */
            printf("ALIAS_MAP_NULL_UNBOUND count=%" PRIu32 "\n",
                   diagnostics.alias_map_null_unbound);
        }
        printf("KICK attempts=%" PRIu32 " timeouts=%" PRIu32
               " failures=%" PRIu32 " not_ready=%" PRIu32 "\n",
               diagnostics.kick_send_attempts,
               diagnostics.kick_send_timeouts,
               diagnostics.kick_send_failures,
               diagnostics.kick_send_not_ready);
        printf("SCANOUT_WHERE first_page=%" PRIu32 " last_page=%" PRIu32
               " longest_run=%" PRIu32 "\n",
               diagnostics.scanout_first_nonzero_page,
               diagnostics.scanout_last_nonzero_page,
               diagnostics.scanout_longest_run_pages);
        printf("ALIAS_VS_MIRROR alias_byte_or=0x%02" PRIx32
               " alias_nonzero=%" PRIu32 "/%" PRIu32
               " mirror_byte_or=0x%02" PRIx32
               " refresh_ok=%" PRIu32 " skipped_dirty=%" PRIu32
               " failed=%" PRIu32 "\n",
               diagnostics.alias_byte_or,
               diagnostics.alias_pages_nonzero,
               diagnostics.alias_pages_sampled,
               diagnostics.alias_mirror_byte_or,
               diagnostics.alias_refresh_ok,
               diagnostics.alias_refresh_skipped_dirty,
               diagnostics.alias_refresh_failed);
        printf("FLIP_ALLOC %" PRIu32 "x%" PRIu32 " format=%" PRIu32
               " bytes=%" PRIu64 " shadow_pages=%" PRIu32 "\n",
               diagnostics.flip_alloc_width, diagnostics.flip_alloc_height,
               diagnostics.flip_alloc_format,
               ((uint64_t)diagnostics.flip_alloc_size_high << 32) |
                   diagnostics.flip_alloc_size_low,
               diagnostics.flip_alloc_shadow_pages);
        printf("SCANOUT_BACKING fallback_backed=%" PRIu32
               " resync=%" PRIu32 " resync_failures=%" PRIu32 "\n",
               diagnostics.display_scanout_fallback_backed,
               diagnostics.display_fallback_resync_count,
               diagnostics.display_fallback_resync_failures);
        printf("CDD_VM_SWEEP used_vm=%" PRIu32 " translate=0x%08" PRIx32
               " content=0x%08" PRIx32 "\n",
               diagnostics.cdd_vm_used, diagnostics.cdd_vm_translate_mask,
               diagnostics.cdd_vm_content_mask);
        printf("COPY_ELISION skipped=%" PRIu32 "\n",
               diagnostics.display_compat_copy_skipped);
        printf("AGXW_PAGING_DIAGNOSTICS_PASS\n");
        goto cleanup;
    }

    {
        D3DKMT_CREATEDEVICE create_device = {0};
        create_device.hAdapter = adapter;
        status = D3DKMTCreateDevice(&create_device);
        if (status < 0) {
            status_failed("create_device", status);
            result = 3;
            goto cleanup;
        }
        device = create_device.hDevice;
        printf("PASS stage=create_device handle=%" PRIu32 "\n", device);
    }

    {
        D3DKMT_CREATEPAGINGQUEUE create_queue = {0};
        create_queue.hDevice = device;
        create_queue.Priority = D3DDDI_PAGINGQUEUE_PRIORITY_NORMAL;
        create_queue.PhysicalAdapterIndex = 0;
        status = D3DKMTCreatePagingQueue(&create_queue);
        if (status < 0) {
            status_failed("create_paging_queue", status);
            result = 4;
            goto cleanup;
        }
        paging_queue = create_queue.hPagingQueue;
        paging_fence =
            (volatile UINT64 *)create_queue.FenceValueCPUVirtualAddress;
        printf("PASS stage=create_paging_queue queue=%" PRIu32
               " fence=%" PRIu32 "\n",
               paging_queue, create_queue.hSyncObject);
    }

    if (honeykrisp_vm) {
        if (!reserve_exact(paging_queue, paging_fence,
                           &honeykrisp_ranges[0],
                           "honeykrisp_reserve_low",
                           &honeykrisp_reserved[0]) ||
            !reserve_exact(paging_queue, paging_fence,
                           &honeykrisp_ranges[1],
                           "honeykrisp_reserve_high",
                           &honeykrisp_reserved[1])) {
            result = 5;
        }
        goto cleanup;
    }

    if (diagnostic_range.size != 0) {
        if (!reserve_exact(paging_queue, paging_fence, &diagnostic_range,
                           "diagnostic_reserve", &reserved_va)) {
            result = 5;
        } else {
            reserved_size = diagnostic_range.size;
        }
        goto cleanup;
    }

    {
        D3DDDI_RESERVEGPUVIRTUALADDRESS reserve = {0};
        reserve.hPagingQueue = paging_queue;
        reserve.BaseAddress = PROBE_GPU_VA;
        reserve.MinimumAddress = PROBE_GPU_VA;
        reserve.MaximumAddress = PROBE_GPU_VA + PROBE_BYTES;
        reserve.Size = PROBE_BYTES;
        reserve.ReservationType = D3DDDIGPUVIRTUALADDRESS_RESERVE_NO_ACCESS;

        status = D3DKMTReserveGpuVirtualAddress(&reserve);
        if (status < 0) {
            status_failed("reserve_gpu_va", status);
            result = 5;
            goto cleanup;
        }
        reserved_va = reserve.VirtualAddress;
        reserved_size = PROBE_BYTES;
        if (!wait_paging_fence(paging_fence, reserve.PagingFenceValue,
                               "reserve_gpu_va")) {
            result = 5;
            goto cleanup;
        }
        if (reserved_va != PROBE_GPU_VA) {
            fprintf(stderr,
                    "FAIL stage=reserve_gpu_va reason=base_relocated"
                    " requested=0x%016" PRIx64 " returned=0x%016" PRIx64
                    "\n",
                    (uint64_t)PROBE_GPU_VA, (uint64_t)reserved_va);
            result = 5;
            goto cleanup;
        }
        printf("PASS stage=reserve_gpu_va base=0x%016" PRIx64
               " size=0x%" PRIx64 "\n",
               (uint64_t)reserved_va, (uint64_t)PROBE_BYTES);
    }

    {
        struct agxw_alloc_private private_data = {
            AGXW_ALLOC_PRIVATE_VERSION,
            sizeof(struct agxw_alloc_private),
            PROBE_BYTES,
            AGXW_ALLOC_WRITEBACK,
            AGXW_PAGE_BITS,
            0
        };
        D3DDDI_ALLOCATIONINFO2 allocation_info = {0};
        D3DKMT_CREATEALLOCATION create_allocation = {0};

        allocation_info.pPrivateDriverData = &private_data;
        allocation_info.PrivateDriverDataSize = sizeof(private_data);
        create_allocation.hDevice = device;
        create_allocation.NumAllocations = 1;
        create_allocation.pAllocationInfo2 = &allocation_info;

        status = D3DKMTCreateAllocation2(&create_allocation);
        if (status < 0) {
            status_failed("create_allocation", status);
            result = 6;
            goto cleanup;
        }
        allocation = allocation_info.hAllocation;
        printf("PASS stage=create_allocation handle=%" PRIu32
               " bytes=%" PRIu64 " page=0x%" PRIx64 "\n",
               allocation, (uint64_t)PROBE_BYTES,
               (uint64_t)AGXW_PAGE_SIZE);
    }

    {
        D3DDDI_MAKERESIDENT resident = {0};
        resident.hPagingQueue = paging_queue;
        resident.NumAllocations = 1;
        resident.AllocationList = &allocation;
        status = D3DKMTMakeResident(&resident);
        if (status < 0) {
            status_failed("make_resident", status);
            result = 7;
            goto cleanup;
        }
        if (!wait_paging_fence(paging_fence, resident.PagingFenceValue,
                               "make_resident")) {
            result = 7;
            goto cleanup;
        }
        printf("PASS stage=make_resident fence=%" PRIu64 "\n",
               (uint64_t)resident.PagingFenceValue);
    }

    {
        D3DDDI_MAPGPUVIRTUALADDRESS map = {0};
        map.hPagingQueue = paging_queue;
        map.BaseAddress = PROBE_GPU_VA;
        map.MinimumAddress = PROBE_GPU_VA;
        map.MaximumAddress = PROBE_GPU_VA + PROBE_BYTES;
        map.hAllocation = allocation;
        map.OffsetInPages = 0;
        map.SizeInPages = PROBE_BYTES / AGXW_WDDM_PAGE_SIZE;
        map.Protection.Write = 1;

        status = D3DKMTMapGpuVirtualAddress(&map);
        if (status < 0) {
            status_failed("map_gpu_va", status);
            result = 8;
            goto cleanup;
        }
        if (!wait_paging_fence(paging_fence, map.PagingFenceValue,
                               "map_gpu_va")) {
            result = 8;
            goto cleanup;
        }
        if (map.VirtualAddress != PROBE_GPU_VA) {
            fprintf(stderr,
                    "FAIL stage=map_gpu_va reason=base_relocated"
                    " requested=0x%016" PRIx64 " returned=0x%016" PRIx64
                    "\n",
                    (uint64_t)PROBE_GPU_VA, (uint64_t)map.VirtualAddress);
            result = 8;
            goto cleanup;
        }
        printf("PASS stage=map_gpu_va base=0x%016" PRIx64
               " wddm_pages=%" PRIu64 " uat_pages=%" PRIu64 "\n",
               (uint64_t)map.VirtualAddress,
               (uint64_t)map.SizeInPages,
               (uint64_t)(PROBE_BYTES / AGXW_PAGE_SIZE));
    }

    {
        D3DKMT_LOCK2 lock = {0};
        uint32_t *words;
        const size_t word_count = (size_t)(PROBE_BYTES / sizeof(uint32_t));

        lock.hDevice = device;
        lock.hAllocation = allocation;
        status = D3DKMTLock2(&lock);
        if (status < 0) {
            status_failed("lock", status);
            result = 9;
            goto cleanup;
        }
        locked = 1;
        if (lock.pData == NULL) {
            fprintf(stderr, "FAIL stage=lock reason=null_mapping\n");
            result = 9;
            goto cleanup;
        }

        words = (uint32_t *)lock.pData;
        for (size_t i = 0; i < word_count; ++i)
            words[i] = UINT32_C(0xa5000000) ^ (uint32_t)i;
        MemoryBarrier();
        for (size_t i = 0; i < word_count; ++i) {
            const uint32_t expected = UINT32_C(0xa5000000) ^ (uint32_t)i;
            if (words[i] != expected) {
                fprintf(stderr,
                        "FAIL stage=cpu_verify index=%zu expected=0x%08" PRIx32
                        " observed=0x%08" PRIx32 "\n",
                        i, expected, words[i]);
                result = 9;
                goto cleanup;
            }
        }
        printf("PASS stage=cpu_verify words=%zu\n", word_count);
    }

cleanup:
    if (locked) {
        D3DKMT_UNLOCK2 unlock = {0};
        unlock.hDevice = device;
        unlock.hAllocation = allocation;
        status = D3DKMTUnlock2(&unlock);
        if (status < 0 && result == 0) {
            status_failed("unlock", status);
            result = 10;
        }
    }
    if (reserved_va != 0) {
        D3DKMT_FREEGPUVIRTUALADDRESS free_va = {0};
        free_va.hAdapter = adapter;
        free_va.BaseAddress = reserved_va;
        free_va.Size = reserved_size;
        status = D3DKMTFreeGpuVirtualAddress(&free_va);
        if (status < 0 && result == 0) {
            status_failed("free_gpu_va", status);
            result = 10;
        }
    }
    for (UINT i = 0; i < 2; ++i) {
        if (honeykrisp_reserved[i] != 0) {
            D3DKMT_FREEGPUVIRTUALADDRESS free_va = {0};
            free_va.hAdapter = adapter;
            free_va.BaseAddress = honeykrisp_reserved[i];
            free_va.Size = honeykrisp_ranges[i].size;
            status = D3DKMTFreeGpuVirtualAddress(&free_va);
            if (status < 0 && result == 0) {
                status_failed("free_honeykrisp_gpu_va", status);
                result = 10;
            }
        }
    }
    if (allocation != 0) {
        D3DKMT_DESTROYALLOCATION2 destroy_allocation = {0};
        destroy_allocation.hDevice = device;
        destroy_allocation.phAllocationList = &allocation;
        destroy_allocation.AllocationCount = 1;
        status = D3DKMTDestroyAllocation2(&destroy_allocation);
        if (status < 0 && result == 0) {
            status_failed("destroy_allocation", status);
            result = 10;
        }
    }
    if (paging_queue != 0) {
        D3DDDI_DESTROYPAGINGQUEUE destroy_queue = {0};
        destroy_queue.hPagingQueue = paging_queue;
        status = D3DKMTDestroyPagingQueue(&destroy_queue);
        if (status < 0 && result == 0) {
            status_failed("destroy_paging_queue", status);
            result = 10;
        }
    }
    if (device != 0) {
        D3DKMT_DESTROYDEVICE destroy_device = {0};
        destroy_device.hDevice = device;
        status = D3DKMTDestroyDevice(&destroy_device);
        if (status < 0 && result == 0) {
            status_failed("destroy_device", status);
            result = 10;
        }
    }
    if (adapters != NULL) {
        for (UINT i = 0; i < enumeration.NumAdapters; ++i) {
            if (adapters[i].hAdapter != 0) {
                D3DKMT_CLOSEADAPTER close_adapter = {0};
                close_adapter.hAdapter = adapters[i].hAdapter;
                (void)D3DKMTCloseAdapter(&close_adapter);
            }
        }
    }
    free(adapters);

    if (result == 0) {
        printf(honeykrisp_vm ? "AGXW_HONEYKRISP_VM_PROBE_PASS\n"
                            : "AGXW_MEMORY_PROBE_PASS\n");
    }
    return result;
}
