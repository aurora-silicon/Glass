/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DCP_V13_COLOR_H
#define ASI_APPLE_DCP_V13_COLOR_H

/*
 * DCP firmware 13.5 ColorManager block sync for the internal panel.
 *
 * Firmware 13.5 boots with iBoot's Display P3 / sRGB layer-0 colour active:
 * a 64-byte transfer curve in block 0x33 slot 0 and a 64-byte gamut matrix in
 * block 0x32 slot 0.  While those SDR blocks are active the firmware runs a
 * PQ surface through the inherited SDR curve/gamut instead of applying the
 * surface's own PQ EOTF and BT.2020 CSC.  Entering panel EDR therefore means:
 *
 *   1. read the two SDR blocks with A120 (get_block) and keep them;
 *   2. write a PQ EOTF curve (version 1, type 7, all three channels) and the
 *      BT.2020 (D65) -> ICC XYZ (D50) matrix with A119 (set_block);
 *   3. on the way back to SDR, write the saved SDR blocks verbatim.
 *
 * The RPC callback is synchronous and is supplied by the platform.  The tag
 * is natural display order ("A120"/"A119"); the platform's dcpep framing is
 * responsible for the wire byte reversal.  A120 input is 0x5c bytes and its
 * output is 0x1004 bytes (4096-byte data followed by a LE32 status).  A119
 * input is 0x106c bytes (data at +0x54, data_size at +0x1054) and its output
 * is one LE32 status word.  A zero callback return means the transport
 * completed and the output is valid; the in-band status is decoded here.
 *
 * All state is caller-owned and zero-initialised once per device.  The
 * manager never allocates, never uses floating point, and only marshals
 * bytes, so it is safe in kernel context.  It must not be called while the
 * command channel is occupied by another transaction: the RPCs are
 * synchronous, unlike the pushed A407/A408 present path.
 *
 * Error policy is fail closed.  A failed read leaves the hardware alone; a
 * failed write is retried on later calls.  If the matrix write fails after
 * the PQ curve was applied, the manager rolls the curve back to SDR once the
 * failure budget is spent, so the panel is never left with a PQ curve and an
 * SDR gamut.  After ASI_V13_COLOR_MAX_FAILURES the same target is skipped
 * (backoff); changing the target resets the budget.  An empty block
 * is not installed and is left alone.  Any other colour block whose version
 * word is not understood is reported as unsupported and is never
 * overwritten.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* A119/A120 block ABI. */
#define ASI_V13_COLOR_BLOCK_SIZE 0x40u
#define ASI_V13_COLOR_BLOCK_MAX_DATA 0x1000u
#define ASI_V13_COLOR_BLOCK_ARGS_SIZE 0x54u
#define ASI_V13_COLOR_GET_REQUEST_SIZE 0x5cu
#define ASI_V13_COLOR_GET_RESPONSE_SIZE 0x1004u
#define ASI_V13_COLOR_SET_REQUEST_SIZE 0x106cu
#define ASI_V13_COLOR_BLOCK_TYPE_MATRIX 0x32u
#define ASI_V13_COLOR_BLOCK_TYPE_CURVE 0x33u
#define ASI_V13_COLOR_GET_TAG "A120"
#define ASI_V13_COLOR_SET_TAG "A119"

/* Colour block contents. */
#define ASI_V13_COLOR_CURVE_VERSION 1u
#define ASI_V13_COLOR_CURVE_TYPE_PQ_EOTF 7u
#define ASI_V13_COLOR_CURVE_CHANNEL_MASK 7u
#define ASI_V13_COLOR_CURVE_PARAM_COUNT 4u
#define ASI_V13_COLOR_MATRIX_PARAM_COUNT 3u

/* Applied/read bookkeeping bits.  read_mask also uses the high bit to
 * remember an unsupported block version for the life of the state. */
#define ASI_V13_COLOR_CURVE_EDR 0x01u
#define ASI_V13_COLOR_MATRIX_EDR 0x02u
#define ASI_V13_COLOR_READ_UNSUPPORTED 0x80u

