/* SPDX-License-Identifier: MIT */
/*
 * The takeover of a running PMP (../ApplePmpHandover.h lists what can go wrong). Two equal simulated
 * PMPs with their memory, DART, mailbox and PTD: one keeps its driver, the other gets a new one in
 * between. After that both get the same messages, and the PMP must not be able to tell them apart:
 * same answers, same memory, same votes. Then every way the record or the page tables can be wrong.
 */
#include "../ApplePmpHandover.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL %s:%d (%s): %s\n", __FILE__, __LINE__, g_case, #x);              \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

#define PAGE          APPLE_PMP_DART_PAGE_SIZE
#define RAM_SIZE      (8u * 1024u * 1024u)
#define SID           1u
#define LOG_MAX       8192u
#define PTD_SIZE      0x20000u
#define PTD_UPDATE    0x10000u
#define PTD_STATUS    1u
#define PTD_DVFS      0x10u
#define PTD_PS_REQ    0x20u
#define PTD_PS_ACK    0x21u
#define PTD_MC_QUOTA  0x30u
#define PTD_MC_CMD    0x31u
#define PTD_MC_ACK    0x33u
#define PTD_SOC_DVFS  0x200u
#define SOC_DEVICES   8u
#define PROPS         7u
#define RANGES        7u
#define MSG(op, arg)  (((uint64_t)(op) << 48) | (uint64_t)(arg))

static const char *g_case = "";

struct config {
    const char *name;
    uint32_t chip;
    uint32_t dart_type;
    bool     locked;
    bool     four_level;
    uint64_t ram_base;
    uint64_t vm_base;
};

static const struct config configs[] = {
    { "t8142", 0x8142u, AURA_PMP_DART_T8110, false, true, 0x18000000000u, 0x10000000000u },
    { "t8142 locked", 0x8142u, AURA_PMP_DART_T8110, true, true, 0x18000000000u, 0x10000000000u },
    { "t8132", 0x8132u, AURA_PMP_DART_T8110, false, false, 0x18000000000u, 0u },
    { "t8132 locked", 0x8132u, AURA_PMP_DART_T8110, true, false, 0x18000000000u, 0u },
    { "t6031", 0x6031u, AURA_PMP_DART_T8110, true, true, 0x18000000000u, 0u },
    { "t6030", 0x6030u, AURA_PMP_DART_T8110, false, true, 0x18000000000u, 0u },
    { "t6000", 0x6000u, AURA_PMP_DART_T6000, false, false, 0x18000000000u, 0u },
    { "t6020", 0x6020u, AURA_PMP_DART_T6000, true, false, 0x18000000000u, 0u },
    { "t8112", 0x8112u, AURA_PMP_DART_T8020, false, false, 0x800000000u, 0u },
    { "t8103", 0x8103u, AURA_PMP_DART_T8020, false, false, 0x800000000u, 0u },
    { "t8103 locked", 0x8103u, AURA_PMP_DART_T8020, true, false, 0x800000000u, 0u },
    { "no dart", 0x8142u, AURA_PMP_DART_NONE, false, false, 0x18000000000u, 0u },
};
#define CONFIGS (sizeof(configs) / sizeof(configs[0]))

struct blob {
    AURA_PMP_HANDOFF_HEADER h;
    AURA_PMP_PROP_ENTRY     props[PROPS + 3u];
    uint8_t                 ptd_range[RANGES][32];
    uint8_t                 domain[2][28];
    uint8_t                 soc[SOC_DEVICES][0x7C];
    uint8_t                 group[8];
    uint8_t                 value[12];
    uint8_t                 one[4];
    uint8_t                 stream[44];
};

/* The hardware: what stays while the drivers change. */
struct machine {
    const struct config *cfg;
    struct blob blob;
    uint8_t *ram;
    size_t   used;
    uint32_t dart[0x1000];
    uint32_t asc_cpu_control;
    uint32_t asc_cpu_status;
    uint32_t mbox_a2i_control;
    uint64_t ptd[PTD_UPDATE / 16u];
    bool     floor_written[PTD_UPDATE / 16u];
    uint64_t in[64];
    uint32_t in_ep[64];
    uint32_t in_head, in_tail;
    uint64_t sent[LOG_MAX];
    uint32_t sent_ep[LOG_MAX];
    uint32_t sent_count;
    uint32_t dart_writes, ptd_writes, floor_reads;
    size_t   mapped;
};

struct driver {
    struct apple_pmp_dart      dart;
    struct ntasi_asc_transport asc;
    struct ntasi_rtkit_runtime rtkit;
    struct apple_pmp_protocol  proto;
    struct apple_pmp_report    report;
};

static void put32(uint8_t *p, uint32_t v)
{
    memcpy(p, &v, sizeof(v));
}

static uint32_t dart_read32(void *ctx, uint32_t offset)
{
    return ((struct machine *)ctx)->dart[offset / 4u];
}

static void dart_write32(void *ctx, uint32_t offset, uint32_t value)
{
    struct machine *m = ctx;

    m->dart[offset / 4u] = value;
    m->dart_writes++;
}

/* A page is left free behind each buffer, so that two buffers are never one piece. */
static int alloc_dma(void *ctx, size_t size, void **va, uint64_t *pa)
{
    struct machine *m = ctx;

    if (size > RAM_SIZE - m->used)
        return -1;
    *va = m->ram + m->used;
    *pa = m->cfg->ram_base + m->used;
    memset(*va, 0, size);
    m->used += size + PAGE;
    return 0;
}

static void free_dma(void *ctx, void *va, size_t size)
{
    (void)ctx;
    (void)va;
    (void)size;
}

static void *map_phys(void *ctx, uint64_t pa, size_t size)
{
    struct machine *m = ctx;

    if (pa < m->cfg->ram_base || pa - m->cfg->ram_base >= RAM_SIZE ||
        size > RAM_SIZE - (pa - m->cfg->ram_base))
        return NULL;
    m->mapped += size;
    return m->ram + (pa - m->cfg->ram_base);
}

static void unmap_phys(void *ctx, void *va, size_t size)
{
    struct machine *m = ctx;

    CHECK((uint8_t *)va >= m->ram && (uint8_t *)va < m->ram + RAM_SIZE && m->mapped >= size);
    m->mapped -= size;
}

static struct apple_pmp_dart_ops dart_ops(struct machine *m)
{
    struct apple_pmp_dart_ops ops = { .ctx = m, .read32 = dart_read32, .write32 = dart_write32,
                                      .alloc_dma = alloc_dma, .free_dma = free_dma,
                                      .map_phys = map_phys, .unmap_phys = unmap_phys };

    return ops;
}

static uint32_t asc_cpu_read32(void *ctx, uint32_t offset)
{
    struct machine *m = ctx;

    if (offset == NTASI_ASC_CPU_CONTROL)
        return m->asc_cpu_control;
    if (offset == NTASI_ASC_CPU_STATUS)
        return m->asc_cpu_status;
    return 0u;
}

static void asc_cpu_write32(void *ctx, uint32_t offset, uint32_t value)
{
    struct machine *m = ctx;

    if (offset == NTASI_ASC_CPU_CONTROL)
        m->asc_cpu_control = value;
}

