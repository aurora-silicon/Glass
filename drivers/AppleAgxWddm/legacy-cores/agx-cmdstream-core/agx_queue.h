/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_QUEUE_H
#define NTASI_AGX_QUEUE_H

/*
 * Host-testable AGX queue transaction/completion ledger.
 *
 * This models the ordering and lifetime rules around the live firmware
 * writes, not the still-hardware-specific WorkCommand encoders themselves:
 *
 *   prepare -> materialize output sync points -> arm -> publish
 *
 * A reservation may be aborted only before arm().  Once output sync points
 * have been materialized, the submission must either be published or become
 * a failed outcome; silently dropping it would leave WAIT_FOR_SUBMIT waiters
 * blocked forever.  Completion is driven by the firmware event-slot stamp
 * and retires every reached submission in ticket order. Fault/Timeout queue
 * failure turns all armed/published work into explicit failed outcomes and
 * invalidates the slot ownership before a slot can be reused. ChannelError is
 * narrower, matching Asahi's WorkQueue::mark_error(): it completes progress
 * observed before the error, fails work only through the reported event value,
 * and leaves later work and the logical queue reusable after RecoverChannel.
 *
 * The shape mirrors Linux Asahi's WorkQueue Job/JobSubmission split and
 * EventManager ownership rules (drivers/gpu/drm/asahi/{workqueue,event}.rs):
 * uncommitted reservations roll back, published work never does, ring space
 * is count - pending - 1, event slots are acquired lazily, and stamp compares
 * are wrap-safe.  Pure C11; no allocation, MMIO, WDK, or threading.
 */

#include <stdbool.h>
#include <stdint.h>

#define NTASI_AGX_QUEUE_MAX_LOGICAL 256u
#define NTASI_AGX_QUEUE_MAX_SUBMISSIONS 256u
#define NTASI_AGX_QUEUE_MAX_OUT_SYNCS 64u
#define NTASI_AGX_QUEUE_EVENT_SLOTS 128u
#define NTASI_AGX_QUEUE_PIPE_COUNT 3u
#define NTASI_AGX_QUEUE_MAX_BUSY_STAMPS 127u
#define NTASI_AGX_QUEUE_NO_SLOT 0xffu
#define NTASI_AGX_QUEUE_NO_RECORD UINT32_MAX

#define NTASI_AGX_QUEUE_PIPE_VERTEX_BIT (1u << 0)
#define NTASI_AGX_QUEUE_PIPE_FRAGMENT_BIT (1u << 1)
#define NTASI_AGX_QUEUE_PIPE_COMPUTE_BIT (1u << 2)
#define NTASI_AGX_QUEUE_PIPE_ALL_BITS ((1u << NTASI_AGX_QUEUE_PIPE_COUNT) - 1u)

enum ntasi_agx_queue_status {
    NTASI_AGX_QUEUE_OK = 0,
    NTASI_AGX_QUEUE_ERR_ARGUMENT = -1,
    NTASI_AGX_QUEUE_ERR_NOT_FOUND = -2,
    NTASI_AGX_QUEUE_ERR_NO_SPACE = -3,
    NTASI_AGX_QUEUE_ERR_BUSY = -4,
    NTASI_AGX_QUEUE_ERR_BAD_STATE = -5,
    NTASI_AGX_QUEUE_ERR_STALE = -6,
    NTASI_AGX_QUEUE_ERR_FAULTED = -7,
};

enum ntasi_agx_queue_sync_kind {
    NTASI_AGX_QUEUE_SYNC_BINARY = 0,
    NTASI_AGX_QUEUE_SYNC_TIMELINE = 1,
};

enum ntasi_agx_queue_fault {
    NTASI_AGX_QUEUE_FAULT_NONE = 0,
    NTASI_AGX_QUEUE_FAULT_TIMEOUT = 1,
    NTASI_AGX_QUEUE_FAULT_FIRMWARE = 2,
    NTASI_AGX_QUEUE_FAULT_TRANSPORT = 3,
    NTASI_AGX_QUEUE_FAULT_RESET = 4,
    NTASI_AGX_QUEUE_FAULT_INVALID_STAMP = 5,
};

enum ntasi_agx_queue_record_state {
    NTASI_AGX_QUEUE_RECORD_FREE = 0,
    NTASI_AGX_QUEUE_RECORD_PREPARED = 1,
    NTASI_AGX_QUEUE_RECORD_ARMED = 2,
    NTASI_AGX_QUEUE_RECORD_PUBLISHED = 3,
    NTASI_AGX_QUEUE_RECORD_RETIRED = 4,
    NTASI_AGX_QUEUE_RECORD_FAILED = 5,
};

struct ntasi_agx_queue_sync {
    uint32_t kind;
    uint32_t handle;
    uint64_t point;
};

