/* SPDX-License-Identifier: MIT */
/* 0.19.18.0 refusal evidence (agxw_agx3_refusal.h). Pure, no allocation. */
#include "agxw_agx3_refusal.h"

#include <string.h>

#include "agxw_agx3_translate.h"

#define HEADER AGXW_G17_REFUSAL_HEADER_BYTES
#define NO_FIELD AGXW_G17_REFUSAL_NO_FIELD

_Static_assert(offsetof(struct agxw_g17_refusal_record, sha256) == 0x20, "record sha256");
_Static_assert(offsetof(struct agxw_g17_refusal_record, job_status) == 0x40, "record evidence");
_Static_assert(offsetof(struct agxw_g17_refusal_record, value) == 0x60, "record value");
_Static_assert(offsetof(struct agxw_g17_refusal_record, mismatch) == 0x78, "record mismatch");
_Static_assert(offsetof(struct agxw_g17_refusal_record, retained) == 0x80, "record retained");
_Static_assert(offsetof(struct agxw_g17_refusal_record, command) == 0xa8, "record command");
_Static_assert(offsetof(struct agxw_g17_refusal_record, generation) == 0xd0, "record origin");
_Static_assert(offsetof(struct agxw_g17_refusal_record, process_ordinal) == 0xf0, "record process");
_Static_assert(offsetof(struct agxw_g17_refusal_record, compared) == 0x108, "record compared");
_Static_assert(offsetof(struct agxw_g17_refusal_record, bytes) == 0x110, "record bytes");
_Static_assert(sizeof(struct agxw_g17_refusal_record) == 0x110 + AGXW_G17_REFUSAL_BYTES,
               "record size");
_Static_assert(AGXW_G17_JOB_COMPARED == 5u, "five compared parameters");

/* Little-endian read at `o`, zero past `bytes`. */
static uint64_t le(const uint8_t *p, size_t bytes, size_t o, unsigned width)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < width; i++)
        if (o + i < bytes)
            v |= (uint64_t)p[o + i] << (8u * i);
    return v;
}

/* The first nonzero byte in [from, to) of the payload, in the parser's order
 * (agxw_g17_parse_render_command), or NO_FIELD. */
static uint32_t first_nonzero(const uint8_t *p, size_t bytes, size_t from, size_t to)
{
    for (size_t o = from; o < to && o < bytes; o++)
        if (p[o] != 0u)
            return o > 0xfffffffeu ? 0xfffffffeu : (uint32_t)o;
    return NO_FIELD;
}

struct named
{
    uint32_t field;
    uint64_t value;
};

static int set(struct named *n, uint32_t field, uint64_t value)
{
    n->field = field;
    n->value = value;
    return 1;
}

/* The ZLS / address fields a refused covers() query can come from, in the
 * translator's order. Programs are matched on the low 32 bits: the queue's
 * USC window is 4 GiB aligned (QueueUscWindow::validate). */
static int name_range(const struct agxw_g17_render_command *c, uint64_t address, uint64_t size,
                      struct named *n)
{
    static const uint32_t program_at[4] = {0xa8u, 0xb0u, 0xb8u, 0xc0u};
    const struct agxw_g17_uapi_program *programs[4] = {&c->background, &c->end_of_tile,
                                                       &c->partial_background,
                                                       &c->partial_end_of_tile};
    const struct
    {
        uint32_t at;
        uint64_t va;
    } fields[] = {{0x08u, c->vdm_base},
                  {0x30u, c->scissor_base},
                  {0x38u, c->depth_bias_base},
                  {0x40u, c->occlusion_query_base},
                  {0x48u, c->depth.base},
                  {0x50u, c->depth.compression_base},
                  {0x60u, c->stencil.base},
                  {0x68u, c->stencil.compression_base},
                  {0x88u, c->sampler_heap}};

    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++)
        if (fields[i].va != 0u && fields[i].va == address)
            return set(n, fields[i].at, address);
    for (unsigned i = 0; i < 4u; i++)
        if (size == 4u && programs[i]->usc != 0u &&
            (uint32_t)address == (programs[i]->usc & ~UINT32_C(7)))
            return set(n, program_at[i], programs[i]->usc);
    return 0;
}

