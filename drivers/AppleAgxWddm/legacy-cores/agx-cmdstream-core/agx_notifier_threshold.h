/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_NOTIFIER_THRESHOLD_H
#define NTASI_AGX_NOTIFIER_THRESHOLD_H

/*
 * The notifier threshold -- the value that gates every firmware completion
 * event.
 *
 * WHY THIS IS ITS OWN CORE MODULE. Asahi raises this per job and documents it
 * as the gate: "the notifier threshold is increased, gating firmware events
 * [...] When the number of processed jobs equals the threshold, the firmware
 * signals the complete event to the kernel" (queue/mod.rs:284-330). This
 * driver allocated the 8-byte Threshold buffer, zeroed it at queue create, and
 * NEVER RAISED IT -- so firmware executed every submission, spent real and
 * variable time, and withheld the notification forever. That single omission
 * produced the entire "GPU accepts work and never reports completion"
 * investigation, and every other layer it sent us to check was correct.
 *
 * The arithmetic lives here, in portable code with tests, rather than inline
 * in the submission path, because getting it wrong is SILENT AND SELF-
 * DISGUISING. The threshold is compared against a firmware-side count that
 * only ever rises. Raise it twice for one job and it sits permanently ahead of
 * that count, and firmware goes quiet again -- producing a symptom
 * indistinguishable from the bug this fixes, and costing a full hardware round
 * to tell apart. So the exactly-once property is not a comment here, it is a
 * state machine with a test.
 *
 * THE TRANSACTION. The caller stages a raise before the doorbell, then either
 * completes the submission or rolls it back. A rollback happens only when no
 * doorbell was sent at all, so the raise must be undone exactly -- otherwise
 * the threshold drifts permanently ahead and reproduces the same silence.
 * raise() is idempotent: calling it repeatedly for one transaction (which the
 * submission path does, because its transport commit retries on a full
 * mailbox) applies the increment once and only once.
 *
 * Pure: no OS, no locks, no allocation. The caller owns serialization.
 */

#include <stddef.h>
#include <stdint.h>

/* NTASI_AGX_G14X_THRESHOLD_SIZE -- the buffer's size is part of this
 * module's contract (every entry point refuses a shorter one), so callers
 * get it from here rather than having to know where it lives. */
#include "agx_queue_backing.h"

#define NTASI_AGX_NOTIFIER_THRESHOLD_OK 0
#define NTASI_AGX_NOTIFIER_THRESHOLD_ERR_ARGUMENT (-1)
/* The buffer does not contain what this transaction claims to have added --
 * refuse rather than write a value nobody can justify. */
#define NTASI_AGX_NOTIFIER_THRESHOLD_ERR_STATE (-2)

/* Per-submission staging state. Zero-initialize, or use txn_init(). */
struct ntasi_agx_notifier_threshold_txn {
    /* 1 once this transaction's increment has been applied. THE
     * exactly-once gate: a repeated raise() is a no-op while this is set. */
    uint32_t raised;
    /* Exactly what this transaction added, so restore() subtracts the same
     * amount rather than recomputing it from a source that may have moved. */
    uint32_t amount;
};

void ntasi_agx_notifier_threshold_txn_init(
    struct ntasi_agx_notifier_threshold_txn *txn);

/* Read the live threshold. `threshold` is the 8-byte little-endian buffer
 * firmware reads (NTASI_AGX_G14X_THRESHOLD_SIZE). */

/*
 * Add `count` to the threshold, once per transaction.
 *
 * Returns OK and changes nothing when txn->raised is already set -- that is
 * the retry path, and it is the whole reason this function exists. A count of
 * zero is legal and still claims the transaction, so a later restore() is
 * still correctly a no-op rather than an unbalanced subtract.
 */
int ntasi_agx_notifier_threshold_raise(
    uint8_t *threshold, size_t size, uint32_t count,
    struct ntasi_agx_notifier_threshold_txn *txn);

/*
 * Undo exactly this transaction's increment.
 *
 * Returns OK and changes nothing when the transaction never raised. Refuses
 * with ERR_STATE if the live value is smaller than what this transaction
 * added, which would mean somebody else moved it and the subtraction can no
 * longer be justified.
 */
int ntasi_agx_notifier_threshold_restore(
    uint8_t *threshold, size_t size,
    struct ntasi_agx_notifier_threshold_txn *txn);

#endif /* NTASI_AGX_NOTIFIER_THRESHOLD_H */
