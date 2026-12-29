/* SPDX-License-Identifier: MIT */
#include "AppleDisplayTransactionCore.h"

#include <string.h>

int asi_disp_transaction_init(struct asi_disp_transaction_core *core)
{
    if (core == NULL)
        return ASI_DISP_TRANSACTION_ERR_ARGUMENT;
    memset(core, 0, sizeof(*core));
    return ASI_DISP_TRANSACTION_OK;
}

uint64_t asi_disp_transaction_note_aux(
    struct asi_disp_transaction_core *core, uint32_t origin)
{
    if (core == NULL || origin == 0u)
        return 0u;
    core->aux_generation++;
    if (core->aux_generation == 0u)
        core->aux_generation++;
    core->pending_aux_generation = core->aux_generation;
    core->pending_aux_origin = origin;
    return core->aux_generation;
}

int asi_disp_transaction_submit(
    struct asi_disp_transaction_core *core,
    const struct asi_disp_transaction_request *request, bool auxiliary,
    enum asi_disp_transaction_submit_result *result)
{
    uint32_t tail;

    if (core == NULL || request == NULL || result == NULL ||
        request->origin == 0u) {
        return ASI_DISP_TRANSACTION_ERR_ARGUMENT;
    }
    if (core->command_active == 0u && core->queue_count != 0u)
        return ASI_DISP_TRANSACTION_ERR_STATE;
    if (core->command_active != 0u) {
        if (auxiliary) {
            *result = ASI_DISP_TRANSACTION_COALESCED;
            return ASI_DISP_TRANSACTION_OK;
        }
        if (request->host_token == 0u)
            return ASI_DISP_TRANSACTION_ERR_ARGUMENT;
        if (core->queue_count >= ASI_DISP_TRANSACTION_QUEUE_CAPACITY)
            return ASI_DISP_TRANSACTION_ERR_FULL;
        tail = (core->queue_head + core->queue_count) %
               ASI_DISP_TRANSACTION_QUEUE_CAPACITY;
        core->queue[tail] = *request;
        core->queue_count++;
        *result = ASI_DISP_TRANSACTION_QUEUED;
        return ASI_DISP_TRANSACTION_OK;
    }
    if (request->host_token == 0u)
        return ASI_DISP_TRANSACTION_ERR_ARGUMENT;
    core->command_active = 1u;
    *result = ASI_DISP_TRANSACTION_START;
    return ASI_DISP_TRANSACTION_OK;
}

int asi_disp_transaction_finish(
    struct asi_disp_transaction_core *core,
    uint64_t active_aux_generation, bool accepted,
    bool allow_pending_aux,
    struct asi_disp_transaction_request *next_request,
    uint64_t *next_aux_generation, bool *has_next)
{
    if (core == NULL || next_request == NULL || next_aux_generation == NULL ||
        has_next == NULL) {
        return ASI_DISP_TRANSACTION_ERR_ARGUMENT;
    }
    (void)accepted;
    if (core->command_active == 0u)
        return ASI_DISP_TRANSACTION_ERR_STATE;

    memset(next_request, 0, sizeof(*next_request));
    *next_aux_generation = 0u;
    *has_next = false;
    /* A terminal verdict consumes the exact generation carried by the active
     * A408 whether it was accepted or rejected.  Clearing a rejected exact
     * generation prevents a retry loop; a newer coalesced generation remains
     * pending and may be started below. */
    if (active_aux_generation != 0u &&
        active_aux_generation == core->pending_aux_generation) {
        core->pending_aux_generation = 0u;
        core->pending_aux_origin = 0u;
    }
    core->command_active = 0u;

    if (core->queue_count != 0u) {
        *next_request = core->queue[core->queue_head];
        memset(&core->queue[core->queue_head], 0,
               sizeof(core->queue[core->queue_head]));
        core->queue_head = (core->queue_head + 1u) %
                           ASI_DISP_TRANSACTION_QUEUE_CAPACITY;
        core->queue_count--;
        *next_aux_generation = core->aux_generation;
        *has_next = true;
        core->command_active = 1u;
        return ASI_DISP_TRANSACTION_OK;
    }

    if (allow_pending_aux && core->pending_aux_generation != 0u) {
        next_request->origin = core->pending_aux_origin;
        next_request->use_current_surface = 1u;
        next_request->report_completion = 0u;
        *next_aux_generation = core->pending_aux_generation;
        *has_next = true;
        core->command_active = 1u;
    }
    return ASI_DISP_TRANSACTION_OK;
}

void asi_disp_transaction_discard_pending_aux(
    struct asi_disp_transaction_core *core)
{
    if (core == NULL)
        return;
    core->pending_aux_generation = 0u;
    core->pending_aux_origin = 0u;
}

