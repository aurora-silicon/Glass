/* SPDX-License-Identifier: MIT */
/*
 * Apple ISP buffer-exchange layer.  See AppleIspStreamCore.h for the wire
 * layout, for why the return match is on the low 32 bits of the IOVA, and for
 * what the luma instrument is for.
 */

#include "AppleIspStreamCore.h"

static uint32_t isp_stream_read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint16_t isp_stream_read_le16(const uint8_t *p)
{
    return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8));
}

static uint64_t isp_stream_read_le64(const uint8_t *p)
{
    return (uint64_t)isp_stream_read_le32(p) |
           ((uint64_t)isp_stream_read_le32(p + 4u) << 32);
}

/* -- isp_bufexc_stat ------------------------------------------------------ */

bool ntasi_isp_bufexc_stat_decode(const uint8_t *raw, size_t raw_len,
                                  struct ntasi_isp_bufexc_stat *out)
{
    uint32_t i;

    if (raw == NULL || out == NULL || raw_len < NTASI_ISP_BUFEXC_STAT_SIZE)
        return false;

    out->meta_iova = isp_stream_read_le64(raw + NTASI_ISP_BUFEXC_STAT_META_IOVA_OFFSET);
    out->meta_size = isp_stream_read_le64(raw + NTASI_ISP_BUFEXC_STAT_META_SIZE_OFFSET);
    for (i = 0; i < NTASI_ISP_BUFEXC_STAT_IOVA_SLOTS; i++) {
        out->iova[i] = isp_stream_read_le64(raw + NTASI_ISP_BUFEXC_STAT_IOVA0_OFFSET +
                                            (size_t)i * 8u);
    }
    out->index = isp_stream_read_le32(raw + NTASI_ISP_BUFEXC_STAT_INDEX_OFFSET);
    out->bes_width = isp_stream_read_le16(raw + NTASI_ISP_BUFEXC_STAT_BES_WIDTH_OFFSET);
    out->bes_height = isp_stream_read_le16(raw + NTASI_ISP_BUFEXC_STAT_BES_HEIGHT_OFFSET);
    return true;
}

/* -- submission ----------------------------------------------------------- */

uint32_t ntasi_isp_stream_render_pool_type(bool scl1)
{
    return scl1 ? NTASI_ISP_POOL_TYPE_RENDERED_SCL1 : NTASI_ISP_POOL_TYPE_RENDERED;
}

bool ntasi_isp_stream_build_submission(uint8_t *raw, size_t raw_len,
                                       const struct ntasi_isp_stream_slot *meta,
                                       uint32_t meta_count,
                                       const struct ntasi_isp_stream_slot *frames,
                                       uint32_t frame_count,
                                       const struct ntasi_isp_frame_geometry *geometry,
                                       uint32_t render_pool_type,
                                       struct ntasi_isp_stream_plan *plan)
{
    struct ntasi_isp_buflist_entry entry;
    uint32_t written = 0;
    uint32_t i;
    uint32_t p;

    if (raw == NULL || plan == NULL || geometry == NULL)
        return false;
    if (meta_count > NTASI_ISP_STREAM_META_BUFFERS)
        return false;
    if (frame_count > NTASI_ISP_STREAM_MAX_FRAMES)
        return false;
    if (meta_count != 0u && meta == NULL)
        return false;
    if (frame_count != 0u && frames == NULL)
        return false;
    if (geometry->plane_count == 0u ||
        geometry->plane_count > NTASI_ISP_BUFLIST_MAX_PLANES)
        return false;

    /*
     * The declared length has a 0x280 floor because the firmware writes an
     * isp_bufexc_stat back over this same buffer.  Refuse up front if the
     * caller's area cannot hold that -- discovering it after the send is a
     * firmware write past the end of our surface.
     */
    if (raw_len < NTASI_ISP_BUFEXC_STAT_SIZE)
        return false;
    if (raw_len < (size_t)NTASI_ISP_BUFLIST_HEADER_SIZE +
                      ((size_t)meta_count + frame_count) * NTASI_ISP_BUFLIST_ENTRY_SIZE)
        return false;

