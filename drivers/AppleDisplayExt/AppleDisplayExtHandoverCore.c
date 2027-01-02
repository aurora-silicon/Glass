/* SPDX-License-Identifier: MIT */
#include "AppleDisplayExtHandoverCore.h"

#include <string.h>

#define PAGE_BYTES  ((uint64_t)NTASI_DART_PAGE_SIZE)
#define ARENA_BYTES (NTASI_DART_HANDOFF_MAX_WINDOWS * NTASI_DART_HANDOFF_WINDOW_SIZE)

/* Order of asi_dcp_rtkit_transport.buffers */
static const uint8_t shared_endpoints[ASI_DCP_RTKIT_BUFFER_COUNT] = {
    NTASI_RTKIT_EP_CRASHLOG, NTASI_RTKIT_EP_SYSLOG, NTASI_RTKIT_EP_IOREPORT, NTASI_RTKIT_EP_OSLOG,
};

/* The record is copied, compared and summed as bytes: no holes. */
_Static_assert(sizeof(struct dispext_handover_slot) == 40u, "slot");
_Static_assert(sizeof(struct dispext_handover_services) == 108u, "services");
_Static_assert(sizeof(struct dispext_handover_afk) == 80u, "AFK");
_Static_assert(offsetof(struct dispext_handover_record, services) + 108u + 4u ==
                   sizeof(struct dispext_handover_record), "record");

