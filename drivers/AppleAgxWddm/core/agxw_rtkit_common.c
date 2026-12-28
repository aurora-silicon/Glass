/* SPDX-License-Identifier: MIT */
/*
 * Shared ASCv4/v6 64-bit FIFO mailbox transport and RTKit v12 state machine
 * for AppleAgxWddm's 5 GPU boot cores (G14/G15/G16X/AGX3 + G18 128-bit
 * post-office callback).
 */

#include "agxw_rtkit_common.h"

#define RTKIT_MGMT_TYPE(m) ((uint32_t)(((m) >> 52) & 0xffu))
#define RTKIT_OSLOG_TYPE(m) ((uint32_t)(((m) >> 56) & 0xffu))
#define RTKIT_VA40 ((UINT64_C(1) << 40) - 1u)

static int rtkit_fail(struct agxw_g17_boot *b, const struct agxw_rtkit_transport *tr,
                      int status, uint64_t detail)
{
    if (tr != NULL && tr->on_fail != NULL)
        return tr->on_fail(b, status, detail);
    if (tr != NULL && tr->policy != NULL && tr->policy->fail_on_err)
        return agxw_boot_fail_trace(b, status, detail);
    return status;
}

static void rtkit_unexpected(struct agxw_g17_boot *b, uint32_t role,
                             const struct agxw_rtkit_policy *p, uint8_t ep, uint64_t m)
{
    if (!p->record_unexpected)
        return;
    b->trace.role[role].unexpected++;
    b->trace.role[role].last_unexpected = m;
    b->trace.role[role].last_unexpected_endpoint = ep;
}

void agxw_rtkit_asc_rx_fill(struct agxw_g17_boot *b, uint32_t role,
                            const struct agxw_asc_mbox_cfg *cfg)
{
    struct agxw_g17_rx_ring *ring;
    uint32_t win;

    if (b == NULL || cfg == NULL || role >= AGXW_G17_ROLES)
        return;
    if (agxw_boot_hw_held(b) || b->powered_off)
        return;

    ring = &b->roles[role].rx;
    win = cfg->fixed_window != 0u ? cfg->fixed_window : b->roles[role].window;

    while (ring->count < AGXW_G17_RX_RING) {
        uint64_t low = 0u, high = 0u;
        uint32_t slot;
        if (b->ops.rx_pop != NULL) {
            if (b->ops.rx_pop(b->ops.context, role, &low, &high) == 0)
                break;
        } else {
            if ((agxw_boot_r32(b, win, cfg->i2a_ctrl) & cfg->empty_mask) != 0u)
                break;
            low = agxw_boot_r64(b, win, cfg->i2a_recv0);
            high = agxw_boot_r64(b, win, cfg->i2a_recv1);
        }
        slot = (ring->head + ring->count) % AGXW_G17_RX_RING;
        ring->payload[slot] = low;
        ring->endpoint[slot] = (uint8_t)(high & 0xffu);
        if (cfg->check_high_nz && (high & UINT64_C(0xffffff00)) != 0u) {
            b->trace.role[role].unexpected++;
            b->trace.role[role].last_unexpected = high;
            b->trace.role[role].last_unexpected_endpoint = 0xffffffffu;
        }
        ring->count++;
        if (cfg->count_rx_on_fill)
            b->trace.role[role].received++;
    }
    if (cfg->barrier_after_rx)
        agxw_boot_barrier(b);
}

