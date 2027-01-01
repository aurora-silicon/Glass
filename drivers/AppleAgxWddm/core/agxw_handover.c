/* SPDX-License-Identifier: MIT */
#include "agxw_handover.h"

#include <string.h>

static uint32_t crc32(const uint8_t *p, size_t size)
{
    uint32_t crc = UINT32_C(0xffffffff);

    while (size-- != 0u) {
        crc ^= *p++;
        for (int bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (UINT32_C(0xedb88320) & (0u - (crc & 1u)));
    }
    return ~crc;
}

static uint32_t record_crc(const void *record, uint32_t size)
{
    return crc32((const uint8_t *)record + sizeof(uint32_t), size - sizeof(uint32_t));
}

void agxw_handover_seal(void *record, uint32_t size, const uint32_t sizes[AGXW_HANDOVER_SIZES])
{
    struct agxw_handover_header *h = record;

    h->magic = AGXW_HANDOVER_MAGIC;
    h->version = AGXW_HANDOVER_VERSION;
    h->size = size;
    memcpy(h->sizes, sizes, sizeof(h->sizes));
    h->crc = record_crc(record, size);
}

int agxw_handover_check(const void *record, uint32_t size,
                        const uint32_t sizes[AGXW_HANDOVER_SIZES])
{
    const struct agxw_handover_header *h = record;

    return record != NULL && size >= sizeof(*h) && h->magic == AGXW_HANDOVER_MAGIC &&
           h->version == AGXW_HANDOVER_VERSION && h->size == size &&
           memcmp(h->sizes, sizes, sizeof(h->sizes)) == 0 && h->crc == record_crc(record, size);
}

static uint16_t fold(uint16_t c)
{
    return c >= 'A' && c <= 'Z' ? (uint16_t)(c + ('a' - 'A')) : c;
}

/* Where "folder\file" starts, and where it ends; 0 if the path has none. */
static int path_tail(const uint16_t *path, size_t chars, size_t *start, size_t *end)
{
    size_t length = 0, cuts = 0;

    if (path == NULL)
        return 0;
    while (length < chars && path[length] != 0u)
        length++;
    if (length == chars || length == 0u || path[length - 1u] == '\\')
        return 0;
    *end = length;
    while (length != 0u) {
        if (path[length - 1u] == '\\' && ++cuts == 2u) {
            *start = length;
            return path[length] != '\\'; /* an empty folder name */
        }
        length--;
    }
    return 0;
}

static int same_tail(const uint16_t *a, const uint16_t *b, size_t chars, int *same)
{
    size_t as, ae, bs, be;

    if (!path_tail(a, chars, &as, &ae) || !path_tail(b, chars, &bs, &be))
        return 0;
    *same = ae - as == be - bs;
    for (; *same && as < ae; as++, bs++)
        *same = fold(a[as]) == fold(b[bs]);
    return 1;
}

int agxw_handover_update_wanted(const uint16_t *own, const uint16_t *service,
                                const uint16_t *named, size_t chars, uint32_t version)
{
    int same = 0;

    if (!same_tail(own, service, chars, &same))
        return AGXW_HANDOVER_UPDATE_PATH;
    if (same)
        return AGXW_HANDOVER_UPDATE_SAME_IMAGE;
    if (version != AGXW_HANDOVER_VERSION)
        return AGXW_HANDOVER_UPDATE_VERSION;
    if (!same_tail(named, service, chars, &same))
        return AGXW_HANDOVER_UPDATE_PATH;
    return same ? AGXW_HANDOVER_UPDATE_OK : AGXW_HANDOVER_UPDATE_STALE;
}

size_t agxw_handover_find_pointer(const void *base, size_t bytes, uint64_t low, uint64_t high)
{
    const uint8_t *p = base;

    for (size_t at = 0; at + sizeof(uint64_t) <= bytes; at += sizeof(uint64_t)) {
        uint64_t value;

        memcpy(&value, p + at, sizeof(value));
        if (value >= low && value < high)
            return at;
    }
    return SIZE_MAX;
}
