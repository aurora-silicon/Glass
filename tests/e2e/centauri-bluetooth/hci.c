/* SPDX-License-Identifier: MIT */
/* Runs the production Bluetooth packet rules (CentauriBluetoothHci.c) on a
 * host. Failure model: see run.py. */
#include <stdio.h>
#include <string.h>
#include "CentauriBluetoothHci.h"

static unsigned failures, checks;
#define CHECK(name, e) do { checks++; if (!(e)) { failures++; printf("FAIL %s line %d: %s\n", name, __LINE__, #e); } } while (0)
static CEN_BT_HCI hci;
static const uint8_t peer[6] = {1, 2, 3, 4, 5, 6}, other[6] = {9, 9, 9, 9, 9, 9};

static void fresh(int hrb) { memset(&hci, 0, sizeof(hci)); hci.Hrb = (uint8_t)hrb; }
static unsigned get16(const uint8_t *p) { return p[0] | p[1] << 8; }
static void put16(uint8_t *p, unsigned v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static size_t command(uint8_t *p, unsigned op, unsigned n) {
    memset(p, 0, 300); put16(p, op); p[2] = (uint8_t)n; return 3 + n;
}
static void connected(unsigned handle, const uint8_t *address, unsigned type, unsigned status) {
    uint8_t e[13] = {3, 11};
    e[2] = (uint8_t)status; put16(e + 3, handle); memcpy(e + 5, address, 6); e[11] = (uint8_t)type;
    CenBtNormalizeEvent(&hci, e, sizeof(e));
    CHECK("link-type", e[11] == (hci.Hrb && (type & 0xfe) == 0xf0 ? 1 : type));
}
static unsigned status_event(unsigned op, unsigned status) {
    uint8_t e[6] = {0x0f, 4, 0, 1};
    e[2] = (uint8_t)status; put16(e + 4, op); CenBtNormalizeEvent(&hci, e, 6);
    CHECK("status-kept", e[2] == status && e[3] == 1);
    return get16(e + 4);
}

static void commands(void) {
    uint8_t p[300]; size_t n;
    n = command(p, 0x0c03, 0); CHECK("valid", CenBtCommandValid(p, n)); CHECK("valid", !CenBtCommandValid(p, n + 1));
    CHECK("valid", !CenBtCommandValid(p, 2)); CHECK("valid", !CenBtCommandValid(p, 0));
    n = command(p, 0x1234, 255); CHECK("valid", CenBtCommandValid(p, n));
    n = command(p, 0xff7b, 15); CHECK("private", !CenBtCommandValid(p, n));
    n = command(p, 0xfdc7, 18); CHECK("private", !CenBtCommandValid(p, n));
    n = command(p, 0xfdf8, 22); CHECK("private", !CenBtCommandValid(p, n));
    n = command(p, 0x0405, 12); CHECK("size", !CenBtCommandValid(p, n));
    n = command(p, 0x0428, 16); CHECK("size", !CenBtCommandValid(p, n));
    n = command(p, 0x0429, 22); CHECK("size", !CenBtCommandValid(p, n));
}
static void create(void) {
    uint8_t p[300]; size_t n;
    fresh(0); n = command(p, 0x0405, 13); p[3 + 12] = 1;
    CHECK("create-plain", CenBtPrepareCommand(&hci, p, n, 260) == 16 && get16(p) == 0x0405 && p[15] == 1);
    fresh(1); n = command(p, 0x0405, 13); memcpy(p + 3, peer, 6); put16(p + 9, 0xcc18); p[12] = 2; p[15] = 1;
    memset(p + 16, 0xee, 4);
    CHECK("create", CenBtPrepareCommand(&hci, p, n, 260) == 18 && get16(p) == 0xff7b && p[2] == 15);
    CHECK("create", !memcmp(p + 3, peer, 6) && get16(p + 9) == 0xcc18 && !p[12] && !p[15] && !p[16] && !p[17]);
    CHECK("create", p[18] == 0xee);
    n = command(p, 0x0405, 13); CHECK("create-busy", CenBtPrepareCommand(&hci, p, n, 260) == 0 && get16(p) == 0x0405);
    CHECK("create-status", status_event(0x0406, 0) == 0x0406);
    CHECK("create-status", status_event(0xff7b, 0x0c) == 0x0405);
    CHECK("create-status", status_event(0xff7b, 0) == 0xff7b);
    n = command(p, 0x0405, 13); CHECK("create-again", CenBtPrepareCommand(&hci, p, n, 260) == 18);
    n = command(p, 0x0c03, 0); CHECK("reset", CenBtPrepareCommand(&hci, p, n, 260) == 3);
    n = command(p, 0x0405, 13); CHECK("reset", CenBtPrepareCommand(&hci, p, n, 17) == 0);
    CHECK("reset", CenBtPrepareCommand(&hci, p, n, 260) == 18);
}
static void links(void) {
    uint8_t e[6] = {5, 4, 0}, q[12] = {4, 10}, le[21] = {0x3e, 19, 1}; unsigned i;
    fresh(1); connected(0x00b, peer, 0xf0, 0);
    CHECK("link", hci.LinkType[0x0b] == 1 && hci.ExtendedLinks == 1 && hci.Links[0].Used && hci.Links[0].Handle == 0x0b);
    connected(0x00c, other, 0xf1, 4); CHECK("link-failed", !hci.LinkType[0x0c] && !hci.Links[1].Used);
    connected(0x00d, other, 1, 0); CHECK("link-plain", hci.LinkType[0x0d] == 1 && !hci.Links[1].Used);
    put16(e + 3, 0x0b); e[2] = 1; CenBtNormalizeEvent(&hci, e, 6); CHECK("disconnect-failed", hci.LinkType[0x0b] == 1);
    e[2] = 0; CenBtNormalizeEvent(&hci, e, 6); CHECK("disconnect", !hci.LinkType[0x0b] && !hci.Links[0].Used);
    for (i = 0; i < 20; ++i) connected(i, peer, 0xf0, 0);
    CHECK("link-full", hci.Links[7].Handle == 7 && hci.LinkType[19] == 1);
    for (i = 0; i < 4; ++i) {
        static const uint8_t in[] = {0xf0, 0xf1, 0xf2, 0xf3}, out[] = {1, 1, 2, 2};
        q[11] = in[i]; CenBtNormalizeEvent(&hci, q, 12); CHECK("request", q[11] == out[i]);
    }
    q[11] = 0; CenBtNormalizeEvent(&hci, q, 12); CHECK("request", q[11] == 0);
    fresh(0); q[11] = 0xf0; CenBtNormalizeEvent(&hci, q, 12); CHECK("request-plain", q[11] == 0xf0);
    put16(le + 4, 0x40); CenBtNormalizeEvent(&hci, le, 21); CHECK("le-link", hci.LinkType[0x40] == 2);
    le[3] = 2; put16(le + 4, 0x41); CenBtNormalizeEvent(&hci, le, 21); CHECK("le-link", !hci.LinkType[0x41]);
    CenBtHciReset(&hci); CHECK("reset", !hci.LinkType[0x40]);
}
static void voice(void) {
    uint8_t p[300], e[19] = {0x2c, 17}; size_t n;
    fresh(1); n = command(p, 0x0428, 17); put16(p + 3, 0x0b); put16(p + 15, 0x0003); put16(p + 18, 0xffff);
    CHECK("sync-plain", CenBtPrepareCommand(&hci, p, n, 260) == 20 && get16(p) == 0x0428 && get16(p + 15) == 0x0063 && get16(p + 18) == 0xffff);
    connected(0x0b, peer, 0xf0, 0);
    n = command(p, 0x0428, 17); put16(p + 3, 0x0b); put16(p + 15, 0x0060); put16(p + 18, 0xffff); p[20] = 0xee;
    CHECK("sync", CenBtPrepareCommand(&hci, p, n, 260) == 21 && get16(p) == 0xfdc7 && p[2] == 18);
    CHECK("sync", get16(p + 15) == 0x0060 && get16(p + 18) == 0xc3ff && !p[20]);
    n = command(p, 0x0429, 21); memcpy(p + 3, peer, 6);
    CHECK("sync-busy", CenBtPrepareCommand(&hci, p, n, 260) == 0);
    CHECK("sync-status", status_event(0xfdf8, 0) == 0xfdf8);
    CHECK("sync-status", status_event(0xfdc7, 0x11) == 0x0428);
    n = command(p, 0x0429, 21); memcpy(p + 3, peer, 6); put16(p + 19, 3); put16(p + 22, 0x3fff);
    CHECK("accept", CenBtPrepareCommand(&hci, p, n, 260) == 25 && get16(p) == 0xfdf8 && p[2] == 22);
    CHECK("accept", get16(p + 19) == 0x63 && get16(p + 22) == 0x03ff && !p[24]);
    CHECK("accept", status_event(0xfdf8, 0) == 0x0429 && hci.ExtendedSyncs == 2);
    n = command(p, 0x0429, 21); memcpy(p + 3, other, 6);
    CHECK("accept-plain", CenBtPrepareCommand(&hci, p, n, 260) == 24 && get16(p) == 0x0429);
    CHECK("no-status", status_event(0, 0) == 0);
    e[11] = 0xf2; CenBtNormalizeEvent(&hci, e, 19); CHECK("sync-complete", e[11] == 2);
    e[11] = 0; CenBtNormalizeEvent(&hci, e, 19); CHECK("sync-complete", e[11] == 0);
}
static void scans(void) {
    uint8_t p[300]; size_t n;
    fresh(1); n = command(p, 0x200c, 2); p[3] = p[4] = 1;
    CHECK("duplicates", CenBtPrepareCommand(&hci, p, n, 260) == n && p[3] == 1 && !p[4]);
    n = command(p, 0x2042, 6); p[3] = p[4] = 1; p[5] = 7; CenBtPrepareCommand(&hci, p, n, 260);
    CHECK("duplicates", p[3] == 1 && !p[4] && p[5] == 7);
    n = command(p, 0x2042, 6); p[4] = 1; CenBtPrepareCommand(&hci, p, n, 260); CHECK("scan-off", p[4] == 1);
    n = command(p, 0x200b, 7); p[9] = 1; CenBtPrepareCommand(&hci, p, n, 260); CHECK("accept-list", !p[9]);
    n = command(p, 0x200b, 7); p[9] = 3; CenBtPrepareCommand(&hci, p, n, 260); CHECK("accept-list", p[9] == 2);
    n = command(p, 0x2041, 8); p[3] = 1; p[4] = 1; p[5] = 1; CenBtPrepareCommand(&hci, p, n, 260);
    CHECK("accept-list", p[3] == 1 && !p[4] && p[5] == 1 && hci.AcceptListScans == 3);
    n = command(p, 0x2041, 8); p[4] = 2; CenBtPrepareCommand(&hci, p, n, 260);
    CHECK("accept-list", p[4] == 2 && hci.AcceptListScans == 3);
    n = command(p, 0x200d, 25); p[7] = 1; CenBtPrepareCommand(&hci, p, n, 260); CHECK("list-connect", p[7] == 1 && hci.AcceptListConnects == 1);
    n = command(p, 0x2043, 26); p[3] = 1; CenBtPrepareCommand(&hci, p, n, 260); CHECK("list-connect", hci.AcceptListConnects == 2);
}
static size_t reply(uint8_t *p, unsigned op, unsigned status, unsigned n) {
    memset(p, 0, 300); p[0] = 0x0e; p[1] = (uint8_t)(4 + n); p[2] = 1; put16(p + 3, op); p[5] = (uint8_t)status;
    return 6 + n;
}
static void replies(void) {
    uint8_t p[300]; size_t n;
    fresh(1); n = reply(p, 0x1005, 0, 7); put16(p + 6, 4000); put16(p + 9, 5);
    CenBtNormalizeEvent(&hci, p, n); CHECK("buffers", get16(p + 6) == 2588 && p[8] == 60 && get16(p + 9) == 5 && get16(p + 11) == 8);
    n = reply(p, 0x1005, 0, 7); put16(p + 6, 1021); p[8] = 64; put16(p + 9, 5); put16(p + 11, 3);
    CenBtNormalizeEvent(&hci, p, n); CHECK("buffers", get16(p + 6) == 1021 && p[8] == 64 && get16(p + 11) == 3);
    n = reply(p, 0x1005, 1, 7); put16(p + 6, 4000); CenBtNormalizeEvent(&hci, p, n); CHECK("buffers-failed", get16(p + 6) == 4000);
    n = reply(p, 0x1005, 0, 2); put16(p + 6, 4000); CenBtNormalizeEvent(&hci, p, n); CHECK("buffers-short", get16(p + 6) == 4000);
    n = reply(p, 0x2002, 0, 3); put16(p + 6, 512); p[8] = 9; CenBtNormalizeEvent(&hci, p, n); CHECK("le-buffers", get16(p + 6) == 252 && p[8] == 9);
    n = reply(p, 0x2060, 0, 6); put16(p + 6, 251); p[8] = 9; put16(p + 9, 1000); p[11] = 4;
    CenBtNormalizeEvent(&hci, p, n); CHECK("le-buffers", get16(p + 6) == 251 && get16(p + 9) == 255 && p[11] == 4 && hci.BufferClamps == 3);
    n = reply(p, 0x1002, 0, 64); memset(p + 6, 0xff, 64); CenBtNormalizeEvent(&hci, p, n);
    CHECK("enhanced-sync", p[35] == 0xe7 && p[34] == 0xff && p[36] == 0xff);
    n = reply(p, 0x1005, 0, 7); put16(p + 6, 4000); p[1]++; CenBtNormalizeEvent(&hci, p, n); CHECK("length", get16(p + 6) == 4000);
}
static void frames(void) {
    uint8_t p[40] = {0x0e, 4}; unsigned n;
    CHECK("event", CenBtEventLength(p, 6) == 6); CHECK("event", !CenBtEventLength(p, 5)); CHECK("event", !CenBtEventLength(p, 7));
    CHECK("event", !CenBtEventLength(p, 1)); CHECK("event", !CenBtEventLength(p, 0));
    put16(p, 0x200b); put16(p + 2, 10);
    CHECK("acl", CenBtAclLength(p, 14) == 14); CHECK("acl", !CenBtAclLength(p, 13)); CHECK("acl", !CenBtAclLength(p, 3));
    p[14] = 0x77; CHECK("acl-records", CenBtAclLength(p, 30) == 14);
    put16(p + 2, 0xffff); CHECK("acl", !CenBtAclLength(p, 40));
    /* Every truncation of every event must stay inside its buffer: built with
     * the undefined and bounds sanitizers where the host has them. */
    for (n = 0; n < 256; ++n) { uint8_t e[2]; e[0] = (uint8_t)n; e[1] = 0; fresh(1); CenBtNormalizeEvent(&hci, e, 2); CHECK("short-event", e[0] == n && !e[1]); }
}
static void reports(void) {
    uint8_t e[28] = {0x3e, 26, 0x0d, 1, 0x18, 0x25}; CEN_BT_REPORT_COUNTS c;
    e[4 + 9] = 0xe1; e[4 + 10] = 0x21; c = CenBtNormalizeScanReports(e, sizeof(e));
    CHECK("reports", c.Reports == 1 && c.PhyFixed == 1 && c.ScanResponseFixed == 1 && e[4] == 0x1a && e[5] == 0x25 && e[13] == 1 && e[14] == 1);
    e[27] = 5; c = CenBtNormalizeScanReports(e, sizeof(e)); CHECK("reports", c.Truncated == 1 && !c.Reports);
}
static size_t sco_complete(uint8_t *e, unsigned status, unsigned handle, unsigned type) {
    memset(e, 0, 19); e[0] = 0x2c; e[1] = 17; e[2] = (uint8_t)status; put16(e + 3, handle);
    memcpy(e + 5, peer, 6); e[11] = (uint8_t)type; put16(e + 14, 60); put16(e + 16, 60); e[18] = 2;
    return 19;
}
static void disconnect(unsigned handle) {
    uint8_t e[6] = {0x05, 4, 0}; put16(e + 3, handle); e[5] = 0x13; CenBtNormalizeEvent(&hci, e, 6);
}
static void sco_links(void) {
    uint8_t e[19]; uint32_t g;
    fresh(1); g = hci.Sco.Generation;
    CenBtNormalizeEvent(&hci, e, sco_complete(e, 0, 0x2010, 2));
    CHECK("sco-link", hci.Sco.Up && hci.Sco.Handle == 0x010 && hci.Sco.LinkType == 2 && hci.Sco.AirMode == 2);
    CHECK("sco-link", hci.Sco.RxLength == 60 && hci.Sco.TxLength == 60 && hci.ScoLinks == 1 && hci.Sco.Generation != g);
    g = hci.Sco.Generation; CenBtNormalizeEvent(&hci, e, sco_complete(e, 0, 0x011, 0xf2));
    CHECK("sco-vendor", e[11] == 2 && hci.Sco.Handle == 0x011 && hci.ScoLinks == 2 && hci.Sco.Generation != g);
    g = hci.Sco.Generation; CenBtNormalizeEvent(&hci, e, sco_complete(e, 0x0d, 0x012, 2));
    CHECK("sco-failed", hci.Sco.Handle == 0x011 && hci.ScoLinks == 2 && hci.Sco.Generation == g);
    CenBtNormalizeEvent(&hci, e, sco_complete(e, 0, 0x012, 1));
    CHECK("sco-acl-type", hci.Sco.Handle == 0x011 && hci.Sco.Generation == g);
    CenBtNormalizeEvent(&hci, e, sco_complete(e, 0, 0x012, 0) - 1);
    CHECK("sco-short", hci.Sco.Handle == 0x011 && hci.Sco.Generation == g);
    disconnect(0x0b); CHECK("sco-other", hci.Sco.Up && hci.Sco.Generation == g);
    disconnect(0x011); CHECK("sco-down", !hci.Sco.Up && !hci.Sco.Handle && hci.Sco.Generation != g);
    g = hci.Sco.Generation; disconnect(0x011); CHECK("sco-down", hci.Sco.Generation == g);
    CenBtNormalizeEvent(&hci, e, sco_complete(e, 0, 0x013, 0)); g = hci.Sco.Generation;
    CenBtHciReset(&hci); CHECK("sco-reset", !hci.Sco.Up && hci.Sco.Generation != g && hci.ScoLinks == 3);
    fresh(0); CenBtNormalizeEvent(&hci, e, sco_complete(e, 0, 0x014, 0xf2));
    CHECK("sco-plain", e[11] == 0xf2 && !hci.Sco.Up);
}
static void sco_frames(void) {
    uint8_t p[300] = {0}, e[19];
    put16(p, 0x0014); p[2] = 60;
    CHECK("sco-length", CenBtScoLength(p, 63) == 63); CHECK("sco-length", !CenBtScoLength(p, 62));
    CHECK("sco-records", CenBtScoLength(p, 80) == 63); CHECK("sco-length", !CenBtScoLength(p, 2) && !CenBtScoLength(p, 0));
    p[2] = 0; CHECK("sco-empty", CenBtScoLength(p, 3) == 3); p[2] = 255; CHECK("sco-max", CenBtScoLength(p, 258) == 258);
    fresh(1); p[2] = 60;
    CHECK("sco-none", !CenBtScoCurrent(&hci, p, 63) && !CenBtScoSendable(&hci, p, 63));
    CenBtNormalizeEvent(&hci, e, sco_complete(e, 0, 0x014, 0));
    CHECK("sco-current", CenBtScoCurrent(&hci, p, 63) && CenBtScoSendable(&hci, p, 63));
    put16(p, 0x3014); CHECK("sco-flags", CenBtScoCurrent(&hci, p, 63) && !CenBtScoSendable(&hci, p, 63));
    put16(p, 0x0015); CHECK("sco-handle", !CenBtScoCurrent(&hci, p, 63) && !CenBtScoSendable(&hci, p, 63));
    put16(p, 0x0014); CHECK("sco-size", !CenBtScoSendable(&hci, p, 62) && !CenBtScoSendable(&hci, p, 64) && !CenBtScoSendable(&hci, p, 2));
    disconnect(0x014); CHECK("sco-gone", !CenBtScoCurrent(&hci, p, 63) && !CenBtScoSendable(&hci, p, 63));
}
static CEN_BT_SCO_QUEUE q;
static void sco_queue(void) {
    uint8_t p[CEN_BT_SCO_MAX + 1], out[4 * CEN_BT_SCO_MAX]; const uint8_t *r; unsigned i; size_t n;
    memset(&q, 0, sizeof(q)); memset(p, 0, sizeof(p));
    CHECK("queue-empty", !CenBtScoPeek(&q, &r) && !CenBtScoCount(&q) && !CenBtScoDrain(&q, out, sizeof(out)));
    CHECK("queue-size", !CenBtScoPush(&q, p, 0, 1) && !CenBtScoPush(&q, p, CEN_BT_SCO_MAX + 1, 1) && CenBtScoPush(&q, p, CEN_BT_SCO_MAX, 0));
    CenBtScoClear(&q);
    for (i = 0; i < CEN_BT_SCO_SLOTS - 1; ++i) { p[0] = (uint8_t)i; CHECK("queue-fill", CenBtScoPush(&q, p, 3 + i, 0)); }
    CHECK("queue-full", CenBtScoCount(&q) == CEN_BT_SCO_SLOTS - 1 && !CenBtScoPush(&q, p, 3, 0) && !q.Overwritten);
    p[0] = 0xaa; CHECK("queue-overwrite", CenBtScoPush(&q, p, 5, 1) && q.Overwritten == 1 && CenBtScoCount(&q) == CEN_BT_SCO_SLOTS - 1);
    CHECK("queue-oldest", CenBtScoPeek(&q, &r) == 4 && r[0] == 1);
    CenBtScoPop(&q); CHECK("queue-pop", CenBtScoPeek(&q, &r) == 5 && r[0] == 2);
    n = CenBtScoDrain(&q, out, 5 + 6 + 3); CHECK("queue-whole", n == 11 && out[0] == 2 && out[5] == 3 && CenBtScoPeek(&q, &r) == 7);
    CHECK("queue-fit", !CenBtScoDrain(&q, out, 6) && CenBtScoCount(&q) == CEN_BT_SCO_SLOTS - 4);
    while (CenBtScoDrain(&q, out, sizeof(out))) {}
    CHECK("queue-drained", !CenBtScoCount(&q) && !CenBtScoPeek(&q, &r)); CenBtScoPop(&q); CHECK("queue-pop-empty", !CenBtScoCount(&q));
    q.Read = CEN_BT_SCO_SLOTS; CHECK("queue-corrupt", !CenBtScoPush(&q, p, 3, 1) && !CenBtScoPeek(&q, &r));
    CenBtScoPop(&q); CHECK("queue-corrupt", q.Read == CEN_BT_SCO_SLOTS);
}
static void looks(void) {
    uint8_t e[31] = {0x3e, 29, 0x0d, 1}, c[21] = {0x3e, 19, 0x01, 0, 0x40}, d[6] = {0x05, 4, 0, 0x40, 0, 0x13}; unsigned i;
    CHECK("scan-report", CenBtScanReport(e, 31)); e[2] = 0x02; CHECK("scan-report", CenBtScanReport(e, 31)); e[2] = 0x0b; CHECK("scan-report", CenBtScanReport(e, 31));
    CHECK("scan-report-short", !CenBtScanReport(e, 3) && !CenBtScanReport(e, 0));
    for (i = 0; i < 256; ++i) if (i != 0x02 && i != 0x0b && i != 0x0d) { e[2] = (uint8_t)i; CHECK("scan-report-other", !CenBtScanReport(e, 31)); }
    e[0] = 0x0e; e[2] = 0x0d; CHECK("scan-report-other", !CenBtScanReport(e, 31));
    /* Traffic first, whatever else there is; then the reports, then the links. */
    CHECK("delay-active", CenBtPollDelay(0, 0, 0) == 1 && CenBtPollDelay(99, 1, 16) == 1);
    CHECK("delay-idle", CenBtPollDelay(100, 0, 0) == 50 && CenBtPollDelay(~0ull, 0, 0) == 50);
    CHECK("delay-scan", CenBtPollDelay(100, 0, 1) == 20 && CenBtPollDelay(100, 0, 4) == 20);
    CHECK("delay-burst", CenBtPollDelay(100, 0, 5) == 5 && CenBtPollDelay(100, 1, 16) == 5);
    CHECK("delay-linked", CenBtPollDelay(100, 1, 0) == 8 && CenBtPollDelay(100, 1, 4) == 8);
    /* A link counts once, however often it is reported or closed. */
    fresh(1); CHECK("links-up", !hci.LinksUp);
    CenBtNormalizeEvent(&hci, c, 21); CenBtNormalizeEvent(&hci, c, 21); CHECK("links-up", hci.LinksUp == 1);
    c[4] = 0x41; CenBtNormalizeEvent(&hci, c, 21); CHECK("links-up", hci.LinksUp == 2);
    c[3] = 0x3e; c[4] = 0x42; CenBtNormalizeEvent(&hci, c, 21); CHECK("links-up-failed", hci.LinksUp == 2);
    d[2] = 0x0c; CenBtNormalizeEvent(&hci, d, 6); CHECK("links-up-kept", hci.LinksUp == 2); d[2] = 0;
    CenBtNormalizeEvent(&hci, d, 6); CenBtNormalizeEvent(&hci, d, 6); CHECK("links-up", hci.LinksUp == 1);
    CenBtHciReset(&hci); CHECK("links-up-reset", !hci.LinksUp);
    d[3] = 0x41; CenBtNormalizeEvent(&hci, d, 6); CHECK("links-up-reset", !hci.LinksUp);
}
int main(void) {
    looks(); commands(); create(); links(); voice(); scans(); replies(); frames(); reports();
    sco_links(); sco_frames(); sco_queue();
    printf("%s checks=%u failures=%u\n", failures ? "FAIL" : "PASS", checks, failures);
    return failures != 0;
}