static uint32_t crc32(const uint8_t *p, size_t size)
{
    uint32_t crc = 0xFFFFFFFFu;
    int bit;

    while (size-- != 0u) {
        crc ^= *p++;
        for (bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static uint32_t record_crc(const struct dispext_handover_record *record)
{
    return crc32((const uint8_t *)record + sizeof(record->crc),
                 sizeof(*record) - sizeof(record->crc));
}

static uint32_t dma_dart(uint32_t index)
{
    return index >= DISPEXT_HANDOVER_DMA_FB ? DISPEXT_HANDOVER_DISP : DISPEXT_HANDOVER_DCP;
}

static struct ntasi_rtkit_shared_buffer *shared_buffer(struct ntasi_rtkit_runtime *rtkit,
                                                       uint32_t index)
{
    switch (shared_endpoints[index]) {
    case NTASI_RTKIT_EP_CRASHLOG:
        return &rtkit->crashlog;
    case NTASI_RTKIT_EP_SYSLOG:
        return &rtkit->syslog;
    case NTASI_RTKIT_EP_IOREPORT:
        return &rtkit->ioreport;
    default:
        return &rtkit->oslog;
    }
}

static bool power_on(uint32_t state)
{
    return (state & 0xFFu) == NTASI_RTKIT_POWER_ON;
}

/* ---- checking a record ---- */

/* Every buffer of a record, for one DART */
struct range_list {
    struct dispext_handover_range range[ASI_DCP_RTKIT_BUFFER_COUNT + DISPEXT_HANDOVER_AFKS +
                                        DISPEXT_HANDOVER_DMAS];
    uint32_t count;
};

/* Adds a range that lies in the arena, on whole pages, and on nothing added before. */
static bool add_range(struct range_list *list, uint64_t base,
                      const struct dispext_handover_range *range)
{
    uint32_t i;

    if (((range->iova | range->length) & (PAGE_BYTES - 1u)) != 0u || range->iova < base ||
        range->length > ARENA_BYTES || range->iova - base > ARENA_BYTES - range->length)
        return false;
    for (i = 0; i < list->count; i++)
        if (range->iova < list->range[i].iova + list->range[i].length &&
            list->range[i].iova < range->iova + range->length)
            return false;
    list->range[list->count++] = *range;
    return true;
}

static bool ring_valid(const struct dispext_handover_ring *ring, uint64_t length)
{
    const uint32_t stride = ring->stride_blocks * NTASI_AFK_BLOCK_SIZE;

    if (ring->ready == 0u)
        return ring->offset == 0u && ring->allocation_size == 0u && ring->size == 0u &&
               ring->stride_blocks == 0u;
    return ring->ready == 1u && ring->stride_blocks != 0u && ring->stride_blocks <= UINT8_MAX &&
           (ring->offset & (NTASI_AFK_BLOCK_SIZE - 1u)) == 0u && ring->size >= stride &&
           ring->size % stride == 0u && ring->allocation_size > ring->size &&
           ring->allocation_size - ring->size == 3u * stride &&
           (uint64_t)ring->offset + ring->allocation_size <= length;
}

static bool afk_valid(const struct dispext_handover_afk *afk)
{
    const bool buffer = afk->buffer.length != 0u;
    const bool rings = afk->tx.ready != 0u && afk->rx.ready != 0u;

    if (afk->present != 1u || afk->endpoint < 0x20u || afk->endpoint > 0x2Fu ||
        afk->state > NTASI_AFK_STATE_FAILED || afk->tag > UINT16_MAX ||
        afk->firmware_has_buffer > 1u || (!buffer && afk->firmware_has_buffer != 0u) ||
        (!buffer && afk->buffer.iova != 0u) || !ring_valid(&afk->tx, afk->buffer.length) ||
        !ring_valid(&afk->rx, afk->buffer.length))
        return false;
    if (rings && (uint64_t)afk->tx.offset < (uint64_t)afk->rx.offset + afk->rx.allocation_size &&
        (uint64_t)afk->rx.offset < (uint64_t)afk->tx.offset + afk->tx.allocation_size)
        return false;
    if (afk->state >= NTASI_AFK_STATE_BUFFER_READY && afk->state <= NTASI_AFK_STATE_SHUTDOWN_SENT &&
        afk->firmware_has_buffer == 0u)
        return false;
    return afk->state < NTASI_AFK_STATE_START_SENT || afk->state > NTASI_AFK_STATE_SHUTDOWN_SENT ||
           rings;
}

static bool dart_valid(const struct dispext_handover_record *record, uint32_t dart)
{
    const uint64_t base = record->dart[dart].iova_base;

    return (base & (NTASI_DART_HANDOFF_WINDOW_SIZE - 1u)) == 0u &&
           base <= UINT64_MAX - ARENA_BYTES;
}

/* Every window a buffer touches has a table of ours. */
static bool windows_owned(const struct dispext_handover_record *record, uint32_t dart,
                          const struct range_list *list)
{
    uint32_t i;

    for (i = 0; i < list->count; i++) {
        const uint64_t first = list->range[i].iova - record->dart[dart].iova_base;
        uint64_t window = first / NTASI_DART_HANDOFF_WINDOW_SIZE;
        const uint64_t last =
            (first + list->range[i].length - 1u) / NTASI_DART_HANDOFF_WINDOW_SIZE;

        for (; window <= last; window++)
            if (record->dart[dart].root[window] == 0u)
                return false;
    }
    return true;
}

static bool services_valid(const struct dispext_handover_record *record)
{
    const struct dispext_handover_services *sv = &record->services;
    const struct dispext_handover_afk *audio = &record->afk[DISPEXT_HANDOVER_AFK_AUDIO];
    uint32_t i;

    if (sv->aux_count > DISPEXT_HANDOVER_AUX_MAX ||
        sv->dptx_ep != record->afk[DISPEXT_HANDOVER_AFK_DPTX].endpoint ||
        (sv->iboot_announced != 0u && sv->iboot_wire_v2 == 0u) ||
        memchr(sv->audio_wire_name, 0, sizeof(sv->audio_wire_name)) == NULL)
        return false;
    for (i = 0; i < DISPEXT_HANDOVER_AUX_MAX; i++)
        if ((record->afk[DISPEXT_HANDOVER_AFK_AUX + i].present != 0u) != (i < sv->aux_count))
            return false;
    return sv->audio_ep_started == 0u ||
           (audio->present != 0u && sv->audio_ep == audio->endpoint &&
            record->dma[DISPEXT_HANDOVER_DMA_AUDIO_TX].length != 0u &&
            record->dma[DISPEXT_HANDOVER_DMA_AUDIO_RX].length != 0u);
}

static bool content_valid(const struct dispext_handover_record *record)
{
    struct range_list list[DISPEXT_HANDOVER_DARTS];
    uint32_t endpoints = 0u, i;

    memset(list, 0, sizeof(list));
    if (!dart_valid(record, DISPEXT_HANDOVER_DCP) || !dart_valid(record, DISPEXT_HANDOVER_DISP) ||
        !power_on(record->rtkit.iop_power) || !power_on(record->rtkit.ap_power))
        return false;
    for (i = 0; i < ASI_DCP_RTKIT_BUFFER_COUNT; i++) {
        const struct dispext_handover_shared *shared = &record->rtkit.shared[i];
        const struct dispext_handover_range range = { shared->device_address,
                                                      shared->mapped_length };

        if (range.length != 0u &&
            (shared->size == 0u || shared->size > range.length ||
             !add_range(&list[DISPEXT_HANDOVER_DCP], record->dart[DISPEXT_HANDOVER_DCP].iova_base,
                        &range)))
            return false;
    }
    for (i = 0; i < DISPEXT_HANDOVER_AFKS; i++) {
        const struct dispext_handover_afk *afk = &record->afk[i];

        if (afk->present == 0u) {
            if (i <= DISPEXT_HANDOVER_AFK_DPTX)
                return false;
            continue;
        }
        if (!afk_valid(afk) || (endpoints & (1u << (afk->endpoint - 0x20u))) != 0u ||
            (i <= DISPEXT_HANDOVER_AFK_DPTX && afk->state != NTASI_AFK_STATE_STARTED))
            return false;
        endpoints |= 1u << (afk->endpoint - 0x20u);
        if (afk->buffer.length != 0u &&
            !add_range(&list[DISPEXT_HANDOVER_DCP], record->dart[DISPEXT_HANDOVER_DCP].iova_base,
                       &afk->buffer))
            return false;
    }
    for (i = 0; i < DISPEXT_HANDOVER_DMAS; i++) {
        const uint32_t dart = dma_dart(i);

        if (record->dma[i].length == 0u) {
            if (i <= DISPEXT_HANDOVER_DMA_DPTX_RX)
                return false;
            continue;
        }
        if (!add_range(&list[dart], record->dart[dart].iova_base, &record->dma[i]))
            return false;
    }
    return windows_owned(record, DISPEXT_HANDOVER_DCP, &list[DISPEXT_HANDOVER_DCP]) &&
           windows_owned(record, DISPEXT_HANDOVER_DISP, &list[DISPEXT_HANDOVER_DISP]) &&
           services_valid(record);
}

enum dispext_handover_result dispext_handover_check(const void *record, size_t size,
                                                    const struct dispext_handover_slot *slot)
{
    const struct dispext_handover_record *r = record;

    if (r == NULL || size != sizeof(*r) || r->magic != DISPEXT_HANDOVER_MAGIC ||
        r->version != DISPEXT_HANDOVER_VERSION || r->size != sizeof(*r) || r->crc != record_crc(r))
        return DISPEXT_HANDOVER_BAD_RECORD;
    if (memcmp(&r->slot, slot, sizeof(*slot)) != 0)
        return DISPEXT_HANDOVER_OTHER_SLOT;
    return content_valid(r) ? DISPEXT_HANDOVER_TAKE : DISPEXT_HANDOVER_BAD_RECORD;
}

/* ---- leaving ---- */

static void save_ring(struct dispext_handover_ring *out, const struct ntasi_afk_runtime_ring *ring)
{
    if (!ring->ready)
        return;
    out->offset = ring->allocation_offset;
    out->allocation_size = ring->allocation_size;
    out->size = ring->size;
    out->stride_blocks = ring->stride_blocks != 0u ? ring->stride_blocks : 1u;
    out->ready = 1u;
}

static bool save_afk(struct dispext_handover_afk *out, const struct asi_dcp_afk_transport *afk)
{
    if (afk->dart == NULL)
        return true; /* not used */
    if (afk->release_pending != 0u || afk->allocation_active != afk->mapping_owned)
        return false;
    out->present = 1u;
    out->endpoint = afk->afk.endpoint;
    out->state = (uint32_t)afk->afk.state;
    out->tag = afk->afk.tag;
    out->firmware_has_buffer = afk->firmware_has_buffer;
    if (afk->allocation_active != 0u) {
        out->buffer.iova = afk->iova;
        out->buffer.length = afk->mapped_length;
    }
    save_ring(&out->tx, &afk->afk.tx);
    save_ring(&out->rx, &afk->afk.rx);
    return true;
}

static bool save_session(struct dispext_handover_record *r,
                         const struct dispext_handover_session *session)
{
    struct ntasi_rtkit_runtime *rtkit = &session->rtkit->rtkit;
    uint32_t i, window;

    if (!rtkit->booted || rtkit->crashed || session->rtkit->application.allocation_active != 0u)
        return false;
    for (i = 0; i < DISPEXT_HANDOVER_DARTS; i++) {
        const struct ntasi_dart_handoff_runtime *dart = session->dart[i];

        if (dart->initialized == 0u || dart->faulted != 0u ||
            dart->window_count != NTASI_DART_HANDOFF_MAX_WINDOWS)
            return false;
        r->dart[i].iova_base = dart->iova_base;
        for (window = 0; window < NTASI_DART_HANDOFF_MAX_WINDOWS; window++)
            if (dart->tables[window].owned != 0u)
                r->dart[i].root[window] = dart->tables[window].root_entry;
    }
    r->rtkit.iop_power = (uint32_t)rtkit->iop_power;
    r->rtkit.ap_power = (uint32_t)rtkit->ap_power;
    r->rtkit.system_endpoints = rtkit->system_endpoints;
    r->rtkit.optional_endpoints_failed = rtkit->optional_endpoints_failed;
    r->rtkit.inherited_buffers = rtkit->inherited_buffers;
    r->rtkit.hello_version = rtkit->hello_version;
    memcpy(r->rtkit.started, rtkit->started_endpoints, sizeof(r->rtkit.started));
    memcpy(r->rtkit.advertised, rtkit->advertised_endpoints, sizeof(r->rtkit.advertised));
    for (i = 0; i < ASI_DCP_RTKIT_BUFFER_COUNT; i++) {
        const struct asi_dcp_rtkit_buffer *buffer = &session->rtkit->buffers[i];
        const struct ntasi_rtkit_shared_buffer *shared = shared_buffer(rtkit, i);

        if (buffer->release_pending != 0u || buffer->allocation_active != buffer->mapping_owned ||
            (buffer->allocation_active != 0u) != (shared->cpu_address != NULL))
            return false;
        r->rtkit.shared[i].device_address = shared->device_address;
        r->rtkit.shared[i].size = shared->size;
        r->rtkit.shared[i].mapped_length = buffer->mapped_length;
    }
    for (i = 0; i < DISPEXT_HANDOVER_AFKS; i++)
        if (!save_afk(&r->afk[i], session->afk[i]))
            return false;
    for (i = 0; i < DISPEXT_HANDOVER_DMAS; i++)
        if (session->dma[i].range.length != 0u)
            r->dma[i] = session->dma[i].range;
    r->services = session->services;
    return true;
}

bool dispext_handover_save(struct dispext_handover_record *record,
                           const struct dispext_handover_slot *slot,
                           const struct dispext_handover_session *session)
{
    memset(record, 0, sizeof(*record));
    record->magic = DISPEXT_HANDOVER_MAGIC;
    record->version = DISPEXT_HANDOVER_VERSION;
    record->size = (uint32_t)sizeof(*record);
    record->slot = *slot;
    if (save_session(record, session)) {
        record->crc = record_crc(record);
        /* The next driver's checks, while this one can still say no (E7). */
        if (dispext_handover_check(record, sizeof(*record), slot) == DISPEXT_HANDOVER_TAKE)
            return true;
    }
    memset(record, 0, sizeof(*record));
    return false;
}

/* ---- arriving ---- */

static uint64_t root_entry(const struct ntasi_dart_handoff_runtime *dart, uint32_t window)
{
    const struct ntasi_dart_handoff_table *table = &dart->tables[window];

    return dart->roots[table->root_number][table->root_index];
}

/* None of the windows is in use, whoever's table it would be */
static bool windows_empty(const struct dispext_handover_session *session)
{
    uint32_t i, window;

    for (i = 0; i < DISPEXT_HANDOVER_DARTS; i++) {
        if (session->dart[i]->initialized == 0u)
            return false;
        for (window = 0; window < session->dart[i]->window_count; window++)
            if (root_entry(session->dart[i], window) != 0u)
                return false;
    }
    return true;
}

enum dispext_handover_result dispext_handover_plan(const struct dispext_handover_record *record,
                                                   const struct dispext_handover_session *session,
                                                   bool started)
{
    uint32_t i, window;

    if (!started)
        return DISPEXT_HANDOVER_BOOT;
    for (i = 0; record != NULL && i < DISPEXT_HANDOVER_DARTS; i++)
        if (session->dart[i]->initialized == 0u ||
            session->dart[i]->window_count != NTASI_DART_HANDOFF_MAX_WINDOWS ||
            session->dart[i]->iova_base != record->dart[i].iova_base)
            return DISPEXT_HANDOVER_MOVED; /* these are not the record's windows */
    if (windows_empty(session))
        return DISPEXT_HANDOVER_BOOT;
    if (record == NULL)
        return DISPEXT_HANDOVER_NO_RECORD;
    for (i = 0; i < DISPEXT_HANDOVER_DMAS; i++)
        if (record->dma[i].length != 0u && record->dma[i].length != session->dma[i].expected)
            return DISPEXT_HANDOVER_BAD_RECORD;
    for (i = 0; i < DISPEXT_HANDOVER_DARTS; i++)
        for (window = 0; window < NTASI_DART_HANDOFF_MAX_WINDOWS; window++)
            if (record->dart[i].root[window] != 0u &&
                record->dart[i].root[window] != root_entry(session->dart[i], window))
                return DISPEXT_HANDOVER_MOVED;
    return DISPEXT_HANDOVER_TAKE;
}

static bool range_mapped(const struct dispext_handover_session *session, uint32_t dart,
                         const struct dispext_handover_range *range)
{
    uint64_t offset, physical;

    for (offset = 0; offset < range->length; offset += PAGE_BYTES)
        if (ntasi_dart_handoff_lookup(session->dart[dart], range->iova + offset, &physical) !=
            NTASI_DART_HANDOFF_OK)
            return false;
    return true;
}

/* Every page of every buffer is looked up before the first one is mapped (E6). */
static bool all_mapped(const struct dispext_handover_record *record,
                       const struct dispext_handover_session *session)
{
    uint32_t i;

    for (i = 0; i < ASI_DCP_RTKIT_BUFFER_COUNT; i++) {
        const struct dispext_handover_range range = { record->rtkit.shared[i].device_address,
                                                      record->rtkit.shared[i].mapped_length };

        if (!range_mapped(session, DISPEXT_HANDOVER_DCP, &range))
            return false;
    }
    for (i = 0; i < DISPEXT_HANDOVER_AFKS; i++)
        if (!range_mapped(session, DISPEXT_HANDOVER_DCP, &record->afk[i].buffer))
            return false;
    for (i = 0; i < DISPEXT_HANDOVER_DMAS; i++)
        if (!range_mapped(session, dma_dart(i), &record->dma[i]))
            return false;
    return true;
}

static bool map_range(const struct dispext_handover_ops *ops, uint32_t dart,
                      const struct dispext_handover_range *range,
                      struct dispext_handover_mapping *mapping)
{
    memset(mapping, 0, sizeof(*mapping));
    if (ops->map(ops->opaque, dart, range, dart == DISPEXT_HANDOVER_DISP, mapping) != 0) {
        memset(mapping, 0, sizeof(*mapping));
        return false;
    }
    return true;
}

static bool load_rtkit(const struct dispext_handover_record *record,
                       struct asi_dcp_rtkit_transport *transport,
                       const struct dispext_handover_ops *ops)
{
    struct ntasi_rtkit_runtime *rtkit = &transport->rtkit;
    uint32_t i;

    for (i = 0; i < ASI_DCP_RTKIT_BUFFER_COUNT; i++) {
        const struct dispext_handover_shared *from = &record->rtkit.shared[i];
        const struct dispext_handover_range range = { from->device_address, from->mapped_length };
        struct ntasi_rtkit_shared_buffer *shared = shared_buffer(rtkit, i);
        struct asi_dcp_rtkit_buffer *buffer = &transport->buffers[i];
        struct dispext_handover_mapping mapping;

        shared->device_address = from->device_address;
        shared->size = (size_t)from->size;
        if (range.length == 0u)
            continue; /* the firmware's own, or none: recorded only */
        if (!map_range(ops, DISPEXT_HANDOVER_DCP, &range, &mapping))
            return false;
        buffer->allocation.cpu_address = mapping.cpu_address;
        buffer->allocation.size = mapping.size;
        buffer->allocation.physical_pages = mapping.physical_pages;
        buffer->allocation.page_count = mapping.page_count;
        buffer->allocation.cookie = mapping.cookie;
        buffer->iova = range.iova;
        buffer->mapped_length = range.length;
        buffer->endpoint = shared_endpoints[i];
        buffer->allocation_active = 1u;
        buffer->mapping_owned = 1u;
        buffer->firmware_has_buffer = 1u;
        shared->cpu_address = mapping.cpu_address;
    }
    rtkit->iop_power = (enum ntasi_rtkit_power_state)record->rtkit.iop_power;
    rtkit->ap_power = (enum ntasi_rtkit_power_state)record->rtkit.ap_power;
    rtkit->system_endpoints = record->rtkit.system_endpoints;
    rtkit->optional_endpoints_failed = record->rtkit.optional_endpoints_failed;
    rtkit->inherited_buffers = record->rtkit.inherited_buffers;
    rtkit->hello_version = record->rtkit.hello_version;
    memcpy(rtkit->started_endpoints, record->rtkit.started, sizeof(rtkit->started_endpoints));
    memcpy(rtkit->advertised_endpoints, record->rtkit.advertised,
           sizeof(rtkit->advertised_endpoints));
    rtkit->ap_power_acked = true;
    rtkit->boot_step = NTASI_RTKIT_BOOT_STEP_DONE;
    rtkit->booted = true;
    return true;
}

static bool load_ring(struct ntasi_afk_runtime_ring *ring, const struct dispext_handover_ring *from,
                      uint8_t *buffer)
{
    uint32_t size;

    if (from->ready == 0u)
        return true;
    ring->allocation_offset = from->offset;
    ring->allocation_size = from->allocation_size;
    ring->header = buffer + from->offset;
    ring->data = ring->header + 3u * (size_t)from->stride_blocks * NTASI_AFK_BLOCK_SIZE;
    ring->size = from->size;
    ring->stride_blocks = (uint8_t)from->stride_blocks;
    ring->ready = true;
    memcpy(&size, ring->header + NTASI_AFK_RB_HDR_BUFSZ_OFF, sizeof(size));
    return size == from->size;
}

static bool load_afk(const struct dispext_handover_afk *from, struct asi_dcp_afk_transport *afk,
                     const struct dispext_handover_session *session,
                     const struct dispext_handover_ops *ops)
{
    struct dispext_handover_mapping mapping;

    if (from->present == 0u)
        return true;
    if (asi_dcp_afk_transport_init(afk, session->dart[DISPEXT_HANDOVER_DCP],
                                   (uint8_t)from->endpoint, session->afk_ops,
                                   session->afk_opaque) != ASI_DCP_AFK_TRANSPORT_OK)
        return false;
    afk->afk.state = (enum ntasi_afk_runtime_state)from->state;
    afk->afk.tag = (uint16_t)from->tag;
    afk->firmware_has_buffer = (uint8_t)from->firmware_has_buffer;
    if (from->buffer.length == 0u)
        return true;
    if (!map_range(ops, DISPEXT_HANDOVER_DCP, &from->buffer, &mapping))
        return false;
    afk->allocation.cpu_address = mapping.cpu_address;
    afk->allocation.size = mapping.size;
    afk->allocation.physical_pages = mapping.physical_pages;
    afk->allocation.page_count = mapping.page_count;
    afk->allocation.cookie = mapping.cookie;
    afk->allocation_active = 1u;
    afk->mapping_owned = 1u;
    afk->iova = from->buffer.iova;
    afk->mapped_length = from->buffer.length;
    afk->afk.buffer.cpu_address = mapping.cpu_address;
    afk->afk.buffer.device_address = from->buffer.iova;
    afk->afk.buffer.size = (size_t)from->buffer.length;
    return load_ring(&afk->afk.tx, &from->tx, mapping.cpu_address) &&
           load_ring(&afk->afk.rx, &from->rx, mapping.cpu_address);
}

/* Undo of a load that failed (E16) */
static void unload(struct dispext_handover_session *session, const struct dispext_handover_ops *ops)
{
    uint32_t i;

    for (i = 0; i < ASI_DCP_RTKIT_BUFFER_COUNT; i++) {
        const struct asi_dcp_rtkit_page_allocation *a = &session->rtkit->buffers[i].allocation;
        struct dispext_handover_mapping mapping = { a->cpu_address, a->size, a->physical_pages,
                                                    a->page_count, a->cookie };

        if (session->rtkit->buffers[i].allocation_active != 0u)
            ops->unmap(ops->opaque, &mapping);
    }
    memset(session->rtkit, 0, sizeof(*session->rtkit));
    for (i = 0; i < DISPEXT_HANDOVER_AFKS; i++) {
        const struct asi_dcp_afk_page_allocation *a = &session->afk[i]->allocation;
        struct dispext_handover_mapping mapping = { a->cpu_address, a->size, a->physical_pages,
                                                    a->page_count, a->cookie };

        if (session->afk[i]->allocation_active != 0u)
            ops->unmap(ops->opaque, &mapping);
        memset(session->afk[i], 0, sizeof(*session->afk[i]));
    }
    for (i = 0; i < DISPEXT_HANDOVER_DMAS; i++) {
        if (session->dma[i].mapping.cpu_address != NULL)
            ops->unmap(ops->opaque, &session->dma[i].mapping);
        memset(&session->dma[i].range, 0, sizeof(session->dma[i].range));
        memset(&session->dma[i].mapping, 0, sizeof(session->dma[i].mapping));
    }
}

static bool load_session(const struct dispext_handover_record *record,
                         struct dispext_handover_session *session,
                         const struct dispext_handover_ops *ops)
{
    uint32_t i, window;

    for (i = 0; i < DISPEXT_HANDOVER_DARTS; i++)
        for (window = 0; window < NTASI_DART_HANDOFF_MAX_WINDOWS; window++)
            if (record->dart[i].root[window] != 0u &&
                ops->adopt_table(ops->opaque, i, window) != 0)
                return false;
    if (!all_mapped(record, session) || !load_rtkit(record, session->rtkit, ops))
        return false;
    for (i = 0; i < DISPEXT_HANDOVER_AFKS; i++)
        if (!load_afk(&record->afk[i], session->afk[i], session, ops))
            return false;
    for (i = 0; i < DISPEXT_HANDOVER_DMAS; i++) {
        if (record->dma[i].length == 0u)
            continue;
        if (!map_range(ops, dma_dart(i), &record->dma[i], &session->dma[i].mapping))
            return false;
        session->dma[i].range = record->dma[i];
    }
    session->services = record->services;
    return true;
}

bool dispext_handover_load(const struct dispext_handover_record *record,
                           struct dispext_handover_session *session,
                           const struct dispext_handover_ops *ops)
{
    if (load_session(record, session, ops))
        return true;
    unload(session, ops);
    return false;
}
