/* SPDX-License-Identifier: MIT */
/*
 * Exercise the production receive rings and policy tables with a recorded TX
 * sink. A crash request must preserve IOReport and allow a failed echo to retry.
 * Zero-length, unallocated, and unsupported messages have different replies on
 * each firmware family. Missing clock samples and stopped TTBAT writes likewise
 * have backend-specific admission rules. See rtkit-replay.py for the runner.
 */
#include "agxw_rtkit_common.h"
#include "agxw_g18_boot.h"
#include <stdio.h>

static struct agxw_g17_boot b;
static int errors, checks, timeout, sent, allocations;
static uint64_t reply, allocated;
const struct agxw_rtkit_transport *transport14(void), *transport15(void), *transport16(void);
int clock14(struct agxw_g17_boot *), clock15(struct agxw_g17_boot *);
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            printf("FAIL %d %s\n", __LINE__, #x);                                                  \
            errors++;                                                                              \
        }                                                                                          \
    } while (0)

static int dma(void *c, uint32_t role, uint8_t ep, uint64_t size, uint64_t *phys)
{
    allocated = size;
    allocations++;
    *phys = 0x40000;
    return 0;
}

static int tx(struct agxw_g17_boot *boot, uint32_t role, uint8_t ep, uint64_t msg, uint32_t us)
{
    reply = msg;
    sent++;
    return timeout ? AGXW_G17_BOOT_ERR_TIMEOUT : 0;
}

static void start(void)
{
    memset(&b, 0, sizeof(b));
    b.ops.alloc_dma = dma;
    b.roles[0].ioreport.physical = 0xcafebeef;
    timeout = sent = allocations = 0;
    reply = allocated = 0;
}

static int receive(const struct agxw_rtkit_transport *tr, uint8_t ep, uint64_t msg)
{
    struct agxw_rtkit_transport t = *tr;
    struct agxw_g17_rx_ring *ring = &b.roles[0].rx;
    t.asc = NULL;
    t.tx_send = tx;
    t.rx_fill = NULL;
    ring->endpoint[ring->head] = ep;
    ring->payload[ring->head] = msg;
    ring->count = 1;
    return agxw_rtkit_service(&b, &t);
}

int main(void)
{
    const uint64_t req = UINT64_C(1) << 52, one = req | (UINT64_C(1) << 44);
    const struct agxw_rtkit_transport *g14 = transport14(), *g15 = transport15(),
                                      *g16x = transport16();

    /* G14 uses 16 KiB pages and accepts doorbell messages. */
    start();
    CHECK(receive(g14, AGXW_RTKIT_EP_CRASHLOG, one) == 0);
    CHECK(allocated == 16384 && reply == (one | 0x40000));
    CHECK(b.trace.role[0].crashlog_request == one && b.trace.role[0].crashlog_matches_view);
    CHECK(b.roles[0].ioreport.physical == 0xcafebeef);
    start();
    CHECK(receive(g14, AGXW_RTKIT_EP_SYSLOG, req) == 0 && allocated == 16384);
    start();
    b.ops.alloc_dma = NULL;
    CHECK(receive(g14, AGXW_RTKIT_EP_SYSLOG, one) == AGXW_G17_BOOT_ERR_DMA);
    start();
    CHECK(receive(g14, AGXW_RTKIT_EP_COREANALYTICS, one) == 0 && sent == 0 && !allocations &&
          b.trace.role[0].unexpected == 1);
    CHECK(receive(g14, AGXW_RTKIT_EP_CONTROL, 43) == 0 && b.trace.role[0].app_count == 1);
    CHECK(receive(g14, 0x22, 43) == 0 && b.trace.role[0].unexpected == 2);

    /* G16X may echo a zero IOVA without allocating. */
    start();
    CHECK(receive(g16x, AGXW_RTKIT_EP_CRASHLOG, one) == 0 && allocated == 4096 &&
          reply == (one | 0x40000));
    CHECK(b.trace.role[0].crashlog_request == 0x40000 &&
          b.roles[0].ioreport.physical == 0xcafebeef);
    start();
    CHECK(receive(g16x, AGXW_RTKIT_EP_SYSLOG, req) == 0 && !allocations && reply == req &&
          sent == 1);
    start();
    b.ops.alloc_dma = NULL;
    CHECK(receive(g16x, AGXW_RTKIT_EP_SYSLOG, one) == 0 && sent == 1 && reply == one);
    start();
    CHECK(receive(g16x, AGXW_RTKIT_EP_COREANALYTICS, one) == 0 && sent == 1 && allocations == 1);
    CHECK(receive(g16x, AGXW_RTKIT_EP_CONTROL, 22) == 0 && b.trace.role[0].app_count == 0);

    /* G15 may retry the first echo after a TX timeout. */
    start();
    timeout = 1;
    CHECK(receive(g15, AGXW_RTKIT_EP_CRASHLOG, one) == AGXW_G17_BOOT_ERR_TIMEOUT &&
          !b.roles[0].crashlog_set);
    timeout = 0;
    CHECK(receive(g15, AGXW_RTKIT_EP_CRASHLOG, one) == 0 && b.roles[0].crashlog_set &&
          !b.roles[0].crashed);
    CHECK(receive(g15, AGXW_RTKIT_EP_CRASHLOG, one) == AGXW_G17_BOOT_ERR_CRASHED);
    start();
    CHECK(!receive(g15, AGXW_RTKIT_EP_COREANALYTICS, one) &&
          !receive(g15, AGXW_RTKIT_EP_TRACEKIT, one) && !receive(g15, AGXW_RTKIT_EP_CONTROL, one));
    CHECK(!sent && !allocations && b.trace.role[0].unexpected == 3 &&
          b.trace.role[0].app_count == 0);

    start();
    b.config.counter_hz = 24000000;
    b.config.qpc_hz = 10000000;
    CHECK(clock14(&b) == 0 && b.clock.measured_hz == 24000000 && b.ticks_per_us == 24);
    CHECK(clock15(&b) != 0 && b.clock.check == AGXW_G17_CLOCK_NOT_MEASURED);
    b.config.counter_windows[0].counter_ticks = 1;
    b.config.counter_windows[0].qpc_ticks = 10;
    CHECK(clock14(&b) == 0 && b.clock.best_window == 0);
    CHECK(clock15(&b) != 0 && b.clock.check == AGXW_G17_CLOCK_MISMATCH);

    start();
    static uint64_t table[128];
    b.config.regions[AGXW_G17_REGION_TTBS].cpu = (void *)table;
    b.job_contexts = 32;
    CHECK(agxw_g18_boot_redirect_context(&b, 5, 0, 0) == AGXW_G17_BOOT_ERR_BUSY);
    b.job_contexts = 0;
    b.attempted = b.faulted = 1;
    table[10] = table[11] = 1;
    CHECK(!agxw_g18_boot_redirect_context(&b, 5, 0, 0) && !table[10] && !table[11]);
    printf("%d checks, %d failures\n", checks, errors);
    return errors != 0;
}
