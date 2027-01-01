/* SPDX-License-Identifier: MIT */
/*
 * A new driver takes over the page tables an earlier driver left in the DART
 * (ntasi_dart_handoff_adopt_table). What can go wrong, written down first:
 *
 *  A1 the root slot is empty, or holds another table than the caller mapped;
 *  A2 the root entry has bits this core never writes: not our table;
 *  A3 a leaf is damaged (not valid, other flags): refuse, change nothing;
 *  A4 a page in use is given out again: the used bits must come from the leaves;
 *  A5 the same table for two windows, or a window that is already owned;
 *  A6 bad arguments: no runtime, window out of range, unaligned addresses;
 *  A7 the takeover writes to the tables or flushes: the device is running;
 *  A8 after it, map, unmap and detach must work as for the first driver;
 *  A9 a lookup of a page nobody mapped, or outside of the range.
 */
#include "../AppleDartHandoffCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x)                                                            \
    do {                                                                    \
        if (!(x)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);    \
            exit(1);                                                        \
        }                                                                   \
    } while (0)

#define ENTRIES NTASI_DART_HANDOFF_TABLE_ENTRIES
#define PAGE ((uint64_t)NTASI_DART_PAGE_SIZE)
#define WINDOW NTASI_DART_HANDOFF_WINDOW_SIZE
#define BASE UINT64_C(0x10010000000)
#define LENGTH (8u * WINDOW)
#define TABLES 10u
#define TABLE_PA UINT64_C(0x880000000) /* fits the T8020 leaf, too */

struct dart {
    uint64_t root[ENTRIES];
    uint64_t table[TABLES][ENTRIES];
    int used[TABLES];
    unsigned barriers, flushes, released;
};

static int allocate_table(void *opaque, uint64_t **cpu, uint64_t *physical)
{
    struct dart *d = opaque;
    unsigned i;

    for (i = 0; i < TABLES; i++) {
        if (!d->used[i]) {
            d->used[i] = 1;
            *cpu = d->table[i];
            *physical = TABLE_PA + i * PAGE;
            return 0;
        }
    }
    return -1;
}

static void release_table(void *opaque, uint64_t *cpu, uint64_t physical)
{
    struct dart *d = opaque;
    const unsigned i = (unsigned)((physical - TABLE_PA) / PAGE);

    CHECK(i < TABLES && d->used[i] && cpu == d->table[i]);
    d->used[i] = 0;
    d->released++;
}

static void barrier(void *opaque)
{
    ((struct dart *)opaque)->barriers++;
}

static int invalidate(void *opaque)
{
    ((struct dart *)opaque)->flushes++;
    return 0;
}

static const struct ntasi_dart_handoff_ops ops = {
    allocate_table, release_table, barrier, invalidate,
};

static void init(struct ntasi_dart_handoff_runtime *r, struct dart *d,
                 const struct ntasi_dart_params *params)
{
    uint64_t *roots[1] = { d->root };
    const uint64_t base = params == &ntasi_dart_params_t8020
                              ? UINT64_C(0x10000000) : BASE;

    CHECK(ntasi_dart_handoff_init_with_params(r, roots, base, LENGTH, &ops, d,
                                              params) == NTASI_DART_HANDOFF_OK);
}

static int adopt_all(struct ntasi_dart_handoff_runtime *r, struct dart *d)
{
    size_t window;

    for (window = 0; window < r->window_count; window++) {
        uint64_t physical = 1;
        int rc = ntasi_dart_handoff_table_address(r, window, &physical);

        CHECK(rc == NTASI_DART_HANDOFF_OK);
        if (physical == 0)
            continue;
        rc = ntasi_dart_handoff_adopt_table(
            r, window, d->table[(physical - TABLE_PA) / PAGE], physical);
        if (rc != NTASI_DART_HANDOFF_OK)
            return rc;
    }
    return NTASI_DART_HANDOFF_OK;
}

