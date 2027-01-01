/* SPDX-License-Identifier: MIT
 * Which restart requests the bus grants: the verbatim production BusRecover
 * with a registry value and a clock. Failure model: BUS.md, B1-B5. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t ULONG;
typedef int64_t LONGLONG;
typedef int32_t NTSTATUS;
typedef int BOOLEAN;
typedef void VOID, *PVOID;
typedef union { struct { ULONG LowPart; int32_t HighPart; }; LONGLONG QuadPart; } LARGE_INTEGER;
typedef struct { int unused; } *WDFKEY, *WDFDEVICE;
typedef struct { WDFDEVICE Device; volatile long RecoveryRequested; } BUS_CONTEXT;
#define FALSE 0
#define TRUE 1
#define NT_SUCCESS(s) ((s) >= 0)
#define PASSIVE_LEVEL 0
#define REG_BINARY 3u
#define PLUGPLAY_REGKEY_DEVICE 1
#define KEY_READ 1
#define KEY_WRITE 2
#define WDF_NO_OBJECT_ATTRIBUTES NULL
#define WdfDeviceFailedAttemptRestart 1
#define DECLARE_CONST_UNICODE_STRING(n, t) const char n[] = "" #t
#define RtlZeroMemory(p, n) memset(p, 0, n)

static struct { unsigned char Data[128]; ULONG Length, Type; int Open; } reg;
static LONGLONG clock100ns;
static unsigned restarts, crashes, keys, handles;
static int KeGetCurrentIrql(void) { return PASSIVE_LEVEL; }
static void KeQuerySystemTimePrecise(LARGE_INTEGER *t) { t->QuadPart = clock100ns; }
static long InterlockedExchange(volatile long *t, long v) { long old = *t; *t = v; return old; }
static NTSTATUS WdfDeviceOpenRegistryKey(WDFDEVICE d, int k, int a, void *o, WDFKEY *key) {
    static int one;
    (void)d; (void)k; (void)a; (void)o;
    if (!reg.Open) return -1;
    ++keys; *key = (WDFKEY)(void *)&one; return 0;
}
static NTSTATUS WdfRegistryQueryValue(WDFKEY k, const void *n, ULONG size, void *v, ULONG *length, ULONG *type) {
    (void)k; (void)n;
    if (!reg.Length) return -1;
    *length = reg.Length; *type = reg.Type;
    if (reg.Length > size) return -1;
    memcpy(v, reg.Data, reg.Length); return 0;
}
static NTSTATUS WdfRegistryAssignValue(WDFKEY k, const void *n, ULONG type, ULONG size, const void *v) {
    (void)k; (void)n;
    if (size > sizeof(reg.Data)) return -1;
    memcpy(reg.Data, v, size); reg.Length = size; reg.Type = type; return 0;
}
static void *WdfRegistryWdmGetHandle(WDFKEY k) { return k; }
static NTSTATUS ZwFlushKey(void *h) { (void)h; ++handles; return 0; }
static void WdfRegistryClose(WDFKEY k) { (void)k; --keys; }
static void WdfDeviceSetFailed(WDFDEVICE d, int action) { (void)d; if (action == WdfDeviceFailedAttemptRestart) ++restarts; }
static void BusRecordCrash(BUS_CONTEXT *b, ULONG f, ULONG r) { (void)b; (void)f; (void)r; ++crashes; }

#include "bus-recover-production.inc"

static BUS_CONTEXT bus;
static unsigned cases, failures;
static const char *scenario;
static void check(int good, const char *what) {
    ++cases; failures += !good;
    printf("{\"case\":\"%s\",\"check\":\"%s\",\"event\":\"%s\"}\n", scenario, what, good ? "pass" : "fail");
}
static void fresh(const char *name) {
    scenario = name; memset(&reg, 0, sizeof(reg)); reg.Open = 1;
    clock100ns = 134000000000000000LL; restarts = crashes = 0; bus.RecoveryRequested = 0;
}
static ULONG word(unsigned i) { ULONG v; memcpy(&v, reg.Data + 4 * i, 4); return v; }
/* One request in a new start of the bus, SECONDS after the last one: did it restart? */
static int ask(ULONG reason, unsigned seconds) {
    unsigned before = restarts;
    bus.RecoveryRequested = 0; clock100ns += seconds * 10000000LL;
    BusRecover(&bus, 1, reason, FALSE);
    return restarts != before;
}

