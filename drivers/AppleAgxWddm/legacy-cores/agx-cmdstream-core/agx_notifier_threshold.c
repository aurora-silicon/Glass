/* SPDX-License-Identifier: MIT */
#include "agx_notifier_threshold.h"

static uint64_t get_u64le(const uint8_t *p)
{
    return (uint64_t)p[0] | ((uint64_t)p[1] << 8) | ((uint64_t)p[2] << 16) |
           ((uint64_t)p[3] << 24) | ((uint64_t)p[4] << 32) |
           ((uint64_t)p[5] << 40) | ((uint64_t)p[6] << 48) |
           ((uint64_t)p[7] << 56);
}

static void put_u64le(uint8_t *p, uint64_t value)
{
    volatile uint8_t *bytes = p;

    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8);
    bytes[2] = (uint8_t)(value >> 16);
    bytes[3] = (uint8_t)(value >> 24);
    bytes[4] = (uint8_t)(value >> 32);
    bytes[5] = (uint8_t)(value >> 40);
    bytes[6] = (uint8_t)(value >> 48);
    bytes[7] = (uint8_t)(value >> 56);
}

void ntasi_agx_notifier_threshold_txn_init(
    struct ntasi_agx_notifier_threshold_txn *txn)
{
    if (txn == NULL)
        return;
    txn->raised = 0;
    txn->amount = 0;
}
int ntasi_agx_notifier_threshold_raise(
    uint8_t *threshold, size_t size, uint32_t count,
    struct ntasi_agx_notifier_threshold_txn *txn)
{
    uint64_t current;

    if (threshold == NULL || txn == NULL ||
        size < NTASI_AGX_G14X_THRESHOLD_SIZE)
        return NTASI_AGX_NOTIFIER_THRESHOLD_ERR_ARGUMENT;

    /*
     * THE RETRY GATE. The submission path calls its transport commit in a
     * loop, re-entering on a full mailbox, and a second increment here would
     * push the threshold permanently past the firmware-side count and silence
     * completions exactly as the unfixed bug did. Claim the transaction once.
     */
    if (txn->raised)
        return NTASI_AGX_NOTIFIER_THRESHOLD_OK;

    current = get_u64le(threshold);
    /* Refuse to wrap rather than write a threshold firmware can never reach. */
    if (current > UINT64_MAX - (uint64_t)count)
        return NTASI_AGX_NOTIFIER_THRESHOLD_ERR_STATE;

    put_u64le(threshold, current + (uint64_t)count);
    txn->raised = 1;
    txn->amount = count;
    return NTASI_AGX_NOTIFIER_THRESHOLD_OK;
}

int ntasi_agx_notifier_threshold_restore(
    uint8_t *threshold, size_t size,
    struct ntasi_agx_notifier_threshold_txn *txn)
{
    uint64_t current;

    if (txn == NULL)
        return NTASI_AGX_NOTIFIER_THRESHOLD_ERR_ARGUMENT;

    /* Never raised: nothing to undo, and an unbalanced subtract here would
     * be the same permanent drift with the opposite sign. Checked BEFORE the
     * buffer, so a rollback of a submission that failed before it ever
     * resolved the threshold mapping is a clean no-op rather than an
     * argument error the caller would have to special-case. */
    if (!txn->raised)
        return NTASI_AGX_NOTIFIER_THRESHOLD_OK;

    if (threshold == NULL || size < NTASI_AGX_G14X_THRESHOLD_SIZE)
        return NTASI_AGX_NOTIFIER_THRESHOLD_ERR_ARGUMENT;

    current = get_u64le(threshold);
    if (current < (uint64_t)txn->amount)
        return NTASI_AGX_NOTIFIER_THRESHOLD_ERR_STATE;

    put_u64le(threshold, current - (uint64_t)txn->amount);
    txn->raised = 0;
    txn->amount = 0;
    return NTASI_AGX_NOTIFIER_THRESHOLD_OK;
}