static uint32_t mbox_read32(void *ctx, uint32_t offset)
{
    struct machine *m = ctx;

    if (offset == NTASI_ASC_MBOX_A2I_CONTROL)
        return m->mbox_a2i_control;
    if (offset == NTASI_ASC_MBOX_I2A_CONTROL && m->in_head == m->in_tail)
        return NTASI_ASC_MBOX_CONTROL_EMPTY;
    return 0u;
}

static uint64_t mbox_read64(void *ctx, uint32_t offset)
{
    struct machine *m = ctx;

    if (offset == NTASI_ASC_MBOX_I2A_RECV0)
        return m->in[m->in_head];
    CHECK(offset == NTASI_ASC_MBOX_I2A_RECV1);
    return m->in_ep[m->in_head++];
}

static void mbox_write64(void *ctx, uint32_t offset, uint64_t value)
{
    struct machine *m = ctx;

    CHECK(m->sent_count < LOG_MAX);
    if (offset == NTASI_ASC_MBOX_A2I_SEND0) {
        m->sent[m->sent_count] = value;
        return;
    }
    CHECK(offset == NTASI_ASC_MBOX_A2I_SEND1);
    m->sent_ep[m->sent_count++] = (uint32_t)value;
    /* A device-power command is answered. */
    if ((uint32_t)value == APPLE_PMP_APP_ENDPOINT &&
        (m->sent[m->sent_count - 1u] >> 44) == ((UINT64_C(1) << 9) | 0x0Fu)) {
        CHECK(m->in_tail < 64u);
        m->in_ep[m->in_tail] = APPLE_PMP_APP_ENDPOINT;
        m->in[m->in_tail++] = ((UINT64_C(1) << 9) | 0x10u) << 44;
    }
}

static uint64_t ptd_read64(void *ctx, uint32_t offset)
{
    struct machine *m = ctx;
    const uint32_t entry = offset / 16u;

    if (m->floor_written[entry])
        m->floor_reads++; /* V13 */
    return m->ptd[entry];
}

static uint32_t ptd_read32(void *ctx, uint32_t offset)
{
    return (uint32_t)ptd_read64(ctx, offset);
}

static void ptd_write64(void *ctx, uint32_t offset, uint64_t value)
{
    struct machine *m = ctx;
    const uint32_t entry = (offset - PTD_UPDATE) / 8u;

    m->ptd[entry] = value;
    m->ptd_writes++;
    if (entry >= PTD_SOC_DVFS)
        m->floor_written[entry] = true;
    if (entry == PTD_PS_REQ)
        m->ptd[PTD_PS_ACK] = value;
    if (entry == PTD_MC_CMD)
        m->ptd[PTD_MC_ACK] = value;
}

static void delay_us(void *ctx, uint32_t us)
{
    (void)ctx;
    (void)us;
}

static int allocate_shared(void *ctx, uint8_t endpoint, size_t size,
                           struct ntasi_rtkit_shared_buffer *buffer)
{
    struct driver *d = ctx;

    (void)endpoint;
    buffer->size = size;
    return apple_pmp_dart_alloc_buffer(&d->dart, size, &buffer->cpu_address,
                                       &buffer->device_address);
}

static void add_prop(struct blob *b, uint32_t i, const char *name, const void *data, size_t size)
{
    strcpy(b->props[i].Name, name);
    b->props[i].DataOffset = (uint32_t)((const uint8_t *)data - (const uint8_t *)b);
    b->props[i].DataSize = (uint32_t)size;
}

static void make_blob(struct blob *b, const struct config *cfg)
{
    static const struct {
        uint32_t id, base, count;
    } ranges[RANGES] = { { 2u, PTD_STATUS, 1u }, { 3u, PTD_DVFS, 4u }, { 10u, PTD_PS_REQ, 1u },
                         { 11u, PTD_PS_ACK, 1u }, { 12u, PTD_SOC_DVFS, SOC_DEVICES },
                         { 15u, PTD_MC_QUOTA, 2u }, { 18u, PTD_MC_ACK - 1u, 2u } };
    static const char *const ones[4] = { "mc_quota_req_ptd_count", "mc_quota_rsp_ptd_count",
                                         "mc_cmd_ptd_count", "mc_cmd_ack_ptd_count" };
    static const char *const names[SOC_DEVICES] = { "EACC", "PACC0", "PACC1", "AGX",
                                                    "DISPINT", "DISPEXT0", "DISPEXT1", "ANS" };
    const uint64_t group = 0xFFu;
    uint32_t i;

    memset(b, 0, sizeof(*b));
    b->h.Magic = AURA_PMP_HANDOFF_MAGIC;
    b->h.Version = AURA_PMP_HANDOFF_VERSION;
    b->h.TotalSize = sizeof(*b);
    b->h.Flags = AURA_PMP_FLAG_HAS_PTD;
    b->h.ChipId = cfg->chip;
    b->h.PtdBase = 0x1000u;
    b->h.PtdSize = PTD_SIZE;
    b->h.PtdUpdateOffset = PTD_UPDATE;
    b->h.DartType = cfg->dart_type;
    b->h.DartSid = SID;
    b->h.PioRangeCount = 2u;
    b->h.PioRanges[0].PhysBase = 0x200000000u;
    b->h.PioRanges[0].Size = 0x8000u;
    b->h.PioRanges[1].PhysBase = 0x210000000u;
    b->h.PioRanges[1].Size = 0x100u;
    b->h.PropCount = PROPS + 3u;
    b->h.PropTableOffset = (uint32_t)offsetof(struct blob, props);
    for (i = 0; i < RANGES; i++) {
        put32(b->ptd_range[i], ranges[i].id);
        put32(b->ptd_range[i] + 4, ranges[i].base);
        put32(b->ptd_range[i] + 8, ranges[i].count);
    }
    for (i = 0; i < 2u; i++) {
        put32(b->domain[i], i + 1u);
        put32(b->domain[i] + 4, 4u + i);
    }
    for (i = 0; i < SOC_DEVICES; i++) {
        put32(b->soc[i], i + 1u);
        put32(b->soc[i] + 0x18, 1u + i % 2u);
        put32(b->soc[i] + 0x2C, 1u);
        memcpy(b->soc[i] + 0x74, names[i], strlen(names[i]));
    }
    memcpy(b->group, &group, sizeof(group));
    memcpy(b->value, "twelve bytes", 12u);
    add_prop(b, 0, "ptd-range", b->ptd_range, sizeof(b->ptd_range));
    add_prop(b, 1, "dvfs-domain", b->domain, sizeof(b->domain));
    add_prop(b, 2, "soc-device", b->soc, sizeof(b->soc));
    add_prop(b, 3, "soc-device-ps-group", b->group, sizeof(b->group));
    add_prop(b, 4, "a-property", b->value, sizeof(b->value));
    put32(b->one, 1u);
    put32(b->stream + 0x18, 3u);
    add_prop(b, 5, "mcache-stream", b->stream, sizeof(b->stream));
    for (i = 0; i < 4u; i++)
        add_prop(b, 6u + i, ones[i], b->one, sizeof(b->one));
    b->h.Crc32 = AuraPmpCrc32((const uint8_t *)b + 16u, b->h.TotalSize - 16u);
    CHECK(AuraPmpValidateHandoff(b, sizeof(*b)));
}

