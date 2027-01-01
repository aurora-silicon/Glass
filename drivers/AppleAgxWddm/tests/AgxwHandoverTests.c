/* SPDX-License-Identifier: MIT */
/*
 * The decisions of a driver update without a restart (core/agxw_handover.c).
 * The ways it can fail are ../FAILURE-MODES-live-update.md: U1-U3 (which
 * installs are an update), U11 (a pointer left behind), U13 (a record that is
 * damaged, cut or another driver's).
 */
#include "agxw_handover.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;

#define CHECK(condition)                                                                  \
    do {                                                                                  \
        checks++;                                                                         \
        if (!(condition)) {                                                               \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
            exit(1);                                                                      \
        }                                                                                 \
    } while (0)

#define CHARS 260u

struct record {
    struct agxw_handover_header header;
    uint64_t pointer[5];
};

/* The path as the registry holds it, in a buffer with nothing behind it. */
static uint16_t *path(const char *text, size_t units)
{
    uint16_t *wide = malloc(units * sizeof(*wide));

    CHECK(wide != NULL);
    for (size_t i = 0; i < units; i++) {
        wide[i] = *text != '\0' ? (uint16_t)(unsigned char)*text : 0u;
        text += *text != '\0';
    }
    return wide;
}

static int wanted(const char *own, const char *service, const char *named, uint32_t version)
{
    uint16_t *o = path(own, CHARS), *s = path(service, CHARS), *n = path(named, CHARS);
    const int result = agxw_handover_update_wanted(o, s, n, CHARS, version);

    free(o);
    free(s);
    free(n);
    return result;
}

#define STORE "\\System32\\DriverStore\\FileRepository\\appleagxwddm.inf_arm64_"
#define OLD "\\SystemRoot" STORE "1111\\AppleAgxWddm.sys"
#define NEW "\\SystemRoot" STORE "2222\\AppleAgxWddm.sys"
#define NEW_DRIVE "C:\\Windows" STORE "2222\\AppleAgxWddm.sys"

static void test_which_installs(void)
{
    const uint32_t v = AGXW_HANDOVER_VERSION;
    uint16_t *full, *good;

    /* The service has \SystemRoot, the driver key a drive letter. */
    CHECK(wanted(OLD, NEW, NEW_DRIVE, v) == AGXW_HANDOVER_UPDATE_OK);
    CHECK(wanted(OLD, NEW, "c:\\windows" STORE "2222\\APPLEAGXWDDM.SYS", v) ==
          AGXW_HANDOVER_UPDATE_OK);
    /* U1: disabled, restarted, or the same package once more. */
    CHECK(wanted(OLD, OLD, NEW_DRIVE, v) == AGXW_HANDOVER_UPDATE_SAME_IMAGE);
    CHECK(wanted(NEW_DRIVE, NEW, NEW_DRIVE, v) == AGXW_HANDOVER_UPDATE_SAME_IMAGE);
    CHECK(wanted(OLD, OLD, "", 0u) == AGXW_HANDOVER_UPDATE_SAME_IMAGE);
    /* U2: no value reads as 0. */
    CHECK(wanted(OLD, NEW, NEW_DRIVE, 0u) == AGXW_HANDOVER_UPDATE_VERSION);
    CHECK(wanted(OLD, NEW, NEW_DRIVE, v + 1u) == AGXW_HANDOVER_UPDATE_VERSION);
    /* U3: the values are the running package's, or a third one's. */
    CHECK(wanted(OLD, NEW, OLD, v) == AGXW_HANDOVER_UPDATE_STALE);
    CHECK(wanted(OLD, NEW, "C:\\Windows" STORE "333\\AppleAgxWddm.sys", v) ==
          AGXW_HANDOVER_UPDATE_STALE);
    /* The same folder with another file, the same file in another folder. */
    CHECK(wanted(OLD, NEW, "C:\\Windows" STORE "2222\\AppleAgxWddx.sys", v) ==
          AGXW_HANDOVER_UPDATE_STALE);
    CHECK(wanted(OLD, NEW, "C:\\Windows" STORE "22222\\AppleAgxWddm.sys", v) ==
          AGXW_HANDOVER_UPDATE_STALE);
    CHECK(wanted(OLD, NEW, "C:\\Windows" STORE "2222\\AppleAgxWddm.sy", v) ==
          AGXW_HANDOVER_UPDATE_STALE);
    /* Nothing is guessed from a path that is missing or has no folder. */
    CHECK(wanted("", NEW, NEW_DRIVE, v) == AGXW_HANDOVER_UPDATE_PATH);
    CHECK(wanted(OLD, "", NEW_DRIVE, v) == AGXW_HANDOVER_UPDATE_PATH);
    CHECK(wanted(OLD, NEW, "", v) == AGXW_HANDOVER_UPDATE_PATH);
    CHECK(wanted(OLD, "AppleAgxWddm.sys", NEW_DRIVE, v) == AGXW_HANDOVER_UPDATE_PATH);
    CHECK(wanted(OLD, NEW, "2222\\AppleAgxWddm.sys", v) == AGXW_HANDOVER_UPDATE_PATH);
    CHECK(wanted(OLD, NEW, "C:\\Windows\\", v) == AGXW_HANDOVER_UPDATE_PATH);
    CHECK(wanted(OLD, NEW, "C:\\\\AppleAgxWddm.sys", v) == AGXW_HANDOVER_UPDATE_PATH);
    /* A value without its end: read up to the buffer's, and not used. */
    good = path(NEW, CHARS);
    full = malloc(CHARS * sizeof(*full));
    CHECK(full != NULL);
    for (size_t i = 0; i < CHARS; i++)
        full[i] = i % 8u == 0u ? '\\' : 'a';
    CHECK(agxw_handover_update_wanted(good, full, good, CHARS, v) == AGXW_HANDOVER_UPDATE_PATH);
    CHECK(agxw_handover_update_wanted(full, good, good, CHARS, v) == AGXW_HANDOVER_UPDATE_PATH);
    CHECK(agxw_handover_update_wanted(NULL, good, good, CHARS, v) == AGXW_HANDOVER_UPDATE_PATH);
    free(full);
    free(good);
}

