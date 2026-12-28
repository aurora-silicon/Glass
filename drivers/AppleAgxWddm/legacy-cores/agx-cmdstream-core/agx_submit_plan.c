/* SPDX-License-Identifier: MIT */
#include "agx_submit_plan.h"

#include <string.h>

#define RENDER_FLAGS_MASK ((1u << 0) | (1u << 1) | (1u << 2) | (1u << 18))

struct scan_summary {
    uint32_t hardware_count;
    uint32_t stream_count;
    uint32_t last_render_stream;
    uint32_t last_compute_stream;
};

static bool add_size(size_t a, size_t b, size_t *out)
{
    if (a > SIZE_MAX - b)
        return false;
    *out = a + b;
    return true;
}

static int validate_render(const struct ntasi_kmd_uapi_cmd_render *render)
{
    if ((render->flags & ~RENDER_FLAGS_MASK) != 0)
        return NTASI_AGX_SUBMIT_PLAN_ERR_RENDER;
    if (render->width_px == 0 || render->height_px == 0 ||
        render->width_px > 16384 || render->height_px > 16384 ||
        render->layers == 0 || render->layers > 2048)
        return NTASI_AGX_SUBMIT_PLAN_ERR_RENDER;
    if (!((render->utile_width_px == 32 && render->utile_height_px == 32) ||
          (render->utile_width_px == 32 && render->utile_height_px == 16) ||
          (render->utile_width_px == 16 && render->utile_height_px == 16)))
        return NTASI_AGX_SUBMIT_PLAN_ERR_RENDER;
    if (render->samples != 1 && render->samples != 2 && render->samples != 4)
        return NTASI_AGX_SUBMIT_PLAN_ERR_RENDER;
    return NTASI_AGX_SUBMIT_PLAN_OK;
}

static int validate_compute(const struct ntasi_kmd_uapi_cmd_compute *compute)
{
    return compute->flags == 0 ? NTASI_AGX_SUBMIT_PLAN_OK :
                                 NTASI_AGX_SUBMIT_PLAN_ERR_COMPUTE;
}

static int decode_attachments(const uint8_t *payload, size_t size,
                              struct ntasi_agx_submit_attachment_set *set)
{
    size_t count;
    size_t i;

    if (size % sizeof(struct ntasi_kmd_uapi_attachment) != 0)
        return NTASI_AGX_SUBMIT_PLAN_ERR_ATTACHMENT;
    count = size / sizeof(struct ntasi_kmd_uapi_attachment);
    if (count > NTASI_AGX_SUBMIT_MAX_ATTACHMENTS)
        return NTASI_AGX_SUBMIT_PLAN_ERR_ATTACHMENT;
    if (set != NULL)
        memset(set, 0, sizeof(*set));

    for (i = 0; i < count; i++) {
        struct ntasi_kmd_uapi_attachment attachment;
        uint64_t cache_lines;

        memcpy(&attachment, payload + i * sizeof(attachment), sizeof(attachment));
        if (attachment.pad != 0 || attachment.flags != 0 ||
            attachment.size > UINT64_MAX - 127u)
            return NTASI_AGX_SUBMIT_PLAN_ERR_ATTACHMENT;
        cache_lines = (attachment.size + 127u) >> 7;
        if (cache_lines > UINT32_MAX)
            return NTASI_AGX_SUBMIT_PLAN_ERR_ATTACHMENT;
        if (set != NULL) {
            set->items[i].address = attachment.pointer;
            set->items[i].cache_lines = (uint32_t)cache_lines;
            set->items[i].unk_c = 0x17;
            set->items[i].unk_e = 1;
        }
    }
    if (set != NULL)
        set->count = (uint32_t)count;
    return NTASI_AGX_SUBMIT_PLAN_OK;
}

