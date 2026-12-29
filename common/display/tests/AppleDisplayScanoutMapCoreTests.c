/* SPDX-License-Identifier: MIT */
#include "../AppleDisplayScanoutMapCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_IOVA_BASE UINT64_C(0x10010000000)
#define TEST_IOVA_LENGTH \
    (NTASI_DART_HANDOFF_MAX_WINDOWS * NTASI_DART_HANDOFF_WINDOW_SIZE)

#if defined(_MSC_VER)
#define TEST_ALIGN __declspec(align(NTASI_DART_PAGE_SIZE))
#else
#define TEST_ALIGN __attribute__((aligned(NTASI_DART_PAGE_SIZE)))
#endif

struct fixture {
    TEST_ALIGN uint64_t root[NTASI_DART_HANDOFF_TABLE_ENTRIES];
    TEST_ALIGN uint64_t tables[NTASI_DART_HANDOFF_MAX_WINDOWS]
                              [NTASI_DART_HANDOFF_TABLE_ENTRIES];
    uint64_t physical_base;
    size_t next_table;
    size_t allocation_limit;
    unsigned fail_invalidations;
};

static struct fixture dcp_fixture;
static struct fixture disp_fixture;

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-display-scanout-map: FAIL: %s\n", what);
        exit(1);
    }
}

static int allocate_table(void *opaque, uint64_t **cpu_address,
                          uint64_t *physical_address)
{
    struct fixture *fixture = opaque;

    if (fixture->next_table >= fixture->allocation_limit) {
        return -1;
    }
    *cpu_address = fixture->tables[fixture->next_table];
    *physical_address = fixture->physical_base +
                        (uint64_t)fixture->next_table * NTASI_DART_PAGE_SIZE;
    fixture->next_table++;
    return 0;
}

static void release_table(void *opaque, uint64_t *cpu_address,
                          uint64_t physical_address)
{
    (void)opaque;
    check(cpu_address != NULL && physical_address != 0,
          "release table identity");
}

static void barrier(void *opaque)
{
    (void)opaque;
}

static int invalidate(void *opaque)
{
    struct fixture *fixture = opaque;

    if (fixture->fail_invalidations != 0) {
        fixture->fail_invalidations--;
        return -1;
    }
    return 0;
}

static const struct ntasi_dart_handoff_ops ops = {
    allocate_table,
    release_table,
    barrier,
    invalidate,
};

static void initialize_runtime(struct fixture *fixture,
                               struct ntasi_dart_handoff_runtime *runtime,
                               uint64_t physical_base)
{
    uint64_t *roots[NTASI_DART_HANDOFF_ROOT_COUNT] = {fixture->root};

    memset(fixture, 0, sizeof(*fixture));
    fixture->physical_base = physical_base;
    fixture->allocation_limit = NTASI_DART_HANDOFF_MAX_WINDOWS;
    check(ntasi_dart_handoff_init(
              runtime, roots, TEST_IOVA_BASE, TEST_IOVA_LENGTH,
              &ops, fixture) == NTASI_DART_HANDOFF_OK,
          "initialize paired DART runtime");
}

static void initialize_pair(struct ntasi_dart_handoff_runtime *dcp,
                            struct ntasi_dart_handoff_runtime *disp)
{
    initialize_runtime(&dcp_fixture, dcp, UINT64_C(0x180000000));
    initialize_runtime(&disp_fixture, disp, UINT64_C(0x190000000));
}

static void test_common_range_and_release(void)
{
    struct ntasi_dart_handoff_runtime dcp;
    struct ntasi_dart_handoff_runtime disp;
    struct asi_disp_scanout_mapping mapping = {0};
    const uint64_t pages[] = {
        UINT64_C(0x300000000), UINT64_C(0x310000000),
    };

    initialize_pair(&dcp, &disp);
    dcp_fixture.root[dcp.tables[0].root_index] = UINT64_C(0xfeed0001);
    disp_fixture.root[disp.tables[1].root_index] = UINT64_C(0xcafe0001);
    check(asi_disp_scanout_map(&dcp, &disp, pages, 2, &mapping) ==
              ASI_DISP_SCANOUT_MAP_OK,
          "map one surface into both streams");
    check(mapping.ready != 0 && mapping.dcp_owned != 0 &&
              mapping.disp_owned != 0 &&
              mapping.iova == TEST_IOVA_BASE +
                                  2u * NTASI_DART_HANDOFF_WINDOW_SIZE,
          "paired allocator skips either stream's foreign root");
    check(asi_disp_scanout_unmap(&dcp, &disp, &mapping) ==
                  ASI_DISP_SCANOUT_MAP_OK &&
              mapping.iova == 0,
          "release both sides of paired mapping");
    check(ntasi_dart_handoff_detach(&disp) == NTASI_DART_HANDOFF_OK &&
              ntasi_dart_handoff_detach(&dcp) == NTASI_DART_HANDOFF_OK,
          "detach paired runtimes");
}

static void test_second_stream_failure_rolls_back(void)
{
    struct ntasi_dart_handoff_runtime dcp;
    struct ntasi_dart_handoff_runtime disp;
    struct asi_disp_scanout_mapping mapping = {0};
    uint64_t page = UINT64_C(0x320000000);

    initialize_pair(&dcp, &disp);
    disp_fixture.allocation_limit = 0;
    check(asi_disp_scanout_map(&dcp, &disp, &page, 1, &mapping) ==
                  ASI_DISP_SCANOUT_MAP_ERR_DISP &&
              mapping.dcp_owned == 0 && mapping.disp_owned == 0 &&
              ntasi_dart_handoff_range_available(
                  &dcp, TEST_IOVA_BASE, 1) == NTASI_DART_HANDOFF_OK,
          "second-stream allocation failure rolls back first stream");
    check(ntasi_dart_handoff_detach(&disp) == NTASI_DART_HANDOFF_OK &&
              ntasi_dart_handoff_detach(&dcp) == NTASI_DART_HANDOFF_OK,
          "detach after paired rollback");
}

static void test_failed_rollback_retains_ownership(void)
{
    struct ntasi_dart_handoff_runtime dcp;
    struct ntasi_dart_handoff_runtime disp;
    struct asi_disp_scanout_mapping mapping = {0};
    uint64_t page = UINT64_C(0x330000000);

    initialize_pair(&dcp, &disp);
    disp_fixture.fail_invalidations = 2;
    check(asi_disp_scanout_map(&dcp, &disp, &page, 1, &mapping) ==
                  ASI_DISP_SCANOUT_MAP_ERR_RELEASE &&
              mapping.release_pending != 0 &&
              mapping.disp_owned != 0 && mapping.dcp_owned == 0,
          "failed rollback retains only the stale stream ownership");
    check(asi_disp_scanout_unmap(&dcp, &disp, &mapping) ==
                  ASI_DISP_SCANOUT_MAP_OK &&
              ntasi_dart_handoff_detach(&disp) ==
                  NTASI_DART_HANDOFF_OK &&
              ntasi_dart_handoff_detach(&dcp) == NTASI_DART_HANDOFF_OK,
          "retry clears retained paired mapping safely");
}

int main(void)
{
    test_common_range_and_release();
    test_second_stream_failure_rolls_back();
    test_failed_rollback_retains_ownership();
    puts("apple-display-scanout-map: paired DART lifecycle passed");
    return 0;
}
