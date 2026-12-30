/* SPDX-License-Identifier: MIT */
#include "ApplePmpTemps.h"

#include <string.h>

/* ADT temp-sensor */
#define TEMP_SENSOR_REC_SIZE   56u
#define TEMP_SENSOR_NAME_OFF   40u
#define TEMP_SENSOR_NAME_BYTES 16u

/* PMP SRAM: the word at 0x234 is where the firmware's data begin. */
#define SRAM_DATA_START_OFF    0x234u
#define RECORD_STRIDE          0xA4u
#define RECORD_SAMPLE_OFF      0x34u   /* signed, 1/64 degree C */
#define RECORD_VALID_OFF       0x40u   /* 1: the sample is a temperature, 0: not used */
#define RECORD_BYTES           0x44u
#define RECORD_READ_ATTEMPTS   20u
#define SAMPLE_MIN             (-40 * 64)
#define SAMPLE_MAX             (150 * 64)

static uint32_t sram_read(const struct apple_pmp_temps *t, uint32_t offset)
{
    return t->ops.read32(t->ops.ctx, offset);
}

static uint8_t lower(char c)
{
    return (uint8_t)(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
}

/* The firmware's spelling of a name as the two words its record begins with. The byte after the
 * terminator is not part of it, so *mask_hi and *mask_lo leave it out. */
static void name_words(const char *name, uint32_t word[2], uint32_t mask[2])
{
    uint32_t i;

    word[0] = word[1] = mask[0] = mask[1] = 0u;
    for (i = 0; i < APPLE_PMP_TEMP_NAME_BYTES; i++) {
        word[i / 4u] |= (uint32_t)lower(name[i]) << (8u * (i % 4u));
        mask[i / 4u] |= 0xFFu << (8u * (i % 4u));
        if (name[i] == '\0')
            break;
    }
}

static bool name_at(const struct apple_pmp_temps *t, uint32_t index, uint32_t offset)
{
    uint32_t word[2], mask[2];

    name_words(t->name[index], word, mask);
    return (sram_read(t, offset) & mask[0]) == word[0] &&
           (sram_read(t, offset + 4u) & mask[1]) == word[1];
}

void apple_pmp_temps_init(struct apple_pmp_temps *t, const struct apple_pmp_temps_ops *ops,
                          uint32_t sram_size, const uint8_t *prop, uint32_t prop_bytes)
{
    uint32_t i, n;

    memset(t, 0, sizeof(*t));
    t->ops = *ops;
    t->sram_size = sram_size;
    if (prop == NULL || prop_bytes % TEMP_SENSOR_REC_SIZE != 0u)
        return;
    /* The array holds the named sensors from the start of the table up to the first longer name,
     * which is not a sensor of its own. */
    for (i = 0; i < prop_bytes / TEMP_SENSOR_REC_SIZE && i < APPLE_PMP_TEMPS_MAX; i++) {
        const char *name = (const char *)prop + i * TEMP_SENSOR_REC_SIZE + TEMP_SENSOR_NAME_OFF;

        for (n = 0; n < TEMP_SENSOR_NAME_BYTES && name[n] > ' ' && name[n] <= '~'; n++)
            ;
        if (n < 4u || n >= APPLE_PMP_TEMP_NAME_BYTES || name[n] != '\0')
            break;
        memcpy(t->name[i], name, n + 1u);
        t->count++;
    }
}

/* The number of names in step from offset on, each record with a valid word of 0 or 1. */
static uint32_t names_in_step(const struct apple_pmp_temps *t, uint32_t offset)
{
    uint32_t i;

    for (i = 0; i < t->count; i++, offset += RECORD_STRIDE) {
        if (offset > t->sram_size - RECORD_BYTES || !name_at(t, i, offset) ||
            sram_read(t, offset + RECORD_VALID_OFF) > 1u)
            break;
    }
    return i;
}

bool apple_pmp_temps_search(struct apple_pmp_temps *t, uint32_t max_bytes)
{
    uint32_t word[2], mask[2], end;

    if (t->count == 0u || t->sram_size < RECORD_BYTES || t->sram_size < SRAM_DATA_START_OFF + 4u)
        return true;
    if (t->cursor == 0u) {
        uint32_t start = sram_read(t, SRAM_DATA_START_OFF);

        /* 0 is never the array: the firmware's header is there. */
        t->cursor = (start != 0u && (start & 3u) == 0u && start < t->sram_size) ? start : 4u;
        t->candidate = 0u;
        t->candidates = 0u;
    }
    name_words(t->name[0], word, mask);
    end = t->sram_size - RECORD_BYTES;
    if (end - t->cursor > max_bytes && t->cursor <= end)
        end = t->cursor + max_bytes;
    for (; t->cursor <= end; t->cursor += 4u) {
        uint32_t records;

        if ((sram_read(t, t->cursor) & mask[0]) != word[0])
            continue;
        records = names_in_step(t, t->cursor);
        if (records * 2u > t->count) {
            t->candidate = t->cursor;
            t->candidate_records = records;
            t->candidates++;
        }
    }
    if (t->cursor <= t->sram_size - RECORD_BYTES)
        return false;
    t->cursor = 0u;
    if (t->candidates == 1u) {
        t->array = t->candidate;
        t->records = t->candidate_records;
    } else {
        t->passes++;
    }
    return true;
}

static bool read_record(const struct apple_pmp_temps *t, uint32_t index, int32_t *milli_c)
{
    const uint32_t offset = t->array + index * RECORD_STRIDE;
    uint32_t attempt;

    for (attempt = 0; attempt < RECORD_READ_ATTEMPTS; attempt++) {
        const uint32_t valid = sram_read(t, offset + RECORD_VALID_OFF);
        const int32_t sample = (int32_t)sram_read(t, offset + RECORD_SAMPLE_OFF);

        if (valid != sram_read(t, offset + RECORD_VALID_OFF) ||
            sample != (int32_t)sram_read(t, offset + RECORD_SAMPLE_OFF))
            continue;
        if (valid != 1u || sample < SAMPLE_MIN || sample > SAMPLE_MAX || !name_at(t, index, offset))
            return false;
        *milli_c = sample * 1000 / 64;
        return true;
    }
    return false;
}

bool apple_pmp_temps_read(const struct apple_pmp_temps *t, struct apple_pmp_temps_sample *out)
{
    uint32_t i;

    memset(out, 0, sizeof(*out));
    if (t->array == 0u)
        return false;
    for (i = 0; i < t->records; i++) {
        if (!read_record(t, i, &out->milli_c[i]))
            continue;
        if (out->valid_mask == 0u || out->milli_c[i] > out->milli_c[out->hottest])
            out->hottest = i;
        out->valid_mask |= 1u << i;
    }
    return out->valid_mask != 0u;
}
