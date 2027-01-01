/* SPDX-License-Identifier: MIT */
/* C engine of the differential encoder harness. Reads the case file written by
 * run.py, runs the production C encoders (core/agxw_agx3_render.c and
 * core/agxw_agx3_sksm.c) and prints `<id> <status> <hex>` per case, in the same
 * format as reference.rs. It also checks a C-only property: where Rust returns
 * no value on Err, the C output must still hold its pre-call contents. */
#include "agxw_agx3_render.h"
#include "agxw_agx3_sksm.h"
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_KEYS 256
#define MAX_LIST 256
#define OUT_MAX 0x20000

struct kv
{
    const char *key;
    const char *value;
    int used;
};

struct tc
{
    struct kv kv[MAX_KEYS];
    size_t n;
    char error[160];
};

static uint8_t out_bytes[OUT_MAX];
static size_t out_len;
static char status[160];

static void bad(struct tc *c, const char *key)
{
    if (!c->error[0])
        snprintf(c->error, sizeof(c->error), "BADCASE:%s", key);
}

static const char *raw(struct tc *c, const char *key)
{
    for (size_t i = 0; i < c->n; i++)
    {
        if (strcmp(c->kv[i].key, key) == 0)
        {
            c->kv[i].used = 1;
            return c->kv[i].value;
        }
    }
    bad(c, key);
    return "0";
}

/* Parses hex in [s, s + n). */
static uint64_t hex_span(struct tc *c, const char *key, const char *s, size_t n)
{
    uint64_t v = 0;
    if (n == 0 || n > 16)
        bad(c, key);
    for (size_t i = 0; i < n && i < 16; i++)
    {
        char ch = s[i];
        unsigned d;
        if (ch >= '0' && ch <= '9')
            d = (unsigned)(ch - '0');
        else if (ch >= 'a' && ch <= 'f')
            d = (unsigned)(ch - 'a' + 10);
        else
        {
            bad(c, key);
            return 0;
        }
        v = (v << 4) | d;
    }
    return v;
}

static uint64_t bits(struct tc *c, const char *key, unsigned width)
{
    const char *s = raw(c, key);
    uint64_t v = hex_span(c, key, s, strlen(s));
    if (width < 64 && (v >> width) != 0)
        bad(c, key);
    return v;
}

#define U8(k) ((uint8_t)bits(c, (k), 8))
#define U16(k) ((uint16_t)bits(c, (k), 16))
#define U32(k) ((uint32_t)bits(c, (k), 32))
#define U64(k) (bits(c, (k), 64))

static uint8_t flag(struct tc *c, const char *key)
{
    uint64_t v = bits(c, key, 64);
    if (v > 1)
        bad(c, key);
    return (uint8_t)v;
}

/* `-` or `a:b,c:d`; every entry must have `fields` values. Returns count. */
static size_t list(struct tc *c, const char *key, size_t fields, uint64_t out[][4], size_t max)
{
    const char *s = raw(c, key);
    size_t count = 0;
    if (strcmp(s, "-") == 0)
        return 0;
    while (*s)
    {
        size_t f = 0;
        if (count == max)
        {
            bad(c, key);
            return count;
        }
        for (;;)
        {
            size_t n = strcspn(s, ":,");
            if (f < 4)
                out[count][f] = hex_span(c, key, s, n);
            f++;
            s += n;
            if (*s == ':')
            {
                s++;
                continue;
            }
            break;
        }
        if (f != fields)
            bad(c, key);
        count++;
        if (*s == ',')
            s++;
    }
    return count;
}

static int tuple(struct tc *c, const char *key, size_t fields, uint64_t v[4])
{
    uint64_t l[2][4];
    size_t n = list(c, key, fields, l, 2);
    if (n > 1)
        bad(c, key);
    if (n == 1)
        memcpy(v, l[0], sizeof(l[0]));
    return n == 1;
}

static uint64_t narrow(struct tc *c, const char *key, uint64_t v, unsigned width)
{
    if (width < 64 && (v >> width) != 0)
        bad(c, key);
    return v;
}

/* ---- field tables (names are the case-file keys) ---- */

struct field
{
    const char *name;
    size_t offset;
    size_t size;
    int is_bool;
};