int agxw_rtkit_asc_tx_send(struct agxw_g17_boot *b, uint32_t role,
                           const struct agxw_asc_mbox_cfg *cfg, uint8_t ep, uint64_t payload,
                           uint32_t deadline_us,
                           void (*rx_drain_fn)(struct agxw_g17_boot *b, uint32_t role))
{
    uint32_t win;
    uint64_t start = 0u, iters = 0u;

    if (b == NULL || cfg == NULL || role >= AGXW_G17_ROLES)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    if (agxw_boot_hw_off(b))
        return AGXW_G17_BOOT_ERR_STATE;

    win = cfg->fixed_window != 0u ? cfg->fixed_window : b->roles[role].window;
    while ((agxw_boot_r32(b, win, cfg->a2i_ctrl) & cfg->full_mask) != 0u) {
        if (iters == 0u)
            start = agxw_boot_ticks(b);
        if (rx_drain_fn != NULL) {
            if (cfg->drain_all_started) {
                for (uint32_t r = 0u; r < AGXW_G17_ROLES; r++) {
                    if (b->roles[r].cpu_started)
                        rx_drain_fn(b, r);
                }
            } else {
                rx_drain_fn(b, role);
            }
        } else {
            agxw_rtkit_asc_rx_fill(b, role, cfg);
        }
        if (agxw_boot_timed_out(b, start, deadline_us, iters++, cfg->tx_max_iters) != 0)
            return AGXW_G17_BOOT_ERR_TIMEOUT;
        if (cfg->use_stall)
            agxw_boot_stall_us(b, cfg->tx_step_us);
        else
            agxw_boot_sleep_us(b, cfg->tx_step_us);
    }

    if (cfg->barrier_before_tx)
        agxw_boot_barrier(b);
    agxw_boot_w64(b, win, cfg->a2i_send0, payload);
    agxw_boot_w64(b, win, cfg->a2i_send1, (uint64_t)ep);
    if (cfg->barrier_after_tx)
        agxw_boot_barrier(b);
    b->trace.role[role].sent++;
    return 0;
}

static void tr_rx_fill(struct agxw_g17_boot *b, uint32_t role,
                       const struct agxw_rtkit_transport *tr)
{
    if (tr->rx_fill != NULL)
        tr->rx_fill(b, role);
    else if (tr->asc != NULL)
        agxw_rtkit_asc_rx_fill(b, role, tr->asc);
}

static int tr_tx_send(struct agxw_g17_boot *b, uint32_t role,
                      const struct agxw_rtkit_transport *tr, uint8_t ep, uint64_t payload,
                      int use_run_budget)
{
    const struct agxw_rtkit_policy *p = tr->policy;
    uint32_t deadline = (use_run_budget || b->running || b->warm) ? p->tx_run_us : p->tx_boot_us;
    int st;

    if (tr->tx_send != NULL)
        return tr->tx_send(b, role, ep, payload, deadline);
    st = agxw_rtkit_asc_tx_send(b, role, tr->asc, ep, payload, deadline, tr->rx_fill);
    if (st != 0) {
        return rtkit_fail(b, tr, st,
                          ((uint64_t)ep << 56) | (payload & UINT64_C(0x00ffffffffffffff)));
    }
    return 0;
}

int agxw_rtkit_send_startep(struct agxw_g17_boot *b, uint32_t role,
                            const struct agxw_rtkit_transport *tr, uint8_t ep)
{
    if (ep < 32u)
        b->trace.role[role].started_system_endpoints |= (UINT32_C(1) << ep);
    return tr_tx_send(b, role, tr, AGXW_RTKIT_EP_MGMT,
                      ((uint64_t)AGXW_RTKIT_MGMT_STARTEP << 52) | ((uint64_t)ep << 32) | 2u, 0);
}

static int handle_buffer_request(struct agxw_g17_boot *b, uint32_t role,
                                 const struct agxw_rtkit_transport *tr, uint8_t ep, uint64_t m,
                                 struct agxw_g17_buffer_state *state)
{
    const struct agxw_rtkit_policy *p = tr->policy;
    struct agxw_g17_role_trace *t = &b->trace.role[role];
    uint64_t size, iova, physical = 0u, reply;
    int is_oslog_fmt = (ep == AGXW_RTKIT_EP_OSLOG && !p->oslog_std_buf_req);

    if (is_oslog_fmt) {
        size = (m >> 36) & UINT64_C(0xfffff);
        iova = p->oslog_iova_shifted ? ((m & AGXW_RTKIT_IOVA36) << 12) : (m & AGXW_RTKIT_IOVA36);
    } else {
        uint64_t pages = (m >> 44) & 0xffu;
        if (pages == 0u && p->buffers == AGXW_RTKIT_COPROC_ALLOC)
            pages = 1u;
        size = pages << p->buf_page_shift;
        iova = m & AGXW_RTKIT_IOVA44;
    }