int main(void) {
    unsigned i, granted;

    fresh("faults");
    for (i = granted = 0; i < 6; ++i) granted += (unsigned)ask(i % 2 ? CEN_RECOVERY_START : CEN_RECOVERY_FAULT, 60);
    check(granted == 3, "three an hour");
    check(word(1) == 6 && word(2) == 3 && word(5) == 2, "the record says requests, refused, outcome");
    check(!ask(CEN_RECOVERY_TEST, 60) && !ask(99, 60), "a test fault and an unknown reason count too");
    check(ask(CEN_RECOVERY_FAULT, 3600), "again an hour later");

    fresh("off-and-on");
    for (i = granted = 0; i < 12; ++i) granted += (unsigned)ask(CEN_RECOVERY_REUSE, 30);
    check(granted == 12, "as often as somebody wants");
    check(word(1) == 12 && word(2) == 0 && word(4) == CEN_RECOVERY_REUSE && word(5) == 1, "recorded all the same");
    for (i = granted = 0; i < 5; ++i) granted += (unsigned)ask(CEN_RECOVERY_FAULT, 1);
    check(granted == 3, "nothing of the budget is gone");

    fresh("wake-ups");
    for (i = granted = 0; i < 12; ++i) granted += (unsigned)ask(CEN_RECOVERY_RESUME, 30);
    check(granted == 12 && ask(CEN_RECOVERY_FAULT, 1), "every one, and nothing of the budget is gone");

    fresh("way-back");
    for (i = 0; i < 4; ++i) (void)ask(CEN_RECOVERY_FAULT, 10);
    check(word(5) == 2, "the limit refuses");
    check(ask(CEN_RECOVERY_REUSE, 10), "off and on still works");
    for (i = 0; i < 8; ++i) (void)ask(i % 2 ? CEN_RECOVERY_RESUME : CEN_RECOVERY_REUSE, 10);
    check(!ask(CEN_RECOVERY_FAULT, 10), "and does not make room for more faults");

    fresh("one-per-start");
    BusRecover(&bus, 1, CEN_RECOVERY_REUSE, FALSE); BusRecover(&bus, 2, CEN_RECOVERY_FAULT, TRUE); BusRecover(&bus, 2, CEN_RECOVERY_REUSE, FALSE);
    check(restarts == 1 && word(2) == 2 && word(5) == 3 && crashes == 0, "off and on first");
    fresh("one-per-start-fault");
    BusRecover(&bus, 1, CEN_RECOVERY_FAULT, TRUE); BusRecover(&bus, 2, CEN_RECOVERY_REUSE, FALSE);
    check(restarts == 1 && crashes == 1, "fault first, with its crash record");

    fresh("odd-record");
    for (i = 0; i < 3; ++i) (void)ask(CEN_RECOVERY_FAULT, 1);
    reg.Length = 52;
    check(ask(CEN_RECOVERY_FAULT, 1) && reg.Length == 56 && word(1) == 1, "another size starts over");
    for (i = 0; i < 3; ++i) (void)ask(CEN_RECOVERY_FAULT, 1);
    reg.Type = 1;
    check(ask(CEN_RECOVERY_FAULT, 1) && word(1) == 1, "another type starts over");
    for (i = 0; i < 3; ++i) (void)ask(CEN_RECOVERY_FAULT, 1);
    reg.Data[0] ^= 1;
    check(ask(CEN_RECOVERY_FAULT, 1) && word(1) == 1, "another signature starts over");
    fresh("no-key");
    reg.Open = 0;
    check(ask(CEN_RECOVERY_FAULT, 1) && ask(CEN_RECOVERY_REUSE, 1), "restarts without the record");
    fresh("old-record");
    for (i = 0; i < 3; ++i) (void)ask(CEN_RECOVERY_FAULT, 1);
    check(ask(CEN_RECOVERY_REUSE, 1), "three times that an older driver counted do not refuse off and on");
    check(keys == 0 && handles != 0, "every key is closed and flushed");
    printf("{\"event\":\"summary\",\"cases\":%u,\"failures\":%u,\"result\":\"%s\"}\n", cases, failures, failures ? "failed" : "passed");
    return failures != 0;
}
