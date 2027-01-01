/* SPDX-License-Identifier: MIT */
/*
 * AppleMesaBioCore.c — see AppleMesaBioCore.h for what this is and why the
 * SID<->slot index exists at all.
 *
 * No NT/WDF/WinBio here on purpose: tests/run-host-tests.sh builds this file
 * with -Wconversion -Wpedantic -Werror plus ASan/UBSan on the build host.
 */

#include "AppleMesaBioCore.h"

#include <string.h>

/* ------------------------------------------------------------------ */
/* little-endian helpers (explicit, not memcpy of a packed struct)      */
/* ------------------------------------------------------------------ */

static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint16_t get_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8));
}

static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ------------------------------------------------------------------ */
/* 1. capture-result blob                                              */
/* ------------------------------------------------------------------ */

int mesa_bio_result_encode(const mesa_bio_result_t *r, uint8_t *out, size_t out_len)
{
    if (r == NULL || out == NULL || out_len < MESA_BIO_RESULT_SIZE)
        return MESA_BIO_EINVAL;

    memset(out, 0, MESA_BIO_RESULT_SIZE);
    put_u32(out + 0, MESA_BIO_RESULT_MAGIC);
    put_u16(out + 4, (uint16_t)MESA_BIO_RESULT_VERSION);
    out[6] = (uint8_t)r->verdict;
    out[7] = r->reject_detail;
    out[8] = r->slot;
    out[9] = r->faction;
    /* out[10..11] reserved, already zero */
    put_u32(out + 12, r->sequence);
    put_u32(out + 16, r->lockout_ms);
    put_u32(out + 20, r->captures_left);
    return (int)MESA_BIO_RESULT_SIZE;
}

int mesa_bio_result_decode(const uint8_t *in, size_t in_len, mesa_bio_result_t *out)
{
    uint8_t verdict;

    if (in == NULL || out == NULL || in_len < MESA_BIO_RESULT_SIZE)
        return MESA_BIO_EBADMSG;
    if (get_u32(in + 0) != MESA_BIO_RESULT_MAGIC)
        return MESA_BIO_EBADMSG;
    if (get_u16(in + 4) != (uint16_t)MESA_BIO_RESULT_VERSION)
        return MESA_BIO_EBADMSG;

    verdict = in[6];
    if (verdict > (uint8_t)MESA_BIO_VERDICT_ERROR)
        return MESA_BIO_EBADMSG;

    memset(out, 0, sizeof(*out));
    out->verdict       = (mesa_bio_verdict_t)verdict;
    out->reject_detail = in[7];
    out->slot          = in[8];
    out->faction       = in[9];
    out->sequence      = get_u32(in + 12);
    out->lockout_ms    = get_u32(in + 16);
    out->captures_left = get_u32(in + 20);

    /* A MATCH with no slot is nonsense and would make the engine adapter
     * attribute the match to whatever record happens to sit at slot 0. */
    if (out->verdict == MESA_BIO_VERDICT_MATCH && out->slot == MESA_BIO_SLOT_NONE)
        return MESA_BIO_EBADMSG;
    if (out->verdict == MESA_BIO_VERDICT_MATCH && out->slot >= MESA_BIO_MAX_SLOTS)
        return MESA_BIO_EBADMSG;

    return MESA_BIO_OK;
}

/* ------------------------------------------------------------------ */
/* 2. enrollment index                                                 */
/* ------------------------------------------------------------------ */

static int sid_eq(const mesa_bio_record_t *rec, const uint8_t *sid, size_t sid_len)
{
    return rec->sid_len == (uint8_t)sid_len &&
           memcmp(rec->sid, sid, sid_len) == 0;
}

void mesa_bio_index_init(mesa_bio_index_t *ix)
{
    if (ix == NULL)
        return;
    memset(ix, 0, sizeof(*ix));
}

size_t mesa_bio_index_count(const mesa_bio_index_t *ix)
{
    size_t i, n = 0;

    if (ix == NULL)
        return 0;
    for (i = 0; i < MESA_BIO_MAX_RECORDS; i++) {
        if (ix->records[i].in_use)
            n++;
    }
    return n;
}

uint8_t mesa_bio_index_free_slot(const mesa_bio_index_t *ix, uint8_t faction)
{
    uint8_t slot;
    size_t  i;

    if (ix == NULL)
        return MESA_BIO_SLOT_NONE;

    for (slot = 0; slot < MESA_BIO_MAX_SLOTS; slot++) {
        int taken = 0;
        for (i = 0; i < MESA_BIO_MAX_RECORDS; i++) {
            const mesa_bio_record_t *r = &ix->records[i];
            if (r->in_use && r->faction == faction && r->slot == slot) {
                taken = 1;
                break;
            }
        }
        if (!taken)
            return slot;
    }
    return MESA_BIO_SLOT_NONE;
}

