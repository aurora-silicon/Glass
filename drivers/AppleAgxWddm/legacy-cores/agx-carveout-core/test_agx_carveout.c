/* SPDX-License-Identifier: MIT */
#include "agx_carveout.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

static void check(bool condition, const char *what)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

#define PAGE NTASI_AGX_CARVEOUT_PAGE_SIZE

static enum ntasi_agx_carveout_verdict classify(
    uint64_t start, uint64_t length,
    const struct ntasi_agx_carveout_range *os, size_t os_count,
    struct ntasi_agx_carveout_conflict *conflict)
{
    struct ntasi_agx_carveout_range carveout = {start, length};
    enum ntasi_agx_carveout_verdict verdict =
        NTASI_AGX_CARVEOUT_VERDICT_RESERVED;

    check(ntasi_agx_carveout_classify(&carveout, os, os_count, &verdict,
                                       conflict) == NTASI_AGX_CARVEOUT_OK,
          "classify accepts well-formed arguments");
    return verdict;
}

/*
 * The live J414s numbers. Base/top come from the firmware workstream's own
 * host regression fixture (Mu Tests/test_gpu_reservation_guard.c), so the
 * geometry here is the real machine's, not invented.
 */
#define J414S_RAM_BASE UINT64_C(0x1003e7f0000)
#define J414S_RAM_TOP  UINT64_C(0x103db29c000)

static void test_reserved_carveouts_pass(void)
{
    /* OS owns everything below the top of RAM. The three UAT regions live
     * ABOVE it, which is why Mu can reserve them safely. */
    struct ntasi_agx_carveout_range os[] = {
        {J414S_RAM_BASE, J414S_RAM_TOP - J414S_RAM_BASE},
    };

    check(classify(UINT64_C(0x103fffb8000), 0x4000, os, 1, NULL) ==
              NTASI_AGX_CARVEOUT_VERDICT_RESERVED,
          "uat_ttbs above the OS RAM top is reserved");
    check(classify(UINT64_C(0x103fff78000), 0x40000, os, 1, NULL) ==
              NTASI_AGX_CARVEOUT_VERDICT_RESERVED,
          "uat_pagetables above the OS RAM top is reserved");
    check(classify(UINT64_C(0x103fff70000), 0x4000, os, 1, NULL) ==
              NTASI_AGX_CARVEOUT_VERDICT_RESERVED,
          "uat_handoff above the OS RAM top is reserved");
}

static void test_the_real_hazard(void)
{
    /*
     * The actual bug this core exists to catch. hw_data_a/b/globals are NOT
     * reserved by Mu, and their published addresses sit just BELOW the top of
     * OS RAM -- inside the range Windows manages. Every one must be refused.
     */
    struct ntasi_agx_carveout_range os[] = {
        {J414S_RAM_BASE, J414S_RAM_TOP - J414S_RAM_BASE},
    };
    struct ntasi_agx_carveout_conflict conflict;

    memset(&conflict, 0, sizeof(conflict));
    check(classify(UINT64_C(0x103db294000), 0x8000, os, 1, &conflict) ==
              NTASI_AGX_CARVEOUT_VERDICT_OS_OWNED,
          "unreserved hw_data_a inside OS DRAM is refused");
    check(conflict.start == UINT64_C(0x103db294000) &&
              conflict.length == 0x8000 && conflict.os_range_index == 0,
          "hw_data_a conflict reports the exact overlapping sub-range");

    check(classify(UINT64_C(0x103db290000), 0x4000, os, 1, NULL) ==
              NTASI_AGX_CARVEOUT_VERDICT_OS_OWNED,
          "unreserved hw_data_b inside OS DRAM is refused");
    check(classify(UINT64_C(0x103db278000), 0x18000, os, 1, NULL) ==
              NTASI_AGX_CARVEOUT_VERDICT_OS_OWNED,
          "unreserved globals inside OS DRAM is refused");
}

/*
 * The published hw_data_a descriptor is not merely "inside OS RAM" -- it is the
 * same region that already crashed Mu's PEI, and it ends exactly at the top of
 * OS-managed memory. Verified against the firmware tree:
 *
 *   GPU.asl descriptor 5 publishes [0x103db294000, 0x103db29c000) (16 KiB
 *     aligned, 0x8000 long) as a FIXED, hardcoded address -- not derived from
 *     the live ADT.
 *   NtasiGpuReservationGuard.h:12-19 records SystemMemoryTop = 0x103db29c000,
 *     the earlier computed hw_data_a = [0x103db2953cc, 0x103db29c000), and the
 *     live SP_EL1 observed at 0x103db29ba10 "squarely inside that range".
 *
 * So the published range shares its END with SystemMemoryTop and still contains
 * that stack pointer. Both facts are asserted here: if a future _CRS edit moves
 * hw_data_a somewhere harmless the assertions below stop being meaningful and
 * should be revisited deliberately rather than silently passing.
 */
