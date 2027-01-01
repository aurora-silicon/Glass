/* SPDX-License-Identifier: MIT */
/*
 * AppleMesaBioCore.h — portable core for the Apple Touch ID (Mesa) WBDI driver.
 *
 * Everything in this file is plain C11 with no NT, WDF or WinBio dependency, so
 * it is exercised by tests/AppleMesaBioCoreTests.c on the build host. It holds
 * the three pieces of real logic in an ADVANCED-mode biometric driver:
 *
 *   1. the capture-result blob   — the opaque payload that crosses
 *                                  driver -> sensor adapter -> engine adapter,
 *   2. the enrollment index      — {Windows SID, finger} -> {SEP faction, slot},
 *   3. the enrollment session    — the multi-capture state machine.
 *
 * Why an index at all, when the SEP stores the templates? Because WinBio speaks
 * WINBIO_IDENTITY (a SID) and the SEP speaks "faction + finger slot". Nothing
 * else can bridge those two namespaces: the template never leaves the enclave,
 * so the only thing we can persist on the Windows side is the mapping. This is
 * exactly how every match-on-chip fingerprint reader ships; the mapping is not
 * secret material, and a tampered mapping can only mis-attribute a match the
 * SEP already made, never manufacture one.
 *
 * The index deliberately lives in the DRIVER, not in the storage adapter DLL:
 *   - adapters get unloaded/reloaded by WbioSrvc and run per-session; the
 *     device outlives them,
 *   - it is the natural place to later back the map with SEP xART storage
 *     (endpoint 0x13) once that is wired, and
 *   - it keeps the three adapter DLLs stateless shims, which is what makes the
 *     stub-backend bring-up (no SEP at all) representative of the real thing.
 */
#ifndef APPLE_MESA_BIO_CORE_H
#define APPLE_MESA_BIO_CORE_H

#include <stddef.h>
#include <stdint.h>

/* ------------------------------------------------------------------ */
/* limits                                                              */
/* ------------------------------------------------------------------ */

/* Touch ID stores at most 5 fingerprints (matches SBIO_MAX_FINGERS in
 * ../../../touchid/sbio/sbio_client.h). The SEP enforces this itself; we mirror
 * it so enrollment fails early with a clean WinBio error instead of at commit. */
#define MESA_BIO_MAX_SLOTS        5

/* Distinct {SID, finger} records. Bounded by MAX_SLOTS today (one slot per
 * record), but kept separate: a future multi-faction SEP could hold two users'
 * five-finger sets. */
#define MESA_BIO_MAX_RECORDS      16

/* SECURITY_MAX_SID_SIZE = 68. Hardcoded rather than pulled from ntifs.h so this
 * file stays host-buildable; a static assert in the driver pins the two. */
#define MESA_BIO_MAX_SID_BYTES    68

/* Sub-captures the SEP wants before a template is complete. TODO_RE: the real
 * number comes out of the SBIO trace (macOS shows ~8-15 touches in the Settings
 * UI, but the UI count is not the SEP's count). Until then the driver treats
 * this as a tunable and the SEP backend overrides it from the enclave's own
 * "captures remaining" field. */
#define MESA_BIO_ENROLL_CAPTURES  8

/* Wire version of the capture-result blob. Bump on any layout change: the
 * adapters refuse a blob they do not recognise, which turns a driver/adapter
 * version skew into a clean WINBIO error rather than a misread verdict. */
#define MESA_BIO_RESULT_MAGIC     0x4F49424Du   /* 'MBIO' little-endian */
#define MESA_BIO_RESULT_VERSION   1u
#define MESA_BIO_RESULT_SIZE      24u

#define MESA_BIO_SLOT_NONE        0xFFu
#define MESA_BIO_FACTION_DEFAULT  0x00u         /* = SBIO_FAC_USER1 */

/*
 * captures_left sentinel. 0 has to mean "the enclave is done", so a backend
 * that cannot report enrollment progress (the stub before SBIO tracing, or a
 * SEP whose progress field turns out to live somewhere else) must say UNKNOWN
 * rather than 0 — otherwise a single touch would complete an enrollment.
 */
#define MESA_BIO_CAPTURES_UNKNOWN 0xFFFFFFFFu

/* ------------------------------------------------------------------ */
/* status codes                                                        */
/* ------------------------------------------------------------------ */

typedef enum {
    MESA_BIO_OK          =  0,
    MESA_BIO_EINVAL      = -1,
    MESA_BIO_ENOSPC      = -2,   /* no free SEP slot / index full           */
    MESA_BIO_ENOENT      = -3,   /* no such record                          */
    MESA_BIO_EEXIST      = -4,   /* this SID already enrolled this finger   */
    MESA_BIO_EBUSY       = -5,   /* enrollment already in flight            */
    MESA_BIO_EBADMSG     = -6    /* malformed / wrong-version result blob   */
} mesa_bio_status_t;

