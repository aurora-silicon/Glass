/* SPDX-License-Identifier: MIT */
#include "AppleDcpAfkTransportCore.h"

#include <string.h>

static int release_allocation(struct asi_dcp_afk_transport *transport)
{
    int status;

    if (transport->allocation_active == 0) {
        return ASI_DCP_AFK_TRANSPORT_OK;
    }
    if (transport->mapping_owned != 0) {
        status = ntasi_dart_handoff_unmap(transport->dart, transport->iova,
                                          transport->mapped_length);
        if (status != NTASI_DART_HANDOFF_OK) {
            transport->release_pending = 1;
            return ASI_DCP_AFK_TRANSPORT_ERR_RELEASE;
        }
        transport->mapping_owned = 0;
    }
    transport->ops.release_pages(transport->opaque, &transport->allocation);
    memset(&transport->allocation, 0, sizeof(transport->allocation));
    transport->iova = 0;
    transport->mapped_length = 0;
    transport->allocation_active = 0;
    transport->release_pending = 0;
    return ASI_DCP_AFK_TRANSPORT_OK;
}

static int afk_allocate(void *opaque, size_t size,
                        struct ntasi_afk_runtime_buffer *buffer)
{
    struct asi_dcp_afk_transport *transport = opaque;
    size_t aligned_size;
    size_t expected_pages;
    int status;

    if (size == 0 || size > SIZE_MAX - (NTASI_DART_PAGE_SIZE - 1u) ||
        transport->allocation_active != 0) {
        return -1;
    }
    aligned_size = (size + (NTASI_DART_PAGE_SIZE - 1u)) &
                   ~((size_t)NTASI_DART_PAGE_SIZE - 1u);
    expected_pages = aligned_size / NTASI_DART_PAGE_SIZE;
    memset(&transport->allocation, 0, sizeof(transport->allocation));
    status = transport->ops.allocate_pages(
        transport->opaque, aligned_size, NTASI_DART_PAGE_SIZE,
        &transport->allocation);
    if (status != 0) {
        memset(&transport->allocation, 0, sizeof(transport->allocation));
        return -1;
    }
    transport->allocation_active = 1;
    buffer->cpu_address = transport->allocation.cpu_address;
    buffer->size = aligned_size;
    if (transport->allocation.cpu_address == NULL ||
        transport->allocation.physical_pages == NULL ||
        transport->allocation.size < aligned_size ||
        transport->allocation.page_count != expected_pages) {
        (void)release_allocation(transport);
        return -1;
    }
    status = ntasi_dart_handoff_map_pages(
        transport->dart, transport->allocation.physical_pages,
        transport->allocation.page_count, &transport->iova);
    if (status != NTASI_DART_HANDOFF_OK) {
        if (status == NTASI_DART_HANDOFF_ERR_INVALIDATE) {
            transport->mapping_owned = 1;
            transport->mapped_length = aligned_size;
            buffer->device_address = transport->iova;
            transport->release_pending = 1;
        } else {
            (void)release_allocation(transport);
        }
        return -1;
    }
    transport->mapping_owned = 1;
    transport->mapped_length = aligned_size;
    buffer->device_address = transport->iova;
    return 0;
}

static void afk_release(void *opaque,
                        struct ntasi_afk_runtime_buffer *buffer)
{
    struct asi_dcp_afk_transport *transport = opaque;

    (void)buffer;
    (void)release_allocation(transport);
}

static int afk_send(void *opaque, uint8_t endpoint, uint64_t payload)
{
    struct asi_dcp_afk_transport *transport = opaque;
    return transport->ops.send(transport->opaque, endpoint, payload);
}

static void afk_read_barrier(void *opaque)
{
    struct asi_dcp_afk_transport *transport = opaque;
    if (transport->ops.read_barrier != NULL) {
        transport->ops.read_barrier(transport->opaque);
    }
}

static void afk_write_barrier(void *opaque)
{
    struct asi_dcp_afk_transport *transport = opaque;
    if (transport->ops.write_barrier != NULL) {
        transport->ops.write_barrier(transport->opaque);
    }
}

static const struct ntasi_afk_runtime_ops afk_ops = {
    afk_allocate,
    afk_release,
    afk_send,
    afk_read_barrier,
    afk_write_barrier,
};

int asi_dcp_afk_transport_init(
    struct asi_dcp_afk_transport *transport,
    struct ntasi_dart_handoff_runtime *dart, uint8_t endpoint,
    const struct asi_dcp_afk_transport_ops *ops, void *opaque)
{
    if (transport == NULL || dart == NULL || ops == NULL ||
        dart->initialized == 0 || dart->faulted != 0 ||
        ops->allocate_pages == NULL ||
        ops->release_pages == NULL || ops->send == NULL) {
        return ASI_DCP_AFK_TRANSPORT_ERR_ARGUMENT;
    }
    memset(transport, 0, sizeof(*transport));
    transport->dart = dart;
    transport->ops = *ops;
    transport->opaque = opaque;
    if (ntasi_afk_runtime_init(&transport->afk, endpoint, &afk_ops,
                               transport) != NTASI_AFK_RUNTIME_OK) {
        memset(transport, 0, sizeof(*transport));
        return ASI_DCP_AFK_TRANSPORT_ERR_ARGUMENT;
    }
    return ASI_DCP_AFK_TRANSPORT_OK;
}

