/* SPDX-License-Identifier: MIT */
/* Host tests for the DxgkDdiCreateAllocation planning boundary. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_memory.h"
#include "agxw_shadow_digest.h"

static int g_checks;

static void check(int condition, const char *what)
{
    g_checks++;
    if (!condition) {
        printf("agxw-memory: FAIL: %s\n", what);
        exit(1);
    }
}

static void test_native_page_span(void)
{
    uint64_t first = UINT64_MAX;
    uint64_t count = UINT64_MAX;

    check(agxw_native_page_span(
              UINT64_C(0x100000000), UINT64_C(0x80000),
              UINT64_C(0x100008000), UINT64_C(0x10080),
              AGXW_PAGE_SIZE, &first, &count) == AGXW_MEMORY_OK &&
              first == 2u && count == 5u,
          "native span rounds only the selected allocation tail");
    check(agxw_native_page_span(
              UINT64_C(0x100000000), UINT64_C(0x80000),
              UINT64_C(0x100078000), UINT64_C(0x8000),
              AGXW_PAGE_SIZE, &first, &count) == AGXW_MEMORY_OK &&
              first == 30u && count == 2u,
          "native span reaches the exact block end");
    check(agxw_native_page_span(
              UINT64_C(0x100000000), UINT64_C(0x80000),
              UINT64_C(0x100007fff), UINT64_C(0x4000),
              AGXW_PAGE_SIZE, &first, &count) == AGXW_MEMORY_INVALID &&
              first == 0u && count == 0u,
          "native span rejects an allocation sharing its leading page");
    check(agxw_native_page_span(
              UINT64_C(0x100000000), UINT64_C(0x80000),
              UINT64_C(0x100078000), UINT64_C(0x8001),
              AGXW_PAGE_SIZE, &first, &count) == AGXW_MEMORY_INVALID &&
              first == 0u && count == 0u,
          "native span rejects a range past the block end");
}

static void test_native_page_cover(void)
{
    uint64_t first = UINT64_MAX;
    uint64_t count = UINT64_MAX;

    check(agxw_native_page_cover(
              UINT64_C(0x100000000), UINT64_C(0x100000),
              UINT64_C(0x100000080), UINT64_C(0x270),
              AGXW_PAGE_SIZE, &first, &count) == AGXW_MEMORY_OK &&
              first == 0u && count == 1u,
          "native cover includes a shared leading command-heap page");
    check(agxw_native_page_cover(
              UINT64_C(0x100000000), UINT64_C(0x100000),
              UINT64_C(0x100003f80), UINT64_C(0x100),
              AGXW_PAGE_SIZE, &first, &count) == AGXW_MEMORY_OK &&
              first == 0u && count == 2u,
          "native cover includes both pages crossed by an unaligned object");
    check(agxw_native_page_cover(
              UINT64_C(0x100000000), UINT64_C(0x100000),
              UINT64_C(0x1000ffff0), UINT64_C(0x11),
              AGXW_PAGE_SIZE, &first, &count) == AGXW_MEMORY_INVALID &&
              first == 0u && count == 0u,
          "native cover rejects a command-heap object past block end");
}

static void test_shadow_copy_epoch(void)
{
    uint8_t reset = UINT8_MAX;
    uint64_t epoch;

    epoch = agxw_shadow_copy_epoch_advance(0u, &reset);
    check(epoch == 1u && reset == 0u,
          "the first shadow-copy epoch is nonzero");
    epoch = agxw_shadow_copy_epoch_advance(epoch, &reset);
    check(epoch == 2u && reset == 0u,
          "ordinary shadow-copy epochs advance exactly once");
    epoch = agxw_shadow_copy_epoch_advance(UINT64_MAX, &reset);
    check(epoch == 1u && reset == 1u,
          "shadow-copy epoch wrap requests a page-stamp reset");
    check(agxw_shadow_copy_epoch_advance(7u, NULL) == 0u,
          "an epoch cannot begin without wrap-reset ownership");

    check(agxw_shadow_copy_epoch_is_duplicate(9u, 9u) == 1,
          "a page copied in this submit is a duplicate");
    check(agxw_shadow_copy_epoch_is_duplicate(9u, 8u) == 0,
          "an older page stamp still needs publication");
    check(agxw_shadow_copy_epoch_is_duplicate(0u, 0u) == 0 &&
              agxw_shadow_copy_epoch_is_duplicate(0u, 9u) == 0,
          "standalone callers never deduplicate without an active epoch");
}

static struct agxw_alloc_private make_allocation(uint64_t size, uint32_t flags)
{
    struct agxw_alloc_private allocation;

    memset(&allocation, 0, sizeof(allocation));
    allocation.version = AGXW_ALLOC_PRIVATE_VERSION;
    allocation.struct_size = sizeof(allocation);
    allocation.size = size;
    allocation.flags = flags;
    allocation.align_log2 = AGXW_PAGE_BITS;
    return allocation;
}

static struct agxw_resource_private make_resource(void)
{
    struct agxw_resource_private resource;

    memset(&resource, 0, sizeof(resource));
    resource.version = AGXW_RESOURCE_PRIVATE_VERSION;
    resource.struct_size = sizeof(resource);
    resource.allocation_count = 1;
    return resource;
}

static int plan(const struct agxw_resource_private *resource,
                uint32_t resource_size, uint32_t resource_requested,
                const struct agxw_alloc_private *allocation,
                struct agxw_allocation_plan *out)
{
    return agxw_create_allocation_plan(
        resource, resource_size, resource_requested, 1, allocation,
        allocation == NULL ? 0u : (uint32_t)sizeof(*allocation), out);
}

static void test_vulkan_bo(void)
{
    struct agxw_alloc_private allocation = make_allocation(1, 0);
    struct agxw_allocation_plan p;

    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK,
          "a bare Vulkan BO is accepted");
    check(p.requested_size == 1, "requested size is retained for diagnostics");
    check(p.allocation_size == AGXW_WDDM_LARGE_PAGE_SIZE,
          "one byte rounds to one 64 KiB VidMm page");
    check(p.align_log2 == AGXW_WDDM_LARGE_PAGE_BITS,
          "VidMm allocation alignment is 64 KiB");
    check(p.preferred_segment == AGXW_SEGMENT_APERTURE,
          "the only segment is preferred");
    check(p.supported_segment_set == AGXW_APERTURE_SEGMENT_SET,
          "read/write segment mask names the aperture");
    check(p.cpu_visible == 1, "ordinary BO is CPU-visible");
    check(p.cached == 0,
          "ordinary BO is write-combined like an Asahi GEM BO");
    check(p.shadow_cached == 1,
          "ordinary BO keeps representational fallback in cached storage");
    check(p.disable_large_page_mapping == 0,
          "64 KiB allocation-page mapping remains enabled");
    check(p.vm_private == 0 && p.shareable == 0,
          "ordinary BO has neither lifetime modifier");

    allocation.size = AGXW_WDDM_LARGE_PAGE_SIZE * 3u;
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK,
          "an aligned allocation is accepted");
    check(p.allocation_size == AGXW_WDDM_LARGE_PAGE_SIZE * 3u,
          "an aligned size is not enlarged");

    allocation.size = AGXW_WDDM_LARGE_PAGE_SIZE + 1u;
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK,
          "an unaligned allocation is accepted");
    check(p.allocation_size == AGXW_WDDM_LARGE_PAGE_SIZE * 2u,
          "an unaligned size rounds up exactly once");
}

static void test_allocation_policy(void)
{
    struct agxw_alloc_private allocation =
        make_allocation(AGXW_PAGE_SIZE,
                        AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_VM_PRIVATE);
    struct agxw_allocation_plan p;

    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK,
          "writeback VM-private BO is accepted");
    check(p.cached == 1, "WRITEBACK becomes a cached allocation");
    check(p.shadow_cached == 1,
          "writeback BO uses cached representational fallback");
    check(p.vm_private == 1, "VM_PRIVATE is retained in the plan");
    check(p.sparse_shadow == 1,
          "ordinary VM-private BO defers physical shadow backing");
    check(p.native_local == 0 &&
              p.preferred_segment == AGXW_SEGMENT_APERTURE &&
              p.supported_segment_set == AGXW_APERTURE_SEGMENT_SET,
          "writeback private BO remains aperture-only for the first gate");

    allocation = make_allocation(AGXW_PAGE_SIZE, AGXW_ALLOC_NO_CPU_MAP);
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK,
          "GPU-only BO is accepted");
    check(p.cpu_visible == 0, "NO_CPU_MAP suppresses CPU-visible allocation flag");
    check(p.cached == 0,
          "ordinary NO_CPU_MAP BO retains the WC allocation contract");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_VM_PRIVATE);
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK,
          "non-WRITEBACK VM-private BO is accepted as WC");
    check(p.cached == 0 && p.shadow_cached == 1 && p.sparse_shadow == 1,
          "ordinary source is WC while sparse fallback remains cached");
    check(p.native_local == 1 &&
              p.preferred_segment == AGXW_SEGMENT_LOCAL &&
              p.supported_segment_set ==
                  (AGXW_LOCAL_SEGMENT_SET | AGXW_APERTURE_SEGMENT_SET),
          "write-combined private BO prefers local with aperture fallback");

    allocation = make_allocation(AGXW_PAGE_SIZE, 0);
    allocation.align_log2 = 0;
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK,
          "zero alignment selects the contract default");
    check(p.align_log2 == AGXW_WDDM_LARGE_PAGE_BITS,
          "default request is strengthened to 64 KiB alignment");

    allocation.align_log2 = AGXW_PAGE_BITS + 1u;
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK &&
              p.align_log2 == AGXW_WDDM_LARGE_PAGE_BITS,
          "a 32 KiB request is satisfied by the stronger 64 KiB alignment");

    allocation.align_log2 = AGXW_WDDM_LARGE_PAGE_BITS + 1u;
    memset(&p, 0xa5, sizeof(p));
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_UNSUPPORTED,
          "a request above 64 KiB fails closed");
    check(p.allocation_size == 0 && p.flags == 0,
          "unsupported alignment leaves no partial output plan");
}

static void test_sparse_shadow_policy(void)
{
    struct agxw_resource_private resource = make_resource();
    struct agxw_alloc_private allocation;
    struct agxw_allocation_plan p;

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_VM_PRIVATE);
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK &&
              p.sparse_shadow == 1 && p.native_local == 0,
          "writeback private allocation retains sparse aperture fallback");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_VM_PRIVATE);
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK &&
              p.sparse_shadow == 1 && p.native_local == 1,
          "write-combined private allocation enters native local memory");

    allocation = make_allocation(AGXW_PAGE_SIZE, AGXW_ALLOC_WRITEBACK);
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK &&
              p.sparse_shadow == 0 && p.native_local == 0 &&
              p.preferred_segment == AGXW_SEGMENT_APERTURE,
          "non-VM-private allocation keeps eager fallback backing");

    allocation = make_allocation(AGXW_PAGE_SIZE, 0);
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK &&
              p.cached == 0 && p.shadow_cached == 1 &&
              p.sparse_shadow == 0 && p.native_local == 0,
          "eager ordinary source is WC and fallback stays cached");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_SHAREABLE);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_OK &&
              p.sparse_shadow == 0 && p.native_local == 0,
          "shared and imported allocation keeps eager fallback backing");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_PRIMARY);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_OK &&
              p.sparse_shadow == 0,
          "primary keeps eager fallback backing");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_PRIMARY |
                            AGXW_ALLOC_DIRECT_SCANOUT |
                            AGXW_ALLOC_NO_CPU_MAP);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_OK &&
              p.sparse_shadow == 0,
          "direct scanout keeps eager canonical backing");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_SCANOUT_DONOR);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_OK &&
              p.sparse_shadow == 0,
          "scanout donor keeps eager canonical backing");
}

static void abort_prepared(uint8_t *states, size_t count, size_t *leases)
{
    size_t index;

    for (index = 0; index < count; index++) {
        if (states[index] != AGXW_SHADOW_BACKING_PREPARED) {
            continue;
        }
        check(agxw_shadow_backing_transition(
                  &states[index], AGXW_SHADOW_BACKING_ABORT) ==
                  AGXW_MEMORY_OK,
              "abort releases a prepared ownership state");
        (*leases)--;
    }
}

static int prepare_with_fault(uint8_t *states, size_t count,
                              size_t fail_ordinal, size_t *leases)
{
    size_t index;
    size_t ordinal = 0;

    for (index = 0; index < count; index++) {
        if (states[index] == AGXW_SHADOW_BACKING_LIVE) {
            continue;
        }
        ordinal++;
        if (ordinal == fail_ordinal) {
            abort_prepared(states, count, leases);
            return AGXW_MEMORY_INVALID;
        }
        if (agxw_shadow_backing_transition(
                &states[index], AGXW_SHADOW_BACKING_PREPARE) !=
            AGXW_MEMORY_OK) {
            abort_prepared(states, count, leases);
            return AGXW_MEMORY_INVALID;
        }
        (*leases)++;
    }
    return AGXW_MEMORY_OK;
}

static void test_sparse_shadow_lifecycle(void)
{
    uint8_t states[4] = {0};
    uint64_t identity[4] = {0};
    size_t leases = 0;
    size_t index;

    check(prepare_with_fault(states, 4, 3, &leases) ==
              AGXW_MEMORY_INVALID,
          "fault injection stops the third physical leaf preparation");
    check(leases == 0 && states[0] == AGXW_SHADOW_BACKING_INACTIVE &&
              states[1] == AGXW_SHADOW_BACKING_INACTIVE &&
              states[2] == AGXW_SHADOW_BACKING_INACTIVE &&
              states[3] == AGXW_SHADOW_BACKING_INACTIVE,
          "failed transaction releases every newly prepared leaf");

    check(prepare_with_fault(states, 4, 0, &leases) == AGXW_MEMORY_OK &&
              leases == 4,
          "successful first fallback prepares one leaf per replacement");
    for (index = 0; index < 4; index++) {
        identity[index] = UINT64_C(0x40000000) +
                          (uint64_t)index * AGXW_PAGE_SIZE;
        check(agxw_shadow_backing_transition(
                  &states[index], AGXW_SHADOW_BACKING_COMMIT) ==
                  AGXW_MEMORY_OK,
              "commit publishes prepared leaf ownership");
    }
    check(leases == 4 && states[0] == AGXW_SHADOW_BACKING_LIVE &&
              states[3] == AGXW_SHADOW_BACKING_LIVE,
          "committed fallback leaves remain live");

    check(prepare_with_fault(states, 4, 0, &leases) == AGXW_MEMORY_OK &&
              leases == 4 && identity[0] == UINT64_C(0x40000000) &&
              identity[3] == UINT64_C(0x4000c000),
          "replacement reuses each live physical identity");

    check(agxw_shadow_backing_transition(
              &states[2], AGXW_SHADOW_BACKING_RELEASE) == AGXW_MEMORY_OK,
          "shadow-to-direct releases its live physical leaf");
    leases--;
    check(states[2] == AGXW_SHADOW_BACKING_INACTIVE && leases == 3,
          "direct leaf leaves no fallback lease behind");

    check(agxw_shadow_backing_transition(
              &states[0], AGXW_SHADOW_BACKING_PREPARE) ==
              AGXW_MEMORY_INVALID &&
              states[0] == AGXW_SHADOW_BACKING_LIVE,
          "invalid transition cannot replace a live ownership state");
}

static void test_resource_ownership(void)
{
    struct agxw_resource_private resource = make_resource();
    struct agxw_alloc_private allocation =
        make_allocation(AGXW_PAGE_SIZE,
                        AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_SHAREABLE);
    struct agxw_allocation_plan p;

    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_INVALID,
          "a shareable bare allocation is rejected");
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_OK,
          "a shareable resource-owned allocation is accepted");
    check(p.shareable == 1, "shareable policy is retained");
    check(p.cached == 1,
          "standard-allocation WRITEBACK policy is retained");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_SHAREABLE);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_OK && p.shareable == 1 && p.cached == 0,
          "ordinary shared allocation keeps one WC cache contract");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_PRIMARY);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_OK,
          "shareable primary allocation is accepted");
    check(p.primary == 1 && p.shareable == 1 && p.cpu_visible == 1,
          "primary identity and CPU-visible ownership are retained");
    check(p.cached == 0 && p.shadow_cached == 1,
          "primary source is WC and noncanonical fallback stays cached");

    allocation.flags |= AGXW_ALLOC_WRITEBACK;
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_INVALID,
          "cached primary fails before the WDDM allocation boundary");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_SHAREABLE);
    check(plan(NULL, 0, 1, &allocation, &p) == AGXW_MEMORY_OK,
          "a shareable Vulkan resource needs no resource-private blob");
    check(p.shareable == 1,
          "blob-less Vulkan resource retains shareable ownership");

    allocation.flags = 0;
    check(plan(&resource, sizeof(resource), 0, &allocation, &p) ==
              AGXW_MEMORY_INVALID,
          "resource data without the Resource flag is rejected");
    check(plan(NULL, 0, 1, &allocation, &p) == AGXW_MEMORY_INVALID,
          "a non-shareable Resource still requires a resource blob");

    resource.allocation_count = 2;
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_INVALID,
          "resource allocation-count mismatch is rejected");
}

static void test_scanout_donor_adoption(void)
{
    struct agxw_resource_private resource = make_resource();
    struct agxw_alloc_private allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_SCANOUT_DONOR);
    struct agxw_allocation_plan p;

    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_OK,
          "scanout donor allocation is accepted");
    check(p.scanout_donor == 1 && p.adopt_content == 0,
          "donor identity is carried into the plan");
    check(p.cached == 0 && p.shadow_cached == 0 &&
              p.shareable == 1 && p.primary == 0,
          "donor stays the write-combined shareable non-primary class");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_PRIMARY |
                            AGXW_ALLOC_DIRECT_SCANOUT |
                            AGXW_ALLOC_NO_CPU_MAP);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_OK,
          "one-allocation direct scanout primary is accepted");
    check(p.direct_scanout == 1 && p.primary == 1 && p.shareable == 1 &&
              p.cached == 0 && p.shadow_cached == 0 &&
              p.cpu_visible == 0 &&
              p.scanout_donor == 0 &&
              p.adopt_content == 0,
          "direct scanout is GPU/DCP-only and independent of adoption");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_PRIMARY |
                            AGXW_ALLOC_ADOPT_EXISTING);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_OK,
          "adopting primary allocation is accepted");
    check(p.adopt_content == 1 && p.scanout_donor == 0 && p.primary == 1,
          "adoption identity is carried into the plan");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_ADOPT_EXISTING);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_INVALID,
          "a non-primary adopter fails before the WDDM boundary");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_SHAREABLE |
                            AGXW_ALLOC_SCANOUT_DONOR);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_INVALID,
          "a cached scanout donor fails before the WDDM boundary");
}

static void test_malformed_requests(void)
{
    struct agxw_alloc_private allocation = make_allocation(AGXW_PAGE_SIZE, 0);
    struct agxw_allocation_plan p;

    check(agxw_create_allocation_plan(NULL, 0, 0, 0, &allocation,
                                      sizeof(allocation), &p) ==
              AGXW_MEMORY_INVALID,
          "zero allocations are rejected");
    check(agxw_create_allocation_plan(NULL, 0, 0, 2, &allocation,
                                      sizeof(allocation), &p) ==
              AGXW_MEMORY_INVALID,
          "multiple allocations are rejected in contract v2");
    check(agxw_create_allocation_plan(NULL, 0, 2, 1, &allocation,
                                      sizeof(allocation), &p) ==
              AGXW_MEMORY_INVALID,
          "non-boolean resource flag is rejected");
    check(plan(NULL, 0, 0, NULL, &p) == AGXW_MEMORY_INVALID,
          "NULL allocation private data is rejected");
    check(agxw_create_allocation_plan(NULL, 0, 0, 1, &allocation,
                                      sizeof(allocation), NULL) ==
              AGXW_MEMORY_INVALID,
          "NULL output is rejected");

    allocation.size = 0;
    memset(&p, 0xa5, sizeof(p));
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_INVALID,
          "zero-sized allocation is rejected");
    check(p.allocation_size == 0 && p.requested_size == 0,
          "invalid request leaves output zeroed");

    allocation = make_allocation(
        UINT64_MAX - AGXW_WDDM_LARGE_PAGE_MASK + 1u, 0);
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_INVALID,
          "64 KiB round-up overflow is rejected by the planner");
}

/* Producer S1 C1.1, C1.16 (FAILURE-MODES-user-present-path-2.md Q3, Q7): a
 * standard primary's readiness. The snapshot refill only reads the CPU
 * backing: refused by a live write set or a quarantine, never by the GPU's
 * global state or read references. The CDD writers keep their terms. */
