/* SPDX-License-Identifier: MIT */
/*
 * Updating this driver while Windows runs. The PMP starts once per hardware reset, so a new driver
 * cannot boot it again. It does not have to: the PMP goes on by itself, as it does whenever the
 * display is off and nobody serves it. The old driver writes a record of the session as its last act
 * and lets go; the new one checks the record against the PMP's own page tables and goes on. The
 * memory the PMP uses was never given back while it runs, so it is still there.
 * (ApplePmpHandoff.h is another thing: what the firmware tells Windows.)
 *
 * Failure modes, each answered here or in the wiring (ApplePmp.c) by the number:
 *
 * V1.  A halted PMP: the machine started, or came back from hibernation, also between the two
 *      drivers. The record is void and the PMP is booted. The ASC's start bit decides, never the
 *      record.
 * V2.  The PMP runs and no driver of this boot started it: the firmware did. It is left alone, as
 *      before, whatever a record says: a driver that did not start it cannot have left one.
 * V3.  The PMP runs, a driver of this boot started it and there is no record: it crashed, never got
 *      ready, or the record could not be written. Nobody can take it over, so the start asks for a
 *      restart instead of coming up without a PMP and calling that a success.
 * V4.  A record of another session, one used twice, or one that somebody else wrote. The registry key
 *      is volatile, made for one record and deleted before the record is used, and only SYSTEM may
 *      open it. A record is not used when its key cannot be deleted or is open to others, and none is
 *      written into a key that is already there. V1 covers a hibernation. The firmware's hand-off has
 *      to be the same one.
 * V5.  A record another version wrote in another layout, a cut-off or a damaged one: magic, layout
 *      version, size and CRC. As V3.
 * V6.  Memory that is not what the PMP uses. The record has no memory address, only the addresses the
 *      PMP knows. The DART's registers name the root table, and from there its tables say where
 *      every buffer is; one that is not there in one piece ends the takeover (apple_pmp_dart_resume).
 * V7.  Numbers that point outside their tables, a window the DART cannot reach, a buffer behind the
 *      window's end (the cursor may stand one guard page behind it, a buffer may not), or an address
 *      with less memory behind it than the PMP was promised there. All are checked before any is
 *      used.
 * V8.  An address is given out again: the DART allocator goes on at the record's cursor and with its
 *      list of buffers the PMP gave back. Two buffers at one address would be the same thing: the
 *      free one would be cleared and given out while the PMP uses the other.
 * V9.  A request the PMP sent between the two drivers. It waits in the mailbox. The answers depend on
 *      what was registered before, so that list and its count go on.
 * V10. The old driver still works on the PMP when the record is written, or after it. Requests are
 *      refused, the timer and its work item are done and the lock is held, and nothing follows it.
 * V11. The GPU goes on while no PMP driver is there. Its power vote stays, only the memory floors are
 *      dropped, as for a SoC sleep. The graphics driver sends its busy state again to the new driver.
 * V12. Someone keeps the device open: Windows then refuses the update. The graphics driver closes its
 *      handle when Windows asks and opens one to the new driver (common/pnp/AppleDeviceHandle.h).
 * V13. A floor's PTD word may not be read once it was written (write_floor_word). The admission reads
 *      it, so the admission goes on and is not done again.
 * V14. The SoC slept between the two drivers and the PMP lost votes. The new driver claims what is
 *      missing, as after a sleep.
 * V15. The PMP died between the two drivers: its status word has to say that it runs. As V3.
 * V16. A release that no new driver follows (the device is disabled): the PMP goes on alone, as with
 *      the display off.
 *
 * Pure: no locks and no allocation; the DART is read and its buffers are mapped through its own
 * operations.
 */
#ifndef APPLE_PMP_HANDOVER_H_
#define APPLE_PMP_HANDOVER_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ApplePmpDart.h"
#include "ApplePmpHandoff.h"
#include "ApplePmpProtocol.h"
#include "ApplePmpReport.h"
#include "../AppleRtkit/AppleRtkitRuntimeCore.h"

#define APPLE_PMP_HANDOVER_MAGIC   0x31564850u /* "PHV1" */
#define APPLE_PMP_HANDOVER_VERSION 1u          /* of the layout below */
#define APPLE_PMP_HANDOVER_BUFFERS 4u          /* crash log, system log, I/O report, OS log */

