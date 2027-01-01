/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_TRANSACTION_CORE_H
#define ASI_APPLE_DISPLAY_TRANSACTION_CORE_H

/*
 * Portable ownership core for the asynchronous A407 -> A408 display path.
 *
 * Asahi checks dcp_channel_busy() before rebuilding its singleton swap request
 * and refuses a second independent flush until A408 has been acknowledged
 * (linux-asahi iomfb.c:dcp_flush and iomfb_template.c:dcp_swap_started). D589
 * is a separate lifetime: it may arrive after the command channel is free.
 *
 * This core models those two facts independently. One command request owns the
 * mutable submit context, later primary requests wait in FIFO order, and
 * cursor/brightness state is coalesced because every A408 carries the latest
 * atomic plane state. Firmware-id to host-token bindings remain live until the
 * exact terminal event consumes them.
 */

#include <stdbool.h>
#include <stdint.h>

#define ASI_DISP_TRANSACTION_QUEUE_CAPACITY 7u
#define ASI_DISP_TRANSACTION_TOKEN_CAPACITY 8u

enum asi_disp_transaction_status {
    ASI_DISP_TRANSACTION_OK = 0,
    ASI_DISP_TRANSACTION_ERR_ARGUMENT = -300,
    ASI_DISP_TRANSACTION_ERR_STATE = -301,
    ASI_DISP_TRANSACTION_ERR_FULL = -302,
    ASI_DISP_TRANSACTION_ERR_NOT_FOUND = -303,
};

enum asi_disp_transaction_submit_result {
    ASI_DISP_TRANSACTION_START = 0,
    ASI_DISP_TRANSACTION_QUEUED = 1,
    ASI_DISP_TRANSACTION_COALESCED = 2,
};

struct asi_disp_transaction_request {
    uint64_t surface_token;
    uint64_t device_address;
    uint32_t stride;
    uint32_t width;
    uint32_t height;
    uint32_t host_token;
    uint32_t origin;
    uint8_t use_current_surface;
    uint8_t report_completion;
    /* Capture encoding with each queued primary, not the next doorbell. */
    bool l10r;
    bool pq;
};

struct asi_disp_transaction_token_owner {
    uint64_t surface_token;
    uint64_t previous_cursor_token;
    uint64_t next_cursor_token;
    uint32_t dcp_id;
    uint32_t host_token;
    uint32_t origin;
    uint8_t report_completion;
    uint8_t used;
    uint8_t reserved[2];
};

struct asi_disp_transaction_core {
    struct asi_disp_transaction_request
        queue[ASI_DISP_TRANSACTION_QUEUE_CAPACITY];
    struct asi_disp_transaction_token_owner
        tokens[ASI_DISP_TRANSACTION_TOKEN_CAPACITY];
    uint64_t aux_generation;
    uint64_t pending_aux_generation;
    uint32_t queue_head;
    uint32_t queue_count;
    uint32_t pending_aux_origin;
    uint8_t command_active;
};

int asi_disp_transaction_init(struct asi_disp_transaction_core *core);

/* Mark new cursor or brightness state. The returned non-zero generation is
 * captured by the next request that builds A408. */
uint64_t asi_disp_transaction_note_aux(
    struct asi_disp_transaction_core *core, uint32_t origin);

/* Admit one request. Primary requests wait in FIFO order while the command
 * context is owned. Auxiliary requests collapse into pending state instead of
 * creating stale surface publications. */
int asi_disp_transaction_submit(
    struct asi_disp_transaction_core *core,
    const struct asi_disp_transaction_request *request, bool auxiliary,
    enum asi_disp_transaction_submit_result *result);

/* Release the active command context after A408 ACK or a pre-A408 failure.
 * A terminal verdict consumes the exact active auxiliary generation; a newer
 * coalesced generation remains pending independently of acceptance.
 * allow_pending_aux permits an idle follow-up transaction for state that was
 * changed after that snapshot. Queued primary work always has priority. */
int asi_disp_transaction_finish(
    struct asi_disp_transaction_core *core,
    uint64_t active_aux_generation, bool accepted,
    bool allow_pending_aux,
    struct asi_disp_transaction_request *next_request,
    uint64_t *next_aux_generation, bool *has_next);

void asi_disp_transaction_discard_pending_aux(
    struct asi_disp_transaction_core *core);

/* Close command admission after an uncertain or half-open firmware chain.
 * Token owners deliberately survive until exact terminal events or a proven
 * physical quiesce barrier. */
void asi_disp_transaction_close(struct asi_disp_transaction_core *core);

/* Claim ownership before queue admission. This protects queued and A407-stage
 * surfaces from QuerySurfaceRetired and reserves the slot that the later DCP
 * id will bind, so A407 can never create an untranslatable live swap. */
int asi_disp_transaction_token_claim(
    struct asi_disp_transaction_core *core, uint32_t host_token,
    uint64_t surface_token, uint32_t origin, bool report_completion);

int asi_disp_transaction_token_bind(
    struct asi_disp_transaction_core *core, uint32_t host_token,
    uint32_t dcp_id);

int asi_disp_transaction_token_set_cursors(
    struct asi_disp_transaction_core *core, uint32_t host_token,
    uint64_t previous_cursor_token, uint64_t next_cursor_token);

/* An acknowledged panel-off or physical DCP stop retires every cursor image
 * without proving that render-owned primary surfaces are releasable. Drop only
 * the cursor fields and preserve each token's surface lifetime. */
uint32_t asi_disp_transaction_release_cursor_ownership(
    struct asi_disp_transaction_core *core);

/* Exact terminal ownership transfer. A successful take removes the binding so
 * duplicate or unknown firmware events cannot retire a later Windows present. */
int asi_disp_transaction_token_take(
    struct asi_disp_transaction_core *core, uint32_t dcp_id,
    struct asi_disp_transaction_token_owner *owner);

int asi_disp_transaction_token_release_host(
    struct asi_disp_transaction_core *core, uint32_t host_token,
    struct asi_disp_transaction_token_owner *owner);

/* Removes one never-bound owner. Repeating until NOT_FOUND drains every
 * request that firmware cannot know about after admission is closed. */
int asi_disp_transaction_token_take_unbound(
    struct asi_disp_transaction_core *core,
    struct asi_disp_transaction_token_owner *owner);

int asi_disp_transaction_token_take_any(
    struct asi_disp_transaction_core *core,
    struct asi_disp_transaction_token_owner *owner);

bool asi_disp_transaction_surface_claimed(
    const struct asi_disp_transaction_core *core, uint64_t surface_token);

bool asi_disp_transaction_cursor_claimed(
    const struct asi_disp_transaction_core *core, uint64_t cursor_token);

uint32_t asi_disp_transaction_queue_count(
    const struct asi_disp_transaction_core *core);

uint32_t asi_disp_transaction_token_count(
    const struct asi_disp_transaction_core *core);

#endif
