/* SPDX-License-Identifier: MIT */
#include "AppleDcpRtkitTransportCore.h"

#include <string.h>

static const uint8_t buffer_endpoints[ASI_DCP_RTKIT_BUFFER_COUNT] = {
    NTASI_RTKIT_EP_CRASHLOG,
    NTASI_RTKIT_EP_SYSLOG,
    NTASI_RTKIT_EP_IOREPORT,
    NTASI_RTKIT_EP_OSLOG,
};

static struct asi_dcp_rtkit_buffer *buffer_for_endpoint(
    struct asi_dcp_rtkit_transport *transport, uint8_t endpoint)
{
    size_t index;

    for (index = 0; index < ASI_DCP_RTKIT_BUFFER_COUNT; index++) {
        if (buffer_endpoints[index] == endpoint) {
            return &transport->buffers[index];
        }
    }
    return NULL;
}

static int release_buffer(struct asi_dcp_rtkit_transport *transport,
                          struct asi_dcp_rtkit_buffer *buffer)
{
    int status;

    if (buffer->allocation_active == 0) {
        return ASI_DCP_RTKIT_TRANSPORT_OK;
    }
    if (buffer->firmware_has_buffer != 0) {
        return ASI_DCP_RTKIT_TRANSPORT_ERR_STATE;
    }
    if (buffer->mapping_owned != 0) {
        status = ntasi_dart_handoff_unmap(
            transport->dart, buffer->iova, buffer->mapped_length);
        if (status != NTASI_DART_HANDOFF_OK) {
            buffer->release_pending = 1;
            return ASI_DCP_RTKIT_TRANSPORT_ERR_RELEASE;
        }
        buffer->mapping_owned = 0;
    }
    transport->ops.release_pages(transport->opaque, buffer->endpoint,
                                 &buffer->allocation);
    memset(buffer, 0, sizeof(*buffer));
    return ASI_DCP_RTKIT_TRANSPORT_OK;
}

static int allocate_buffer(struct asi_dcp_rtkit_transport *transport,
                           struct asi_dcp_rtkit_buffer *buffer,
                           uint8_t endpoint, size_t size,
                           struct ntasi_rtkit_shared_buffer *shared,
                           bool firmware_owned)
{
    size_t aligned_size;
    size_t expected_pages;
    int status;

    if (buffer == NULL || shared == NULL || size == 0 ||
        size > SIZE_MAX - (NTASI_DART_PAGE_SIZE - 1u) ||
        buffer->allocation_active != 0) {
        return -1;
    }
    aligned_size = (size + (NTASI_DART_PAGE_SIZE - 1u)) &
                   ~((size_t)NTASI_DART_PAGE_SIZE - 1u);
    expected_pages = aligned_size / NTASI_DART_PAGE_SIZE;
    memset(buffer, 0, sizeof(*buffer));
    buffer->endpoint = endpoint;
    status = transport->ops.allocate_pages(
        transport->opaque, endpoint, aligned_size, NTASI_DART_PAGE_SIZE,
        &buffer->allocation);
    if (status != 0) {
        memset(buffer, 0, sizeof(*buffer));
        return -1;
    }
    buffer->allocation_active = 1;
    if (buffer->allocation.cpu_address == NULL ||
        buffer->allocation.physical_pages == NULL ||
        buffer->allocation.size < aligned_size ||
        buffer->allocation.page_count != expected_pages) {
        (void)release_buffer(transport, buffer);
        return -1;
    }
    status = ntasi_dart_handoff_map_pages(
        transport->dart, buffer->allocation.physical_pages,
        buffer->allocation.page_count, &buffer->iova);
    if (status != NTASI_DART_HANDOFF_OK) {
        if (status == NTASI_DART_HANDOFF_ERR_INVALIDATE) {
            buffer->mapping_owned = 1;
            buffer->mapped_length = aligned_size;
            buffer->release_pending = 1;
        } else {
            (void)release_buffer(transport, buffer);
        }
        return -1;
    }
    buffer->mapping_owned = 1;
    buffer->mapped_length = aligned_size;
    /* RTKit buffer requests are owned before their reply is sent.  The
     * application-buffer path makes the same conservative decision before
     * it sends dcpep SetShmem. */
    buffer->firmware_has_buffer = firmware_owned ? 1u : 0u;
    shared->cpu_address = buffer->allocation.cpu_address;
    shared->device_address = buffer->iova;
    shared->size = aligned_size;
    return 0;
}

