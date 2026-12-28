/* SPDX-License-Identifier: MIT */

#include "agx_transport_commit.h"

#include "../../../AppleRtkit/AppleAscCore.h"

#include <string.h>

/* Pinned linux-asahi 030248d39b40, queue/mod.rs:349-389, first publishes all
 * work queues and then irrevocably runs Fragment, Vertex, Compute. Do not
 * replace this with numeric PipeType order (Vertex is enum value zero). */
static const uint8_t transport_pipe_order[NTASI_AGX_TRANSPORT_PIPE_COUNT] = {
    NTASI_AGX_PIPE_FRAGMENT,
    NTASI_AGX_PIPE_VERTEX,
    NTASI_AGX_PIPE_COMPUTE,
};

/* A small deterministic seal makes accidental identity corruption observable
 * independently of the caller-provided comparison performed at each API.
 * It is not intended to be cryptographic. */
static uint32_t seal_mix(uint32_t seal, uint8_t byte)
{
    return (seal ^ byte) * UINT32_C(16777619);
}

static uint32_t operation_token_seal(uint64_t token)
{
    uint32_t seal = UINT32_C(2166136261);
    uint32_t cursor;

    for (cursor = 0; cursor < 8u; cursor++)
        seal = seal_mix(seal, (uint8_t)(token >> (cursor * 8u)));
    return seal;
}

static int validate_operation(
    uint64_t token,
    const struct ntasi_agx_operation_transaction *transaction)
{
    if (token == 0 || transaction == NULL)
        return NTASI_AGX_TRANSPORT_ERR_ARGUMENT;
    if (transaction->token != token ||
        transaction->token_seal != operation_token_seal(token) ||
        transaction->state < NTASI_AGX_OPERATION_PREPARED ||
        transaction->state > NTASI_AGX_OPERATION_RELEASED)
        return NTASI_AGX_TRANSPORT_ERR_STALE;
    return NTASI_AGX_TRANSPORT_OK;
}

int ntasi_agx_operation_prepare(
    uint64_t token, struct ntasi_agx_operation_transaction *transaction)
{
    struct ntasi_agx_operation_transaction next;

    if (token == 0 || transaction == NULL)
        return NTASI_AGX_TRANSPORT_ERR_ARGUMENT;
    memset(&next, 0, sizeof(next));
    next.token = token;
    next.token_seal = operation_token_seal(token);
    next.state = NTASI_AGX_OPERATION_PREPARED;
    *transaction = next;
    return NTASI_AGX_TRANSPORT_OK;
}

int ntasi_agx_operation_commit(
    uint64_t token, const struct ntasi_agx_operation_platform *platform,
    struct ntasi_agx_operation_transaction *transaction)
{
    enum ntasi_agx_transport_send_result result;
    int rc;

    if (platform == NULL || platform->update_pending == NULL ||
        platform->send == NULL)
        return NTASI_AGX_TRANSPORT_ERR_ARGUMENT;
    rc = validate_operation(token, transaction);
    if (rc != NTASI_AGX_TRANSPORT_OK)
        return rc;
    if (transaction->state == NTASI_AGX_OPERATION_FAILED)
        return NTASI_AGX_TRANSPORT_ERR_IRREVERSIBLE;
    if (transaction->state != NTASI_AGX_OPERATION_PREPARED &&
        transaction->state != NTASI_AGX_OPERATION_OWNED)
        return NTASI_AGX_TRANSPORT_ERR_STATE;
    if (transaction->state == NTASI_AGX_OPERATION_PREPARED) {
        if (platform->update_pending(platform->context, 1) != 0)
            return NTASI_AGX_TRANSPORT_ERR_PLATFORM;
        transaction->state = NTASI_AGX_OPERATION_OWNED;
    }
    result = platform->send(
        platform->context, NTASI_AGX_EP_DOORBELL,
        ntasi_agx_msg_doorbell(NTASI_AGX_DOORBELL_KICKFW));
    if (result == NTASI_AGX_TRANSPORT_SEND_ACCEPTED) {
        transaction->state = NTASI_AGX_OPERATION_KICKED;
        return NTASI_AGX_TRANSPORT_OK;
    }
    if (result == NTASI_AGX_TRANSPORT_SEND_PROVABLY_NOT_SENT)
        return NTASI_AGX_TRANSPORT_ERR_PLATFORM;
    transaction->state = NTASI_AGX_OPERATION_FAILED;
    return NTASI_AGX_TRANSPORT_ERR_IRREVERSIBLE;
}

