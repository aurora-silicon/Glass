/* SPDX-License-Identifier: MIT */
#ifndef IMAGE_POINTERS_H
#define IMAGE_POINTERS_H

/*
 * For the tests of a driver update without a restart: a structure that is
 * handed to the next driver must not point into the image of the last one. In
 * a test that image is the test's own executable, with every function, table
 * and static object the code under test could have stored.
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __APPLE__
#include <mach-o/ldsyms.h>
#include <mach-o/loader.h>

static void image_range(uint64_t *low, uint64_t *high)
{
    const struct mach_header_64 *h = &_mh_execute_header;
    const uint8_t *at = (const uint8_t *)(h + 1);
    uint64_t text = 0, end = 0;

    for (uint32_t i = 0; i < h->ncmds; i++) {
        const struct load_command *c = (const struct load_command *)(const void *)at;

        if (c->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *s =
                (const struct segment_command_64 *)(const void *)at;

            if (strcmp(s->segname, "__TEXT") == 0)
                text = s->vmaddr;
            if (strcmp(s->segname, "__PAGEZERO") != 0 && s->vmaddr + s->vmsize > end)
                end = s->vmaddr + s->vmsize;
        }
        at += c->cmdsize;
    }
    *low = (uint64_t)(uintptr_t)h;
    *high = *low + (end - text);
}
#else
extern const char __executable_start[], _end[];

static void image_range(uint64_t *low, uint64_t *high)
{
    *low = (uint64_t)(uintptr_t)__executable_start;
    *high = (uint64_t)(uintptr_t)_end;
}
#endif

/* Offset of the first aligned word of `base` that points into this executable
 * or into `also` (another object of the last driver, may be NULL); SIZE_MAX if
 * there is none. A structure may point into itself: it stays where it is. */
static size_t image_pointer(const void *base, size_t bytes, const void *also, size_t also_bytes)
{
    const uint64_t self = (uint64_t)(uintptr_t)base, other = (uint64_t)(uintptr_t)also;
    uint64_t low, high;

    image_range(&low, &high);
    for (size_t at = 0; at + sizeof(uint64_t) <= bytes; at += sizeof(uint64_t)) {
        uint64_t v;

        memcpy(&v, (const uint8_t *)base + at, sizeof(v));
        if (v >= self && v < self + bytes)
            continue;
        if ((v >= low && v < high) || (also != NULL && v >= other && v < other + also_bytes))
            return at;
    }
    return SIZE_MAX;
}

#endif
