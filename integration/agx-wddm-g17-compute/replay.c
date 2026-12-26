/* SPDX-License-Identifier: MIT */
/* C engine of the G17 compute differential (run.py). Reads the same case file
 * as reference.rs and prints `id status hex` lines in the same format, from
 * drivers/AppleAgxWddm/core/agxw_agx3_compute.c (and the translate/sksm units
 * it calls). Built under ASan/UBSan. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_agx3_compute.h"

/* ---- Reader / writer ------------------------------------------------------------------------ */

struct rd { const uint8_t *b; size_t n, p; };

static const uint8_t *take(struct rd *r, size_t n)
{
    if (r->p + n > r->n) { fprintf(stderr, "short case\n"); exit(2); }
    r->p += n;
    return r->b + r->p - n;
}
static uint8_t u8(struct rd *r) { return take(r, 1)[0]; }
static uint32_t u32(struct rd *r)
{
    const uint8_t *s = take(r, 4);
    return (uint32_t)s[0] | (uint32_t)s[1] << 8 | (uint32_t)s[2] << 16 | (uint32_t)s[3] << 24;
}
static uint64_t u64(struct rd *r)
{
    uint64_t lo = u32(r);
    return lo | (uint64_t)u32(r) << 32;
}
static const uint8_t *blob(struct rd *r, size_t *n)
{
    *n = u32(r);
    return take(r, *n);
}

struct wr { uint8_t *b; size_t n, cap; };

static void wbytes(struct wr *w, const void *v, size_t n)
{
    if (w->n + n > w->cap)
    {
        w->cap = (w->n + n) * 2 + 1024;
        w->b = realloc(w->b, w->cap);
        if (!w->b) exit(3);
    }
    if (n) memcpy(w->b + w->n, v, n);
    w->n += n;
}
static void w8(struct wr *w, uint8_t v) { wbytes(w, &v, 1); }
static void w32(struct wr *w, uint32_t v)
{
    uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    wbytes(w, b, 4);
}
static void w64(struct wr *w, uint64_t v)
{
    w32(w, (uint32_t)v);
    w32(w, (uint32_t)(v >> 32));
}
static void wopt(struct wr *w, uint8_t has, uint64_t v)
{
    w8(w, has ? 1 : 0);
    w64(w, has ? v : 0);
}
static void wstamps(struct wr *w, const struct agxw_g17_uapi_stamps *t)
{
    w32(w, t->start.handle); w32(w, t->start.offset); w32(w, t->end.handle); w32(w, t->end.offset);
}

/* ---- Names ---------------------------------------------------------------------------------- */

static const char *const translate_names[] = {
    "OK", "HeaderTruncated", "PayloadTruncated", "PayloadTail", "CommandType",
    "AttachmentPayloadSize", "AttachmentCount", "AttachmentFields", "AttachmentBarrier",
    "HardwareCommandCount", "BarrierFuture", "QueueUscAlignment", "QueueUscRange", "AddressRange",
    "AddressAlignment", "FlagsUnknownBits", "FlagsUnsupported", "Dimensions", "Layers",
    "UtileDimensions", "Samples", "TilebufferSize", "SamplerCount", "SamplerPair", "HelperProgram",
    "Add3ProofAttachments", "ProgramOffset", "ZlsFields"};
static const char *tname(int s)
{
    return s >= 0 && s <= 27 ? translate_names[s] : "UNKNOWN";
}
static const char *cname(int s)
{
    static const char *const n[] = {"OK", "AddressOverflow", "BufferTooSmall",
                                    "CdmTerminatorBeforeStream"};
    return s >= 0 && s <= 3 ? n[s] : "UNKNOWN";
}
static const char *ename(int s)
{
    static const char *const n[] = {"OK", "EINVAL", "EBUSY", "ENOTSUPP", "EFAULT"};
    return s >= 0 && s <= 4 ? n[s] : "UNKNOWN";
}

/* ---- Address space -------------------------------------------------------------------------- */

#define MAX_REGIONS 64
#define MAX_LOG 64
static struct { uint64_t base, size; uint8_t perm; } regions[MAX_REGIONS];
static uint32_t region_count;
static struct { uint64_t address, size; uint8_t access; } log_[MAX_LOG];
static uint32_t log_count;