void asi_disp_transaction_close(struct asi_disp_transaction_core *core)
{
    if (core == NULL)
        return;
    memset(core->queue, 0, sizeof(core->queue));
    core->queue_head = 0u;
    core->queue_count = 0u;
    core->command_active = 0u;
    asi_disp_transaction_discard_pending_aux(core);
}

int asi_disp_transaction_token_claim(
    struct asi_disp_transaction_core *core, uint32_t host_token,
    uint64_t surface_token, uint32_t origin, bool report_completion)
{
    uint32_t free_index = ASI_DISP_TRANSACTION_TOKEN_CAPACITY;
    uint32_t i;

    if (core == NULL || host_token == 0u || origin == 0u)
        return ASI_DISP_TRANSACTION_ERR_ARGUMENT;
    for (i = 0u; i < ASI_DISP_TRANSACTION_TOKEN_CAPACITY; i++) {
        if (core->tokens[i].used != 0u) {
            if (core->tokens[i].host_token == host_token) {
                return ASI_DISP_TRANSACTION_ERR_STATE;
            }
        } else if (free_index == ASI_DISP_TRANSACTION_TOKEN_CAPACITY) {
            free_index = i;
        }
    }
    if (free_index == ASI_DISP_TRANSACTION_TOKEN_CAPACITY)
        return ASI_DISP_TRANSACTION_ERR_FULL;
    core->tokens[free_index].surface_token = surface_token;
    core->tokens[free_index].host_token = host_token;
    core->tokens[free_index].origin = origin;
    core->tokens[free_index].report_completion =
        report_completion ? 1u : 0u;
    core->tokens[free_index].used = 1u;
    return ASI_DISP_TRANSACTION_OK;
}

int asi_disp_transaction_token_bind(
    struct asi_disp_transaction_core *core, uint32_t host_token,
    uint32_t dcp_id)
{
    struct asi_disp_transaction_token_owner *target = NULL;
    uint32_t i;

    if (core == NULL || host_token == 0u || dcp_id == 0u)
        return ASI_DISP_TRANSACTION_ERR_ARGUMENT;
    for (i = 0u; i < ASI_DISP_TRANSACTION_TOKEN_CAPACITY; i++) {
        if (core->tokens[i].used == 0u)
            continue;
        if (core->tokens[i].dcp_id == dcp_id)
            return ASI_DISP_TRANSACTION_ERR_STATE;
        if (core->tokens[i].host_token == host_token)
            target = &core->tokens[i];
    }
    if (target == NULL)
        return ASI_DISP_TRANSACTION_ERR_NOT_FOUND;
    if (target->dcp_id != 0u)
        return ASI_DISP_TRANSACTION_ERR_STATE;
    target->dcp_id = dcp_id;
    return ASI_DISP_TRANSACTION_OK;
}

int asi_disp_transaction_token_set_cursors(
    struct asi_disp_transaction_core *core, uint32_t host_token,
    uint64_t previous_cursor_token, uint64_t next_cursor_token)
{
    uint32_t i;

    if (core == NULL || host_token == 0u)
        return ASI_DISP_TRANSACTION_ERR_ARGUMENT;
    for (i = 0u; i < ASI_DISP_TRANSACTION_TOKEN_CAPACITY; i++) {
        if (core->tokens[i].used != 0u &&
            core->tokens[i].host_token == host_token) {
            core->tokens[i].previous_cursor_token = previous_cursor_token;
            core->tokens[i].next_cursor_token = next_cursor_token;
            return ASI_DISP_TRANSACTION_OK;
        }
    }
    return ASI_DISP_TRANSACTION_ERR_NOT_FOUND;
}

uint32_t asi_disp_transaction_release_cursor_ownership(
    struct asi_disp_transaction_core *core)
{
    uint32_t released = 0u;
    uint32_t i;

    if (core == NULL)
        return 0u;
    for (i = 0u; i < ASI_DISP_TRANSACTION_TOKEN_CAPACITY; i++) {
        if (core->tokens[i].used == 0u ||
            (core->tokens[i].previous_cursor_token == 0u &&
             core->tokens[i].next_cursor_token == 0u)) {
            continue;
        }
        core->tokens[i].previous_cursor_token = 0u;
        core->tokens[i].next_cursor_token = 0u;
        released++;
    }
    return released;
}

int asi_disp_transaction_token_take(
    struct asi_disp_transaction_core *core, uint32_t dcp_id,
    struct asi_disp_transaction_token_owner *owner)
{
    uint32_t i;

