/* SPDX-License-Identifier: MIT */
/*
 * The takeover of a running dcpext (../AppleDisplayExtHandoverCore.h lists what can go wrong).
 * Two equal simulated coprocessors, each with its memory, DARTs and mailbox: one keeps its driver,
 * the other gets a new one again and again, with messages waiting. Both run the same script, and
 * afterwards the firmware must have seen the same bytes, the drivers too, and the memory and the
 * page tables must be equal. Then every way the record or the hardware can be wrong.
 */
#define _GNU_SOURCE
#include "../AppleDisplayExtHandoverCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL %s:%d (%s): %s\n", __FILE__, __LINE__, g_case, #x);              \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

#define NEVER(what)                                                                                \
    do {                                                                                           \
        fprintf(stderr, "FAIL %s:%d (%s): %s\n", __FILE__, __LINE__, g_case, what);                \
        exit(1);                                                                                   \
    } while (0)

#define PAGE      ((size_t)NTASI_DART_PAGE_SIZE)
#define RAM_PAGES 1024u
#define RAM_SIZE  (RAM_PAGES * PAGE)
#define RAM_BASE  UINT64_C(0x10080000000)
#define WINDOW    NTASI_DART_HANDOFF_WINDOW_SIZE
#define ARENA     (8u * WINDOW)
#define FIFO      512u
#define OOL_SIZE  (2u * PAGE)
#define AV_SIZE   (5u * PAGE)
#define FB_SIZE   (19u * PAGE)
#define EP_MIN    0x20u

static const char *g_case = "";

struct config {
    const char *name;
    uint64_t iova_base;
    uint32_t stride_blocks; /* of the AFK rings */
    bool     own_crashlog;  /* the firmware brings the memory for its crash log */
    bool     audio;
    uint32_t aux;           /* bitmap of the other endpoints */
    bool     frames;        /* the frame buffers were allocated */
};

static const struct config configs[] = {
    { "laptop", UINT64_C(0x10010000000), 1u, false, true, 0xE6u, true },
    { "laptop, wide rings", UINT64_C(0x10010000000), 2u, true, true, 0xE6u, true },
    { "desktop", 9u * WINDOW, 1u, true, false, 0x06u, true },
    { "no screen yet", UINT64_C(0x10010000000), 1u, true, true, 0x00u, false },
};
#define CONFIGS (sizeof(configs) / sizeof(configs[0]))

struct fifo {
    uint64_t payload[FIFO];
    uint32_t endpoint[FIFO];
    uint32_t head, tail;
};

/* The hardware and the firmware: what stays while the drivers change. */
struct machine {
    const struct config *cfg;
    FILE     *file;
    uint8_t  *ram;
    uint32_t  pages_used;
    uint64_t *root[DISPEXT_HANDOVER_DARTS];
    uint32_t  flushes, table_writes;
    struct fifo to_driver;
    uint64_t  sending;
    bool      started;
    uint32_t  epmaps;
    struct {
        struct ntasi_afk_runtime rt; /* the firmware's end: its tx is our rx */
        uint8_t *view;
        uint64_t dva;
        size_t   size;
        uint32_t doorbells;
    } ep[16];
    uint64_t  firmware_saw, driver_saw, mailbox_saw;
    /* Mappings of drivers, and failures to inject */
    unsigned  maps, tables;
    int       fail_map, fail_table;
};

struct driver {
    struct machine *m;
    struct ntasi_dart_handoff_runtime dart[DISPEXT_HANDOVER_DARTS];
    struct ntasi_asc_transport asc;
    struct asi_dcp_rtkit_transport rtkit;
    struct asi_dcp_afk_transport afk[DISPEXT_HANDOVER_AFKS];
    struct dispext_handover_dma dma[DISPEXT_HANDOVER_DMAS];
    struct dispext_handover_services services;
};

static void mix(uint64_t *hash, const void *data, size_t size)
{
    const uint8_t *p = data;

    while (size-- != 0u)
        *hash = (*hash ^ *p++) * UINT64_C(0x100000001B3);
}

static void mix32(uint64_t *hash, uint32_t value)
{
    mix(hash, &value, sizeof(value));
}

/* ---- memory ---- */

static uint64_t take_page(struct machine *m)
{
    uint32_t page;

    CHECK(m->pages_used < RAM_PAGES);
    page = (m->pages_used++ * 797u + 13u) % RAM_PAGES; /* scattered */
    return RAM_BASE + page * PAGE;
}

static uint8_t *ram_at(const struct machine *m, uint64_t physical)
{
    CHECK(physical >= RAM_BASE && physical - RAM_BASE < RAM_SIZE);
    return m->ram + (physical - RAM_BASE);
}