static int covers(void *context, uint64_t address, uint64_t size, enum agxw_g17_gpu_access access)
{
    const uint8_t need = access == AGXW_G17_GPU_READ ? 1 : access == AGXW_G17_GPU_WRITE ? 2 : 3;
    (void)context;
    if (log_count < MAX_LOG)
    {
        log_[log_count].address = address;
        log_[log_count].size = size;
        log_[log_count].access = (uint8_t)(need - 1);
    }
    log_count++;
    for (uint32_t i = 0; i < region_count; i++)
    {
        const unsigned __int128 end = (unsigned __int128)address + size;
        if (address >= regions[i].base &&
            end <= (unsigned __int128)regions[i].base + regions[i].size &&
            (regions[i].perm & need) == need)
            return 1;
    }
    return 0;
}

static void wlog(struct wr *w)
{
    w32(w, log_count);
    for (uint32_t i = 0; i < log_count && i < MAX_LOG; i++)
    {
        w64(w, log_[i].address); w64(w, log_[i].size); w8(w, log_[i].access);
    }
    log_count = 0;
}

static struct agxw_g17_translate_space read_space(struct rd *r)
{
    struct agxw_g17_translate_space s;
    memset(&s, 0, sizeof(s));
    s.covers = covers;
    s.usc_base = u64(r);
    s.user_start = u64(r);
    s.user_end = u64(r);
    region_count = u32(r);
    if (region_count > MAX_REGIONS) exit(4);
    for (uint32_t i = 0; i < region_count; i++)
    {
        regions[i].base = u64(r);
        regions[i].size = u64(r);
        regions[i].perm = u8(r);
    }
    log_count = 0;
    return s;
}

/* ---- Serializers (reference.rs Wr) ---------------------------------------------------------- */

static void wcommand(struct wr *w, const struct agxw_g17_compute_command *c)
{
    w32(w, c->flags); w32(w, c->sampler_count); w64(w, c->control_stream_base);
    w64(w, c->control_stream_end); w64(w, c->sampler_heap);
    w32(w, c->helper.binary); w32(w, c->helper.config); w64(w, c->helper.data);
    wstamps(w, &c->timestamps); w64(w, c->scs_layout);
    for (int i = 0; i < 16; i++) w32(w, c->g18_resources[i]);
    w64(w, c->prior_vdm); w64(w, c->prior_cdm);
}

static void wtranslated(struct wr *w, const struct agxw_g17_translated_compute *t)
{
    w64(w, t->compute_sequence);
    wopt(w, t->has_compute_wait_through, t->compute_wait_through);
    wopt(w, t->has_render_wait_through, t->render_wait_through);
    wopt(w, t->has_render_wait_last, t->render_wait_last);
    w64(w, t->usc_exec_base); w64(w, t->control_stream_base); w64(w, t->control_stream_end);
    w64(w, t->control_stream_terminator); w64(w, t->sampler_heap); w32(w, t->sampler_count);
    w8(w, t->attachments.count);
    for (int i = 0; i < 16; i++) { w64(w, t->attachments.entries[i].address); w64(w, t->attachments.entries[i].size); }
    w8(w, t->has_add3_buffers ? 1 : 0);
    for (int i = 0; i < 3; i++) w64(w, t->has_add3_buffers ? t->add3_buffers[i] : 0);
    wstamps(w, &t->timestamps); w64(w, t->scs_layout); w8(w, t->g18_texture_state ? 1 : 0);
    w8(w, t->has_g18_resource_descriptor ? 1 : 0);
    for (int i = 0; i < 23; i++) w32(w, t->has_g18_resource_descriptor ? t->g18_resource_descriptor[i] : 0);
}

static void read_params(struct rd *r, struct agxw_g17_compute_parameters *p)
{
    memset(p, 0, sizeof(*p));
    p->preempt_base = u64(r); p->cdm_base = u64(r); p->dispatch_identity = u64(r);
    p->context_id = u8(r); p->work_ordinal = u8(r); p->robustness = u64(r);
    p->operand_state_base = u64(r); p->private_pool_hw_id = u64(r);
    p->descriptor_control_530 = u64(r); p->descriptor_control_538 = u64(r);
    p->descriptor_flag_60a = u8(r); p->descriptor_flag_60b = u8(r);
}

