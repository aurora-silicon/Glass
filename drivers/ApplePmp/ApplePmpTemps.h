/* SPDX-License-Identifier: MIT */
/*
 * The die temperatures the PMP firmware measures, one sensor per CPU core and more, much faster than
 * the smoothed SMC values. The firmware keeps one record per sensor in its SRAM. Read only.
 *
 * The ADT (temp-sensor) names the sensors. The firmware's array has them in the same order, in lower
 * case. Where the array is changes with the firmware, so it is searched.
 *
 * What can go wrong, and the rule against it:
 *  T-1  The ADT has no such table, or in another form. Then there are no sensors.
 *  T-2  The firmware fills the array some time after its start. The search is repeated.
 *  T-3  A name stands in SRAM a second time, or by chance. An array counts only when more than half
 *       of the names follow in step, and only when there is no second one. A firmware that leaves out
 *       the last sensors of the ADT is no reason to lose the others.
 *  T-4  The search holds up other users of the PMP. One step looks at a small part of the SRAM only.
 *  T-5  A record changes while it is read. It is read until it is the same twice, else no value.
 *  T-6  A sensor the firmware leaves unused, or a value out of range, looks like a temperature. Such a
 *       sensor has no value and does not count for the hottest one.
 *  T-7  The PMP was started anew (hibernation). The caller begins from the start: ..._init().
 *  T-8  The record is no longer where it was found. Its name is checked with every value.
 */
#ifndef APPLE_PMP_TEMPS_H_
#define APPLE_PMP_TEMPS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define APPLE_PMP_TEMPS_MAX        32u
#define APPLE_PMP_TEMP_NAME_BYTES  8u

struct apple_pmp_temps_ops {
    void *ctx;
    uint32_t (*read32)(void *ctx, uint32_t offset);
};

struct apple_pmp_temps {
    struct apple_pmp_temps_ops ops;
    uint32_t sram_size;
    uint32_t count;                 /* Sensors the ADT names, 0: none (T-1) */
    char     name[APPLE_PMP_TEMPS_MAX][APPLE_PMP_TEMP_NAME_BYTES];  /* As in the ADT, 0-terminated */
    uint32_t array;                 /* SRAM offset of the first record, 0: not found */
    uint32_t records;               /* Records in the array, at most count */
    uint32_t cursor;                /* Next offset to look at, 0: a new pass begins */
    uint32_t candidate;             /* Array found in this pass, and its records */
    uint32_t candidate_records;
    uint32_t candidates;
    uint32_t passes;                /* Complete passes without one array */
};

struct apple_pmp_temps_sample {
    uint32_t valid_mask;            /* Bit i: milli_c[i] is a temperature */
    int32_t  milli_c[APPLE_PMP_TEMPS_MAX];
    uint32_t hottest;               /* Index; only with valid_mask != 0 */
};

/* Take the sensors' names from the ADT property and forget any earlier array. */
void apple_pmp_temps_init(struct apple_pmp_temps *temps, const struct apple_pmp_temps_ops *ops,
                          uint32_t sram_size, const uint8_t *prop, uint32_t prop_bytes);

/* Look at up to max_bytes more of the SRAM. True at the end of a pass, found or not. */
bool apple_pmp_temps_search(struct apple_pmp_temps *temps, uint32_t max_bytes);

/* False when the array is not known or no sensor has a value. */
bool apple_pmp_temps_read(const struct apple_pmp_temps *temps, struct apple_pmp_temps_sample *out);

#endif /* APPLE_PMP_TEMPS_H_ */