    plan->entry_count = 0;
    plan->meta_count = 0;
    plan->frame_count = 0;
    plan->length = 0;

    for (i = 0; i < meta_count; i++) {
        if (meta[i].submitted || meta[i].iova == 0u)
            continue;

        entry.iova[0] = meta[i].iova;
        entry.iova[1] = 0;
        entry.iova[2] = 0;
        entry.iova[3] = 0;
        entry.flags[0] = NTASI_ISP_BUFLIST_PLANE_FLAG;
        entry.flags[1] = 0;
        entry.flags[2] = 0;
        entry.flags[3] = 0;
        entry.num_planes = 1u;
        entry.pool_type = NTASI_ISP_POOL_TYPE_META;
        entry.tag = 0;

        if (!ntasi_isp_buflist_write_entry(raw, raw_len, written, &entry))
            return false;
        plan->meta[plan->meta_count++] = i;
        written++;
    }

    for (i = 0; i < frame_count; i++) {
        if (frames[i].submitted || frames[i].held || frames[i].iova == 0u)
            continue;

        for (p = 0; p < NTASI_ISP_BUFLIST_MAX_PLANES; p++) {
            entry.iova[p] = 0;
            entry.flags[p] = 0;
        }
        /*
         * One allocation, two IOVAs: the planes are consecutive inside a
         * single contiguous frame surface, exactly as isp-v4l2.c:161-166
         * walks buf->surfs[0].iova + offset.
         */
        for (p = 0; p < geometry->plane_count; p++) {
            entry.iova[p] = frames[i].iova + geometry->plane_offset[p];
            entry.flags[p] = NTASI_ISP_BUFLIST_PLANE_FLAG;
        }
        entry.num_planes = geometry->plane_count;
        entry.pool_type = render_pool_type;
        entry.tag = 0;

        if (!ntasi_isp_buflist_write_entry(raw, raw_len, written, &entry))
            return false;
        plan->frame[plan->frame_count++] = i;
        written++;
    }

    if (!ntasi_isp_buflist_write_header(raw, raw_len, written))
        return false;

    plan->entry_count = written;
    plan->length = ntasi_isp_buflist_request_length(written);
    if (plan->length > raw_len)
        return false;
    return true;
}

void ntasi_isp_stream_submit_request(struct ntasi_isp_message *req,
                                     uint64_t cmd_iova, uint64_t length)
{
    uint32_t i;

    if (req == NULL)
        return;

    for (i = 0; i < NTASI_ISP_IPC_MESSAGE_ARGS; i++)
        req->arg[i] = 0u;

    req->arg[0] = cmd_iova;
    req->arg[1] = length;
    req->arg[2] = NTASI_ISP_BUFEXC_FLAG_COMMAND;
}

/* -- the return path ------------------------------------------------------ */

enum ntasi_isp_stream_return_kind
ntasi_isp_stream_classify_return(const struct ntasi_isp_buflist_entry *entry)
{
    if (entry == NULL || entry->pool_type == NTASI_ISP_POOL_TYPE_META)
        return NTASI_ISP_STREAM_RETURN_META;
    return NTASI_ISP_STREAM_RETURN_RENDER;
}

uint32_t ntasi_isp_stream_find_slot(const struct ntasi_isp_stream_slot *slots,
                                    uint32_t count, uint64_t returned)
{
    uint32_t match = NTASI_ISP_STREAM_NO_SLOT;
    uint32_t low = (uint32_t)(returned & 0xffffffffu);
    uint32_t i;

    if (slots == NULL)
        return NTASI_ISP_STREAM_NO_SLOT;

    for (i = 0; i < count; i++) {
        if (slots[i].iova == 0u)
            continue;
        if ((uint32_t)(slots[i].iova & 0xffffffffu) != low)
            continue;
        /* Two slots aliasing in the low 32 bits means we cannot tell which
         * buffer came back.  Refuse rather than guess. */
        if (match != NTASI_ISP_STREAM_NO_SLOT)
            return NTASI_ISP_STREAM_NO_SLOT;
        match = i;
    }

    return match;
}