static void read_owner_command(struct rd *r, struct agxw_g17_translated_compute *c)
{
    memset(c, 0, sizeof(*c));
    c->usc_exec_base = UINT64_C(0x10000000000);
    c->control_stream_base = u64(r);
    c->control_stream_end = u64(r);
    c->control_stream_terminator = c->control_stream_end - 4u;
    c->sampler_heap = u64(r);
    c->sampler_count = u32(r);
    c->has_add3_buffers = u8(r) != 0;
    for (int i = 0; i < 3; i++)
    {
        uint64_t v = u64(r);
        c->add3_buffers[i] = c->has_add3_buffers ? v : 0;
    }
}

/* ---- Owner ---------------------------------------------------------------------------------- */

static const size_t object_bytes[5] = {
    AGXW_G17_COMPUTE_DESCRIPTOR_OBJECT_BYTES, AGXW_G17_COMPUTE_GRAPH_OBJECT_BYTES,
    AGXW_G17_COMPUTE_ENTRY_OBJECT_BYTES, AGXW_G17_COMPUTE_LIST_OBJECT_BYTES,
    AGXW_G17_COMPUTE_SIGNALS_OBJECT_BYTES};
static uint8_t *objects_mem[5];

static void free_objects(void)
{
    for (int i = 0; i < 5; i++) { free(objects_mem[i]); objects_mem[i] = NULL; }
}
static struct agxw_g17_compute_objects objects_view(void)
{
    struct agxw_g17_compute_objects o = {objects_mem[0], objects_mem[1], objects_mem[2],
                                         objects_mem[3], objects_mem[4]};
    return o;
}

static void dump_objects(struct wr *w)
{
    for (int i = 0; i < 5; i++)
    {
        const uint8_t *b = objects_mem[i];
        size_t at = 0, n = object_bytes[i];
        uint32_t runs = 0;
        size_t mark;
        if (b == NULL) { w8(w, 0xff); continue; }
        w8(w, (uint8_t)i);
        mark = w->n;
        w32(w, 0);
        while (at < n)
        {
            size_t start;
            if (b[at] == 0) { at++; continue; }
            start = at;
            while (at < n && b[at] != 0) at++;
            w32(w, (uint32_t)start); w32(w, (uint32_t)(at - start)); wbytes(w, b + start, at - start);
            runs++;
        }
        w->b[mark] = (uint8_t)runs; w->b[mark + 1] = (uint8_t)(runs >> 8);
        w->b[mark + 2] = (uint8_t)(runs >> 16); w->b[mark + 3] = (uint8_t)(runs >> 24);
    }
}

static void u128hex(char *out, uint64_t lo, uint64_t hi)
{
    if (hi != 0) snprintf(out, 40, "%llx%016llx", (unsigned long long)hi, (unsigned long long)lo);
    else snprintf(out, 40, "%llx", (unsigned long long)lo);
}

static void token(char *status, size_t cap, const char *t)
{
    size_t n = strlen(status);
    snprintf(status + n, cap - n, "%s%s", n ? "," : "", t);
}

