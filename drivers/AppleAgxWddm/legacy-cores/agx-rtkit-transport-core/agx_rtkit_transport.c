/* SPDX-License-Identifier: MIT */
#include "agx_rtkit_transport.h"

#include <stdbool.h>
#include <string.h>

static const uint8_t buffer_endpoints[NTASI_AGX_RTKIT_BUFFER_COUNT] = {
    NTASI_RTKIT_EP_CRASHLOG,
    NTASI_RTKIT_EP_SYSLOG,
    NTASI_RTKIT_EP_IOREPORT,
    NTASI_RTKIT_EP_OSLOG,
};

void ntasi_agx_rtkit_dva_allocator_init(
    struct ntasi_agx_rtkit_dva_allocator *allocator)
{
    if (allocator != NULL)
        memset(allocator, 0, sizeof(*allocator));
}

static bool ranges_overlap(uint64_t a_start, uint64_t a_end,
                           uint64_t b_start, uint64_t b_end)
{
    return a_start < b_end && b_start < a_end;
}

static bool mapping_is_valid(
    const struct ntasi_agx_rtkit_dva_mapping *mapping)
{
    if (mapping->active == 0)
        return true;
    if (mapping->address < NTASI_AGX_RTKIT_DVA_BASE ||
        mapping->address >= NTASI_AGX_RTKIT_DVA_LIMIT ||
        mapping->size == 0 ||
        (mapping->address & (NTASI_AGX_RTKIT_UAT_PAGE_SIZE - 1u)) != 0 ||
        (mapping->size & (NTASI_AGX_RTKIT_UAT_PAGE_SIZE - 1u)) != 0 ||
        (uint64_t)mapping->size > NTASI_AGX_RTKIT_DVA_LIMIT -
                                     mapping->address)
        return false;
    return true;
}

int ntasi_agx_rtkit_dva_reserve(
    struct ntasi_agx_rtkit_dva_allocator *allocator, size_t size,
    uint64_t *device_address)
{
    size_t free_slot = NTASI_AGX_RTKIT_BUFFER_COUNT;
    uint64_t candidate = NTASI_AGX_RTKIT_DVA_BASE;

    if (allocator == NULL || device_address == NULL || size == 0 ||
        (size & (NTASI_AGX_RTKIT_UAT_PAGE_SIZE - 1u)) != 0 ||
        (uint64_t)size > NTASI_AGX_RTKIT_DVA_LIMIT -
                             NTASI_AGX_RTKIT_DVA_BASE)
        return NTASI_AGX_RTKIT_TRANSPORT_ERR_ARGUMENT;
    for (size_t i = 0; i < NTASI_AGX_RTKIT_BUFFER_COUNT; i++) {
        if (!mapping_is_valid(&allocator->mappings[i]))
            return NTASI_AGX_RTKIT_TRANSPORT_ERR_STATE;
        if (allocator->mappings[i].active == 0 &&
            free_slot == NTASI_AGX_RTKIT_BUFFER_COUNT)
            free_slot = i;
    }
    if (free_slot == NTASI_AGX_RTKIT_BUFFER_COUNT)
        return NTASI_AGX_RTKIT_TRANSPORT_ERR_NO_SPACE;

    for (;;) {
        bool collided = false;
        uint64_t end;

        if ((uint64_t)size > NTASI_AGX_RTKIT_DVA_LIMIT - candidate)
            return NTASI_AGX_RTKIT_TRANSPORT_ERR_NO_SPACE;
        end = candidate + (uint64_t)size;
        for (size_t i = 0; i < NTASI_AGX_RTKIT_BUFFER_COUNT; i++) {
            const struct ntasi_agx_rtkit_dva_mapping *mapping =
                &allocator->mappings[i];
            uint64_t mapping_end;

            if (mapping->active == 0)
                continue;
            mapping_end = mapping->address + (uint64_t)mapping->size;
            if (ranges_overlap(candidate, end, mapping->address,
                               mapping_end)) {
                candidate = mapping_end;
                collided = true;
                break;
            }
        }
        if (!collided)
            break;
    }

    allocator->mappings[free_slot].address = candidate;
    allocator->mappings[free_slot].size = size;
    allocator->mappings[free_slot].active = 1;
    *device_address = candidate;
    return NTASI_AGX_RTKIT_TRANSPORT_OK;
}