static int g_ready_failed;

static void ready_case(const char *name, int ok)
{
    printf("agxw-memory: readiness case %s: %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok)
        g_ready_failed++;
}

static void test_standard_readiness(void)
{
    struct agxw_standard_ready_facts base, f;

    memset(&base, 0, sizeof(base));
    base.standard = 1u;
    base.gpu_idle = 1u;
    ready_case("an idle primary is ready for both forms",
               !agxw_standard_cpu_busy(&base, 1) && !agxw_standard_cpu_busy(&base, 0));
    f = base;
    f.gpu_idle = 0u;
    ready_case("snapshot refill: GPU work on other allocations does not refuse it",
               !agxw_standard_cpu_busy(&f, 1));
    ready_case("CDD write: GPU work on other allocations does not refuse it",
               !agxw_standard_cpu_busy(&f, 0));
    f = base;
    f.gpu_active = 1u;
    f.submission_refs = 1;
    ready_case("snapshot refill: a published read-only set naming the primary does not refuse it",
               !agxw_standard_cpu_busy(&f, 1));
    ready_case("CDD write: a set naming the primary still refuses it",
               agxw_standard_cpu_busy(&f, 0) != 0);
    f = base;
    f.read_mapping_refs = 1;
    ready_case("snapshot refill: a read mapping does not refuse it; CDD write: it does",
               !agxw_standard_cpu_busy(&f, 1) && agxw_standard_cpu_busy(&f, 0) != 0);
    f = base;
    f.gpu_active = 1u;
    f.submission_refs = 2;
    f.write_refs = 2;
    ready_case("snapshot refill: a live write set refuses it",
               agxw_standard_cpu_busy(&f, 1) != 0);
    f.quarantined_refs = 2;
    ready_case("snapshot refill: a quarantined set refuses it for good",
               agxw_standard_cpu_busy(&f, 1) != 0);
    f = base;
    f.cpu_write_active = 1u;
    ready_case("an open CPU write refuses both forms",
               agxw_standard_cpu_busy(&f, 1) != 0 && agxw_standard_cpu_busy(&f, 0) != 0);
    f = base;
    f.cpu_write_failed = 1u;
    ready_case("a failed CPU write refuses both forms",
               agxw_standard_cpu_busy(&f, 1) != 0 && agxw_standard_cpu_busy(&f, 0) != 0);
    f = base;
    f.destroy_pending = 1u;
    ready_case("a pending destroy refuses both forms",
               agxw_standard_cpu_busy(&f, 1) != 0 && agxw_standard_cpu_busy(&f, 0) != 0);
    f = base;
    f.standard = 0u;
    ready_case("not a standard primary or shadow: refused",
               agxw_standard_cpu_busy(&f, 1) != 0 && agxw_standard_cpu_busy(&f, 0) != 0);
    check(g_ready_failed == 0, "standard primary readiness cases");
}

static void test_legacy_v6_placement(void)
{
    struct agxw_allocation_plan p;
    struct agxw_alloc_private a = make_allocation(
        AGXW_WDDM_LARGE_PAGE_SIZE, AGXW_ALLOC_VM_PRIVATE);

    check(plan(NULL, 0, 0, &a, &p) == AGXW_MEMORY_OK &&
              agxw_allocation_plan_legacy_v6(&p, 14u) == AGXW_MEMORY_OK &&
              p.preferred_segment == AGXW_SEGMENT_APERTURE &&
              p.supported_segment_set == AGXW_APERTURE_SEGMENT_SET &&
              p.cpu_visible && !p.cached && !p.native_local,
          "G14 private WC uploads cannot migrate out of their CPU mapping");
    check(plan(NULL, 0, 0, &a, &p) == AGXW_MEMORY_OK &&
              agxw_allocation_plan_legacy_v6(&p, 13u) == AGXW_MEMORY_OK &&
              p.native_local && !p.cached,
          "G13 retains private WC local placement");
    a.flags = AGXW_ALLOC_VM_PRIVATE | AGXW_ALLOC_WRITEBACK;
    check(plan(NULL, 0, 0, &a, &p) == AGXW_MEMORY_OK &&
              agxw_allocation_plan_legacy_v6(&p, 14u) == AGXW_MEMORY_OK &&
              p.supported_segment_set == AGXW_APERTURE_SEGMENT_SET &&
              p.cpu_visible && p.cached && !p.native_local,
          "G14 readback remains cached in system memory");
    a.flags = AGXW_ALLOC_VM_PRIVATE | AGXW_ALLOC_NO_CPU_MAP;
    check(plan(NULL, 0, 0, &a, &p) == AGXW_MEMORY_OK &&
              agxw_allocation_plan_legacy_v6(&p, 14u) == AGXW_MEMORY_OK &&
              p.native_local && !p.cpu_visible,
          "G14 GPU-only textures may still use local memory");
    a.flags = AGXW_ALLOC_SHAREABLE;
    check(plan(NULL, 0, 1, &a, &p) == AGXW_MEMORY_OK &&
              agxw_allocation_plan_legacy_v6(&p, 14u) == AGXW_MEMORY_OK &&
              p.native_local && !p.cpu_visible && !p.require_direct_aperture &&
              p.supported_segment_set == (AGXW_LOCAL_SEGMENT_SET | AGXW_APERTURE_SEGMENT_SET),
          "G14 shared composition surfaces retain AGBP spill support");
}

static void test_g17_local_placement(void)
{
    struct agxw_resource_private resource = make_resource();
    struct agxw_alloc_private allocation;
    struct agxw_allocation_plan p;

    /* Shareable WB GDI/CDD/DWM 17 MB surface -> Local Segment 2, WC (S8),
     * flags preserved so AgxwStandardShadow still matches. */
    allocation = make_allocation(
        UINT64_C(17039360),
        AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_PITCH_ALIGN128);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) == AGXW_MEMORY_OK &&
              agxw_allocation_plan_g17_local(&p) == AGXW_MEMORY_OK,
          "Option A: shareable GDI/CDD/DWM surface placed in G17 local segment");
    check(p.preferred_segment == AGXW_SEGMENT_LOCAL &&
              p.supported_segment_set ==
                  (AGXW_LOCAL_SEGMENT_SET | AGXW_APERTURE_SEGMENT_SET) &&
              p.native_local == 1u && p.cached == 0u &&
              p.sparse_shadow == 1u && p.require_direct_aperture == 1u &&
              p.cpu_visible == 0u &&
              p.flags == (AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_WRITEBACK |
                          AGXW_ALLOC_PITCH_ALIGN128),
          "Option A: shareable UMD surface prefers LOCAL with LOCAL|APERTURE, WC (S8), cpu_visible=0, flags kept");

    /* Shareable WC Vulkan/Triton swapchain surface -> Local Segment 2, WC, cpu_visible=0. */
    allocation = make_allocation(AGXW_WDDM_LARGE_PAGE_SIZE * 4u, AGXW_ALLOC_SHAREABLE);
    check(plan(NULL, 0, 1, &allocation, &p) == AGXW_MEMORY_OK &&
              agxw_allocation_plan_g17_local(&p) == AGXW_MEMORY_OK &&
              p.preferred_segment == AGXW_SEGMENT_LOCAL &&
              p.supported_segment_set ==
                  (AGXW_LOCAL_SEGMENT_SET | AGXW_APERTURE_SEGMENT_SET) &&
              p.native_local == 1u && p.cached == 0u &&
              p.cpu_visible == 0u &&
              p.require_direct_aperture == 1u,
          "Option A: shareable Vulkan/Triton surface placed in G17 local segment");

    /* Shareable GPU-only (NO_CPU_MAP) -> Local Segment 2, cpu_visible == 0. */
    allocation = make_allocation(
        AGXW_WDDM_LARGE_PAGE_SIZE, AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_NO_CPU_MAP);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) == AGXW_MEMORY_OK &&
              agxw_allocation_plan_g17_local(&p) == AGXW_MEMORY_OK &&
              p.preferred_segment == AGXW_SEGMENT_LOCAL &&
              p.supported_segment_set ==
                  (AGXW_LOCAL_SEGMENT_SET | AGXW_APERTURE_SEGMENT_SET) &&
              p.native_local == 1u && p.cached == 0u && p.cpu_visible == 0u,
          "Option A: GPU-only shareable surface placed in G17 local segment");

    /* Private WC render BO (VM_PRIVATE and bare) -> Local Segment 2 (eliminates S11). */
    allocation = make_allocation(AGXW_WDDM_LARGE_PAGE_SIZE * 2u, AGXW_ALLOC_VM_PRIVATE);
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK &&
              agxw_allocation_plan_g17_local(&p) == AGXW_MEMORY_OK &&
              p.preferred_segment == AGXW_SEGMENT_LOCAL &&
              p.supported_segment_set ==
                  (AGXW_LOCAL_SEGMENT_SET | AGXW_APERTURE_SEGMENT_SET) &&
              p.native_local == 1u && p.cached == 0u &&
              p.require_direct_aperture == 0u,
          "Option A: private WC BO placed in G17 local segment (S11 eliminated)");

    allocation = make_allocation(AGXW_WDDM_LARGE_PAGE_SIZE, 0u);
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK &&
              agxw_allocation_plan_g17_local(&p) == AGXW_MEMORY_OK &&
              p.preferred_segment == AGXW_SEGMENT_LOCAL &&
              p.supported_segment_set ==
                  (AGXW_LOCAL_SEGMENT_SET | AGXW_APERTURE_SEGMENT_SET) &&
              p.native_local == 1u && p.cached == 0u,
          "Option A: bare WC BO placed in G17 local segment");

    /* S8/S11 (Boot 189): private explicit WRITEBACK BO is also placed in Local
     * Segment 2 with WC-only mapping (cached = 0) so DWM staging/upload BOs
     * never take fragmented system-page SHADOW_LEASEs that block G17 submits. */
    allocation = make_allocation(
        AGXW_WDDM_LARGE_PAGE_SIZE, AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_VM_PRIVATE);
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK &&
              agxw_allocation_plan_g17_local(&p) == AGXW_MEMORY_OK &&
              p.preferred_segment == AGXW_SEGMENT_LOCAL &&
              p.supported_segment_set ==
                  (AGXW_LOCAL_SEGMENT_SET | AGXW_APERTURE_SEGMENT_SET) &&
              p.native_local == 1u && p.cached == 0u &&
              p.sparse_shadow == 1u && p.require_direct_aperture == 0u,
          "S8/S11: private explicit WB BO placed in Local Segment 2 (WC)");

    /* S9: primaries, direct scanout, donor, adopt MUST be refused by g17_local
     * so they stay on the primary pool / aperture path unchanged. */
    allocation = make_allocation(
        AGXW_WDDM_LARGE_PAGE_SIZE, AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_PRIMARY);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) == AGXW_MEMORY_OK &&
              agxw_allocation_plan_g17_local(&p) == AGXW_MEMORY_UNSUPPORTED,
          "S9: primary refused by g17_local (stays on primary pool)");

    allocation = make_allocation(
        AGXW_WDDM_LARGE_PAGE_SIZE,
        AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_PRIMARY | AGXW_ALLOC_DIRECT_SCANOUT |
            AGXW_ALLOC_NO_CPU_MAP);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) == AGXW_MEMORY_OK &&
              agxw_allocation_plan_g17_local(&p) == AGXW_MEMORY_UNSUPPORTED,
          "S9: direct scanout primary refused by g17_local");

    allocation = make_allocation(
        AGXW_WDDM_LARGE_PAGE_SIZE, AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_SCANOUT_DONOR);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) == AGXW_MEMORY_OK &&
              agxw_allocation_plan_g17_local(&p) == AGXW_MEMORY_UNSUPPORTED,
          "S9: scanout donor refused by g17_local");

    check(agxw_allocation_plan_g17_local(NULL) == AGXW_MEMORY_INVALID,
          "NULL plan rejected by g17_local");

    /* Backwards compatibility: 16-resource restrict_aperture keeps shareable in aperture. */
    allocation = make_allocation(
        AGXW_WDDM_LARGE_PAGE_SIZE, AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_WRITEBACK);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) == AGXW_MEMORY_OK &&
              agxw_allocation_plan_restrict_aperture(&p) == AGXW_MEMORY_OK &&
              p.preferred_segment == AGXW_SEGMENT_APERTURE &&
              p.supported_segment_set == AGXW_APERTURE_SEGMENT_SET &&
              p.native_local == 0u && p.cached == 1u &&
              p.require_direct_aperture == 1u,
          "16-resource backwards compat: restrict_aperture unchanged");
}