/* agxw_g17_admit_reference_render's terms, in its order. */
static int name_admit(const struct agxw_g17_render_command *c, struct named *n)
{
    const uint32_t stamps[8] = {c->vertex_timestamps.start.handle,  c->vertex_timestamps.start.offset,
                                c->vertex_timestamps.end.handle,    c->vertex_timestamps.end.offset,
                                c->fragment_timestamps.start.handle, c->fragment_timestamps.start.offset,
                                c->fragment_timestamps.end.handle,  c->fragment_timestamps.end.offset};
    const uint32_t utile = (uint32_t)c->utile_width | ((uint32_t)c->utile_height << 8);

    if (c->width < 1u || c->width > AGXW_G17_M5_MAX_RENDER_DIMENSION)
        return set(n, 0x94u, c->width);
    if (c->height < 1u || c->height > AGXW_G17_M5_MAX_RENDER_DIMENSION)
        return set(n, 0x96u, c->height);
    if (c->layers < 1u || c->layers > 2048u)
        return set(n, 0x98u, c->layers);
    if (c->samples != 1u && c->samples != 2u && c->samples != 4u && c->samples != 8u)
        return set(n, 0x9eu, c->samples);
    if ((utile != 0x2020u && utile != 0x1020u && utile != 0x1010u) ||
        (c->samples > 1u && (uint32_t)c->utile_width * c->utile_height * c->samples >
                                AGXW_G17_M5_MAX_TILE_SAMPLES))
        return set(n, 0x9cu, utile);
    if (c->samples > 1u && (c->sample_size < 8u || (c->sample_size & 7u) != 0u))
        return set(n, 0x9fu, c->sample_size);
    if (c->sampler_heap != 0u)
        return set(n, 0x88u, c->sampler_heap);
    if (c->sampler_count != 0u)
        return set(n, 0x9au, c->sampler_count);
    for (unsigned i = 0; i < 8u; i++)
        if (stamps[i] != 0u)
            return set(n, 0xd0u + 4u * i, stamps[i]);
    return 0;
}

/* agxw_g17_validate_m5_reference_depth's ZLS_FIELDS terms, in its order. */
static int name_depth(const struct agxw_g17_render_command *c, struct named *n)
{
    const int has_zls = c->depth.base != 0u || c->stencil.base != 0u;
    const uint32_t zw = has_zls ? (c->depth_dimensions & 0xffffu) + 1u : c->width;
    const uint32_t zh = has_zls ? (c->depth_dimensions >> 16) + 1u : c->height;
    const uint32_t sw = zw * (c->samples == 4u ? 2u : 1u);
    const uint32_t sh = zh * (c->samples > 1u ? 2u : 1u);

    if (c->width < 1u || c->width > AGXW_G17_M5_MAX_RENDER_DIMENSION)
        return set(n, 0x94u, c->width);
    if (c->height < 1u || c->height > AGXW_G17_M5_MAX_RENDER_DIMENSION)
        return set(n, 0x96u, c->height);
    if (c->layers < 1u || c->layers > 2048u)
        return set(n, 0x98u, c->layers);
    if (c->samples != 1u && c->samples != 2u && c->samples != 4u && c->samples != 8u)
        return set(n, 0x9eu, c->samples);
    if (has_zls)
    {
        if (zw < 1u || zw > AGXW_G17_M5_MAX_RENDER_DIMENSION ||
            zh < 1u || zh > AGXW_G17_M5_MAX_RENDER_DIMENSION)
            return set(n, 0x04u, c->depth_dimensions);
    }
    else if (c->depth_dimensions != 0u)
    {
        return set(n, 0x04u, c->depth_dimensions);
    }
    for (unsigned plane = 0; plane < 2u; plane++)
    {
        const struct agxw_g17_uapi_zls *z = plane == 0u ? &c->depth : &c->stencil;
        const uint32_t at = plane == 0u ? 0x48u : 0x60u;
        if (z->base == 0u)
        {
            if (z->compression_base != 0u)
                return set(n, at + 0x08u, z->compression_base);
            if (z->stride != 0u)
                return set(n, at + 0x10u, z->stride);
            if (z->compression_stride != 0u)
                return set(n, at + 0x14u, z->compression_stride);
            continue;
        }
        if ((z->base & 0x7fu) != 0u)
            return set(n, at, z->base);
        if ((z->compression_base & 0x7fu) != 0u)
            return set(n, at + 0x08u, z->compression_base);
        if (z->compression_base == 0u && z->compression_stride != 0u)
            return set(n, at + 0x14u, z->compression_stride);
        if (z->compression_base != 0u && (sw < 16u || sh < 16u || c->samples == 8u))
            return set(n, at + 0x08u, z->compression_base);
        if (c->layers > 1u && (z->stride & 0x3fffu) > 1u)
            return set(n, at + 0x10u, z->stride);
        if (c->layers > 1u && z->compression_base != 0u && (z->compression_stride & 0x3fffu) != 0u)
            return set(n, at + 0x14u, z->compression_stride);
    }
    if (c->depth.base != 0u && (c->depth_clear & 0x7fffffffu) > 0x7f800000u)
        return set(n, 0xc8u, c->depth_clear);
    return set(n, 0x78u, c->zls_control);
}