#define FIELD(T, f, b) {#f, offsetof(T, f), sizeof(((T *)0)->f), b}
#define PF(f) FIELD(struct agxw_g17_render_parameters, f, 0)
#define PB(f) FIELD(struct agxw_g17_render_parameters, f, 1)
static const struct field param_fields[] = {
    PF(width), PF(height), PF(context_base), PF(context_generation), PF(tilemap),
    PF(layermeta), PF(heapmeta), PF(tpc), PF(tpc_size), PF(deflake_1), PF(deflake_2),
    PF(deflake_3), PF(encoder), PF(ta_status), PF(fragment_status), PF(store_pipeline_bind),
    PF(store_pipeline), PF(load_pipeline_bind), PF(load_pipeline),
    PF(partial_store_pipeline_bind), PF(partial_store_pipeline), PF(partial_load_pipeline_bind),
    PF(partial_load_pipeline), PF(scissor_array), PF(depth_bias_array), PF(aux_fb),
    PF(occlusion_query_base), PF(depth_buffer), PF(stencil_buffer), PF(depth_aux_buffer),
    PF(stencil_aux_buffer), PF(depth_stride), PF(stencil_stride), PF(depth_aux_stride),
    PF(stencil_aux_stride), PF(depth_clear_value_bits), PF(stencil_clear_value),
    PF(depth_flags), PF(partial_depth_flags), PF(depth_dimensions), PF(merge_upper_x_bits),
    PF(merge_upper_y_bits), PF(layers), PF(utile_width), PF(utile_height), PF(utile_config),
    PF(multisample_control), PF(ppp_control), PF(tib_blocks), PF(tile_config),
    PF(aux_fb_flags), PF(aux_fb_page_count), PF(cycle), PF(record_index), PF(lifecycle),
    PF(fragment_lifecycle), PF(sampler_array), PF(sampler_count), PB(process_empty_tiles),
    PF(ta_timestamp_start), PF(ta_timestamp_end), PF(fragment_timestamp_start),
    PF(fragment_timestamp_end), PB(absolute_pointers), PF(bg_resource_prefix),
    PB(native_pm_bytes), PF(ta_hardware_buffer_id), PF(usc_flist_hardware_buffer_id),
    PF(native_ta_registers), PF(gpc_perf_state_map), PF(gpc_perf_state_map_low),
    PF(gpc_perf_state_control), PF(parameter_buffer),
};
_Static_assert(sizeof(param_fields) / sizeof(param_fields[0]) == 73, "73 render parameters");

#define CF(f) FIELD(struct agxw_g17_render_controls, f, 0)
static const struct field control_fields[] = {
    CF(ta.resource_flags), CF(ta.resource_control), CF(ta.ptc_max), CF(ta.work_key),
    CF(fragment.resource_flags), CF(fragment.resource_control), CF(fragment.ptc_max),
    CF(fragment.work_key), CF(ta_tile_control), CF(ta_dispatch_control),
    CF(fragment_raster_control), CF(fragment_tile_flags), CF(store_pipeline_2_bind),
    CF(store_pipeline_2), CF(partial_store_pipeline_2_bind), CF(partial_store_pipeline_2),
    CF(partial_tile_flags),
};
#define OF(f) FIELD(struct agxw_g17_descriptor_objects, f, 0)
static const struct field object_fields[] = {OF(record_a), OF(shared), OF(record_b), OF(zero)};
#define MF(f) FIELD(struct agxw_g17_descriptor_metadata, f, 0)
static const struct field metadata_fields[] = {MF(context_id), MF(submission_ordinal),
                                               MF(command_buffer_state_word),
                                               MF(ta_hardware_buffer_id), MF(submit_sequence)};
#define UF(f) FIELD(struct agxw_g17_usc_state, f, 0)
static const struct field usc_fields[] = {UF(control), UF(required_bytes), UF(allocated_bytes),
                                          UF(statistics)};
#define HF(f) FIELD(struct agxw_g17_channel_config, f, 0)
#define HB(f) FIELD(struct agxw_g17_channel_config, f, 1)
static const struct field channel_fields[] = {
    HF(ring_low), HF(ring_high), HF(queue_id), HF(priority), HB(install_queue),
    HF(gpu_context), HF(channel_control), HB(update_scheduler), HF(scheduler_index),
    HF(channel_stamp_index), HB(update_context), HF(owner_context), HB(extended_command),
};
#define RF(f) FIELD(struct agxw_g17_channel_state_reset_values, f, 0)
static const struct field reset_fields[] = {RF(uncached_state), RF(command_pointer_ring),
                                            RF(gpu_va_10), RF(word_48), RF(gpu_va_9c)};
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static void load(struct tc *c, const char *prefix, const struct field *fields, size_t n,
                 void *base)
{
    char key[128];
    for (size_t i = 0; i < n; i++)
    {
        uint64_t v;
        snprintf(key, sizeof(key), "%s%s", prefix, fields[i].name);
        if (fields[i].is_bool)
            v = flag(c, key);
        else
            v = bits(c, key, (unsigned)(fields[i].size * 8));
        uint8_t *p = (uint8_t *)base + fields[i].offset;
        switch (fields[i].size)
        {
        case 1: { uint8_t x = (uint8_t)v; memcpy(p, &x, 1); break; }
        case 2: { uint16_t x = (uint16_t)v; memcpy(p, &x, 2); break; }
        case 4: { uint32_t x = (uint32_t)v; memcpy(p, &x, 4); break; }
        default: memcpy(p, &v, 8); break;
        }
    }
}

static void emit(const void *data, size_t n)
{
    if (out_len + n > OUT_MAX)
    {
        fprintf(stderr, "output overflow\n");
        exit(2);
    }
    memcpy(out_bytes + out_len, data, n);
    out_len += n;
}

static void emit_le(uint64_t v, size_t n)
{
    uint8_t b[8];
    for (size_t i = 0; i < n; i++)
        b[i] = (uint8_t)(v >> (8 * i));
    emit(b, n);
}

static void emit_regs(const struct agxw_g17_register_write *r, size_t n)
{
    for (size_t i = 0; i < n; i++)
    {
        emit_le(r[i].number, 4);
        emit_le(r[i].value, 8);
    }
}