    if (p->buffers != AGXW_RTKIT_HOST_ALLOC) {
        if (iova != 0u) {
            /* COPROC_PLACES_BUFFERS: firmware supplied its own IOVA; echo unchanged. */
            if (state != NULL) {
                state->physical = iova;
                state->size = size;
                state->request = m;
                state->set = 1u;
            }
            return tr_tx_send(b, role, tr, ep, m, 0);
        }
        /* iova == 0: allocate coherent DMA buffer if size != 0. */
        if (size != 0u && b->ops.alloc_dma != NULL) {
            if (b->ops.alloc_dma(b->ops.context, role, ep, size, &physical) != 0 || physical == 0u)
                return rtkit_fail(b, tr, AGXW_G17_BOOT_ERR_DMA, m);
        } else if (size != 0u && p->buffers != AGXW_RTKIT_COPROC_OPTIONAL) {
            return rtkit_fail(b, tr, AGXW_G17_BOOT_ERR_DMA, m);
        }
        if (ep == AGXW_RTKIT_EP_CRASHLOG && p->buffers == AGXW_RTKIT_COPROC_OPTIONAL)
            t->crashlog_request = physical & AGXW_RTKIT_IOVA44;
        if (state != NULL) {
            state->physical = physical;
            state->size = size;
            state->request = m;
            state->set = 1u;
        }
        if (is_oslog_fmt) {
            reply = ((uint64_t)AGXW_RTKIT_BUF_REQUEST << 56) | (size << 36) |
                    (physical & AGXW_RTKIT_IOVA36);
        } else {
            reply = (m & ~AGXW_RTKIT_IOVA44) | (physical & AGXW_RTKIT_IOVA44);
        }
        return tr_tx_send(b, role, tr, ep, reply, 0);
    }

    /* Strict AP-allocates-buffers path (AGX3 / G18). */
    t->last_dma_request = m;
    if (size == 0u) {
        t->refused_requests++;
        return 0;
    }
    if (state != NULL && state->set) {
        if (state->request != m) {
            t->refused_requests++;
            return 0;
        }
        physical = state->physical;
    } else {
        if (iova != 0u || state == NULL) {
            t->refused_requests++;
            return 0;
        }
        if (b->ops.alloc_dma == NULL ||
            b->ops.alloc_dma(b->ops.context, role, ep, size, &physical) != 0 ||
            physical == 0u || (physical & 0xfffu) != 0u || physical > AGXW_RTKIT_IOVA44 ||
            (is_oslog_fmt && (physical >> 12) > AGXW_RTKIT_IOVA36))
            return rtkit_fail(b, tr, AGXW_G17_BOOT_ERR_DMA, ((uint64_t)ep << 56) | size);
        state->request = m;
        state->physical = physical;
        state->size = size;
        state->set = 1u;
        t->dma_requests++;
        t->last_dma_physical = physical;
    }
    if (is_oslog_fmt)
        reply = (UINT64_C(1) << 56) | (size << 36) | (physical >> 12);
    else
        reply = ((uint64_t)AGXW_RTKIT_BUF_REQUEST << 52) | ((size >> 12) << 44) | physical;
    return tr_tx_send(b, role, tr, ep, reply, 0);
}