static void test_shadow_page_digest_16k(void)
{
    unsigned char *page = (unsigned char *)malloc(AGXW_SHADOW_DIGEST_PAGE_BYTES);
    uint64_t d0[2], d1[2], dz[2], dun[2];
    size_t i;

    check(page != NULL, "allocate aligned 16 KiB shadow digest test page");

    memset(page, 0, AGXW_SHADOW_DIGEST_PAGE_BYTES);
    agxw_shadow_page_digest_16k(page, dz);
    agxw_shadow_page_digest_16k(page, d0);
    check(agxw_shadow_page_digest_equal(dz, d0) == 1,
          "shadow digest is deterministic on a zero page");

    for (i = 0u; i < AGXW_SHADOW_DIGEST_PAGE_BYTES; i++)
        page[i] = (unsigned char)((i * 131u + 17u) & 0xffu);
    agxw_shadow_page_digest_16k(page, d0);
    check(agxw_shadow_page_digest_equal(d0, dz) == 0,
          "shadow digest distinguishes patterned page from zero page");

    /* Verify exact parity across every unaligned byte offset (1..7) with exact
     * right-edge allocation bounds so ASan catches any out-of-bounds read. */
    for (i = 1u; i < 8u; i++) {
        unsigned char *raw = (unsigned char *)malloc(AGXW_SHADOW_DIGEST_PAGE_BYTES + i);
        check(raw != NULL, "allocate unaligned shadow digest test buffer");
        memcpy(raw + i, page, AGXW_SHADOW_DIGEST_PAGE_BYTES);
        agxw_shadow_page_digest_16k(raw + i, dun);
        check(agxw_shadow_page_digest_equal(d0, dun) == 1,
              "shadow digest matches between aligned and unaligned pointers");
        free(raw);
    }

    /* Verify single-pass copy+digest parity across aligned and unaligned
     * (src_off, dst_off) combinations with exact ASan right-edge bounds. */
    {
        unsigned char *dst_aligned =
            (unsigned char *)malloc(AGXW_SHADOW_DIGEST_PAGE_BYTES);
        uint64_t dc[2];
        size_t so, doff;

        check(dst_aligned != NULL, "allocate aligned shadow copy+digest dest");
        memset(dst_aligned, 0xa5, AGXW_SHADOW_DIGEST_PAGE_BYTES);
        agxw_shadow_copy_and_digest_16k(dst_aligned, page, dc);
        check(memcmp(dst_aligned, page, AGXW_SHADOW_DIGEST_PAGE_BYTES) == 0 &&
                  agxw_shadow_page_digest_equal(dc, d0) == 1,
              "fused copy+digest matches standalone digest on aligned buffers");
        free(dst_aligned);

        for (so = 0u; so < 8u; so++) {
            for (doff = 0u; doff < 8u; doff++) {
                if (so == 0u && doff == 0u)
                    continue;
                unsigned char *sbuf =
                    (unsigned char *)malloc(AGXW_SHADOW_DIGEST_PAGE_BYTES + so);
                unsigned char *dbuf =
                    (unsigned char *)malloc(AGXW_SHADOW_DIGEST_PAGE_BYTES + doff);
                check(sbuf != NULL && dbuf != NULL,
                      "allocate unaligned fused copy+digest buffers");
                memcpy(sbuf + so, page, AGXW_SHADOW_DIGEST_PAGE_BYTES);
                memset(dbuf + doff, 0x5a, AGXW_SHADOW_DIGEST_PAGE_BYTES);
                agxw_shadow_copy_and_digest_16k(dbuf + doff, sbuf + so, dc);
                check(memcmp(dbuf + doff, page, AGXW_SHADOW_DIGEST_PAGE_BYTES) == 0 &&
                          agxw_shadow_page_digest_equal(dc, d0) == 1,
                      "fused copy+digest matches standalone digest on unaligned buffers");
                free(sbuf);
                free(dbuf);
            }
        }
    }

    /* Every single byte position in the 16 KiB page must affect the digest. */
    for (i = 0u; i < AGXW_SHADOW_DIGEST_PAGE_BYTES; i++) {
        page[i] ^= (unsigned char)(1u << (i & 7u));
        agxw_shadow_page_digest_16k(page, d1);
        if (agxw_shadow_page_digest_equal(d0, d1)) {
            printf("agxw-memory: FAIL: shadow digest missed bit flip at byte %zu\n",
                   i);
            free(page);
            exit(1);
        }
        page[i] ^= (unsigned char)(1u << (i & 7u));
    }
    agxw_shadow_page_digest_16k(page, d1);
    check(agxw_shadow_page_digest_equal(d0, d1) == 1,
          "shadow digest restores original value after flipping every byte back");
    free(page);
}