int ntasi_agx_operation_release(
    uint64_t token, const struct ntasi_agx_operation_platform *platform,
    struct ntasi_agx_operation_transaction *transaction)
{
    int rc;

    if (platform == NULL || platform->update_pending == NULL)
        return NTASI_AGX_TRANSPORT_ERR_ARGUMENT;
    rc = validate_operation(token, transaction);
    if (rc != NTASI_AGX_TRANSPORT_OK)
        return rc;
    if (transaction->state == NTASI_AGX_OPERATION_PREPARED) {
        transaction->state = NTASI_AGX_OPERATION_ABORTED;
        return NTASI_AGX_TRANSPORT_OK;
    }
    if (transaction->state != NTASI_AGX_OPERATION_OWNED &&
        transaction->state != NTASI_AGX_OPERATION_KICKED &&
        transaction->state != NTASI_AGX_OPERATION_FAILED)
        return NTASI_AGX_TRANSPORT_ERR_STATE;
    if (platform->update_pending(platform->context, -1) != 0)
        return NTASI_AGX_TRANSPORT_ERR_PLATFORM;
    transaction->state = NTASI_AGX_OPERATION_RELEASED;
    return NTASI_AGX_TRANSPORT_OK;
}
bool ntasi_agx_operation_is_released(
    uint64_t token,
    const struct ntasi_agx_operation_transaction *transaction)
{
    if (validate_operation(token, transaction) != NTASI_AGX_TRANSPORT_OK)
        return false;
    return transaction->state == NTASI_AGX_OPERATION_ABORTED ||
           transaction->state == NTASI_AGX_OPERATION_RELEASED;
}

static uint32_t identity_seal(
    const struct ntasi_agx_transport_identity *identity)
{
    uint32_t seal = UINT32_C(2166136261);
    uint64_t token = identity->token;
    uint32_t queue_id = identity->queue_id;
    uint32_t generation = identity->queue_generation;
    uint32_t cursor;

    for (cursor = 0; cursor < 8u; cursor++)
        seal = seal_mix(seal, (uint8_t)(token >> (cursor * 8u)));
    for (cursor = 0; cursor < 4u; cursor++)
        seal = seal_mix(seal, (uint8_t)(queue_id >> (cursor * 8u)));
    for (cursor = 0; cursor < 4u; cursor++)
        seal = seal_mix(seal, (uint8_t)(generation >> (cursor * 8u)));
    seal = seal_mix(seal, identity->pipe_mask);
    return seal_mix(seal, identity->priority);
}

static bool identity_is_valid(
    const struct ntasi_agx_transport_identity *identity)
{
    return identity != NULL && identity->token != 0 &&
           identity->queue_id != 0 && identity->queue_generation != 0 &&
           identity->pipe_mask != 0 &&
           (identity->pipe_mask & ~NTASI_AGX_TRANSPORT_PIPE_MASK) == 0 &&
           identity->priority < 4u;
}

static bool identity_matches(
    const struct ntasi_agx_transport_identity *left,
    const struct ntasi_agx_transport_identity *right)
{
    return left->token == right->token &&
           left->queue_id == right->queue_id &&
           left->queue_generation == right->queue_generation &&
           left->pipe_mask == right->pipe_mask &&
           left->priority == right->priority;
}

static bool sent_mask_is_prefix(
    const struct ntasi_agx_transport_identity *identity,
    uint8_t sent_pipe_mask)
{
    uint8_t prefix = 0;
    bool gap = false;
    uint32_t cursor;

    for (cursor = 0; cursor < NTASI_AGX_TRANSPORT_PIPE_COUNT; cursor++) {
        uint32_t pipe = transport_pipe_order[cursor];
        uint8_t bit = (uint8_t)(1u << pipe);

        if ((identity->pipe_mask & bit) == 0)
            continue;
        if ((sent_pipe_mask & bit) != 0) {
            if (gap)
                return false;
            prefix |= bit;
        } else {
            gap = true;
        }
    }
    return prefix == sent_pipe_mask;
}

