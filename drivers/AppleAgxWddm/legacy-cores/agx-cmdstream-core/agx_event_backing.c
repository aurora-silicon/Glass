/* SPDX-License-Identifier: MIT */
#include "agx_event_backing.h"

#include <stdint.h>
#include <string.h>

static void put_u32le(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static int validate(const struct ntasi_agx_event_backing_config *config,
                    const struct ntasi_agx_event_backing_buffers *buffers)
{
    uintptr_t driver_cpu;
    uintptr_t firmware_cpu;

    if (config == NULL || buffers == NULL ||
        buffers->driver_stamps.data == NULL ||
        buffers->firmware_stamps.data == NULL ||
        buffers->driver_stamps.size < NTASI_AGX_EVENT_ARRAY_SIZE ||
        buffers->firmware_stamps.size < NTASI_AGX_EVENT_ARRAY_SIZE)
        return NTASI_AGX_EVENT_BACKING_ERR_ARGUMENT;
    if (config->driver_stamps_dva == 0 ||
        config->firmware_stamps_dva == 0 ||
        (config->driver_stamps_dva & 3u) != 0 ||
        (config->firmware_stamps_dva & 3u) != 0 ||
        config->driver_stamps_dva >
            UINT64_MAX - NTASI_AGX_EVENT_ARRAY_SIZE ||
        config->firmware_stamps_dva >
            UINT64_MAX - NTASI_AGX_EVENT_ARRAY_SIZE)
        return NTASI_AGX_EVENT_BACKING_ERR_RANGE;
    driver_cpu = (uintptr_t)buffers->driver_stamps.data;
    firmware_cpu = (uintptr_t)buffers->firmware_stamps.data;
    if (driver_cpu > UINTPTR_MAX - NTASI_AGX_EVENT_ARRAY_SIZE ||
        firmware_cpu > UINTPTR_MAX - NTASI_AGX_EVENT_ARRAY_SIZE)
        return NTASI_AGX_EVENT_BACKING_ERR_RANGE;
    if ((config->driver_stamps_dva <
             config->firmware_stamps_dva + NTASI_AGX_EVENT_ARRAY_SIZE &&
         config->firmware_stamps_dva <
             config->driver_stamps_dva + NTASI_AGX_EVENT_ARRAY_SIZE) ||
        (driver_cpu < firmware_cpu + NTASI_AGX_EVENT_ARRAY_SIZE &&
         firmware_cpu < driver_cpu + NTASI_AGX_EVENT_ARRAY_SIZE))
        return NTASI_AGX_EVENT_BACKING_ERR_OVERLAP;
    return NTASI_AGX_EVENT_BACKING_OK;
}

int ntasi_agx_event_backing_init(
    const struct ntasi_agx_event_backing_config *config,
    const struct ntasi_agx_event_backing_buffers *buffers)
{
    int rc = validate(config, buffers);

    if (rc != NTASI_AGX_EVENT_BACKING_OK)
        return rc;
    memset(buffers->driver_stamps.data, 0, NTASI_AGX_EVENT_ARRAY_SIZE);
    memset(buffers->firmware_stamps.data, 0, NTASI_AGX_EVENT_ARRAY_SIZE);
    for (uint32_t slot = 0; slot < NTASI_AGX_EVENT_SLOT_COUNT; slot++)
        put_u32le(buffers->driver_stamps.data +
                      slot * NTASI_AGX_EVENT_STAMP_SIZE,
                  slot << 24);
    return NTASI_AGX_EVENT_BACKING_OK;
}

int ntasi_agx_event_slot_query(
    const struct ntasi_agx_event_backing_config *config,
    uint32_t slot,
    struct ntasi_agx_event_slot_addresses *out)
{
    uint64_t offset;

    if (config == NULL || out == NULL || slot >= NTASI_AGX_EVENT_SLOT_COUNT ||
        config->driver_stamps_dva == 0 ||
        config->firmware_stamps_dva == 0 ||
        (config->driver_stamps_dva & 3u) != 0 ||
        (config->firmware_stamps_dva & 3u) != 0)
        return NTASI_AGX_EVENT_BACKING_ERR_ARGUMENT;
    offset = (uint64_t)slot * NTASI_AGX_EVENT_STAMP_SIZE;
    if (config->driver_stamps_dva > UINT64_MAX - offset ||
        config->firmware_stamps_dva > UINT64_MAX - offset)
        return NTASI_AGX_EVENT_BACKING_ERR_RANGE;
    out->driver_stamp_dva = config->driver_stamps_dva + offset;
    out->firmware_stamp_dva = config->firmware_stamps_dva + offset;
    return NTASI_AGX_EVENT_BACKING_OK;
}