/* A DART the firmware set up and locked, with entries of its own in the root table. */
static void lock_dart(struct machine *m)
{
    void *va;
    uint64_t pa;
    uint64_t *root;

    CHECK(alloc_dma(m, PAGE, &va, &pa) == 0);
    root = va;
    if (m->cfg->dart_type == AURA_PMP_DART_T8110) {
        void *l1;
        uint64_t l1_pa;

        if (m->cfg->four_level) {
            CHECK(alloc_dma(m, PAGE, &l1, &l1_pa) == 0);
            root[16] = (l1_pa >> 14 << 10) | 1u;
            ((uint64_t *)l1)[1] = (l1_pa >> 14 << 10) | 1u;
        } else {
            root[16] = (pa >> 14 << 10) | 1u;
        }
        m->dart[0x200 / 4] = 1u;
        m->dart[(0x1000 + 4u * SID) / 4u] = 1u | (m->cfg->four_level ? 8u : 0u);
        m->dart[(0x1400 + 4u * SID) / 4u] = (uint32_t)(pa >> 14 << 2) | 1u;
    } else {
        m->dart[0x60 / 4] = 1u << 15;
        m->dart[(0x100 + 4u * SID) / 4u] = 1u << 7;
        m->dart[(0x200 + 16u * SID) / 4u] = (uint32_t)(pa >> 12) | (1u << 31);
    }
}

static void machine_init(struct machine *m, const struct config *cfg)
{
    memset(m, 0, sizeof(*m));
    m->cfg = cfg;
    m->ram = calloc(1, RAM_SIZE);
    CHECK(m->ram != NULL);
    m->used = 3u * PAGE;
    make_blob(&m->blob, cfg);
    m->dart[0] = 14u << 24;
    m->dart[0xC / 4] = 16u;
    m->ptd[PTD_STATUS] = 1u;
    m->ptd[PTD_DVFS] = 0xFFu;
    if (cfg->locked)
        lock_dart(m);
}

/* What the driver sets up before it boots the PMP, or before it takes it over. */
static void driver_init(struct driver *d, struct machine *m)
{
    const struct ntasi_asc_ops asc_ops = { .cpu_read32 = asc_cpu_read32,
                                           .cpu_write32 = asc_cpu_write32,
                                           .mailbox_read32 = mbox_read32,
                                           .mailbox_read64 = mbox_read64,
                                           .mailbox_write64 = mbox_write64 };
    const struct ntasi_rtkit_runtime_ops rtkit_ops = { .allocate_shared = allocate_shared };
    const struct apple_pmp_ptd_ops ptd_ops = { m, ptd_read32, ptd_read64, ptd_write64, delay_us };
    const struct apple_pmp_soc_profile *profile = apple_pmp_lookup_profile(m->cfg->chip);

    memset(d, 0, sizeof(*d));
    apple_pmp_report_init(&d->report, &ptd_ops, profile, &m->blob.h, &m->blob);
    CHECK(ntasi_asc_init(&d->asc, &asc_ops, m, 8u) == NTASI_ASC_OK);
    CHECK(ntasi_rtkit_runtime_init(&d->rtkit, &d->asc, &rtkit_ops, d, 8u) == NTASI_RTKIT_RUNTIME_OK);
    d->rtkit.compat_flags = NTASI_RTKIT_COMPAT_LINUX_BUFFERS | NTASI_RTKIT_COMPAT_OSLOG_SILENT |
                            NTASI_RTKIT_COMPAT_TOLERATE_SYSTEM;
    apple_pmp_protocol_init(&d->proto, profile, &m->blob.h, &m->blob, &d->dart, &d->rtkit);
}

static struct apple_pmp_session session(struct driver *d)
{
    struct apple_pmp_session s = { &d->dart, &d->rtkit, &d->proto, &d->report };

    return s;
}

/* The PMP sends something; the driver works it off. */
static void pmp_sends(struct machine *m, struct driver *d, uint32_t endpoint, uint64_t payload)
{
    struct ntasi_asc_message app;
    int rc;

    m->in_head = m->in_tail = 0;
    m->in[m->in_tail] = payload;
    m->in_ep[m->in_tail++] = endpoint;
    rc = ntasi_rtkit_runtime_service(&d->rtkit, &app);
    CHECK(rc == NTASI_RTKIT_RUNTIME_OK || rc == NTASI_RTKIT_RUNTIME_APP_MESSAGE);
    if (rc == NTASI_RTKIT_RUNTIME_APP_MESSAGE)
        (void)apple_pmp_protocol_handle_ep20(&d->proto, app.payload);
}

static uint64_t last_answer(const struct machine *m)
{
    CHECK(m->sent_count > 0u);
    return m->sent[m->sent_count - 1u] & UINT64_C(0xFFFFFFFFFFFF);
}

static uint64_t pmp_malloc(struct machine *m, struct driver *d, uint32_t size)
{
    pmp_sends(m, d, 0x20u, MSG(0x12u, size));
    return last_answer(m);
}

static uint8_t *pmp_memory(struct machine *m, struct driver *d, uint64_t dva)
{
    uint8_t *va = apple_pmp_dart_lookup(&d->dart, dva, NULL);

    CHECK(va != NULL && va >= m->ram && va < m->ram + RAM_SIZE);
    return va;
}

static void pmp_registers(struct machine *m, struct driver *d, uint64_t desc, const char *name,
                          uint32_t len, uint32_t id)
{
    uint8_t *va = pmp_memory(m, d, desc);

    memset(va, 0, 0x4C);
    strcpy((char *)va, name);
    put32(va + 0x40, len);
    put32(va + 0x48, id);
    pmp_sends(m, d, 0x20u, MSG(0x32u, desc));
}

/* Where the addresses the PMP asked for are kept on its side. */
struct pmp_side {
    uint64_t desc, freed_small, freed_big, work;
};

