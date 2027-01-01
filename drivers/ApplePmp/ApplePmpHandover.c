/* SPDX-License-Identifier: MIT */
#include "ApplePmpHandover.h"

#include <string.h>

static uint32_t record_crc(const struct apple_pmp_handover_record *r)
{
    return AuraPmpCrc32((const uint8_t *)r + sizeof(r->crc), (uint32_t)(sizeof(*r) - sizeof(r->crc)));
}

/* In the order of the record. */
static struct ntasi_rtkit_shared_buffer *shared_buffer(struct ntasi_rtkit_runtime *rt, uint32_t i)
{
    struct ntasi_rtkit_shared_buffer *all[APPLE_PMP_HANDOVER_BUFFERS] = {
        &rt->crashlog, &rt->syslog, &rt->ioreport, &rt->oslog,
    };

    return all[i];
}

void apple_pmp_handover_save(struct apple_pmp_handover_record *r, const struct apple_pmp_session *s,
                             uint32_t handoff_crc)
{
    uint32_t i;

    memset(r, 0, sizeof(*r));
    r->magic = APPLE_PMP_HANDOVER_MAGIC;
    r->version = APPLE_PMP_HANDOVER_VERSION;
    r->size = (uint32_t)sizeof(*r);
    r->handoff_crc = handoff_crc;
    apple_pmp_dart_save(s->dart, &r->dart);

    r->rtkit.iop_power = (uint32_t)s->rtkit->iop_power;
    r->rtkit.ap_power = (uint32_t)s->rtkit->ap_power;
    r->rtkit.hello_version = s->rtkit->hello_version;
    r->rtkit.system_endpoints = s->rtkit->system_endpoints;
    memcpy(r->rtkit.started, s->rtkit->started_endpoints, sizeof(r->rtkit.started));
    memcpy(r->rtkit.advertised, s->rtkit->advertised_endpoints, sizeof(r->rtkit.advertised));
    r->rtkit.optional_failed = s->rtkit->optional_endpoints_failed;
    r->rtkit.inherited_buffers = s->rtkit->inherited_buffers;
    for (i = 0; i < APPLE_PMP_HANDOVER_BUFFERS; i++) {
        const struct ntasi_rtkit_shared_buffer *b = shared_buffer(s->rtkit, i);

        r->rtkit.buffers[i].dva = b->device_address;
        r->rtkit.buffers[i].size = b->size;
        r->rtkit.buffers[i].ours = b->cpu_address != NULL ? 1u : 0u;
    }

    r->proto.iova_table_sent = s->proto->iova_table_sent ? 1u : 0u;
    r->proto.pio_mapped = s->proto->pio_mapped ? 1u : 0u;
    r->proto.has_value_buf = s->proto->has_value_buf ? 1u : 0u;
    r->proto.pwr_cmd_failed = s->proto->pwr_cmd_failed ? 1u : 0u;
    r->proto.v1_ready = s->proto->v1_ready ? 1u : 0u;
    r->proto.malloc_live = s->proto->pmp_malloc_live;
    r->proto.malloc_bytes = s->proto->pmp_malloc_bytes;
    r->proto.ioreg_total_seen = s->proto->ioreg_total_seen;
    r->proto.ioreg_count = s->proto->ioreg_count;
    r->proto.value_buf_dva = s->proto->value_buf_dva;
    r->proto.v1_shmem_dva = s->proto->v1_shmem_va != NULL ? s->proto->v1_shmem_dva : 0u;
    memcpy(r->proto.ioregs, s->proto->ioregs, sizeof(r->proto.ioregs));

    r->report.mc_initialized = s->report->mc_initialized ? 1u : 0u;
    r->report.agx_enabled = s->report->agx_enabled ? 1u : 0u;
    r->report.floor_admitted = s->report->floor_admitted ? 1u : 0u;
    r->report.floor_faulted = s->report->floor_faulted ? 1u : 0u;
    r->crc = record_crc(r);
}

enum apple_pmp_handover_result
apple_pmp_handover_plan(bool running, bool ours, const struct apple_pmp_handover_record *record,
                        size_t length, uint32_t handoff_crc)
{
    if (!running)
        return APPLE_PMP_HANDOVER_BOOT; /* V1 */
    if (!ours)
        return APPLE_PMP_HANDOVER_FOREIGN; /* V2 */
    if (record == NULL)
        return APPLE_PMP_HANDOVER_NO_RECORD; /* V3 */
    if (length != sizeof(*record) || record->magic != APPLE_PMP_HANDOVER_MAGIC ||
        record->version != APPLE_PMP_HANDOVER_VERSION || record->size != sizeof(*record) ||
        record->crc != record_crc(record) ||       /* V5 */
        record->handoff_crc != handoff_crc ||      /* V4 */
        record->proto.ioreg_count > APPLE_PMP_MAX_IOREG_ENTRIES) /* V7 */
        return APPLE_PMP_HANDOVER_BAD_RECORD;
    return APPLE_PMP_HANDOVER_TAKE;
}

static bool load_rtkit(const struct apple_pmp_handover_rtkit *r, struct ntasi_rtkit_runtime *rt,
                       struct apple_pmp_dart *dart)
{
    uint32_t i;