const mesa_bio_record_t *mesa_bio_index_find(const mesa_bio_index_t *ix,
                                             const uint8_t *sid, size_t sid_len,
                                             uint32_t subfactor)
{
    size_t i;

    if (ix == NULL || sid == NULL || sid_len == 0 || sid_len > MESA_BIO_MAX_SID_BYTES)
        return NULL;

    for (i = 0; i < MESA_BIO_MAX_RECORDS; i++) {
        const mesa_bio_record_t *r = &ix->records[i];
        if (r->in_use && r->subfactor == subfactor && sid_eq(r, sid, sid_len))
            return r;
    }
    return NULL;
}

const mesa_bio_record_t *mesa_bio_index_find_slot(const mesa_bio_index_t *ix,
                                                  uint8_t faction, uint8_t slot)
{
    size_t i;

    if (ix == NULL || slot == MESA_BIO_SLOT_NONE)
        return NULL;

    for (i = 0; i < MESA_BIO_MAX_RECORDS; i++) {
        const mesa_bio_record_t *r = &ix->records[i];
        if (r->in_use && r->faction == faction && r->slot == slot)
            return r;
    }
    return NULL;
}

int mesa_bio_index_add(mesa_bio_index_t *ix, const uint8_t *sid, size_t sid_len,
                       uint32_t subfactor, uint8_t faction, uint8_t slot)
{
    size_t i;

    if (ix == NULL || sid == NULL || sid_len == 0 ||
        sid_len > MESA_BIO_MAX_SID_BYTES || slot >= MESA_BIO_MAX_SLOTS)
        return MESA_BIO_EINVAL;

    if (mesa_bio_index_find(ix, sid, sid_len, subfactor) != NULL)
        return MESA_BIO_EEXIST;
    if (mesa_bio_index_find_slot(ix, faction, slot) != NULL)
        return MESA_BIO_EEXIST;

    for (i = 0; i < MESA_BIO_MAX_RECORDS; i++) {
        mesa_bio_record_t *r = &ix->records[i];
        if (r->in_use)
            continue;
        memset(r, 0, sizeof(*r));
        memcpy(r->sid, sid, sid_len);
        r->sid_len   = (uint8_t)sid_len;
        r->subfactor = subfactor;
        r->faction   = faction;
        r->slot      = slot;
        r->in_use    = 1;
        ix->generation++;
        return MESA_BIO_OK;
    }
    return MESA_BIO_ENOSPC;
}

int mesa_bio_index_remove(mesa_bio_index_t *ix, const uint8_t *sid,
                          size_t sid_len, uint32_t subfactor)
{
    size_t i;

    if (ix == NULL || sid == NULL || sid_len == 0 || sid_len > MESA_BIO_MAX_SID_BYTES)
        return MESA_BIO_EINVAL;

    for (i = 0; i < MESA_BIO_MAX_RECORDS; i++) {
        mesa_bio_record_t *r = &ix->records[i];
        if (r->in_use && r->subfactor == subfactor && sid_eq(r, sid, sid_len)) {
            memset(r, 0, sizeof(*r));
            ix->generation++;
            return MESA_BIO_OK;
        }
    }
    return MESA_BIO_ENOENT;
}

size_t mesa_bio_index_remove_sid(mesa_bio_index_t *ix, const uint8_t *sid,
                                 size_t sid_len)
{
    size_t i, n = 0;

    if (ix == NULL || sid == NULL || sid_len == 0 || sid_len > MESA_BIO_MAX_SID_BYTES)
        return 0;

    for (i = 0; i < MESA_BIO_MAX_RECORDS; i++) {
        mesa_bio_record_t *r = &ix->records[i];
        if (r->in_use && sid_eq(r, sid, sid_len)) {
            memset(r, 0, sizeof(*r));
            n++;
        }
    }
    if (n != 0)
        ix->generation++;
    return n;
}