struct apple_pmp_handover_rtkit {
    uint32_t iop_power;
    uint32_t ap_power;
    uint32_t hello_version;
    uint32_t system_endpoints;
    uint32_t started[NTASI_RTKIT_ENDPOINT_BITMAP_WORDS];
    uint32_t advertised[NTASI_RTKIT_ENDPOINT_BITMAP_WORDS];
    uint32_t optional_failed;
    uint32_t inherited_buffers;
    struct {
        uint64_t dva;  /* 0: not asked for yet */
        uint64_t size;
        uint32_t ours; /* 0 or 1: one of the DART's buffers, not placed by the firmware */
        uint32_t reserved;
    } buffers[APPLE_PMP_HANDOVER_BUFFERS];
};

struct apple_pmp_handover_protocol {
    uint32_t iova_table_sent;
    uint32_t pio_mapped;
    uint32_t has_value_buf;
    uint32_t pwr_cmd_failed;
    uint32_t v1_ready;
    uint32_t malloc_live;
    uint32_t ioreg_total_seen;
    uint32_t ioreg_count;
    uint64_t malloc_bytes;
    uint64_t value_buf_dva;
    uint64_t v1_shmem_dva;
    struct apple_pmp_ioreg_entry ioregs[APPLE_PMP_MAX_IOREG_ENTRIES];
};

/* What the report controller did to the PMP; the rest of its state comes from the hand-off. */
struct apple_pmp_handover_report {
    uint32_t mc_initialized;
    uint32_t agx_enabled;
    uint32_t floor_admitted;
    uint32_t floor_faulted;
};

struct apple_pmp_handover_record {
    uint32_t crc;         /* CRC-32 of everything behind it */
    uint32_t magic;
    uint32_t version;
    uint32_t size;
    uint32_t handoff_crc; /* V4: the Crc32 of the firmware's hand-off */
    uint32_t reserved;
    struct apple_pmp_dart_saved        dart;
    struct apple_pmp_handover_rtkit    rtkit;
    struct apple_pmp_handover_protocol proto;
    struct apple_pmp_handover_report   report;
};

/* Published after a start; the plan is one of the first five. */
enum apple_pmp_handover_result {
    APPLE_PMP_HANDOVER_BOOT = 0,   /* V1: halted; boot it, a record is void */
    APPLE_PMP_HANDOVER_TAKE,       /* go on with the running PMP */
    APPLE_PMP_HANDOVER_FOREIGN,    /* V2: leave it alone */
    APPLE_PMP_HANDOVER_NO_RECORD,  /* V3: only a restart helps */
    APPLE_PMP_HANDOVER_BAD_RECORD, /* V4, V5, V7: only a restart helps */
    APPLE_PMP_HANDOVER_KEPT,       /* V4: the record's key could not be deleted */
    APPLE_PMP_HANDOVER_MOVED,      /* V6: the DART says otherwise */
    APPLE_PMP_HANDOVER_SILENT,     /* V15 */
};

/* The four parts of a session. For the load, all but the DART are initialised but not booted. */
struct apple_pmp_session {
    struct apple_pmp_dart      *dart;
    struct ntasi_rtkit_runtime *rtkit;
    struct apple_pmp_protocol  *proto;
    struct apple_pmp_report    *report;
};

/* Write down a session that nobody works on any more (V10), sealed. */
void apple_pmp_handover_save(struct apple_pmp_handover_record *r, const struct apple_pmp_session *s,
                             uint32_t handoff_crc);

/*
 * running: the ASC's start bit. ours: a driver of this boot started it. record: NULL when there is
 * none; length: the bytes it has.
 */
enum apple_pmp_handover_result
apple_pmp_handover_plan(bool running, bool ours, const struct apple_pmp_handover_record *record,
                        size_t length, uint32_t handoff_crc);

/*
 * After a plan that said TAKE: set the session up as the last driver left it. Returns TAKE, or MOVED
 * or SILENT, and then the session may not be used. Writes nothing to the hardware. dart_type is
 * AURA_PMP_DART_NONE for a PMP without a DART.
 */
enum apple_pmp_handover_result
apple_pmp_handover_load(const struct apple_pmp_handover_record *r, struct apple_pmp_session *s,
                        const struct apple_pmp_dart_ops *dart_ops, uint32_t dart_type,
                        uint32_t dart_sid);

#endif /* APPLE_PMP_HANDOVER_H_ */