static int handle_mgmt(struct agxw_g17_boot *b, uint32_t role,
                       const struct agxw_rtkit_transport *tr, uint64_t m)
{
    const struct agxw_rtkit_policy *p = tr->policy;
    struct agxw_g17_role *r = &b->roles[role];
    struct agxw_g17_role_trace *t = &b->trace.role[role];
    int st;

    switch (RTKIT_MGMT_TYPE(m)) {
    case AGXW_RTKIT_MGMT_HELLO: {
        uint32_t minver = (uint32_t)(m & 0xffffu);
        uint32_t maxver = (uint32_t)((m >> 16) & 0xffffu);
        uint32_t v = maxver < p->max_ver ? maxver : p->max_ver;
        t->hello = m;
        if (minver > p->max_ver || maxver < p->min_ver || v < minver)
            return rtkit_fail(b, tr, AGXW_G17_BOOT_ERR_PROTOCOL, m);
        t->version = v;
        r->hello_done = 1u;
        return tr_tx_send(b, role, tr, AGXW_RTKIT_EP_MGMT,
                          ((uint64_t)AGXW_RTKIT_MGMT_HELLO_REPLY << 52) |
                              ((uint64_t)v << 16) | (uint64_t)v,
                          0);
    }
    case AGXW_RTKIT_MGMT_EPMAP: {
        uint32_t bitmap = (uint32_t)(m & UINT32_MAX);
        uint32_t base = (uint32_t)((m >> 32) & 0x7u);
        int last = (m & (UINT64_C(1) << 51)) != 0u;
        t->epmap_messages++;
        r->endpoints[base] |= bitmap;
        t->endpoint_bitmap[base] = r->endpoints[base];

        if (p->allow_warm_epmap && b->warm) {
            st = tr_tx_send(b, role, tr, AGXW_RTKIT_EP_MGMT,
                            ((uint64_t)AGXW_RTKIT_MGMT_EPMAP << 52) | ((uint64_t)base << 32) |
                                (uint64_t)bitmap | (last ? (UINT64_C(1) << 51) : UINT64_C(3)),
                            0);
            if (st == 0 && last)
                r->epmap_done = 1u;
            return st;
        }

        {
            uint64_t tail = last ? (UINT64_C(1) << 51) : (p->epmap_cont_bit0 ? UINT64_C(1) : 0u);
            st = tr_tx_send(b, role, tr, AGXW_RTKIT_EP_MGMT,
                            ((uint64_t)AGXW_RTKIT_MGMT_EPMAP << 52) | ((uint64_t)base << 32) | tail,
                            0);
        }
        if (st != 0 || !last)
            return st;

        if (p->epmap_autostart_mask != 0u) {
            for (uint8_t ep = 1u; ep < 0x20u; ep++) {
                uint32_t bit = UINT32_C(1) << ep;
                if ((r->endpoints[0] & bit) == 0u)
                    continue;
                if ((p->epmap_autostart_mask & bit) != 0u) {
                    if ((t->started_system_endpoints & bit) == 0u) {
                        st = agxw_rtkit_send_startep(b, role, tr, ep);
                        if (st != 0)
                            return st;
                    }
                } else if (ep != AGXW_RTKIT_EP_COREANALYTICS && p->allow_warm_epmap) {
                    rtkit_unexpected(b, role, p, ep, m);
                }
            }
        }
        r->epmap_done = 1u;
        if (p->send_pwr_on_epmap) {
            return tr_tx_send(b, role, tr, AGXW_RTKIT_EP_MGMT,
                              ((uint64_t)AGXW_RTKIT_MGMT_IOP_PWR_SET << 52) | AGXW_RTKIT_POWER_ON,
                              0);
        }
        return 0;
    }
    case AGXW_RTKIT_MGMT_IOP_PWR_ACK:
        r->iop_ack = 1u;
        t->iop_power = (uint32_t)(m & 0xffffu);
        if (p->send_pwr_on_epmap) {
            return tr_tx_send(b, role, tr, AGXW_RTKIT_EP_MGMT,
                              ((uint64_t)AGXW_RTKIT_MGMT_AP_PWR << 52) | AGXW_RTKIT_POWER_ON, 0);
        }
        return 0;
    case AGXW_RTKIT_MGMT_AP_PWR:
        r->ap_ack = 1u;
        t->ap_power = (uint32_t)(m & 0xffffu);
        return 0;
    default:
        rtkit_unexpected(b, role, p, AGXW_RTKIT_EP_MGMT, m);
        return 0;
    }
}