#define ASI_V13_COLOR_MAX_FAILURES 3u

enum asi_v13_color_status {
    ASI_V13_COLOR_OK = 0,
    ASI_V13_COLOR_ERR_ARGUMENT = -1,
    ASI_V13_COLOR_ERR_TRANSPORT = -2,
    ASI_V13_COLOR_ERR_FIRMWARE = -3,
    ASI_V13_COLOR_ERR_BACKOFF = -4,
    ASI_V13_COLOR_ERR_UNSUPPORTED = -5,
};

typedef int (*asi_v13_color_rpc)(void *ctx, const char *tag,
                                 const uint8_t *input, uint32_t input_size,
                                 uint8_t *output, uint32_t output_size);

/*
 * Zero-initialise this once per device and keep it alive across calls.
 * sdr_curve/sdr_matrix hold the exact 64-byte SDR blocks read before the
 * first EDR entry; applied records which EDR blocks are currently written.
 */
struct asi_v13_color_state {
    /* Serialized by the command owner; never spend 4 KiB of kernel stack
     * while pumping nested firmware callbacks. */
    union asi_v13_color_scratch {
        uint64_t align;
        uint8_t bytes[ASI_V13_COLOR_SET_REQUEST_SIZE];
    } scratch;
    uint8_t sdr_curve[ASI_V13_COLOR_BLOCK_SIZE];
    uint8_t sdr_matrix[ASI_V13_COLOR_BLOCK_SIZE];
    uint8_t applied;
    uint8_t read_mask;
    uint8_t fail_count;
    bool saved;
    bool has_curve;
    bool has_matrix;
    bool requested_valid;
    bool requested_pq;
};

/*
 * Set the panel's ColorManager layer-0 blocks for @pq.
 *
 * 0 means the requested state is in effect (or there is nothing safe to
 * change).  Any other value means the caller should keep presenting SDR /
 * BGRA and retry on a later opportunity.
 */
static inline int asi_v13_color_set(struct asi_v13_color_state *state, bool pq,
                                    asi_v13_color_rpc rpc, void *ctx);

/* ------------------------------------------------------------------------- */

static inline uint32_t asi_v13_color_get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void asi_v13_color_put_le32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static inline void asi_v13_color_put_le64(uint8_t *p, uint64_t value)
{
    asi_v13_color_put_le32(p, (uint32_t)value);
    asi_v13_color_put_le32(p + 4u, (uint32_t)(value >> 32));
}

/* ITU-R BT.2020 (D65) -> ICC XYZ (D50) with Bradford adaptation, row-major
 * IEEE-754 binary32 words.  Firmware composes this with the inherited
 * XYZ(D50) -> Display P3 matrix, yielding BT.2020 -> Display P3. */
static const uint32_t asi_v13_color_bt2020_to_xyz_d50[9] = {
    0x3f2c6933u, 0x3e29a5b6u, 0x3e000cbeu,
    0x3e8edeabu, 0x3f2ce360u, 0x3d3ad49du,
    0xbafd6cebu, 0x3cf59e98u, 0x3f4bfe67u,
};


_Static_assert(ASI_V13_COLOR_GET_REQUEST_SIZE +
                       ASI_V13_COLOR_GET_RESPONSE_SIZE <=
                   ASI_V13_COLOR_SET_REQUEST_SIZE,
               "A120 request and response fit the shared block scratch");
_Static_assert(ASI_V13_COLOR_BLOCK_ARGS_SIZE + 8u ==
                   ASI_V13_COLOR_GET_REQUEST_SIZE,
               "A120 request is block args plus data_size");

static inline bool asi_v13_color_matrix_is_bt2020(const uint8_t *data)
{
    uint32_t i;

    for (i = 0u; i < 9u; i++) {
        if (asi_v13_color_get_le32(data + 16u + i * 4u) !=
            asi_v13_color_bt2020_to_xyz_d50[i])
            return false;
    }
    return true;
}

