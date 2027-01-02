/* SPDX-License-Identifier: MIT */
#ifndef APPLE_DISPLAY_EXT_HANDOVER_CORE_H
#define APPLE_DISPLAY_EXT_HANDOVER_CORE_H

/*
 * Handing a running external display coprocessor (dcpext) from one driver to
 * the next, so that a driver update needs no restart of the machine.
 *
 * The firmware boots once per power-on: it keeps its session, its endpoints
 * and the memory it was given until the machine restarts. A leaving driver
 * therefore leaves all of that in place and writes down what only it knew: the
 * record below. The arriving driver compares the record with the hardware, maps
 * the same memory and goes on where the other one stopped. Nobody answers the
 * firmware in between; its messages wait in the mailbox and in the rings.
 *
 * One record per slot. It lives in a volatile registry key, which is gone after
 * a restart, just as the session is.
 *
 * What can go wrong, and what then happens:
 *
 *  E1  The firmware was started anew: machine start, or a hibernation with no
 *      driver attached. Its start bit is clear, or its page tables hold none of
 *      our tables: boot it as always, the record is void. A started firmware
 *      behind a DART whose windows are chosen at boot can only be recognized
 *      with the record that names them; without one it is E3.
 *  E2  No driver used the slot since the machine started: its registers are not
 *      touched, it may not even be powered. (The caller's marker, not here. It
 *      goes when a hibernation took the firmware with it.)
 *  E3  A driver used the slot and there is no record: that driver failed, or
 *      does not know this scheme. The memory the firmware uses is unknown: the
 *      device asks for a restart of the machine.
 *  E4  A record used twice, or one of another slot: the caller deletes it before
 *      use; slot, register addresses and DART streams are compared.
 *  E5  A damaged or cut record, or another layout: magic, version, size, CRC.
 *  E6  Tables or buffers are not where the record says: every root entry is
 *      compared, every leaf and every page of every buffer is looked up, and a
 *      ring must hold its own size.
 *  E7  Numbers out of range (lengths, offsets, states, endpoints, counts):
 *      checked before they are used. A record is checked when it is written,
 *      too, so a driver does not leave with one the next cannot take.
 *  E8  A device address given out twice: the DART core rebuilds what is in use
 *      from the leaves; two buffers of the record may not overlap.
 *  E9  Messages that came between the two drivers: ring indices live in the
 *      shared memory, sequence numbers, command ids and tags go on.
 *  E10 The leaving driver goes on working after it wrote the record: the caller
 *      stops its worker first and refuses requests from then on.
 *  E11 A call without its answer: calls are synchronous. The late answer lands
 *      in memory that is still there, and its tag is not used again.
 *  E12 A half sent or half received audio message: the audio service stays off
 *      after the update (audio_broken); the screens go on.
 *  E13 The picture: the link is taken down first. The frame buffers stay mapped.
 *  E14 The firmware crashed, or a DART invalidation failed: no record.
 *  E15 The boot did not complete: no record.
 *  E16 A step of the takeover fails (no memory for a mapping): everything mapped
 *      so far is unmapped, nothing was written, and the record may be used again.
 *  E17 No driver follows (device disabled): the firmware idles; enabling the
 *      device again takes the session over.
 */

#include "../../common/dcp/AppleDcpAfkTransportCore.h"
#include "../../common/dcp/AppleDcpRtkitTransportCore.h"
#include "../AppleDart/AppleDartHandoffCore.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DISPEXT_HANDOVER_MAGIC   0x4F485844u /* "DXHO" */
#define DISPEXT_HANDOVER_VERSION 1u

/* The two DARTs of a slot */
#define DISPEXT_HANDOVER_DCP   0u
#define DISPEXT_HANDOVER_DISP  1u
#define DISPEXT_HANDOVER_DARTS 2u

/* AFK endpoints: five the driver uses, then the services it only opened */
#define DISPEXT_HANDOVER_AFK_SYSTEM    0u
#define DISPEXT_HANDOVER_AFK_IBOOT     1u
#define DISPEXT_HANDOVER_AFK_DPTX_CTRL 2u
#define DISPEXT_HANDOVER_AFK_DPTX      3u
#define DISPEXT_HANDOVER_AFK_AUDIO     4u
#define DISPEXT_HANDOVER_AFK_AUX       5u
#define DISPEXT_HANDOVER_AUX_MAX       8u
#define DISPEXT_HANDOVER_AFKS (DISPEXT_HANDOVER_AFK_AUX + DISPEXT_HANDOVER_AUX_MAX)