int asi_dcp_afk_transport_rebind(
    struct asi_dcp_afk_transport *transport,
    const struct asi_dcp_afk_transport_ops *ops, void *opaque)
{
    if (transport == NULL || transport->dart == NULL ||
        (ops != NULL && (ops->allocate_pages == NULL ||
                         ops->release_pages == NULL || ops->send == NULL))) {
        return ASI_DCP_AFK_TRANSPORT_ERR_ARGUMENT;
    }
    if (ops == NULL) {
        memset(&transport->ops, 0, sizeof(transport->ops));
        memset(&transport->afk.ops, 0, sizeof(transport->afk.ops));
        transport->opaque = NULL;
        return ASI_DCP_AFK_TRANSPORT_OK;
    }
    transport->ops = *ops;
    transport->opaque = opaque;
    transport->afk.ops = afk_ops;
    return ASI_DCP_AFK_TRANSPORT_OK;
}

int asi_dcp_afk_transport_start(
    struct asi_dcp_afk_transport *transport)
{
    if (transport == NULL || transport->release_pending != 0 ||
        transport->allocation_active != 0) {
        return ASI_DCP_AFK_TRANSPORT_ERR_STATE;
    }
    return ntasi_afk_runtime_start(&transport->afk);
}

int asi_dcp_afk_transport_handle(
    struct asi_dcp_afk_transport *transport, uint64_t payload)
{
    uint8_t type;
    int status;

    if (transport == NULL) {
        return ASI_DCP_AFK_TRANSPORT_ERR_ARGUMENT;
    }
    type = ntasi_afk_rbep_type(payload);
    status = ntasi_afk_runtime_handle(&transport->afk, payload);
    if (status == NTASI_AFK_RUNTIME_OK &&
        type == NTASI_AFK_RBEP_GETBUF &&
        transport->afk.state == NTASI_AFK_STATE_BUFFER_READY) {
        transport->firmware_has_buffer = 1;
    } else if (status == NTASI_AFK_RUNTIME_OK &&
               type == NTASI_AFK_RBEP_SHUTDOWN_ACK &&
               transport->afk.state == NTASI_AFK_STATE_STOPPED) {
        transport->firmware_has_buffer = 0;
    }
    return status;
}

int asi_dcp_afk_transport_tx(
    struct asi_dcp_afk_transport *transport, uint32_t channel,
    uint32_t type, const void *payload, uint32_t payload_size)
{
    if (transport == NULL) {
        return ASI_DCP_AFK_TRANSPORT_ERR_ARGUMENT;
    }
    return ntasi_afk_runtime_tx(&transport->afk, channel, type, payload,
                                payload_size);
}

int asi_dcp_afk_transport_rx_peek(
    struct asi_dcp_afk_transport *transport,
    struct ntasi_afk_runtime_entry *entry)
{
    if (transport == NULL) {
        return ASI_DCP_AFK_TRANSPORT_ERR_ARGUMENT;
    }
    return ntasi_afk_runtime_rx_peek(&transport->afk, entry);
}

int asi_dcp_afk_transport_rx_ack(
    struct asi_dcp_afk_transport *transport)
{
    if (transport == NULL) {
        return ASI_DCP_AFK_TRANSPORT_ERR_ARGUMENT;
    }
    return ntasi_afk_runtime_rx_ack(&transport->afk);
}

int asi_dcp_afk_transport_shutdown(
    struct asi_dcp_afk_transport *transport)
{
    if (transport == NULL) {
        return ASI_DCP_AFK_TRANSPORT_ERR_ARGUMENT;
    }
    return ntasi_afk_runtime_shutdown(&transport->afk);
}

int asi_dcp_afk_transport_mark_firmware_quiesced(
    struct asi_dcp_afk_transport *transport)
{
    if (transport == NULL) {
        return ASI_DCP_AFK_TRANSPORT_ERR_ARGUMENT;
    }
    transport->firmware_has_buffer = 0;
    return ASI_DCP_AFK_TRANSPORT_OK;
}

int asi_dcp_afk_transport_release(
    struct asi_dcp_afk_transport *transport)
{
    int status;

    if (transport == NULL) {
        return ASI_DCP_AFK_TRANSPORT_ERR_ARGUMENT;
    }
    /* ntasi_afk_runtime_release clears its descriptor after the void release
     * callback. A failed invalidate therefore has to resume from the
     * transport-owned retry record before the runtime can be released again. */
    if (transport->release_pending != 0) {
        status = asi_dcp_afk_transport_retry_release(transport);
        if (status != ASI_DCP_AFK_TRANSPORT_OK)
            return status;
    }
    if (transport->allocation_active != 0 &&
        transport->firmware_has_buffer != 0) {
        return ASI_DCP_AFK_TRANSPORT_ERR_STATE;
    }
    ntasi_afk_runtime_release(&transport->afk);
    return transport->allocation_active == 0
               ? ASI_DCP_AFK_TRANSPORT_OK
               : ASI_DCP_AFK_TRANSPORT_ERR_RELEASE;
}

int asi_dcp_afk_transport_retry_release(
    struct asi_dcp_afk_transport *transport)
{
    if (transport == NULL || transport->release_pending == 0 ||
        transport->allocation_active == 0) {
        return ASI_DCP_AFK_TRANSPORT_ERR_STATE;
    }
    return release_allocation(transport);
}