static void serialize_params(const struct agxw_g17_render_parameters *p)
{
    for (size_t i = 0; i < COUNT(param_fields); i++)
    {
        const uint8_t *q = (const uint8_t *)p + param_fields[i].offset;
        uint64_t v = 0;
        switch (param_fields[i].size)
        {
        case 1: { uint8_t x; memcpy(&x, q, 1); v = x; break; }
        case 2: { uint16_t x; memcpy(&x, q, 2); v = x; break; }
        case 4: { uint32_t x; memcpy(&x, q, 4); v = x; break; }
        default: memcpy(&v, q, 8); break;
        }
        emit_le(v, param_fields[i].size);
    }
}

static void fill_pattern(uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++)
        b[i] = (uint8_t)((i * 31 + 7) & 0xff);
}

static uint8_t *pattern_buffer(size_t n)
{
    uint8_t *b = malloc(n ? n : 1);
    if (!b)
        exit(2);
    fill_pattern(b, n);
    return b;
}

/* ---- status names (Rust Debug spellings) ---- */

static const char *render_name(int e)
{
    switch (e)
    {
    case AGXW_G17_RENDER_ZERO_DIMENSIONS: return "ZeroDimensions";
    case AGXW_G17_RENDER_LAYER_COUNT_OUT_OF_RANGE: return "LayerCountOutOfRange";
    case AGXW_G17_RENDER_UTILE_DIMENSIONS: return "UtileDimensions";
    case AGXW_G17_RENDER_ADDRESS_BEFORE_CONTEXT: return "AddressBeforeContext";
    case AGXW_G17_RENDER_USER_ADDRESS_OUT_OF_RANGE: return "UserAddressOutOfRange";
    case AGXW_G17_RENDER_VDM_ADDRESS_OUT_OF_RANGE: return "VdmAddressOutOfRange";
    case AGXW_G17_RENDER_BUFFER_TOO_SMALL: return "BufferTooSmall";
    case AGXW_G17_RENDER_ARITHMETIC_OVERFLOW: return "ArithmeticOverflow";
    case AGXW_G17_RENDER_SHARED_REGISTER_LAYOUT: return "SharedRegisterLayout";
    case AGXW_G17_RENDER_TILE_COUNT_OUT_OF_RANGE: return "TileCountOutOfRange";
    case AGXW_G17_RENDER_OVERLAPPING_TILE_FLAGS: return "OverlappingTileFlags";
    case AGXW_G17_RENDER_DISPATCH_BIT_ALREADY_SET: return "DispatchBitAlreadySet";
    case AGXW_G17_RENDER_INVALID_CONTEXT: return "InvalidContext";
    case AGXW_G17_RENDER_OWNERSHIP_MISMATCH: return "OwnershipMismatch";
    case AGXW_G17_RENDER_INVALID_USC_STATE: return "InvalidUscState";
    default: return "UNKNOWN";
    }
}

/* render_desc.rs level: RenderBuildError. */
static void desc_status(int e)
{
    if (e == 0)
        snprintf(status, sizeof(status), "OK");
    else
        snprintf(status, sizeof(status), "ERR:%s", render_name(e));
}

/* render.rs level: M5RenderBuildError, which wraps RenderBuildError in Common. */
static void m5_status(int e)
{
    if (e == 0)
        snprintf(status, sizeof(status), "OK");
    else if (e >= AGXW_G17_RENDER_ZERO_DIMENSIONS && e <= AGXW_G17_RENDER_ARITHMETIC_OVERFLOW)
        snprintf(status, sizeof(status), "ERR:Common(%s)", render_name(e));
    else
        snprintf(status, sizeof(status), "ERR:%s", render_name(e));
}

static void channel_status(int e)
{
    static const char *names[] = {"", "QueueId", "Priority", "Address", "Context", "DataMaster"};
    if (e == 0)
        snprintf(status, sizeof(status), "OK");
    else
        snprintf(status, sizeof(status), "ERR:%s", e > 0 && e <= 5 ? names[e] : "UNKNOWN");
}

static void sksm_status(int e)
{
    static const char *names[] = {"",           "QueueId", "Priority", "Stamp",
                                  "QueueFull",  "Dependencies", "DependencyType", "Address",
                                  "Mcache",     "Rce",     "Qos",      "AddCount"};
    if (e == 0)
        snprintf(status, sizeof(status), "OK");
    else
        snprintf(status, sizeof(status), "ERR:%s", e > 0 && e <= 11 ? names[e] : "UNKNOWN");
}

/* Where Rust returns no value on Err, the C output must be untouched. */
static int untouched(const void *after, const void *before, size_t n)
{
    if (memcmp(after, before, n) != 0)
    {
        snprintf(status, sizeof(status), "CVIOLATION:output-written-on-refusal");
        return 0;
    }
    return 1;
}

static size_t registers(struct tc *c, const char *key, struct agxw_g17_register_write *out)
{
    static uint64_t l[MAX_LIST][4];
    size_t n = list(c, key, 2, l, MAX_LIST);
    for (size_t i = 0; i < n; i++)
    {
        out[i].number = (uint32_t)narrow(c, key, l[i][0], 32);
        out[i].value = l[i][1];
    }
    return n;
}

static void load_params(struct tc *c, struct agxw_g17_render_parameters *p)
{
    memset(p, 0, sizeof(*p));
    load(c, "p.", param_fields, COUNT(param_fields), p);
}

static void load_controls(struct tc *c, struct agxw_g17_render_controls *ctl)
{
    memset(ctl, 0, sizeof(*ctl));
    load(c, "c.", control_fields, COUNT(control_fields), ctl);
}