static int explicit_barrier_count(const struct ntasi_kmd_uapi_cmd_header *header,
                                  uint32_t render_seen, uint32_t compute_seen,
                                  bool prior_render_event, bool prior_compute_event,
                                  uint8_t *mask_out)
{
    const uint16_t indices[2] = {header->vdm_barrier, header->cdm_barrier};
    const uint32_t seen[2] = {render_seen, compute_seen};
    const bool prior[2] = {prior_render_event, prior_compute_event};
    uint8_t mask = 0;
    uint32_t i;

    for (i = 0; i < 2; i++) {
        if (indices[i] == NTASI_KMD_UAPI_BARRIER_NONE)
            continue;
        if ((uint32_t)indices[i] > seen[i])
            return NTASI_AGX_SUBMIT_PLAN_ERR_BARRIER;
        if (indices[i] != 0 || prior[i])
            mask |= (uint8_t)(1u << i);
    }
    if (mask_out != NULL)
        *mask_out = mask;
    return NTASI_AGX_SUBMIT_PLAN_OK;
}

static int scan(const uint8_t *cmdbuf, size_t cmdbuf_size,
                bool prior_render_event, bool prior_compute_event,
                const struct scan_summary *known,
                struct scan_summary *summary,
                struct ntasi_agx_submit_plan *plan)
{
    struct ntasi_agx_submit_attachment_set vertex_attachments = {0};
    struct ntasi_agx_submit_attachment_set fragment_attachments = {0};
    struct ntasi_agx_submit_attachment_set compute_attachments = {0};
    uint32_t render_seen = 0;
    uint32_t compute_seen = 0;
    uint32_t hw_index = 0;
    uint32_t stream_index = 0;
    size_t offset = 0;

