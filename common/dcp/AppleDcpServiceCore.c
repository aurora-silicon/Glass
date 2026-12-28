/* SPDX-License-Identifier: MIT */
#include "AppleDcpServiceCore.h"

#include <string.h>

#define DCP_PARSE_HEADER 0xd3u
#define DCP_TYPE_DICTIONARY 1u
#define DCP_TYPE_ARRAY 2u
#define DCP_TYPE_INT64 4u
#define DCP_TYPE_STRING 9u
#define DCP_TYPE_BLOB 10u
#define DCP_TYPE_BOOL 11u

struct parser {
    const uint8_t *bytes;
    size_t length;
    size_t position;
};

struct tag {
    uint32_t size;
    uint8_t type;
};

static uint16_t get_u16le(const uint8_t *bytes)
{
    return (uint16_t)bytes[0] | (uint16_t)((uint16_t)bytes[1] << 8);
}

static uint32_t get_u32le(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static uint64_t get_u64le(const uint8_t *bytes)
{
    uint64_t value = 0;
    unsigned int index;

    for (index = 0; index < 8; index++) {
        value |= (uint64_t)bytes[index] << (index * 8u);
    }
    return value;
}

static const uint8_t *take(struct parser *parser, size_t count)
{
    const uint8_t *result;

    if (parser->position > parser->length ||
        count > parser->length - parser->position) {
        return NULL;
    }
    result = parser->bytes + parser->position;
    parser->position += count;
    return result;
}

static int parse_tag(struct parser *parser, struct tag *tag)
{
    const uint8_t *bytes;
    uint32_t raw;

    if (parser->position > SIZE_MAX - 3u) {
        return -1;
    }
    parser->position = (parser->position + 3u) & ~(size_t)3u;
    if (parser->position > parser->length) {
        return -1;
    }
    bytes = take(parser, 4);
    if (bytes == NULL) {
        return -1;
    }
    raw = get_u32le(bytes);
    if (((raw >> 29) & 3u) != 0) {
        return -1;
    }
    tag->size = raw & 0x00ffffffu;
    tag->type = (uint8_t)((raw >> 24) & 0x1fu);
    return 0;
}

static int skip_value(struct parser *parser, unsigned int depth)
{
    struct tag tag;
    uint32_t index;

    if (depth >= ASI_DCP_SERVICE_MAX_DEPTH ||
        parse_tag(parser, &tag) != 0) {
        return -1;
    }
    switch (tag.type) {
    case DCP_TYPE_DICTIONARY:
        for (index = 0; index < tag.size; index++) {
            if (skip_value(parser, depth + 1u) != 0 ||
                skip_value(parser, depth + 1u) != 0) {
                return -1;
            }
        }
        return 0;
    case DCP_TYPE_ARRAY:
        for (index = 0; index < tag.size; index++) {
            if (skip_value(parser, depth + 1u) != 0) {
                return -1;
            }
        }
        return 0;
    case DCP_TYPE_INT64:
        return take(parser, 8) == NULL ? -1 : 0;
    case DCP_TYPE_STRING:
    case DCP_TYPE_BLOB:
        return take(parser, tag.size) == NULL ? -1 : 0;
    case DCP_TYPE_BOOL:
        return 0;
    default:
        return -1;
    }
}

static int parse_string(struct parser *parser, char *output,
                        size_t output_size)
{
    struct tag tag;
    const uint8_t *bytes;

    if (parse_tag(parser, &tag) != 0 || tag.type != DCP_TYPE_STRING ||
        tag.size == 0 || tag.size >= output_size) {
        return -1;
    }
    bytes = take(parser, tag.size);
    if (bytes == NULL || memchr(bytes, 0, tag.size) != NULL) {
        return -1;
    }
    memcpy(output, bytes, tag.size);
    output[tag.size] = '\0';
    return 0;
}

static int parse_int64(struct parser *parser, int64_t *value)
{
    struct tag tag;
    const uint8_t *bytes;

    if (parse_tag(parser, &tag) != 0 || tag.type != DCP_TYPE_INT64) {
        return -1;
    }
    bytes = take(parser, 8);
    if (bytes == NULL) {
        return -1;
    }
    *value = (int64_t)get_u64le(bytes);
    return 0;
}

static int parse_properties(
    const uint8_t *bytes, size_t length,
    struct asi_dcp_service_announcement *announcement)
{
    struct parser parser;
    struct tag dictionary;
    const uint8_t *header;
    uint32_t index;
    int got_name = 0;
    int got_class = 0;
    int got_unit = 0;

    parser.bytes = bytes;
    parser.length = length;
    parser.position = 0;
    header = take(&parser, 4);
    if (header == NULL || get_u32le(header) != DCP_PARSE_HEADER ||
        parse_tag(&parser, &dictionary) != 0 ||
        dictionary.type != DCP_TYPE_DICTIONARY) {
        return -1;
    }
    for (index = 0; index < dictionary.size; index++) {
        char key[ASI_DCP_SERVICE_NAME_SIZE];

        if (parse_string(&parser, key, sizeof(key)) != 0) {
            return -1;
        }
        if (strcmp(key, "EPICName") == 0) {
            if (got_name || parse_string(&parser, announcement->name,
                                         sizeof(announcement->name)) != 0) {
                return -1;
            }
            got_name = 1;
        } else if (strcmp(key, "EPICProviderClass") == 0) {
            if (got_class ||
                parse_string(&parser, announcement->provider_class,
                             sizeof(announcement->provider_class)) != 0) {
                return -1;
            }
            got_class = 1;
        } else if (strcmp(key, "EPICUnit") == 0) {
            if (got_unit || parse_int64(&parser, &announcement->unit) != 0) {
                return -1;
            }
            got_unit = 1;
        } else if (skip_value(&parser, 0) != 0) {
            return -1;
        }
    }
    return got_name && got_class && got_unit ? 0 : -1;
}

static int copy_legacy_name(const uint8_t *bytes, char *output)
{
    size_t length = 0;

    while (length < 32u && bytes[length] != 0) {
        length++;
    }
    if (length == 0 || length == 32u) {
        return -1;
    }
    memcpy(output, bytes, length);
    output[length] = '\0';
    return 0;
}

int asi_dcp_service_announcement_parse(
    const uint8_t *payload, size_t payload_size,
    struct asi_dcp_service_announcement *announcement)
{
    uint32_t sub_length;
    uint8_t category;
    uint16_t subtype;
    const uint8_t *announce;
    size_t properties_size;

    if (payload == NULL || announcement == NULL) {
        return ASI_DCP_SERVICE_ERR_ARGUMENT;
    }
    if (payload_size < NTASI_EPIC_HDR_SIZE + NTASI_EPIC_SUB_HDR_SIZE + 32u) {
        return ASI_DCP_SERVICE_ERR_RANGE;
    }
    if (payload[offsetof(struct ntasi_epic_hdr, version)] != 2u ||
        payload[NTASI_EPIC_HDR_SIZE +
                offsetof(struct ntasi_epic_sub_hdr, version)] != 4u) {
        return ASI_DCP_SERVICE_ERR_WIRE;
    }
    sub_length = get_u32le(
        payload + NTASI_EPIC_HDR_SIZE +
        offsetof(struct ntasi_epic_sub_hdr, length));
    category = payload[NTASI_EPIC_HDR_SIZE +
                       offsetof(struct ntasi_epic_sub_hdr, category)];
    subtype = get_u16le(
        payload + NTASI_EPIC_HDR_SIZE +
        offsetof(struct ntasi_epic_sub_hdr, type));
    if (category != NTASI_EPIC_CAT_REPORT ||
        subtype != ASI_DCP_EPIC_SUBTYPE_ANNOUNCE || sub_length < 32u ||
        sub_length > payload_size - NTASI_EPIC_HDR_SIZE -
                         NTASI_EPIC_SUB_HDR_SIZE) {
        return ASI_DCP_SERVICE_ERR_WIRE;
    }
    memset(announcement, 0, sizeof(*announcement));
    announcement->sequence = get_u16le(
        payload + NTASI_EPIC_HDR_SIZE +
        offsetof(struct ntasi_epic_sub_hdr, seq));
    announce = payload + NTASI_EPIC_HDR_SIZE + NTASI_EPIC_SUB_HDR_SIZE;
    properties_size = sub_length - 32u;
    if (properties_size <= 36u) {
        if (copy_legacy_name(announce, announcement->name) != 0) {
            return ASI_DCP_SERVICE_ERR_PROPERTIES;
        }
        memcpy(announcement->provider_class, announcement->name,
               sizeof(announcement->provider_class));
        return ASI_DCP_SERVICE_OK;
    }
    if (parse_properties(announce + 32u, properties_size, announcement) != 0) {
        return ASI_DCP_SERVICE_ERR_PROPERTIES;
    }
    return ASI_DCP_SERVICE_OK;
}