static inline bool asi_v13_color_block_is_empty(const uint8_t *data)
{
    uint32_t i;

    for (i = 0u; i < ASI_V13_COLOR_BLOCK_SIZE; i++) {
        if (data[i] != 0u)
            return false;
    }
    return true;
}

static inline void asi_v13_color_fill_args(uint8_t *request,
                                           uint32_t block_type)
{
    memset(request, 0, ASI_V13_COLOR_BLOCK_ARGS_SIZE);
    asi_v13_color_put_le32(request + 0x08u, block_type);
    if (block_type == ASI_V13_COLOR_BLOCK_TYPE_CURVE) {
        asi_v13_color_put_le64(request + 0x20u,
                               ASI_V13_COLOR_CURVE_CHANNEL_MASK);
        asi_v13_color_put_le32(request + 0x50u,
                               ASI_V13_COLOR_CURVE_PARAM_COUNT);
    } else {
        asi_v13_color_put_le32(request + 0x50u,
                               ASI_V13_COLOR_MATRIX_PARAM_COUNT);
    }
}

static inline int asi_v13_color_read_block(
    union asi_v13_color_scratch *scratch, uint32_t block_type,
    uint8_t data[ASI_V13_COLOR_BLOCK_SIZE], asi_v13_color_rpc rpc, void *ctx)
{
    uint8_t *response;
    uint32_t status;
    int result;

    memset(scratch->bytes, 0, ASI_V13_COLOR_GET_REQUEST_SIZE);
    asi_v13_color_fill_args(scratch->bytes, block_type);
    asi_v13_color_put_le64(scratch->bytes + ASI_V13_COLOR_BLOCK_ARGS_SIZE,
                           ASI_V13_COLOR_BLOCK_SIZE);
    response = scratch->bytes + ASI_V13_COLOR_GET_REQUEST_SIZE;
    result = rpc(ctx, ASI_V13_COLOR_GET_TAG, scratch->bytes,
                 ASI_V13_COLOR_GET_REQUEST_SIZE, response,
                 ASI_V13_COLOR_GET_RESPONSE_SIZE);
    if (result != 0)
        return ASI_V13_COLOR_ERR_TRANSPORT;
    status =
        asi_v13_color_get_le32(response + ASI_V13_COLOR_BLOCK_MAX_DATA);
    if (status != 0u)
        return ASI_V13_COLOR_ERR_FIRMWARE;
    memcpy(data, response, ASI_V13_COLOR_BLOCK_SIZE);
    return ASI_V13_COLOR_OK;
}

static inline int asi_v13_color_write_block(
    union asi_v13_color_scratch *scratch, uint32_t block_type,
    const uint8_t data[ASI_V13_COLOR_BLOCK_SIZE], asi_v13_color_rpc rpc,
    void *ctx)
{
    uint32_t status = 0u;
    int result;

    memset(scratch->bytes, 0, ASI_V13_COLOR_SET_REQUEST_SIZE);
    asi_v13_color_fill_args(scratch->bytes, block_type);
    memcpy(scratch->bytes + ASI_V13_COLOR_BLOCK_ARGS_SIZE, data,
           ASI_V13_COLOR_BLOCK_SIZE);
    asi_v13_color_put_le64(scratch->bytes + 0x1054u,
                           ASI_V13_COLOR_BLOCK_SIZE);
    result = rpc(ctx, ASI_V13_COLOR_SET_TAG, scratch->bytes,
                 ASI_V13_COLOR_SET_REQUEST_SIZE, (uint8_t *)&status, 4u);
    if (result != 0)
        return ASI_V13_COLOR_ERR_TRANSPORT;
    if (status != 0u)
        return ASI_V13_COLOR_ERR_FIRMWARE;
    return ASI_V13_COLOR_OK;
}