static void boot(struct machine *m, struct driver *d, struct pmp_side *p)
{
    const struct apple_pmp_dart_ops ops = dart_ops(m);
    uint32_t i;

    memset(p, 0, sizeof(*p));
    driver_init(d, m);
    if (m->cfg->dart_type != AURA_PMP_DART_NONE)
        CHECK(apple_pmp_dart_init(&d->dart, &ops, m->cfg->dart_type, SID,
                                  d->proto.profile->dma_bits, m->cfg->vm_base,
                                  m->cfg->vm_base != 0u ? 0x20000000u : 0u) == APPLE_PMP_DART_OK);
    CHECK(d->dart.locked == m->cfg->locked && d->dart.four_level == m->cfg->four_level);
    apple_pmp_report_pre_seed_boot_devices(&d->report);

    d->rtkit.iop_power = NTASI_RTKIT_POWER_ON;
    d->rtkit.ap_power = NTASI_RTKIT_POWER_ON;
    d->rtkit.hello_version = 12u;
    d->rtkit.system_endpoints = 0x11Eu;
    d->rtkit.advertised_endpoints[0] = 0x11Fu;
    d->rtkit.advertised_endpoints[1] = 1u;
    d->rtkit.started_endpoints[0] = 0x11Eu;
    d->rtkit.started_endpoints[1] = 1u;
    d->rtkit.boot_step = NTASI_RTKIT_BOOT_STEP_DONE;
    d->rtkit.booted = true;
    m->asc_cpu_control = NTASI_ASC_CPU_CONTROL_START;
    m->asc_cpu_status = NTASI_ASC_CPU_STATUS_RUNNING;
    m->mbox_a2i_control = NTASI_ASC_MBOX_CONTROL_ENABLE;

    if (m->cfg->dart_type == AURA_PMP_DART_NONE) {
        /* The firmware places the buffers itself. */
        for (i = 1; i <= 4u; i <<= 1)
            pmp_sends(m, d, i, (UINT64_C(1) << 52) | (UINT64_C(4) << 44) | (0x1000000u * i));
    } else {
        pmp_sends(m, d, 1u, (UINT64_C(1) << 52) | (UINT64_C(9) << 44));
        pmp_sends(m, d, 2u, (UINT64_C(1) << 52) | (UINT64_C(4) << 44));
        pmp_sends(m, d, 4u, (UINT64_C(1) << 52) | (UINT64_C(4) << 44));
    }
    if (d->proto.profile->pmp_v1) {
        pmp_sends(m, d, 0x20u, 0u);
        CHECK(d->proto.v1_shmem_va != NULL);
        pmp_sends(m, d, 0x20u, UINT64_C(0x203) << 44);
        CHECK(d->proto.v1_ready);
    } else {
        pmp_sends(m, d, 0x20u, MSG(0x10u, 0u));
    }
    if (m->cfg->dart_type != AURA_PMP_DART_NONE && !d->proto.profile->pmp_v1) {
        uint64_t arg = pmp_malloc(m, d, 16u);
        uint64_t value = pmp_malloc(m, d, 0x5000u);

        memcpy(pmp_memory(m, d, arg), &value, sizeof(value));
        pmp_sends(m, d, 0x20u, MSG(0x30u, arg));
        CHECK(d->proto.has_value_buf);
        p->desc = pmp_malloc(m, d, 0x100u);
        p->freed_small = pmp_malloc(m, d, 0x100u);
        p->freed_big = pmp_malloc(m, d, 0x24000u);
        p->work = pmp_malloc(m, d, 0x31000u);
        for (i = 0; i < 40u; i++)
            pmp_registers(m, d, p->desc, i % 3u == 0u ? "a-property" : "other", i % 3u == 0u ? 0u : i,
                          100u + i);
        CHECK(d->proto.ioreg_matched_prop == 14u);
        pmp_sends(m, d, 0x20u, MSG(0x14u, p->freed_small));
        pmp_sends(m, d, 0x20u, MSG(0x14u, p->freed_big));
        CHECK(apple_pmp_dart_lookup(&d->dart, p->freed_big, NULL) == NULL);
        memset(pmp_memory(m, d, p->work), 0x5A, 0x31000u);
    }
    apple_pmp_report_claim_boot_devices(&d->report);
    (void)apple_pmp_report_agx_handshake(&d->report, &d->proto, true);
}

/* The driver's poll, for longer than the floor's confirmation may take. */
static void gpu_works(struct driver *d)
{
    uint32_t i;

    apple_pmp_report_set_gpu_busy(&d->report, true);
    for (i = 0; i < 40u; i++) {
        if (!d->report.mc_initialized)
            CHECK(apple_pmp_report_init_mcache(&d->report) == 0 && d->report.mc_initialized);
        apple_pmp_report_tick_30ms(&d->report);
    }
}

/* The last act of a driver that goes, and the way back in without a change (a display off and on). */
static void leave(struct machine *m, struct driver *d, struct apple_pmp_handover_record *r)
{
    struct apple_pmp_session s = session(d);

    apple_pmp_report_quiesce_floors(&d->report);
    if (r != NULL)
        apple_pmp_handover_save(r, &s, m->blob.h.Crc32);
}

/* Every mapping is given back, also after a takeover that did not work. */
static void finish(struct machine *m, struct driver *a, struct driver *b)
{
    apple_pmp_dart_unmap(&a->dart);
    apple_pmp_dart_unmap(&b->dart);
    CHECK(m->mapped == 0u);
    free(m->ram);
}

static enum apple_pmp_handover_result take(struct machine *m, struct driver *d,
                                           const struct apple_pmp_handover_record *r)
{
    const struct apple_pmp_dart_ops ops = dart_ops(m);
    struct apple_pmp_session s;
    enum apple_pmp_handover_result res;
    size_t mapped_before;

    apple_pmp_dart_unmap(&d->dart);
    mapped_before = m->mapped;
    driver_init(d, m);
    s = session(d);
    res = apple_pmp_handover_load(r, &s, &ops, m->cfg->dart_type, SID);
    if (res != APPLE_PMP_HANDOVER_TAKE) {
        CHECK(m->mapped == mapped_before && d->dart.table_count == 0u);
        apple_pmp_dart_unmap(&d->dart); /* caller cleanup stays idempotent */
        CHECK(m->mapped == mapped_before);
    }
    return res;
}

/* The PMP's session goes on: everything that depends on what was before. */
static void go_on(struct machine *m, struct driver *d, const struct pmp_side *p)
{
    uint32_t i;

    apple_pmp_report_reclaim_after_sleep(&d->report, &d->proto);
    gpu_works(d);
    pmp_sends(m, d, 1u, UINT64_C(7) << 52);
    pmp_sends(m, d, 2u, UINT64_C(5) << 52 | 3u);
    if (p->desc != 0u) {
        uint64_t got;

        for (i = 0; i < 42u; i++) {
            pmp_sends(m, d, 0x20u, MSG(0x34u, i));
            pmp_sends(m, d, 0x20u, MSG(0x36u, 100u + i));
        }
        pmp_registers(m, d, p->desc, "a-property", 0u, 200u);
        CHECK(last_answer(m) == ((d->proto.profile->register_ack_index ? UINT64_C(41) << 32 : 0u) |
                                 sizeof(m->blob.value)));
        got = pmp_malloc(m, d, 0x80u);
        CHECK(got == p->freed_small);
        CHECK(pmp_malloc(m, d, 0x20000u) == p->freed_big);
        for (i = 0; i < 6u; i++) {
            got = pmp_malloc(m, d, 0x4001u);
            CHECK(got > p->work);
            memset(pmp_memory(m, d, got), (int)i, 0x8000u);
        }
        pmp_sends(m, d, 0x20u, MSG(0x14u, p->work));
        CHECK(apple_pmp_dart_lookup(&d->dart, p->work, NULL) == NULL);
        pmp_sends(m, d, 0x20u, MSG(0x10u, 0u)); /* sent once only: no answer */
        pmp_sends(m, d, 0x20u, MSG(0x30u, p->desc)); /* as above */
    }
    if (d->proto.profile->pmp_v1)
        pmp_sends(m, d, 0x20u, 0u);
    (void)apple_pmp_report_agx_handshake(&d->report, &d->proto, false);
    (void)apple_pmp_report_agx_handshake(&d->report, &d->proto, true);
}

static bool same_machine(const struct machine *a, const struct machine *b)
{
    return a->sent_count == b->sent_count && a->used == b->used &&
           memcmp(a->sent, b->sent, sizeof(a->sent)) == 0 &&
           memcmp(a->sent_ep, b->sent_ep, sizeof(a->sent_ep)) == 0 &&
           memcmp(a->dart, b->dart, sizeof(a->dart)) == 0 &&
           memcmp(a->ptd, b->ptd, sizeof(a->ptd)) == 0 && memcmp(a->ram, b->ram, RAM_SIZE) == 0;
}

