/* SPDX-License-Identifier: MIT */
#ifndef AGXW_HANDOVER_H
#define AGXW_HANDOVER_H

/*
 * Updating the running graphics driver without a restart: the decisions that
 * need no kernel. Failure list: ../FAILURE-MODES-live-update.md (U1-U21).
 *
 * AGXW_HANDOVER_VERSION names the layout and the meaning of everything one
 * driver leaves for the next. AppleAgxWddm.inx writes the same number as
 * AgxwHandoverVersion. Raise both when a structure that is handed over changes,
 * or when a field starts to mean something else;
 * tests/AppleAgxWddmHandoverLayoutTests.py fails until that is done.
 */

#include <stddef.h>
#include <stdint.h>

#define AGXW_HANDOVER_MAGIC   UINT32_C(0x4f485841) /* 'AXHO' */
#define AGXW_HANDOVER_VERSION 4u
#define AGXW_HANDOVER_SIZES   12u

/* The record starts with this. `sizes` are those of the structures behind the
 * record's pointers, in an order both drivers share (U4, U13). */
struct agxw_handover_header {
    uint32_t crc; /* over everything behind it, `size` bytes in all */
    uint32_t magic;
    uint32_t version;
    uint32_t size;
    uint32_t sizes[AGXW_HANDOVER_SIZES];
};

/* Fills the header and the checksum of a finished record. */
void agxw_handover_seal(void *record, uint32_t size, const uint32_t sizes[AGXW_HANDOVER_SIZES]);
/* 1 if `record`, of which `size` bytes can be read, is a whole record of ours. */
int agxw_handover_check(const void *record, uint32_t size,
                        const uint32_t sizes[AGXW_HANDOVER_SIZES]);

/* What a query-remove is about, from three paths and a number. */
enum agxw_handover_update {
    AGXW_HANDOVER_UPDATE_OK = 0,
    AGXW_HANDOVER_UPDATE_SAME_IMAGE, /* U1: no other driver follows */
    AGXW_HANDOVER_UPDATE_VERSION,    /* U2 */
    AGXW_HANDOVER_UPDATE_STALE,      /* U3: the values belong to another package */
    AGXW_HANDOVER_UPDATE_PATH        /* a path is missing or has no folder */
};
/* own: the image that runs; service: the image the service names now; named:
 * AgxwHandoverImage; version: AgxwHandoverVersion. UTF-16, NUL-terminated within
 * `chars` units. Paths are compared by their last folder and file name: one
 * comes as \SystemRoot\..., the other with a drive letter. */
int agxw_handover_update_wanted(const uint16_t *own, const uint16_t *service,
                                const uint16_t *named, size_t chars, uint32_t version);

/* The first aligned 8-byte value in [low, high) within `bytes` of `base`, as an
 * offset; SIZE_MAX if there is none (U11). */
size_t agxw_handover_find_pointer(const void *base, size_t bytes, uint64_t low, uint64_t high);

#endif