int ntasi_agx_rtkit_dva_release(
    struct ntasi_agx_rtkit_dva_allocator *allocator, uint64_t device_address,
    size_t size)
{
    if (allocator == NULL || size == 0 ||
        (device_address & (NTASI_AGX_RTKIT_UAT_PAGE_SIZE - 1u)) != 0 ||
        (size & (NTASI_AGX_RTKIT_UAT_PAGE_SIZE - 1u)) != 0)
        return NTASI_AGX_RTKIT_TRANSPORT_ERR_ARGUMENT;
    for (size_t i = 0; i < NTASI_AGX_RTKIT_BUFFER_COUNT; i++) {
        struct ntasi_agx_rtkit_dva_mapping *mapping =
            &allocator->mappings[i];

        if (mapping->active != 0 && mapping->address == device_address &&
            mapping->size == size) {
            memset(mapping, 0, sizeof(*mapping));
            return NTASI_AGX_RTKIT_TRANSPORT_OK;
        }
    }
    return NTASI_AGX_RTKIT_TRANSPORT_ERR_NOT_FOUND;
}

static struct ntasi_agx_rtkit_buffer *buffer_for_endpoint(
    struct ntasi_agx_rtkit_transport *transport, uint8_t endpoint)
{
    size_t index;

    for (index = 0; index < NTASI_AGX_RTKIT_BUFFER_COUNT; index++) {
        if (buffer_endpoints[index] == endpoint)
            return &transport->buffers[index];
    }
    return NULL;
}

static int release_buffer(struct ntasi_agx_rtkit_transport *transport,
                          struct ntasi_agx_rtkit_buffer *buffer)
{
    if (buffer->allocation_active == 0)
        return NTASI_AGX_RTKIT_TRANSPORT_OK;
    if (buffer->firmware_has_buffer != 0)
        return NTASI_AGX_RTKIT_TRANSPORT_ERR_STATE;
    if (buffer->mapping_owned != 0) {
        if (transport->ops.unmap_pages(
                transport->opaque, buffer->endpoint,
                buffer->device_address, buffer->mapped_length) != 0) {
            buffer->release_pending = 1;
            return NTASI_AGX_RTKIT_TRANSPORT_ERR_RELEASE;
        }
        buffer->mapping_owned = 0;
    }
    transport->ops.release_pages(transport->opaque, buffer->endpoint,
                                 &buffer->allocation);
    memset(buffer, 0, sizeof(*buffer));
    return NTASI_AGX_RTKIT_TRANSPORT_OK;
}

static bool valid_physical_pages(
    const struct ntasi_agx_rtkit_page_allocation *allocation,
    size_t expected_pages)
{
    size_t index;

    if (allocation->cpu_address == NULL ||
        allocation->physical_pages == NULL ||
        allocation->page_count != expected_pages)
        return false;
    for (index = 0; index < expected_pages; index++) {
        uint64_t address = allocation->physical_pages[index];

        if ((address & (NTASI_AGX_RTKIT_UAT_PAGE_SIZE - 1u)) != 0 ||
            (address >> 48) != 0)
            return false;
    }
    return true;
}

static int allocate_shared(void *opaque, uint8_t endpoint, size_t size,
                           struct ntasi_rtkit_shared_buffer *shared)
{
    struct ntasi_agx_rtkit_transport *transport = opaque;
    struct ntasi_agx_rtkit_buffer *buffer;
    size_t aligned_size;
    size_t expected_pages;

    buffer = buffer_for_endpoint(transport, endpoint);
    if (buffer == NULL || shared == NULL || size == 0 ||
        size > SIZE_MAX - (NTASI_AGX_RTKIT_UAT_PAGE_SIZE - 1u) ||
        buffer->allocation_active != 0)
        return -1;
    aligned_size = (size + (NTASI_AGX_RTKIT_UAT_PAGE_SIZE - 1u)) &
                   ~((size_t)NTASI_AGX_RTKIT_UAT_PAGE_SIZE - 1u);
    if ((uint64_t)aligned_size > NTASI_AGX_RTKIT_DVA_LIMIT -
                                     NTASI_AGX_RTKIT_DVA_BASE)
        return -1;
    expected_pages = aligned_size / NTASI_AGX_RTKIT_UAT_PAGE_SIZE;