static struct machine kept, changed;
static struct driver  old_driver, new_driver;
static struct apple_pmp_handover_record record;

static bool same_buffer(const struct ntasi_rtkit_shared_buffer *a,
                        const struct ntasi_rtkit_shared_buffer *b)
{
    const uint8_t *in_a = a->cpu_address, *in_b = b->cpu_address;

    CHECK(a->device_address != 0u);
    return a->device_address == b->device_address && a->size == b->size &&
           (in_a != NULL ? in_b != NULL && in_a - kept.ram == in_b - changed.ram : in_b == NULL);
}

/* The PMP cannot tell a new driver from the old one, however often it changes. */
static void test_goes_on(const struct config *cfg, bool slept)
{
    struct pmp_side p, q;
    uint32_t round;

    machine_init(&kept, cfg);
    machine_init(&changed, cfg);
    boot(&kept, &old_driver, &p);
    boot(&changed, &new_driver, &q);
    gpu_works(&old_driver);
    gpu_works(&new_driver);
    CHECK(memcmp(&p, &q, sizeof(p)) == 0 && same_machine(&kept, &changed));
    leave(&kept, &old_driver, NULL);
    for (round = 0; round < 3u; round++) {
        const size_t used = changed.used;
        const uint32_t dart_writes = changed.dart_writes, sent = changed.sent_count;
        uint32_t ptd_writes;

        leave(&changed, &new_driver, &record);
        ptd_writes = changed.ptd_writes;
        CHECK(apple_pmp_handover_plan(true, true, &record, sizeof(record), changed.blob.h.Crc32) ==
              APPLE_PMP_HANDOVER_TAKE);
        CHECK(take(&changed, &new_driver, &record) == APPLE_PMP_HANDOVER_TAKE);
        CHECK(changed.dart_writes == dart_writes && changed.ptd_writes == ptd_writes &&
              changed.sent_count == sent && changed.used == used);
    }
    CHECK(same_machine(&kept, &changed));
    CHECK(same_buffer(&old_driver.rtkit.crashlog, &new_driver.rtkit.crashlog) &&
          same_buffer(&old_driver.rtkit.syslog, &new_driver.rtkit.syslog) &&
          same_buffer(&old_driver.rtkit.ioreport, &new_driver.rtkit.ioreport));
    CHECK(new_driver.dart.live_allocs == old_driver.dart.live_allocs &&
          new_driver.dart.live_bytes == old_driver.dart.live_bytes &&
          new_driver.proto.pmp_malloc_bytes == old_driver.proto.pmp_malloc_bytes);
    if (slept) { /* V14 */
        memset(&kept.ptd[PTD_PS_REQ], 0, 2u * sizeof(kept.ptd[0]));
        memset(&changed.ptd[PTD_PS_REQ], 0, 2u * sizeof(kept.ptd[0]));
        memset(&kept.ptd[PTD_SOC_DVFS], 0, SOC_DEVICES * sizeof(kept.ptd[0]));
        memset(&changed.ptd[PTD_SOC_DVFS], 0, SOC_DEVICES * sizeof(kept.ptd[0]));
    }
    go_on(&kept, &old_driver, &p);
    go_on(&changed, &new_driver, &q);
    CHECK(same_machine(&kept, &changed));
    CHECK(changed.floor_reads == 0u && kept.floor_reads == 0u);
    CHECK(old_driver.report.floor_raised == new_driver.report.floor_raised);
    CHECK(!old_driver.report.floor_supported || new_driver.report.floor_raised);
    finish(&kept, &old_driver, &old_driver);
    finish(&changed, &new_driver, &new_driver);
}

/* A floor the PMP did not confirm stays down with the next driver too. */
static void test_fault_stays(void)
{
    const uint32_t floor_slot = PTD_SOC_DVFS + 1u; /* PACC0 */
    struct pmp_side p;

    machine_init(&changed, &configs[4]);
    boot(&changed, &old_driver, &p);
    changed.ptd[PTD_DVFS] = 1u;
    gpu_works(&old_driver);
    CHECK(old_driver.report.floor_faulted && changed.ptd[floor_slot] == APPLE_PMP_FLOOR_VALID);
    leave(&changed, &old_driver, &record);
    CHECK(take(&changed, &new_driver, &record) == APPLE_PMP_HANDOVER_TAKE);
    changed.ptd[PTD_DVFS] = 0xFFu;
    gpu_works(&new_driver);
    CHECK(!new_driver.report.floor_raised && changed.ptd[floor_slot] == APPLE_PMP_FLOOR_VALID);
    finish(&changed, &old_driver, &new_driver);
}

/* The registry is no secret: nothing in the record says where the memory is (the property list at its
 * end has only the PMP's ids and lengths). */
static void test_no_memory_address(const struct config *cfg)
{
    const uint8_t *bytes = (const uint8_t *)&record;
    struct pmp_side p;
    size_t at;

    machine_init(&changed, cfg);
    boot(&changed, &old_driver, &p);
    leave(&changed, &old_driver, &record);
    for (at = 0; at < offsetof(struct apple_pmp_handover_record, proto.ioregs); at += 8u) {
        uint64_t v;

        memcpy(&v, bytes + at, sizeof(v));
        CHECK(v < cfg->ram_base || v >= cfg->ram_base + RAM_SIZE);
        CHECK(v < (uint64_t)(uintptr_t)changed.ram || v >= (uint64_t)(uintptr_t)changed.ram + RAM_SIZE);
    }
    finish(&changed, &old_driver, &new_driver);
}

static void seal(struct apple_pmp_handover_record *r)
{
    r->crc = AuraPmpCrc32((const uint8_t *)r + 4u, (uint32_t)sizeof(*r) - 4u);
}