static void run_owner(struct rd *r, struct wr *w, char *status, size_t cap)
{
    struct agxw_g17_compute_owner owner;
    struct agxw_g17_translated_compute command;
    struct agxw_g17_compute_registration reg;
    uint32_t steps;
    char t[256];

    free_objects();
    owner.storage = u64(r); owner.context_id = u8(r); owner.usc_control = u64(r);
    read_owner_command(r, &command);
    for (int i = 0; i < 5; i++) reg.slot[i] = u64(r);
    reg.scheduler = u64(r);
    steps = u32(r);
    for (uint32_t s = 0; s < steps; s++)
    {
        const uint8_t kind = u8(r);
        struct agxw_g17_compute_objects o = objects_view();
        int e;
        switch (kind)
        {
        case 1:
            if ((e = agxw_g17_compute_install_check(&command, &reg)) == 0)
            {
                for (int i = 0; i < 5; i++) objects_mem[i] = calloc(1, object_bytes[i]);
                o = objects_view();
                if ((e = agxw_g17_compute_install_encode(&o, &owner, &command)) != 0)
                    free_objects();
            }
            snprintf(t, sizeof(t), "NEW:%s", e ? ename(e) : "OK");
            break;
        case 2:
            for (int i = 0; i < 5; i++) reg.slot[i] = u64(r);
            reg.scheduler = u64(r);
            snprintf(t, sizeof(t), "REG");
            break;
        case 3: {
            const uint8_t object = u8(r);
            const uint32_t offset = u32(r);
            size_t n;
            const uint8_t *bytes = blob(r, &n);
            if (objects_mem[object] == NULL) { snprintf(t, sizeof(t), "POKE:NOOWNER"); break; }
            if (offset + n > object_bytes[object]) exit(5);
            memcpy(objects_mem[object] + offset, bytes, n);
            snprintf(t, sizeof(t), "POKE");
            break;
        }
        case 4: {
            const uint32_t generation = u32(r);
            struct agxw_g17_compute_owner next;
            struct agxw_g17_translated_compute next_command;
            (void)u64(r); /* the job's storage: Rust uses the owner's own */
            next.storage = owner.storage;
            next.context_id = u8(r);
            next.usc_control = u64(r);
            read_owner_command(r, &next_command);
            if (objects_mem[0] == NULL) { snprintf(t, sizeof(t), "NEXT:NOOWNER"); break; }
            e = agxw_g17_compute_stage_next(&o, &next, &next_command, generation, &reg);
            snprintf(t, sizeof(t), "NEXT:%s", e ? ename(e) : "OK");
            break;
        }
        case 5: {
            const uint32_t generation = u32(r);
            if (objects_mem[0] == NULL) { snprintf(t, sizeof(t), "PUB:NOOWNER"); break; }
            e = agxw_g17_compute_publish_dispatch(o.graph, generation, &reg);
            snprintf(t, sizeof(t), "PUB:%s", e ? ename(e) : "OK");
            break;
        }
        case 6: {
            uint64_t sig[2];
            uint32_t generation;
            int done = 0;
            sig[0] = u64(r); sig[1] = u64(r);
            generation = u32(r);
            if (objects_mem[0] == NULL) { snprintf(t, sizeof(t), "DONE:NOOWNER"); break; }
            e = agxw_g17_compute_complete(&o, sig, generation, &done);
            if (e) snprintf(t, sizeof(t), "DONE:%s", ename(e));
            else snprintf(t, sizeof(t), "DONE:%d", done ? 1 : 0);
            break;
        }
        case 7: {
            uint32_t c[3];
            if (objects_mem[0] == NULL) { snprintf(t, sizeof(t), "CNT:NOOWNER"); break; }
            agxw_g17_compute_counters(o.graph, c);
            snprintf(t, sizeof(t), "CNT:%x.%x.%x", c[0], c[1], c[2]);
            break;
        }
        case 8:
            if (objects_mem[0] == NULL) { snprintf(t, sizeof(t), "INST:NOOWNER"); break; }
            snprintf(t, sizeof(t), "INST:%d", agxw_g17_compute_installed(o.graph, &reg) ? 1 : 0);
            break;
        case 9: {
            uint64_t sig[2];
            struct agxw_g17_compute_completion c;
            char sh[40];
            sig[0] = u64(r); sig[1] = u64(r);
            if (objects_mem[0] == NULL) { snprintf(t, sizeof(t), "CPL:NOOWNER"); break; }
            agxw_g17_compute_read_completion(&o, sig, &c);
            u128hex(sh, c.signalled[0], c.signalled[1]);
            snprintf(t, sizeof(t), "CPL:%x.%x.%x.%llx.%llx.%x.%s", c.submitted, c.completed, c.linked,
                     (unsigned long long)c.list[0], (unsigned long long)c.list[1], c.stamp, sh);
            break;
        }
        case 10: {
            /* resources.rs publish_application_compute 531-554 */
            const uint8_t dispatch = u8(r) != 0;
            const uint32_t generation = u32(r);
            uint64_t flags[2];
            uint8_t record[AGXW_G17_COMPUTE_OUTER_RECORD_BYTES];
            char fh[40], hex[2 * sizeof(record) + 1];
            flags[0] = u64(r); flags[1] = u64(r);
            e = 0;
            if (objects_mem[0] == NULL)
                e = AGXW_G17_COMPUTE_EINVAL;
            else if (dispatch)
            {
                flags[0] &= ~(UINT64_C(1) << AGXW_G17_COMPUTE_QUEUE_ID);
                e = agxw_g17_compute_publish_dispatch(o.graph, generation, &reg);
            }
            else
                e = agxw_g17_compute_install_record_ready(o.graph);
            if (e == 0)
                e = agxw_g17_compute_outer_record(dispatch, generation, record);
            u128hex(fh, flags[0], flags[1]);
            if (e)
                snprintf(t, sizeof(t), "APP:%s:%s", ename(e), fh);
            else
            {
                for (size_t i = 0; i < sizeof(record); i++) snprintf(hex + 2 * i, 3, "%02x", record[i]);
                snprintf(t, sizeof(t), "APP:OK:%s:%s", hex, fh);
            }
            break;
        }
        default:
            fprintf(stderr, "bad step %u\n", kind);
            exit(6);
        }
        token(status, cap, t);
    }
    dump_objects(w);
    free_objects();
}