static int validate_transaction(
    const struct ntasi_agx_transport_identity *identity,
    const struct ntasi_agx_transport_transaction *transaction)
{
    uint32_t pipe;

    if (!identity_is_valid(identity) || transaction == NULL)
        return NTASI_AGX_TRANSPORT_ERR_ARGUMENT;
    if (!identity_matches(identity, &transaction->identity) ||
        transaction->identity_seal != identity_seal(identity) ||
        (transaction->sent_pipe_mask & ~identity->pipe_mask) != 0 ||
        (transaction->uncertain_pipe_mask & ~identity->pipe_mask) != 0 ||
        (transaction->sent_pipe_mask & transaction->uncertain_pipe_mask) != 0 ||
        !sent_mask_is_prefix(identity, transaction->sent_pipe_mask))
        return NTASI_AGX_TRANSPORT_ERR_STALE;
    for (pipe = 0; pipe < NTASI_AGX_TRANSPORT_PIPE_COUNT; pipe++) {
        uint64_t expected = 0;

        if ((identity->pipe_mask & (1u << pipe)) != 0) {
            expected = ntasi_agx_msg_doorbell(
                ntasi_agx_doorbell_pipe((uint8_t)pipe,
                                        identity->priority));
        }
        if (transaction->messages[pipe] != expected)
            return NTASI_AGX_TRANSPORT_ERR_STALE;
    }
    return NTASI_AGX_TRANSPORT_OK;
}

enum ntasi_agx_transport_send_result
ntasi_agx_transport_classify_apple_asc_send_result(int asc_result)
{
    if (asc_result == NTASI_ASC_OK)
        return NTASI_AGX_TRANSPORT_SEND_ACCEPTED;
    if (asc_result == NTASI_ASC_ERR_SEND_TIMEOUT)
        return NTASI_AGX_TRANSPORT_SEND_PROVABLY_NOT_SENT;
    return NTASI_AGX_TRANSPORT_SEND_UNKNOWN;
}

int ntasi_agx_transport_prepare(
    const struct ntasi_agx_transport_identity *identity,
    struct ntasi_agx_transport_transaction *transaction)
{
    struct ntasi_agx_transport_transaction next;
    uint32_t pipe;

    if (!identity_is_valid(identity) || transaction == NULL)
        return NTASI_AGX_TRANSPORT_ERR_ARGUMENT;
    memset(&next, 0, sizeof(next));
    next.identity = *identity;
    for (pipe = 0; pipe < NTASI_AGX_TRANSPORT_PIPE_COUNT; pipe++) {
        if ((identity->pipe_mask & (1u << pipe)) == 0)
            continue;
        next.messages[pipe] = ntasi_agx_msg_doorbell(
            ntasi_agx_doorbell_pipe((uint8_t)pipe, identity->priority));
    }
    next.identity_seal = identity_seal(identity);
    next.state = NTASI_AGX_TRANSPORT_PREPARED;
    *transaction = next;
    return NTASI_AGX_TRANSPORT_OK;
}

int ntasi_agx_transport_commit(
    const struct ntasi_agx_transport_identity *identity,
    const struct ntasi_agx_transport_platform *platform,
    struct ntasi_agx_transport_transaction *transaction)
{
    uint32_t cursor;
    int rc;

