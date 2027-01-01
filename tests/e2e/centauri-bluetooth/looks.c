/* SPDX-License-Identifier: MIT */
/* The production AppleCentauriBluetooth.c against a model of the radio, of the
 * Bluetooth stack above it and of Windows' clock, in virtual time. Shows how
 * often the driver looks at the rings and how long a packet waits. The failure
 * model is in run.py. */
#include <stdio.h>
#include <stdlib.h>
#include "AppleCentauriBluetooth.c"

#define MS 10000ull          /* 100 ns */
#define TICK 156250ull       /* the clock interrupt ordinary timers wait for */
#define FINE 5000ull         /* granularity of high-resolution timers */
static uint64_t now;         /* 100 ns */
static unsigned checks, failures;
#define CHECK(name, e) do { checks++; if (!(e)) { failures++; printf("FAIL %s line %d: %s\n", name, __LINE__, #e); } } while (0)
#define MUST(e) do { if (!(e)) { printf("FAIL model line %d: %s\n", __LINE__, #e); exit(1); } } while (0)

struct HOST_OBJECT {
    EVT_WDF_TIMER *Timer; int High; uint64_t Due;  /* a timer; Due 0: not set */
    EVT_WDF_WORKITEM *Work; int Queued;            /* a work item */
    int Held;                                      /* the wait lock */
    int Pending;                                   /* a queue: requests waiting in it */
    UCHAR *In, *Out; size_t InSize, OutSize;       /* a request */
    int Done; NTSTATUS Status; ULONG_PTR Information; int Type;
};
static BT_DEVICE bt; static struct HOST_OBJECT device, lock, timers[2], work, objects[8];
static unsigned timerCount, objectCount;
WDFDEVICE HostDevice = &device;
static BT_DEVICE *BtGet(WDFDEVICE D) { (void)D; return &bt; }
static uint8_t window[0x100000];
static USHORT head[16], tail[16], ringSlots[16], ringFooter[16]; static ULONG ringOffset[16];
static HOST_POWER_CALLBACK *displayCallback; static BOOLEAN (*quiet)(PVOID, BOOLEAN);
static int stopped; static unsigned recoveries; static ULONG reason;
POWER_ACTION systemAction = PowerActionSleep;

