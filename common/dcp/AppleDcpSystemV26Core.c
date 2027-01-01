/* SPDX-License-Identifier: MIT */
/* Message layouts from the MIT option of the Asahi Linux DCP driver
 * (afk.c, afk.h, systemep.c, parser.c at e50ba38). */
#include "AppleDcpSystemV26Core.h"

#include <string.h>

#define EPIC_TYPE_NOTIFY 0u
#define EPIC_TYPE_REPLY 4u
#define EPIC_CAT_REPORT 0x00u
#define EPIC_SUBTYPE_ANNOUNCE_H17P 0x11u
#define EPIC_SUBTYPE_STD_SERVICE 0xc0u

#define DCP_PARSE_HEADER 0xd3u
#define DCP_TYPE_DICTIONARY 1u
#define DCP_TYPE_ARRAY 2u
#define DCP_TYPE_INT64 4u
#define DCP_TYPE_STRING 9u
#define DCP_TYPE_BLOB 10u
#define DCP_TYPE_BOOL 11u
#define DCP_PARSE_MAX_DEPTH 8u

struct cursor {
    const uint8_t *data;
    size_t len;
    size_t pos;
};

struct tag {
    uint32_t size;
    uint32_t type;
};

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

static const uint8_t *take(struct cursor *c, size_t count)
{
    const uint8_t *p;

    if (c->pos > c->len || count > c->len - c->pos)
        return NULL;
    p = c->data + c->pos;
    c->pos += count;
    return p;
}

/* parser.c parse_tag(): 4-byte aligned {size:24, type:5, padding:2, last:1}. */
static int read_tag(struct cursor *c, struct tag *t)
{
    const uint8_t *p;
    uint32_t v;

    c->pos = (c->pos + 3u) & ~(size_t)3u;
    p = take(c, 4);
    if (p == NULL)
        return -1;
    v = get32(p);
    if (((v >> 29) & 3u) != 0)
        return -1;
    t->size = v & 0xffffffu;
    t->type = (v >> 24) & 0x1fu;
    return 0;
}

static int h17g_skip_value(struct cursor *c, unsigned depth)
{
    struct tag t;
    uint32_t count;

    if (depth >= DCP_PARSE_MAX_DEPTH || read_tag(c, &t) != 0)
        return -1;
    switch (t.type) {
    case DCP_TYPE_DICTIONARY:
    case DCP_TYPE_ARRAY:
        count = t.type == DCP_TYPE_DICTIONARY ? t.size * 2u : t.size;
        for (uint32_t i = 0; i < count; i++) {
            if (h17g_skip_value(c, depth + 1u) != 0)
                return -1;
        }
        return 0;
    case DCP_TYPE_INT64:
        return take(c, 8) != NULL ? 0 : -1;
    case DCP_TYPE_STRING:
    case DCP_TYPE_BLOB:
        return take(c, t.size) != NULL ? 0 : -1;
    case DCP_TYPE_BOOL:
        return 0;
    default:
        return -1;
    }
}

/* A string's bytes may or may not include the terminating NUL. */
static int read_string(struct cursor *c, const uint8_t **s, size_t *n)
{
    struct tag t;

    if (read_tag(c, &t) != 0 || t.type != DCP_TYPE_STRING)
        return -1;
    *s = take(c, t.size);
    if (*s == NULL)
        return -1;
    *n = t.size;
    while (*n != 0 && (*s)[*n - 1u] == 0)
        (*n)--;
    return 0;
}

static int read_int(struct cursor *c, int64_t *v)
{
    struct tag t;
    const uint8_t *p;

    if (read_tag(c, &t) != 0 || t.type != DCP_TYPE_INT64)
        return -1;
    p = take(c, 8);
    if (p == NULL)
        return -1;
    *v = (int64_t)((uint64_t)get32(p) | (uint64_t)get32(p + 4) << 32);
    return 0;
}

static int str_is(const uint8_t *s, size_t n, const char *want)
{
    size_t w = strlen(want);
    return n == w && memcmp(s, want, w) == 0;
}

