/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_CARVEOUT_H
#define NTASI_AGX_CARVEOUT_H

/*
 * Fail-closed gate for the GPU's DRAM-backed ACPI resources.
 *
 * ---------------------------------------------------------------------------
 * WHY THIS EXISTS
 * ---------------------------------------------------------------------------
 * AppleAgxGpu's `_CRS` publishes eight memory descriptors in a fixed order
 * (agx-resource-core/agx_resource.h). Only the first two are real MMIO:
 *
 *   0 ASC             0x4_06400000 +0x40000     MMIO
 *   1 SGX             0x4_04000000 +0x1000000   MMIO
 *   2 uat_ttbs        ~0x103_FFFB8000 +0x4000     *** SYSTEM DRAM ***
 *   3 uat_pagetables  ~0x103_FFF78000 +0x40000    *** SYSTEM DRAM ***
 *   4 uat_handoff     ~0x103_FFF70000 +0x4000     *** SYSTEM DRAM ***
 *   5 hw_data_a       ~0x103_DB294000 +0x8000     *** SYSTEM DRAM ***
 *   6 hw_data_b       ~0x103_DB290000 +0x4000     *** SYSTEM DRAM ***
 *   7 globals         ~0x103_DB278000 +0x18000    *** SYSTEM DRAM ***
 *
 * Descriptors 2..7 are ordinary DRAM that firmware is supposed to have carved
 * out of the OS's usable memory. On the J414s boot chain that is only
 * *partially* true, and the shortfall is documented on the firmware side:
 *
 *   - Mu reserves ONLY uat_ttbs / uat_pagetables / uat_handoff, from the live
 *     ADT, via `gDS->AddMemorySpace(EfiGcdMemoryTypeReserved, ...)`, and that
 *     reservation is explicitly non-fatal/"documentation only"
 *     (AcpiPlatformDxe/AcpiPlatform.c, NtasiResolveAndReserveGpuCarveouts).
 *   - Mu reserves hw_data_a / hw_data_b / globals NOT AT ALL. It calls
 *     `NtasiLogGpuHandoffDataGap()` and logs that they "have no known live
 *     source; not reserved". There is no ADT property for them, and m1n1's
 *     `dt_set_gpu()` never runs on this chainload path.
 *
 * So the KMD can be handed three descriptors naming DRAM that Windows' memory
 * manager legitimately owns and may already have allocated. Mapping them with
 * MmMapIoSpaceEx would then:
 *
 *   1. create a second, non-cacheable mapping of a page the OS also maps
 *      cacheable -- an architecturally unpredictable mismatched-attribute
 *      alias on AArch64; and
 *   2. hand live OS memory to the GPU firmware as its private data region,
 *      which DMAs into it. That is silent, unbounded kernel corruption.
 *
 * This is the same class of bug that already cost the firmware workstream two
 * boots: a hardcoded hw_data_a range computed to [0x103db2953cc,
 * 0x103db29c000) which *contained Mu's own live SP_EL1* (0x103db29ba10),
 * producing ESR 0x82000007 with ELR=FAR=0x200 and zero UART output. It was
 * moved out of PEI for exactly that reason. The Windows side must not repeat
 * it, so this core refuses to let the driver map DRAM the OS still owns.
 *
 * ---------------------------------------------------------------------------
 * THE TEST
 * ---------------------------------------------------------------------------
 * Windows exposes the physical ranges its memory manager manages via
 * MmGetPhysicalMemoryRanges(). A range that firmware properly reserved does
 * NOT appear there. Therefore:
 *
 *   carveout intersects an OS-managed range  ==>  it was NOT reserved
 *                                            ==>  refuse, loudly
 *
 * The verdict is deliberately per-descriptor so the driver can report exactly
 * which carveout is unreserved -- that string is the actionable bug report for
 * the firmware workstream, and is far more useful than a generic failure.
 *
 * An empty OS-range list is treated as UNVERIFIABLE rather than "everything is
 * safe": it means the query failed, and a failed safety query must never read
 * as a pass.
 *
 * This core is pure: no MMIO, WDF, allocation, or Windows dependency.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* UAT granule; every carveout must be a whole number of these. */
#define NTASI_AGX_CARVEOUT_PAGE_SIZE UINT64_C(0x4000)

enum ntasi_agx_carveout_result {
    NTASI_AGX_CARVEOUT_OK = 0,
    NTASI_AGX_CARVEOUT_ERR_ARGUMENT = -1,
};

enum ntasi_agx_carveout_verdict {
    /* Outside every OS-managed range: firmware really did reserve it. */
    NTASI_AGX_CARVEOUT_VERDICT_RESERVED = 0,
    /* Intersects OS-managed DRAM: firmware did not reserve it. Refuse. */
    NTASI_AGX_CARVEOUT_VERDICT_OS_OWNED = 1,
    /* Zero length, misaligned, or address-space wrapping. Refuse. */
    NTASI_AGX_CARVEOUT_VERDICT_MALFORMED = 2,
    /* The OS-range list was empty, so nothing could be proven. Refuse. */
    NTASI_AGX_CARVEOUT_VERDICT_UNVERIFIABLE = 3,
};

struct ntasi_agx_carveout_range {
    uint64_t start;
    uint64_t length;
};

struct ntasi_agx_carveout_conflict {
    /* The overlapping sub-range, when the verdict is OS_OWNED. */
    uint64_t start;
    uint64_t length;
    /* Index into the supplied OS-range array. */
    size_t os_range_index;
};

/*
 * Classify one candidate carveout against the OS-managed physical ranges.
 *
 * `os_ranges` may be in any order and need not be sorted or merged.
 * `out_conflict` is written only when the verdict is OS_OWNED; it reports the
 * FIRST overlapping OS range found, which is what the driver logs.
 *
 * Returns ERR_ARGUMENT only for a null carveout/verdict pointer, or a null
 * os_ranges with a non-zero count. Every other condition is expressed as a
 * verdict, so a caller can never mistake "bad input" for "safe".
 */
int ntasi_agx_carveout_classify(
    const struct ntasi_agx_carveout_range *carveout,
    const struct ntasi_agx_carveout_range *os_ranges, size_t os_count,
    enum ntasi_agx_carveout_verdict *out_verdict,
    struct ntasi_agx_carveout_conflict *out_conflict);

/*
 * Classify a whole set of DRAM-backed carveouts.
 *
 * Every entry is classified (the scan does not stop at the first failure), so
 * one boot reports every unreserved region instead of making the firmware
 * workstream iterate one descriptor per boot. `out_verdicts` must have room
 * for `count` entries.
 *
 * `*out_first_unsafe` receives the index of the first non-RESERVED entry, or
 * `count` when every entry is reserved. The return value is OK whenever the
 * arguments were usable; the verdicts carry the safety decision.
 */
int ntasi_agx_carveout_classify_all(
    const struct ntasi_agx_carveout_range *carveouts, size_t count,
    const struct ntasi_agx_carveout_range *os_ranges, size_t os_count,
    enum ntasi_agx_carveout_verdict *out_verdicts, size_t *out_first_unsafe);

/* True only for VERDICT_RESERVED. Every other verdict, including
 * UNVERIFIABLE, must block the mapping. */
bool ntasi_agx_carveout_verdict_is_safe(
    enum ntasi_agx_carveout_verdict verdict);

/* Stable, log-friendly name for a verdict. Never NULL. */
const char *ntasi_agx_carveout_verdict_name(
    enum ntasi_agx_carveout_verdict verdict);

#endif /* NTASI_AGX_CARVEOUT_H */