/* One view of scattered pages, as Windows builds from an MDL. */
static uint8_t *stitch(const struct machine *m, const uint64_t *pages, size_t count)
{
    uint8_t *va = mmap(NULL, count * PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    size_t i;

    CHECK(va != MAP_FAILED);
    for (i = 0; i < count; i++) {
        const uint64_t offset = pages[i] - RAM_BASE;

        CHECK(offset < RAM_SIZE);
        CHECK(mmap(va + i * PAGE, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED,
                   fileno(m->file), (off_t)offset) == va + i * PAGE);
    }
    return va;
}

/* A device address as the coprocessor sees it: through the page tables. */
static uint64_t translate(const struct machine *m, uint32_t dart, uint64_t dva)
{
    const uint64_t root = m->root[dart][(dva >> 25) & 0x7FFu];
    uint64_t table, page;

    CHECK((dva >> 36 & 3u) == 0u);
    CHECK(ntasi_dart_pte_decode(&ntasi_dart_params_t8110, root, &table) == NTASI_DART_OK);
    CHECK(ntasi_dart_pte_decode(&ntasi_dart_params_t8110,
                                ((uint64_t *)(void *)ram_at(m, table))[(dva >> 14) & 0x7FFu],
                                &page) == NTASI_DART_OK);
    return page + (dva & (PAGE - 1u));
}

static int allocate_table(void *opaque, uint64_t **cpu, uint64_t *physical)
{
    struct driver *d = opaque;

    *physical = take_page(d->m);
    *cpu = (uint64_t *)(void *)stitch(d->m, physical, 1u);
    d->m->tables++;
    return 0;
}

static void release_table(void *opaque, uint64_t *cpu, uint64_t physical)
{
    struct driver *d = opaque;

    (void)physical;
    CHECK(munmap(cpu, PAGE) == 0);
    d->m->tables--;
}

static void barrier(void *opaque)
{
    (void)opaque;
}

static int invalidate(void *opaque)
{
    ((struct driver *)opaque)->m->flushes++;
    return 0;
}

static const struct ntasi_dart_handoff_ops dart_ops = {
    allocate_table, release_table, barrier, invalidate,
};

static uint64_t *new_pages(struct machine *m, size_t count)
{
    uint64_t *pages = malloc(count * sizeof(*pages));
    size_t i;

    CHECK(pages != NULL);
    for (i = 0; i < count; i++)
        pages[i] = take_page(m);
    return pages;
}

static int afk_allocate(void *opaque, size_t size, size_t alignment,
                        struct asi_dcp_afk_page_allocation *a)
{
    struct driver *d = opaque;

    CHECK(alignment == PAGE && size % PAGE == 0u);
    a->page_count = size / PAGE;
    a->physical_pages = new_pages(d->m, a->page_count);
    a->cpu_address = stitch(d->m, a->physical_pages, a->page_count);
    a->size = size;
    a->cookie = d;
    d->m->maps++;
    return 0;
}

static void afk_release(void *opaque, struct asi_dcp_afk_page_allocation *a)
{
    struct driver *d = opaque;

    CHECK(a->cookie == d);
    CHECK(munmap(a->cpu_address, a->size) == 0);
    free((void *)(uintptr_t)a->physical_pages);
    d->m->maps--;
}

static int rtkit_allocate(void *opaque, uint8_t endpoint, size_t size, size_t alignment,
                          struct asi_dcp_rtkit_page_allocation *a)
{
    struct asi_dcp_afk_page_allocation b;

    (void)endpoint;
    CHECK(afk_allocate(opaque, size, alignment, &b) == 0);
    a->cpu_address = b.cpu_address;
    a->size = b.size;
    a->physical_pages = b.physical_pages;
    a->page_count = b.page_count;
    a->cookie = b.cookie;
    return 0;
}

static void rtkit_release(void *opaque, uint8_t endpoint, struct asi_dcp_rtkit_page_allocation *a)
{
    struct asi_dcp_afk_page_allocation b = { a->cpu_address, a->size, a->physical_pages,
                                             a->page_count, a->cookie };

    (void)endpoint;
    afk_release(opaque, &b);
}

static int afk_send(void *opaque, uint8_t endpoint, uint64_t payload)
{
    struct driver *d = opaque;

    return ntasi_rtkit_runtime_send_application(&d->rtkit.rtkit, endpoint, payload);
}

static const struct asi_dcp_afk_transport_ops afk_ops = {
    afk_allocate, afk_release, afk_send, barrier, barrier,
};
static const struct asi_dcp_rtkit_transport_ops rtkit_ops = {
    rtkit_allocate, rtkit_release, NULL,
};

/* ---- the firmware ---- */

static void put_fifo(struct machine *m, uint32_t endpoint, uint64_t payload)
{
    struct fifo *f = &m->to_driver;

    CHECK(f->tail - f->head < FIFO);
    f->payload[f->tail % FIFO] = payload;
    f->endpoint[f->tail++ % FIFO] = endpoint;
}

/* The firmware's AFK end rings with SEND; on this side of the mailbox that is a RECV. */
static int firmware_send(void *opaque, uint8_t endpoint, uint64_t payload)
{
    (void)payload;
    put_fifo(opaque, endpoint, (uint64_t)NTASI_AFK_RBEP_RECV << NTASI_AFK_RBEP_TYPE_SHIFT);
    return 0;
}

static void firmware_ring(struct machine *m, uint32_t ep, struct ntasi_afk_runtime_ring *ring,
                          uint32_t offset, uint32_t size)
{
    const uint32_t stride = m->cfg->stride_blocks * NTASI_AFK_BLOCK_SIZE;

    ring->allocation_offset = offset;
    ring->allocation_size = size + 3u * stride;
    ring->header = m->ep[ep].view + offset;
    ring->data = ring->header + 3u * stride;
    ring->size = size;
    ring->stride_blocks = (uint8_t)m->cfg->stride_blocks;
    ring->ready = true;
    memcpy(ring->header, &size, sizeof(size));
}

static uint64_t init_ring(uint32_t type, uint32_t offset, uint32_t size, uint32_t tag)
{
    return (uint64_t)type << 48 | (uint64_t)(offset / 64u) << 32 | (uint64_t)(size / 64u) << 16 | tag;
}

static void firmware_afk(struct machine *m, uint32_t endpoint, uint64_t payload)
{
    static const struct ntasi_afk_runtime_ops none = { NULL, NULL, firmware_send, NULL, NULL };
    const uint32_t i = endpoint - EP_MIN;
    const uint32_t stride = m->cfg->stride_blocks * NTASI_AFK_BLOCK_SIZE;
    const uint32_t ring = 0x1000u + i * 0x100u;
    uint64_t *pages;
    size_t page;

    switch (ntasi_afk_rbep_type(payload)) {
    case NTASI_AFK_RBEP_INIT:
        m->ep[i].size = PAGE + PAGE / 4u; /* not a whole number of pages */
        put_fifo(m, endpoint, (uint64_t)NTASI_AFK_RBEP_INIT_ACK << 48);
        put_fifo(m, endpoint, (uint64_t)NTASI_AFK_RBEP_GETBUF << 48 |
                                  (uint64_t)(m->ep[i].size / 64u) << 16 | (0x40u + i));
        break;
    case NTASI_AFK_RBEP_GETBUF_ACK:
        m->ep[i].dva = payload & NTASI_AFK_GETBUF_ACK_DVA_MASK;
        pages = malloc(2u * sizeof(*pages));
        CHECK(pages != NULL);
        for (page = 0; page < 2u; page++)
            pages[page] = translate(m, DISPEXT_HANDOVER_DCP, m->ep[i].dva + page * PAGE);
        m->ep[i].view = stitch(m, pages, 2u);
        free(pages);
        m->ep[i].rt.ops = none;
        m->ep[i].rt.opaque = m;
        m->ep[i].rt.endpoint = (uint8_t)endpoint;
        m->ep[i].rt.state = NTASI_AFK_STATE_STARTED;
        firmware_ring(m, i, &m->ep[i].rt.rx, 0u, ring);
        firmware_ring(m, i, &m->ep[i].rt.tx, 0x3000u, ring - 0x800u);
        put_fifo(m, endpoint, init_ring(NTASI_AFK_RBEP_INIT_TX, 0u, ring + 3u * stride, 0x40u + i));
        put_fifo(m, endpoint, init_ring(NTASI_AFK_RBEP_INIT_RX, 0x3000u,
                                        ring - 0x800u + 3u * stride, 0x40u + i));
        break;
    case NTASI_AFK_RBEP_START:
        put_fifo(m, endpoint, (uint64_t)NTASI_AFK_RBEP_START_ACK << 48);
        break;
    case NTASI_AFK_RBEP_SEND:
        m->ep[i].doorbells++;
        break;
    default:
        NEVER("unexpected AFK message");
    }
}

static uint32_t application_endpoints(const struct config *cfg)
{
    /* system, iBoot, DPTX control, DPTX, audio on 0x29 */
    return 1u | 1u << 3 | 1u << 4 | 1u << 10 | (cfg->audio ? 1u << 9 : 0u) | cfg->aux;
}

static void firmware_receives(struct machine *m, uint32_t endpoint, uint64_t payload)
{
    const uint32_t type = (uint32_t)(payload >> 52 & 0xFFu);

    mix(&m->mailbox_saw, &payload, sizeof(payload));
    mix32(&m->mailbox_saw, endpoint);
    if (endpoint >= EP_MIN) {
        firmware_afk(m, endpoint, payload);
        return;
    }
    if (endpoint != 0u)
        return; /* buffer replies, log acknowledges */
    switch (type) {
    case 6u: /* IOP power: the wake-up */
        put_fifo(m, 0u, UINT64_C(1) << 52 | 12u << 16 | 11u);
        break;
    case 2u: /* HELLO ack */
        put_fifo(m, 0u, UINT64_C(8) << 52 | 0x117u);
        break;
    case 8u:
        if (m->epmaps++ == 0u)
            put_fifo(m, 0u, UINT64_C(8) << 52 | NTASI_RTKIT_EPMAP_DONE | UINT64_C(1) << 32 |
                                application_endpoints(m->cfg));
        break;
    case 5u: { /* start of an endpoint */
        const uint32_t ep = (uint32_t)(payload >> 32 & 0xFFu);

        if (ep == NTASI_RTKIT_EP_CRASHLOG)
            put_fifo(m, ep, UINT64_C(1) << 52 | UINT64_C(4) << 44 |
                                (m->cfg->own_crashlog ? UINT64_C(0x103D9870000) : 0u));
        else if (ep == NTASI_RTKIT_EP_SYSLOG || ep == NTASI_RTKIT_EP_IOREPORT)
            put_fifo(m, ep, UINT64_C(1) << 52 | UINT64_C(5) << 44);
        else if (ep == NTASI_RTKIT_EP_OSLOG) {
            put_fifo(m, ep, UINT64_C(1) << 56 | UINT64_C(0x3000) << 36);
            put_fifo(m, 0u, UINT64_C(7) << 52 | 0x20u); /* IOP power on */
        }
        break;
    }
    case 0xBu:
        put_fifo(m, 0u, payload);
        break;
    default:
        NEVER("unexpected management message");
    }
}

/* Works off what the driver put into one ring. */
static void firmware_reads(struct machine *m, uint32_t endpoint)
{
    struct ntasi_afk_runtime *rt = &m->ep[endpoint - EP_MIN].rt;
    struct ntasi_afk_runtime_entry e;

    while (ntasi_afk_runtime_rx_peek(rt, &e) == NTASI_AFK_RUNTIME_DATA_READY) {
        mix(&m->firmware_saw, e.payload, e.size);
        mix32(&m->firmware_saw, e.channel << 8 | e.type);
        CHECK(ntasi_afk_runtime_rx_ack(rt) == NTASI_AFK_RUNTIME_OK);
    }
}

/* ---- the mailbox ---- */

static uint32_t mbox_read32(void *opaque, uint32_t offset)
{
    struct machine *m = ((struct driver *)opaque)->m;

    if (offset == NTASI_ASC_MBOX_I2A_CONTROL && m->to_driver.head == m->to_driver.tail)
        return NTASI_ASC_MBOX_CONTROL_EMPTY;
    return 0u;
}

static uint64_t mbox_read64(void *opaque, uint32_t offset)
{
    struct fifo *f = &((struct driver *)opaque)->m->to_driver;

    if (offset == NTASI_ASC_MBOX_I2A_RECV0)
        return f->payload[f->head % FIFO];
    CHECK(offset == NTASI_ASC_MBOX_I2A_RECV1);
    return f->endpoint[f->head++ % FIFO];
}

static void mbox_write64(void *opaque, uint32_t offset, uint64_t value)
{
    struct machine *m = ((struct driver *)opaque)->m;

    if (offset == NTASI_ASC_MBOX_A2I_SEND0) {
        m->sending = value;
        return;
    }
    CHECK(offset == NTASI_ASC_MBOX_A2I_SEND1);
    firmware_receives(m, (uint32_t)value, m->sending);
}

static uint32_t cpu_read32(void *opaque, uint32_t offset)
{
    return offset == NTASI_ASC_CPU_CONTROL && ((struct driver *)opaque)->m->started
               ? NTASI_ASC_CPU_CONTROL_START : 0u;
}

static void cpu_write32(void *opaque, uint32_t offset, uint32_t value)
{
    (void)opaque;
    (void)offset;
    (void)value;
    NEVER("the CPU control is not written");
}

/* ---- the driver ---- */

static void machine_init(struct machine *m, const struct config *cfg)
{
    uint32_t i;

    memset(m, 0, sizeof(*m));
    m->cfg = cfg;
    m->fail_map = m->fail_table = -1;
    m->file = tmpfile();
    CHECK(m->file != NULL && ftruncate(fileno(m->file), (off_t)RAM_SIZE) == 0);
    m->ram = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fileno(m->file), 0);
    CHECK(m->ram != MAP_FAILED);
    m->started = true; /* the loader starts it */
    for (i = 0; i < DISPEXT_HANDOVER_DARTS; i++) {
        m->root[i] = (uint64_t *)(void *)ram_at(m, take_page(m));
        m->root[i][3] = UINT64_C(0x12345401); /* somebody else's */
    }
}