static int allocate_shared(void *Opaque, uint8_t Endpoint, size_t Size,
                           struct ntasi_rtkit_shared_buffer *Shared)
{
    struct asi_dcp_rtkit_transport *transport = Opaque;
    struct asi_dcp_rtkit_buffer *buffer =
        buffer_for_endpoint(transport, Endpoint);

    return allocate_buffer(transport, buffer, Endpoint, Size, Shared, true);
}

static void release_shared(void *Opaque, uint8_t Endpoint,
                           struct ntasi_rtkit_shared_buffer *Shared)
{
    struct asi_dcp_rtkit_transport *transport = Opaque;
    struct asi_dcp_rtkit_buffer *buffer =
        buffer_for_endpoint(transport, Endpoint);

    (void)Shared;
    if (buffer != NULL) {
        (void)release_buffer(transport, buffer);
    }
}

static void crashed(void *Opaque,
                    const struct ntasi_rtkit_shared_buffer *Crashlog)
{
    struct asi_dcp_rtkit_transport *transport = Opaque;

    if (transport->ops.crashed != NULL) {
        transport->ops.crashed(transport->opaque, Crashlog);
    }
}

static const struct ntasi_rtkit_runtime_ops runtime_ops = {
    .allocate_shared = allocate_shared,
    .release_shared = release_shared,
    .crashed = crashed,
    .ready_to_release = NULL,
    .after_release = NULL,
};

int asi_dcp_rtkit_transport_init(
    struct asi_dcp_rtkit_transport *transport,
    struct ntasi_dart_handoff_runtime *dart,
    struct ntasi_asc_transport *asc,
    const struct asi_dcp_rtkit_transport_ops *ops, void *opaque,
    uint32_t poll_limit)
{
    if (transport == NULL || dart == NULL || asc == NULL || ops == NULL ||
        dart->initialized == 0 || dart->faulted != 0 ||
        ops->allocate_pages == NULL || ops->release_pages == NULL ||
        poll_limit == 0) {
        return ASI_DCP_RTKIT_TRANSPORT_ERR_ARGUMENT;
    }
    memset(transport, 0, sizeof(*transport));
    transport->dart = dart;
    transport->ops = *ops;
    transport->opaque = opaque;
    if (ntasi_rtkit_runtime_init(&transport->rtkit, asc, &runtime_ops,
                                 transport, poll_limit) !=
        NTASI_RTKIT_RUNTIME_OK) {
        memset(transport, 0, sizeof(*transport));
        return ASI_DCP_RTKIT_TRANSPORT_ERR_ARGUMENT;
    }
    return ASI_DCP_RTKIT_TRANSPORT_OK;
}

int asi_dcp_rtkit_transport_rebind(
    struct asi_dcp_rtkit_transport *transport,
    const struct asi_dcp_rtkit_transport_ops *ops, void *opaque)
{
    if (transport == NULL || transport->dart == NULL ||
        (ops != NULL &&
         (ops->allocate_pages == NULL || ops->release_pages == NULL))) {
        return ASI_DCP_RTKIT_TRANSPORT_ERR_ARGUMENT;
    }
    if (ops == NULL) {
        memset(&transport->ops, 0, sizeof(transport->ops));
        memset(&transport->rtkit.ops, 0, sizeof(transport->rtkit.ops));
        transport->opaque = NULL;
        return ASI_DCP_RTKIT_TRANSPORT_OK;
    }
    transport->ops = *ops;
    transport->opaque = opaque;
    transport->rtkit.ops = runtime_ops;
    return ASI_DCP_RTKIT_TRANSPORT_OK;
}