static inline void asi_v13_color_make_pq_curve(
    uint8_t data[ASI_V13_COLOR_BLOCK_SIZE])
{
    memset(data, 0, ASI_V13_COLOR_BLOCK_SIZE);
    asi_v13_color_put_le32(data, ASI_V13_COLOR_CURVE_VERSION);
    asi_v13_color_put_le32(data + 8u, ASI_V13_COLOR_CURVE_TYPE_PQ_EOTF);
}

static inline void asi_v13_color_make_bt2020(
    uint8_t data[ASI_V13_COLOR_BLOCK_SIZE])
{
    uint32_t i;

    memset(data, 0, ASI_V13_COLOR_BLOCK_SIZE);
    asi_v13_color_put_le32(data, ASI_V13_COLOR_CURVE_VERSION);
    for (i = 0u; i < 9u; i++) {
        asi_v13_color_put_le32(data + 16u + i * 4u,
                               asi_v13_color_bt2020_to_xyz_d50[i]);
    }
}

static inline void asi_v13_color_count_failure(
    struct asi_v13_color_state *state)
{
    if (state->fail_count < UINT8_MAX)
        state->fail_count++;
}

static inline void asi_v13_color_note_success(
    struct asi_v13_color_state *state)
{
    if (state->fail_count < ASI_V13_COLOR_MAX_FAILURES)
        state->fail_count = 0u;
}