    memset(buffer, 0, sizeof(*buffer));
    buffer->endpoint = endpoint;
    if (transport->ops.allocate_pages(
            transport->opaque, endpoint, aligned_size,
            NTASI_AGX_RTKIT_UAT_PAGE_SIZE, &buffer->allocation) != 0)
        return -1;
    buffer->allocation_active = 1;
    if (buffer->allocation.size < aligned_size ||
        !valid_physical_pages(&buffer->allocation, expected_pages)) {
        (void)release_buffer(transport, buffer);
        return -1;
    }

    if (transport->ops.map_pages(
            transport->opaque, endpoint,
            buffer->allocation.physical_pages,
            buffer->allocation.page_count, aligned_size,
            &buffer->device_address) != 0) {
        (void)release_buffer(transport, buffer);
        return -1;
    }
    buffer->mapping_owned = 1;
    buffer->mapped_length = aligned_size;
    if (buffer->device_address < NTASI_AGX_RTKIT_DVA_BASE ||
        (buffer->device_address &
         (NTASI_AGX_RTKIT_UAT_PAGE_SIZE - 1u)) != 0 ||
        buffer->device_address >= NTASI_AGX_RTKIT_DVA_LIMIT ||
        aligned_size > NTASI_AGX_RTKIT_DVA_LIMIT -
                           buffer->device_address) {
        (void)release_buffer(transport, buffer);
        return -1;
    }

    /* Allocation and UAT publication happen before the RTKit reply. Treat
     * firmware as a possible owner even if the subsequent mailbox send
     * fails, because the peer may have observed it. */
    buffer->firmware_has_buffer = 1;
    shared->cpu_address = buffer->allocation.cpu_address;
    shared->device_address = buffer->device_address;
    shared->size = aligned_size;
    return 0;
}

static void release_shared(void *opaque, uint8_t endpoint,
                           struct ntasi_rtkit_shared_buffer *shared)
{
    struct ntasi_agx_rtkit_transport *transport = opaque;
    struct ntasi_agx_rtkit_buffer *buffer =
        buffer_for_endpoint(transport, endpoint);

    (void)shared;
    if (buffer != NULL)
        (void)release_buffer(transport, buffer);
}

static void crashed(void *opaque,
                    const struct ntasi_rtkit_shared_buffer *crashlog)
{
    struct ntasi_agx_rtkit_transport *transport = opaque;

    if (transport->ops.crashed != NULL)
        transport->ops.crashed(transport->opaque, crashlog);
}

static const struct ntasi_rtkit_runtime_ops runtime_ops = {
    .allocate_shared = allocate_shared,
    .release_shared = release_shared,
    .crashed = crashed,
};

int ntasi_agx_rtkit_transport_init(
    struct ntasi_agx_rtkit_transport *transport,
    struct ntasi_asc_transport *asc,
    const struct ntasi_agx_rtkit_transport_ops *ops, void *opaque,
    uint32_t poll_limit)
{
    if (transport == NULL || asc == NULL || ops == NULL ||
        ops->allocate_pages == NULL || ops->release_pages == NULL ||
        ops->map_pages == NULL || ops->unmap_pages == NULL ||
        poll_limit == 0)
        return NTASI_AGX_RTKIT_TRANSPORT_ERR_ARGUMENT;
    memset(transport, 0, sizeof(*transport));
    transport->ops = *ops;
    transport->opaque = opaque;
    if (ntasi_rtkit_runtime_init(&transport->rtkit, asc, &runtime_ops,
                                 transport, poll_limit) !=
        NTASI_RTKIT_RUNTIME_OK) {
        memset(transport, 0, sizeof(*transport));
        return NTASI_AGX_RTKIT_TRANSPORT_ERR_ARGUMENT;
    }
    return NTASI_AGX_RTKIT_TRANSPORT_OK;
}

int ntasi_agx_rtkit_transport_boot(
    struct ntasi_agx_rtkit_transport *transport)
{
    if (transport == NULL)
        return NTASI_AGX_RTKIT_TRANSPORT_ERR_ARGUMENT;
    return ntasi_rtkit_runtime_boot(&transport->rtkit);
}