    rt->iop_power = (enum ntasi_rtkit_power_state)r->iop_power;
    rt->ap_power = (enum ntasi_rtkit_power_state)r->ap_power;
    rt->hello_version = r->hello_version;
    rt->system_endpoints = r->system_endpoints;
    memcpy(rt->started_endpoints, r->started, sizeof(rt->started_endpoints));
    memcpy(rt->advertised_endpoints, r->advertised, sizeof(rt->advertised_endpoints));
    rt->optional_endpoints_failed = r->optional_failed;
    rt->inherited_buffers = r->inherited_buffers;
    for (i = 0; i < APPLE_PMP_HANDOVER_BUFFERS; i++) {
        struct ntasi_rtkit_shared_buffer *b = shared_buffer(rt, i);
        size_t room = 0;

        b->device_address = r->buffers[i].dva;
        b->size = (size_t)r->buffers[i].size;
        if (r->buffers[i].ours == 0u)
            continue;
        b->cpu_address = apple_pmp_dart_lookup(dart, b->device_address, &room);
        if (b->cpu_address == NULL || b->size > room)
            return false;
    }
    rt->boot_step = NTASI_RTKIT_BOOT_STEP_DONE;
    rt->booted = true;
    return true;
}

static bool load_protocol(const struct apple_pmp_handover_protocol *r, struct apple_pmp_protocol *p)
{
    size_t room = 0;

    p->iova_table_sent = r->iova_table_sent != 0u;
    p->pio_mapped = r->pio_mapped != 0u;
    p->has_value_buf = r->has_value_buf != 0u;
    p->value_buf_dva = r->value_buf_dva; /* looked up at each use */
    p->pwr_cmd_failed = r->pwr_cmd_failed != 0u;
    p->pmp_malloc_live = r->malloc_live;
    p->pmp_malloc_bytes = r->malloc_bytes;
    p->ioreg_total_seen = r->ioreg_total_seen;
    p->ioreg_count = r->ioreg_count;
    memcpy(p->ioregs, r->ioregs, sizeof(p->ioregs));
    p->v1_ready = r->v1_ready != 0u;
    p->v1_shmem_dva = r->v1_shmem_dva;
    if (r->v1_shmem_dva == 0u)
        return true; /* not asked for yet */
    p->v1_shmem_va = apple_pmp_dart_lookup(p->dart, r->v1_shmem_dva, &room);
    return p->v1_shmem_va != NULL && room >= APPLE_PMP_V1_SHMEM_SIZE && /* V7 */
           (r->v1_shmem_dva & (APPLE_PMP_DART_PAGE_SIZE - 1u)) == 0u;
}

static void cleanup_failed_load(struct apple_pmp_session *s)
{
    uint32_t i;

    for (i = 0; i < APPLE_PMP_HANDOVER_BUFFERS; i++)
        shared_buffer(s->rtkit, i)->cpu_address = NULL;
    s->proto->v1_shmem_va = NULL;
    apple_pmp_dart_unmap(s->dart);
}

static bool pmp_v1_is_live(const struct apple_pmp_session *s)
{
    uint32_t status;

    if (s == NULL || s->proto == NULL || s->rtkit == NULL || s->rtkit->asc == NULL)
        return false;
    if (!s->proto->v1_ready || s->proto->v1_shmem_va == NULL || s->rtkit->crashed)
        return false;
    /*
     * V15: Probe live PMPv1 ASC + mailbox hardware readiness (read-only) rather
     * than trusting the copied r->v1_ready bit alone. Rejects a halted core,
     * a stopped/dead core (or 0xFFFFFFFF bus fault), or a wedged A2I mailbox.
     */
    if (!ntasi_asc_cpu_running(s->rtkit->asc))
        return false;
    status = ntasi_asc_cpu_status(s->rtkit->asc);
    if ((status & NTASI_ASC_CPU_STATUS_STOPPED) != 0u)
        return false;
    if (!ntasi_asc_can_send(s->rtkit->asc))
        return false;
    return true;
}

enum apple_pmp_handover_result
apple_pmp_handover_load(const struct apple_pmp_handover_record *r, struct apple_pmp_session *s,
                        const struct apple_pmp_dart_ops *dart_ops, uint32_t dart_type,
                        uint32_t dart_sid)
{
    memset(s->dart, 0, sizeof(*s->dart));
    if (dart_type != AURA_PMP_DART_NONE
            ? apple_pmp_dart_resume(s->dart, dart_ops, dart_type, dart_sid, &r->dart) !=
                  APPLE_PMP_DART_OK
            : r->dart.dart_type != AURA_PMP_DART_NONE)
        return APPLE_PMP_HANDOVER_MOVED;
    if (!load_rtkit(&r->rtkit, s->rtkit, s->dart) || !load_protocol(&r->proto, s->proto)) {
        cleanup_failed_load(s);
        return APPLE_PMP_HANDOVER_MOVED;
    }

    apple_pmp_report_display_words(s->report);
    s->report->boot_devs_claimed = true;
    s->report->mc_initialized = r->report.mc_initialized != 0u;
    s->report->agx_enabled = r->report.agx_enabled != 0u;
    s->report->floor_admitted = r->report.floor_admitted != 0u; /* V13 */
    s->report->floor_faulted = r->report.floor_faulted != 0u;

    if (s->proto->profile->pmp_v1 ? !pmp_v1_is_live(s) : !apple_pmp_report_is_ready(s->report)) {
        cleanup_failed_load(s);
        return APPLE_PMP_HANDOVER_SILENT; /* V15 */
    }
    return APPLE_PMP_HANDOVER_TAKE;
}
