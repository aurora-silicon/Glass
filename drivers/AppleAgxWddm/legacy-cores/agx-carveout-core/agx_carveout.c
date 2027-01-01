/* SPDX-License-Identifier: MIT */
#include "agx_carveout.h"

/* True when [start, start+length) wraps or is empty. */
static bool range_malformed(uint64_t start, uint64_t length)
{
    if (length == 0)
        return true;
    return start > UINT64_MAX - length;
}

/*
 * Overlap of two non-empty, non-wrapping ranges. Adjacency is NOT overlap: a
 * carveout ending exactly where OS memory begins is fine, and treating it as a
 * conflict would reject a correctly reserved region.
 */
static bool ranges_overlap(uint64_t a_start, uint64_t a_length,
                           uint64_t b_start, uint64_t b_length,
                           uint64_t *out_start, uint64_t *out_length)
{
    uint64_t a_end = a_start + a_length; /* callers guarantee no wrap */
    uint64_t b_end = b_start + b_length;
    uint64_t lo = a_start > b_start ? a_start : b_start;
    uint64_t hi = a_end < b_end ? a_end : b_end;

    if (lo >= hi)
        return false;
    if (out_start != NULL)
        *out_start = lo;
    if (out_length != NULL)
        *out_length = hi - lo;
    return true;
}

int ntasi_agx_carveout_classify(
    const struct ntasi_agx_carveout_range *carveout,
    const struct ntasi_agx_carveout_range *os_ranges, size_t os_count,
    enum ntasi_agx_carveout_verdict *out_verdict,
    struct ntasi_agx_carveout_conflict *out_conflict)
{
    if (carveout == NULL || out_verdict == NULL)
        return NTASI_AGX_CARVEOUT_ERR_ARGUMENT;
    if (os_ranges == NULL && os_count != 0)
        return NTASI_AGX_CARVEOUT_ERR_ARGUMENT;

    if (range_malformed(carveout->start, carveout->length) ||
        (carveout->start & (NTASI_AGX_CARVEOUT_PAGE_SIZE - 1u)) != 0 ||
        (carveout->length & (NTASI_AGX_CARVEOUT_PAGE_SIZE - 1u)) != 0) {
        *out_verdict = NTASI_AGX_CARVEOUT_VERDICT_MALFORMED;
        return NTASI_AGX_CARVEOUT_OK;
    }

    /*
     * No OS ranges means MmGetPhysicalMemoryRanges failed or returned nothing.
     * A safety check that could not run is not a pass.
     */
    if (os_count == 0) {
        *out_verdict = NTASI_AGX_CARVEOUT_VERDICT_UNVERIFIABLE;
        return NTASI_AGX_CARVEOUT_OK;
    }

    for (size_t index = 0; index < os_count; index++) {
        uint64_t conflict_start;
        uint64_t conflict_length;

        /* A malformed OS entry cannot be reasoned about. Skip it rather than
         * letting arithmetic on it decide safety; a genuinely conflicting
         * well-formed entry will still be found. */
        if (range_malformed(os_ranges[index].start, os_ranges[index].length))
            continue;
        if (!ranges_overlap(carveout->start, carveout->length,
                            os_ranges[index].start, os_ranges[index].length,
                            &conflict_start, &conflict_length))
            continue;
        *out_verdict = NTASI_AGX_CARVEOUT_VERDICT_OS_OWNED;
        if (out_conflict != NULL) {
            out_conflict->start = conflict_start;
            out_conflict->length = conflict_length;
            out_conflict->os_range_index = index;
        }
        return NTASI_AGX_CARVEOUT_OK;
    }

    *out_verdict = NTASI_AGX_CARVEOUT_VERDICT_RESERVED;
    return NTASI_AGX_CARVEOUT_OK;
}

int ntasi_agx_carveout_classify_all(
    const struct ntasi_agx_carveout_range *carveouts, size_t count,
    const struct ntasi_agx_carveout_range *os_ranges, size_t os_count,
    enum ntasi_agx_carveout_verdict *out_verdicts, size_t *out_first_unsafe)
{
    size_t first_unsafe;

    if (out_first_unsafe == NULL)
        return NTASI_AGX_CARVEOUT_ERR_ARGUMENT;
    if (count != 0 && (carveouts == NULL || out_verdicts == NULL))
        return NTASI_AGX_CARVEOUT_ERR_ARGUMENT;
    if (os_ranges == NULL && os_count != 0)
        return NTASI_AGX_CARVEOUT_ERR_ARGUMENT;

    first_unsafe = count;
    for (size_t index = 0; index < count; index++) {
        enum ntasi_agx_carveout_verdict verdict;
        int rc = ntasi_agx_carveout_classify(&carveouts[index], os_ranges,
                                             os_count, &verdict, NULL);

        if (rc != NTASI_AGX_CARVEOUT_OK)
            return rc;
        out_verdicts[index] = verdict;
        if (!ntasi_agx_carveout_verdict_is_safe(verdict) &&
            first_unsafe == count)
            first_unsafe = index;
    }
    *out_first_unsafe = first_unsafe;
    return NTASI_AGX_CARVEOUT_OK;
}

bool ntasi_agx_carveout_verdict_is_safe(
    enum ntasi_agx_carveout_verdict verdict)
{
    return verdict == NTASI_AGX_CARVEOUT_VERDICT_RESERVED;
}

const char *ntasi_agx_carveout_verdict_name(
    enum ntasi_agx_carveout_verdict verdict)
{
    switch (verdict) {
    case NTASI_AGX_CARVEOUT_VERDICT_RESERVED:
        return "reserved";
    case NTASI_AGX_CARVEOUT_VERDICT_OS_OWNED:
        return "os-owned-dram";
    case NTASI_AGX_CARVEOUT_VERDICT_MALFORMED:
        return "malformed";
    case NTASI_AGX_CARVEOUT_VERDICT_UNVERIFIABLE:
        return "unverifiable";
    default:
        return "unknown";
    }
}