/* validate_zls (G17): the plane it refused. */
static int zls_bad(const struct agxw_g17_uapi_zls *z, uint16_t layers)
{
    return (z->base == 0u && (z->compression_base != 0u || z->stride != 0u ||
                              z->compression_stride != 0u)) ||
           (z->compression_base == 0u && z->compression_stride != 0u) ||
           (layers > 1u && z->base != 0u && z->stride == 0u) ||
           (z->stride != 0u && (z->stride & 0x3fffu) != 1u) ||
           (z->compression_stride & 0x3fffu) != 0u;
}

/* agxw_g17_translate_render_command's refusals, by status. */
static int name_command(const struct agxw_g17_render_command *c, int32_t status, struct named *n)
{
    switch (status)
    {
    case AGXW_G17_TRANSLATE_FLAGS_UNKNOWN_BITS:
    case AGXW_G17_TRANSLATE_FLAGS_UNSUPPORTED:
        return set(n, 0x00u, c->flags);
    case AGXW_G17_TRANSLATE_DIMENSIONS:
        return c->width < 1u || c->width > 16384u ? set(n, 0x94u, c->width)
                                                  : set(n, 0x96u, c->height);
    case AGXW_G17_TRANSLATE_LAYERS:
        return set(n, 0x98u, c->layers);
    case AGXW_G17_TRANSLATE_UTILE_DIMENSIONS:
        return set(n, 0x9cu, (uint32_t)c->utile_width | ((uint32_t)c->utile_height << 8));
    case AGXW_G17_TRANSLATE_SAMPLES:
        return set(n, 0x9eu, c->samples);
    case AGXW_G17_TRANSLATE_TILEBUFFER_SIZE:
        return set(n, 0x9fu, c->sample_size);
    case AGXW_G17_TRANSLATE_ADDRESS_ALIGNMENT:
        if (c->vdm_base == 0u || (c->vdm_base & 3u) != 0u)
            return set(n, 0x08u, c->vdm_base);
        if (c->scissor_base == 0u || (c->scissor_base & 7u) != 0u)
            return set(n, 0x30u, c->scissor_base);
        if ((c->depth_bias_base & 7u) != 0u)
            return set(n, 0x38u, c->depth_bias_base);
        if ((c->occlusion_query_base & 7u) != 0u)
            return set(n, 0x40u, c->occlusion_query_base);
        return set(n, 0x88u, c->sampler_heap);
    case AGXW_G17_TRANSLATE_ZLS_FIELDS:
        return zls_bad(&c->depth, c->layers) ? set(n, 0x48u, c->depth.base)
                                             : set(n, 0x60u, c->stencil.base);
    case AGXW_G17_TRANSLATE_SAMPLER_COUNT:
        return set(n, 0x9au, c->sampler_count);
    case AGXW_G17_TRANSLATE_SAMPLER_PAIR:
        return set(n, 0x88u, c->sampler_heap);
    case AGXW_G17_TRANSLATE_HELPER_PROGRAM:
        return c->vertex_helper.binary != 0u || c->vertex_helper.config != 0u ||
                       c->vertex_helper.data != 0u
                   ? set(n, 0x10u, c->vertex_helper.binary)
                   : set(n, 0x20u, c->fragment_helper.binary);
    case AGXW_G17_TRANSLATE_PROGRAM_OFFSET:
        if (c->background.usc == 0u)
            return set(n, 0xa8u, 0);
        if (c->end_of_tile.usc == 0u)
            return set(n, 0xb0u, 0);
        if (c->partial_background.usc == 0u)
            return set(n, 0xb8u, 0);
        return set(n, 0xc0u, c->partial_end_of_tile.usc);
    default:
        return 0;
    }
}