int agxw_rtkit_handle_message(struct agxw_g17_boot *b, uint32_t role,
                              const struct agxw_rtkit_transport *tr, uint8_t ep, uint64_t msg)
{
    const struct agxw_rtkit_policy *p = tr->policy;
    struct agxw_g17_role *r = &b->roles[role];
    struct agxw_g17_role_trace *t = &b->trace.role[role];

    if (p->count_rx_in_handler)
        t->received++;

    if (ep > p->last_app_ep ||
        (ep == AGXW_RTKIT_EP_COREANALYTICS && !p->accept_coreanalytics) ||
        (ep == AGXW_RTKIT_EP_TRACEKIT && !p->accept_tracekit)) {
        rtkit_unexpected(b, role, p, ep, msg);
        return 0;
    }
    if (ep >= AGXW_RTKIT_EP_INITDATA) {
        if (ep == AGXW_RTKIT_EP_INITDATA) {
            if (p->handle_initdata_ack &&
                (p->initdata_ack_exact ? (msg == AGXW_RTKIT_INITDATA_ACK)
                                       : ((msg >> 48) == 0x09u))) {
                r->acked = 1u;
                t->initdata_acked = 1u;
                return 0;
            }
            if (msg == AGXW_RTKIT_MSG_EVENTS) {
                if (p->msg_events_mode == 1u)
                    return 0;
                if (p->msg_events_mode == 2u) {
                    b->trace.reports_drained++;
                    return 0;
                }
            }
        }
        if (t->app_count < AGXW_G17_TRACE_APP_MESSAGES) {
            t->app[t->app_count] = msg;
            t->app_endpoint[t->app_count] = ep;
            t->app_count++;
        } else if (p->buffers == AGXW_RTKIT_HOST_ALLOC) {
            t->app_count++;
        }
        return 0;
    }

    switch (ep) {
    case AGXW_RTKIT_EP_MGMT:
        return handle_mgmt(b, role, tr, msg);

    case AGXW_RTKIT_EP_CRASHLOG: {
        uint32_t mtype = RTKIT_MGMT_TYPE(msg);
        if (p->buffers == AGXW_RTKIT_ECHO_ONLY) {
            uint32_t req = (uint32_t)((msg >> 52) & 0xfu);
            if (req == AGXW_RTKIT_BUF_REQUEST && !r->crashlog_set) {
                t->crashlog_request = msg;
                if (p->crashlog_mark_match)
                    t->crashlog_matches_view = 1u;
                int st = tr_tx_send(b, role, tr, ep, msg, 0);
                if (st == 0)
                    r->crashlog_set = 1u;
                return st;
            }
            if (tr->on_crash != NULL)
                tr->on_crash(b, role, msg);
            r->crashed = 1u;
            t->crashed = 1u;
            t->last_unexpected = msg;
            t->last_unexpected_endpoint = ep;
            return rtkit_fail(b, tr, AGXW_G17_BOOT_ERR_CRASHED, msg);
        }
        if (mtype != AGXW_RTKIT_BUF_REQUEST) {
            if (p->buffers != AGXW_RTKIT_HOST_ALLOC) {
                r->crashed = 1u;
                t->crashed = 1u;
                return rtkit_fail(b, tr, AGXW_G17_BOOT_ERR_CRASHED, msg);
            }
            rtkit_unexpected(b, role, p, ep, msg);
            return 0;
        }
        if (p->crashlog_once && r->crashlog_set) {
            if (tr->on_crash != NULL)
                tr->on_crash(b, role, msg);
            r->crashed = 1u;
            t->crashed = 1u;
            return rtkit_fail(b, tr, AGXW_G17_BOOT_ERR_CRASHED,
                              ((uint64_t)role << 63) | (msg & AGXW_RTKIT_IOVA44));
        }
        r->crashlog_set = 1u;
        if (p->crashlog_mark_match) {
            t->crashlog_request = msg;
            t->crashlog_matches_view = 1u;
        }
        if ((msg & AGXW_RTKIT_IOVA44) == 0u) {
            /* A crash buffer must never replace the IOReport allocation. */
            struct agxw_g17_buffer_state crash = {0};
            return handle_buffer_request(b, role, tr, ep, msg, &crash);
        }
        t->crashlog_request = p->buffers == AGXW_RTKIT_COPROC_OPTIONAL
                                  ? (msg & AGXW_RTKIT_IOVA44) : msg;
        if (p->crashlog_check_view) {
            t->crashlog_matches_view =
                ((msg & AGXW_RTKIT_IOVA44) & RTKIT_VA40) == b->trace.crash_view_va[role] ? 1u : 0u;
        }
        return tr_tx_send(b, role, tr, ep, msg, 0);
    }

    case AGXW_RTKIT_EP_SYSLOG:
        if (p->buffers == AGXW_RTKIT_ECHO_ONLY) {
            t->syslog_logs++;
            if (((msg >> 52) & 0xfu) == AGXW_RTKIT_BUF_REQUEST)
                return tr_tx_send(b, role, tr, ep, msg, 0);
            return 0;
        }
        if (RTKIT_MGMT_TYPE(msg) == AGXW_RTKIT_BUF_REQUEST)
            return handle_buffer_request(b, role, tr, ep, msg, &r->syslog);
        if (RTKIT_MGMT_TYPE(msg) == AGXW_RTKIT_SYSLOG_LOG) {
            t->syslog_logs++;
            return tr_tx_send(b, role, tr, ep, msg, 1);
        }
        if (RTKIT_MGMT_TYPE(msg) == AGXW_RTKIT_SYSLOG_INIT) {
            if (p->echo_syslog_init)
                return tr_tx_send(b, role, tr, ep, msg, 1);
            return 0;
        }
        if (p->echo_debug_nonbuf) {
            t->syslog_logs++;
            return tr_tx_send(b, role, tr, ep, msg, 1);
        }
        rtkit_unexpected(b, role, p, ep, msg);
        return 0;

    case AGXW_RTKIT_EP_IOREPORT:
        if (p->buffers == AGXW_RTKIT_ECHO_ONLY) {
            if (((msg >> 52) & 0xfu) == AGXW_RTKIT_BUF_REQUEST)
                return tr_tx_send(b, role, tr, ep, msg, 0);
            return 0;
        }
        if (RTKIT_MGMT_TYPE(msg) == AGXW_RTKIT_BUF_REQUEST)
            return handle_buffer_request(b, role, tr, ep, msg, &r->ioreport);
        if (RTKIT_MGMT_TYPE(msg) == AGXW_RTKIT_IOREPORT_ECHO_A ||
            RTKIT_MGMT_TYPE(msg) == AGXW_RTKIT_IOREPORT_ECHO_B || p->echo_debug_nonbuf)
            return tr_tx_send(b, role, tr, ep, msg, 1);
        rtkit_unexpected(b, role, p, ep, msg);
        return 0;

    case AGXW_RTKIT_EP_OSLOG:
        if (p->buffers == AGXW_RTKIT_ECHO_ONLY) {
            t->oslog_logs++;
            if (((msg >> 52) & 0xfu) == AGXW_RTKIT_BUF_REQUEST)
                return tr_tx_send(b, role, tr, ep, msg, 0);
            return 0;
        }
        if (p->oslog_std_buf_req) {
            if (RTKIT_MGMT_TYPE(msg) == AGXW_RTKIT_BUF_REQUEST)
                return handle_buffer_request(b, role, tr, ep, msg, &r->oslog);
            t->oslog_logs++;
            return tr_tx_send(b, role, tr, ep, msg, 1);
        }
        if (RTKIT_OSLOG_TYPE(msg) == AGXW_RTKIT_BUF_REQUEST)
            return handle_buffer_request(b, role, tr, ep, msg, &r->oslog);
        if (RTKIT_OSLOG_TYPE(msg) == AGXW_RTKIT_OSLOG_LOG) {
            t->oslog_logs++;
            if (p->echo_oslog_log)
                return tr_tx_send(b, role, tr, ep, msg, 1);
            return 0;
        }
        if (RTKIT_OSLOG_TYPE(msg) < 3u || RTKIT_OSLOG_TYPE(msg) > 5u)
            rtkit_unexpected(b, role, p, ep, msg);
        return 0;

    case AGXW_RTKIT_EP_COREANALYTICS:
    case AGXW_RTKIT_EP_DEBUG:
    case AGXW_RTKIT_EP_TRACEKIT:
        if (p->buffers == AGXW_RTKIT_ECHO_ONLY) {
            if (((msg >> 52) & 0xfu) == AGXW_RTKIT_BUF_REQUEST)
                return tr_tx_send(b, role, tr, ep, msg, 0);
            return 0;
        }
        if (p->buffers != AGXW_RTKIT_HOST_ALLOC && RTKIT_MGMT_TYPE(msg) == AGXW_RTKIT_BUF_REQUEST)
            return handle_buffer_request(b, role, tr, ep, msg, NULL);
        if (p->echo_debug_nonbuf)
            return tr_tx_send(b, role, tr, ep, msg, 1);
        return 0;

    default:
        rtkit_unexpected(b, role, p, ep, msg);
        return 0;
    }
}