struct ntasi_agx_queue_reservation {
    uint64_t token;
    uint32_t queue_id;
    uint32_t queue_generation;
    uint8_t pipe_mask;
    uint8_t event_slot[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint8_t new_pipe_mask;
    bool prior_event_valid[2]; /* render(fragment), compute */
    uint8_t prior_event_slot[2];
    uint8_t reserved0[4];
    uint32_t prior_event_stamp[2];
    uint32_t command_count[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint32_t event_count[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint32_t start_wptr[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint32_t end_wptr[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint32_t start_stamp[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint32_t target_stamp[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint64_t start_event_seq[NTASI_AGX_QUEUE_PIPE_COUNT];
};

struct ntasi_agx_queue_outcome {
    uint64_t token;
    uint32_t queue_id;
    uint32_t queue_generation;
    bool succeeded;
    enum ntasi_agx_queue_fault fault;
    uint32_t out_sync_count;
    struct ntasi_agx_queue_sync out_syncs[NTASI_AGX_QUEUE_MAX_OUT_SYNCS];
};

/* Internal fixed storage is public only so callers can embed the store. */
struct ntasi_agx_queue_pipe_state {
    uint32_t wptr;
    uint32_t pending_commands;
    uint32_t pending_events;
    uint32_t submitted_stamp;
    uint32_t completed_stamp;
    uint64_t event_seq;
    uint32_t ring_count;
    uint8_t event_slot;
    bool is_new;
};

struct ntasi_agx_queue_state {
    bool in_use;
    bool faulted;
    uint32_t generation;
    uint32_t prepared_record;
    uint32_t live_records;
    struct ntasi_agx_queue_pipe_state pipes[NTASI_AGX_QUEUE_PIPE_COUNT];
};

struct ntasi_agx_queue_slot_state {
    bool in_use;
    uint32_t queue_id;
    uint32_t queue_generation;
    uint8_t pipe;
    uint32_t last_stamp;
    /* Aging for Asahi-shaped allocation: freed_seq is the release counter
     * value at the moment the slot was last freed (0 = never freed). The
     * allocator prefers the COLDEST free slot -- the firmware may still be
     * retiring a just-freed slot's event state, and immediately re-arming it
     * for a different pipe flips the slot->workqueue binding mid-retirement
     * (measured: the present copy reusing the vertex's warm slot 0 times out
     * inside a second). Asahi's slotalloc gives the same owner its old slot
     * back (token) and hands new owners an aged one. */
    uint64_t freed_seq;
    uint32_t owner_queue_id; /* identity retained across release for token reuse */
    uint8_t owner_pipe;
};

struct ntasi_agx_queue_record {
    enum ntasi_agx_queue_record_state state;
    uint64_t token;
    uint32_t queue_id;
    uint32_t queue_generation;
    uint8_t pipe_mask;
    uint8_t pipe_done_mask;
    enum ntasi_agx_queue_fault fault;
    uint32_t command_count[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint32_t event_count[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint32_t start_wptr[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint32_t end_wptr[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint32_t start_stamp[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint32_t target_stamp[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint64_t start_event_seq[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint32_t out_sync_count;
    struct ntasi_agx_queue_sync out_syncs[NTASI_AGX_QUEUE_MAX_OUT_SYNCS];
};

struct ntasi_agx_queue_store {
    struct ntasi_agx_queue_state queues[NTASI_AGX_QUEUE_MAX_LOGICAL];
    struct ntasi_agx_queue_slot_state slots[NTASI_AGX_QUEUE_EVENT_SLOTS];
    uint64_t release_counter;
    struct ntasi_agx_queue_record records[NTASI_AGX_QUEUE_MAX_SUBMISSIONS];
    uint64_t next_token;
};

void ntasi_agx_queue_store_init(struct ntasi_agx_queue_store *store);

/* queue_id is 1..256. ring_count must be at least two (one entry is always
 * kept empty to distinguish full from empty). */
int ntasi_agx_queue_create(struct ntasi_agx_queue_store *store, uint32_t queue_id,
                           uint32_t ring_count, uint32_t *out_generation);
int ntasi_agx_queue_can_destroy(
    const struct ntasi_agx_queue_store *store, uint32_t queue_id);
int ntasi_agx_queue_destroy(struct ntasi_agx_queue_store *store, uint32_t queue_id);

/* Report exactly what ntasi_agx_queue_can_destroy() would refuse on.  A queue
 * that cannot be destroyed pins its VM, its device and its process, and
 * dxgkrnl retries none of those teardown DDIs -- so naming the blocker is the
 * difference between a diagnosable leak and a permanent one. */
int ntasi_agx_queue_destroy_blockers(
    const struct ntasi_agx_queue_store *store, uint32_t queue_id,
    uint32_t *out_live_records, uint32_t *out_prepared_record,
    uint32_t *out_pending_commands, uint32_t *out_pending_events);

/* Re-open a queue after a whole-GPU firmware halt/resume.  Unlike
 * ntasi_agx_queue_recover(), this preserves the persistent QueueInfo identity,
 * generation, ring wptrs, and event-stamp baselines.  The caller must first
 * fail and consume every old outcome while firmware is proved halted.  This
 * is the retained-firmware counterpart to recreating a queue after a channel
 * error: the next RunWorkQueue is marked new, but it continues at the exact
 * ring position following the discarded work. */
int ntasi_agx_queue_resume_after_halt(
    struct ntasi_agx_queue_store *store, uint32_t queue_id);

/* Apply Asahi's WorkQueue::mark_error() semantics to one event slot. The
 * observed stamp is completed successfully first; work on that pipe through
 * event_value is then failed, while later submissions and the queue itself
 * remain live for DeviceControlMsg::RecoverChannel. */
int ntasi_agx_queue_channel_error(
    struct ntasi_agx_queue_store *store, uint8_t event_slot,
    uint32_t observed_stamp, uint32_t event_value,
    enum ntasi_agx_queue_fault fault);

/* Exactly one prepared/armed transaction is permitted per logical queue.
 * command_count and event_count are indexed vertex/fragment/compute. Ring
 * commands include barriers; event counts include only operations that call
 * Linux Asahi Job::next_seq(). Every used pipe requires
 * 0 < event_count <= command_count. Each pipe retains one of Linux Asahi's
 * 127 job-stamp slots as a wrap/backpressure guard, so pending events + new
 * events must stay strictly below 127. */
int ntasi_agx_queue_prepare(struct ntasi_agx_queue_store *store, uint32_t queue_id,
                            const uint32_t command_count[NTASI_AGX_QUEUE_PIPE_COUNT],
                            const uint32_t event_count[NTASI_AGX_QUEUE_PIPE_COUNT],
                            const struct ntasi_agx_queue_sync *out_syncs,
                            uint32_t out_sync_count,
                            struct ntasi_agx_queue_reservation *out_reservation);
/* Mutation-free render(fragment)/compute prior-event snapshot. Callers may
 * build outside their spin lock, then re-query and reserve under one lock. */
int ntasi_agx_queue_query_prior_events(
    const struct ntasi_agx_queue_store *store, uint32_t queue_id,
    bool out_prior_event_valid[2]);

/* Mutation-free identity check used immediately before cross-store sync
 * materialization and arm. Output order is part of the prepared contract. */

/* PREPARED -> ARMED after all timeline points have been atomically
 * materialized.  ARMED cannot be aborted; use fail() on any later error. */
int ntasi_agx_queue_arm(struct ntasi_agx_queue_store *store, uint64_t token);
/* ARMED -> PREPARED only for the retained-output arm path, before any live
 * backing/transport visibility. The external scheduler keeps the output
 * reference and terminalizes it after queue_abort(). */
int ntasi_agx_queue_unarm_retained(
    struct ntasi_agx_queue_store *store, uint64_t token);
int ntasi_agx_queue_abort(struct ntasi_agx_queue_store *store, uint64_t token);
int ntasi_agx_queue_publish(struct ntasi_agx_queue_store *store, uint64_t token);

/* Fails every armed/published record for this queue.  An unarmed PREPARED
 * record is rolled back because no externally visible point exists yet. */
int ntasi_agx_queue_fail(struct ntasi_agx_queue_store *store, uint32_t queue_id,
                         enum ntasi_agx_queue_fault fault);
void ntasi_agx_queue_fail_all(struct ntasi_agx_queue_store *store,
                              enum ntasi_agx_queue_fault fault);

/* Event-channel completion.  Unknown/released slot ownership is STALE and
 * cannot retire work.  A stamp beyond the latest published target faults the
 * owner queue with INVALID_STAMP. */
int ntasi_agx_queue_complete_slot(struct ntasi_agx_queue_store *store, uint8_t event_slot,
                                  uint32_t observed_stamp);

/* Takes the globally oldest ready success/failure outcome, or NOT_FOUND if
 * none is ready.  Taking an outcome is the cleanup boundary after which its
 * output sync records and idle event slot may be reused. */
int ntasi_agx_queue_peek_outcome(
    const struct ntasi_agx_queue_store *store,
    struct ntasi_agx_queue_outcome *outcome);
int ntasi_agx_queue_take_outcome(struct ntasi_agx_queue_store *store,
                                 struct ntasi_agx_queue_outcome *outcome);

#endif /* NTASI_AGX_QUEUE_H */