static void machine_free(struct machine *m)
{
    uint32_t i;

    CHECK(m->maps == 0u && m->tables == 0u);
    for (i = 0; i < 16u; i++)
        if (m->ep[i].view != NULL)
            CHECK(munmap(m->ep[i].view, 2u * PAGE) == 0);
    CHECK(munmap(m->ram, RAM_SIZE) == 0);
    CHECK(fclose(m->file) == 0);
}

static const uint64_t dma_sizes[DISPEXT_HANDOVER_DMAS] = {
    OOL_SIZE, OOL_SIZE, OOL_SIZE, OOL_SIZE, AV_SIZE, AV_SIZE, FB_SIZE, FB_SIZE, FB_SIZE,
};

/* What a driver sets up before it boots the firmware, and before it takes it over. */
static void driver_init(struct driver *d, struct machine *m, uint64_t iova_base)
{
    static const struct ntasi_asc_ops asc_ops = {
        .cpu_read32 = cpu_read32, .cpu_write32 = cpu_write32, .mailbox_read32 = mbox_read32,
        .mailbox_read64 = mbox_read64, .mailbox_write64 = mbox_write64,
    };
    uint32_t i;

    memset(d, 0, sizeof(*d));
    d->m = m;
    for (i = 0; i < DISPEXT_HANDOVER_DARTS; i++) {
        uint64_t *roots[1] = { m->root[i] };

        CHECK(ntasi_dart_handoff_init(&d->dart[i], roots, iova_base, ARENA, &dart_ops, d) == 0);
    }
    CHECK(ntasi_asc_init_variant(&d->asc, &asc_ops, &ntasi_asc_hw_v4, d, 64u) == NTASI_ASC_OK);
    CHECK(asi_dcp_rtkit_transport_init(&d->rtkit, &d->dart[0], &d->asc, &rtkit_ops, d, 64u) == 0);
    d->rtkit.rtkit.boot_mode = NTASI_RTKIT_BOOT_MODE_WAKE;
    d->rtkit.rtkit.compat_flags = NTASI_RTKIT_COMPAT_LINUX_DCP_T8142;
    for (i = 0; i < DISPEXT_HANDOVER_DMAS; i++)
        d->dma[i].expected = dma_sizes[i];
}

static struct dispext_handover_session session(struct driver *d)
{
    struct dispext_handover_session s;
    uint32_t i;

    memset(&s, 0, sizeof(s));
    s.dart[0] = &d->dart[0];
    s.dart[1] = &d->dart[1];
    s.rtkit = &d->rtkit;
    for (i = 0; i < DISPEXT_HANDOVER_AFKS; i++)
        s.afk[i] = &d->afk[i];
    memcpy(s.dma, d->dma, sizeof(s.dma));
    s.services = d->services;
    s.afk_ops = &afk_ops;
    s.afk_opaque = d;
    return s;
}