static void test_g17_primary_pool_sizing(void)
{
    const uint64_t gib = UINT64_C(1) << 30;

    /* P2: J313 (8 GiB M1 2560x1600) keeps lean 64 MiB floor; J813 (16 GiB M5
     * 2560x1664, ~15 GiB OS RAM after carveouts) keeps exact 128 MiB (8192
     * pages = 32 chunks) for U20 live-update handover compatibility. */
    check(agxw_compute_g17_primary_pool_pages(2560u, 1600u, 13u, 0x8103u, 7u * gib + (gib / 2u)) == 4096u,
          "P2: J313 8 GiB 2560x1600 stays at 64 MiB (4096 pages)");
    check(agxw_compute_g17_primary_pool_pages(2560u, 1664u, 17u, 0x8142u, 15u * gib) == 8192u,
          "P2: J813 16 GiB (15 GiB OS RAM) 2560x1664 stays at 128 MiB (8192 pages)");
    check(agxw_compute_g17_primary_pool_pages(2560u, 1664u, 17u, 0x8142u, 16u * gib) == 8192u,
          "P2: J813 16 GiB nominal 2560x1664 stays at 128 MiB (8192 pages)");

    /* P1: T6050/T6051 (M5 Pro/Max 16" 3456x2234) and T6040/T6041 (M4 Pro/Max)
     * must scale cleanly to 384 MiB (24576 pages), never starved at 128 MiB. */
    check(agxw_compute_g17_primary_pool_pages(3456u, 2234u, 17u, 0x6050u, 24u * gib) == 24576u,
          "P1: T6050 M5 Pro 16\" 3456x2234 scales to 384 MiB (24576 pages)");
    check(agxw_compute_g17_primary_pool_pages(3456u, 2234u, 17u, 0x6051u, 64u * gib) == 24576u,
          "P1: T6051 M5 Max 16\" 3456x2234 scales to 384 MiB (24576 pages)");
    check(agxw_compute_g17_primary_pool_pages(3024u, 1964u, 17u, 0x6050u, 24u * gib) == 24576u,
          "P1: T6050 M5 Pro 14\" 3024x1964 scales to 384 MiB (24576 pages)");
    check(agxw_compute_g17_primary_pool_pages(3456u, 2234u, 16u, 0x6041u, 36u * gib) == 24576u,
          "P1: T6041 M4 Max 16\" 3456x2234 scales to 384 MiB (24576 pages)");
    check(agxw_compute_g17_primary_pool_pages(3456u, 2234u, 18u, 0x6060u, 36u * gib) == 24576u,
          "P1: T6060 M6 Pro 16\" 3456x2234 scales to 384 MiB (24576 pages)");

    /* P3: J514s (14" M3 Pro), J516c (16" M3 Max), J804 (14" M6 G18), and
     * 15" Air / 14" base MBP scale appropriately without regressions. */
    check(agxw_compute_g17_primary_pool_pages(3024u, 1964u, 15u, 0x6030u, 17u * gib) == 24576u,
          "P3: J514s M3 Pro 14\" 3024x1964 keeps 384 MiB (24576 pages)");
    check(agxw_compute_g17_primary_pool_pages(3456u, 2234u, 15u, 0x6031u, 35u * gib) == 24576u,
          "P3: J516c M3 Max 16\" 3456x2234 keeps 384 MiB (24576 pages)");
    check(agxw_compute_g17_primary_pool_pages(3024u, 1964u, 18u, 0x8152u, 15u * gib) == 16384u,
          "P3: J804 M6 G18 14\" 3024x1964 keeps 256 MiB (16384 pages)");
    check(agxw_compute_g17_primary_pool_pages(2880u, 1864u, 17u, 0x8142u, 15u * gib) == 12288u,
          "P3: 15\" Air 2880x1864 scales above 128 MiB to 192 MiB (12288 pages)");
    check(agxw_compute_g17_primary_pool_pages(3024u, 1964u, 17u, 0x8142u, 15u * gib) == 12288u,
          "P3: J704 14\" M5 3024x1964 16 GiB gets 192 MiB (12288 pages)");

    /* P4: 4.5K / 5K / 6K displays scale up cleanly to 320-384 MiB. */
    check(agxw_compute_g17_primary_pool_pages(4480u, 2520u, 16u, 0x8132u, 15u * gib) >= 20480u,
          "P4: 4.5K iMac 4480x2520 scales to >= 320 MiB");
    check(agxw_compute_g17_primary_pool_pages(5120u, 2880u, 17u, 0x8142u, 15u * gib) == 24576u,
          "P4: 5K Studio Display 5120x2880 scales to 384 MiB");
    check(agxw_compute_g17_primary_pool_pages(6016u, 3384u, 17u, 0x6050u, 64u * gib) == 24576u,
          "P4: 6K Pro Display XDR 6016x3384 scales to 384 MiB ceiling");

    /* P5: High-RAM Macs (>= 24 GiB, >= 32 GiB) get extra headroom. */
    check(agxw_compute_g17_primary_pool_pages(2560u, 1664u, 17u, 0x8142u, 23u * gib) == 12288u,
          "P5: 24 GiB J813 scales from 128 MiB to 192 MiB");
    check(agxw_compute_g17_primary_pool_pages(2560u, 1664u, 17u, 0x8142u, 31u * gib) == 16384u,
          "P5: 32 GiB base Mac scales to 256 MiB");
    check(agxw_compute_g17_primary_pool_pages(3024u, 1964u, 17u, 0x8142u, 23u * gib) == 16384u,
          "P5: 24 GiB J704 14\" scales to 256 MiB");

    /* P6: Zero/unknown display dimensions or RAM never starve Pro/Max/G18 or return 0. */
    check(agxw_compute_g17_primary_pool_pages(0u, 0u, 17u, 0x6050u, 36u * gib) == 24576u,
          "P6: unknown display on T6050 Pro/Max defaults to 384 MiB");
    check(agxw_compute_g17_primary_pool_pages(0u, 0u, 18u, 0x8152u, 15u * gib) == 16384u,
          "P6: unknown display on G18 J804/J873 defaults to 256 MiB");
    check(agxw_compute_g17_primary_pool_pages(0u, 0u, 17u, 0x8142u, 15u * gib) == 8192u,
          "P6: unknown display on base M5 16 GiB defaults to 128 MiB");
    check(agxw_compute_g17_primary_pool_pages(3456u, 2234u, 17u, 0x6050u, 0u) == 24576u,
          "P6: unknown RAM on T6050 16\" still yields 384 MiB");
    check(agxw_compute_g17_primary_pool_pages(2560u, 1664u, 17u, 0x8142u, 0u) == 8192u,
          "P6: unknown RAM on J813 yields 128 MiB");

    /* P7 & P8: Overflow protection, chunk alignment, ceiling clamp, and 8 GiB cap. */
    {
        uint32_t huge = agxw_compute_g17_primary_pool_pages(
            UINT32_MAX, UINT32_MAX, 18u, 0x6061u, UINT64_MAX);
        uint32_t tiny = agxw_compute_g17_primary_pool_pages(
            640u, 480u, 13u, 0x8103u, 4u * gib);
        uint32_t low_ram_45k = agxw_compute_g17_primary_pool_pages(
            4480u, 2520u, 15u, 0x8122u, 8u * gib);

        check(huge == AGXW_G17_PRIMARY_POOL_MAX_PAGES &&
                  (huge % AGXW_G17_PRIMARY_POOL_CHUNK_PAGES) == 0u,
              "P7: UINT32_MAX dimensions clamp cleanly to desktop ceiling & chunk multiple");
        check(tiny == AGXW_G17_PRIMARY_POOL_MIN_PAGES &&
                  (tiny % AGXW_G17_PRIMARY_POOL_CHUNK_PAGES) == 0u,
              "P7: tiny display clamps cleanly to 64 MiB floor & chunk multiple");
        check(low_ram_45k <= 12288u && low_ram_45k >= 4096u &&
                  (low_ram_45k % AGXW_G17_PRIMARY_POOL_CHUNK_PAGES) == 0u,
              "P8: 8 GiB 4.5K Mac stays within 192 MiB low-RAM safety cap");
    }

    /* P9: Monotonicity across increasing resolutions and RAM tiers. */
    {
        static const uint32_t dims[][2] = {
            {1920u, 1080u}, {2560u, 1600u}, {2560u, 1664u}, {2880u, 1864u},
            {3024u, 1964u}, {3456u, 2234u}, {4480u, 2520u}, {5120u, 2880u},
            {6016u, 3384u},
        };
        static const uint64_t rams[] = {8u, 16u, 24u, 32u, 64u};
        uint32_t prev = 0u;
        for (size_t d = 0u; d < sizeof(dims) / sizeof(dims[0]); d++) {
            uint32_t cur = agxw_compute_g17_primary_pool_pages(
                dims[d][0], dims[d][1], 17u, 0x8142u, 16u * gib);
            check(cur >= prev && cur >= AGXW_G17_PRIMARY_POOL_MIN_PAGES &&
                      cur <= AGXW_G17_PRIMARY_POOL_MAX_PAGES &&
                      (cur % AGXW_G17_PRIMARY_POOL_CHUNK_PAGES) == 0u,
                  "P9: pool pages are monotonic across resolutions and chunk-aligned");
            prev = cur;
        }
        prev = 0u;
        for (size_t r = 0u; r < sizeof(rams) / sizeof(rams[0]); r++) {
            uint32_t cur = agxw_compute_g17_primary_pool_pages(
                2560u, 1664u, 17u, 0x8142u, rams[r] * gib);
            check(cur >= prev && (cur % AGXW_G17_PRIMARY_POOL_CHUNK_PAGES) == 0u,
                  "P9: pool pages are monotonic across RAM sizes");
            prev = cur;
        }
    }
}