/* ---- what the radio has to say, in the order it says it ---- */
typedef struct { uint64_t At, Taken; UCHAR Ring, Kind; USHORT Length; UCHAR Bytes[80]; } SAID;
enum { REPLY, REPORT, OTHER, VOICE, DEBUG };
static SAID said[20000]; static unsigned saidCount; static unsigned nextOn[16]; static unsigned heldBack;
static unsigned onRing[16][20000], onRingCount[16];
static void say(uint64_t at, unsigned ring, unsigned kind, const UCHAR *p, size_t n) {
    SAID *s = &said[saidCount]; MUST(saidCount < 20000 && n <= sizeof(s->Bytes));
    s->At = at; s->Taken = 0; s->Ring = (UCHAR)ring; s->Kind = (UCHAR)kind; s->Length = (USHORT)n; memcpy(s->Bytes, p, n);
    /* In the order of time, also when it was thought of later; what is in the ring stays. */
    { unsigned k = onRingCount[ring]++; for (; k > nextOn[ring] && said[onRing[ring][k - 1]].At > at; --k) onRing[ring][k] = onRing[ring][k - 1]; onRing[ring][k] = saidCount++; }
}
/* The radio fills posted buffers in order and waits when there is none. */
static void radio(void) {
    unsigned r;
    for (r = 7; r <= 12; ++r) while (nextOn[r] < onRingCount[r]) {
        SAID *s = &said[onRing[r][nextOn[r]]]; UCHAR *d;
        if (s->At > now) break;
        if (tail[r] == head[r]) { heldBack++; break; }
        d = window + ringOffset[r] + tail[r] * (16u + ringFooter[r]);
        CenPut32(d, 1u | ((ULONG)s->Length << 8)); memcpy(d + 16, s->Bytes, s->Length);
        tail[r] = (USHORT)((tail[r] + 1) % ringSlots[r]); nextOn[r]++;
    }
}
static unsigned taken[16];
USHORT CenIndex(CEN_DEVICE *C, ULONG Array, USHORT Ring) { (void)C; MUST(Array == 1 && lock.Held); radio(); return tail[Ring]; }
VOID CenPublish(CEN_DEVICE *C, ULONG Array, USHORT Ring, USHORT Value) {
    (void)C; MUST(Array == 3 && Ring < 16);
    if (Ring >= 7 && head[Ring] != Value && Ring <= 12 && onRingCount[Ring] && taken[Ring] < nextOn[Ring])
        said[onRing[Ring][taken[Ring]++]].Taken = now;
    head[Ring] = Value;
    if (Ring == 1) { /* a command: gone at once, answered 0.6 ms later */
        const UCHAR *d = window + ringOffset[1] + tail[1] * (16u + ringFooter[1]) + 16; USHORT op = CenGet16(d);
        UCHAR e[10] = {0x0e, 4, 1, d[0], d[1], 0, 0, 2, 0, 0};
        if (op == 0xffa3) e[1] = 8;
        say(now + 6000, 7, REPLY, e, 2u + e[1]); tail[1] = Value;
    } else if (Ring < 7) tail[Ring] = Value;
}
VOID CenDoorbell(CEN_DEVICE *C, ULONG R, ULONG V) { (void)C; (void)R; (void)V; }
NTSTATUS CenMessage(CEN_DEVICE *C, const VOID *Message, USHORT Length) {
    const UCHAR *m = Message; (void)C;
    if (m[0] == 1 && Length == 0x34) {
        unsigned r = CenGet16(m + 4); uint64_t at; memcpy(&at, m + 8, 8); MUST(r < 16);
        ringOffset[r] = (ULONG)at; ringSlots[r] = CenGet16(m + 0x18);
        ringFooter[r] = (USHORT)((m[2] << (m[3] >> 4)) * 4);
        MUST(ringOffset[r] + ringSlots[r] * (16u + ringFooter[r]) <= sizeof(window));
    }
    return STATUS_SUCCESS;
}
/* ---- the shared Centauri code, only as far as this driver leans on it ---- */
UINT64 CenNow(VOID) { return now / TICK * TICK / MS; } /* the interrupt time moves with the tick */
USHORT CenGet16(const VOID *P) { USHORT v; memcpy(&v, P, 2); return v; }
ULONG CenGet32(const VOID *P) { ULONG v; memcpy(&v, P, 4); return v; }
VOID CenPut16(VOID *P, USHORT V) { memcpy(P, &V, 2); }
VOID CenPut32(VOID *P, ULONG V) { memcpy(P, &V, 4); }
VOID CenPut64(VOID *P, UINT64 V) { memcpy(P, &V, 8); }
BOOLEAN CenHealthy(CEN_DEVICE *C) { return !C->Faulted && !C->StandbyQuiet; }
NTSTATUS CenFaultAt(CEN_DEVICE *C, NTSTATUS S, ULONG Site) { (void)Site; C->Faulted = TRUE; C->LastError = S; return S; }
VOID CenDelay(ULONG Ms) { now += Ms * MS; }
VOID CenFifoInitialize(CEN_FIFO *Q) { memset(Q, 0, sizeof(*Q)); }
BOOLEAN CenFifoPush(CEN_FIFO *Q, const VOID *P, ULONG n) {
    ULONG next = (Q->Write + 1) % CEN_FIFO_COUNT; if (!n || n > CEN_MAX_PACKET || next == Q->Read) return FALSE;
    Q->Packets[Q->Write].Length = n; memcpy(Q->Packets[Q->Write].Bytes, P, n); Q->Write = next; return TRUE;
}
BOOLEAN CenFifoPeek(CEN_FIFO *Q, CEN_PACKET *P) {
    if (Q->Read == Q->Write) return FALSE;
    P->Length = Q->Packets[Q->Read].Length; memcpy(P->Bytes, Q->Packets[Q->Read].Bytes, P->Length); return TRUE;
}
VOID CenFifoPop(CEN_FIFO *Q) { if (Q->Read != Q->Write) Q->Read = (Q->Read + 1) % CEN_FIFO_COUNT; }
VOID CenFifoClear(CEN_FIFO *Q) { memset(Q, 0, sizeof(*Q)); }
NTSTATUS CenReadAddress(WDFDEVICE D, PCUNICODE_STRING N, UCHAR A[6]) { (void)D; (void)N; memset(A, 2, 6); return STATUS_SUCCESS; }
NTSTATUS CenPrepare(CEN_DEVICE *C, WDFDEVICE D, WDFCMRESLIST R, ULONG F) {
    (void)R; C->Device = D; C->Function = F; C->Lock = &lock; C->Window.Va = window; C->Window.Length = sizeof(window);
    return STATUS_SUCCESS; /* the window's device address is 0: ring addresses are offsets */
}
NTSTATUS CenStart(CEN_DEVICE *C) { C->Running = TRUE; return STATUS_SUCCESS; }
/* One radio alone cannot prove its DMA over, so a stop always ends as a fault. */
NTSTATUS CenStop(CEN_DEVICE *C) { C->Running = FALSE; return CenFaultAt(C, STATUS_IO_TIMEOUT, 0); }
NTSTATUS CenRelease(CEN_DEVICE *C) { (void)C; return STATUS_SUCCESS; }
VOID CenRequestRecovery(CEN_DEVICE *C, ULONG R, BOOLEAN Crash) { (void)C; (void)Crash; reason = R; recoveries++; }
VOID CenRegisterStandby(CEN_DEVICE *C, BOOLEAN (*Q)(PVOID, BOOLEAN), PVOID X) { (void)C; (void)X; quiet = Q; }
/* ---- Windows ---- */
static unsigned wiped;
VOID RtlSecureZeroMemory(PVOID P, SIZE_T n) { memset(P, 0, n); if (P == &bt.Scratch) wiped++; }
NTSTATUS BCryptGenRandom(PVOID A, PUCHAR B, ULONG n, ULONG F) { (void)A; (void)F; memset(B, 7, n); return STATUS_SUCCESS; }
NTSTATUS PoRegisterPowerSettingCallback(PVOID D, LPCGUID G, HOST_POWER_CALLBACK *F, PVOID C, PVOID *H) { (void)D; (void)G; (void)C; displayCallback = F; *H = &device; return STATUS_SUCCESS; }
NTSTATUS WdfDriverCreate(PDRIVER_OBJECT D, PUNICODE_STRING R, PVOID A, WDF_DRIVER_CONFIG *C, PVOID H) { (void)D; (void)R; (void)A; (void)H; return C->Add(NULL, NULL); }
NTSTATUS WdfDeviceCreate(PWDFDEVICE_INIT *I, WDF_OBJECT_ATTRIBUTES *A, WDFDEVICE *D) { (void)I; (void)A; *D = &device; return STATUS_SUCCESS; }
NTSTATUS WdfTimerCreate(WDF_TIMER_CONFIG *C, WDF_OBJECT_ATTRIBUTES *A, WDFTIMER *T) {
    MUST(timerCount < 2 && A->ExecutionLevel == WdfExecutionLevelPassive && !C->Period);
    timers[timerCount].Timer = C->Fn; timers[timerCount].High = C->UseHighResolutionTimer; *T = &timers[timerCount++]; return STATUS_SUCCESS;
}
BOOLEAN WdfTimerStart(WDFTIMER T, LONGLONG Due) {
    uint64_t unit = T->High ? FINE : TICK; BOOLEAN was = T->Due != 0; MUST(Due < 0); CHECK("timer-after-stop", !stopped);
    T->Due = (now + (uint64_t)-Due + unit - 1) / unit * unit; return was;
}
BOOLEAN WdfTimerStop(WDFTIMER T, BOOLEAN W) { BOOLEAN was = T->Due != 0; (void)W; T->Due = 0; return was; }
NTSTATUS WdfWorkItemCreate(WDF_WORKITEM_CONFIG *C, WDF_OBJECT_ATTRIBUTES *A, WDFWORKITEM *W) { (void)A; work.Work = C->Fn; *W = &work; return STATUS_SUCCESS; }
VOID WdfWorkItemEnqueue(WDFWORKITEM W) { W->Queued = 1; }
VOID WdfWorkItemFlush(WDFWORKITEM W) { if (W->Queued) { W->Queued = 0; W->Work(W); } }
NTSTATUS WdfWaitLockAcquire(WDFWAITLOCK L, PVOID T) { (void)T; MUST(!L->Held); L->Held = 1; return STATUS_SUCCESS; }
VOID WdfWaitLockRelease(WDFWAITLOCK L) { MUST(L->Held); L->Held = 0; }
NTSTATUS WdfIoQueueCreate(WDFDEVICE D, WDF_IO_QUEUE_CONFIG *C, PVOID A, WDFQUEUE *Q) { (void)D; (void)C; (void)A; MUST(objectCount < 8); if (Q) *Q = &objects[objectCount]; objectCount++; return STATUS_SUCCESS; }
VOID WdfIoQueuePurge(WDFQUEUE Q, PVOID F, PVOID C) { (void)F; (void)C; Q->Pending = 0; }
VOID WdfIoQueuePurgeSynchronously(WDFQUEUE Q) { Q->Pending = 0; }
/* The stack keeps reads waiting; each one is a buffer it gets back full. */
static struct HOST_OBJECT readRequest; static UCHAR readBuffer[5000]; static unsigned gotEvents, gotData, repost[2];
NTSTATUS WdfIoQueueRetrieveNextRequest(WDFQUEUE Q, WDFREQUEST *R) {
    if (!Q->Pending) return STATUS_INVALID_DEVICE_STATE;
    Q->Pending--; readRequest = (struct HOST_OBJECT){.Out = readBuffer, .OutSize = sizeof(readBuffer), .Type = Q == bt.Reads[0] ? 1 : 2};
    *R = &readRequest; return STATUS_SUCCESS;
}
NTSTATUS WdfRequestForwardToIoQueue(WDFREQUEST R, WDFQUEUE Q) { (void)R; Q->Pending++; return STATUS_SUCCESS; }
NTSTATUS WdfRequestRetrieveInputBuffer(WDFREQUEST R, SIZE_T Min, PVOID *P, SIZE_T *n) { if (R->InSize < Min) return STATUS_BUFFER_TOO_SMALL; *P = R->In; if (n) *n = R->InSize; return STATUS_SUCCESS; }
NTSTATUS WdfRequestRetrieveOutputBuffer(WDFREQUEST R, SIZE_T Min, PVOID *P, SIZE_T *n) { if (R->OutSize < Min) return STATUS_BUFFER_TOO_SMALL; *P = R->Out; if (n) *n = R->OutSize; return STATUS_SUCCESS; }
VOID WdfRequestCompleteWithInformation(WDFREQUEST R, NTSTATUS S, ULONG_PTR I) {
    MUST(!lock.Held); R->Done = 1; R->Status = S; R->Information = I;
    if (R != &readRequest) return;
    MUST(NT_SUCCESS(S)); CHECK("wiped", !bt.Scratch.Length);
    if (R->Type == 1) gotEvents++; else gotData++;
    repost[R->Type - 1]++;
}
static NTSTATUS request(ULONG Code, const void *In, size_t InSize, void *Out, size_t OutSize) {
    static UCHAR in[3000]; struct HOST_OBJECT r = {.In = in, .InSize = InSize, .Out = Out, .OutSize = OutSize};
    memcpy(in, In, InSize); BtIoctl(NULL, &r, OutSize, InSize, Code); return r.Done ? r.Status : STATUS_SUCCESS;
}
static NTSTATUS hci(UCHAR Type, const UCHAR *p, size_t n) {
    UCHAR b[600] = {0}; ULONG taken_ = 0; BTHX_HCI_READ_WRITE_CONTEXT *c = (void *)b;
    c->DataLen = (ULONG)n; c->Type = Type; memcpy(c->Data, p, n);
    return request(IOCTL_BTHX_WRITE_HCI, b, FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + n, &taken_, sizeof(taken_));
}
static void settle(void) { /* work items and the stack's next reads run at once */
    while (work.Queued || repost[0] || repost[1]) {
        unsigned t; UCHAR kind;
        for (t = 0; t < 2; ++t) while (repost[t]) { repost[t]--; kind = t ? HciPacketAclData : HciPacketEvent; request(IOCTL_BTHX_READ_HCI, &kind, 1, NULL, 0); }
        if (work.Queued) { work.Queued = 0; work.Work(&work); }
    }
}
static void run(double ms) {
    uint64_t end = now + (uint64_t)(ms * MS);
    settle();
    for (;;) {
        WDFTIMER t = NULL; unsigned i;
        for (i = 0; i < timerCount; ++i) if (timers[i].Due && (!t || timers[i].Due < t->Due)) t = &timers[i];
        if (!t || t->Due > end) break;
        if (t->Due > now) now = t->Due;
        t->Due = 0; t->Timer(t); settle();
    }
    if (now < end) now = end;
}
/* ---- packets ---- */
static size_t report(UCHAR *e, unsigned n) { memset(e, 0, 40); e[0] = 0x3e; e[1] = 29; e[2] = 0x0d; e[3] = 1; e[4] = 0x13; e[27] = 3; e[28] = (UCHAR)n; return 31; }
static size_t le_up(UCHAR *e) { memset(e, 0, 21); e[0] = 0x3e; e[1] = 19; e[2] = 1; e[4] = 0x40; return 21; }
static size_t le_down(UCHAR *e) { UCHAR d[] = {0x05, 4, 0, 0x40, 0, 0x13}; memcpy(e, d, 6); return 6; }
static size_t le_data(UCHAR *p) { UCHAR d[] = {0x40, 0x20, 4, 0, 1, 2, 3, 4}; memcpy(p, d, 8); return 8; }
static size_t voice_up(UCHAR *e) { memset(e, 0, 19); e[0] = 0x2c; e[1] = 17; e[3] = 0x80; e[11] = 2; e[14] = 60; e[16] = 60; e[18] = 2; return 19; }
static size_t debug(UCHAR *p, unsigned n) { memset(p, 0x5a, 80); p[0] = (UCHAR)n; return 80; } /* the firmware's own log, ring 12 */
static size_t voice(UCHAR *p) { memset(p, 0x55, 63); p[0] = 0x80; p[1] = 0; p[2] = 60; return 63; }
static double worst(unsigned from, unsigned kind) { /* longest time a packet lay in the ring, ms */
    double w = 0; unsigned i;
    for (i = from; i < saidCount; ++i) if (said[i].Kind == kind) {
        double l = said[i].Taken ? (double)(said[i].Taken - said[i].At) / MS : 1e9; if (l > w) w = l;
    }
    return w;
}
static ULONG looks0; static uint64_t time0; static unsigned from0;
static void watch(void) { looks0 = bt.Diagnostic.Looks; time0 = now; from0 = saidCount; heldBack = 0; }
static double rate(void) { return (bt.Diagnostic.Looks - looks0) * 1e7 / (double)(now - time0); }
static void show(const char *name, unsigned kind) {
    double w = saidCount > from0 ? worst(from0, kind) : 0;
    printf("%-26s %6.0f looks/s, longest wait %6.2f ms, held back %u\n", name, rate(), w, heldBack);
}
static void display(ULONG on) { NTSTATUS s = displayCallback(&kBtGuidConsoleDisplayState, &on, sizeof(on), &bt); MUST(NT_SUCCESS(s)); }

