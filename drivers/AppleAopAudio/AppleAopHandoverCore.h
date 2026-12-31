/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_AOP_HANDOVER_CORE_H
#define NTASI_APPLE_AOP_HANDOVER_CORE_H

/*
 * Updating this driver while Windows runs. The AOP starts once per hardware reset, so a new driver
 * cannot boot it again: the old one stops the AOP's endpoints and tells it that the AP goes idle, as
 * for a SoC sleep (AppleAopSleepCore.h), and leaves a record of the session; the new one reads the
 * record and wakes the AOP. The rings stay where they are: they live in the arena the loader set
 * aside, which belongs to the device and not to the driver. This is done on a board whose AOP Linux
 * stops for s2idle (T8142); on the others the driver refuses to go once the AOP runs.
 *
 * Failure modes, each answered here or in the wiring (AppleAopT8152Hw.c) by the number:
 *
 * H1.  Audio still runs, or the amps still drive, when the driver goes. Windows closes the streams
 *      first and the release stops what is left; if anything is up after that, the AOP is not paused
 *      and there is no record (H5).
 * H2.  Somebody keeps the audio device open (speakerguardd). Windows then refuses the removal by
 *      itself and the old driver goes on.
 * H3.  A halted AOP: the machine started or came back from hibernation. The record is void and the
 *      AOP is started as on any boot, also by an image that started it before (disabled, hibernated,
 *      enabled). The run bit decides, never the record. An AOP that lost its power in a SoC sleep
 *      (S9) has no firmware to start: that driver does not go.
 * H4.  The pause fails (S4, S5): the core has undone it and the AOP runs without an owner. No record
 *      is written (H5).
 * H5.  The AOP runs and there is no record: H1, H4, or a driver from before records. Nobody can take
 *      it over, so the start asks for a restart instead of coming up silent.
 * H6.  A record of another session, or of somebody else. The registry key is volatile and only the
 *      system may open it (common/handover/AppleHandoverKey.h); one that was made otherwise does not
 *      count. The key is deleted before the AOP is woken, so a record counts once, and a halted AOP
 *      makes it void (H3), which covers a hibernation between the two drivers. The arena and the
 *      loader's DMA addresses have to match.
 * H7.  A record another version wrote in another layout, a cut-off or a damaged one: magic, layout
 *      version, size and CRC. Asks for a restart: the AOP is paused and nobody knows its rings.
 * H8.  Numbers that point outside. The record only carries offsets; the RTKit part has to lie in the
 *      arena that is mapped, every buffer in the RTKit part and below its cursor, every ring inside
 *      its buffer and apart from the other one, every index inside its table. The audio endpoint has
 *      to run, and a sensor service needs a started endpoint with a buffer. Nothing from the record
 *      is used before all of it passed.
 * H9.  Memory the AOP still uses is given out again: both allocators go on at the record's cursors.
 *      The start clears one page of the arena, the motion samples, which the AOP only writes.
 * H10. Numbers that start again: the endpoints' and the devices' sequence numbers go on.
 * H11. A latched speaker fault must not be cleared by an update. It is noted beside the record, for
 *      the rest of the boot, and the amps stay off: on every board, as each of them can lose this
 *      driver and start it again. The start that takes the record notes the fault anew. A fault that
 *      cannot be noted leaves no record. The temperature model starts at "hot", as on any start.
 * H12. The sensor driver keeps the broker's control device open. The old image stays loaded until
 *      that handle is closed, and Windows cannot load the new one. The release fails the sensor
 *      driver's requests and waits until it has closed the handle; the wait is bounded. The sensor
 *      driver keeps none while it waits for the broker or the display.
 * H13. The AOP does not come back: after the wake the audio service has to answer a question. If it
 *      does not, nothing more is sent and the start asks for a restart.
 * H14. The new driver fails later in its start. Its release pauses the AOP again and writes a new
 *      record. Before the wake the record is still there.
 * H15. A release that no new driver follows (the device is disabled or uninstalled): the AOP stays
 *      paused and sends nothing.
 * H16. The I2C blocks' control words (S18) are only right at the first use of a boot. A new driver
 *      could find the reset value and keep that one, so the loader's words go on.
 * H17. The device goes while a stream is open: it vanished, Windows did not ask. The circuits and
 *      streams keep their pointer to the driver's state, so that stays, suspended, until the device
 *      object is destroyed. A stop, which starts the same device object again, is refused.
 *
 * Pure: no allocation, no locks, no I/O.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NTASI_AOP_HANDOVER_MAGIC      0x31564f48u /* "HOV1" */