int asi_dcp_rtkit_transport_boot(
    struct asi_dcp_rtkit_transport *transport)
{
    if (transport == NULL) {
        return ASI_DCP_RTKIT_TRANSPORT_ERR_ARGUMENT;
    }
    return ntasi_rtkit_runtime_boot(&transport->rtkit);
}

int asi_dcp_rtkit_transport_service(
    struct asi_dcp_rtkit_transport *transport,
    struct ntasi_asc_message *application_message)
{
    if (transport == NULL) {
        return ASI_DCP_RTKIT_TRANSPORT_ERR_ARGUMENT;
    }
    return ntasi_rtkit_runtime_service(&transport->rtkit,
                                       application_message);
}

int asi_dcp_rtkit_transport_allocate_application(
    struct asi_dcp_rtkit_transport *transport, uint8_t endpoint,
    size_t size, struct ntasi_rtkit_shared_buffer *shared)
{
    if (transport == NULL || shared == NULL || endpoint == 0 ||
        transport->application.allocation_active != 0) {
        return ASI_DCP_RTKIT_TRANSPORT_ERR_ARGUMENT;
    }
    if (allocate_buffer(transport, &transport->application, endpoint, size,
                        shared, true) != 0) {
        return ASI_DCP_RTKIT_TRANSPORT_ERR_ALLOCATE;
    }
    return ASI_DCP_RTKIT_TRANSPORT_OK;
}

int asi_dcp_rtkit_transport_release_application(
    struct asi_dcp_rtkit_transport *transport)
{
    if (transport == NULL)
        return ASI_DCP_RTKIT_TRANSPORT_ERR_ARGUMENT;
    return release_buffer(transport, &transport->application);
}

int asi_dcp_rtkit_transport_mark_firmware_quiesced(
    struct asi_dcp_rtkit_transport *transport)
{
    size_t index;

    if (transport == NULL) {
        return ASI_DCP_RTKIT_TRANSPORT_ERR_ARGUMENT;
    }
    for (index = 0; index < ASI_DCP_RTKIT_BUFFER_COUNT; index++) {
        transport->buffers[index].firmware_has_buffer = 0;
    }
    transport->application.firmware_has_buffer = 0;
    return ASI_DCP_RTKIT_TRANSPORT_OK;
}

int asi_dcp_rtkit_transport_release(
    struct asi_dcp_rtkit_transport *transport)
{
    size_t index;
    int status;

    if (transport == NULL) {
        return ASI_DCP_RTKIT_TRANSPORT_ERR_ARGUMENT;
    }
    /* The runtime clears its shared-buffer descriptors after invoking the
     * void release callback. If a DART invalidate failed there, only the
     * transport still owns the retry cookie. Resume those retained releases
     * before asking the already-cleared runtime to release again. */
    for (index = 0; index < ASI_DCP_RTKIT_BUFFER_COUNT; index++) {
        if (transport->buffers[index].release_pending != 0) {
            status = asi_dcp_rtkit_transport_retry_release(transport);
            if (status != ASI_DCP_RTKIT_TRANSPORT_OK)
                return status;
            break;
        }
    }
    if (transport->application.release_pending != 0) {
        status = asi_dcp_rtkit_transport_retry_release(transport);
        if (status != ASI_DCP_RTKIT_TRANSPORT_OK)
            return status;
    }
    for (index = 0; index < ASI_DCP_RTKIT_BUFFER_COUNT; index++) {
        if (transport->buffers[index].firmware_has_buffer != 0) {
            return ASI_DCP_RTKIT_TRANSPORT_ERR_STATE;
        }
    }
    if (transport->application.firmware_has_buffer != 0)
        return ASI_DCP_RTKIT_TRANSPORT_ERR_STATE;
    ntasi_rtkit_runtime_release_buffers(&transport->rtkit);
    for (index = 0; index < ASI_DCP_RTKIT_BUFFER_COUNT; index++) {
        if (transport->buffers[index].allocation_active != 0) {
            return ASI_DCP_RTKIT_TRANSPORT_ERR_RELEASE;
        }
    }
    if (transport->application.allocation_active != 0 &&
        release_buffer(transport, &transport->application) !=
            ASI_DCP_RTKIT_TRANSPORT_OK) {
        return ASI_DCP_RTKIT_TRANSPORT_ERR_RELEASE;
    }
    return ASI_DCP_RTKIT_TRANSPORT_OK;
}

