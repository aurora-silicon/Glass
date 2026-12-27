/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_BUFFER_SLOT_H
#define NTASI_AGX_BUFFER_SLOT_H

/*
 * Fixed 127-slot BufferManager policy from Linux Asahi buffer.rs and
 * slotalloc.rs at 030248d39b401c94695c9f7df2fed630d35120cd. Callers provide
 * serialization. One queue Buffer retains one active slot across all of its
 * overlapping scenes, then keeps a sticky token for unchanged reacquisition.
 */

#include <stdbool.h>
#include <stdint.h>

#define NTASI_AGX_BUFFER_SLOT_COUNT 127u
#define NTASI_AGX_BUFFER_SLOT_NONE UINT32_MAX

enum ntasi_agx_buffer_slot_status {
    NTASI_AGX_BUFFER_SLOT_OK = 0,
    NTASI_AGX_BUFFER_SLOT_ERR_ARGUMENT = -1,
    NTASI_AGX_BUFFER_SLOT_ERR_BUSY = -2,
    NTASI_AGX_BUFFER_SLOT_ERR_CAPACITY = -3,
    NTASI_AGX_BUFFER_SLOT_ERR_STATE = -4,
};

struct ntasi_agx_buffer_slot_token {
    uint64_t time;
    uint32_t slot;
    bool valid;
};

struct ntasi_agx_buffer_slot_entry {
    uint64_t get_time;
    uint64_t drop_time;
    bool available;
};

struct ntasi_agx_buffer_slot_allocator {
    uint64_t get_count;
    uint64_t drop_count;
    struct ntasi_agx_buffer_slot_entry entries[NTASI_AGX_BUFFER_SLOT_COUNT];
};

struct ntasi_agx_buffer_slot_queue {
    struct ntasi_agx_buffer_slot_token last_token;
    struct ntasi_agx_buffer_slot_token active_token;
    uint32_t active_scene_count;
};

void ntasi_agx_buffer_slot_allocator_init(
    struct ntasi_agx_buffer_slot_allocator *allocator);
void ntasi_agx_buffer_slot_queue_init(
    struct ntasi_agx_buffer_slot_queue *queue);

/* rebind is true only when Linux's Guard::changed() would be true. */
/* Read-only mirror of scene_begin's rebind decision, for sizing the
 * submission reservation before the real call can run. See the definition. */
bool ntasi_agx_buffer_slot_scene_would_rebind(
    const struct ntasi_agx_buffer_slot_allocator *allocator,
    const struct ntasi_agx_buffer_slot_queue *queue);

int ntasi_agx_buffer_slot_scene_begin(
    struct ntasi_agx_buffer_slot_allocator *allocator,
    struct ntasi_agx_buffer_slot_queue *queue,
    uint32_t *slot,
    bool *rebind);

/* Scenes may complete out of submission order; all active scenes share slot. */
int ntasi_agx_buffer_slot_scene_complete(
    struct ntasi_agx_buffer_slot_allocator *allocator,
    struct ntasi_agx_buffer_slot_queue *queue,
    uint32_t slot);

/* Use after aborting an unpublished rebind scene so the next scene cannot
 * incorrectly treat a never-emitted InitBuffer as a sticky live binding. */
int ntasi_agx_buffer_slot_queue_invalidate(
    struct ntasi_agx_buffer_slot_queue *queue);

int ntasi_agx_buffer_slot_queue_shutdown(
    struct ntasi_agx_buffer_slot_queue *queue);

#endif /* NTASI_AGX_BUFFER_SLOT_H */
