/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_CHANNEL_PUBLISH_H
#define NTASI_AGX_CHANNEL_PUBLISH_H

/*
 * Reversible CPU-byte transaction for one firmware pipe-channel message.
 * The ring-full rule and entry-before-release-wptr ordering are pinned to
 * Linux Asahi `drivers/gpu/drm/asahi/channel.rs` TxChannel::put and
 * `fw/channels.rs` ChannelState.  State offsets, 0x100-entry geometry, and
 * TA/3D/CL catalog order are independently pinned to m1n1
 * `proxyclient/m1n1/fw/agx/channels.py`.
 *
 * This is deliberately below the platform cache/MMIO layer.  It can stage
 * an exact RunCmdQueue message, then advance the shared channel write pointer,
 * but it never flushes a cache, issues a barrier, or rings an RTKit doorbell.
 */

#include "agx_cmdstream.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NTASI_AGX_CHANNEL_PUBLISH_MAX_MESSAGE_SIZE 0x40u
#define NTASI_AGX_CHANNEL_PUBLISH_PIPE_COUNT 3u
#define NTASI_AGX_CHANNEL_PUBLISH_PRIORITY_COUNT 4u

enum ntasi_agx_channel_publish_status {
    NTASI_AGX_CHANNEL_PUBLISH_OK = 0,
    NTASI_AGX_CHANNEL_PUBLISH_ERR_ARGUMENT = -1,
    NTASI_AGX_CHANNEL_PUBLISH_ERR_GEOMETRY = -2,
    NTASI_AGX_CHANNEL_PUBLISH_ERR_FULL = -3,
    NTASI_AGX_CHANNEL_PUBLISH_ERR_STALE = -4,
    NTASI_AGX_CHANNEL_PUBLISH_ERR_STATE = -5,
    NTASI_AGX_CHANNEL_PUBLISH_ERR_PACK = -6,
};

struct ntasi_agx_channel_publish_buffer {
    uint8_t *data;
    size_t size;
    uint64_t dva;
};

/* `channel` is one of TA0..CL3.  The transaction verifies it equals
 * priority * 3 + pipe, the source-pinned channel catalog ordering. */
struct ntasi_agx_pipe_channel_live {
    struct ntasi_agx_channel_publish_buffer ring;
    struct ntasi_agx_channel_publish_buffer state;
    unsigned int channel;
};

/* Exact logical-submission identity and RunCmdQueue payload inputs. */
struct ntasi_agx_run_cmdqueue_publication {
    uint64_t token;
    uint32_t queue_id;
    uint32_t queue_generation;
    uint8_t pipe;
    uint8_t priority;
    uint16_t reserved;
    uint64_t cmdqueue_dva;
    uint32_t head;
    uint32_t event_number;
    bool new_queue;
};

struct ntasi_agx_channel_publish_transaction {
    uint64_t token;
    uint64_t cmdqueue_dva;
    uint64_t ring_dva;
    uint64_t state_dva;
    uintptr_t ring_cpu;
    uintptr_t state_cpu;
    size_t ring_size;
    size_t state_size;
    uint64_t entry_offset;
    uint32_t queue_id;
    uint32_t queue_generation;
    uint32_t head;
    uint32_t event_number;
    uint32_t ring_count;
    uint32_t message_size;
    uint32_t before_rptr;
    uint32_t before_wptr;
    uint32_t after_wptr;
    unsigned int channel;
    struct ntasi_agx_ver version;
    uint8_t pipe;
    uint8_t priority;
    uint8_t new_queue;
    uint8_t state;
    uint8_t before_message[NTASI_AGX_CHANNEL_PUBLISH_MAX_MESSAGE_SIZE];
    uint8_t after_message[NTASI_AGX_CHANNEL_PUBLISH_MAX_MESSAGE_SIZE];
};

/*
 * prepare: snapshots a free TX-ring slot and changes no backing bytes.
 * write: writes only the packed ring entry; the channel wptr is unchanged.
 * advance: after the caller has flushed the cached ring and issued a release
 *          barrier, atomically writes only the shared channel wptr.
 * rollback: before any doorbell/firmware consumption, restores the exact
 *           prior entry and wptr from either written or advanced state.
 * commit: relinquishes an advanced transaction after the platform crosses
 *         its non-rollback firmware-publication boundary.
 * abort: relinquishes a prepared transaction without touching backing.
 *
 * Every mutating operation first revalidates host wptr, bounded forward
 * firmware-rptr progress, backing CPU/DVA identity, sizes, version, channel,
 * and the packed message.  These functions perform no cache maintenance,
 * memory barrier, MMIO, RTKit send, or doorbell operation.
 */
int ntasi_agx_channel_publish_prepare(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_run_cmdqueue_publication *publication,
    const struct ntasi_agx_pipe_channel_live *live,
    struct ntasi_agx_channel_publish_transaction *transaction);
int ntasi_agx_channel_publish_write(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_run_cmdqueue_publication *publication,
    struct ntasi_agx_pipe_channel_live *live,
    struct ntasi_agx_channel_publish_transaction *transaction);
int ntasi_agx_channel_publish_advance(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_run_cmdqueue_publication *publication,
    struct ntasi_agx_pipe_channel_live *live,
    struct ntasi_agx_channel_publish_transaction *transaction);
int ntasi_agx_channel_publish_rollback(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_run_cmdqueue_publication *publication,
    struct ntasi_agx_pipe_channel_live *live,
    struct ntasi_agx_channel_publish_transaction *transaction);
int ntasi_agx_channel_publish_commit(
    struct ntasi_agx_channel_publish_transaction *transaction);
int ntasi_agx_channel_publish_abort(
    struct ntasi_agx_channel_publish_transaction *transaction);

#endif /* NTASI_AGX_CHANNEL_PUBLISH_H */