static void test_plan(void)
{
    const uint32_t crc = 0x1234u;
    struct pmp_side p;
    size_t at;

    machine_init(&changed, &configs[0]);
    boot(&changed, &old_driver, &p);
    changed.blob.h.Crc32 = crc;
    leave(&changed, &old_driver, &record);

    CHECK(apple_pmp_handover_plan(false, true, &record, sizeof(record), crc) == APPLE_PMP_HANDOVER_BOOT);
    CHECK(apple_pmp_handover_plan(false, false, NULL, 0, crc) == APPLE_PMP_HANDOVER_BOOT);
    CHECK(apple_pmp_handover_plan(false, true, NULL, 0, crc) == APPLE_PMP_HANDOVER_BOOT);
    CHECK(apple_pmp_handover_plan(true, false, NULL, 0, crc) == APPLE_PMP_HANDOVER_FOREIGN);
    CHECK(apple_pmp_handover_plan(true, false, &record, sizeof(record), crc) ==
          APPLE_PMP_HANDOVER_FOREIGN); /* V2 */
    CHECK(apple_pmp_handover_plan(true, false, &record, 0u, crc) == APPLE_PMP_HANDOVER_FOREIGN);
    CHECK(apple_pmp_handover_plan(true, true, NULL, 0, crc) == APPLE_PMP_HANDOVER_NO_RECORD);
    CHECK(apple_pmp_handover_plan(true, true, &record, sizeof(record), crc) == APPLE_PMP_HANDOVER_TAKE);
    CHECK(apple_pmp_handover_plan(true, true, &record, sizeof(record), crc + 1u) ==
          APPLE_PMP_HANDOVER_BAD_RECORD);
    CHECK(apple_pmp_handover_plan(true, true, &record, sizeof(record) - 4u, crc) ==
          APPLE_PMP_HANDOVER_BAD_RECORD);
    CHECK(apple_pmp_handover_plan(true, true, &record, sizeof(record) + 4u, crc) ==
          APPLE_PMP_HANDOVER_BAD_RECORD);
    CHECK(apple_pmp_handover_plan(true, true, &record, 0u, crc) == APPLE_PMP_HANDOVER_BAD_RECORD);
    for (at = 0; at < sizeof(record); at += at < 256u ? 1u : 37u) {
        ((uint8_t *)&record)[at] ^= (uint8_t)(1u << (at % 8u));
        CHECK(apple_pmp_handover_plan(true, true, &record, sizeof(record), crc) ==
              APPLE_PMP_HANDOVER_BAD_RECORD);
        ((uint8_t *)&record)[at] ^= (uint8_t)(1u << (at % 8u));
    }
#define SEALED_BAD(field, value)                                                                   \
    do {                                                                                           \
        struct apple_pmp_handover_record other = record;                                           \
        other.field = (value);                                                                     \
        seal(&other);                                                                              \
        CHECK(apple_pmp_handover_plan(true, true, &other, sizeof(other), crc) ==                   \
              APPLE_PMP_HANDOVER_BAD_RECORD);                                                      \
    } while (0)
    SEALED_BAD(magic, 0u);
    SEALED_BAD(version, APPLE_PMP_HANDOVER_VERSION + 1u);
    SEALED_BAD(size, 0u);
    SEALED_BAD(proto.ioreg_count, APPLE_PMP_MAX_IOREG_ENTRIES + 1u);
    finish(&changed, &old_driver, &new_driver);
}

/* The wrong numbers and tables one at a time, then many at random. None may be used (the sanitizer
 * watches), none may reach the hardware. */
static void test_wrong(const struct config *cfg)
{
    struct pmp_side p;
    uint64_t *pte = NULL;
    uint64_t saved;
    uint32_t i, n, taken = 0, seed = 1u;
    size_t used;
    uint32_t dart_writes, sent, ptd_writes;

    machine_init(&changed, cfg);
    boot(&changed, &old_driver, &p);
    leave(&changed, &old_driver, &record);
    used = changed.used;
    dart_writes = changed.dart_writes;
    sent = changed.sent_count;
    ptd_writes = changed.ptd_writes;

#define MOVED(field, value)                                                                        \
    do {                                                                                           \
        struct apple_pmp_handover_record other = record;                                           \
        other.field = (value);                                                                     \
        CHECK(take(&changed, &new_driver, &other) == APPLE_PMP_HANDOVER_MOVED);                    \
    } while (0)
    MOVED(dart.dart_type, cfg->dart_type + 1u);
    if (cfg->dart_type != AURA_PMP_DART_NONE) {
        const uint32_t big = cfg->chip == 0x8103u ? 3u : 0u; /* a buffer of several pages */

        CHECK(record.dart.allocs[big].alloc_size > PAGE);
        MOVED(dart.sid, SID + 1u);
        MOVED(dart.dva_base, 0u);
        MOVED(dart.dva_base, record.dart.dva_base + 1u);
        MOVED(dart.dva_base, record.dart.dva_base + PAGE);
        MOVED(dart.dva_cursor, record.dart.dva_base);
        MOVED(dart.dva_cursor, record.dart.dva_cursor + 1u);
        MOVED(dart.dva_limit, UINT64_MAX);
        MOVED(dart.dva_limit, record.dart.dva_base);
        MOVED(dart.dva_limit, UINT64_C(1) << 43); /* V7: no DART here reaches that far */
        MOVED(dart.allocs[big].dva, 0u);
        MOVED(dart.allocs[big].dva, record.dart.allocs[big].dva + 1u);
        MOVED(dart.allocs[big].dva, record.dart.allocs[big].dva + PAGE);
        MOVED(dart.allocs[big].alloc_size, 0u);
        MOVED(dart.allocs[big].alloc_size, record.dart.allocs[big].alloc_size + PAGE);
        MOVED(dart.allocs[big].alloc_size, UINT64_MAX - PAGE + 1u);
        MOVED(dart.allocs[big].req_size, 0u);
        MOVED(dart.allocs[big].req_size, record.dart.allocs[big].alloc_size + 1u);
        MOVED(dart.allocs[big].state, 3u);
        MOVED(dart.allocs[0].state, APPLE_PMP_DART_SAVED_EMPTY); /* the crash log's */
        for (i = 0; i < 3u; i++) { /* V8: the buffer once more, whole, its first and its last page */
            struct apple_pmp_handover_record other = record;
            const uint32_t spare = APPLE_PMP_DART_MAX_ALLOCS - 1u;

            CHECK(record.dart.allocs[spare].state == APPLE_PMP_DART_SAVED_EMPTY);
            other.dart.allocs[spare] = other.dart.allocs[big];
            other.dart.allocs[spare].state = APPLE_PMP_DART_SAVED_REUSABLE;
            if (i != 0u)
                other.dart.allocs[spare].alloc_size = other.dart.allocs[spare].req_size = PAGE;
            if (i == 2u)
                other.dart.allocs[spare].dva += other.dart.allocs[big].alloc_size - PAGE;
            CHECK(take(&changed, &new_driver, &other) == APPLE_PMP_HANDOVER_MOVED);
        }
        { /* A takeover that failed leaves nothing mapped. */
            const struct apple_pmp_dart_ops ops = dart_ops(&changed);
            struct apple_pmp_dart_saved other = record.dart;
            size_t mapped;

            apple_pmp_dart_unmap(&new_driver.dart);
            mapped = changed.mapped;
            other.allocs[big].state = 3u;
            CHECK(apple_pmp_dart_resume(&new_driver.dart, &ops, cfg->dart_type, SID, &other) ==
                  APPLE_PMP_DART_ERR_PARAMS);
            CHECK(changed.mapped == mapped && new_driver.dart.table_count == 0u);
        }
        MOVED(rtkit.buffers[0].dva, record.dart.dva_cursor);
        MOVED(rtkit.buffers[0].dva, 0u);
        MOVED(rtkit.buffers[0].size, record.dart.allocs[0].alloc_size + 1u);
        MOVED(proto.v1_shmem_dva, record.dart.dva_cursor);

        /* The tables: a page of a buffer is elsewhere, or nowhere. */
        for (i = 0; i < old_driver.dart.table_count; i++) {
            const struct apple_pmp_dart_table *t = &old_driver.dart.tables[i];

            if (t->level == 2u && t->index == ((record.dart.allocs[big].dva >> 25) & 0x7FFu))
                pte = &t->va[((record.dart.allocs[big].dva >> 14) & 0x7FFu) + 1u];
        }
        CHECK(pte != NULL && (*pte & 1u) != 0u);
        saved = *pte;
        *pte = 0u;
        CHECK(take(&changed, &new_driver, &record) == APPLE_PMP_HANDOVER_MOVED);
        *pte = pte[-1];
        CHECK(take(&changed, &new_driver, &record) == APPLE_PMP_HANDOVER_MOVED);
        *pte = saved;
        CHECK(take(&changed, &new_driver, &record) == APPLE_PMP_HANDOVER_TAKE);

        /* The registers: no root table, or a DART that lets everything through. */
        for (i = 0; i < 2u; i++) {
            const uint32_t tcr = cfg->dart_type == AURA_PMP_DART_T8110 ? 0x1000u + 4u * SID
                                                                      : 0x100u + 4u * SID;
            const uint32_t ttbr = cfg->dart_type == AURA_PMP_DART_T8110 ? 0x1400u + 4u * SID
                                                                       : 0x200u + 16u * SID;
            uint32_t *reg = &changed.dart[(i == 0u ? tcr : ttbr) / 4u];
            const uint32_t was = *reg;

            *reg = 0u;
            CHECK(take(&changed, &new_driver, &record) == APPLE_PMP_HANDOVER_MOVED);
            *reg = was;
        }
        if (cfg->dart_type == AURA_PMP_DART_T8110) { /* V7: not a DART this driver knows */
            const uint32_t regs[] = { 0x0u, 0x8u, 0xCu }; /* page size, generation, streams */
            const uint32_t wrong[] = { 12u << 24, 0x0300u, SID };

            for (i = 0; i < 3u; i++) {
                const uint32_t was = changed.dart[regs[i] / 4u];

                changed.dart[regs[i] / 4u] = wrong[i];
                CHECK(take(&changed, &new_driver, &record) == APPLE_PMP_HANDOVER_MOVED);
                changed.dart[regs[i] / 4u] = was;
            }
        }
    }

    if (!old_driver.proto.profile->pmp_v1) { /* V15 */
        changed.ptd[PTD_STATUS] = 0u;
        CHECK(take(&changed, &new_driver, &record) == APPLE_PMP_HANDOVER_SILENT);
        changed.ptd[PTD_STATUS] = 1u;
    } else {
        struct apple_pmp_handover_record other = record;

        other.proto.v1_ready = 0u;
        CHECK(take(&changed, &new_driver, &other) == APPLE_PMP_HANDOVER_SILENT);
        changed.asc_cpu_control = 0u;
        CHECK(take(&changed, &new_driver, &record) == APPLE_PMP_HANDOVER_SILENT);
        changed.asc_cpu_control = NTASI_ASC_CPU_CONTROL_START;
        changed.asc_cpu_status = NTASI_ASC_CPU_STATUS_STOPPED;
        CHECK(take(&changed, &new_driver, &record) == APPLE_PMP_HANDOVER_SILENT);
        changed.asc_cpu_status = NTASI_ASC_CPU_STATUS_RUNNING;
        changed.mbox_a2i_control = NTASI_ASC_MBOX_CONTROL_FULL;
        CHECK(take(&changed, &new_driver, &record) == APPLE_PMP_HANDOVER_SILENT);
        changed.mbox_a2i_control = NTASI_ASC_MBOX_CONTROL_ENABLE;
    }

    for (i = 0; i < 4000u; i++) {
        struct apple_pmp_handover_record other = record;
        uint32_t *words = (uint32_t *)&other;
        /* Mostly in the part before the property list. */
        const uint32_t span = (uint32_t)offsetof(struct apple_pmp_handover_record, proto.ioregs) / 4u;

        for (n = 0; n < 1u + i % 3u; n++) {
            seed = seed * 1103515245u + 12345u;
            words[(seed >> 8) % span] ^= (i % 2u) != 0u ? (seed >> 3) : (1u << (seed >> 27));
        }
        if (other.proto.ioreg_count > APPLE_PMP_MAX_IOREG_ENTRIES)
            continue; /* the plan refused it */
        taken += take(&changed, &new_driver, &other) == APPLE_PMP_HANDOVER_TAKE ? 1u : 0u;
    }
    CHECK(taken < 4000u);
    CHECK(changed.used == used && changed.dart_writes == dart_writes && changed.sent_count == sent &&
          changed.ptd_writes == ptd_writes);
    finish(&changed, &old_driver, &new_driver);
}