int agxw_rtkit_service(struct agxw_g17_boot *b, const struct agxw_rtkit_transport *tr)
{
    uint32_t nroles;

    if (b == NULL || tr == NULL || tr->policy == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    nroles = tr->policy->num_roles;
    if (nroles > AGXW_G17_ROLES)
        nroles = AGXW_G17_ROLES;

    for (uint32_t role = 0u; role < nroles; role++) {
        struct agxw_g17_rx_ring *ring = &b->roles[role].rx;
        if (nroles > 1u && !b->roles[role].cpu_started)
            continue;
        tr_rx_fill(b, role, tr);
        while (ring->count > 0u) {
            uint64_t m = ring->payload[ring->head];
            uint8_t ep = ring->endpoint[ring->head];
            int st;
            ring->head = (ring->head + 1u) % AGXW_G17_RX_RING;
            ring->count--;
            if (!tr->policy->count_rx_in_handler &&
                (tr->asc == NULL || !tr->asc->count_rx_on_fill))
                b->trace.role[role].received++;
            st = agxw_rtkit_handle_message(b, role, tr, ep, m);
            if (st != 0)
                return st;
            if (ring->count == 0u)
                tr_rx_fill(b, role, tr);
        }
    }
    return 0;
}

static int rtkit_wait_flag(struct agxw_g17_boot *b, uint32_t role,
                           const struct agxw_rtkit_transport *tr, const uint8_t *flag,
                           uint32_t wait_us, uint32_t step_us, uint64_t max_iters,
                           uint64_t err_tag)
{
    uint64_t start = agxw_boot_ticks(b);
    for (uint64_t i = 0u; !(*flag); i++) {
        int st = agxw_rtkit_service(b, tr);
        if (st != 0)
            return st;
        if (*flag)
            return 0;
        if (agxw_boot_timed_out(b, start, wait_us, i, max_iters) != 0)
            return rtkit_fail(b, tr, AGXW_G17_BOOT_ERR_TIMEOUT, err_tag | role);
        agxw_boot_sleep_us(b, step_us);
    }
    return 0;
}

int agxw_rtkit_boot_role(struct agxw_g17_boot *b, uint32_t role,
                         const struct agxw_rtkit_transport *tr,
                         uint32_t wait_us, uint32_t step_us, uint64_t max_iters)
{
    struct agxw_g17_role *r;
    int st;

    if (b == NULL || tr == NULL || tr->policy == NULL || role >= AGXW_G17_ROLES)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    r = &b->roles[role];

    if ((st = rtkit_wait_flag(b, role, tr, &r->epmap_done, wait_us, step_us, max_iters, 0x100u)) != 0 ||
        (st = rtkit_wait_flag(b, role, tr, &r->iop_ack, wait_us, step_us, max_iters, 0x200u)) != 0)
        return st;
    if (!tr->policy->send_pwr_on_epmap) {
        r->ap_ack = 0u;
        if ((st = tr_tx_send(b, role, tr, AGXW_RTKIT_EP_MGMT,
                             ((uint64_t)AGXW_RTKIT_MGMT_AP_PWR << 52) | AGXW_RTKIT_POWER_ON, 0)) != 0)
            return st;
    }
    if ((st = rtkit_wait_flag(b, role, tr, &r->ap_ack, wait_us, step_us, max_iters, 0x300u)) != 0)
        return st;
    if ((b->trace.role[role].ap_power & 0xffu) != AGXW_RTKIT_POWER_ON)
        return rtkit_fail(b, tr, AGXW_G17_BOOT_ERR_PROTOCOL, b->trace.role[role].ap_power);
    return 0;
}
