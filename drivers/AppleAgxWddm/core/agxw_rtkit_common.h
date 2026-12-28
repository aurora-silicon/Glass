/* SPDX-License-Identifier: MIT */
#ifndef AGXW_RTKIT_COMMON_H
#define AGXW_RTKIT_COMMON_H

/*
 * Shared ASCv4/v6 64-bit FIFO mailbox transport (with callback override for
 * G18's 128-bit post-office) and shared RTKit v12 HELLO/EPMAP/BUF_REQUEST
 * state machine across all 5 AppleAgxWddm GPU boot cores.
 */

#include <stddef.h>
#include <stdint.h>

#include "agxw_agx3_boot.h"
#include "agxw_boot_common.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AGXW_RTKIT_EP_MGMT 0x00u
#define AGXW_RTKIT_EP_CRASHLOG 0x01u
#define AGXW_RTKIT_EP_SYSLOG 0x02u
#define AGXW_RTKIT_EP_DEBUG 0x03u
#define AGXW_RTKIT_EP_IOREPORT 0x04u
#define AGXW_RTKIT_EP_COREANALYTICS 0x07u
#define AGXW_RTKIT_EP_OSLOG 0x08u
#define AGXW_RTKIT_EP_TRACEKIT 0x0au
#define AGXW_RTKIT_EP_INITDATA 0x20u
#define AGXW_RTKIT_EP_CONTROL 0x21u

#define AGXW_RTKIT_MGMT_HELLO 1u
#define AGXW_RTKIT_MGMT_HELLO_REPLY 2u
#define AGXW_RTKIT_MGMT_STARTEP 5u
#define AGXW_RTKIT_MGMT_IOP_PWR_SET 6u
#define AGXW_RTKIT_MGMT_IOP_PWR_ACK 7u
#define AGXW_RTKIT_MGMT_EPMAP 8u
#define AGXW_RTKIT_MGMT_AP_PWR 11u

#define AGXW_RTKIT_BUF_REQUEST 1u
#define AGXW_RTKIT_SYSLOG_LOG 5u
#define AGXW_RTKIT_SYSLOG_INIT 8u
#define AGXW_RTKIT_IOREPORT_ECHO_A 8u
#define AGXW_RTKIT_IOREPORT_ECHO_B 12u
#define AGXW_RTKIT_OSLOG_LOG 2u
#define AGXW_RTKIT_POWER_ON 0x20u
#define AGXW_RTKIT_IOVA44 ((UINT64_C(1) << 44) - 1u)
#define AGXW_RTKIT_IOVA36 ((UINT64_C(1) << 36) - 1u)
#define AGXW_RTKIT_INITDATA_ACK UINT64_C(0x0009000000000000)
#define AGXW_RTKIT_MSG_EVENTS UINT64_C(0x0042000000000000)

struct agxw_asc_mbox_cfg {
    uint32_t a2i_ctrl;
    uint32_t a2i_send0;
    uint32_t a2i_send1;
    uint32_t i2a_ctrl;
    uint32_t i2a_recv0;
    uint32_t i2a_recv1;
    uint32_t full_mask;
    uint32_t empty_mask;
    uint32_t tx_step_us;
    uint64_t tx_max_iters;
    uint32_t fixed_window;     /* if non-zero, overrides b->roles[role].window */
    uint8_t use_stall;         /* 1 = stall_us, 0 = sleep_us while waiting for TX */
    uint8_t check_high_nz;     /* 1 = record unexpected if high & 0xffffff00 != 0 */
    uint8_t barrier_after_rx;  /* 1 = barrier after rx_fill */
    uint8_t barrier_before_tx; /* 1 = barrier before A2I writes */
    uint8_t barrier_after_tx;  /* 1 = barrier after A2I writes */
    uint8_t count_rx_on_fill;  /* 1 = bump trace.role[role].received during rx_fill */
    uint8_t drain_all_started; /* 1 = drain all started roles when TX FIFO full */
};

enum agxw_rtkit_buffers {
    AGXW_RTKIT_HOST_ALLOC,       /* AGX3/G18 require an AP-provided buffer. */
    AGXW_RTKIT_COPROC_ALLOC,     /* G14 requests at least one page for a zero IOVA. */
    AGXW_RTKIT_COPROC_OPTIONAL,  /* G16X can echo zero without an allocator. */
    AGXW_RTKIT_ECHO_ONLY,        /* G15 echoes firmware-provided requests. */
};