    if (platform == NULL || platform->send == NULL)
        return NTASI_AGX_TRANSPORT_ERR_ARGUMENT;
    rc = validate_transaction(identity, transaction);
    if (rc != NTASI_AGX_TRANSPORT_OK)
        return rc;
    if (transaction->state == NTASI_AGX_TRANSPORT_FAILED &&
        (transaction->sent_pipe_mask != 0 ||
         transaction->uncertain_pipe_mask != 0))
        return NTASI_AGX_TRANSPORT_ERR_IRREVERSIBLE;
    if (transaction->state != NTASI_AGX_TRANSPORT_PREPARED)
        return NTASI_AGX_TRANSPORT_ERR_STATE;
    for (cursor = 0; cursor < NTASI_AGX_TRANSPORT_PIPE_COUNT; cursor++) {
        uint32_t pipe = transport_pipe_order[cursor];
        uint8_t bit = (uint8_t)(1u << pipe);
        enum ntasi_agx_transport_send_result result;

        if ((identity->pipe_mask & bit) == 0 ||
            (transaction->sent_pipe_mask & bit) != 0)
            continue;
        result = platform->send(platform->context, NTASI_AGX_EP_DOORBELL,
                                transaction->messages[pipe]);
        if (result == NTASI_AGX_TRANSPORT_SEND_ACCEPTED) {
            /* Record visibility immediately after each accepted callback. */
            transaction->sent_pipe_mask |= bit;
            continue;
        }
        if (result == NTASI_AGX_TRANSPORT_SEND_PROVABLY_NOT_SENT) {
            /* AppleAscCore checked FULL before either A2I write. Keep the
             * accepted prefix and resume at this exact pipe on the next
             * commit call. An empty prefix is still fully rollbackable; a
             * non-empty prefix is irreversible but equally retryable. */
            return NTASI_AGX_TRANSPORT_ERR_PLATFORM;
        }
        /* UNKNOWN and every out-of-contract value conservatively mean the
         * current pipe might already be firmware-visible. */
        transaction->uncertain_pipe_mask |= bit;
        transaction->state = NTASI_AGX_TRANSPORT_FAILED;
        return NTASI_AGX_TRANSPORT_ERR_IRREVERSIBLE;
    }
    transaction->state = NTASI_AGX_TRANSPORT_COMMITTED;
    return NTASI_AGX_TRANSPORT_OK;
}

bool ntasi_agx_transport_can_rollback(
    const struct ntasi_agx_transport_identity *identity,
    const struct ntasi_agx_transport_transaction *transaction)
{
    return validate_transaction(identity, transaction) ==
               NTASI_AGX_TRANSPORT_OK &&
           transaction->state == NTASI_AGX_TRANSPORT_PREPARED &&
           transaction->sent_pipe_mask == 0 &&
           transaction->uncertain_pipe_mask == 0;
}

bool ntasi_agx_transport_is_irreversible(
    const struct ntasi_agx_transport_identity *identity,
    const struct ntasi_agx_transport_transaction *transaction)
{
    uint8_t accepted_prefix = 0;
    uint8_t next_bit = 0;
    uint32_t cursor;

    if (validate_transaction(identity, transaction) !=
        NTASI_AGX_TRANSPORT_OK)
        return false;
    if (transaction->state == NTASI_AGX_TRANSPORT_COMMITTED)
        return transaction->sent_pipe_mask == identity->pipe_mask &&
               transaction->uncertain_pipe_mask == 0;
    if (transaction->state == NTASI_AGX_TRANSPORT_PREPARED)
        return transaction->sent_pipe_mask != 0 &&
               sent_mask_is_prefix(identity, transaction->sent_pipe_mask) &&
               transaction->uncertain_pipe_mask == 0;
    if (transaction->state != NTASI_AGX_TRANSPORT_FAILED)
        return false;
    for (cursor = 0; cursor < NTASI_AGX_TRANSPORT_PIPE_COUNT; cursor++) {
        uint32_t pipe = transport_pipe_order[cursor];
        uint8_t bit = (uint8_t)(1u << pipe);

        if ((identity->pipe_mask & bit) == 0)
            continue;
        if ((transaction->sent_pipe_mask & bit) != 0 && next_bit == 0) {
            accepted_prefix |= bit;
            continue;
        }
        if (next_bit == 0)
            next_bit = bit;
    }
    if (transaction->sent_pipe_mask != accepted_prefix || next_bit == 0)
        return false;
    if (transaction->uncertain_pipe_mask != 0)
        return transaction->uncertain_pipe_mask == next_bit;
    return accepted_prefix != 0;
}

int ntasi_agx_transport_abort(
    const struct ntasi_agx_transport_identity *identity,
    struct ntasi_agx_transport_transaction *transaction)
{
    int rc = validate_transaction(identity, transaction);

    if (rc != NTASI_AGX_TRANSPORT_OK)
        return rc;
    if (transaction->sent_pipe_mask != 0 ||
        transaction->uncertain_pipe_mask != 0)
        return NTASI_AGX_TRANSPORT_ERR_IRREVERSIBLE;
    if (transaction->state != NTASI_AGX_TRANSPORT_PREPARED)
        return NTASI_AGX_TRANSPORT_ERR_STATE;
    transaction->state = NTASI_AGX_TRANSPORT_ABORTED;
    return NTASI_AGX_TRANSPORT_OK;
}