/* The checksum as another driver would write it over its own header. */
static void reseal(struct record *r)
{
    const unsigned char *p = (const unsigned char *)r + sizeof(uint32_t);
    uint32_t crc = UINT32_C(0xffffffff);

    for (size_t i = 0; i < sizeof(*r) - sizeof(uint32_t); i++)
        for (unsigned bit = 0; bit < 8u; bit++) {
            const uint32_t in = (crc ^ (uint32_t)p[i] >> bit) & 1u;

            crc = crc >> 1 ^ (in ? UINT32_C(0xedb88320) : 0u);
        }
    r->header.crc = ~crc;
}

static void test_record(void)
{
    uint32_t sizes[AGXW_HANDOVER_SIZES], other[AGXW_HANDOVER_SIZES];
    struct record *r = calloc(1, sizeof(*r));
    unsigned char *byte = (unsigned char *)r, *little;

    CHECK(r != NULL);
    for (uint32_t i = 0; i < AGXW_HANDOVER_SIZES; i++)
        sizes[i] = 0x100u * (i + 1u);
    for (uint32_t i = 0; i < 5u; i++)
        r->pointer[i] = UINT64_C(0xffff808000000000) + i * 0x4000u;
    CHECK(!agxw_handover_check(r, sizeof(*r), sizes)); /* never finished */
    agxw_handover_seal(r, sizeof(*r), sizes);
    CHECK(agxw_handover_check(r, sizeof(*r), sizes));

    /* U13: one wrong bit anywhere. */
    for (size_t i = 0; i < sizeof(*r); i++)
        for (unsigned bit = 0; bit < 8u; bit++) {
            byte[i] ^= (unsigned char)(1u << bit);
            CHECK(!agxw_handover_check(r, sizeof(*r), sizes));
            byte[i] ^= (unsigned char)(1u << bit);
        }
    /* Whole, but not ours: another kind of record, version or length. */
    reseal(r);
    CHECK(agxw_handover_check(r, sizeof(*r), sizes));
    r->header.magic++;
    reseal(r);
    CHECK(!agxw_handover_check(r, sizeof(*r), sizes));
    r->header.magic--;
    r->header.version++;
    reseal(r);
    CHECK(!agxw_handover_check(r, sizeof(*r), sizes));
    r->header.version--;
    r->header.size += 8u;
    reseal(r);
    CHECK(!agxw_handover_check(r, sizeof(*r), sizes));
    agxw_handover_seal(r, sizeof(*r), sizes);
    /* Cut: shorter than it says, shorter than a header, nothing. */
    CHECK(!agxw_handover_check(r, sizeof(*r) - 8u, sizes));
    CHECK(!agxw_handover_check(r, sizeof(r->header) - 1u, sizes));
    CHECK(!agxw_handover_check(NULL, sizeof(*r), sizes));
    little = calloc(1, 3);
    CHECK(little != NULL && !agxw_handover_check(little, 3, sizes));
    free(little);
    /* A driver whose structures have other sizes, each of them. */
    for (uint32_t i = 0; i < AGXW_HANDOVER_SIZES; i++) {
        memcpy(other, sizes, sizeof(other));
        other[i] += 8u;
        CHECK(!agxw_handover_check(r, sizeof(*r), other));
    }
    CHECK(agxw_handover_check(r, sizeof(*r), sizes));
    free(r);
}

static void test_pointer_search(void)
{
    const uint64_t low = UINT64_C(0xfffff80012340000), high = low + 0x8000u;
    uint64_t *words = calloc(8, sizeof(*words));

    CHECK(words != NULL);
    words[1] = low - 1u;
    words[2] = high;
    CHECK(agxw_handover_find_pointer(words, 64, low, high) == SIZE_MAX);
    words[7] = high - 1u;
    CHECK(agxw_handover_find_pointer(words, 64, low, high) == 56u);
    CHECK(agxw_handover_find_pointer(words, 56, low, high) == SIZE_MAX);
    CHECK(agxw_handover_find_pointer(words, 63, low, high) == SIZE_MAX);
    words[0] = low;
    CHECK(agxw_handover_find_pointer(words, 64, low, high) == 0u);
    /* No region, and no range to search for. */
    CHECK(agxw_handover_find_pointer(NULL, 0, low, high) == SIZE_MAX);
    CHECK(agxw_handover_find_pointer(words, 64, 0, 0) == SIZE_MAX);
    free(words);
}

int main(void)
{
    test_which_installs();
    test_record();
    test_pointer_search();
    printf("hand-over decisions: %u checks passed\n", checks);
    return 0;
}