struct agxw_rtkit_policy {
    uint32_t min_ver;
    uint32_t max_ver;
    uint32_t tx_boot_us;
    uint32_t tx_run_us;
    uint32_t epmap_autostart_mask; /* bitmask of system endpoints 1..31 to STARTEP on last EPMAP */
    uint8_t num_roles;             /* 1 (G14/G15/G16X) or AGXW_G17_ROLES (AGX3/G18) */
    enum agxw_rtkit_buffers buffers;
    uint8_t last_app_ep;           /* last application endpoint routed to the role trace */
    uint8_t accept_coreanalytics;
    uint8_t accept_tracekit;
    uint8_t allow_warm_epmap;      /* 1 = AGX3 warm restart EPMAP reply */
    uint8_t epmap_cont_bit0;       /* 1 = set bit 0 on non-last EPMAP reply (all except G16X) */
    uint8_t send_pwr_on_epmap;     /* 1 = G16X sends IOP PWR ON at EPMAP last & AP PWR on IOP ACK */
    uint8_t buf_page_shift;        /* 14 (G14 16 KiB) or 12 (G16X/AGX3/G18 4 KiB) */
    uint8_t oslog_std_buf_req;     /* 1 = G14 treats OSLOG like 44-bit IOVA + 16K pages */
    uint8_t oslog_iova_shifted;    /* 1 = AGX3/G18 OSLOG uses iova<<12 / phys>>12 */
    uint8_t echo_oslog_log;        /* 1 = echo OSLOG_LOG (G14/G16X); 0 = silent (AGX3/G18) */
    uint8_t echo_syslog_init;      /* 1 = echo SYSLOG_INIT (G14/G16X); 0 = silent (AGX3/G18) */
    uint8_t echo_debug_nonbuf;     /* 1 = echo non-buf DEBUG/TRACEKIT msgs (G14) */
    uint8_t crashlog_once;         /* 1 = second crashlog msg triggers crash (G15/AGX3/G18) */
    uint8_t crashlog_check_view;   /* 1 = AGX3 checks crash_view_va */
    uint8_t crashlog_mark_match;   /* 1 = G14/G15 unconditionally sets crashlog_matches_view=1 */
    uint8_t handle_initdata_ack;   /* 1 = G16X/AGX3/G18 recognize INITDATA_ACK */
    uint8_t initdata_ack_exact;    /* 1 = exact msg==INITDATA_ACK (AGX3/G18), 0 = (msg>>48)==9 (G16X) */
    uint8_t msg_events_mode;       /* 0 = app[] (AGX3/G14), 1 = ignore (G15/G18), 2 = reports_drained++ (G16X) */
    uint8_t count_rx_in_handler;   /* 1 = bump received in handle_message */
    uint8_t record_unexpected;     /* 1 = record unexpected messages in trace */
    uint8_t fail_on_err;           /* 1 = call on_fail / agxw_boot_fail_trace on errors */
};

struct agxw_rtkit_transport {
    const struct agxw_asc_mbox_cfg *asc; /* NULL when custom rx_fill & tx_send supplied (G18) */
    const struct agxw_rtkit_policy *policy;
    void (*rx_fill)(struct agxw_g17_boot *b, uint32_t role);
    int (*tx_send)(struct agxw_g17_boot *b, uint32_t role, uint8_t ep, uint64_t payload,
                   uint32_t deadline_us);
    void (*on_crash)(struct agxw_g17_boot *b, uint32_t role, uint64_t msg);
    int (*on_fail)(struct agxw_g17_boot *b, int status, uint64_t detail);
};

/* Default ASCv4/v6 64-bit FIFO helpers (also directly callable by G14/G15/G16X/AGX3). */
void agxw_rtkit_asc_rx_fill(struct agxw_g17_boot *b, uint32_t role,
                            const struct agxw_asc_mbox_cfg *cfg);
int agxw_rtkit_asc_tx_send(struct agxw_g17_boot *b, uint32_t role,
                           const struct agxw_asc_mbox_cfg *cfg, uint8_t ep, uint64_t payload,
                           uint32_t deadline_us,
                           void (*rx_drain_fn)(struct agxw_g17_boot *b, uint32_t role));

/* RTKit v12 message dispatch, ring service, and boot handshake. */
int agxw_rtkit_send_startep(struct agxw_g17_boot *b, uint32_t role,
                            const struct agxw_rtkit_transport *tr, uint8_t ep);
int agxw_rtkit_handle_message(struct agxw_g17_boot *b, uint32_t role,
                              const struct agxw_rtkit_transport *tr, uint8_t ep, uint64_t msg);
int agxw_rtkit_service(struct agxw_g17_boot *b, const struct agxw_rtkit_transport *tr);
int agxw_rtkit_boot_role(struct agxw_g17_boot *b, uint32_t role,
                         const struct agxw_rtkit_transport *tr,
                         uint32_t wait_us, uint32_t step_us, uint64_t max_iters);

#ifdef __cplusplus
}
#endif

#endif /* AGXW_RTKIT_COMMON_H */