int ntasi_agx_rtkit_transport_start_endpoint(
    struct ntasi_agx_rtkit_transport *transport, uint8_t endpoint)
{
    if (transport == NULL)
        return NTASI_AGX_RTKIT_TRANSPORT_ERR_ARGUMENT;
    return ntasi_rtkit_runtime_start_endpoint(&transport->rtkit, endpoint);
}

int ntasi_agx_rtkit_transport_send(
    struct ntasi_agx_rtkit_transport *transport, uint8_t endpoint,
    uint64_t payload)
{
    if (transport == NULL)
        return NTASI_AGX_RTKIT_TRANSPORT_ERR_ARGUMENT;
    return ntasi_rtkit_runtime_send_application(
        &transport->rtkit, endpoint, payload);
}

int ntasi_agx_rtkit_transport_service(
    struct ntasi_agx_rtkit_transport *transport,
    struct ntasi_asc_message *application_message)
{
    if (transport == NULL)
        return NTASI_AGX_RTKIT_TRANSPORT_ERR_ARGUMENT;
    return ntasi_rtkit_runtime_service(&transport->rtkit,
                                       application_message);
}

int ntasi_agx_rtkit_transport_mark_firmware_quiesced(
    struct ntasi_agx_rtkit_transport *transport)
{
    size_t index;

    if (transport == NULL)
        return NTASI_AGX_RTKIT_TRANSPORT_ERR_ARGUMENT;
    for (index = 0; index < NTASI_AGX_RTKIT_BUFFER_COUNT; index++)
        transport->buffers[index].firmware_has_buffer = 0;
    return NTASI_AGX_RTKIT_TRANSPORT_OK;
}

int ntasi_agx_rtkit_transport_release(
    struct ntasi_agx_rtkit_transport *transport)
{
    size_t index;

    if (transport == NULL)
        return NTASI_AGX_RTKIT_TRANSPORT_ERR_ARGUMENT;
    for (index = 0; index < NTASI_AGX_RTKIT_BUFFER_COUNT; index++) {
        if (transport->buffers[index].firmware_has_buffer != 0)
            return NTASI_AGX_RTKIT_TRANSPORT_ERR_STATE;
    }
    ntasi_rtkit_runtime_release_buffers(&transport->rtkit);
    for (index = 0; index < NTASI_AGX_RTKIT_BUFFER_COUNT; index++) {
        if (transport->buffers[index].allocation_active != 0)
            return NTASI_AGX_RTKIT_TRANSPORT_ERR_RELEASE;
    }
    return NTASI_AGX_RTKIT_TRANSPORT_OK;
}

static int stop_transport(struct ntasi_agx_rtkit_transport *transport,
                          bool sleep)
{
    int status;

    if (transport == NULL)
        return NTASI_AGX_RTKIT_TRANSPORT_ERR_ARGUMENT;
    status = sleep ? ntasi_rtkit_runtime_sleep(&transport->rtkit)
                   : ntasi_rtkit_runtime_quiesce(&transport->rtkit);
    if (status != NTASI_RTKIT_RUNTIME_OK)
        return status;
    (void)ntasi_agx_rtkit_transport_mark_firmware_quiesced(transport);
    return ntasi_agx_rtkit_transport_release(transport);
}

int ntasi_agx_rtkit_transport_quiesce(
    struct ntasi_agx_rtkit_transport *transport)
{
    return stop_transport(transport, false);
}

int ntasi_agx_rtkit_transport_sleep(
    struct ntasi_agx_rtkit_transport *transport)
{
    return stop_transport(transport, true);
}

int ntasi_agx_rtkit_transport_retry_release(
    struct ntasi_agx_rtkit_transport *transport)
{
    size_t index;
    int result = NTASI_AGX_RTKIT_TRANSPORT_OK;

    if (transport == NULL)
        return NTASI_AGX_RTKIT_TRANSPORT_ERR_ARGUMENT;
    for (index = 0; index < NTASI_AGX_RTKIT_BUFFER_COUNT; index++) {
        struct ntasi_agx_rtkit_buffer *buffer = &transport->buffers[index];
        int status;

        if (buffer->release_pending == 0)
            continue;
        status = release_buffer(transport, buffer);
        if (status != NTASI_AGX_RTKIT_TRANSPORT_OK)
            result = status;
    }
    return result;
}
