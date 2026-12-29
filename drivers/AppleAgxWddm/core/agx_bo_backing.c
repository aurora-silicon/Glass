/* SPDX-License-Identifier: MIT */
#include "agx_bo_backing.h"

#include <limits.h>

static int
validate_group(const uint64_t *Pfns, size_t First, size_t PagesPerUat,
               uint32_t HostPageShift, uint32_t PaBits, uint64_t *OutPa)
{
    uint64_t firstPfn = Pfns[First];
    uint64_t firstPa;
    uint64_t lastPa;

    if (firstPfn > (UINT64_MAX >> HostPageShift))
        return NTASI_AGX_BO_BACKING_ERR_RANGE;
    firstPa = firstPfn << HostPageShift;
    if ((firstPa & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0)
        return NTASI_AGX_BO_BACKING_ERR_LAYOUT;
    if (firstPa > UINT64_MAX - (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u))
        return NTASI_AGX_BO_BACKING_ERR_RANGE;
    lastPa = firstPa + (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
    if (PaBits < 64u && (lastPa >> PaBits) != 0)
        return NTASI_AGX_BO_BACKING_ERR_RANGE;

    for (size_t page = 1; page < PagesPerUat; page++) {
        if (firstPfn > UINT64_MAX - page ||
            Pfns[First + page] != firstPfn + page)
            return NTASI_AGX_BO_BACKING_ERR_LAYOUT;
    }
    *OutPa = firstPa;
    return NTASI_AGX_BO_BACKING_OK;
}

int
ntasi_agx_bo_pfns_to_uat_pages(const uint64_t *Pfns, size_t PfnCount,
                               uint32_t HostPageShift, uint32_t PaBits,
                               uint64_t *UatPages, size_t UatPageCapacity,
                               size_t *OutUatPageCount)
{
    size_t pagesPerUat;
    size_t uatPageCount;
    uint64_t ignored;

    if (Pfns == NULL || UatPages == NULL || OutUatPageCount == NULL ||
        HostPageShift >= 64u || HostPageShift > NTASI_AGX_BO_UAT_PAGE_SHIFT ||
        PaBits == 0 || PaBits > 64u)
        return NTASI_AGX_BO_BACKING_ERR_ARGUMENT;
    pagesPerUat = (size_t)1u <<
                  (NTASI_AGX_BO_UAT_PAGE_SHIFT - HostPageShift);
    if (PfnCount == 0 || (PfnCount % pagesPerUat) != 0)
        return NTASI_AGX_BO_BACKING_ERR_LAYOUT;
    uatPageCount = PfnCount / pagesPerUat;
    if (uatPageCount > UatPageCapacity)
        return NTASI_AGX_BO_BACKING_ERR_ARGUMENT;

    /* Validate the entire vector before exposing any partial output. */
    for (size_t page = 0; page < uatPageCount; page++) {
        int rc = validate_group(Pfns, page * pagesPerUat, pagesPerUat,
                                HostPageShift, PaBits, &ignored);
        if (rc != NTASI_AGX_BO_BACKING_OK)
            return rc;
    }
    for (size_t page = 0; page < uatPageCount; page++) {
        (void)validate_group(Pfns, page * pagesPerUat, pagesPerUat,
                             HostPageShift, PaBits, &UatPages[page]);
    }
    *OutUatPageCount = uatPageCount;
    return NTASI_AGX_BO_BACKING_OK;
}

int
ntasi_agx_bo_shadow_bind(struct ntasi_agx_bo_shadow_page *Page,
                         const uint64_t *SourcePa, size_t SourceCount,
                         uint32_t HostPageShift, uint32_t PaBits)
{
    struct ntasi_agx_bo_shadow_page next = {0};
    uint64_t host_page_size;
    size_t expected_count;
    size_t index;

    if (Page == NULL || SourcePa == NULL || HostPageShift >= 64u ||
        HostPageShift > NTASI_AGX_BO_UAT_PAGE_SHIFT || PaBits == 0u ||
        PaBits > 64u)
        return NTASI_AGX_BO_BACKING_ERR_ARGUMENT;
    host_page_size = UINT64_C(1) << HostPageShift;
    expected_count = (size_t)1u <<
                     (NTASI_AGX_BO_UAT_PAGE_SHIFT - HostPageShift);
    if (SourceCount != expected_count ||
        SourceCount > NTASI_AGX_BO_SHADOW_MAX_SUBPAGES)
        return NTASI_AGX_BO_BACKING_ERR_LAYOUT;
    for (index = 0u; index < SourceCount; index++) {
        uint64_t pa = SourcePa[index];

        if (pa == 0u || (pa & (host_page_size - 1u)) != 0u)
            return NTASI_AGX_BO_BACKING_ERR_LAYOUT;
        if (pa > UINT64_MAX - (host_page_size - 1u) ||
            (PaBits < 64u &&
             ((pa + host_page_size - 1u) >> PaBits) != 0u))
            return NTASI_AGX_BO_BACKING_ERR_RANGE;
        next.source_pa[index] = pa;
    }
    next.source_count = (uint8_t)SourceCount;
    next.bound = 1u;
    next.gpu_dirty = Page->gpu_dirty;
    next.cpu_authoritative = Page->cpu_authoritative;
    if (Page->gpu_dirty != 0u) {
        if (Page->bound == 0u || Page->source_count != next.source_count)
            return NTASI_AGX_BO_BACKING_ERR_DIRTY;
        for (index = 0u; index < SourceCount; index++) {
            if (Page->source_pa[index] != next.source_pa[index])
                return NTASI_AGX_BO_BACKING_ERR_DIRTY;
        }
    }
    *Page = next;
    return NTASI_AGX_BO_BACKING_OK;
}

int
ntasi_agx_bo_shadow_unbind(struct ntasi_agx_bo_shadow_page *Page)
{
    struct ntasi_agx_bo_shadow_page zero = {0};

    if (Page == NULL)
        return NTASI_AGX_BO_BACKING_ERR_ARGUMENT;
    if (Page->gpu_dirty != 0u)
        return NTASI_AGX_BO_BACKING_ERR_DIRTY;
    *Page = zero;
    return NTASI_AGX_BO_BACKING_OK;
}

int
ntasi_agx_bo_shadow_mark_gpu_dirty(struct ntasi_agx_bo_shadow_page *Page)
{
    if (Page == NULL || Page->bound == 0u || Page->source_count == 0u ||
        Page->cpu_authoritative != 0u)
        return NTASI_AGX_BO_BACKING_ERR_ARGUMENT;
    Page->gpu_dirty = 1u;
    return NTASI_AGX_BO_BACKING_OK;
}

int
ntasi_agx_bo_shadow_mark_cpu_authoritative(
    struct ntasi_agx_bo_shadow_page *Page)
{
    if (Page == NULL || Page->bound == 0u || Page->source_count == 0u ||
        Page->gpu_dirty != 0u)
        return NTASI_AGX_BO_BACKING_ERR_ARGUMENT;
    Page->cpu_authoritative = 1u;
    return NTASI_AGX_BO_BACKING_OK;
}

int
ntasi_agx_bo_shadow_complete_copy_out(
    struct ntasi_agx_bo_shadow_page *Page)
{
    if (Page == NULL || Page->bound == 0u || Page->gpu_dirty == 0u)
        return NTASI_AGX_BO_BACKING_ERR_ARGUMENT;
    Page->gpu_dirty = 0u;
    return NTASI_AGX_BO_BACKING_OK;
}