/* The runtime a second driver builds is the one the first driver had (A4, A7, A8). */
static void test_takeover(const struct ntasi_dart_params *params)
{
    static struct ntasi_dart_handoff_runtime first, second;
    static struct dart d, before;
    static uint64_t pages[ENTRIES + 7u];
    uint64_t small, large, gone, again, physical;
    unsigned i;

    memset(&d, 0, sizeof(d));
    init(&first, &d, params);
    for (i = 0; i < ENTRIES + 7u; i++)
        pages[i] = UINT64_C(0x10100000000) + (i ^ 1u) * 3u * PAGE;
    if (params == &ntasi_dart_params_t8020) {
        for (i = 0; i < ENTRIES + 7u; i++)
            pages[i] = UINT64_C(0x800000000) + (i ^ 1u) * 3u * PAGE;
    }
    CHECK(ntasi_dart_handoff_map_pages(&first, pages, 3u, &small) == 0);
    CHECK(ntasi_dart_handoff_map_pages(&first, pages, 5u, &gone) == 0);
    CHECK(ntasi_dart_handoff_map_pages(&first, pages, ENTRIES + 7u, &large) == 0);
    CHECK(ntasi_dart_handoff_unmap(&first, gone, 5u * PAGE) == 0);

    before = d;
    init(&second, &d, params);
    CHECK(adopt_all(&second, &d) == NTASI_DART_HANDOFF_OK);
    CHECK(memcmp(&before, &d, sizeof(d)) == 0);
    CHECK(memcmp(&first, &second, sizeof(first)) == 0);

    for (i = 0; i < 3u; i++) {
        CHECK(ntasi_dart_handoff_lookup(&second, small + i * PAGE, &physical) == 0);
        CHECK(physical == pages[i]);
    }
    for (i = 0; i < ENTRIES + 7u; i++) {
        CHECK(ntasi_dart_handoff_lookup(&second, large + i * PAGE, &physical) == 0);
        CHECK(physical == pages[i]);
    }
    /* A9 */
    CHECK(ntasi_dart_handoff_lookup(&second, gone, &physical) ==
          NTASI_DART_HANDOFF_ERR_STATE);
    CHECK(ntasi_dart_handoff_lookup(&second, small + 1u, &physical) ==
          NTASI_DART_HANDOFF_ERR_ALIGN);
    CHECK(ntasi_dart_handoff_lookup(&second, second.iova_base - PAGE, &physical) ==
          NTASI_DART_HANDOFF_ERR_RANGE);
    CHECK(ntasi_dart_handoff_lookup(&second, second.iova_base + LENGTH, &physical) ==
          NTASI_DART_HANDOFF_ERR_RANGE);
    CHECK(ntasi_dart_handoff_lookup(&second, second.iova_base + LENGTH - PAGE,
                                    &physical) == NTASI_DART_HANDOFF_ERR_STATE);
    CHECK(ntasi_dart_handoff_lookup(&second, small, NULL) ==
          NTASI_DART_HANDOFF_ERR_ARGUMENT);

    /* The hole is given out again, what is in use is not. */
    CHECK(ntasi_dart_handoff_map_pages(&second, pages, 5u, &again) == 0);
    CHECK(again == gone);
    CHECK(ntasi_dart_handoff_map_pages(&second, pages, 1u, &again) == 0);
    CHECK(again == large + (ENTRIES + 7u) * PAGE);
    CHECK(ntasi_dart_handoff_unmap(&second, again, PAGE) == 0);
    CHECK(ntasi_dart_handoff_unmap(&second, gone, 5u * PAGE) == 0);
    CHECK(ntasi_dart_handoff_unmap(&second, small, 3u * PAGE) == 0);
    CHECK(ntasi_dart_handoff_unmap(&second, large, (ENTRIES + 7u) * PAGE) == 0);
    CHECK(ntasi_dart_handoff_detach(&second) == 0);
    for (i = 0; i < ENTRIES; i++)
        CHECK(d.root[i] == 0);
    CHECK(d.released == 2u);
}