static void load_objects(struct tc *c, struct agxw_g17_descriptor_objects *o)
{
    load(c, "o.", object_fields, COUNT(object_fields), o);
}

static void load_metadata(struct tc *c, const char *prefix, struct agxw_g17_descriptor_metadata *m)
{
    memset(m, 0, sizeof(*m));
    load(c, prefix, metadata_fields, COUNT(metadata_fields), m);
}

static void load_usc(struct tc *c, const char *prefix, struct agxw_g17_usc_state *u)
{
    load(c, prefix, usc_fields, COUNT(usc_fields), u);
}

static void load_channel(struct tc *c, struct agxw_g17_channel_config *ch)
{
    uint64_t ev[4];
    memset(ch, 0, sizeof(*ch));
    load(c, "ch.", channel_fields, COUNT(channel_fields), ch);
    ch->has_event = (uint8_t)tuple(c, "ch.event", 3, ev);
    if (ch->has_event)
    {
        ch->event.address = ev[0];
        ch->event.timestamp = ev[1];
        ch->event.index = (uint32_t)narrow(c, "ch.event", ev[2], 32);
    }
}

typedef int (*reg_builder)(const struct agxw_g17_render_parameters *,
                           const struct agxw_g17_render_controls *,
                           struct agxw_g17_register_write *);

static void m5_registers(struct tc *c, reg_builder build, size_t n)
{
    struct agxw_g17_render_parameters p;
    struct agxw_g17_render_controls ctl;
    struct agxw_g17_register_write out[128], before[128];
    int e;
    load_params(c, &p);
    load_controls(c, &ctl);
    memset(out, 0xa5, sizeof(out));
    memcpy(before, out, sizeof(out));
    e = build(&p, &ctl, out);
    m5_status(e);
    if (e == 0)
        emit_regs(out, n);
    else
        (void)untouched(out, before, sizeof(out));
}

static void run_job(struct tc *c)
{
    static uint8_t graph[0x8000];
    static uint64_t ov[MAX_LIST][4];
    struct agxw_g17_render_parameters p;
    struct agxw_g17_render_controls ctl;
    struct agxw_g17_descriptor_objects o;
    struct agxw_g17_descriptor_metadata mt, mf;
    struct agxw_g17_usc_state uta, ufr;
    uint64_t ta_low, fragment_low;
    size_t n;
    int e;

    memset(graph, 0, sizeof(graph));
    load_params(c, &p);
    load_controls(c, &ctl);
    load_objects(c, &o);
    load_metadata(c, "mt.", &mt);
    load_metadata(c, "mf.", &mf);
    ta_low = U64("ta_low");
    fragment_low = U64("fragment_low");
    load_usc(c, "u.ta.", &uta);
    load_usc(c, "u.fragment.", &ufr);
    n = list(c, "ov", 3, ov, MAX_LIST);
    e = agxw_g17_build_ta_descriptor_base(&p, &ctl, &o, &mt, ta_low, graph,
                                          AGXW_G17_TA_DESCRIPTOR_SIZE);
    if (e == 0)
        e = agxw_g17_build_fragment_descriptor_base(&p, &ctl, &o, &mf, fragment_low,
                                                    graph + 0x4000,
                                                    AGXW_G17_FRAGMENT_DESCRIPTOR_SIZE);
    if (e == 0)
        e = agxw_g17_apply_usc_submission_state(graph, 0x4000, graph + 0x4000, 0x4000, &uta,
                                                &ufr);
    if (e == 0)
    {
        for (size_t i = 0; i < n; i++)
        {
            if (ov[i][1] > 8 || ov[i][0] + ov[i][1] > sizeof(graph))
            {
                bad(c, "ov");
                break;
            }
            for (size_t k = 0; k < ov[i][1]; k++)
                graph[ov[i][0] + k] = (uint8_t)(ov[i][2] >> (8 * k));
        }
    }
    m5_status(e);
    emit(graph, sizeof(graph));
}