/* ---- Cases ---------------------------------------------------------------------------------- */

static void run_case(const char *op, struct rd *r, struct wr *w, char *status, size_t cap)
{
    status[0] = 0;
    if (strcmp(op, "parse") == 0)
    {
        size_t n;
        const uint8_t *p = blob(r, &n);
        struct agxw_g17_compute_command c;
        int e = agxw_g17_parse_compute_command(p, n, &c);
        if (e == 0) wcommand(w, &c);
        snprintf(status, cap, "%s", tname(e));
    }
    else if (strcmp(op, "translate") == 0 || strcmp(op, "submit") == 0)
    {
        struct agxw_g17_translate_space space = read_space(r);
        struct agxw_g17_attachment_list list;
        struct agxw_g17_compute_command c;
        struct agxw_g17_translated_compute t;
        size_t an, pn;
        const uint8_t *a = blob(r, &an), *p = blob(r, &pn);
        int e;
        memset(&t, 0x5a, sizeof(t));
        if ((e = agxw_g17_parse_attachments(a, an, &list)) != 0)
        {
            snprintf(status, cap, "Attach(%s)", tname(e));
            return;
        }
        if (strcmp(op, "translate") == 0)
        {
            if ((e = agxw_g17_parse_compute_command(p, pn, &c)) != 0)
            {
                snprintf(status, cap, "Parse(%s)", tname(e));
                return;
            }
            e = agxw_g17_translate_compute_command(&c, &list, &space, &t);
            if (e == 0) wtranslated(w, &t);
            wlog(w);
            snprintf(status, cap, "%s", tname(e));
            return;
        }
        e = agxw_g17_translate_compute(p, pn, &list, &space, &t);
        if (e == AGXW_G17_TRANSLATE_PAYLOAD_TRUNCATED || e == AGXW_G17_TRANSLATE_PAYLOAD_TAIL)
            snprintf(status, cap, "Parse(%s)", tname(e));
        else if (e == AGXW_G17_TRANSLATE_PRIOR_REFUSED)
            snprintf(status, cap, "Prior");
        else
        {
            if (e == 0) wtranslated(w, &t);
            wlog(w);
            if (e == 0) snprintf(status, cap, "OK");
            else if (e == AGXW_G17_COMPUTE_PROFILE_REFUSED) snprintf(status, cap, "Profile");
            else if (e == AGXW_G17_COMPUTE_STREAM_REFUSED) snprintf(status, cap, "Stream");
            else snprintf(status, cap, "Translate(%s)", tname(e));
        }
    }
    else if (strcmp(op, "registers") == 0)
    {
        struct agxw_g17_compute_parameters p;
        struct agxw_g17_compute_register regs[AGXW_G17_COMPUTE_REGISTER_COUNT];
        uint32_t len;
        uint8_t fill, *buf;
        int e, b;
        read_params(r, &p);
        len = u32(r);
        fill = u8(r);
        buf = malloc(len ? len : 1);
        memset(buf, fill, len);
        e = agxw_g17_encode_compute_registers(&p, buf, len);
        wbytes(w, buf, len);
        b = agxw_g17_build_compute_registers(&p, regs);
        w8(w, b == 0 ? 1 : 0);
        if (b == 0)
            for (int i = 0; i < 40; i++) { w32(w, regs[i].number); w64(w, regs[i].value); }
        free(buf);
        snprintf(status, cap, "%s", cname(e));
    }
    else if (strcmp(op, "descriptor") == 0)
    {
        struct agxw_g17_compute_descriptor d;
        uint32_t len;
        uint8_t fill, *buf;
        int e;
        memset(&d, 0, sizeof(d));
        read_params(r, &d.registers);
        d.submit_sequence = u64(r); d.scheduler_record = u64(r); d.descriptor_low_alias = u64(r);
        d.cdm_terminator = u64(r); d.dispatch_stamps[0] = u64(r); d.dispatch_stamps[1] = u64(r);
        d.event_machine_stamp = u32(r); d.queue_id = u32(r); d.queue_ordinal = u32(r);
        d.has_event = u8(r); d.submission_index = u32(r); d.status[0] = u64(r); d.status[1] = u64(r);
        d.shared_control = u64(r); d.shared_control_enabled = u8(r);
        memcpy(d.event_metadata, take(r, 16), 16);
        d.zero_page = u64(r); d.completion_identity = u8(r); d.descriptor_work_ordinal = u32(r);
        len = u32(r);
        fill = u8(r);
        buf = malloc(len ? len : 1);
        memset(buf, fill, len);
        e = agxw_g17_encode_compute_descriptor(&d, buf, len);
        wbytes(w, buf, len);
        free(buf);
        snprintf(status, cap, "%s", cname(e));
    }
    else if (strcmp(op, "session") == 0)
    {
        const uint8_t application = u8(r), crashed = u8(r);
        const uint32_t graphics = u32(r), compute = u32(r);
        const uint8_t owner_exists = u8(r);
        const uint32_t outer = u32(r);
        uint32_t generation = 0xdeadbeef;
        int e = agxw_g17_compute_session_admit(application, crashed, graphics, compute, owner_exists,
                                               outer, &generation);
        if (e) snprintf(status, cap, "%s", ename(e));
        else { w32(w, generation); snprintf(status, cap, "OK"); }
    }
    else if (strcmp(op, "owner") == 0)
        run_owner(r, w, status, cap);
    else
    {
        fprintf(stderr, "bad op %s\n", op);
        exit(7);
    }
}

static int hexval(int c)
{
    return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10;
}

int main(int argc, char **argv)
{
    FILE *f;
    char *line = NULL;
    size_t linecap = 0;
    ssize_t got;
    static char status[1 << 16];
    if (argc < 2 || (f = fopen(argv[1], "r")) == NULL) return 1;
    while ((got = getline(&line, &linecap, f)) > 0)
    {
        char *id = strtok(line, " \n"), *op = strtok(NULL, " \n"), *hex = strtok(NULL, " \n");
        size_t hn = hex ? strlen(hex) : 0;
        uint8_t *in = malloc(hn / 2 + 1);
        struct rd r;
        struct wr w = {NULL, 0, 0};
        for (size_t i = 0; i < hn / 2; i++)
            in[i] = (uint8_t)(hexval(hex[2 * i]) << 4 | hexval(hex[2 * i + 1]));
        r.b = in; r.n = hn / 2; r.p = 0;
        run_case(op, &r, &w, status, sizeof(status));
        printf("%s %s ", id, status);
        for (size_t i = 0; i < w.n; i++) printf("%02x", w.b[i]);
        printf("\n");
        free(w.b);
        free(in);
    }
    free(line);
    fclose(f);
    return 0;
}
