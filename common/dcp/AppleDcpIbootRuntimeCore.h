/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DCP_IBOOT_RUNTIME_CORE_H
#define ASI_APPLE_DCP_IBOOT_RUNTIME_CORE_H

#include "AppleDcpAfkTransportCore.h"
#include "AppleDcpIbootCore.h"
#include "AppleDcpServiceCore.h"

#define ASI_DCP_IBOOT_SERVICE_CLASS "disp0-service"

enum asi_dcp_iboot_runtime_status {
    ASI_DCP_IBOOT_RUNTIME_OK = 0,
    ASI_DCP_IBOOT_RUNTIME_ERR_ARGUMENT = -150,
    ASI_DCP_IBOOT_RUNTIME_ERR_STATE = -151,
    ASI_DCP_IBOOT_RUNTIME_ERR_ALLOCATE = -152,
    ASI_DCP_IBOOT_RUNTIME_ERR_MAP = -153,
    ASI_DCP_IBOOT_RUNTIME_ERR_TIMEOUT = -154,
    ASI_DCP_IBOOT_RUNTIME_ERR_PROTOCOL = -155,
    ASI_DCP_IBOOT_RUNTIME_ERR_TRANSPORT = -156,
    ASI_DCP_IBOOT_RUNTIME_ERR_RELEASE = -157,
    ASI_DCP_IBOOT_RUNTIME_ERR_RANGE = -158,
    ASI_DCP_IBOOT_RUNTIME_ERR_FIRMWARE = -159,
};

struct asi_dcp_iboot_page_allocation {
    uint8_t *cpu_address;
    size_t size;
    const uint64_t *physical_pages;
    size_t page_count;
    void *cookie;
};

struct asi_dcp_iboot_runtime_ops {
    int (*allocate_pages)(
        void *opaque, size_t size, size_t alignment,
        struct asi_dcp_iboot_page_allocation *allocation);
    void (*release_pages)(
        void *opaque,
        struct asi_dcp_iboot_page_allocation *allocation);
    /* Process at most one mailbox/system/application message. */
    int (*pump)(void *opaque);
    void (*read_barrier)(void *opaque);
    void (*write_barrier)(void *opaque);
};

struct asi_dcp_iboot_mapped_buffer {
    struct asi_dcp_iboot_page_allocation allocation;
    uint64_t iova;
    uint64_t mapped_length;
    uint8_t allocation_active;
    uint8_t mapping_owned;
    uint8_t release_pending;
};

/*
 * Synchronous iBoot command runtime over an already-started endpoint-0x23
 * AFK transport. It discovers the disp0-service channel, owns the reusable
 * 0x4000 OOL TX/RX buffers, maps them into the inherited DCP DART domain,
 * and validates every EPIC and iBoot reply boundary before exposing bytes.
 */
struct asi_dcp_iboot_runtime {
    struct asi_dcp_afk_transport *afk;
    struct ntasi_dart_handoff_runtime *dart;
    struct asi_dcp_iboot_runtime_ops ops;
    void *opaque;
    uint32_t poll_limit;
    uint32_t channel;
    uint16_t sequence;
    struct asi_dcp_iboot_mapped_buffer tx;
    struct asi_dcp_iboot_mapped_buffer rx;
    uint8_t service_ready;
    uint8_t buffers_ready;
    uint8_t firmware_has_buffers;
    uint8_t firmware_quiesced;
    /*
     * m1n1 permits one synchronous EPIC command at a time and never reuses
     * its OOL buffers before a reply. Current Asahi Linux instead tags each
     * command and retains its private buffers after timeout. Until this runtime
     * adopts that architecture, a bounded Windows wait must poison the channel
     * after any uncertain post-submit exit. Physical DCP quiesce is the only
     * proof that no late reply can access the reusable TX/RX pages.
     */
    uint8_t command_active;
    uint8_t channel_dirty;
};

int asi_dcp_iboot_runtime_init(
    struct asi_dcp_iboot_runtime *runtime,
    struct asi_dcp_afk_transport *afk,
    struct ntasi_dart_handoff_runtime *dart,
    const struct asi_dcp_iboot_runtime_ops *ops, void *opaque,
    uint32_t poll_limit);

int asi_dcp_iboot_runtime_discover(
    struct asi_dcp_iboot_runtime *runtime);

/*
 * Execute one already-packed AppleDcpIbootCore request. response receives
 * the complete iBoot rx header plus body; response_size is its actual size.
 */
int asi_dcp_iboot_runtime_command(
    struct asi_dcp_iboot_runtime *runtime, uint32_t expected_op,
    const uint8_t *request, size_t request_size, uint8_t *response,
    size_t response_capacity, size_t *response_size);

/*
 * Execute a write-only iBoot command.  Apple's disp0 service normally
 * reports these as a successful EPIC descriptor with rxlen == 0 (the
 * behavior accepted by m1n1's afk_epic_command).  Some firmware revisions
 * instead return the optional eight-byte { op, total_length } iBoot header;
 * that form is accepted only when it names expected_op and total_length is
 * exactly ASI_DCP_IB_RXHDR_SIZE.  Any body is a protocol error.
 */
int asi_dcp_iboot_runtime_command_no_response(
    struct asi_dcp_iboot_runtime *runtime, uint32_t expected_op,
    const uint8_t *request, size_t request_size);

/* Call only after AFK shutdown acknowledgement or a proven DCP quiesce. */
int asi_dcp_iboot_runtime_mark_firmware_quiesced(
    struct asi_dcp_iboot_runtime *runtime);

int asi_dcp_iboot_runtime_release(
    struct asi_dcp_iboot_runtime *runtime);
int asi_dcp_iboot_runtime_retry_release(
    struct asi_dcp_iboot_runtime *runtime);

#endif