int main(void) {
    BTHX_VERSION v = {BTHX_DDI_VERSION_1}; UCHAR e[80], kind; unsigned i, n; CEN_BT_DIAGNOSTIC d; double w;
    static const UCHAR reset[] = {0x03, 0x0c, 0}, scan[] = {0x42, 0x20, 6, 1, 1, 0, 0, 0, 0};
    lock.Held = 0; now = 1000 * MS;
    MUST(NT_SUCCESS(DriverEntry(NULL, NULL)) && timerCount == 2 && !timers[0].High && timers[1].High);
    MUST(NT_SUCCESS(BtPrepare(&device, NULL, NULL)) && NT_SUCCESS(BtEnter(&device, WdfPowerDeviceD3)) && quiet && displayCallback);
    MUST(NT_SUCCESS(request(IOCTL_BTHX_SET_VERSION, &v, sizeof(v), NULL, 0)));
    for (i = 0; i < 4; ++i) { kind = HciPacketEvent; request(IOCTL_BTHX_READ_HCI, &kind, 1, NULL, 0); kind = HciPacketAclData; request(IOCTL_BTHX_READ_HCI, &kind, 1, NULL, 0); }
    MUST(NT_SUCCESS(hci(HciPacketCommand, reset, sizeof(reset))) && bt.Initialized); run(500);

    /* Nothing to do and nobody connected. */
    watch(); run(5000); show("silence", REPLY);
    CHECK("idle-rate", rate() <= 22); CHECK("idle-goes-on", rate() >= 10);

    /* The firmware writes its log all the time; nobody waits for it. A few lines a second, then a lot. */
    watch(); n = bt.Diagnostic.UnsupportedFrames; for (i = 0; i < 230; ++i) say(now + i * 43 * MS + i * 1711, 12, DEBUG, e, debug(e, i));
    run(10000); show("23 log lines/s", DEBUG);
    CHECK("debug-rate", rate() <= 22); CHECK("debug-whole", bt.Diagnostic.UnsupportedFrames - n == 230 && !heldBack);
    watch(); n = bt.Diagnostic.UnsupportedFrames; for (i = 0; i < 3000; ++i) say(now + i * MS, 12, DEBUG, e, debug(e, i));
    run(3200); show("1000 log lines/s", DEBUG);
    CHECK("debug-rate", rate() <= 22); CHECK("debug-whole", bt.Diagnostic.UnsupportedFrames - n == 3000 && !heldBack);
    /* A frame that is thrown away brings no traffic either. */
    watch(); n = bt.Diagnostic.MalformedFrames; for (i = 0; i < 100; ++i) { UCHAR bad[] = {0x0e, 9, 1}; say(now + i * 43 * MS + i * 1711, 7, OTHER, bad, 3); }
    run(5000); show("23 broken events/s", OTHER);
    CHECK("broken-rate", rate() <= 22); CHECK("broken-counted", bt.Diagnostic.MalformedFrames - n == 100);

    /* Windows scans for ever: a few reports a second, as on a desk, then a crowded place, then more than ever fits. */
    CHECK("scan-command", NT_SUCCESS(hci(HciPacketCommand, scan, sizeof(scan)))); watch(); run(1000);
    CHECK("reply-wait", worst(from0, REPLY) <= 2.5);
    watch(); for (i = 0; i < 230; ++i) say(now + i * 43 * MS + i * 1711, 7, REPORT, e, report(e, i));
    n = gotEvents; run(10000); show("23 reports/s", REPORT);
    CHECK("scan-rate", rate() <= 80); CHECK("scan-wait", worst(from0, REPORT) <= 66); CHECK("scan-whole", gotEvents - n == 230 && !heldBack);
    watch(); for (i = 0; i < 2000; ++i) say(now + i * 5 * MS, 7, REPORT, e, report(e, i));
    n = gotEvents; run(10100); show("200 reports/s", REPORT);
    CHECK("crowd-whole", gotEvents - n == 2000 && !heldBack); CHECK("crowd-wait", worst(from0, REPORT) <= 66);
    watch(); for (i = 0; i < 3000; ++i) say(now + i * MS, 7, REPORT, e, report(e, i));
    n = gotEvents; run(3200); show("1000 reports/s", REPORT);
    CHECK("flood-whole", gotEvents - n == 3000); CHECK("flood-held", heldBack <= 60);

    /* A command among the reports is answered as fast as ever. */
    for (i = 0; i < 60; ++i) say(now + i * 40 * MS, 7, REPORT, e, report(e, i));
    run(700); watch(); CHECK("scan-command", NT_SUCCESS(hci(HciPacketCommand, scan, sizeof(scan)))); run(900);
    CHECK("reply-wait", worst(from0, REPLY) <= 2.5); run(1000);

    /* A mouse: connected and still, then moved, then still again, then gone. */
    say(now + 10 * MS, 7, OTHER, e, le_up(e)); run(1000); CHECK("links", bt.Hci.LinksUp == 1);
    watch(); run(5000); show("connected, still", REPLY); CHECK("linked-rate", rate() <= 150);
    watch(); say(now + 3 * MS + 777, 10, OTHER, e, le_data(e)); run(50); w = worst(from0, OTHER); CHECK("linked-first", w <= 9);
    watch(); for (i = 0; i < 100; ++i) say(now + i * 11 * MS + i * 313, 10, OTHER, e, le_data(e));
    n = gotData; run(1200); show("connected, moving", OTHER);
    CHECK("moving-wait", worst(from0, OTHER) <= 2.5); CHECK("moving-whole", gotData - n == 100);
    say(now, 7, OTHER, e, le_down(e)); run(500); CHECK("links", !bt.Hci.LinksUp);
    watch(); run(3000); show("after the link", REPLY); CHECK("idle-again", rate() <= 22);

    /* Voice, a packet every 3.75 ms into 8 buffers, with the display on and off. */
    for (kind = 0; kind < 2; ++kind) {
        say(now + 5 * MS, 7, OTHER, e, voice_up(e)); run(200); MUST(bt.Hci.Sco.Up && bt.Hci.Sco.Handle == 0x80);
        if (kind) display(0);
        watch(); n = bt.Diagnostic.ScoRxPackets; for (i = 0; i < 800; ++i) say(now + i * 37500ull, 9, VOICE, e, voice(e));
        run(3100); show(kind ? "voice, display off" : "voice", VOICE);
        CHECK("voice-whole", bt.Diagnostic.ScoRxPackets - n == 800 && !heldBack); CHECK("voice-wait", worst(from0, VOICE) <= 9);
        { UCHAR gone[] = {0x05, 4, 0, 0x80, 0, 0x13}; say(now, 7, OTHER, gone, 6); run(300); MUST(!bt.Hci.Sco.Up); }
    }

    /* Display off, and on again. */
    run(500); watch(); run(3000); show("display off", REPLY); CHECK("dark-rate", rate() <= 21); CHECK("dark-goes-on", rate() >= 10);
    say(now, 7, OTHER, e, le_up(e)); run(300); watch(); run(3000); show("display off, connected", REPLY); CHECK("dark-rate", bt.Hci.LinksUp == 1 && rate() <= 21);
    say(now, 7, OTHER, e, le_down(e)); run(300);
    display(1); run(20); watch(); run(3000); CHECK("light-again", rate() >= 10 && rate() <= 22);

    /* A standby: nothing runs in it, and the radio is looked at again after it. */
    MUST(quiet(&bt, TRUE)); watch(); WdfWorkItemEnqueue(bt.ServiceWork); run(3000); CHECK("standby-quiet", bt.Diagnostic.Looks == looks0 && !timers[0].Due && !timers[1].Due);
    say(now, 7, OTHER, e, le_up(e)); MUST(quiet(&bt, FALSE)); run(40); CHECK("standby-back", bt.Hci.LinksUp == 1 && worst(saidCount - 1, OTHER) <= 16);

    /* The counters the diagnostic tool shows. */
    { struct HOST_OBJECT r = {.Out = (UCHAR *)&d, .OutSize = sizeof(d)}; BtDiagnosticIoctl(NULL, &r, sizeof(d), 0, IOCTL_CEN_BT_DIAGNOSTIC); MUST(NT_SUCCESS(r.Status)); }
    CHECK("counters", d.Size == sizeof(d) && d.LinksUp == 1 && d.Looks == bt.Diagnostic.Looks && d.ScanReportEvents == 230 + 2000 + 3000 + 60 && d.NextLookMs == 1);
    CHECK("reset-links", NT_SUCCESS(hci(HciPacketCommand, reset, sizeof(reset))) && !bt.Hci.LinksUp); run(100);

    /* A firmware that is gone: asked for once, and the looking ends. */
    CHECK("wiped", wiped && !bt.Scratch.Length);
    MUST(NT_SUCCESS(BtExit(&device, WdfPowerDeviceD3)) && bt.WarmSuspended); stopped = 1; watch(); run(1000); CHECK("stop", bt.Diagnostic.Looks == looks0); stopped = 0;
    MUST(NT_SUCCESS(BtEnter(&device, WdfPowerDeviceD3))); run(100); CHECK("warm-back", bt.Diagnostic.Looks > looks0);
    CenFaultAt(&bt.Bus, STATUS_IO_TIMEOUT, 0); run(1000); WdfWorkItemEnqueue(bt.ServiceWork); run(100); CHECK("fault-once", recoveries == 1 && reason == CEN_RECOVERY_FAULT && !bt.Ready && !timers[0].Due && !timers[1].Due);

    /* The bus refused that, and the Mac sleeps and wakes: it still counts as a fault. */
    MUST(!NT_SUCCESS(BtExit(&device, WdfPowerDeviceD3)) && !bt.WarmSuspended);
    CHECK("wake-fault", !NT_SUCCESS(BtEnter(&device, WdfPowerDeviceD3)) && recoveries == 2 && reason == CEN_RECOVERY_FAULT);
    /* A radio that never worked does not ask. A healthy one that was hibernated asks, and that does not count. */
    for (i = 0; i < 2; ++i) {
        bt.Bus.Faulted = FALSE; bt.RecoveryRequested = FALSE; bt.Ready = TRUE; bt.Initialized = i; systemAction = PowerActionHibernate;
        MUST(!NT_SUCCESS(BtExit(&device, WdfPowerDeviceD3)) && !bt.WarmSuspended);
        CHECK(i ? "wake-healthy" : "wake-never-worked", !NT_SUCCESS(BtEnter(&device, WdfPowerDeviceD3)) && recoveries == 2 + i &&
              reason == (i ? CEN_RECOVERY_RESUME : CEN_RECOVERY_FAULT)); /* 0: still the one before */
    }
    printf("%s checks=%u failures=%u\n", failures ? "FAIL" : "PASS", checks, failures);
    return failures != 0;
}