static void run_sksm(struct tc *c)
{
    static struct agxw_g17_sksm_dependency barriers[MAX_LIST];
    static uint64_t l[MAX_LIST][4];
    struct agxw_g17_sksm_queue q;
    struct agxw_g17_sksm_operands o;
    struct agxw_g17_sksm_prepared out, before;
    uint64_t v[4];
    size_t n;
    int e;

    memset(&q, 0, sizeof(q));
    memset(&o, 0, sizeof(o));
    q.id = U8("q.id");
    q.priority = U8("q.priority");
    q.current_stamp = U64("q.current_stamp");
    q.submitted = U32("q.submitted");
    q.has_previous_stamp = (uint8_t)tuple(c, "q.previous_stamp", 1, v);
    q.previous_stamp = q.has_previous_stamp ? v[0] : 0;
    n = list(c, "barriers", 3, l, MAX_LIST);
    for (size_t i = 0; i < n; i++)
    {
        barriers[i].queue_id = (uint8_t)narrow(c, "barriers", l[i][0], 8);
        barriers[i].stamp = l[i][1];
        barriers[i].kind = (uint8_t)narrow(c, "barriers", l[i][2], 8);
    }
    o.barriers = n ? barriers : NULL;
    o.barrier_count = n;
    o.first_predecessor = U64("first_predecessor");
    o.implicit_dependency_type = U8("implicit_dependency_type");
    o.has_mcache = (uint8_t)tuple(c, "mcache", 3, v);
    if (o.has_mcache)
    {
        o.mcache.address = v[0];
        o.mcache.index = (uint8_t)narrow(c, "mcache", v[1], 8);
        o.mcache.count = (uint8_t)narrow(c, "mcache", v[2], 8);
    }
    o.flag_bit1 = flag(c, "flag_bit1");
    o.flag_bit61 = flag(c, "flag_bit61");
    o.flag_bit63 = flag(c, "flag_bit63");
    if (!tuple(c, "payload", 2, v))
        bad(c, "payload");
    o.payload[0] = v[0];
    o.payload[1] = v[1];
    o.qos_byte_32 = U8("qos_byte_32");
    o.qos_class_40 = U8("qos_class_40");
    o.qos_word_48 = U16("qos_word_48");
    if (!tuple(c, "event_mask", 4, v))
        bad(c, "event_mask");
    memcpy(o.event_mask, v, sizeof(o.event_mask));
    o.rce_kind = U8("rce_kind");
    if (list(c, "rce", 2, l, MAX_LIST) != 4)
        bad(c, "rce");
    for (size_t i = 0; i < 4; i++)
    {
        o.rce[i].address = l[i][0];
        o.rce[i].tag = (uint8_t)narrow(c, "rce", l[i][1], 8);
    }
    o.auxiliary = U64("auxiliary");
    memset(&out, 0x5a, sizeof(out));
    memcpy(&before, &out, sizeof(out));
    e = agxw_g17_prepare_sksm_entry(&q, &o, &out);
    sksm_status(e);
    if (e != 0)
    {
        (void)untouched(&out, &before, sizeof(out));
        return;
    }
    emit(out.bytes, sizeof(out.bytes));
    emit_le(out.offset, 4);
    emit_le(out.queue_after.id, 1);
    emit_le(out.queue_after.priority, 1);
    emit_le(out.queue_after.current_stamp, 8);
    emit_le(out.queue_after.submitted, 4);
    emit_le(out.queue_after.has_previous_stamp ? 1 : 0, 1);
    emit_le(out.queue_after.has_previous_stamp ? out.queue_after.previous_stamp : 0, 8);
}