/* Which payload field the evidence names (NO_FIELD when none: an accepted
 * translation refused by the comparison or the USC check, or a check that
 * reads no payload field). */
static struct named name_field(const uint8_t *payload, size_t bytes,
                               const struct agxw_g17_job_refusal *e)
{
    struct named n = {NO_FIELD, 0};
    struct agxw_g17_render_command c;
    const int32_t s = e->translate_status;

    if (e->status == 0 || s == 0)
        return n;
    if (e->detail.step == AGXW_G17_TRANSLATE_STEP_PARSE)
    {
        const int g18 = bytes >= 4u &&
                        (le(payload, bytes, 0, 4) & AGXW_G17_TRANSLATE_RENDER_G18_RESOURCES) != 0u;
        const size_t tail = g18 ? AGXW_G17_UAPI_G18_RENDER_SIZE : AGXW_G17_UAPI_RENDER_SIZE;
        uint32_t at = NO_FIELD;
        if (s == AGXW_G17_TRANSLATE_PAYLOAD_TRUNCATED)
            (void)set(&n, 0x00u, le(payload, bytes, 0, 4));
        else if (s == AGXW_G17_TRANSLATE_PAYLOAD_TAIL)
        {
            if (bytes > AGXW_G17_UAPI_G18_RENDER_SIZE)
                at = first_nonzero(payload, bytes, AGXW_G17_UAPI_G18_RENDER_SIZE, bytes);
            if (at == NO_FIELD)
                at = first_nonzero(payload, bytes, AGXW_G17_UAPI_RENDER_TIMESTAMP_COPIES,
                                   AGXW_G17_UAPI_RENDER_PRIOR_VDM);
            if (at == NO_FIELD)
                at = first_nonzero(payload, bytes, AGXW_G17_UAPI_RENDER_RAY_QUERY,
                                   AGXW_G17_UAPI_RENDER_SIZE);
            if (at == NO_FIELD)
                at = first_nonzero(payload, bytes, tail, AGXW_G17_UAPI_G18_RENDER_SIZE);
            if (at != NO_FIELD)
                (void)set(&n, at, le(payload, bytes, at & ~UINT32_C(7), 8));
        }
        return n;
    }
    if (payload == NULL || agxw_g17_parse_render_command(payload, bytes, &c) != 0)
        return n;
    if (e->detail.range_refused && name_range(&c, e->detail.range_address, e->detail.range_size, &n))
        return n;
    switch (e->detail.step)
    {
    case AGXW_G17_TRANSLATE_STEP_PRIOR:
        (void)(c.prior_vdm != 0u ? set(&n, AGXW_G17_UAPI_RENDER_PRIOR_VDM, c.prior_vdm)
                                 : set(&n, AGXW_G17_UAPI_RENDER_PRIOR_CDM, c.prior_cdm));
        break;
    case AGXW_G17_TRANSLATE_STEP_ADMIT:
        (void)name_admit(&c, &n);
        break;
    case AGXW_G17_TRANSLATE_STEP_DEPTH:
        if ((s & ~AGXW_G17_TRANSLATE_DEPTH_REFUSED) == AGXW_G17_TRANSLATE_ZLS_FIELDS)
            (void)name_depth(&c, &n);
        break;
    case AGXW_G17_TRANSLATE_STEP_COMMAND:
        (void)name_command(&c, s, &n);
        break;
    default:
        break;
    }
    return n;
}