static void test_hw_data_a_is_exactly_the_pei_crash_region(void)
{
    const uint64_t hw_data_a_base = UINT64_C(0x103db294000);
    const uint64_t hw_data_a_size = UINT64_C(0x8000);
    const uint64_t live_pei_sp = UINT64_C(0x103db29ba10);
    struct ntasi_agx_carveout_range os[] = {
        {J414S_RAM_BASE, J414S_RAM_TOP - J414S_RAM_BASE},
    };
    struct ntasi_agx_carveout_conflict conflict;

    check(hw_data_a_base + hw_data_a_size == J414S_RAM_TOP,
          "published hw_data_a ends exactly at the top of OS-managed RAM");
    check(live_pei_sp >= hw_data_a_base &&
              live_pei_sp < hw_data_a_base + hw_data_a_size,
          "published hw_data_a still contains the observed live PEI SP_EL1");

    /* Ending at the OS RAM top means it lies wholly inside OS memory, so the
     * conflict must cover the descriptor in full -- not just its tail. */
    memset(&conflict, 0, sizeof(conflict));
    check(classify(hw_data_a_base, hw_data_a_size, os, 1, &conflict) ==
              NTASI_AGX_CARVEOUT_VERDICT_OS_OWNED,
          "hw_data_a is refused as OS-owned DRAM");
    check(conflict.start == hw_data_a_base &&
              conflict.length == hw_data_a_size,
          "the whole hw_data_a descriptor conflicts, not merely part of it");
}

static void test_partial_overlap_is_refused(void)
{
    /* A carveout straddling the OS RAM top is still unsafe. */
    struct ntasi_agx_carveout_range os[] = {
        {J414S_RAM_BASE, J414S_RAM_TOP - J414S_RAM_BASE},
    };
    struct ntasi_agx_carveout_conflict conflict;

    memset(&conflict, 0, sizeof(conflict));
    check(classify(J414S_RAM_TOP - PAGE, 2u * PAGE, os, 1, &conflict) ==
              NTASI_AGX_CARVEOUT_VERDICT_OS_OWNED,
          "a carveout straddling the OS RAM top is refused");
    check(conflict.start == J414S_RAM_TOP - PAGE && conflict.length == PAGE,
          "a straddling conflict reports only the overlapping page");
}

static void test_adjacency_is_not_overlap(void)
{
    struct ntasi_agx_carveout_range os[] = {
        {J414S_RAM_BASE, J414S_RAM_TOP - J414S_RAM_BASE},
    };

    check(classify(J414S_RAM_TOP, PAGE, os, 1, NULL) ==
              NTASI_AGX_CARVEOUT_VERDICT_RESERVED,
          "a carveout starting exactly at the OS RAM top does not overlap");
    check(classify(J414S_RAM_BASE - PAGE, PAGE, os, 1, NULL) ==
              NTASI_AGX_CARVEOUT_VERDICT_RESERVED,
          "a carveout ending exactly at the OS RAM base does not overlap");
}

static void test_multiple_os_ranges(void)
{
    /* Real systems report many ranges with firmware holes between them. */
    struct ntasi_agx_carveout_range os[] = {
        {UINT64_C(0x100000000), UINT64_C(0x40000000)},
        {UINT64_C(0x180000000), UINT64_C(0x40000000)},
        {J414S_RAM_BASE, J414S_RAM_TOP - J414S_RAM_BASE},
    };
    struct ntasi_agx_carveout_conflict conflict;

    /* Sits in the hole between range 0 and range 1: genuinely reserved. */
    check(classify(UINT64_C(0x141000000), PAGE, os, 3, NULL) ==
              NTASI_AGX_CARVEOUT_VERDICT_RESERVED,
          "a carveout in a firmware hole between OS ranges is reserved");
    memset(&conflict, 0, sizeof(conflict));
    check(classify(UINT64_C(0x181000000), PAGE, os, 3, &conflict) ==
              NTASI_AGX_CARVEOUT_VERDICT_OS_OWNED,
          "a carveout inside the second OS range is refused");
    check(conflict.os_range_index == 1,
          "the conflicting OS range index is reported");
}