static struct asi_dcp_afk_transport *afk_by_endpoint(struct driver *d, uint32_t endpoint)
{
    uint32_t i;

    for (i = 0; i < DISPEXT_HANDOVER_AFKS; i++)
        if (d->afk[i].dart != NULL && d->afk[i].afk.endpoint == endpoint)
            return &d->afk[i];
    return NULL;
}

static void driver_pumps(struct driver *d)
{
    for (;;) {
        struct ntasi_afk_runtime_entry e;
        struct asi_dcp_afk_transport *afk;
        struct ntasi_asc_message message;
        int rc = asi_dcp_rtkit_transport_service(&d->rtkit, &message);

        if (rc == NTASI_RTKIT_RUNTIME_NO_MESSAGE)
            return;
        CHECK(rc >= 0);
        if (rc != NTASI_RTKIT_RUNTIME_APP_MESSAGE)
            continue;
        afk = afk_by_endpoint(d, message.endpoint);
        CHECK(afk != NULL);
        rc = asi_dcp_afk_transport_handle(afk, message.payload);
        CHECK(rc >= 0);
        if (rc != NTASI_AFK_RUNTIME_DATA_READY)
            continue;
        while (asi_dcp_afk_transport_rx_peek(afk, &e) == NTASI_AFK_RUNTIME_DATA_READY) {
            mix(&d->m->driver_saw, e.payload, e.size);
            mix32(&d->m->driver_saw, message.endpoint << 24 | e.channel << 8 | e.type);
            CHECK(asi_dcp_afk_transport_rx_ack(afk) == 0);
        }
    }
}

static void allocate_dma(struct driver *d, uint32_t i)
{
    struct dispext_handover_dma *dma = &d->dma[i];
    const uint32_t dart = i >= DISPEXT_HANDOVER_DMA_FB ? DISPEXT_HANDOVER_DISP : DISPEXT_HANDOVER_DCP;

    dma->mapping.page_count = (size_t)dma_sizes[i] / PAGE;
    dma->mapping.physical_pages = new_pages(d->m, dma->mapping.page_count);
    dma->mapping.size = (size_t)dma_sizes[i];
    dma->mapping.cpu_address = stitch(d->m, dma->mapping.physical_pages, dma->mapping.page_count);
    dma->mapping.cookie = d;
    dma->range.length = dma_sizes[i];
    d->m->maps++;
    CHECK(ntasi_dart_handoff_map_pages(&d->dart[dart], dma->mapping.physical_pages,
                                       dma->mapping.page_count, &dma->range.iova) == 0);
}

static void driver_boots(struct driver *d, struct machine *m)
{
    static const uint8_t used[5] = { 0x20u, 0x23u, 0x24u, 0x2Au, 0x29u };
    struct dispext_handover_services *sv = &d->services;
    uint32_t i, count = 0;

    driver_init(d, m, m->cfg->iova_base);
    CHECK(asi_dcp_rtkit_transport_boot(&d->rtkit) == NTASI_RTKIT_RUNTIME_OK);
    for (i = 0; i < 5u; i++)
        if (i != DISPEXT_HANDOVER_AFK_AUDIO || m->cfg->audio)
            CHECK(asi_dcp_afk_transport_init(&d->afk[i], &d->dart[0], used[i], &afk_ops, d) == 0);
    for (i = 0; i < 16u; i++)
        if ((m->cfg->aux & (1u << i)) != 0u)
            CHECK(asi_dcp_afk_transport_init(&d->afk[DISPEXT_HANDOVER_AFK_AUX + count++],
                                             &d->dart[0], (uint8_t)(EP_MIN + i), &afk_ops, d) == 0);
    for (i = 0; i < DISPEXT_HANDOVER_AFKS; i++) {
        if (d->afk[i].dart == NULL)
            continue;
        CHECK(ntasi_rtkit_runtime_start_endpoint(&d->rtkit.rtkit, d->afk[i].afk.endpoint) == 0);
        CHECK(asi_dcp_afk_transport_start(&d->afk[i]) == 0);
        driver_pumps(d);
        CHECK(d->afk[i].afk.state == NTASI_AFK_STATE_STARTED);
    }
    for (i = 0; i < DISPEXT_HANDOVER_DMAS; i++) {
        if ((i < DISPEXT_HANDOVER_DMA_AUDIO_TX) ||
            (i < DISPEXT_HANDOVER_DMA_FB && m->cfg->audio) ||
            (i >= DISPEXT_HANDOVER_DMA_FB && m->cfg->frames))
            allocate_dma(d, i);
    }
    sv->aux_count = count;
    sv->iboot_announced = sv->iboot_wire_v2 = 1u;
    sv->iboot_channel = 3u;
    sv->dptx_announced = sv->dptx_wire_v2 = 1u;
    sv->dptx_channel = 5u;
    sv->dptx_ep = 0x2Au;
    if (m->cfg->audio) {
        sv->audio_ep = 0x29u;
        sv->audio_ep_started = sv->audio_announced = sv->audio_inline = 1u;
        memcpy(sv->audio_wire_name, "dcpav-audio-interface-epic:0", 29u);
    }
}

static void unmap(void *opaque, struct dispext_handover_mapping *mapping)
{
    struct driver *d = opaque;

    CHECK(mapping->cookie == d);
    CHECK(munmap(mapping->cpu_address, mapping->size) == 0);
    free((void *)(uintptr_t)mapping->physical_pages);
    memset(mapping, 0, sizeof(*mapping));
    d->m->maps--;
}

static int map(void *opaque, uint32_t dart, const struct dispext_handover_range *range,
               bool write_combined, struct dispext_handover_mapping *mapping)
{
    struct driver *d = opaque;
    const size_t count = (size_t)range->length / PAGE;
    uint64_t *pages;
    size_t i;

    CHECK(write_combined == (dart == DISPEXT_HANDOVER_DISP));
    if (d->m->fail_map >= 0 && d->m->fail_map-- == 0)
        return -1;
    pages = malloc(count * sizeof(*pages));
    CHECK(pages != NULL);
    for (i = 0; i < count; i++)
        CHECK(ntasi_dart_handoff_lookup(&d->dart[dart], range->iova + i * PAGE, &pages[i]) == 0);
    mapping->physical_pages = pages;
    mapping->page_count = count;
    mapping->size = (size_t)range->length;
    mapping->cpu_address = stitch(d->m, pages, count);
    mapping->cookie = d;
    d->m->maps++;
    return 0;
}

static int adopt_table(void *opaque, uint32_t dart, size_t window)
{
    struct driver *d = opaque;
    uint64_t physical;
    uint64_t *cpu;

    if (d->m->fail_table >= 0 && d->m->fail_table-- == 0)
        return -1;
    CHECK(ntasi_dart_handoff_table_address(&d->dart[dart], window, &physical) == 0);
    cpu = (uint64_t *)(void *)stitch(d->m, &physical, 1u);
    if (ntasi_dart_handoff_adopt_table(&d->dart[dart], window, cpu, physical) != 0) {
        CHECK(munmap(cpu, PAGE) == 0);
        return -1;
    }
    d->m->tables++;
    return 0;
}