    while (offset < cmdbuf_size) {
        struct ntasi_kmd_uapi_cmd_header header;
        const uint8_t *payload;
        size_t payload_offset;
        size_t next;
        int rc;

        if (cmdbuf_size - offset < sizeof(header))
            return NTASI_AGX_SUBMIT_PLAN_ERR_TRUNCATED;
        memcpy(&header, cmdbuf + offset, sizeof(header));
        if (!add_size(offset, sizeof(header), &payload_offset) ||
            !add_size(payload_offset, header.size, &next) || next > cmdbuf_size)
            return NTASI_AGX_SUBMIT_PLAN_ERR_TRUNCATED;
        payload = cmdbuf + payload_offset;
        stream_index++;

        if (header.cmd_type == NTASI_KMD_UAPI_CMD_RENDER ||
            header.cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE) {
            struct ntasi_agx_submit_hw_command *command =
                plan != NULL ? &plan->commands[hw_index] : NULL;
            uint8_t barrier_mask;
            size_t copy_size;

            if (hw_index >= NTASI_AGX_SUBMIT_MAX_HW_COMMANDS)
                return NTASI_AGX_SUBMIT_PLAN_ERR_COUNT;
            rc = explicit_barrier_count(&header, render_seen, compute_seen,
                                        prior_render_event, prior_compute_event,
                                        &barrier_mask);
            if (rc != NTASI_AGX_SUBMIT_PLAN_OK)
                return rc;
            if (command != NULL) {
                memset(command, 0, sizeof(*command));
                command->cmd_type = header.cmd_type;
                command->payload_size = header.size;
                command->stream_index = stream_index;
                command->payload_offset = (uint32_t)payload_offset;
                command->explicit_barrier_mask = barrier_mask;
                command->explicit_barrier_index[0] = header.vdm_barrier;
                command->explicit_barrier_index[1] = header.cdm_barrier;
            }

            if (header.cmd_type == NTASI_KMD_UAPI_CMD_RENDER) {
                struct ntasi_kmd_uapi_cmd_render render = {0};

                copy_size = header.size < sizeof(render) ? header.size : sizeof(render);
                memcpy(&render, payload, copy_size);
                rc = validate_render(&render);
                if (rc != NTASI_AGX_SUBMIT_PLAN_OK)
                    return rc;
                if (command != NULL) {
                    command->payload.render = render;
                    command->attachments[0] = vertex_attachments;
                    command->attachments[1] = fragment_attachments;
                    command->flush_stamps =
                        known != NULL && stream_index == known->last_render_stream;
                    plan->command_count[0] += 1u +
                        (uint32_t)((barrier_mask & 1u) != 0) +
                        (uint32_t)((barrier_mask & 2u) != 0);
                    plan->command_count[1] += 2; /* internal barrier + fragment */
                    plan->event_count[0]++;
                    plan->event_count[1]++;
                    plan->notification_count += 2;
                    plan->optional_vertex_init_count++;
                }
                render_seen++;
                if (summary != NULL)
                    summary->last_render_stream = stream_index;
            } else {
                struct ntasi_kmd_uapi_cmd_compute compute = {0};

                copy_size = header.size < sizeof(compute) ? header.size : sizeof(compute);
                memcpy(&compute, payload, copy_size);
                rc = validate_compute(&compute);
                if (rc != NTASI_AGX_SUBMIT_PLAN_OK)
                    return rc;
                if (command != NULL) {
                    command->payload.compute = compute;
                    command->attachments[0] = compute_attachments;
                    command->flush_stamps =
                        known != NULL && stream_index == known->last_compute_stream;
                    plan->command_count[2] += 1u +
                        (uint32_t)((barrier_mask & 1u) != 0) +
                        (uint32_t)((barrier_mask & 2u) != 0);
                    plan->event_count[2]++;
                    plan->notification_count++;
                }
                compute_seen++;
                if (summary != NULL)
                    summary->last_compute_stream = stream_index;
            }
            hw_index++;
        } else if (header.cmd_type >= NTASI_KMD_UAPI_SET_VERTEX_ATTACHMENTS &&
                   header.cmd_type <= NTASI_KMD_UAPI_SET_COMPUTE_ATTACHMENTS) {
            struct ntasi_agx_submit_attachment_set *set;

            if (header.vdm_barrier != NTASI_KMD_UAPI_BARRIER_NONE ||
                header.cdm_barrier != NTASI_KMD_UAPI_BARRIER_NONE)
                return NTASI_AGX_SUBMIT_PLAN_ERR_BARRIER;
            if (header.cmd_type == NTASI_KMD_UAPI_SET_VERTEX_ATTACHMENTS)
                set = &vertex_attachments;
            else if (header.cmd_type == NTASI_KMD_UAPI_SET_FRAGMENT_ATTACHMENTS)
                set = &fragment_attachments;
            else
                set = &compute_attachments;
            rc = decode_attachments(payload, header.size, set);
            if (rc != NTASI_AGX_SUBMIT_PLAN_OK)
                return rc;
        } else {
            return NTASI_AGX_SUBMIT_PLAN_ERR_COMMAND;
        }

        offset = next;
    }

    if (hw_index == 0)
        return NTASI_AGX_SUBMIT_PLAN_ERR_COUNT;
    if (summary != NULL) {
        summary->hardware_count = hw_index;
        summary->stream_count = stream_index;
    }
    if (plan != NULL) {
        plan->hardware_command_count = hw_index;
        plan->stream_record_count = stream_index;
    }
    return NTASI_AGX_SUBMIT_PLAN_OK;
}

int ntasi_agx_submit_plan_build(const uint8_t *cmdbuf, size_t cmdbuf_size,
                                bool prior_render_event, bool prior_compute_event,
                                struct ntasi_agx_submit_plan *out)
{
    struct scan_summary summary = {0};
    int rc;

    if (cmdbuf == NULL || cmdbuf_size == 0 || cmdbuf_size > UINT32_MAX || out == NULL)
        return NTASI_AGX_SUBMIT_PLAN_ERR_ARGUMENT;
    rc = scan(cmdbuf, cmdbuf_size, prior_render_event, prior_compute_event,
              NULL, &summary, NULL);
    if (rc != NTASI_AGX_SUBMIT_PLAN_OK)
        return rc;

    memset(out, 0, sizeof(*out));
    return scan(cmdbuf, cmdbuf_size, prior_render_event, prior_compute_event,
                &summary, NULL, out);
}