/* Buffers of the driver itself: all in the DCP DART, the frame buffers in the other one */
#define DISPEXT_HANDOVER_DMA_IBOOT_TX 0u
#define DISPEXT_HANDOVER_DMA_IBOOT_RX 1u
#define DISPEXT_HANDOVER_DMA_DPTX_TX  2u
#define DISPEXT_HANDOVER_DMA_DPTX_RX  3u
#define DISPEXT_HANDOVER_DMA_AUDIO_TX 4u
#define DISPEXT_HANDOVER_DMA_AUDIO_RX 5u
#define DISPEXT_HANDOVER_DMA_FB       6u
#define DISPEXT_HANDOVER_FB_MAX       3u
#define DISPEXT_HANDOVER_DMAS (DISPEXT_HANDOVER_DMA_FB + DISPEXT_HANDOVER_FB_MAX)

/* Which slot this is, as the ADT describes it. */
struct dispext_handover_slot {
    uint32_t slot;
    uint32_t dart_types; /* bits of the caller, compared only */
    uint32_t sid[DISPEXT_HANDOVER_DARTS];
    uint64_t coproc_pa;
    uint64_t dart_pa[DISPEXT_HANDOVER_DARTS];
};

/* What the driver knows about the firmware's services. Plain values, the caller's to interpret. */
struct dispext_handover_services {
    uint32_t iboot_channel;
    uint32_t dptx_channel;
    uint32_t audio_channel;
    uint32_t audio_tag;
    uint32_t audio_announces;
    uint32_t port_index;
    uint32_t aux_count;
    uint16_t system_seq;
    uint16_t ctrl_seq;
    uint16_t iboot_seq;
    uint16_t dptx_seq;
    uint16_t audio_seq;
    uint16_t aux_seq[DISPEXT_HANDOVER_AUX_MAX];
    uint8_t  iboot_announced;
    uint8_t  iboot_wire_v2;
    uint8_t  iboot_cmd_id;
    uint8_t  dptx_ep;
    uint8_t  dptx_announced;
    uint8_t  dptx_wire_v2;
    uint8_t  dptx_cmd_id;
    uint8_t  audio_ep;
    uint8_t  audio_ep_started;
    uint8_t  audio_announced;
    uint8_t  audio_wire_v2;
    uint8_t  audio_inline;
    uint8_t  audio_use_cookie;
    uint8_t  audio_broken;
    uint8_t  audio_cmd_id;
    uint8_t  reserved[3];
    char     audio_wire_name[36];
};

struct dispext_handover_range {
    uint64_t iova;
    uint64_t length; /* 0: not there */
};

struct dispext_handover_ring {
    uint32_t offset;
    uint32_t allocation_size;
    uint32_t size;
    uint32_t stride_blocks;
    uint32_t ready;
};

struct dispext_handover_afk {
    uint32_t present;
    uint32_t endpoint;
    uint32_t state;
    uint32_t tag;
    uint32_t firmware_has_buffer;
    uint32_t reserved;
    struct dispext_handover_range buffer;
    struct dispext_handover_ring tx;
    struct dispext_handover_ring rx;
};

struct dispext_handover_shared {
    uint64_t device_address;
    uint64_t size;
    uint64_t mapped_length; /* 0: the firmware's own memory */
};

struct dispext_handover_record {
    uint32_t crc; /* over everything behind it */
    uint32_t magic;
    uint32_t version;
    uint32_t size;
    struct dispext_handover_slot slot;
    struct {
        uint64_t iova_base;
        uint64_t root[NTASI_DART_HANDOFF_MAX_WINDOWS]; /* 0: not ours */
    } dart[DISPEXT_HANDOVER_DARTS];
    struct {
        uint32_t iop_power;
        uint32_t ap_power;
        uint32_t system_endpoints;
        uint32_t optional_endpoints_failed;
        uint32_t inherited_buffers;
        uint32_t hello_version;
        uint32_t started[NTASI_RTKIT_ENDPOINT_BITMAP_WORDS];
        uint32_t advertised[NTASI_RTKIT_ENDPOINT_BITMAP_WORDS];
        struct dispext_handover_shared shared[ASI_DCP_RTKIT_BUFFER_COUNT];
    } rtkit;
    struct dispext_handover_afk afk[DISPEXT_HANDOVER_AFKS];
    struct dispext_handover_range dma[DISPEXT_HANDOVER_DMAS];
    struct dispext_handover_services services;
};