static uint64_t saturate(uint64_t v, unsigned bits)
{
    const uint64_t max = (UINT64_C(1) << bits) - 1u;
    return v > max ? max : v;
}

struct line_in
{
    uint32_t step, mismatch, mask, job_check, range_refused, range_access, truncated, field;
    int32_t translate_status;
    uint64_t range_address, range_size, value, was, now;
};

static void line(const struct line_in *in, uint32_t count, int persisted, int32_t *status,
                 uint32_t *where, uint64_t *detail)
{
    const uint32_t field = in->field == NO_FIELD ? AGXW_G17_REFUSAL_WHERE_NO_FIELD
                           : in->field >= 0xffeu ? 0xffeu
                                                 : in->field;
    *status = in->translate_status;
    *where = (in->step & 0xfu) | ((in->mismatch & 7u) << 4) | ((in->mask & 0x1fu) << 7) |
             (in->job_check != 0u ? AGXW_G17_REFUSAL_WHERE_JOB_CHECK : 0u) |
             (in->range_refused ? AGXW_G17_REFUSAL_WHERE_RANGE : 0u) |
             (persisted ? AGXW_G17_REFUSAL_WHERE_PERSISTED : 0u) |
             (in->truncated ? AGXW_G17_REFUSAL_WHERE_TRUNCATED : 0u) | (field << 16) |
             ((uint32_t)saturate(count, 4) << 28);
    if (in->mismatch != 0u)
        *detail = saturate(in->was, 32) | (saturate(in->now, 32) << 32);
    else if (in->range_refused)
        *detail = (in->range_address & UINT64_C(0xffffffffffff)) |
                  (saturate(in->range_size, 14) << 48) | ((uint64_t)(in->range_access & 3u) << 62);
    else
        *detail = in->value;
}

void agxw_g17_refusal_ledger_init(struct agxw_g17_refusal_ledger *ledger)
{
    if (ledger != NULL)
        memset(ledger, 0, sizeof(*ledger));
}

void agxw_g17_refusal_record_fill(struct agxw_g17_refusal_record *r, const uint8_t *command,
                                  size_t command_bytes, const struct agxw_g17_job_refusal *e,
                                  const struct agxw_g17_refusal_origin *o)
{
    struct named n;
    size_t kept;

    if (r == NULL || e == NULL || o == NULL)
        return;
    if (command == NULL)
        command_bytes = 0;
    memset(r, 0, sizeof(*r));
    r->magic = AGXW_G17_REFUSAL_MAGIC;
    r->version = AGXW_G17_REFUSAL_VERSION;
    r->size = (uint32_t)sizeof(*r);
    r->site = o->site;
    /* L2: the bytes only with the opt-in; the SHA-256 and the field naming
     * always come from all of them. */
    kept = !o->keep_payload ? 0u
           : command_bytes < AGXW_G17_REFUSAL_BYTES ? command_bytes
                                                     : AGXW_G17_REFUSAL_BYTES;
    r->command_bytes = (uint32_t)saturate(command_bytes, 32);
    r->captured_bytes = (uint32_t)kept;
    r->flags = o->keep_payload ? AGXW_G17_REFUSAL_PAYLOAD : 0u;
    if (o->keep_payload && command_bytes > AGXW_G17_REFUSAL_BYTES)
        r->flags |= AGXW_G17_REFUSAL_TRUNCATED;
    agxw_g17_sha256(command_bytes != 0u ? command : r->bytes, command_bytes, r->sha256);
    r->job_status = e->status;
    r->translate_status = e->translate_status;
    r->step = e->detail.step;
    r->job_check = e->job_check;
    n = name_field(command_bytes > HEADER ? command + HEADER : NULL,
                   command_bytes > HEADER ? command_bytes - HEADER : 0u, e);
    r->field = n.field;
    r->value = n.value;
    r->covers_calls = e->detail.covers_calls;
    r->range_refused = e->detail.range_refused;
    r->range_access = e->detail.range_access;
    r->range_address = e->detail.range_address;
    r->range_size = e->detail.range_size;
    r->mismatch = e->mismatch;
    r->mismatch_mask = e->mismatch_mask;
    r->compared = e->compared;
    for (unsigned i = 0; i < AGXW_G17_JOB_COMPARED; i++)
    {
        r->retained[i] = e->retained[i];
        r->command[i] = e->command[i];
    }
    r->generation = o->generation;
    r->fence = o->fence;
    r->vm_slot = o->vm_slot;
    r->ttbat_context = o->ttbat_context;
    r->context_id = o->context_id;
    r->ordinal = o->ordinal;
    r->first_generation = o->first_generation;
    r->handoff = o->handoff;
    r->process_ordinal = o->process_ordinal;
    r->owner_pid = o->owner_pid;
    r->interrupt_time = o->interrupt_time;
    if (kept != 0u)
        memcpy(r->bytes, command, kept);
}