#define NTASI_AOP_HANDOVER_VERSION    1u          /* of the layout below */
#define NTASI_AOP_HANDOVER_SLOTS      17u         /* endpoints 0x20..0x30 */
#define NTASI_AOP_HANDOVER_DEVICES    4u          /* microphones, speakers, headphones, headset */
#define NTASI_AOP_HANDOVER_SERVICES   32u
#define NTASI_AOP_HANDOVER_NAME_BYTES 32u

/* One ring inside an endpoint's shared buffer, as ntasi_aop_afk_ring. All 0: no ring yet. */
struct ntasi_aop_handover_ring {
    uint32_t offset;
    uint32_t block_size;
    uint32_t buf_size;
};

struct ntasi_aop_handover_slot {
    uint32_t started; /* 0 or 1 */
    uint32_t state;   /* enum ntasi_aop_afk_ep_state */
    uint32_t seq;
    uint32_t arena_offset; /* of the shared buffer */
    uint32_t length;       /* 0: no buffer yet */
    struct ntasi_aop_handover_ring rx;
    struct ntasi_aop_handover_ring tx;
};

/* An audio device of the AOP. */
struct ntasi_aop_handover_device {
    uint32_t held_state;
    uint32_t pwrd_param;
    uint32_t sequence;
    uint32_t attached;       /* 0 or 1 */
    uint32_t mute_supported; /* 0 or 1 */
};

/* A service the AOP announces once, for the sensor broker. */
struct ntasi_aop_handover_service {
    uint32_t ep;
    uint32_t chan;
    char     name[NTASI_AOP_HANDOVER_NAME_BYTES];
};

struct ntasi_aop_handover_record {
    uint32_t magic;
    uint32_t version;
    uint32_t size;
    uint32_t crc; /* CRC-32 of the record with this field 0 */

    /* H6: the session. */
    uint64_t arena_phys;
    uint64_t arena_size;
    uint64_t dva_sid0;
    uint64_t dva_sid1;

    /* H9: bytes given out, from the start of each allocator's part. */
    uint32_t setup_cursor;
    uint32_t rtkit_cursor;

    uint32_t stopped;     /* bit (ep - 0x20): the endpoints the pause stopped */
    uint32_t i2c_ctl[2];  /* H16 */

    uint32_t rtkit_version;
    uint32_t system_ep_mask;
    uint32_t app_ep_mask;
    uint32_t setup_ep_mask;
    uint32_t setup_ap_state;
    uint32_t setup_done; /* 0 or 1 */

    uint32_t audio_ep;
    uint32_t audio_channel;
    uint32_t audio_seq; /* the audio calls count on their own */
    uint32_t epic_sub_version;

    struct ntasi_aop_handover_slot    slots[NTASI_AOP_HANDOVER_SLOTS];
    struct ntasi_aop_handover_device  devices[NTASI_AOP_HANDOVER_DEVICES];
    uint32_t                          service_count;
    struct ntasi_aop_handover_service services[NTASI_AOP_HANDOVER_SERVICES];
};

/* What the new driver knows by itself: the loader's page and its own resources. */
struct ntasi_aop_handover_place {
    uint64_t arena_phys;
    uint64_t arena_size;
    uint64_t dva_sid0;
    uint64_t dva_sid1;
    uint32_t setup_capacity;
    uint32_t rtkit_offset; /* the RTKit part of the arena */
    uint32_t rtkit_capacity;
};

/* Published after a start; the plan is one of the first four. */
enum ntasi_aop_handover_result {
    NTASI_AOP_HANDOVER_BOOT = 0,   /* H3: halted; start it, a record is void */
    NTASI_AOP_HANDOVER_TAKE,       /* wake it and go on */
    NTASI_AOP_HANDOVER_NO_RECORD,  /* H5: only a restart helps */
    NTASI_AOP_HANDOVER_BAD_RECORD, /* H6, H7, H8: only a restart helps */
    NTASI_AOP_HANDOVER_KEPT,       /* H6: the record could not be deleted */
    NTASI_AOP_HANDOVER_SILENT,     /* H13 */
};

/* Fills in magic, version, size and CRC. */
void ntasi_aop_handover_seal(struct ntasi_aop_handover_record *r);

/* run: the ASC's CPU_RUN bit. record: NULL when there is none; length: the bytes it has. */
enum ntasi_aop_handover_result
ntasi_aop_handover_plan(bool run, const struct ntasi_aop_handover_record *record, size_t length,
                        const struct ntasi_aop_handover_place *place);

#endif /* NTASI_APPLE_AOP_HANDOVER_CORE_H */