bool ntasi_isp_stream_return_is_rendered(uint64_t arg2)
{
    return arg2 == (uint64_t)NTASI_ISP_BUFEXC_FLAG_RENDER;
}

void ntasi_isp_stream_bt_reply(struct ntasi_isp_message *rsp, uint64_t req_arg0)
{
    uint32_t i;

    if (rsp == NULL)
        return;

    for (i = 0; i < NTASI_ISP_IPC_MESSAGE_ARGS; i++)
        rsp->arg[i] = 0u;

    rsp->arg[0] = req_arg0 | NTASI_ISP_IPC_FLAG_ACK;
    rsp->arg[1] = 0u;
    rsp->arg[2] = NTASI_ISP_BUFEXC_FLAG_ACK;
}

/* ------------------------------------------------ a stream that went silent */

void ntasi_isp_watch_start(struct ntasi_isp_watch *w, uint64_t now,
                           uint32_t pictures, bool fresh)
{
    if (fresh)
        w->restarts = 0u;
    w->last_look = now;
    w->silent = 0u;
    w->good = 0u;
    w->pictures = pictures;
    w->seen = false;
}

bool ntasi_isp_watch_look(struct ntasi_isp_watch *w, uint64_t now,
                          uint32_t pictures, bool waiting)
{
    uint64_t spent = now > w->last_look ? now - w->last_look : 0u;

    if (spent > NTASI_ISP_WATCH_LOOK_100NS)
        spent = NTASI_ISP_WATCH_LOOK_100NS;
    w->last_look = now;

    if (pictures != w->pictures || waiting) {
        if (pictures != w->pictures)
            w->seen = true;
        w->pictures = pictures;
        w->silent = 0u;
    } else {
        w->silent += spent;
    }

    if (w->silent < NTASI_ISP_WATCH_LOOK_100NS) {
        w->good += spent;
        if (w->good >= NTASI_ISP_WATCH_GOOD_100NS)
            w->restarts = 0u;
    }

    return w->silent >= (w->seen ? NTASI_ISP_WATCH_SILENT_100NS
                                 : NTASI_ISP_WATCH_FIRST_100NS);
}

bool ntasi_isp_watch_take_restart(struct ntasi_isp_watch *w)
{
    if (w->restarts >= NTASI_ISP_WATCH_RESTARTS)
        return false;
    w->restarts++;
    return true;
}

/* -- the bring-up instrument ---------------------------------------------- */

bool ntasi_isp_frame_luma_stats(const uint8_t *plane, size_t plane_len,
                                uint32_t width, uint32_t height, uint32_t stride,
                                uint32_t row_step,
                                struct ntasi_isp_luma_stats *out)
{
    uint64_t total = 0;
    uint64_t samples = 0;
    uint32_t rows = 0;
    uint8_t lo = 0xffu;
    uint8_t hi = 0u;
    uint32_t y;

    if (plane == NULL || out == NULL)
        return false;
    if (width == 0u || height == 0u || row_step == 0u)
        return false;
    if (stride < width)
        return false;
    /* The last sampled row must lie entirely inside the plane. */
    if ((uint64_t)(height - 1u) * stride + width > (uint64_t)plane_len)
        return false;

    for (y = 0; y < height; y += row_step) {
        const uint8_t *row = plane + (size_t)y * stride;
        uint32_t x;

        for (x = 0; x < width; x++) {
            uint8_t v = row[x];

            total += v;
            if (v < lo)
                lo = v;
            if (v > hi)
                hi = v;
        }
        samples += width;
        rows++;
    }

    if (samples == 0u)
        return false;

    out->mean = (uint32_t)(total / samples);
    out->min = lo;
    out->max = hi;
    out->rows_sampled = rows;
    return true;
}
