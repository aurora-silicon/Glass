/* SPDX-License-Identifier: MIT */
/*
 * Range build, item 3: drives our T8110 range invalidate
 * (AppleDartT8110HandoffMmioCore.c) for the ranges given on stdin, one
 * "first last" pair of hex DVAs per line, sid 0, and prints every register
 * write as "w <offset> <value>" and the barrier as "b". The check script
 * prints Linux e50ba38's writes for the same ranges in the same format and
 * compares the two texts.
 */
#include "../../../drivers/AppleDart/AppleDartT8110HandoffMmioCore.h"

#include <inttypes.h>
#include <stdio.h>

static int rd(void *context, uint32_t offset, uint32_t *value)
{
    (void)context;
    (void)offset;
    *value = 0; /* TLB_CMD never busy */
    return 0;
}

static int wr(void *context, uint32_t offset, uint32_t value)
{
    (void)context;
    printf("w 0x%" PRIx32 " 0x%" PRIx32 "\n", offset, value);
    return 0;
}

static int barrier(void *context)
{
    (void)context;
    printf("b\n");
    return 0;
}

int main(void)
{
    static const struct ntasi_dart_t8110_handoff_mmio_io io = {NULL, rd, wr,
                                                               barrier};
    uint64_t first, last;
    uint32_t reads;

    while (scanf("%" SCNx64 " %" SCNx64, &first, &last) == 2) {
        if (ntasi_dart_t8110_handoff_invalidate_range(&io, 0, first, last,
                                                      2000u, &reads) != 0) {
            printf("refused 0x%" PRIx64 " 0x%" PRIx64 "\n", first, last);
        }
    }
    return 0;
}