static void test_g17_primary_pool_handover(void)
{
    const uint32_t max_chunks = 112u; /* (24576 + 4096) / 256 */
    const uint32_t video_pages = 4096u;
    const uint32_t slot_chunks = 16u; /* 2 * 8 own chunks */
    struct agxw_g17_primary_pool_plan plan;
    uint32_t total_chunks, video_chunks, free_from;

    /* No handover (hc == 0): fresh allocation, no adoption. */
    check(agxw_plan_g17_primary_pool_handover(
              8192u, 1, 0u, slot_chunks, max_chunks, video_pages, slot_chunks, &plan) == 0,
          "no-handover plan succeeds");
    check(plan.adopt_handover == 0u && plan.adopt_slots == 0u &&
              plan.given_count == 0u && plan.desktop_chunks == 32u &&
              plan.video_chunks == 16u && plan.total_chunks == 48u,
          "no-handover plans fresh 32+16 chunks");

    /* H1: Exact match (J813 16 GiB 0.1.994.0 -> 0.1.995.0, with and without video). */
    check(agxw_plan_g17_primary_pool_handover(
              8192u, 0, 32u, slot_chunks, max_chunks, video_pages, slot_chunks, &plan) == 0,
          "H1: exact desktop match plan succeeds");
    check(plan.adopt_handover == 1u && plan.adopt_slots == 1u &&
              plan.given_count == 32u && plan.desktop_chunks == 32u &&
              plan.video_chunks == 0u && plan.total_chunks == 32u,
          "H1: exact desktop match adopts all 32 chunks + slots");
    check(agxw_plan_g17_primary_pool_handover(
              8192u, 1, 48u, slot_chunks, max_chunks, video_pages, slot_chunks, &plan) == 0,
          "H1: exact desktop+video match plan succeeds");
    check(plan.adopt_handover == 1u && plan.adopt_slots == 1u &&
              plan.given_count == 48u && plan.desktop_chunks == 32u &&
              plan.video_chunks == 16u && plan.total_chunks == 48u,
          "H1: exact desktop+video match adopts all 48 chunks + slots");

    /* H2: Growth on live update (0.1.994.0 hc=32 -> 0.1.995.0 48/64/96 desktop
     * chunks on 24/32 GiB J813, J815, J704, T6050) adopts 100% of hc + slots
     * and allocates only the delta [hc, total_chunks). */
    check(agxw_plan_g17_primary_pool_handover(
              12288u, 1, 32u, slot_chunks, max_chunks, video_pages, slot_chunks, &plan) == 0,
          "H2: 24 GiB J813/J815/J704 growth 32 -> 48+16 succeeds");
    check(plan.adopt_handover == 1u && plan.adopt_slots == 1u &&
              plan.given_count == 32u && plan.desktop_chunks == 48u &&
              plan.video_chunks == 16u && plan.total_chunks == 64u,
          "H2: growth 32 -> 64 adopts all 32 handed-over chunks + slots");
    check(agxw_plan_g17_primary_pool_handover(
              24576u, 1, 32u, slot_chunks, max_chunks, video_pages, slot_chunks, &plan) == 0,
          "H2: T6050 16\" growth 32 -> 96+16 succeeds");
    check(plan.adopt_handover == 1u && plan.adopt_slots == 1u &&
              plan.given_count == 32u && plan.desktop_chunks == 96u &&
              plan.video_chunks == 16u && plan.total_chunks == 112u,
          "H2: T6050 growth 32 -> 112 adopts all 32 handed-over chunks + slots");
    check(agxw_plan_g17_primary_pool_handover(
              12288u, 1, 48u, 0u, max_chunks, video_pages, slot_chunks, &plan) == 0,
          "H2: growth 48 -> 48+16 without slots succeeds");
    check(plan.adopt_handover == 1u && plan.adopt_slots == 0u &&
              plan.given_count == 48u && plan.desktop_chunks == 48u &&
              plan.video_chunks == 16u && plan.total_chunks == 64u,
          "H2: growth 48 -> 64 adopts all 48 chunks and leaves adopt_slots=0");

    /* H3: Shrink / downgrade (hc > desired_total) adopts ALL hc chunks without leak. */
    check(agxw_plan_g17_primary_pool_handover(
              8192u, 0, 96u, slot_chunks, max_chunks, video_pages, slot_chunks, &plan) == 0,
          "H3: shrink 96 -> 32 (video off) succeeds");
    check(plan.adopt_handover == 1u && plan.adopt_slots == 1u &&
              plan.given_count == 96u && plan.total_chunks == 96u &&
              plan.desktop_chunks == 96u && plan.video_chunks == 0u,
          "H3: shrink adopts all 96 chunks into desktop with zero leak");
    check(agxw_plan_g17_primary_pool_handover(
              8192u, 1, 96u, slot_chunks, max_chunks, video_pages, slot_chunks, &plan) == 0,
          "H3: shrink 96 -> 32+16 (video on) succeeds");
    check(plan.adopt_handover == 1u && plan.adopt_slots == 1u &&
              plan.given_count == 96u && plan.total_chunks == 96u &&
              plan.desktop_chunks == 80u && plan.video_chunks == 16u,
          "H3: shrink with video on splits 96 into 80 desktop + 16 video");
    check(agxw_plan_g17_primary_pool_handover(
              8192u, 0, 112u, slot_chunks, max_chunks, video_pages, slot_chunks, &plan) == 0,
          "H3: max-ceiling shrink 112 -> 32 succeeds");
    check(plan.adopt_handover == 1u && plan.given_count == 112u &&
              plan.total_chunks == 112u && plan.desktop_chunks == 112u &&
              plan.video_chunks == 0u,
          "H3: max-ceiling 112 chunks adopted without exceeding AGXW_G17_PRIMARY_CHUNKS_MAX");
    check(agxw_plan_g17_primary_pool_handover(
              8192u, 0, 48u, slot_chunks, max_chunks, video_pages, slot_chunks, &plan) == 0,
          "H3: video-disabled handover (hc=48, desired=32+0) succeeds");
    check(plan.adopt_handover == 1u && plan.given_count == 48u &&
              plan.total_chunks == 48u && plan.desktop_chunks == 48u &&
              plan.video_chunks == 0u,
          "H3: video-disabled handover keeps all 48 chunks without orphaning 16");

    /* H4: Out-of-bounds handover count (> max_chunks) refused cleanly. */
    check(agxw_plan_g17_primary_pool_handover(
              8192u, 1, 113u, slot_chunks, max_chunks, video_pages, slot_chunks, &plan) == 0,
          "H4: hc > max_chunks falls back to fresh allocation without overrun");
    check(plan.adopt_handover == 0u && plan.adopt_slots == 0u &&
              plan.given_count == 0u && plan.desktop_chunks == 32u &&
              plan.video_chunks == 16u && plan.total_chunks == 48u,
          "H4: hc == 113 rejected, fresh 32+16 planned");

    /* H6: Growth OOM during desktop expansion gracefully falls back to given_count. */
    total_chunks = 64u;
    video_chunks = 16u;
    free_from = 0u;
    check(agxw_g17_primary_pool_handle_alloc_oom(
              40u, 48u, 32u, &total_chunks, &video_chunks, &free_from) == 1,
          "H6: desktop growth OOM at chunk 40 after hc=32 recovers gracefully");
    check(free_from == 32u && total_chunks == 32u && video_chunks == 0u,
          "H6: frees [32,40) only, keeps all 32 handed-over chunks, clears video share");

    /* H5: Video-share OOM after desktop already grown keeps full desktop. */
    total_chunks = 64u;
    video_chunks = 16u;
    free_from = 0u;
    check(agxw_g17_primary_pool_handle_alloc_oom(
              52u, 48u, 32u, &total_chunks, &video_chunks, &free_from) == 1,
          "H5: video OOM at chunk 52 after desktop=48 recovers gracefully");
    check(free_from == 48u && total_chunks == 48u && video_chunks == 0u,
          "H5: frees [48,52) only, keeps full 48 desktop chunks, clears video share");

    /* H5b: Video-share OOM when given_count > desktop_chunks never orphans handed-over chunks. */
    total_chunks = 48u;
    video_chunks = 16u;
    free_from = 0u;
    check(agxw_g17_primary_pool_handle_alloc_oom(
              44u, 32u, 40u, &total_chunks, &video_chunks, &free_from) == 1,
          "H5: video OOM with given_count > desktop_chunks preserves all given_count");
    check(free_from == 40u && total_chunks == 40u && video_chunks == 0u,
          "H5: frees [40,44) only, keeps all 40 handed-over chunks");

    /* H7: Unrecoverable cases: no handover desktop OOM, tiny handover (< 16 chunks),
     * or NULL handed-over slot (failed_chunk < given_count). */
    total_chunks = 48u;
    video_chunks = 16u;
    free_from = 0u;
    check(agxw_g17_primary_pool_handle_alloc_oom(
              20u, 32u, 0u, &total_chunks, &video_chunks, &free_from) == 0,
          "H7: fresh desktop OOM without handover is unrecoverable");
    check(agxw_g17_primary_pool_handle_alloc_oom(
              14u, 32u, 8u, &total_chunks, &video_chunks, &free_from) == 0,
          "H7: OOM with undersized handover (< 16 chunks / 64 MiB) is unrecoverable");
    check(agxw_g17_primary_pool_handle_alloc_oom(
              10u, 32u, 32u, &total_chunks, &video_chunks, &free_from) == 0,
          "H7: NULL handed-over pointer (failed_chunk < given_count) is unrecoverable");
}

int main(void)
{
    test_native_page_span();
    test_native_page_cover();
    test_shadow_copy_epoch();
    test_shadow_page_digest_16k();
    test_vulkan_bo();
    test_allocation_policy();
    test_sparse_shadow_policy();
    test_sparse_shadow_lifecycle();
    test_resource_ownership();
    test_scanout_donor_adoption();
    test_malformed_requests();
    test_standard_readiness();
    test_legacy_v6_placement();
    test_g17_local_placement();
    test_g17_primary_pool_sizing();
    test_g17_primary_pool_handover();

    printf("agxw-memory: OK (%d checks)\n", g_checks);
    return 0;
}