static void test_empty_os_list_is_unverifiable(void)
{
    enum ntasi_agx_carveout_verdict verdict =
        classify(UINT64_C(0x103fffb8000), 0x4000, NULL, 0, NULL);

    check(verdict == NTASI_AGX_CARVEOUT_VERDICT_UNVERIFIABLE,
          "an empty OS-range list is UNVERIFIABLE, never a silent pass");
    check(!ntasi_agx_carveout_verdict_is_safe(verdict),
          "UNVERIFIABLE must block the mapping");
}

static void test_malformed_carveouts(void)
{
    struct ntasi_agx_carveout_range os[] = {{J414S_RAM_BASE, PAGE}};

    check(classify(UINT64_C(0x103fffb8000), 0, os, 1, NULL) ==
              NTASI_AGX_CARVEOUT_VERDICT_MALFORMED,
          "a zero-length carveout is malformed");
    check(classify(UINT64_C(0x103fffb8000) + 1u, PAGE, os, 1, NULL) ==
              NTASI_AGX_CARVEOUT_VERDICT_MALFORMED,
          "a misaligned carveout start is malformed");
    check(classify(UINT64_C(0x103fffb8000), PAGE + 1u, os, 1, NULL) ==
              NTASI_AGX_CARVEOUT_VERDICT_MALFORMED,
          "a misaligned carveout length is malformed");
    check(classify(UINT64_MAX - PAGE + 1u, PAGE * 2u, os, 1, NULL) ==
              NTASI_AGX_CARVEOUT_VERDICT_MALFORMED,
          "a wrapping carveout is malformed");
    /* Malformed is checked before the OS list, so it is reported even when
     * the list is empty -- the more specific diagnosis wins. */
    check(classify(0, 0, NULL, 0, NULL) ==
              NTASI_AGX_CARVEOUT_VERDICT_MALFORMED,
          "malformed is diagnosed ahead of unverifiable");
}

static void test_malformed_os_entry_does_not_mask_a_real_conflict(void)
{
    /* A wrapping OS entry must be skipped, not allowed to short-circuit the
     * scan and hide the genuine conflict that follows it. */
    struct ntasi_agx_carveout_range os[] = {
        {UINT64_MAX - PAGE + 1u, PAGE * 4u},
        {J414S_RAM_BASE, J414S_RAM_TOP - J414S_RAM_BASE},
    };

    check(classify(UINT64_C(0x103db294000), 0x8000, os, 2, NULL) ==
              NTASI_AGX_CARVEOUT_VERDICT_OS_OWNED,
          "a malformed OS entry does not mask a later real conflict");
}

static void test_classify_all(void)
{
    /* The exact published DRAM-backed descriptor set, in _CRS order 2..7. */
    struct ntasi_agx_carveout_range carveouts[] = {
        {UINT64_C(0x103fffb8000), 0x4000},  /* uat_ttbs        */
        {UINT64_C(0x103fff78000), 0x40000}, /* uat_pagetables  */
        {UINT64_C(0x103fff70000), 0x4000},  /* uat_handoff     */
        {UINT64_C(0x103db294000), 0x8000},  /* hw_data_a       */
        {UINT64_C(0x103db290000), 0x4000},  /* hw_data_b       */
        {UINT64_C(0x103db278000), 0x18000}, /* globals         */
    };
    struct ntasi_agx_carveout_range os[] = {
        {J414S_RAM_BASE, J414S_RAM_TOP - J414S_RAM_BASE},
    };
    enum ntasi_agx_carveout_verdict verdicts[6];
    size_t first_unsafe = 0;
    size_t count = sizeof(carveouts) / sizeof(carveouts[0]);

    check(ntasi_agx_carveout_classify_all(carveouts, count, os, 1, verdicts,
                                           &first_unsafe) ==
              NTASI_AGX_CARVEOUT_OK,
          "classify_all accepts the published descriptor set");
    check(verdicts[0] == NTASI_AGX_CARVEOUT_VERDICT_RESERVED &&
              verdicts[1] == NTASI_AGX_CARVEOUT_VERDICT_RESERVED &&
              verdicts[2] == NTASI_AGX_CARVEOUT_VERDICT_RESERVED,
          "the three Mu-reserved UAT regions pass");
    check(verdicts[3] == NTASI_AGX_CARVEOUT_VERDICT_OS_OWNED &&
              verdicts[4] == NTASI_AGX_CARVEOUT_VERDICT_OS_OWNED &&
              verdicts[5] == NTASI_AGX_CARVEOUT_VERDICT_OS_OWNED,
          "all three unreserved m1n1 data regions are refused");
    check(first_unsafe == 3,
          "first_unsafe names hw_data_a, the first unreserved descriptor");

    /* Every entry is classified, so one boot reports the full picture. */
    check(!ntasi_agx_carveout_verdict_is_safe(verdicts[5]),
          "the scan does not stop at the first failure");

    /* The all-reserved case reports count. */
    check(ntasi_agx_carveout_classify_all(carveouts, 3, os, 1, verdicts,
                                           &first_unsafe) ==
              NTASI_AGX_CARVEOUT_OK && first_unsafe == 3,
          "an all-reserved set reports first_unsafe == count");

    /* Zero-length set is legal and trivially safe. */
    check(ntasi_agx_carveout_classify_all(NULL, 0, os, 1, NULL,
                                           &first_unsafe) ==
              NTASI_AGX_CARVEOUT_OK && first_unsafe == 0,
          "an empty carveout set is accepted");
}

