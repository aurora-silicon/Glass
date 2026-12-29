/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_TRANSPORT_COMMIT_H
#define NTASI_AGX_TRANSPORT_COMMIT_H

/* Portable irreversible RTKit work-doorbell transaction boundary. */

#include "agx_cmdstream.h"

#include <stdbool.h>
#include <stdint.h>

#define NTASI_AGX_TRANSPORT_PIPE_COUNT 3u
#define NTASI_AGX_TRANSPORT_PIPE_MASK 0x07u

enum ntasi_agx_transport_status {
    NTASI_AGX_TRANSPORT_OK = 0,
    NTASI_AGX_TRANSPORT_ERR_ARGUMENT = -1,
    NTASI_AGX_TRANSPORT_ERR_STATE = -2,
    NTASI_AGX_TRANSPORT_ERR_STALE = -3,
    NTASI_AGX_TRANSPORT_ERR_PLATFORM = -4,
    NTASI_AGX_TRANSPORT_ERR_IRREVERSIBLE = -5,
};

enum ntasi_agx_transport_state {
    NTASI_AGX_TRANSPORT_EMPTY = 0,
    NTASI_AGX_TRANSPORT_PREPARED = 1,
    NTASI_AGX_TRANSPORT_COMMITTED = 2,
    NTASI_AGX_TRANSPORT_FAILED = 3,
    NTASI_AGX_TRANSPORT_ABORTED = 4,
};

struct ntasi_agx_transport_identity {
    uint64_t token;
    uint32_t queue_id;
    uint32_t queue_generation;
    uint8_t pipe_mask;
    uint8_t priority;
};

/* A transport error is rollback-safe only when the implementation can prove
 * that firmware did not accept the message. Any other result, including an
 * unrecognized callback value, is treated as acceptance uncertainty. */
enum ntasi_agx_transport_send_result {
    NTASI_AGX_TRANSPORT_SEND_ACCEPTED = 0,
    NTASI_AGX_TRANSPORT_SEND_PROVABLY_NOT_SENT = 1,
    NTASI_AGX_TRANSPORT_SEND_UNKNOWN = 2,
};

/* Classify only the direct return value from AppleAscCore's ntasi_asc_send().
 * NTASI_ASC_ERR_SEND_TIMEOUT is source-proven to occur before either A2I
 * mailbox write. A result collapsed by an RTKit wrapper is not a direct ASC
 * result and must never be promoted to PROVABLY_NOT_SENT. */
enum ntasi_agx_transport_send_result
ntasi_agx_transport_classify_apple_asc_send_result(int asc_result);

/* One Asahi operation spans pending_submissions++ / KickFW through terminal
 * multi-pipe completion. The retained transaction makes a pre-write KickFW
 * retry incapable of incrementing twice and keeps the decrement retryable. */
enum ntasi_agx_operation_state {
    NTASI_AGX_OPERATION_EMPTY = 0,
    NTASI_AGX_OPERATION_PREPARED = 1,
    NTASI_AGX_OPERATION_OWNED = 2,
    NTASI_AGX_OPERATION_KICKED = 3,
    NTASI_AGX_OPERATION_FAILED = 4,
    NTASI_AGX_OPERATION_ABORTED = 5,
    NTASI_AGX_OPERATION_RELEASED = 6,
};

struct ntasi_agx_operation_platform {
    void *context;
    int (*update_pending)(void *context, int32_t delta);
    enum ntasi_agx_transport_send_result (*send)(
        void *context, uint8_t endpoint, uint64_t message);
};

struct ntasi_agx_operation_transaction {
    uint64_t token;
    uint32_t token_seal;
    uint8_t state;
};

int ntasi_agx_operation_prepare(
    uint64_t token, struct ntasi_agx_operation_transaction *transaction);
int ntasi_agx_operation_commit(
    uint64_t token, const struct ntasi_agx_operation_platform *platform,
    struct ntasi_agx_operation_transaction *transaction);
int ntasi_agx_operation_release(
    uint64_t token, const struct ntasi_agx_operation_platform *platform,
    struct ntasi_agx_operation_transaction *transaction);
bool ntasi_agx_operation_is_released(
    uint64_t token,
    const struct ntasi_agx_operation_transaction *transaction);

struct ntasi_agx_transport_platform {
    void *context;
    enum ntasi_agx_transport_send_result (*send)(
        void *context, uint8_t endpoint, uint64_t message);
};

struct ntasi_agx_transport_transaction {
    struct ntasi_agx_transport_identity identity;
    uint64_t messages[NTASI_AGX_TRANSPORT_PIPE_COUNT];
    uint32_t identity_seal;
    uint8_t sent_pipe_mask;
    uint8_t uncertain_pipe_mask;
    uint8_t state;
};

/* Prepare exact endpoint-0x21 doorbell messages without any transport I/O.
 * Invalid input leaves *transaction unchanged. */
int ntasi_agx_transport_prepare(
    const struct ntasi_agx_transport_identity *identity,
    struct ntasi_agx_transport_transaction *transaction);

/* Send active pipes in Fragment, Vertex, Compute order, matching the exact
 * multi-pipe commit order in Linux Asahi queue/mod.rs. PROVABLY_NOT_SENT
 * before a mailbox write leaves the transaction PREPARED/retryable. Already
 * accepted pipes form an irreversible prefix and are skipped by the next
 * commit call, so mailbox backpressure between Fragment, Vertex, and Compute
 * never resends an accepted doorbell. UNKNOWN is irreversible even on the
 * first pipe and seals the transaction FAILED. */
int ntasi_agx_transport_commit(
    const struct ntasi_agx_transport_identity *identity,
    const struct ntasi_agx_transport_platform *platform,
    struct ntasi_agx_transport_transaction *transaction);

/* True only for an exact, unmodified PREPARED transaction with no successful
 * transport sends. This is the portable permission for the caller to restore
 * its staged pre-doorbell backing. */
bool ntasi_agx_transport_can_rollback(
    const struct ntasi_agx_transport_identity *identity,
    const struct ntasi_agx_transport_transaction *transaction);

/* True only after at least one exact accepted/uncertain send made staged
 * publication backing irreversible, or after every active send committed.
 * False includes malformed/stale transactions and the zero-send pre-write
 * timeout case. */
bool ntasi_agx_transport_is_irreversible(
    const struct ntasi_agx_transport_identity *identity,
    const struct ntasi_agx_transport_transaction *transaction);

/* Consume a rollback-eligible transaction after the caller restores its
 * staged bytes. This function performs no backing or transport I/O. */
int ntasi_agx_transport_abort(
    const struct ntasi_agx_transport_identity *identity,
    struct ntasi_agx_transport_transaction *transaction);

#endif /* NTASI_AGX_TRANSPORT_COMMIT_H */