static struct dispext_handover_ops handover_ops(struct driver *d)
{
    const struct dispext_handover_ops ops = { d, adopt_table, map, unmap };

    return ops;
}

/* The leaving driver lets go of its views. The pages and the tables stay. */
static void driver_forgets(struct driver *d)
{
    uint32_t i, w;

    for (i = 0; i < ASI_DCP_RTKIT_BUFFER_COUNT; i++)
        if (d->rtkit.buffers[i].allocation_active)
            rtkit_release(d, 0u, &d->rtkit.buffers[i].allocation);
    for (i = 0; i < DISPEXT_HANDOVER_AFKS; i++)
        if (d->afk[i].allocation_active)
            afk_release(d, &d->afk[i].allocation);
    for (i = 0; i < DISPEXT_HANDOVER_DMAS; i++)
        if (d->dma[i].mapping.cpu_address != NULL)
            unmap(d, &d->dma[i].mapping);
    for (i = 0; i < DISPEXT_HANDOVER_DARTS; i++)
        for (w = 0; w < NTASI_DART_HANDOFF_MAX_WINDOWS; w++)
            if (d->dart[i].tables[w].owned)
                release_table(d, d->dart[i].tables[w].cpu_address, 0u);
    memset(d, 0xEE, sizeof(*d));
}

static const struct dispext_handover_slot this_slot = {
    1u, 0x5u, { 5u, 0u }, UINT64_C(0x319000000), { UINT64_C(0x31930C000), UINT64_C(0x31A304000) },
};

static bool leave(struct driver *d, struct dispext_handover_record *record)
{
    const struct dispext_handover_session s = session(d);

    return dispext_handover_save(record, &this_slot, &s);
}

static enum dispext_handover_result arrive(struct driver *d, struct machine *m,
                                           const struct dispext_handover_record *record)
{
    enum dispext_handover_result result =
        dispext_handover_check(record, sizeof(*record), &this_slot);
    struct dispext_handover_session s;
    struct dispext_handover_ops ops;

    if (result != DISPEXT_HANDOVER_TAKE)
        return result;
    driver_init(d, m, record->dart[0].iova_base);
    s = session(d);
    result = dispext_handover_plan(record, &s, m->started);
    if (result != DISPEXT_HANDOVER_TAKE)
        return result;
    ops = handover_ops(d);
    if (!dispext_handover_load(record, &s, &ops))
        return DISPEXT_HANDOVER_FAILED;
    memcpy(d->dma, s.dma, sizeof(d->dma));
    d->services = s.services;
    return DISPEXT_HANDOVER_TAKE;
}

static void replace(struct driver *d, struct machine *m)
{
    struct dispext_handover_record *record = malloc(sizeof(*record));
    const uint32_t flushes = m->flushes, pages = m->pages_used;
    const unsigned maps = m->maps, tables = m->tables;
    const uint64_t mailbox = m->mailbox_saw;

    CHECK(record != NULL);
    CHECK(leave(d, record));
    driver_forgets(d);
    CHECK(m->maps == 0u && m->tables == 0u);
    CHECK(arrive(d, m, record) == DISPEXT_HANDOVER_TAKE);
    /* Nothing was sent, flushed or allocated for it. */
    CHECK(m->flushes == flushes && m->pages_used == pages && m->mailbox_saw == mailbox);
    CHECK(m->maps == maps && m->tables == tables);
    free(record);
}

/* Unmaps and frees all of it: what a driver does when the firmware lost its power. */
static void driver_ends(struct driver *d)
{
    uint32_t i;

    CHECK(asi_dcp_rtkit_transport_mark_firmware_quiesced(&d->rtkit) == 0);
    CHECK(asi_dcp_rtkit_transport_release(&d->rtkit) == 0);
    for (i = 0; i < DISPEXT_HANDOVER_AFKS; i++) {
        if (d->afk[i].dart == NULL)
            continue;
        CHECK(asi_dcp_afk_transport_mark_firmware_quiesced(&d->afk[i]) == 0);
        CHECK(asi_dcp_afk_transport_release(&d->afk[i]) == 0);
    }
    for (i = 0; i < DISPEXT_HANDOVER_DMAS; i++) {
        if (d->dma[i].mapping.cpu_address == NULL)
            continue;
        CHECK(ntasi_dart_handoff_unmap(&d->dart[i >= DISPEXT_HANDOVER_DMA_FB], d->dma[i].range.iova,
                                       d->dma[i].range.length) == 0);
        unmap(d, &d->dma[i].mapping);
    }
    CHECK(ntasi_dart_handoff_detach(&d->dart[0]) == 0);
    CHECK(ntasi_dart_handoff_detach(&d->dart[1]) == 0);
}

/* ---- the script ---- */

static uint32_t next(uint32_t *seed)
{
    *seed = *seed * 1664525u + 1013904223u;
    return *seed >> 8;
}

static void step(struct machine *m, struct driver *d, uint32_t op, uint32_t arg)
{
    struct asi_dcp_afk_transport *afk = &d->afk[arg % DISPEXT_HANDOVER_AFKS];
    uint8_t data[700];
    uint32_t size = 1u + arg / 16u % sizeof(data), i;

    for (i = 0; i < size; i++)
        data[i] = (uint8_t)(arg >> (i % 3u) * 8u) ^ (uint8_t)i;
    switch (op % 8u) {
    case 0: /* the driver sends; its sequence number is part of it */
    case 1:
        if (afk->dart == NULL)
            break;
        data[0] = (uint8_t)++d->services.dptx_seq;
        i = (uint32_t)asi_dcp_afk_transport_tx(afk, arg % 7u, NTASI_EPIC_TYPE_COMMAND, data, size);
        CHECK((int)i == NTASI_AFK_RUNTIME_OK || (int)i == NTASI_AFK_RUNTIME_ERR_FULL);
        mix32(&m->driver_saw, i);
        break;
    case 2: /* the firmware sends, and nobody looks yet */
    case 3:
        if (afk->dart == NULL || m->to_driver.tail - m->to_driver.head > FIFO - 8u)
            break;
        i = afk->afk.endpoint - EP_MIN;
        (void)ntasi_afk_runtime_tx(&m->ep[i].rt, arg % 5u, NTASI_EPIC_TYPE_NOTIFY, data, size);
        break;
    case 4:
        if (afk->dart != NULL)
            firmware_reads(m, afk->afk.endpoint);
        break;
    case 5:
        if (m->to_driver.tail - m->to_driver.head < FIFO - 8u)
            put_fifo(m, NTASI_RTKIT_EP_SYSLOG, UINT64_C(5) << 52 | arg);
        break;
    case 6: { /* a buffer of the driver's, both ways */
        const uint32_t n = arg % DISPEXT_HANDOVER_DMAS;
        const uint64_t offset = arg % (dma_sizes[n] - sizeof(data));
        const uint32_t dart = n >= DISPEXT_HANDOVER_DMA_FB;

        if (d->dma[n].range.length == 0u)
            break;
        memcpy(d->dma[n].mapping.cpu_address + offset, data, size);
        for (i = 0; i < size; i += 61u) {
            uint8_t *seen = ram_at(m, translate(m, dart, d->dma[n].range.iova + offset + i));

            mix(&m->firmware_saw, seen, 1u);
            *seen = (uint8_t)(*seen + 1u);
        }
        mix(&m->driver_saw, d->dma[n].mapping.cpu_address + offset, size);
        break;
    }
    default:
        driver_pumps(d);
        break;
    }
}

