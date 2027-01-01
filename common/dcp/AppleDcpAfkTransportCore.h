/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DCP_AFK_TRANSPORT_CORE_H
#define ASI_APPLE_DCP_AFK_TRANSPORT_CORE_H

#include "../../drivers/AppleDart/AppleDartHandoffCore.h"
#include "../../drivers/AppleRtkit/AppleAfkRuntimeCore.h"

enum asi_dcp_afk_transport_status {
    ASI_DCP_AFK_TRANSPORT_OK = 0,
    ASI_DCP_AFK_TRANSPORT_ERR_ARGUMENT = -60,
    ASI_DCP_AFK_TRANSPORT_ERR_STATE = -61,
    ASI_DCP_AFK_TRANSPORT_ERR_ALLOCATE = -62,
    ASI_DCP_AFK_TRANSPORT_ERR_MAP = -63,
    ASI_DCP_AFK_TRANSPORT_ERR_RELEASE = -64,
};

struct asi_dcp_afk_page_allocation {
    uint8_t *cpu_address;
    size_t size;
    const uint64_t *physical_pages;
    size_t page_count;
    void *cookie;
};

struct asi_dcp_afk_transport_ops {
    int (*allocate_pages)(void *opaque, size_t size, size_t alignment,
                          struct asi_dcp_afk_page_allocation *allocation);
    void (*release_pages)(void *opaque,
                          struct asi_dcp_afk_page_allocation *allocation);
    int (*send)(void *opaque, uint8_t endpoint, uint64_t payload);
    void (*read_barrier)(void *opaque);
    void (*write_barrier)(void *opaque);
};

/*
 * Composition layer between AFK GETBUF and an inherited DCP DART domain.
 * Windows can back allocate_pages with an MDL plus a contiguous system VA;
 * physical_pages may be scatter/gather. Exactly one AFK shared buffer is
 * active per transport, matching the AFK endpoint protocol.
 */
struct asi_dcp_afk_transport {
    struct ntasi_dart_handoff_runtime *dart;
    struct asi_dcp_afk_transport_ops ops;
    void *opaque;
    struct ntasi_afk_runtime afk;
    struct asi_dcp_afk_page_allocation allocation;
    uint64_t iova;
    uint64_t mapped_length;
    uint8_t allocation_active;
    uint8_t mapping_owned;
    uint8_t release_pending;
    uint8_t firmware_has_buffer;
};

int asi_dcp_afk_transport_init(
    struct asi_dcp_afk_transport *transport,
    struct ntasi_dart_handoff_runtime *dart, uint8_t endpoint,
    const struct asi_dcp_afk_transport_ops *ops, void *opaque);

/* A driver update without a restart: as asi_dcp_rtkit_transport_rebind(). */
int asi_dcp_afk_transport_rebind(
    struct asi_dcp_afk_transport *transport,
    const struct asi_dcp_afk_transport_ops *ops, void *opaque);

int asi_dcp_afk_transport_start(
    struct asi_dcp_afk_transport *transport);
int asi_dcp_afk_transport_handle(
    struct asi_dcp_afk_transport *transport, uint64_t payload);
int asi_dcp_afk_transport_tx(
    struct asi_dcp_afk_transport *transport, uint32_t channel,
    uint32_t type, const void *payload, uint32_t payload_size);
int asi_dcp_afk_transport_rx_peek(
    struct asi_dcp_afk_transport *transport,
    struct ntasi_afk_runtime_entry *entry);
int asi_dcp_afk_transport_rx_ack(
    struct asi_dcp_afk_transport *transport);
int asi_dcp_afk_transport_shutdown(
    struct asi_dcp_afk_transport *transport);

/* Call only after the platform has independently quiesced or reset DCP. */
int asi_dcp_afk_transport_mark_firmware_quiesced(
    struct asi_dcp_afk_transport *transport);

/*
 * Release AFK state and its DART mapping. A buffer acknowledged to live
 * firmware cannot be released before SHUTDOWN_ACK or an explicit proven
 * quiesce/reset. If TLB invalidation fails, backing
 * pages remain pinned and this returns ERR_RELEASE. retry_release may be
 * called after the platform can service invalidation again.
 */
int asi_dcp_afk_transport_release(
    struct asi_dcp_afk_transport *transport);
int asi_dcp_afk_transport_retry_release(
    struct asi_dcp_afk_transport *transport);

#endif