static void run_case(struct tc *c, const char *op)
{
    struct agxw_g17_render_parameters p;
    struct agxw_g17_descriptor_objects o;
    struct agxw_g17_descriptor_metadata m;
    int e;

    if (strcmp(op, "constants") == 0)
    {
        static const uint64_t k[] = {
            AGXW_G17_TA_DESCRIPTOR_SIZE, AGXW_G17_FRAGMENT_DESCRIPTOR_SIZE,
            AGXW_G17_P_EOT_RESOURCE_SPEC, AGXW_G17_P_LOAD_RESOURCE_SPEC,
            AGXW_G17_P_SOURCE_BG_PIPELINE, AGXW_G17_P_SOURCE_EOT_PIPELINE,
            AGXW_G17_DESC_TA_REGISTER_COUNT, AGXW_G17_DESC_FRAGMENT_REGISTER_COUNT,
            AGXW_G17_DESC_PARTIAL_STORE_REGISTER_COUNT, AGXW_G17_DESC_PARTIAL_RESUME_REGISTER_COUNT,
            AGXW_G17_DESC_PARTIAL_LOAD_REGISTER_COUNT, AGXW_G17_TA_REGISTER_COUNT,
            AGXW_G17_FRAGMENT_REGISTER_COUNT, AGXW_G17_TARGET_PAGE_BYTES,
            AGXW_G17_TARGET_AUX_BYTES, AGXW_G17_CHANNEL_CONFIG_BYTES, AGXW_G17_SKSM_ENTRY_BYTES,
            AGXW_G17_SKSM_ENTRY_COUNT, AGXW_G17_DATA_MASTER_TILING,
            AGXW_G17_DATA_MASTER_FRAGMENT, AGXW_G17_DATA_MASTER_COMPUTE,
            AGXW_G17_CHANNEL_STATE_RESET_SIZE, AGXW_G17_MAX_GRAPHICS_GENERATION,
            AGXW_G17_GRAPHICS_POINTER_COUNT};
        for (size_t i = 0; i < COUNT(k); i++)
            emit_le(k[i], 8);
        snprintf(status, sizeof(status), "OK");
    }
    else if (strcmp(op, "source_rsrc8") == 0)
    {
        agxw_g17_source_rsrc8(&p);
        serialize_params(&p);
        snprintf(status, sizeof(status), "OK");
    }
    else if (strcmp(op, "g17p_ta_regs") == 0 || strcmp(op, "g17p_frag_regs") == 0)
    {
        struct agxw_g17_register_write out[89], before[89];
        int ta = op[5] == 't';
        load_params(c, &p);
        memset(out, 0xa5, sizeof(out));
        memcpy(before, out, sizeof(out));
        e = ta ? agxw_g17_desc_build_ta_registers(&p, out)
               : agxw_g17_desc_build_fragment_registers(&p, out);
        desc_status(e);
        if (e == 0)
            emit_regs(out, ta ? AGXW_G17_DESC_TA_REGISTER_COUNT
                              : AGXW_G17_DESC_FRAGMENT_REGISTER_COUNT);
        else
            (void)untouched(out, before, sizeof(out));
    }
    else if (strncmp(op, "g17p_partial_", 13) == 0)
    {
        struct agxw_g17_register_write out[32];
        load_params(c, &p);
        if (strcmp(op + 13, "store") == 0)
        {
            agxw_g17_desc_partial_store_registers(&p, out);
            emit_regs(out, AGXW_G17_DESC_PARTIAL_STORE_REGISTER_COUNT);
        }
        else if (strcmp(op + 13, "resume") == 0)
        {
            agxw_g17_desc_partial_resume_registers(&p, out);
            emit_regs(out, AGXW_G17_DESC_PARTIAL_RESUME_REGISTER_COUNT);
        }
        else
        {
            agxw_g17_desc_partial_load_registers(&p, out);
            emit_regs(out, AGXW_G17_DESC_PARTIAL_LOAD_REGISTER_COUNT);
        }
        snprintf(status, sizeof(status), "OK");
    }
    else if (strcmp(op, "g17p_ta_desc") == 0)
    {
        static struct agxw_g17_register_write regs[MAX_LIST];
        size_t n, len;
        uint8_t *raw_buf;
        load_params(c, &p);
        load_objects(c, &o);
        load_metadata(c, "m.", &m);
        n = registers(c, "regs", regs);
        len = (size_t)U64("raw_len");
        raw_buf = pattern_buffer(len);
        e = agxw_g17_desc_build_ta_descriptor_base(&p, &o, &m, regs, n, raw_buf, len);
        desc_status(e);
        emit(raw_buf, len);
        free(raw_buf);
    }
    else if (strcmp(op, "g17p_frag_desc") == 0)
    {
        static struct agxw_g17_register_write lists[4][MAX_LIST];
        struct agxw_g17_fragment_programs programs;
        size_t len;
        uint8_t *raw_buf;
        load_params(c, &p);
        load_objects(c, &o);
        load_metadata(c, "m.", &m);
        programs.main_count = registers(c, "regs.main", lists[0]);
        programs.store_count = registers(c, "regs.store", lists[1]);
        programs.resume_count = registers(c, "regs.resume", lists[2]);
        programs.load_count = registers(c, "regs.load", lists[3]);
        programs.main = programs.main_count ? lists[0] : NULL;
        programs.store = programs.store_count ? lists[1] : NULL;
        programs.resume = programs.resume_count ? lists[2] : NULL;
        programs.load = programs.load_count ? lists[3] : NULL;
        len = (size_t)U64("raw_len");
        raw_buf = pattern_buffer(len);
        e = agxw_g17_desc_build_fragment_descriptor_base(&p, &o, &m, &programs, raw_buf, len);
        desc_status(e);
        emit(raw_buf, len);
        free(raw_buf);
    }
    else if (strcmp(op, "m5_ta_regs") == 0)
        m5_registers(c, agxw_g17_build_ta_registers, AGXW_G17_TA_REGISTER_COUNT);
    else if (strcmp(op, "m5_frag_regs") == 0)
        m5_registers(c, agxw_g17_build_fragment_registers, AGXW_G17_FRAGMENT_REGISTER_COUNT);
    else if (strcmp(op, "m5_partial_store") == 0)
        m5_registers(c, agxw_g17_build_partial_store_registers,
                     AGXW_G17_PARTIAL_STORE_REGISTER_COUNT);
    else if (strcmp(op, "m5_partial_resume") == 0)
        m5_registers(c, agxw_g17_build_partial_resume_registers,
                     AGXW_G17_PARTIAL_RESUME_REGISTER_COUNT);
    else if (strcmp(op, "m5_partial_load") == 0)
        m5_registers(c, agxw_g17_build_partial_load_registers,
                     AGXW_G17_PARTIAL_LOAD_REGISTER_COUNT);
    else if (strcmp(op, "m5_ta_desc") == 0 || strcmp(op, "m5_frag_desc") == 0)
    {
        struct agxw_g17_render_controls ctl;
        uint64_t low;
        size_t len;
        uint8_t *raw_buf;
        load_params(c, &p);
        load_controls(c, &ctl);
        load_objects(c, &o);
        load_metadata(c, "m.", &m);
        low = U64("low");
        len = (size_t)U64("raw_len");
        raw_buf = pattern_buffer(len);
        e = op[3] == 't'
                ? agxw_g17_build_ta_descriptor_base(&p, &ctl, &o, &m, low, raw_buf, len)
                : agxw_g17_build_fragment_descriptor_base(&p, &ctl, &o, &m, low, raw_buf, len);
        m5_status(e);
        emit(raw_buf, len);
        free(raw_buf);
    }
    else if (strcmp(op, "m5_usc") == 0)
    {
        struct agxw_g17_usc_state uta, ufr;
        size_t ta_len = (size_t)U64("ta_len"), fr_len = (size_t)U64("fragment_len");
        uint8_t *ta = pattern_buffer(ta_len), *fr = pattern_buffer(fr_len);
        load_usc(c, "u.ta.", &uta);
        load_usc(c, "u.fragment.", &ufr);
        e = agxw_g17_apply_usc_submission_state(ta, ta_len, fr, fr_len, &uta, &ufr);
        m5_status(e);
        emit(ta, ta_len);
        emit(fr, fr_len);
        free(ta);
        free(fr);
    }
    else if (strcmp(op, "job") == 0)
        run_job(c);
    else if (strcmp(op, "metrics_record") == 0)
    {
        uint64_t record = UINT64_C(0x5a5a5a5a5a5a5a5a), before = record;
        e = agxw_g17_parameter_buffer_metrics_record(U64("scene_metrics"), &record);
        m5_status(e);
        if (e == 0)
            emit_le(record, 8);
        else
            (void)untouched(&record, &before, sizeof(record));
    }
    else if (strcmp(op, "pb_descriptor") == 0)
    {
        uint32_t d[4], before[4];
        uint64_t page_list = U64("page_list");
        uint32_t page_count = U32("page_count");
        memset(d, 0x5a, sizeof(d));
        memcpy(before, d, sizeof(d));
        e = agxw_g17_initial_parameter_buffer_descriptor(page_list, page_count, d);
        m5_status(e);
        if (e == 0)
            for (size_t i = 0; i < 4; i++)
                emit_le(d[i], 4);
        else
            (void)untouched(d, before, sizeof(d));
    }
    else if (strcmp(op, "target_layout") == 0)
    {
        struct agxw_g17_target_layout l, before;
        uint32_t width = U32("width"), height = U32("height"), clusters = U32("clusters");
        uint16_t layers = U16("layers");
        uint8_t uw = U8("utile_width"), uh = U8("utile_height");
        memset(&l, 0x5a, sizeof(l));
        memcpy(&before, &l, sizeof(l));
        e = agxw_g17_render_target_layout(width, height, layers, uw, uh, clusters, &l);
        if (e == 0)
        {
            snprintf(status, sizeof(status), "OK");
            emit_le(l.tilemap_bytes, 8);
            emit_le(l.heapmeta_offset, 8);
            emit_le(l.heapmeta_bytes, 8);
            emit_le(l.target_bytes, 8);
            emit_le(l.tpc_bytes, 8);
        }
        else if (e == AGXW_G17_RENDER_TARGET_REFUSED)
        {
            snprintf(status, sizeof(status), "NONE");
            (void)untouched(&l, &before, sizeof(l));
        }
        else
            snprintf(status, sizeof(status), "CVIOLATION:status");
    }
    else if (strcmp(op, "deflake") == 0)
    {
        size_t len = (size_t)U64("page_len");
        uint32_t width = U32("width"), height = U32("height");
        uint8_t *page = pattern_buffer(len);
        e = agxw_g17_initialize_deflake(page, len, 1u, width, height);
        snprintf(status, sizeof(status), "%s", e == 0 ? "OK" : "NONE");
        emit(page, len);
        free(page);
    }
    else if (strcmp(op, "channel_config") == 0 || strcmp(op, "channel_config_for") == 0)
    {
        struct agxw_g17_channel_config ch;
        struct agxw_g17_parameter_buffer_event pb;
        uint8_t out[AGXW_G17_CHANNEL_CONFIG_BYTES], before[AGXW_G17_CHANNEL_CONFIG_BYTES];
        load_channel(c, &ch);
        memset(out, 0x5a, sizeof(out));
        memcpy(before, out, sizeof(out));
        if (strcmp(op, "channel_config") == 0)
            e = agxw_g17_encode_channel_config(&ch, out);
        else
        {
            uint64_t v[4], gsu = 0;
            int has_gsu = tuple(c, "gpu_state_update", 1, v);
            int has_pb;
            uint32_t dm = U32("data_master"), cdm = U32("channel_data_master");
            if (has_gsu)
                gsu = v[0];
            has_pb = tuple(c, "pb", 4, v);
            if (has_pb)
            {
                pb.address = v[0];
                pb.timestamp = v[1];
                pb.hardware_buffer_id = (uint32_t)narrow(c, "pb", v[2], 32);
                pb.manager_id = (uint32_t)narrow(c, "pb", v[3], 32);
            }
            e = agxw_g17_encode_channel_config_for(&ch, dm, cdm, has_gsu ? &gsu : NULL,
                                                   has_pb ? &pb : NULL, out);
        }
        channel_status(e);
        if (e == 0)
            emit(out, sizeof(out));
        else
            (void)untouched(out, before, sizeof(out));
    }
    else if (strcmp(op, "sksm_entry") == 0)
        run_sksm(c);
    else if (strcmp(op, "add_kicks") == 0 || strcmp(op, "add_kicks_for") == 0)
    {
        uint8_t out[AGXW_G17_SKSM_ADD_KICKS_BYTES], before[AGXW_G17_SKSM_ADD_KICKS_BYTES];
        uint8_t qid = U8("queue_id"), prio = U8("priority");
        uint64_t stamp = U64("first_stamp");
        uint16_t count = U16("count");
        memset(out, 0x5a, sizeof(out));
        memcpy(before, out, sizeof(out));
        if (strcmp(op, "add_kicks") == 0)
            e = agxw_g17_encode_sksm_add_kicks(qid, prio, stamp, count, out);
        else
        {
            uint64_t dm = U64("dm");
            if (dm > 2)
                bad(c, "dm");
            e = agxw_g17_encode_sksm_add_kicks_for((enum agxw_g17_data_master)dm, qid, prio,
                                                   stamp, count, out);
        }
        sksm_status(e);
        if (e == 0)
            emit(out, sizeof(out));
        else
            (void)untouched(out, before, sizeof(out));
    }
    else if (strcmp(op, "state_reset") == 0)
    {
        struct agxw_g17_channel_state_reset_values v;
        uint8_t out[AGXW_G17_CHANNEL_STATE_RESET_SIZE];
        memset(&v, 0, sizeof(v));
        load(c, "", reset_fields, COUNT(reset_fields), &v);
        memset(out, 0x5a, sizeof(out));
        agxw_g17_encode_channel_state_reset(&v, out);
        emit(out, sizeof(out));
        snprintf(status, sizeof(status), "OK");
    }
    else if (strcmp(op, "pointer_head") == 0)
    {
        emit_le(agxw_g17_graphics_pointer_head(U32("generation")), 4);
        snprintf(status, sizeof(status), "OK");
    }
    else if (strcmp(op, "pair_complete") == 0)
    {
        struct agxw_g17_graphics_completion g;
        uint64_t v[4];
        memset(&g, 0, sizeof(g));
        g.submitted = U32("g.submitted");
        g.completed = U32("g.completed");
        g.linked = U32("g.linked");
        if (!tuple(c, "g.list", 2, v))
            bad(c, "g.list");
        g.list[0] = v[0];
        g.list[1] = v[1];
        if (!tuple(c, "g.stamps", 2, v))
            bad(c, "g.stamps");
        g.stamps[0] = (uint32_t)narrow(c, "g.stamps", v[0], 32);
        g.stamps[1] = (uint32_t)narrow(c, "g.stamps", v[1], 32);
        if (!tuple(c, "g.signalled", 2, v))
            bad(c, "g.signalled");
        g.signalled[0] = v[0];
        g.signalled[1] = v[1];
        emit_le((uint64_t)agxw_g17_graphics_pair_complete_at(&g, U64("list_address"),
                                                             U32("stamp")),
                1);
        snprintf(status, sizeof(status), "OK");
    }
    else if (strcmp(op, "compute_complete") == 0)
    {
        struct agxw_g17_compute_completion cc;
        uint64_t v[4];
        memset(&cc, 0, sizeof(cc));
        cc.submitted = U32("cc.submitted");
        cc.completed = U32("cc.completed");
        cc.linked = U32("cc.linked");
        if (!tuple(c, "cc.list", 2, v))
            bad(c, "cc.list");
        cc.list[0] = v[0];
        cc.list[1] = v[1];
        cc.stamp = U32("cc.stamp");
        if (!tuple(c, "cc.signalled", 2, v))
            bad(c, "cc.signalled");
        cc.signalled[0] = v[0];
        cc.signalled[1] = v[1];
        emit_le((uint64_t)agxw_g17_compute_complete_at(&cc, U64("list_address"),
                                                       U8("queue_id"), U32("stamp")),
                1);
        snprintf(status, sizeof(status), "OK");
    }
    else
        bad(c, op);
}