/* The last buffer ends at the window's end: its guard page puts the cursor behind it. */
static void test_full_window(void)
{
    struct pmp_side p;
    uint64_t dva;
    void *va;

    machine_init(&changed, &configs[0]);
    boot(&changed, &old_driver, &p);
    old_driver.dart.dva_limit = old_driver.dart.dva_cursor + 0x8000u;
    CHECK(apple_pmp_dart_alloc_buffer(&old_driver.dart, 0x8000u, &va, &dva) == APPLE_PMP_DART_OK);
    leave(&changed, &old_driver, &record);
    CHECK(take(&changed, &new_driver, &record) == APPLE_PMP_HANDOVER_TAKE);
    CHECK(apple_pmp_dart_lookup(&new_driver.dart, dva, NULL) == va);
    CHECK(apple_pmp_dart_alloc_buffer(&new_driver.dart, 0x40000u, &va, &dva) ==
          APPLE_PMP_DART_ERR_RANGE);
    finish(&changed, &old_driver, &new_driver);
}

/* V7: the cursor may stand one page behind the window's end, a buffer may not reach there. */
static void test_behind_window(const struct config *cfg)
{
    const uint32_t size = 32u * PAGE; /* more than the PMP gave back: it is the last one */
    struct apple_pmp_handover_record other;
    struct pmp_side p;
    uint64_t dva;
    uint32_t i;
    void *va;

    machine_init(&changed, cfg);
    boot(&changed, &old_driver, &p);
    CHECK(apple_pmp_dart_alloc_buffer(&old_driver.dart, size, &va, &dva) == APPLE_PMP_DART_OK);
    leave(&changed, &old_driver, &record);
    CHECK(record.dart.dva_cursor == dva + size + PAGE);
    for (i = 0; record.dart.allocs[i].dva != dva; i++)
        CHECK(i + 1u < APPLE_PMP_DART_MAX_ALLOCS);

    other = record;
    other.dart.dva_limit = dva + size;
    CHECK(take(&changed, &new_driver, &other) == APPLE_PMP_HANDOVER_TAKE);
    other.dart.dva_limit = dva + size - PAGE; /* the last page is behind the end */
    other.dart.dva_cursor = dva + size;
    CHECK(take(&changed, &new_driver, &other) == APPLE_PMP_HANDOVER_MOVED);
    other.dart.allocs[i].alloc_size = other.dart.allocs[i].req_size = PAGE;
    other.dart.dva_limit = dva + PAGE;
    other.dart.dva_cursor = dva + 2u * PAGE;
    CHECK(take(&changed, &new_driver, &other) == APPLE_PMP_HANDOVER_TAKE);
    other.dart.dva_limit = dva; /* all of it is */
    other.dart.dva_cursor = dva + PAGE;
    CHECK(take(&changed, &new_driver, &other) == APPLE_PMP_HANDOVER_MOVED);
    finish(&changed, &old_driver, &new_driver);
}