static int stop_transport(struct asi_dcp_rtkit_transport *transport,
                          int sleep)
{
    int status;

    if (transport == NULL) {
        return ASI_DCP_RTKIT_TRANSPORT_ERR_ARGUMENT;
    }
    status = sleep != 0 ? ntasi_rtkit_runtime_sleep(&transport->rtkit)
                        : ntasi_rtkit_runtime_quiesce(&transport->rtkit);
    if (status != NTASI_RTKIT_RUNTIME_OK) {
        return status;
    }
    (void)asi_dcp_rtkit_transport_mark_firmware_quiesced(transport);
    return asi_dcp_rtkit_transport_release(transport);
}

int asi_dcp_rtkit_transport_quiesce(
    struct asi_dcp_rtkit_transport *transport)
{
    return stop_transport(transport, 0);
}

int asi_dcp_rtkit_transport_sleep(
    struct asi_dcp_rtkit_transport *transport)
{
    return stop_transport(transport, 1);
}

int asi_dcp_rtkit_transport_abort_boot(
    struct asi_dcp_rtkit_transport *transport, uint32_t settle_polls)
{
    if (transport == NULL || transport->rtkit.asc == NULL ||
        settle_polls == 0u) {
        return ASI_DCP_RTKIT_TRANSPORT_ERR_ARGUMENT;
    }
    /* booted becomes true only after HELLO, EPMAP, endpoint start, and both
     * power transitions. The CPU run bit can be live throughout those waits.
     * Stop and verify it before clearing firmware buffer ownership. */
    if (ntasi_asc_cpu_stop_bounded(
            transport->rtkit.asc, settle_polls) != NTASI_ASC_OK ||
        ntasi_asc_cpu_running(transport->rtkit.asc)) {
        return ASI_DCP_RTKIT_TRANSPORT_ERR_STATE;
    }
    transport->rtkit.booted = false;
    (void)asi_dcp_rtkit_transport_mark_firmware_quiesced(transport);
    return asi_dcp_rtkit_transport_release(transport);
}

int asi_dcp_rtkit_transport_retry_release(
    struct asi_dcp_rtkit_transport *transport)
{
    size_t index;
    int result = ASI_DCP_RTKIT_TRANSPORT_OK;

    if (transport == NULL) {
        return ASI_DCP_RTKIT_TRANSPORT_ERR_ARGUMENT;
    }
    for (index = 0; index < ASI_DCP_RTKIT_BUFFER_COUNT; index++) {
        struct asi_dcp_rtkit_buffer *buffer = &transport->buffers[index];
        int status;

        if (buffer->release_pending == 0) {
            continue;
        }
        status = release_buffer(transport, buffer);
        if (status != ASI_DCP_RTKIT_TRANSPORT_OK) {
            result = status;
        }
    }
    if (transport->application.release_pending != 0 &&
        release_buffer(transport, &transport->application) !=
            ASI_DCP_RTKIT_TRANSPORT_OK) {
        result = ASI_DCP_RTKIT_TRANSPORT_ERR_RELEASE;
    }
    return result;
}