    if (core == NULL || dcp_id == 0u || owner == NULL)
        return ASI_DISP_TRANSACTION_ERR_ARGUMENT;
    memset(owner, 0, sizeof(*owner));
    for (i = 0u; i < ASI_DISP_TRANSACTION_TOKEN_CAPACITY; i++) {
        if (core->tokens[i].used != 0u &&
            core->tokens[i].dcp_id == dcp_id) {
            *owner = core->tokens[i];
            memset(&core->tokens[i], 0, sizeof(core->tokens[i]));
            return ASI_DISP_TRANSACTION_OK;
        }
    }
    return ASI_DISP_TRANSACTION_ERR_NOT_FOUND;
}

int asi_disp_transaction_token_release_host(
    struct asi_disp_transaction_core *core, uint32_t host_token,
    struct asi_disp_transaction_token_owner *owner)
{
    uint32_t i;

    if (core == NULL || host_token == 0u || owner == NULL)
        return ASI_DISP_TRANSACTION_ERR_ARGUMENT;
    memset(owner, 0, sizeof(*owner));
    for (i = 0u; i < ASI_DISP_TRANSACTION_TOKEN_CAPACITY; i++) {
        if (core->tokens[i].used != 0u &&
            core->tokens[i].host_token == host_token) {
            *owner = core->tokens[i];
            memset(&core->tokens[i], 0, sizeof(core->tokens[i]));
            return ASI_DISP_TRANSACTION_OK;
        }
    }
    return ASI_DISP_TRANSACTION_ERR_NOT_FOUND;
}

int asi_disp_transaction_token_take_unbound(
    struct asi_disp_transaction_core *core,
    struct asi_disp_transaction_token_owner *owner)
{
    uint32_t i;

    if (core == NULL || owner == NULL)
        return ASI_DISP_TRANSACTION_ERR_ARGUMENT;
    memset(owner, 0, sizeof(*owner));
    for (i = 0u; i < ASI_DISP_TRANSACTION_TOKEN_CAPACITY; i++) {
        if (core->tokens[i].used != 0u && core->tokens[i].dcp_id == 0u) {
            *owner = core->tokens[i];
            memset(&core->tokens[i], 0, sizeof(core->tokens[i]));
            return ASI_DISP_TRANSACTION_OK;
        }
    }
    return ASI_DISP_TRANSACTION_ERR_NOT_FOUND;
}

int asi_disp_transaction_token_take_any(
    struct asi_disp_transaction_core *core,
    struct asi_disp_transaction_token_owner *owner)
{
    uint32_t i;

    if (core == NULL || owner == NULL)
        return ASI_DISP_TRANSACTION_ERR_ARGUMENT;
    memset(owner, 0, sizeof(*owner));
    for (i = 0u; i < ASI_DISP_TRANSACTION_TOKEN_CAPACITY; i++) {
        if (core->tokens[i].used != 0u) {
            *owner = core->tokens[i];
            memset(&core->tokens[i], 0, sizeof(core->tokens[i]));
            return ASI_DISP_TRANSACTION_OK;
        }
    }
    return ASI_DISP_TRANSACTION_ERR_NOT_FOUND;
}

bool asi_disp_transaction_surface_claimed(
    const struct asi_disp_transaction_core *core, uint64_t surface_token)
{
    uint32_t i;

    if (core == NULL)
        return false;
    for (i = 0u; i < ASI_DISP_TRANSACTION_TOKEN_CAPACITY; i++) {
        if (core->tokens[i].used != 0u &&
            core->tokens[i].surface_token == surface_token) {
            return true;
        }
    }
    return false;
}

bool asi_disp_transaction_cursor_claimed(
    const struct asi_disp_transaction_core *core, uint64_t cursor_token)
{
    uint32_t i;

    if (core == NULL || cursor_token == 0u)
        return false;
    for (i = 0u; i < ASI_DISP_TRANSACTION_TOKEN_CAPACITY; i++) {
        if (core->tokens[i].used != 0u &&
            (core->tokens[i].previous_cursor_token == cursor_token ||
             core->tokens[i].next_cursor_token == cursor_token)) {
            return true;
        }
    }
    return false;
}

uint32_t asi_disp_transaction_queue_count(
    const struct asi_disp_transaction_core *core)
{
    return core != NULL ? core->queue_count : 0u;
}

uint32_t asi_disp_transaction_token_count(
    const struct asi_disp_transaction_core *core)
{
    uint32_t count = 0u;
    uint32_t i;

    if (core == NULL)
        return 0u;
    for (i = 0u; i < ASI_DISP_TRANSACTION_TOKEN_CAPACITY; i++) {
        if (core->tokens[i].used != 0u)
            count++;
    }
    return count;
}