/* What the RTKit side of a driver knows; its traces and counters are its own. */
static void check_same_rtkit(const struct asi_dcp_rtkit_transport *a,
                             const struct asi_dcp_rtkit_transport *b)
{
    const struct ntasi_rtkit_runtime *ra = &a->rtkit, *rb = &b->rtkit;
    uint32_t i;

    CHECK(ra->iop_power == rb->iop_power && ra->ap_power == rb->ap_power);
    CHECK(ra->ap_power_acked == rb->ap_power_acked && ra->boot_step == rb->boot_step);
    CHECK(ra->booted == rb->booted && ra->crashed == rb->crashed);
    CHECK(ra->system_endpoints == rb->system_endpoints);
    CHECK(memcmp(ra->started_endpoints, rb->started_endpoints, sizeof(ra->started_endpoints)) == 0);
    CHECK(memcmp(ra->advertised_endpoints, rb->advertised_endpoints,
                 sizeof(ra->advertised_endpoints)) == 0);
    CHECK(ra->optional_endpoints_failed == rb->optional_endpoints_failed);
    CHECK(ra->inherited_buffers == rb->inherited_buffers && ra->hello_version == rb->hello_version);
    for (i = 0; i < ASI_DCP_RTKIT_BUFFER_COUNT; i++) {
        const struct asi_dcp_rtkit_buffer *x = &a->buffers[i], *y = &b->buffers[i];

        CHECK(x->iova == y->iova && x->mapped_length == y->mapped_length);
        CHECK(x->endpoint == y->endpoint && x->allocation_active == y->allocation_active);
        CHECK(x->mapping_owned == y->mapping_owned);
        CHECK(x->firmware_has_buffer == y->firmware_has_buffer);
        CHECK(x->release_pending == y->release_pending);
    }
}

static void test_equal(const struct config *cfg)
{
    static struct machine a, b;
    static struct driver da, db;
    struct dispext_handover_record *ra = calloc(1, sizeof(*ra)), *rb = calloc(1, sizeof(*rb));
    uint32_t seed = 7u, i;

    CHECK(ra != NULL && rb != NULL);
    machine_init(&a, cfg);
    machine_init(&b, cfg);
    driver_boots(&da, &a);
    driver_boots(&db, &b);
    /* An optional endpoint that did not start while booting. */
    da.rtkit.rtkit.optional_endpoints_failed = db.rtkit.rtkit.optional_endpoints_failed = 0x10u;
    for (i = 0; i < 6000u; i++) {
        const uint32_t op = next(&seed), arg = next(&seed);

        step(&a, &da, op, arg);
        step(&b, &db, op, arg);
        if (i % 97u == 0u)
            replace(&db, &b);
    }
    CHECK(a.firmware_saw == b.firmware_saw && a.driver_saw == b.driver_saw);
    CHECK(a.mailbox_saw == b.mailbox_saw && a.firmware_saw != 0u && a.driver_saw != 0u);
    CHECK(memcmp(&a.to_driver, &b.to_driver, sizeof(a.to_driver)) == 0);
    CHECK(memcmp(a.ram, b.ram, RAM_SIZE) == 0);
    check_same_rtkit(&da.rtkit, &db.rtkit);
    /* A driver that took over leaves the same record as the first one. */
    CHECK(leave(&da, ra) && leave(&db, rb));
    CHECK(memcmp(ra, rb, sizeof(*ra)) == 0);

    /* The second request for a crash log is the crash: the new driver knows that, too (E14). */
    driver_pumps(&db);
    put_fifo(&b, NTASI_RTKIT_EP_CRASHLOG, UINT64_C(1) << 52 | UINT64_C(4) << 44 |
                                              (cfg->own_crashlog ? UINT64_C(0x103D9870000) : 0u));
    CHECK(asi_dcp_rtkit_transport_service(&db.rtkit, NULL) == NTASI_RTKIT_RUNTIME_ERR_CRASHED);
    CHECK(!leave(&db, rb));

    driver_ends(&da);
    driver_ends(&db);
    machine_free(&a);
    machine_free(&b);
    free(ra);
    free(rb);
}

/* ---- what can be wrong ---- */