/* Memory of the session, mapped for this driver */
struct dispext_handover_mapping {
    uint8_t *cpu_address;
    size_t size;
    const uint64_t *physical_pages;
    size_t page_count;
    void *cookie;
};

struct dispext_handover_dma {
    uint64_t expected; /* the length this driver works with */
    struct dispext_handover_range range;
    struct dispext_handover_mapping mapping; /* filled by load */
};

/*
 * A driver's view of one slot. For load, the DART runtimes are initialised at
 * the record's iova_base and own nothing, the RTKit transport is initialised on
 * them, and the AFK transports are unused: load initialises the ones it needs
 * with afk_ops.
 */
struct dispext_handover_session {
    struct ntasi_dart_handoff_runtime *dart[DISPEXT_HANDOVER_DARTS];
    struct asi_dcp_rtkit_transport *rtkit;
    struct asi_dcp_afk_transport *afk[DISPEXT_HANDOVER_AFKS];
    struct dispext_handover_dma dma[DISPEXT_HANDOVER_DMAS];
    struct dispext_handover_services services;
    const struct asi_dcp_afk_transport_ops *afk_ops;
    void *afk_opaque;
};

struct dispext_handover_ops {
    void *opaque;
    /* Map the table in one window of a DART and give it to its runtime. */
    int (*adopt_table)(void *opaque, uint32_t dart, size_t window);
    /* Map the pages behind a range (all of them are mapped in the DART) as one piece. */
    int (*map)(void *opaque, uint32_t dart, const struct dispext_handover_range *range,
               bool write_combined, struct dispext_handover_mapping *mapping);
    void (*unmap)(void *opaque, struct dispext_handover_mapping *mapping);
};

enum dispext_handover_result {
    DISPEXT_HANDOVER_BOOT = 0,       /* fresh firmware: boot it */
    DISPEXT_HANDOVER_TAKE = 1,       /* take the session over */
    DISPEXT_HANDOVER_NO_RECORD = 2,  /* used by a driver that left none */
    DISPEXT_HANDOVER_BAD_RECORD = 3, /* damaged, cut or another layout */
    DISPEXT_HANDOVER_OTHER_SLOT = 4,
    DISPEXT_HANDOVER_MOVED = 5,      /* the DART does not hold what the record says */
    DISPEXT_HANDOVER_KEPT = 6,       /* the caller could not delete the record */
    DISPEXT_HANDOVER_FAILED = 7,     /* a step of the takeover failed */
};

/*
 * Leaving: write the record of a session that is up and idle. False when the
 * session cannot be handed over (E14, E15); the record is then void.
 */
bool dispext_handover_save(struct dispext_handover_record *record,
                           const struct dispext_handover_slot *slot,
                           const struct dispext_handover_session *session);

/* Arriving, step 1: is this a record of this slot? TAKE when it is. Reads the record only. */
enum dispext_handover_result dispext_handover_check(const void *record, size_t size,
                                                    const struct dispext_handover_slot *slot);

/*
 * Step 2: what to do. `record` passed step 1, or is NULL when there is none;
 * `started` is the start bit of the coprocessor. Reads the DARTs' root entries
 * and changes nothing. A session whose DART runtimes are not initialised can
 * only be NO_RECORD or BOOT.
 */
enum dispext_handover_result dispext_handover_plan(const struct dispext_handover_record *record,
                                                   const struct dispext_handover_session *session,
                                                   bool started);

/*
 * Step 3, after TAKE: map the session and fill in the runtimes. After a failure
 * every buffer is unmapped again and the transports are zero; the caller lets
 * go of the DARTs. Nothing was written to shared memory, a table or a register.
 */
bool dispext_handover_load(const struct dispext_handover_record *record,
                           struct dispext_handover_session *session,
                           const struct dispext_handover_ops *ops);

#endif