/* What the SEP said about one touch. Mirrors the SBIO_RESULT_* codes in
 * ../../../touchid/include/sep_proto.h, which are themselves TODO_RE — the
 * backend translates, so only the backend changes when the trace lands. */
typedef enum {
    MESA_BIO_VERDICT_NO_MATCH = 0,
    MESA_BIO_VERDICT_MATCH    = 1,
    MESA_BIO_VERDICT_RETRY    = 2,   /* bad touch; capture again            */
    MESA_BIO_VERDICT_LOCKOUT  = 3,   /* too many failures; password required */
    MESA_BIO_VERDICT_ERROR    = 4
} mesa_bio_verdict_t;

/*
 * Reject detail. Values are chosen to equal the WINBIO_ANSI_381_FP_* constants
 * so the sensor adapter can hand them to WinBio unmodified; the driver must not
 * include winbio_types.h, hence the local copy. A static assert in the adapter
 * pins each one against the real header.
 */
#define MESA_BIO_REJECT_NONE         0u
#define MESA_BIO_REJECT_TOO_HIGH     1u
#define MESA_BIO_REJECT_TOO_LOW      2u
#define MESA_BIO_REJECT_TOO_LEFT     3u
#define MESA_BIO_REJECT_TOO_RIGHT    4u
#define MESA_BIO_REJECT_TOO_FAST     5u
#define MESA_BIO_REJECT_TOO_SLOW     6u
#define MESA_BIO_REJECT_POOR_QUALITY 7u
#define MESA_BIO_REJECT_TOO_SKEWED   8u
#define MESA_BIO_REJECT_TOO_SHORT    9u
#define MESA_BIO_REJECT_MERGE_FAIL  10u

/* ------------------------------------------------------------------ */
/* 1. capture-result blob                                              */
/* ------------------------------------------------------------------ */
/*
 * In WINBIO_SENSOR_ADVANCED_MODE the driver does not return an image or a
 * feature set — matching already happened, inside the SEP. What crosses the
 * WBDI boundary is this verdict record, carried in WINBIO_CAPTURE_DATA's
 * CaptureData[] and forwarded verbatim to the engine adapter, which decodes it
 * in VerifyFeatureSet/IdentifyFeatureSet.
 *
 * Layout is fixed little-endian, not a struct memcpy: the driver is ARM64
 * kernel and the adapters are ARM64 user mode today, but this blob is the one
 * thing that crosses a signed/unsigned, packed/aligned trust boundary, so it
 * gets an explicit codec.
 *
 *   off  size  field
 *    0    4    magic  = MESA_BIO_RESULT_MAGIC
 *    4    2    version
 *    6    1    verdict           (mesa_bio_verdict_t)
 *    7    1    reject_detail     (MESA_BIO_REJECT_*)
 *    8    1    slot              (matched SEP slot, or MESA_BIO_SLOT_NONE)
 *    9    1    faction           (SEP per-user template set)
 *   10    2    reserved (0)
 *   12    4    sequence          (per-open counter; detects a stale blob)
 *   16    4    lockout_ms        (0 unless verdict == LOCKOUT)
 *   20    4    captures_left     (enrollment only; 0 = complete,
 *                                MESA_BIO_CAPTURES_UNKNOWN = not reported)
 */
typedef struct mesa_bio_result {
    mesa_bio_verdict_t verdict;
    uint8_t            reject_detail;
    uint8_t            slot;
    uint8_t            faction;
    uint32_t           sequence;
    uint32_t           lockout_ms;
    uint32_t           captures_left;
} mesa_bio_result_t;

/* Returns MESA_BIO_RESULT_SIZE on success, or a negative mesa_bio_status_t. */
int mesa_bio_result_encode(const mesa_bio_result_t *r, uint8_t *out, size_t out_len);

/* Validates magic, version and length before touching any field. */
int mesa_bio_result_decode(const uint8_t *in, size_t in_len, mesa_bio_result_t *out);

/* ------------------------------------------------------------------ */
/* 2. enrollment index                                                 */
/* ------------------------------------------------------------------ */

typedef struct mesa_bio_record {
    uint8_t  sid[MESA_BIO_MAX_SID_BYTES];
    uint8_t  sid_len;
    uint8_t  faction;
    uint8_t  slot;
    uint8_t  in_use;
    uint32_t subfactor;    /* WINBIO_BIOMETRIC_SUBTYPE — ANSI 381 finger pos */
} mesa_bio_record_t;

typedef struct mesa_bio_index {
    mesa_bio_record_t records[MESA_BIO_MAX_RECORDS];
    uint32_t          generation;   /* bumped on every mutation; persistence key */
} mesa_bio_index_t;

