/* SPDX-License-Identifier: MIT */
/* A new driver goes on with a running AOP; see AppleAopHandoverCore.h for H1..H16. */

#include "AppleAopHandoverCore.h"

#include "AppleAopAfkCore.h"

#define PAGE_MASK 0x3fffu /* the arena is given out in 16 KiB pages */
#define FIRST_EP  0x20u

static uint32_t record_crc(const struct ntasi_aop_handover_record *r)
{
    const uint8_t *bytes = (const uint8_t *)r;
    const size_t skip = offsetof(struct ntasi_aop_handover_record, crc);
    uint32_t crc = 0xffffffffu;
    size_t i;
    unsigned k;

    for (i = 0; i < sizeof(*r); i++) {
        crc ^= (i >= skip && i < skip + sizeof(r->crc)) ? 0u : bytes[i];
        for (k = 0; k < 8u; k++)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

void ntasi_aop_handover_seal(struct ntasi_aop_handover_record *r)
{
    r->magic = NTASI_AOP_HANDOVER_MAGIC;
    r->version = NTASI_AOP_HANDOVER_VERSION;
    r->size = (uint32_t)sizeof(*r);
    r->crc = record_crc(r);
}

/* Three header blocks and the data inside the buffer, as ntasi_aop_afk_ring_parse gives it. The
 * arena is device memory: an unaligned pointer word would fault. */
static bool ring_ok(const struct ntasi_aop_handover_ring *g, uint32_t length)
{
    if (g->offset % NTASI_AOP_AFK_RB_BLOCK_STEP != 0u ||
        g->block_size < sizeof(uint32_t) || (g->block_size & (g->block_size - 1u)) != 0u ||
        g->buf_size <= NTASI_AOP_QE_SIZE || g->buf_size % g->block_size != 0u)
        return false;
    return (uint64_t)g->offset + 3u * (uint64_t)g->block_size + g->buf_size <= length;
}

static bool rings_apart(const struct ntasi_aop_handover_ring *a,
                        const struct ntasi_aop_handover_ring *b)
{
    uint64_t a_end = (uint64_t)a->offset + 3u * (uint64_t)a->block_size + a->buf_size;
    uint64_t b_end = (uint64_t)b->offset + 3u * (uint64_t)b->block_size + b->buf_size;

    return a_end <= b->offset || b_end <= a->offset;
}

static bool ring_empty(const struct ntasi_aop_handover_ring *g)
{
    return g->offset == 0u && g->block_size == 0u && g->buf_size == 0u;
}

static bool slot_runs(const struct ntasi_aop_handover_slot *s)
{
    return s->state == (uint32_t)NTASI_AOP_EP_STARTED ||
           s->state == (uint32_t)NTASI_AOP_EP_RUNNING;
}

static bool slot_ok(const struct ntasi_aop_handover_slot *s, uint64_t first, uint64_t end)
{
    bool runs = slot_runs(s);

    if (s->started > 1u || s->state > (uint32_t)NTASI_AOP_EP_FAILED || s->seq > 0xffffu)
        return false;
    if (s->length == 0u)
        return !runs && s->arena_offset == 0u && ring_empty(&s->rx) && ring_empty(&s->tx);
    if (s->started == 0u || (s->arena_offset & PAGE_MASK) != 0u || s->arena_offset < first ||
        (uint64_t)s->arena_offset + s->length > end)
        return false;
    if ((runs || !ring_empty(&s->rx)) && !ring_ok(&s->rx, s->length))
        return false;
    if (!runs && ring_empty(&s->tx))
        return true;
    return ring_ok(&s->tx, s->length) && (ring_empty(&s->rx) || rings_apart(&s->rx, &s->tx));
}

static bool slots_ok(const struct ntasi_aop_handover_record *r,
                     const struct ntasi_aop_handover_place *place)
{
    uint64_t end = (uint64_t)place->rtkit_offset + r->rtkit_cursor;
    uint32_t started = 0u;
    uint32_t i;
    uint32_t k;

    for (i = 0; i < NTASI_AOP_HANDOVER_SLOTS; i++) {
        const struct ntasi_aop_handover_slot *s = &r->slots[i];

        if (!slot_ok(s, place->rtkit_offset, end))
            return false;
        started |= s->started << i;
        for (k = 0; k < i; k++) {
            const struct ntasi_aop_handover_slot *o = &r->slots[k];

            if (s->length != 0u && o->length != 0u &&
                (uint64_t)s->arena_offset < (uint64_t)o->arena_offset + o->length &&
                (uint64_t)o->arena_offset < (uint64_t)s->arena_offset + s->length)
                return false;
        }
    }
    return started != 0u && r->stopped == started;
}

static bool lists_ok(const struct ntasi_aop_handover_record *r)
{
    uint32_t i;
    uint32_t k;

    if (r->setup_done > 1u || r->service_count > NTASI_AOP_HANDOVER_SERVICES)
        return false;
    for (i = 0; i < NTASI_AOP_HANDOVER_DEVICES; i++) {
        if (r->devices[i].attached > 1u || r->devices[i].mute_supported > 1u)
            return false;
    }
    for (i = 0; i < r->service_count; i++) {
        if (r->services[i].ep < FIRST_EP ||
            r->services[i].ep >= FIRST_EP + NTASI_AOP_HANDOVER_SLOTS ||
            r->slots[r->services[i].ep - FIRST_EP].length == 0u) /* slot_ok: a buffer means started */
            return false;
        for (k = 0; k < NTASI_AOP_HANDOVER_NAME_BYTES && r->services[i].name[k] != '\0'; k++)
            ;
        if (k == NTASI_AOP_HANDOVER_NAME_BYTES)
            return false;
    }
    return true;
}

/* The setup part starts the arena, the RTKit part follows it. */
static bool place_ok(const struct ntasi_aop_handover_place *place)
{
    return place->setup_capacity <= place->rtkit_offset &&
           (uint64_t)place->rtkit_offset + place->rtkit_capacity <= place->arena_size;
}

static bool record_ok(const struct ntasi_aop_handover_record *r, size_t length,
                      const struct ntasi_aop_handover_place *place)
{
    const struct ntasi_aop_handover_slot *audio;

    if (length != sizeof(*r) || r->magic != NTASI_AOP_HANDOVER_MAGIC ||
        r->version != NTASI_AOP_HANDOVER_VERSION || r->size != sizeof(*r) ||
        r->crc != record_crc(r)) /* H7 */
        return false;
    if (r->arena_phys != place->arena_phys || r->arena_size != place->arena_size ||
        r->dva_sid0 != place->dva_sid0 || r->dva_sid1 != place->dva_sid1) /* H6 */
        return false;
    /* H8 */
    if (!place_ok(place))
        return false;
    if (r->setup_cursor > place->setup_capacity || (r->setup_cursor & PAGE_MASK) != 0u ||
        r->rtkit_cursor > place->rtkit_capacity || (r->rtkit_cursor & PAGE_MASK) != 0u)
        return false;
    if (!slots_ok(r, place) || !lists_ok(r))
        return false;
    if (r->audio_ep < FIRST_EP || r->audio_ep >= FIRST_EP + NTASI_AOP_HANDOVER_SLOTS ||
        r->audio_seq > 0xffffu || (r->epic_sub_version != 2u && r->epic_sub_version != 4u))
        return false;
    audio = &r->slots[r->audio_ep - FIRST_EP];
    return slot_runs(audio); /* so slot_ok wanted both of its rings */
}

enum ntasi_aop_handover_result
ntasi_aop_handover_plan(bool run, const struct ntasi_aop_handover_record *record, size_t length,
                        const struct ntasi_aop_handover_place *place)
{
    if (!run)
        return NTASI_AOP_HANDOVER_BOOT;
    if (record == NULL)
        return NTASI_AOP_HANDOVER_NO_RECORD;
    return record_ok(record, length, place) ? NTASI_AOP_HANDOVER_TAKE
                                            : NTASI_AOP_HANDOVER_BAD_RECORD;
}