/* Next space-separated word of *cursor (terminated in place), or NULL. */
static char *word(char **cursor)
{
    char *s = *cursor, *start;
    while (*s == ' ')
        s++;
    if (!*s)
    {
        *cursor = s;
        return NULL;
    }
    start = s;
    while (*s && *s != ' ')
        s++;
    if (*s)
        *s++ = 0;
    *cursor = s;
    return start;
}

int main(int argc, char **argv)
{
    static struct tc c;
    FILE *in, *out;
    char *text, *line, *hex;
    long size;
    size_t cases = 0;

    if (argc != 3)
    {
        fprintf(stderr, "usage: replay cases.txt results.txt\n");
        return 2;
    }
    in = fopen(argv[1], "rb");
    out = fopen(argv[2], "wb");
    if (!in || !out || fseek(in, 0, SEEK_END) != 0 || (size = ftell(in)) < 0 ||
        fseek(in, 0, SEEK_SET) != 0)
        return 2;
    text = malloc((size_t)size + 1);
    hex = malloc(2 * OUT_MAX + 1);
    if (!text || !hex || fread(text, 1, (size_t)size, in) != (size_t)size)
        return 2;
    text[size] = 0;
    fclose(in);
    for (line = text; *line;)
    {
        char *next = strchr(line, '\n');
        char *id, *op, *tok;
        if (next)
            *next = 0;
        memset(&c, 0, sizeof(c));
        out_len = 0;
        status[0] = 0;
        id = word(&line);
        op = word(&line);
        if (!id || !op)
            return 2;
        while ((tok = word(&line)) != NULL)
        {
            char *eq = strchr(tok, '=');
            if (!eq || c.n == MAX_KEYS)
                return 2;
            *eq = 0;
            c.kv[c.n].key = tok;
            c.kv[c.n].value = eq + 1;
            c.n++;
        }
        run_case(&c, op);
        for (size_t i = 0; i < c.n && !c.error[0]; i++)
            if (!c.kv[i].used)
                bad(&c, c.kv[i].key);
        if (c.error[0])
        {
            snprintf(status, sizeof(status), "%s", c.error);
            out_len = 0;
        }
        for (size_t i = 0; i < out_len; i++)
        {
            static const char digits[] = "0123456789abcdef";
            hex[2 * i] = digits[out_bytes[i] >> 4];
            hex[2 * i + 1] = digits[out_bytes[i] & 15];
        }
        hex[2 * out_len] = 0;
        fprintf(out, "%s %s %s\n", id, status, out_len ? hex : "-");
        cases++;
        if (!next)
            break;
        line = next + 1;
    }
    fclose(out);
    free(text);
    free(hex);
    printf("RESULT CASES %zu\n", cases);
    return 0;
}
