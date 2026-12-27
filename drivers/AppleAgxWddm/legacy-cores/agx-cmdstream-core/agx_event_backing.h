/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_EVENT_BACKING_H
#define NTASI_AGX_EVENT_BACKING_H

/* Exact Linux Asahi EventManager stamp arrays from event.rs at 030248d. */

#include <stddef.h>
#include <stdint.h>

#define NTASI_AGX_EVENT_SLOT_COUNT 128u
#define NTASI_AGX_EVENT_STAMP_SIZE 4u
#define NTASI_AGX_EVENT_ARRAY_SIZE \
    (NTASI_AGX_EVENT_SLOT_COUNT * NTASI_AGX_EVENT_STAMP_SIZE)

enum ntasi_agx_event_backing_status {
    NTASI_AGX_EVENT_BACKING_OK = 0,
    NTASI_AGX_EVENT_BACKING_ERR_ARGUMENT = -1,
    NTASI_AGX_EVENT_BACKING_ERR_RANGE = -2,
    NTASI_AGX_EVENT_BACKING_ERR_OVERLAP = -3,
};

enum ntasi_agx_event_memory_role {
    NTASI_AGX_EVENT_MEMORY_DRIVER_STAMPS = 0x300,
    NTASI_AGX_EVENT_MEMORY_FIRMWARE_STAMPS,
};

struct ntasi_agx_event_backing_config {
    uint64_t driver_stamps_dva;
    uint64_t firmware_stamps_dva;
};

struct ntasi_agx_event_blob {
    uint8_t *data;
    size_t size;
};

struct ntasi_agx_event_backing_buffers {
    struct ntasi_agx_event_blob driver_stamps;
    struct ntasi_agx_event_blob firmware_stamps;
};

struct ntasi_agx_event_slot_addresses {
    uint64_t driver_stamp_dva;
    uint64_t firmware_stamp_dva;
};

int ntasi_agx_event_backing_init(
    const struct ntasi_agx_event_backing_config *config,
    const struct ntasi_agx_event_backing_buffers *buffers);
int ntasi_agx_event_slot_query(
    const struct ntasi_agx_event_backing_config *config,
    uint32_t slot,
    struct ntasi_agx_event_slot_addresses *out);

#endif /* NTASI_AGX_EVENT_BACKING_H */