/* parser.c parse_system_log_mnits(): every key read, unknown values
 * skipped; valid only with the Display event and all three numbers. */
static int parse_mnits(const uint8_t *data, size_t size,
                       struct asi_dcp_h17g_system_msg *msg)
{
    struct cursor c = {data, size, 0};
    const uint8_t *p = take(&c, 4);
    struct tag dict;
    int64_t mnits = -1, idac = -1, timestamp = -1;
    int display = 0;

    if (p == NULL || get32(p) != DCP_PARSE_HEADER || read_tag(&c, &dict) != 0 ||
        dict.type != DCP_TYPE_DICTIONARY)
        return -1;
    for (uint32_t i = 0; i < dict.size; i++) {
        const uint8_t *key;
        size_t key_len;
        int rc;

        if (read_string(&c, &key, &key_len) != 0)
            return -1;
        if (str_is(key, key_len, "mNits")) {
            rc = read_int(&c, &mnits);
        } else if (str_is(key, key_len, "iDAC")) {
            rc = read_int(&c, &idac);
        } else if (str_is(key, key_len, "timestamp")) {
            rc = read_int(&c, &timestamp);
        } else if (str_is(key, key_len, "logEvent")) {
            const uint8_t *v;
            size_t v_len;

            rc = read_string(&c, &v, &v_len);
            if (rc == 0)
                display = str_is(v, v_len, "Display (Event Forward)");
        } else {
            rc = h17g_skip_value(&c, 1);
        }
        if (rc != 0)
            return -1;
    }
    if (!display || mnits < 0 || idac < 0 || timestamp < 0 ||
        mnits > (int64_t)UINT32_MAX)
        return -1;
    msg->millinits = (uint32_t)mnits;
    msg->idac = idac;
    msg->timestamp = timestamp;
    return 0;
}

int asi_dcp_h17g_system_parse(uint32_t type, const uint8_t *data, size_t size,
                              struct asi_dcp_h17g_system_msg *msg)
{
    const uint8_t *payload;
    size_t payload_size;

    if (data == NULL || msg == NULL)
        return ASI_DCP_H17G_SYSTEM_ERR_ARGUMENT;
    memset(msg, 0, sizeof(*msg));
    if (size < ASI_DCP_H17G_EPIC_HEADER_SIZE)
        return ASI_DCP_H17G_SYSTEM_ERR_SHORT;
    msg->channel = (uint16_t)(data[2] | data[3] << 8);
    msg->subtype = data[16];
    msg->category = data[17];
    payload = data + ASI_DCP_H17G_EPIC_HEADER_SIZE;
    payload_size = size - ASI_DCP_H17G_EPIC_HEADER_SIZE;

    if ((type == EPIC_TYPE_NOTIFY || type == EPIC_TYPE_REPLY) &&
        msg->category == EPIC_CAT_REPORT &&
        msg->subtype == EPIC_SUBTYPE_ANNOUNCE_H17P) {
        size_t n = 0;

        if (payload_size < ASI_DCP_H17G_SERVICE_NAME_SIZE)
            return ASI_DCP_H17G_SYSTEM_ERR_SHORT;
        while (n < ASI_DCP_H17G_SERVICE_NAME_SIZE && payload[n] != 0)
            n++;
        memcpy(msg->name, payload, n);
        msg->name[n] = 0;
        msg->kind = ASI_DCP_H17G_SYSTEM_ANNOUNCE;
        return ASI_DCP_H17G_SYSTEM_OK;
    }
    if (type == EPIC_TYPE_NOTIFY && msg->category == EPIC_CAT_REPORT &&
        msg->subtype == EPIC_SUBTYPE_STD_SERVICE &&
        parse_mnits(payload, payload_size, msg) == 0)
        msg->kind = ASI_DCP_H17G_SYSTEM_MNITS;
    return ASI_DCP_H17G_SYSTEM_OK;
}
