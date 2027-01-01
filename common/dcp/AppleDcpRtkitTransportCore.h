/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DCP_RTKIT_TRANSPORT_CORE_H
#define ASI_APPLE_DCP_RTKIT_TRANSPORT_CORE_H

#include "../../drivers/AppleDart/AppleDartHandoffCore.h"
#include "../../drivers/AppleRtkit/AppleRtkitRuntimeCore.h"

#define ASI_DCP_RTKIT_BUFFER_COUNT 4u

enum asi_dcp_rtkit_transport_status {
    ASI_DCP_RTKIT_TRANSPORT_OK = 0,
    ASI_DCP_RTKIT_TRANSPORT_ERR_ARGUMENT = -120,
    ASI_DCP_RTKIT_TRANSPORT_ERR_STATE = -121,
    ASI_DCP_RTKIT_TRANSPORT_ERR_ALLOCATE = -122,
    ASI_DCP_RTKIT_TRANSPORT_ERR_MAP = -123,
    ASI_DCP_RTKIT_TRANSPORT_ERR_RELEASE = -124,
};

struct asi_dcp_rtkit_page_allocation {
    uint8_t *cpu_address;
    size_t size;
    const uint64_t *physical_pages;
    size_t page_count;
    void *cookie;
};

struct asi_dcp_rtkit_transport_ops {
    int (*allocate_pages)(void *opaque, uint8_t endpoint, size_t size,
                          size_t alignment,
                          struct asi_dcp_rtkit_page_allocation *allocation);
    void (*release_pages)(void *opaque, uint8_t endpoint,
                          struct asi_dcp_rtkit_page_allocation *allocation);
    void (*crashed)(void *opaque,
                    const struct ntasi_rtkit_shared_buffer *crashlog);
};

struct asi_dcp_rtkit_buffer {
    struct asi_dcp_rtkit_page_allocation allocation;
    uint64_t iova;
    uint64_t mapped_length;
    uint8_t endpoint;
    uint8_t allocation_active;
    uint8_t mapping_owned;
    uint8_t firmware_has_buffer;
    uint8_t release_pending;
};

/*
 * Owns the RTKit lifecycle and maps its four possible system buffers through
 * an inherited T8110 DCP DART domain. Firmware requests are 4-KiB-granular;
 * allocations and mappings are rounded up to the DART's 16-KiB page size.
 */
struct asi_dcp_rtkit_transport {
    struct ntasi_dart_handoff_runtime *dart;
    struct asi_dcp_rtkit_transport_ops ops;
    void *opaque;
    struct ntasi_rtkit_runtime rtkit;
    struct asi_dcp_rtkit_buffer buffers[ASI_DCP_RTKIT_BUFFER_COUNT];
    struct asi_dcp_rtkit_buffer application;
};

int asi_dcp_rtkit_transport_init(
    struct asi_dcp_rtkit_transport *transport,
    struct ntasi_dart_handoff_runtime *dart,
    struct ntasi_asc_transport *asc,
    const struct asi_dcp_rtkit_transport_ops *ops, void *opaque,
    uint32_t poll_limit);

/* A driver update without a restart: the running session stays as it is and
 * gets the callbacks of the driver that goes on with it. NULL `ops` drops them
 * (the leaving driver); nothing may be called on the transport until the next
 * one is bound. */
int asi_dcp_rtkit_transport_rebind(
    struct asi_dcp_rtkit_transport *transport,
    const struct asi_dcp_rtkit_transport_ops *ops, void *opaque);

int asi_dcp_rtkit_transport_boot(
    struct asi_dcp_rtkit_transport *transport);
int asi_dcp_rtkit_transport_service(
    struct asi_dcp_rtkit_transport *transport,
    struct ntasi_asc_message *application_message);

/* Allocate a caller-owned application shared-memory region through the same
 * DART/page policy as RTKit system buffers.  The caller must not release it
 * until firmware has been quiesced; this is used by dcpep's 1 MiB region. */
int asi_dcp_rtkit_transport_allocate_application(
    struct asi_dcp_rtkit_transport *transport, uint8_t endpoint,
    size_t size, struct ntasi_rtkit_shared_buffer *shared);
int asi_dcp_rtkit_transport_release_application(
    struct asi_dcp_rtkit_transport *transport);

/* Successful quiesce/sleep proves firmware stopped using shared buffers. */
int asi_dcp_rtkit_transport_quiesce(
    struct asi_dcp_rtkit_transport *transport);
int asi_dcp_rtkit_transport_sleep(
    struct asi_dcp_rtkit_transport *transport);

/* Fail-stop an incomplete boot or failed graceful quiesce. Pages remain owned
 * unless the bounded CPU stop succeeds; an invalidate failure is retained for
 * an exact retry. */
int asi_dcp_rtkit_transport_abort_boot(
    struct asi_dcp_rtkit_transport *transport, uint32_t settle_polls);

/* Call only after the platform independently proves DCP quiesced/reset. */
int asi_dcp_rtkit_transport_mark_firmware_quiesced(
    struct asi_dcp_rtkit_transport *transport);

/*
 * Refuses release while firmware ownership is possible. Failed DART
 * invalidation retains the allocation and IOVA ownership for a later retry.
 */
int asi_dcp_rtkit_transport_release(
    struct asi_dcp_rtkit_transport *transport);
int asi_dcp_rtkit_transport_retry_release(
    struct asi_dcp_rtkit_transport *transport);

#endif