void agxw_g17_refusal_line(const struct agxw_g17_refusal_record *r, uint32_t count, int persisted,
                           int32_t *status, uint32_t *where, uint64_t *detail)
{
    struct line_in in;
    const uint32_t m = r->mismatch;

    memset(&in, 0, sizeof(in));
    in.step = r->step, in.mismatch = m, in.mask = r->mismatch_mask, in.job_check = r->job_check;
    in.range_refused = r->range_refused, in.range_access = r->range_access;
    in.truncated = (r->flags & AGXW_G17_REFUSAL_TRUNCATED) != 0u, in.field = r->field;
    in.translate_status = r->translate_status;
    in.range_address = r->range_address, in.range_size = r->range_size, in.value = r->value;
    if (m >= 1u && m <= AGXW_G17_JOB_COMPARED)
        in.was = r->retained[m - 1u], in.now = r->command[m - 1u];
    line(&in, count, persisted, status, where, detail);
}

void agxw_g17_refusal_account(struct agxw_g17_refusal_ledger *l, const uint8_t *command,
                              size_t command_bytes, const struct agxw_g17_job_refusal *e,
                              const struct agxw_g17_refusal_origin *o,
                              struct agxw_g17_refusal_note *note)
{
    struct line_in in;
    struct named n;
    const uint32_t m = e != NULL ? e->mismatch : 0u;

    if (note == NULL)
        return;
    memset(note, 0, sizeof(*note));
    if (l == NULL || e == NULL || o == NULL || e->status == 0)
        return;
    if (command == NULL)
        command_bytes = 0;
    if (l->count != UINT32_MAX)
        l->count++;
    note->count = l->count;
    if (!l->captured)
    {
        agxw_g17_refusal_record_fill(&l->record, command, command_bytes, e, o);
        l->captured = 1;
        note->captured = 1;
    }
    note->journal = l->count <= AGXW_G17_REFUSAL_JOURNAL_FIRST || (l->count & (l->count - 1u)) == 0u;
    n = name_field(command_bytes > HEADER ? command + HEADER : NULL,
                   command_bytes > HEADER ? command_bytes - HEADER : 0u, e);
    memset(&in, 0, sizeof(in));
    in.step = e->detail.step, in.mismatch = m, in.mask = e->mismatch_mask;
    in.job_check = e->job_check, in.range_refused = e->detail.range_refused;
    in.range_access = e->detail.range_access;
    in.truncated = o->keep_payload && command_bytes > AGXW_G17_REFUSAL_BYTES;
    in.field = n.field, in.translate_status = e->translate_status;
    in.range_address = e->detail.range_address, in.range_size = e->detail.range_size;
    in.value = n.value;
    if (m >= 1u && m <= AGXW_G17_JOB_COMPARED)
        in.was = e->retained[m - 1u], in.now = e->command[m - 1u];
    line(&in, note->count, note->captured, &note->status, &note->where, &note->detail);
}