static void test_argument_guards(void)
{
    struct ntasi_agx_carveout_range carveout = {J414S_RAM_BASE, PAGE};
    struct ntasi_agx_carveout_range os = {J414S_RAM_BASE, PAGE};
    enum ntasi_agx_carveout_verdict verdict;
    size_t first_unsafe;

    check(ntasi_agx_carveout_classify(NULL, &os, 1, &verdict, NULL) ==
              NTASI_AGX_CARVEOUT_ERR_ARGUMENT,
          "classify rejects a null carveout");
    check(ntasi_agx_carveout_classify(&carveout, &os, 1, NULL, NULL) ==
              NTASI_AGX_CARVEOUT_ERR_ARGUMENT,
          "classify rejects a null verdict pointer");
    check(ntasi_agx_carveout_classify(&carveout, NULL, 1, &verdict, NULL) ==
              NTASI_AGX_CARVEOUT_ERR_ARGUMENT,
          "classify rejects a null OS array with a non-zero count");
    check(ntasi_agx_carveout_classify_all(&carveout, 1, &os, 1, &verdict,
                                           NULL) ==
              NTASI_AGX_CARVEOUT_ERR_ARGUMENT,
          "classify_all rejects a null first_unsafe pointer");
    check(ntasi_agx_carveout_classify_all(NULL, 1, &os, 1, &verdict,
                                           &first_unsafe) ==
              NTASI_AGX_CARVEOUT_ERR_ARGUMENT,
          "classify_all rejects a null carveout array with a non-zero count");
    check(ntasi_agx_carveout_classify_all(&carveout, 1, &os, 1, NULL,
                                           &first_unsafe) ==
              NTASI_AGX_CARVEOUT_ERR_ARGUMENT,
          "classify_all rejects a null verdict array with a non-zero count");

    check(!ntasi_agx_carveout_verdict_is_safe(
              NTASI_AGX_CARVEOUT_VERDICT_OS_OWNED) &&
              !ntasi_agx_carveout_verdict_is_safe(
                  NTASI_AGX_CARVEOUT_VERDICT_MALFORMED) &&
              !ntasi_agx_carveout_verdict_is_safe(
                  NTASI_AGX_CARVEOUT_VERDICT_UNVERIFIABLE) &&
              ntasi_agx_carveout_verdict_is_safe(
                  NTASI_AGX_CARVEOUT_VERDICT_RESERVED),
          "only RESERVED is safe");
    check(strcmp(ntasi_agx_carveout_verdict_name(
                     NTASI_AGX_CARVEOUT_VERDICT_OS_OWNED),
                 "os-owned-dram") == 0 &&
              strcmp(ntasi_agx_carveout_verdict_name(
                         (enum ntasi_agx_carveout_verdict)99), "unknown") == 0,
          "verdict names are stable and total");
}

int main(void)
{
    test_reserved_carveouts_pass();
    test_the_real_hazard();
    test_hw_data_a_is_exactly_the_pei_crash_region();
    test_partial_overlap_is_refused();
    test_adjacency_is_not_overlap();
    test_multiple_os_ranges();
    test_empty_os_list_is_unverifiable();
    test_malformed_carveouts();
    test_malformed_os_entry_does_not_mask_a_real_conflict();
    test_classify_all();
    test_argument_guards();

    if (failures != 0) {
        fprintf(stderr, "agx-carveout: %d check(s) failed\n", failures);
        return EXIT_FAILURE;
    }
    printf("agx-carveout: OS-owned DRAM refusal contract passed\n");
    return EXIT_SUCCESS;
}