static inline int asi_v13_color_set(struct asi_v13_color_state *state, bool pq,
                                    asi_v13_color_rpc rpc, void *ctx)
{
    uint8_t pq_data[ASI_V13_COLOR_BLOCK_SIZE];
    uint8_t available;
    uint8_t want;
    uint8_t dirty;
    uint8_t bit;
    int result;

    if (state == NULL || rpc == NULL)
        return ASI_V13_COLOR_ERR_ARGUMENT;

    /* A new target is a new attempt budget. */
    if (!state->requested_valid || state->requested_pq != pq) {
        state->requested_valid = true;
        state->requested_pq = pq;
        state->fail_count = 0u;
    }

    if (pq) {
        if (state->fail_count >= ASI_V13_COLOR_MAX_FAILURES)
            return ASI_V13_COLOR_ERR_BACKOFF;

        if (!state->saved) {
            if ((state->read_mask & ASI_V13_COLOR_CURVE_EDR) == 0u) {
                result = asi_v13_color_read_block(
                    &state->scratch, ASI_V13_COLOR_BLOCK_TYPE_CURVE,
                    state->sdr_curve, rpc, ctx);
                if (result != ASI_V13_COLOR_OK) {
                    asi_v13_color_count_failure(state);
                    return result;
                }
                state->read_mask =
                    (uint8_t)(state->read_mask | ASI_V13_COLOR_CURVE_EDR);
                if (asi_v13_color_block_is_empty(state->sdr_curve)) {
                    /* Nothing installed: the surface's own PQ and BT.2020
                     * tags already apply, and there is nothing to restore. */
                } else if (asi_v13_color_get_le32(state->sdr_curve) !=
                           ASI_V13_COLOR_CURVE_VERSION) {
                    state->read_mask = (uint8_t)(
                        state->read_mask | ASI_V13_COLOR_READ_UNSUPPORTED);
                } else {
                    uint32_t type =
                        asi_v13_color_get_le32(state->sdr_curve + 8u);

                    /* Type 0 means no inherited curve; type 7 is already
                     * the PQ EOTF.  Neither is an SDR block to restore. */
                    if (type != 0u &&
                        type != ASI_V13_COLOR_CURVE_TYPE_PQ_EOTF)
                        state->has_curve = true;
                }
                asi_v13_color_note_success(state);
            }

            if ((state->read_mask & ASI_V13_COLOR_MATRIX_EDR) == 0u) {
                result = asi_v13_color_read_block(
                    &state->scratch, ASI_V13_COLOR_BLOCK_TYPE_MATRIX,
                    state->sdr_matrix, rpc, ctx);
                if (result != ASI_V13_COLOR_OK) {
                    asi_v13_color_count_failure(state);
                    return result;
                }
                state->read_mask =
                    (uint8_t)(state->read_mask | ASI_V13_COLOR_MATRIX_EDR);
                if (asi_v13_color_block_is_empty(state->sdr_matrix)) {
                    /* Nothing installed: the surface's own PQ and BT.2020
                     * tags already apply, and there is nothing to restore. */
                } else if (asi_v13_color_get_le32(state->sdr_matrix) !=
                           ASI_V13_COLOR_CURVE_VERSION) {
                    state->read_mask = (uint8_t)(
                        state->read_mask | ASI_V13_COLOR_READ_UNSUPPORTED);
                } else if (!asi_v13_color_matrix_is_bt2020(
                               state->sdr_matrix)) {
                    state->has_matrix = true;
                }
                asi_v13_color_note_success(state);
            }
            state->saved = true;
        }

        if ((state->read_mask & ASI_V13_COLOR_READ_UNSUPPORTED) != 0u)
            return ASI_V13_COLOR_ERR_UNSUPPORTED;
    }

    for (;;) {
        available = (uint8_t)((state->has_curve
                                   ? ASI_V13_COLOR_CURVE_EDR
                                   : 0u) |
                              (state->has_matrix
                                   ? ASI_V13_COLOR_MATRIX_EDR
                                   : 0u));
        want = (uint8_t)(pq ? available : 0u);
        dirty = (uint8_t)((state->applied ^ want) & available);
        if (dirty == 0u)
            return ASI_V13_COLOR_OK;

        bit = (uint8_t)((dirty & ASI_V13_COLOR_CURVE_EDR) != 0u
                            ? ASI_V13_COLOR_CURVE_EDR
                            : ASI_V13_COLOR_MATRIX_EDR);
        if (pq) {
            if (bit == ASI_V13_COLOR_CURVE_EDR) {
                asi_v13_color_make_pq_curve(pq_data);
                result = asi_v13_color_write_block(
                    &state->scratch, ASI_V13_COLOR_BLOCK_TYPE_CURVE, pq_data, rpc,
                    ctx);
            } else {
                asi_v13_color_make_bt2020(pq_data);
                result = asi_v13_color_write_block(
                    &state->scratch, ASI_V13_COLOR_BLOCK_TYPE_MATRIX, pq_data, rpc,
                    ctx);
            }
        } else {
            result = asi_v13_color_write_block(
                &state->scratch,
                bit == ASI_V13_COLOR_CURVE_EDR
                    ? ASI_V13_COLOR_BLOCK_TYPE_CURVE
                    : ASI_V13_COLOR_BLOCK_TYPE_MATRIX,
                bit == ASI_V13_COLOR_CURVE_EDR ? state->sdr_curve
                                               : state->sdr_matrix,
                rpc, ctx);
        }

        if (result != ASI_V13_COLOR_OK) {
            asi_v13_color_count_failure(state);

            /*
             * The curve reached the panel but the gamut did not.  Once the
             * matrix has exhausted the budget, put the saved SDR curve back
             * rather than leave PQ transfer with SDR primaries.
             */
            if (pq && bit == ASI_V13_COLOR_MATRIX_EDR &&
                (state->applied & ASI_V13_COLOR_CURVE_EDR) != 0u &&
                state->fail_count == ASI_V13_COLOR_MAX_FAILURES) {
                int rollback = asi_v13_color_write_block(
                    &state->scratch, ASI_V13_COLOR_BLOCK_TYPE_CURVE,
                    state->sdr_curve, rpc, ctx);

                if (rollback == ASI_V13_COLOR_OK) {
                    state->applied = (uint8_t)(
                        state->applied & ~ASI_V13_COLOR_CURVE_EDR);
                } else {
                    /* Do not loop on a failing rollback. */
                    asi_v13_color_count_failure(state);
                }
            }
            return result;
        }

        if (pq)
            state->applied = (uint8_t)(state->applied | bit);
        else
            state->applied = (uint8_t)(state->applied & ~bit);
        asi_v13_color_note_success(state);
    }
}

#endif /* ASI_APPLE_DCP_V13_COLOR_H */
