/* SPDX-License-Identifier: MIT */
#include "agx_bo_backing.h"

#include <stdio.h>
#include <stdlib.h>

static void
check(int Condition, const char *Message)
{
    if (!Condition) {
        fprintf(stderr, "FAIL: %s\n", Message);
        exit(1);
    }
}

int
main(void)
{
    const uint64_t valid[] = {4, 5, 6, 7, 12, 13, 14, 15};
    const uint64_t misaligned[] = {5, 6, 7, 8};
    const uint64_t scattered[] = {4, 5, 9, 7};
    const uint64_t range[] = {1ull << 36, (1ull << 36) + 1,
                              (1ull << 36) + 2, (1ull << 36) + 3};
    const uint64_t overflow[] = {UINT64_MAX, 0, 1, 2};
    uint64_t output[2] = {0xaaaaaaaaaaaaaaaaull, 0xbbbbbbbbbbbbbbbbull};
    const uint64_t shadow_source[] = {0x1000, 0x9000, 0x1d000, 0x25000};
    const uint64_t shadow_rebind[] = {0x1000, 0x9000, 0x1d000, 0x29000};
    struct ntasi_agx_bo_shadow_page shadow = {0};
    size_t count = 99;

    check(ntasi_agx_bo_pfns_to_uat_pages(valid, 8, 12, 48, output, 2,
                                          &count) ==
              NTASI_AGX_BO_BACKING_OK,
          "two aligned 16-KiB groups");
    check(count == 2 && output[0] == 0x4000 && output[1] == 0xc000,
          "exact UAT physical bases");

    output[0] = 0xaaaaaaaaaaaaaaaaull;
    count = 99;
    check(ntasi_agx_bo_pfns_to_uat_pages(misaligned, 4, 12, 48, output, 1,
                                          &count) ==
              NTASI_AGX_BO_BACKING_ERR_LAYOUT,
          "misaligned group rejected");
    check(output[0] == 0xaaaaaaaaaaaaaaaaull && count == 99,
          "alignment failure is transactional");

    check(ntasi_agx_bo_pfns_to_uat_pages(scattered, 4, 12, 48, output, 1,
                                          &count) ==
              NTASI_AGX_BO_BACKING_ERR_LAYOUT,
          "scattered group rejected");
    check(ntasi_agx_bo_pfns_to_uat_pages(range, 4, 12, 48, output, 1,
                                          &count) ==
              NTASI_AGX_BO_BACKING_ERR_RANGE,
          "physical address above PTE width rejected");
    check(ntasi_agx_bo_pfns_to_uat_pages(valid, 4, 12, 14, output, 1,
                                          &count) ==
              NTASI_AGX_BO_BACKING_ERR_RANGE,
          "whole UAT page must fit physical width");
    check(ntasi_agx_bo_pfns_to_uat_pages(overflow, 4, 12, 64, output, 1,
                                          &count) ==
              NTASI_AGX_BO_BACKING_ERR_RANGE,
          "PFN shift overflow rejected");
    check(ntasi_agx_bo_pfns_to_uat_pages(valid, 7, 12, 48, output, 2,
                                          &count) ==
              NTASI_AGX_BO_BACKING_ERR_LAYOUT,
          "partial UAT group rejected");
    check(ntasi_agx_bo_pfns_to_uat_pages(valid, 8, 12, 48, output, 1,
                                          &count) ==
              NTASI_AGX_BO_BACKING_ERR_ARGUMENT,
          "short output vector rejected");
    check(ntasi_agx_bo_pfns_to_uat_pages(valid, 2, 13, 48, output, 1,
                                          &count) ==
              NTASI_AGX_BO_BACKING_OK &&
              output[0] == 0x8000,
          "8-KiB host pages supported");
    check(ntasi_agx_bo_pfns_to_uat_pages(valid, 1, 14, 48, output, 1,
                                          &count) ==
              NTASI_AGX_BO_BACKING_OK &&
              output[0] == 0x10000,
          "16-KiB host pages supported");

    check(ntasi_agx_bo_shadow_bind(&shadow, shadow_source, 4, 12, 48) ==
                  NTASI_AGX_BO_BACKING_OK &&
              shadow.bound == 1 && shadow.source_count == 4 &&
              shadow.gpu_dirty == 0,
          "four unrelated 4-KiB sources bind one native shadow");
    check(ntasi_agx_bo_shadow_mark_gpu_dirty(&shadow) ==
                  NTASI_AGX_BO_BACKING_OK &&
              shadow.gpu_dirty == 1,
          "GPU visibility marks the bound source dirty");
    check(ntasi_agx_bo_shadow_bind(&shadow, shadow_rebind, 4, 12, 48) ==
              NTASI_AGX_BO_BACKING_ERR_DIRTY,
          "dirty shadow refuses a changed source identity");
    check(shadow.source_pa[3] == shadow_source[3],
          "refused rebind is transactional");
    check(ntasi_agx_bo_shadow_unbind(&shadow) ==
              NTASI_AGX_BO_BACKING_ERR_DIRTY,
          "dirty shadow refuses unbind");
    check(ntasi_agx_bo_shadow_complete_copy_out(&shadow) ==
                  NTASI_AGX_BO_BACKING_OK &&
              ntasi_agx_bo_shadow_bind(
                  &shadow, shadow_rebind, 4, 12, 48) ==
                  NTASI_AGX_BO_BACKING_OK &&
              shadow.source_pa[3] == shadow_rebind[3],
          "copy-out completion permits a later rebind");
    check(ntasi_agx_bo_shadow_unbind(&shadow) ==
                  NTASI_AGX_BO_BACKING_OK &&
              shadow.bound == 0,
          "clean shadow unbinds");
    check(ntasi_agx_bo_shadow_bind(&shadow, shadow_source, 4, 12, 48) ==
                  NTASI_AGX_BO_BACKING_OK &&
              ntasi_agx_bo_shadow_mark_cpu_authoritative(&shadow) ==
                  NTASI_AGX_BO_BACKING_OK &&
              shadow.cpu_authoritative == 1u,
          "CPU-authored executable shadow records its ownership");
    check(ntasi_agx_bo_shadow_mark_gpu_dirty(&shadow) ==
                  NTASI_AGX_BO_BACKING_ERR_ARGUMENT &&
              shadow.gpu_dirty == 0u,
          "CPU-authored executable shadow cannot become GPU dirty");
    check(ntasi_agx_bo_shadow_bind(&shadow, shadow_source, 4, 12, 48) ==
                  NTASI_AGX_BO_BACKING_OK &&
              shadow.cpu_authoritative == 1u,
          "same-source rebind preserves CPU authority");
    check(ntasi_agx_bo_shadow_unbind(&shadow) ==
                  NTASI_AGX_BO_BACKING_OK &&
              shadow.cpu_authoritative == 0u,
          "unbind clears CPU authority with the source identity");
    check(ntasi_agx_bo_shadow_bind(&shadow, shadow_source, 3, 12, 48) ==
              NTASI_AGX_BO_BACKING_ERR_LAYOUT,
          "partial source group is rejected");

    puts("agx_bo_backing: all tests passed");
    return 0;
}