/* Refusals leave the runtime as it was (A1, A2, A3, A5, A6). */
static void test_refusals(void)
{
    static struct ntasi_dart_handoff_runtime first, second, untouched;
    static struct dart d;
    static uint64_t pages[ENTRIES + 1u];
    uint64_t iova, physical, saved;
    uint64_t *root;
    unsigned i;

    memset(&d, 0, sizeof(d));
    init(&first, &d, &ntasi_dart_params_t8110);
    for (i = 0; i <= ENTRIES; i++)
        pages[i] = UINT64_C(0x10100000000) + i * PAGE;
    CHECK(ntasi_dart_handoff_map_pages(&first, pages, ENTRIES + 1u, &iova) == 0);
    init(&second, &d, &ntasi_dart_params_t8110);
    untouched = second;
    root = &d.root[second.tables[0].root_index];

#define REFUSED(want, window, cpu, pa)                                       \
    do {                                                                     \
        CHECK(ntasi_dart_handoff_adopt_table(&second, window, cpu, pa) ==    \
              (want));                                                       \
        CHECK(memcmp(&second, &untouched, sizeof(second)) == 0);             \
    } while (0)

    /* A6 */
    CHECK(ntasi_dart_handoff_adopt_table(NULL, 0, d.table[0], TABLE_PA) ==
          NTASI_DART_HANDOFF_ERR_ARGUMENT);
    CHECK(ntasi_dart_handoff_table_address(NULL, 0, &physical) ==
          NTASI_DART_HANDOFF_ERR_ARGUMENT);
    CHECK(ntasi_dart_handoff_table_address(&second, 0, NULL) ==
          NTASI_DART_HANDOFF_ERR_ARGUMENT);
    CHECK(ntasi_dart_handoff_table_address(&second, 8u, &physical) ==
          NTASI_DART_HANDOFF_ERR_RANGE);
    REFUSED(NTASI_DART_HANDOFF_ERR_ARGUMENT, 0, NULL, TABLE_PA);
    REFUSED(NTASI_DART_HANDOFF_ERR_RANGE, 8u, d.table[0], TABLE_PA);
    REFUSED(NTASI_DART_HANDOFF_ERR_ALIGN, 0,
            (uint64_t *)(void *)((uint8_t *)d.table[0] + 4), TABLE_PA);
    REFUSED(NTASI_DART_HANDOFF_ERR_ALIGN, 0, d.table[0], TABLE_PA + 8u);
    second.initialized = untouched.initialized = 0;
    REFUSED(NTASI_DART_HANDOFF_ERR_STATE, 0, d.table[0], TABLE_PA);
    CHECK(ntasi_dart_handoff_table_address(&second, 0, &physical) ==
          NTASI_DART_HANDOFF_ERR_STATE);
    CHECK(ntasi_dart_handoff_lookup(&second, iova, &physical) ==
          NTASI_DART_HANDOFF_ERR_STATE);
    second.initialized = untouched.initialized = 1;

    /* A1: another table, an empty slot */
    REFUSED(NTASI_DART_HANDOFF_ERR_STATE, 0, d.table[1], TABLE_PA + PAGE);
    REFUSED(NTASI_DART_HANDOFF_ERR_STATE, 2u, d.table[2], TABLE_PA + 2u * PAGE);
    /* A2: bits this core does not write; a slot that is not valid */
    saved = *root;
    *root = saved | (UINT64_C(1) << 50);
    REFUSED(NTASI_DART_HANDOFF_ERR_STATE, 0, d.table[0], TABLE_PA);
    CHECK(ntasi_dart_handoff_table_address(&second, 0, &physical) ==
          NTASI_DART_HANDOFF_ERR_STATE);
    *root = saved & ~NTASI_DART_PTE_VALID;
    REFUSED(NTASI_DART_HANDOFF_ERR_STATE, 0, d.table[0], TABLE_PA);
    CHECK(ntasi_dart_handoff_table_address(&second, 0, &physical) ==
          NTASI_DART_HANDOFF_ERR_STATE);
    *root = saved;
    /* A3: the last leaf is damaged */
    saved = d.table[0][ENTRIES - 1u];
    d.table[0][ENTRIES - 1u] = saved & ~NTASI_DART_PTE_VALID;
    REFUSED(NTASI_DART_HANDOFF_ERR_STATE, 0, d.table[0], TABLE_PA);
    d.table[0][ENTRIES - 1u] = saved | (UINT64_C(1) << 55);
    REFUSED(NTASI_DART_HANDOFF_ERR_STATE, 0, d.table[0], TABLE_PA);
    d.table[0][ENTRIES - 1u] = saved;
    /* A5: twice, and one table for two windows */
    CHECK(ntasi_dart_handoff_adopt_table(&second, 0, d.table[0], TABLE_PA) == 0);
    untouched = second;
    REFUSED(NTASI_DART_HANDOFF_ERR_STATE, 0, d.table[0], TABLE_PA);
    saved = root[1];
    root[1] = root[0];
    REFUSED(NTASI_DART_HANDOFF_ERR_STATE, 1u, d.table[0], TABLE_PA);
    root[1] = saved;
    CHECK(ntasi_dart_handoff_adopt_table(&second, 1u, d.table[1], TABLE_PA + PAGE) == 0);
    CHECK(memcmp(&first, &second, sizeof(first)) == 0);
#undef REFUSED
}

int main(void)
{
    test_takeover(&ntasi_dart_params_t8110);
    test_takeover(&ntasi_dart_params_t6000);
    test_takeover(&ntasi_dart_params_t8020);
    test_refusals();
    puts("AppleDartHandoffAdopt: PASS");
    return 0;
}