/* V7: the first PMP generation was promised one block of shared memory: all of it has to be there. */
static void test_shared_memory(const struct config *cfg)
{
    struct pmp_side p;
    uint64_t dva;
    void *va;

    machine_init(&changed, cfg);
    boot(&changed, &old_driver, &p);
    CHECK(apple_pmp_dart_alloc_buffer(&old_driver.dart, APPLE_PMP_V1_SHMEM_SIZE + PAGE, &va, &dva) ==
          APPLE_PMP_DART_OK);
    leave(&changed, &old_driver, &record);
    record.proto.v1_shmem_dva = dva + PAGE; /* just enough */
    CHECK(take(&changed, &new_driver, &record) == APPLE_PMP_HANDOVER_TAKE);
    CHECK(new_driver.proto.v1_shmem_va == (uint8_t *)va + PAGE);
    record.proto.v1_shmem_dva = dva + 8u; /* enough, but not a page */
    CHECK(take(&changed, &new_driver, &record) == APPLE_PMP_HANDOVER_MOVED);
    record.proto.v1_shmem_dva = dva + 2u * PAGE;
    CHECK(take(&changed, &new_driver, &record) == APPLE_PMP_HANDOVER_MOVED);
    record.proto.v1_shmem_dva = dva + APPLE_PMP_V1_SHMEM_SIZE; /* the last page */
    CHECK(take(&changed, &new_driver, &record) == APPLE_PMP_HANDOVER_MOVED);
    finish(&changed, &old_driver, &new_driver);
}

static void test_t6032_and_t6051_profiles(void)
{
    const struct apple_pmp_soc_profile *p6031 = apple_pmp_lookup_profile(0x6031u);
    const struct apple_pmp_soc_profile *p6032 = apple_pmp_lookup_profile(0x6032u);
    const struct apple_pmp_soc_profile *p6050 = apple_pmp_lookup_profile(0x6050u);
    const struct apple_pmp_soc_profile *p6051 = apple_pmp_lookup_profile(0x6051u);

    CHECK(p6032->chip_id == 0x6032u);
    CHECK(strcmp(p6032->name, "t6032") == 0);
    CHECK(p6032->dma_bits == p6031->dma_bits);
    CHECK(p6032->ep7_coreanalytics == p6031->ep7_coreanalytics);
    CHECK(p6032->self_ack_start == p6031->self_ack_start);
    CHECK(p6032->confirm_ioreg_len == p6031->confirm_ioreg_len);
    CHECK(p6032->register_ack_index == p6031->register_ack_index);
    CHECK(p6032->running_any == p6031->running_any);
    CHECK(p6032->floor_enable == p6031->floor_enable);
    CHECK(p6032->floor_all_clients == p6031->floor_all_clients);
    CHECK(p6032->floor_ordered_slots == p6031->floor_ordered_slots);
    CHECK(p6032->floor_confirm == p6031->floor_confirm);
    CHECK(p6032->floor_class21 == p6031->floor_class21);
    CHECK(p6032->floor_class25 == p6031->floor_class25);
    CHECK(p6032->fast_die_lanes == p6031->fast_die_lanes);
    CHECK(p6032->fast_die_wide == p6031->fast_die_wide);
    CHECK(p6032->agx_mode == APPLE_PMP_AGX_T6031_PTD_EDGE);

    CHECK(p6051->chip_id == 0x6051u);
    CHECK(strcmp(p6051->name, "t6051") == 0);
    CHECK(p6051->dma_bits == p6050->dma_bits);
    CHECK(p6051->ep7_coreanalytics == p6050->ep7_coreanalytics);
    CHECK(p6051->running_any == p6050->running_any);
    CHECK(p6051->fast_die_lanes == p6050->fast_die_lanes);
    CHECK(p6051->fast_die_wide == p6050->fast_die_wide);
    CHECK(p6051->agx_mode == p6050->agx_mode);
}

/*
 * Failure modes verified:
 *   - FM-PMP-1: Unknown / unverified chip IDs fail closed (return NULL) instead
 *               of aliasing to a 42-bit generic PMPv2 profile.
 *   - FM-PMP-2: Every verified M1-M6 chip ID resolves to its exact profile with
 *               the expected protocol version (v1 vs v2) and DMA width.
 */
static void test_all_soc_profiles_and_fail_closed(void)
{
    static const struct {
        uint32_t chip_id;
        const char *name;
        bool pmp_v1;
        uint8_t dma_bits;
    } known[] = {
        { 0x8103u, "t8103", true,  32u },
        { 0x6000u, "t6000", false, 36u },
        { 0x6001u, "t6001", false, 36u },
        { 0x6002u, "t6002", false, 36u },
        { 0x8112u, "t8112", false, 36u },
        { 0x6020u, "t6020", false, 36u },
        { 0x6021u, "t6021", false, 36u },
        { 0x6022u, "t6022", false, 36u },
        { 0x8122u, "t8122", false, 36u },
        { 0x6030u, "t6030", false, 42u },
        { 0x6031u, "t6031", false, 42u },
        { 0x6034u, "t6034", false, 42u },
        { 0x6032u, "t6032", false, 42u },
        { 0x8132u, "t8132", false, 36u },
        { 0x6040u, "t6040", false, 42u },
        { 0x6041u, "t6041", false, 42u },
        { 0x8140u, "t8140", false, 42u },
        { 0x8142u, "t8142", false, 42u },
        { 0x6050u, "t6050", false, 42u },
        { 0x6051u, "t6051", false, 42u },
        { 0x8152u, "t8152", false, 42u },
    };
    static const uint32_t unknown[] = {
        0x0000u, 0x6042u, 0x6052u, 0x6060u, 0x8100u, 0x8162u, 0x9999u, 0xffffffffu,
    };
    size_t i;

    for (i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        const struct apple_pmp_soc_profile *p = apple_pmp_lookup_profile(known[i].chip_id);
        CHECK(p != NULL);
        CHECK(p->chip_id == known[i].chip_id);
        CHECK(strcmp(p->name, known[i].name) == 0);
        CHECK(p->pmp_v1 == known[i].pmp_v1);
        CHECK(p->dma_bits == known[i].dma_bits);
    }

    for (i = 0; i < sizeof(unknown) / sizeof(unknown[0]); i++) {
        CHECK(apple_pmp_lookup_profile(unknown[i]) == NULL);
    }
}

int main(void)
{
    size_t i;

    for (i = 0; i < CONFIGS; i++) {
        g_case = configs[i].name;
        test_goes_on(&configs[i], false);
        test_goes_on(&configs[i], true);
        test_no_memory_address(&configs[i]);
        test_wrong(&configs[i]);
        if (configs[i].dart_type != AURA_PMP_DART_NONE)
            test_behind_window(&configs[i]);
        if (configs[i].chip == 0x8103u)
            test_shared_memory(&configs[i]);
    }
    g_case = "floor fault";
    test_fault_stays();
    g_case = "plan";
    test_plan();
    g_case = "full window";
    test_full_window();
    g_case = "t6032/t6051 profiles";
    test_t6032_and_t6051_profiles();
    g_case = "all soc profiles and fail-closed";
    test_all_soc_profiles_and_fail_closed();
    printf("apple-pmp: takeover tests passed (record %zu bytes)\n", sizeof(record));
    return 0;
}