void mesa_bio_index_init(mesa_bio_index_t *ix);

/* Number of live records. */
size_t mesa_bio_index_count(const mesa_bio_index_t *ix);

/* Lowest SEP slot not referenced by any record, or MESA_BIO_SLOT_NONE. */
uint8_t mesa_bio_index_free_slot(const mesa_bio_index_t *ix, uint8_t faction);

/* Exact {SID, subfactor} lookup. Returns NULL when absent. */
const mesa_bio_record_t *mesa_bio_index_find(const mesa_bio_index_t *ix,
                                             const uint8_t *sid, size_t sid_len,
                                             uint32_t subfactor);

/* Reverse lookup: which identity owns the slot the SEP just matched. */
const mesa_bio_record_t *mesa_bio_index_find_slot(const mesa_bio_index_t *ix,
                                                  uint8_t faction, uint8_t slot);

int mesa_bio_index_add(mesa_bio_index_t *ix, const uint8_t *sid, size_t sid_len,
                       uint32_t subfactor, uint8_t faction, uint8_t slot);

int mesa_bio_index_remove(mesa_bio_index_t *ix, const uint8_t *sid,
                          size_t sid_len, uint32_t subfactor);

/* Drop every record for one identity (WinBio "delete all for user"). Returns
 * the number removed. */
size_t mesa_bio_index_remove_sid(mesa_bio_index_t *ix, const uint8_t *sid,
                                 size_t sid_len);

/*
 * Enumeration cursor for the storage adapter's FirstRecord/NextRecord walk.
 * `*cursor` starts at 0; each call returns the next live record and advances.
 * Returns NULL at the end.
 */
const mesa_bio_record_t *mesa_bio_index_next(const mesa_bio_index_t *ix,
                                             size_t *cursor);

/* ------------------------------------------------------------------ */
/* 3. enrollment session                                               */
/* ------------------------------------------------------------------ */

typedef enum {
    MESA_BIO_ENROLL_IDLE = 0,
    MESA_BIO_ENROLL_NEED_MORE,   /* keep touching                          */
    MESA_BIO_ENROLL_READY,       /* SEP has a complete template; commit it */
    MESA_BIO_ENROLL_FAILED
} mesa_bio_enroll_state_t;

typedef struct mesa_bio_enroll {
    mesa_bio_enroll_state_t state;
    uint8_t  faction;
    uint8_t  slot;        /* reserved at begin(), bound at commit() */
    uint32_t accepted;    /* good sub-captures so far      */
    uint32_t required;    /* target; may be revised by SEP */
    uint8_t  last_reject;
} mesa_bio_enroll_t;

/*
 * Reserve a slot and start a session. ENOSPC when all five SEP slots are taken,
 * EBUSY if a session is already open.
 *
 * No identity here, deliberately: WinBio's engine adapter learns who is
 * enrolling only at CommitEnrollment — CreateEnrollment/UpdateEnrollment run
 * before the caller's identity is bound. So the slot is reserved anonymously and
 * the {SID, finger} binding happens at commit, which is also where the
 * already-enrolled check has to live.
 */
int mesa_bio_enroll_begin(mesa_bio_enroll_t *e, const mesa_bio_index_t *ix,
                          uint8_t faction, uint32_t required);

/*
 * Feed one capture verdict. MATCH counts as a good sub-capture (in enrollment
 * purpose the SEP reports progress, not identity); RETRY records the reject
 * detail and does not advance; LOCKOUT/ERROR fail the session. A `captures_left`
 * other than MESA_BIO_CAPTURES_UNKNOWN replaces our local target outright — the
 * enclave knows how much template it still needs.
 */
int mesa_bio_enroll_accept(mesa_bio_enroll_t *e, const mesa_bio_result_t *r);

/*
 * Bind the reserved slot to an identity and record it. Only valid in state
 * READY. Returns EEXIST if that identity already enrolled that finger, in which
 * case the caller still owns the reserved slot and must release it.
 */
int mesa_bio_enroll_commit(mesa_bio_enroll_t *e, mesa_bio_index_t *ix,
                           const uint8_t *sid, size_t sid_len,
                           uint32_t subfactor);

void mesa_bio_enroll_discard(mesa_bio_enroll_t *e);

/*
 * Return 1 iff a UTF-16LE DevicePropertyEnumeratorName buffer is strictly
 * "ROOT" (case-insensitive ASCII), 0 on any other enumerator ("ACPI", etc.)
 * or malformed/undersized buffer.  Used to gate the auto-matching bring-up
 * stub strictly to ROOT\AppleMesaBio software devnodes.
 */
int mesa_bio_enumerator_is_root_utf16(const uint16_t *name, size_t bytes);

#endif /* APPLE_MESA_BIO_CORE_H */