const mesa_bio_record_t *mesa_bio_index_next(const mesa_bio_index_t *ix,
                                             size_t *cursor)
{
    if (ix == NULL || cursor == NULL)
        return NULL;

    while (*cursor < MESA_BIO_MAX_RECORDS) {
        const mesa_bio_record_t *r = &ix->records[*cursor];
        (*cursor)++;
        if (r->in_use)
            return r;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* 3. enrollment session                                               */
/* ------------------------------------------------------------------ */

int mesa_bio_enroll_begin(mesa_bio_enroll_t *e, const mesa_bio_index_t *ix,
                          uint8_t faction, uint32_t required)
{
    uint8_t slot;

    if (e == NULL || ix == NULL || required == 0)
        return MESA_BIO_EINVAL;
    if (e->state == MESA_BIO_ENROLL_NEED_MORE || e->state == MESA_BIO_ENROLL_READY)
        return MESA_BIO_EBUSY;

    slot = mesa_bio_index_free_slot(ix, faction);
    if (slot == MESA_BIO_SLOT_NONE)
        return MESA_BIO_ENOSPC;

    memset(e, 0, sizeof(*e));
    e->faction  = faction;
    e->slot     = slot;
    e->required = required;
    e->state    = MESA_BIO_ENROLL_NEED_MORE;
    return MESA_BIO_OK;
}

int mesa_bio_enroll_accept(mesa_bio_enroll_t *e, const mesa_bio_result_t *r)
{
    if (e == NULL || r == NULL)
        return MESA_BIO_EINVAL;
    if (e->state != MESA_BIO_ENROLL_NEED_MORE)
        return MESA_BIO_EINVAL;

    e->last_reject = r->reject_detail;

    switch (r->verdict) {
    case MESA_BIO_VERDICT_MATCH:
        e->accepted++;
        e->last_reject = MESA_BIO_REJECT_NONE;
        /*
         * The enclave is authoritative about how much more it wants, so when the
         * backend reports a remaining count we adopt it wholesale. A backend
         * that cannot report progress sends MESA_BIO_CAPTURES_UNKNOWN and we
         * fall back to the local target set at begin().
         */
        if (r->captures_left != MESA_BIO_CAPTURES_UNKNOWN)
            e->required = e->accepted + r->captures_left;
        if (e->accepted >= e->required)
            e->state = MESA_BIO_ENROLL_READY;
        break;

    case MESA_BIO_VERDICT_RETRY:
    case MESA_BIO_VERDICT_NO_MATCH:
        /* Not an error: a smudged touch during enrollment just does not count.
         * WinBio surfaces last_reject to the UI as "adjust your finger". */
        if (r->reject_detail == MESA_BIO_REJECT_NONE)
            e->last_reject = MESA_BIO_REJECT_POOR_QUALITY;
        break;

    case MESA_BIO_VERDICT_LOCKOUT:
    case MESA_BIO_VERDICT_ERROR:
    default:
        e->state = MESA_BIO_ENROLL_FAILED;
        return MESA_BIO_EINVAL;
    }
    return MESA_BIO_OK;
}

int mesa_bio_enroll_commit(mesa_bio_enroll_t *e, mesa_bio_index_t *ix,
                           const uint8_t *sid, size_t sid_len,
                           uint32_t subfactor)
{
    int rc;

    if (e == NULL || ix == NULL || sid == NULL || sid_len == 0 ||
        sid_len > MESA_BIO_MAX_SID_BYTES)
        return MESA_BIO_EINVAL;
    if (e->state != MESA_BIO_ENROLL_READY)
        return MESA_BIO_EINVAL;

    /* The session survives an EEXIST so the caller can release the slot it
     * reserved; only success clears it. */
    rc = mesa_bio_index_add(ix, sid, sid_len, subfactor, e->faction, e->slot);
    if (rc != MESA_BIO_OK)
        return rc;

    memset(e, 0, sizeof(*e));
    e->state = MESA_BIO_ENROLL_IDLE;
    return MESA_BIO_OK;
}

void mesa_bio_enroll_discard(mesa_bio_enroll_t *e)
{
    if (e == NULL)
        return;
    memset(e, 0, sizeof(*e));
    e->state = MESA_BIO_ENROLL_IDLE;
}

static uint16_t ascii_upper_u16(uint16_t ch)
{
    if (ch >= (uint16_t)'a' && ch <= (uint16_t)'z')
        return (uint16_t)(ch - ((uint16_t)'a' - (uint16_t)'A'));
    return ch;
}

int mesa_bio_enumerator_is_root_utf16(const uint16_t *name, size_t bytes)
{
    size_t units;

    if (name == NULL || bytes < 4u * sizeof(uint16_t) || (bytes & 1u) != 0u)
        return 0;

    units = bytes / sizeof(uint16_t);
    if (ascii_upper_u16(name[0]) != (uint16_t)'R' ||
        ascii_upper_u16(name[1]) != (uint16_t)'O' ||
        ascii_upper_u16(name[2]) != (uint16_t)'O' ||
        ascii_upper_u16(name[3]) != (uint16_t)'T')
        return 0;

    if (units > 4u && name[4] != 0u)
        return 0;

    return 1;
}