static void seal(struct dispext_handover_record *r)
{
    const uint8_t *p = (const uint8_t *)r + sizeof(r->crc);
    uint32_t crc = 0xFFFFFFFFu;
    size_t i;
    int bit;

    for (i = 0; i < sizeof(*r) - sizeof(r->crc); i++) {
        crc ^= p[i];
        for (bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    r->crc = ~crc;
}

/* A whole record with one value out of range: refused although its CRC is right (E7). */
static void test_values(const struct dispext_handover_record *good)
{
    struct dispext_handover_record *r = malloc(sizeof(*r));
    unsigned n = 0;

    CHECK(r != NULL);
    *r = *good;
    seal(r);
    CHECK(r->crc == good->crc);

#define BAD(change)                                                                                \
    do {                                                                                           \
        *r = *good;                                                                                \
        change;                                                                                    \
        CHECK(memcmp(r, good, sizeof(*r)) != 0);                                                   \
        seal(r);                                                                                   \
        if (dispext_handover_check(r, sizeof(*r), &this_slot) != DISPEXT_HANDOVER_BAD_RECORD) {    \
            fprintf(stderr, "FAIL %s:%d (%s): taken: %s\n", __FILE__, __LINE__, g_case, #change);  \
            exit(1);                                                                               \
        }                                                                                          \
        n++;                                                                                       \
    } while (0)
#define AFK(i) r->afk[DISPEXT_HANDOVER_AFK_##i]

    BAD(r->magic++);
    BAD(r->version++);
    BAD(r->size++);
    BAD(r->dart[0].iova_base += PAGE);
    BAD(r->dart[1].iova_base = UINT64_MAX - WINDOW + 1u);
    BAD(memset(r->dart[0].root, 0, sizeof(r->dart[0].root)));
    BAD(r->rtkit.iop_power = 0u);
    BAD(r->rtkit.ap_power = 0x10u);
    BAD(r->rtkit.shared[1].mapped_length -= 1u);
    BAD(r->rtkit.shared[1].mapped_length = ARENA + PAGE);
    BAD(r->rtkit.shared[1].device_address += 0x1000u);
    BAD(r->rtkit.shared[1].device_address = r->dart[0].iova_base - PAGE);
    BAD(r->rtkit.shared[1].device_address = r->dart[0].iova_base + ARENA);
    BAD(r->rtkit.shared[1].size = r->rtkit.shared[1].mapped_length + 1u);
    BAD(r->rtkit.shared[2].device_address = r->rtkit.shared[1].device_address);
    BAD(AFK(SYSTEM).present = 0u);
    BAD(AFK(SYSTEM).present = 2u);
    BAD(AFK(IBOOT).present = 0u);
    BAD(AFK(DPTX_CTRL).present = 0u);
    BAD(AFK(DPTX).present = 0u);
    BAD(AFK(SYSTEM).endpoint = 0x1Fu);
    BAD(AFK(SYSTEM).endpoint = 0x30u);
    BAD(AFK(SYSTEM).endpoint = 0x23u);
    BAD(AFK(IBOOT).state = NTASI_AFK_STATE_START_SENT);
    BAD(AFK(DPTX).state = NTASI_AFK_STATE_FAILED);
    BAD(AFK(DPTX_CTRL).state = NTASI_AFK_STATE_FAILED + 1u);
    BAD(AFK(DPTX_CTRL).tag = 0x10000u);
    BAD(AFK(DPTX_CTRL).firmware_has_buffer = 2u);
    BAD(AFK(DPTX_CTRL).firmware_has_buffer = 0u);
    BAD(AFK(DPTX).buffer.length = 0u);
    BAD(AFK(DPTX).buffer.length += 64u);
    BAD(AFK(DPTX).buffer.length = PAGE);
    BAD(AFK(DPTX).buffer.iova = 0u);
    BAD(AFK(DPTX).buffer.iova += PAGE);
    BAD(AFK(DPTX).buffer.iova = UINT64_MAX - PAGE + 1u);
    BAD(AFK(DPTX).tx.ready = 0u);
    BAD(AFK(DPTX).tx.ready = 2u);
    BAD(AFK(DPTX).rx.ready = 0u);
    BAD(AFK(DPTX).tx.offset += 32u);
    BAD(AFK(DPTX).tx.offset = (uint32_t)AFK(DPTX).buffer.length);
    BAD(AFK(DPTX).tx.offset = 0xFFFFFFC0u);
    BAD(AFK(DPTX).tx.offset = AFK(DPTX).rx.offset);
    BAD(AFK(DPTX).tx.allocation_size += 64u);
    BAD(AFK(DPTX).tx.size += 64u);
    BAD(AFK(DPTX).tx.size = 0u; AFK(DPTX).tx.allocation_size = 3u * 64u * AFK(DPTX).tx.stride_blocks);
    BAD(AFK(DPTX).tx.stride_blocks = 0u);
    BAD(AFK(DPTX).tx.stride_blocks = 256u);
    BAD(r->dma[DISPEXT_HANDOVER_DMA_IBOOT_TX].length = 0u);
    BAD(r->dma[DISPEXT_HANDOVER_DMA_DPTX_RX].length = 0u);
    BAD(r->dma[DISPEXT_HANDOVER_DMA_DPTX_RX].length = PAGE / 2u);
    BAD(r->dma[DISPEXT_HANDOVER_DMA_DPTX_RX].iova = AFK(DPTX).buffer.iova);
    BAD(r->services.dptx_ep = 0x2Cu);
    BAD(r->services.iboot_wire_v2 = 0u);
    BAD(r->services.aux_count++);
    BAD(r->services.aux_count = 9u);
    BAD(memset(r->services.audio_wire_name, 'x', sizeof(r->services.audio_wire_name)));
    if (good->services.audio_ep_started) {
        BAD(r->services.audio_ep = 0x2Bu);
        BAD(AFK(AUDIO).present = 0u);
        BAD(r->dma[DISPEXT_HANDOVER_DMA_AUDIO_TX].length = 0u);
        BAD(r->dma[DISPEXT_HANDOVER_DMA_AUDIO_RX].length = 0u);
    } else {
        BAD(r->services.audio_ep_started = 1u);
    }
    if (good->services.aux_count > 1u) {
        BAD(r->services.aux_count--);
        BAD(memset(&r->afk[DISPEXT_HANDOVER_AFK_AUX], 0, sizeof(r->afk[0])));
        BAD(r->afk[DISPEXT_HANDOVER_AFK_AUX].endpoint = r->afk[DISPEXT_HANDOVER_AFK_AUX + 1u].endpoint);
    }
    if (good->dma[DISPEXT_HANDOVER_DMA_FB].length != 0u) {
        BAD(r->dma[DISPEXT_HANDOVER_DMA_FB].iova = r->dma[DISPEXT_HANDOVER_DMA_FB + 1u].iova + PAGE);
        BAD(memset(r->dart[1].root, 0, sizeof(r->dart[1].root)));
    }
    CHECK(n > 50u);

    /* E4: a sound record of something else */
#define OTHER(change)                                                                              \
    do {                                                                                           \
        *r = *good;                                                                                \
        change;                                                                                    \
        seal(r);                                                                                   \
        CHECK(dispext_handover_check(r, sizeof(*r), &this_slot) == DISPEXT_HANDOVER_OTHER_SLOT);   \
    } while (0)
    OTHER(r->slot.slot ^= 1u);
    OTHER(r->slot.dart_types = 0u);
    OTHER(r->slot.sid[0] = 0u);
    OTHER(r->slot.sid[1] = 5u);
    OTHER(r->slot.coproc_pa += 0x4000u);
    OTHER(r->slot.dart_pa[0] += 0x4000u);
    OTHER(r->slot.dart_pa[1] += 0x4000u);
    free(r);
}

/* A driver arrives and is refused, or fails: nothing it did may show. */
static void refused(struct machine *m, struct driver *d, const struct dispext_handover_record *r,
                    enum dispext_handover_result want)
{
    static uint8_t before[RAM_SIZE];
    const uint32_t flushes = m->flushes;
    uint32_t i, w;

    memcpy(before, m->ram, RAM_SIZE);
    CHECK(arrive(d, m, r) == want);
    CHECK(m->maps == 0u);
    if (want == DISPEXT_HANDOVER_FAILED) {
        for (i = 0; i < DISPEXT_HANDOVER_AFKS; i++)
            CHECK(d->afk[i].dart == NULL && !d->afk[i].allocation_active);
        CHECK(d->rtkit.dart == NULL && !d->rtkit.rtkit.booted);
        for (i = 0; i < DISPEXT_HANDOVER_DARTS; i++)
            for (w = 0; w < NTASI_DART_HANDOFF_MAX_WINDOWS; w++)
                if (d->dart[i].tables[w].owned)
                    release_table(d, d->dart[i].tables[w].cpu_address, 0u);
    }
    CHECK(m->tables == 0u && m->flushes == flushes);
    CHECK(memcmp(before, m->ram, RAM_SIZE) == 0);
}

static void test_refusals(const struct config *cfg)
{
    static struct machine m;
    static struct driver d;
    struct dispext_handover_record *r = malloc(sizeof(*r)), *good = malloc(sizeof(*good));
    struct dispext_handover_session s;
    uint64_t *slot0, *slot1, saved, saved1, *leaf;
    uint32_t bytes, i;
    unsigned maps, tables;

    CHECK(r != NULL && good != NULL);
    machine_init(&m, cfg);
    driver_boots(&d, &m);

    /* E14, E15: sessions that are not handed over */
#define KEEPS(change, undo)                                                                        \
    do {                                                                                           \
        change;                                                                                    \
        memset(r, 0x5A, sizeof(*r));                                                               \
        CHECK(!leave(&d, r));                                                                      \
        CHECK(dispext_handover_check(r, sizeof(*r), &this_slot) == DISPEXT_HANDOVER_BAD_RECORD);   \
        undo;                                                                                      \
    } while (0)
    KEEPS(d.rtkit.rtkit.crashed = true, d.rtkit.rtkit.crashed = false);
    KEEPS(d.rtkit.rtkit.booted = false, d.rtkit.rtkit.booted = true);
    KEEPS(d.dart[0].faulted = 1u, d.dart[0].faulted = 0u);
    KEEPS(d.dart[1].faulted = 1u, d.dart[1].faulted = 0u);
    KEEPS(d.afk[3].afk.state = NTASI_AFK_STATE_FAILED, d.afk[3].afk.state = NTASI_AFK_STATE_STARTED);
    KEEPS(d.afk[3].release_pending = 1u, d.afk[3].release_pending = 0u);
    KEEPS(d.rtkit.buffers[1].release_pending = 1u, d.rtkit.buffers[1].release_pending = 0u);
    KEEPS(d.rtkit.application.allocation_active = 1u, d.rtkit.application.allocation_active = 0u);
    KEEPS(d.services.iboot_wire_v2 = 0u, d.services.iboot_wire_v2 = 1u);
    KEEPS(d.dma[2].range.length = 0u, d.dma[2].range.length = OOL_SIZE);
    /* A service nobody announced yet, and an endpoint the firmware never finished, are fine. */
    d.services.iboot_announced = d.services.iboot_wire_v2 = 0u;
    CHECK(leave(&d, r));
    d.services.iboot_announced = d.services.iboot_wire_v2 = 1u;

    CHECK(leave(&d, good));
    maps = m.maps;
    tables = m.tables;
    driver_forgets(&d);
    test_values(good);

    /* E5 */
    CHECK(dispext_handover_check(NULL, 0u, &this_slot) == DISPEXT_HANDOVER_BAD_RECORD);
    CHECK(dispext_handover_check(good, sizeof(*good) - 1u, &this_slot) == DISPEXT_HANDOVER_BAD_RECORD);
    CHECK(dispext_handover_check(good, 3u, &this_slot) == DISPEXT_HANDOVER_BAD_RECORD);
    for (bytes = 0; bytes < sizeof(*good); bytes++) {
        *r = *good;
        ((uint8_t *)r)[bytes] ^= 0x10u;
        CHECK(dispext_handover_check(r, sizeof(*r), &this_slot) == DISPEXT_HANDOVER_BAD_RECORD);
    }

    /* E1: not started, or started with none of our tables */
    slot0 = &m.root[0][(cfg->iova_base >> 25) & 0x7FFu];
    slot1 = &m.root[1][(cfg->iova_base >> 25) & 0x7FFu];
    saved = *slot0;
    saved1 = *slot1;
    m.started = false;
    refused(&m, &d, good, DISPEXT_HANDOVER_BOOT);
    m.started = true;
    *slot0 = *slot1 = 0u;
    refused(&m, &d, good, DISPEXT_HANDOVER_BOOT);
    /* E6: only one of the two, or another table */
    *slot1 = saved1;
    if (saved1 != 0u)
        refused(&m, &d, good, DISPEXT_HANDOVER_MOVED);
    *slot0 = saved + 0x400u;
    refused(&m, &d, good, DISPEXT_HANDOVER_MOVED);
    *slot0 = saved;
    if (saved1 != 0u) {
        *slot1 = saved1 + 0x400u;
        refused(&m, &d, good, DISPEXT_HANDOVER_MOVED);
        *slot1 = saved1;
    }
    /* E6: a page of a buffer is gone, a table is damaged */
    leaf = (uint64_t *)(void *)ram_at(&m, (saved >> 10 & 0x3FFFFFFFu) << 14);
    leaf += (good->dma[DISPEXT_HANDOVER_DMA_DPTX_RX].iova - cfg->iova_base) / PAGE + 1u;
    saved = *leaf;
    *leaf = 0u;
    refused(&m, &d, good, DISPEXT_HANDOVER_FAILED);
    *leaf = saved & ~UINT64_C(1);
    refused(&m, &d, good, DISPEXT_HANDOVER_FAILED);
    *leaf = saved;
    /* E6: the buffer of an endpoint does not hold its ring */
    {
        const struct dispext_handover_afk *afk = &good->afk[DISPEXT_HANDOVER_AFK_DPTX];
        uint8_t *size = ram_at(&m, translate(&m, 0u, afk->buffer.iova + afk->rx.offset));

        size[1] ^= 1u;
        refused(&m, &d, good, DISPEXT_HANDOVER_FAILED);
        size[1] ^= 1u;
    }
    /* Another driver works with other buffer sizes. */
    driver_init(&d, &m, cfg->iova_base);
    s = session(&d);
    s.dma[DISPEXT_HANDOVER_DMA_DPTX_RX].expected += PAGE;
    CHECK(dispext_handover_plan(good, &s, true) == DISPEXT_HANDOVER_BAD_RECORD);
    /* The arena is not where the record has it. */
    driver_init(&d, &m, cfg->iova_base + WINDOW);
    s = session(&d);
    CHECK(dispext_handover_plan(good, &s, true) == DISPEXT_HANDOVER_MOVED);

    /* E3: no record */
    driver_init(&d, &m, cfg->iova_base);
    s = session(&d);
    CHECK(dispext_handover_plan(NULL, &s, true) == DISPEXT_HANDOVER_NO_RECORD);
    CHECK(dispext_handover_plan(NULL, &s, false) == DISPEXT_HANDOVER_BOOT);
    saved = *slot0;
    *slot0 = *slot1 = 0u;
    CHECK(dispext_handover_plan(NULL, &s, true) == DISPEXT_HANDOVER_BOOT);
    *slot0 = saved;
    CHECK(dispext_handover_plan(NULL, &s, true) == DISPEXT_HANDOVER_NO_RECORD);
    *slot1 = saved1;
    d.dart[0].initialized = 0u;
    *slot0 = *slot1 = 0u;
    CHECK(dispext_handover_plan(NULL, &s, true) == DISPEXT_HANDOVER_NO_RECORD);
    *slot0 = saved;
    *slot1 = saved1;

    /* E16: every step fails once; the record is still good afterwards */
    for (i = 0; i < tables; i++) {
        m.fail_table = (int)i;
        refused(&m, &d, good, DISPEXT_HANDOVER_FAILED);
        CHECK(m.fail_table == -1);
    }
    for (i = 0; i < maps; i++) {
        m.fail_map = (int)i;
        refused(&m, &d, good, DISPEXT_HANDOVER_FAILED);
        CHECK(m.fail_map == -1);
    }
    CHECK(arrive(&d, &m, good) == DISPEXT_HANDOVER_TAKE);
    CHECK(m.maps == maps && m.tables == tables);
    CHECK(leave(&d, r) && memcmp(r, good, sizeof(*r)) == 0);
    driver_ends(&d);
    machine_free(&m);
    free(r);
    free(good);
}

int main(void)
{
    uint32_t i;

    for (i = 0; i < CONFIGS; i++) {
        g_case = configs[i].name;
        test_equal(&configs[i]);
        test_refusals(&configs[i]);
    }
    puts("AppleDisplayExtHandoverCore: PASS");
    return 0;
}
