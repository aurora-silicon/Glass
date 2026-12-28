/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_RTKIT_TRANSPORT_H
#define NTASI_AGX_RTKIT_TRANSPORT_H

#include "../../../AppleRtkit/AppleRtkitRuntimeCore.h"

#include <stddef.h>
#include <stdint.h>

#define NTASI_AGX_RTKIT_BUFFER_COUNT 4u
#define NTASI_AGX_RTKIT_UAT_PAGE_SIZE 0x4000u
/* Current Asahi gpu.rs reserves exactly this 256 MiB slice of the canonical
 * kernel UAT window for RTKit system buffers. The mailbox transmits its low
 * 44-bit address field; firmware reconstructs the kernel window. */
#define NTASI_AGX_RTKIT_DVA_BASE UINT64_C(0xffffffae00000000)
#define NTASI_AGX_RTKIT_DVA_LIMIT UINT64_C(0xffffffae10000000)
#define NTASI_AGX_RTKIT_MESSAGE_DVA_MASK ((UINT64_C(1) << 44) - 1u)

enum ntasi_agx_rtkit_transport_status {
    NTASI_AGX_RTKIT_TRANSPORT_OK = 0,
    NTASI_AGX_RTKIT_TRANSPORT_ERR_ARGUMENT = -140,
    NTASI_AGX_RTKIT_TRANSPORT_ERR_STATE = -141,
    NTASI_AGX_RTKIT_TRANSPORT_ERR_ALLOCATE = -142,
    NTASI_AGX_RTKIT_TRANSPORT_ERR_MAP = -143,
    NTASI_AGX_RTKIT_TRANSPORT_ERR_RELEASE = -144,
    NTASI_AGX_RTKIT_TRANSPORT_ERR_NO_SPACE = -145,
    NTASI_AGX_RTKIT_TRANSPORT_ERR_NOT_FOUND = -146,
};

struct ntasi_agx_rtkit_dva_mapping {
    uint64_t address;
    size_t size;
    uint8_t active;
};

/* Four system-buffer endpoints can own mappings concurrently. Keeping this
 * allocator beside the ownership state makes the Windows platform binding
 * deterministic and independently host-testable. */
struct ntasi_agx_rtkit_dva_allocator {
    struct ntasi_agx_rtkit_dva_mapping
        mappings[NTASI_AGX_RTKIT_BUFFER_COUNT];
};

void ntasi_agx_rtkit_dva_allocator_init(
    struct ntasi_agx_rtkit_dva_allocator *allocator);
int ntasi_agx_rtkit_dva_reserve(
    struct ntasi_agx_rtkit_dva_allocator *allocator, size_t size,
    uint64_t *device_address);
int ntasi_agx_rtkit_dva_release(
    struct ntasi_agx_rtkit_dva_allocator *allocator, uint64_t device_address,
    size_t size);

struct ntasi_agx_rtkit_page_allocation {
    uint8_t *cpu_address;
    size_t size;
    const uint64_t *physical_pages;
    size_t page_count;
    void *cookie;
};

/*
 * allocate_pages is transactional: a nonzero return transfers no allocation.
 * map_pages is transactional: a nonzero return must leave no live mapping.
 * unmap_pages is the inverse and must retain the mapping on failure so the
 * transport can safely retry without releasing physical storage.
 */
struct ntasi_agx_rtkit_transport_ops {
    int (*allocate_pages)(void *opaque, uint8_t endpoint, size_t size,
                          size_t alignment,
                          struct ntasi_agx_rtkit_page_allocation *allocation);
    void (*release_pages)(void *opaque, uint8_t endpoint,
                          struct ntasi_agx_rtkit_page_allocation *allocation);
    int (*map_pages)(void *opaque, uint8_t endpoint,
                     const uint64_t *physical_pages, size_t page_count,
                     size_t size, uint64_t *device_address);
    int (*unmap_pages)(void *opaque, uint8_t endpoint,
                       uint64_t device_address, size_t size);
    void (*crashed)(void *opaque,
                    const struct ntasi_rtkit_shared_buffer *crashlog);
};

struct ntasi_agx_rtkit_buffer {
    struct ntasi_agx_rtkit_page_allocation allocation;
    uint64_t device_address;
    size_t mapped_length;
    uint8_t endpoint;
    uint8_t allocation_active;
    uint8_t mapping_owned;
    uint8_t firmware_has_buffer;
    uint8_t release_pending;
};

/*
 * GPU-specific composition over the shared ASC/RTKit runtime. System buffers
 * use 16-KiB UAT leaves and belong to firmware until a successful RTKit
 * quiesce/sleep or an independently proven GPU reset.
 */
struct ntasi_agx_rtkit_transport {
    struct ntasi_agx_rtkit_transport_ops ops;
    void *opaque;
    struct ntasi_rtkit_runtime rtkit;
    struct ntasi_agx_rtkit_buffer buffers[NTASI_AGX_RTKIT_BUFFER_COUNT];
};

int ntasi_agx_rtkit_transport_init(
    struct ntasi_agx_rtkit_transport *transport,
    struct ntasi_asc_transport *asc,
    const struct ntasi_agx_rtkit_transport_ops *ops, void *opaque,
    uint32_t poll_limit);

int ntasi_agx_rtkit_transport_boot(
    struct ntasi_agx_rtkit_transport *transport);
int ntasi_agx_rtkit_transport_start_endpoint(
    struct ntasi_agx_rtkit_transport *transport, uint8_t endpoint);
int ntasi_agx_rtkit_transport_send(
    struct ntasi_agx_rtkit_transport *transport, uint8_t endpoint,
    uint64_t payload);
int ntasi_agx_rtkit_transport_service(
    struct ntasi_agx_rtkit_transport *transport,
    struct ntasi_asc_message *application_message);

int ntasi_agx_rtkit_transport_quiesce(
    struct ntasi_agx_rtkit_transport *transport);
int ntasi_agx_rtkit_transport_sleep(
    struct ntasi_agx_rtkit_transport *transport);

/* Call only after the platform independently proves the GPU is quiesced or
 * reset and can no longer DMA through any published UAT mapping. */
int ntasi_agx_rtkit_transport_mark_firmware_quiesced(
    struct ntasi_agx_rtkit_transport *transport);

int ntasi_agx_rtkit_transport_release(
    struct ntasi_agx_rtkit_transport *transport);
int ntasi_agx_rtkit_transport_retry_release(
    struct ntasi_agx_rtkit_transport *transport);

#endif
