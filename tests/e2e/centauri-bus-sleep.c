/* SPDX-License-Identifier: MIT
 * What the N1 bus does in D3 and in the D0 after it: the verbatim production
 * callbacks with a model of the chip. Failure model: BUS.md, S1-S10. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "CentauriPlatformCore.h"
#include "CentauriPcieCore.h"

typedef uint32_t ULONG;
typedef int32_t NTSTATUS;
typedef int BOOLEAN, WDF_POWER_DEVICE_STATE;
typedef void VOID;
typedef struct { int unused; } *WDFWAITLOCK, *WDFWORKITEM;
typedef struct {
    struct { struct { enum cen_phase phase; int error; } Core; int OwnerHeld, Closing; } Provider;
    struct { unsigned clamped, link_up; } Pcie;
    int Device, ResourcesHeld, Suspended, WarmSuspended, StandbyClamped;
    volatile long Closing;
    volatile long ResumeRequested;
    WDFWAITLOCK Lock, StandbyLock;
    WDFWORKITEM ResumeWork;
    BOOLEAN (*StandbyQuiet[2])(void *, BOOLEAN);
    void *StandbyContext[2];
} BUS_CONTEXT, *WDFDEVICE;
enum { WdfPowerDeviceD0 = 1, WdfPowerDeviceD3 = 4, WdfPowerDeviceD3Final = 5 };
enum { PowerActionNone, PowerActionHibernate, PowerActionShutdownOff };
#define FALSE 0
#define TRUE 1
#define STATUS_SUCCESS 0
#define STATUS_DEVICE_NOT_READY ((NTSTATUS)0xc00000a3)
#define STATUS_DEVICE_HARDWARE_ERROR ((NTSTATUS)0xc0000483)
#define WdfDeviceFailedAttemptRestart 1
#define BusContext(x) (x)
#define WdfWorkItemGetParentObject(x) ((void)(x), &bus)

static BUS_CONTEXT bus;
static int action, locked, clamps, clamp_fails, power_lost, master_off, bar_reads, reads, queued, restarts;
static ULONG steps[16], marks;
static int WdfDeviceGetSystemPowerAction(WDFDEVICE d) { (void)d; return action; }
static void WdfWaitLockAcquire(WDFWAITLOCK l, void *t) { (void)l; (void)t; ++locked; }
static void WdfWaitLockRelease(WDFWAITLOCK l) { (void)l; --locked; }
static inline long InterlockedCompareExchange(volatile long *t, long v, long c) {
    long old = *t; if (old == c) *t = v; return old;
}
static long InterlockedExchange(volatile long *t, long v) { long old = *t; *t = v; return old; }
static void WdfWorkItemEnqueue(WDFWORKITEM w) { (void)w; ++queued; }
static void WdfDeviceSetFailed(int d, int how) { (void)d; if (how == WdfDeviceFailedAttemptRestart) ++restarts; }
static void BusMark(BUS_CONTEXT *b, ULONG step, NTSTATUS status) { (void)b; (void)status; steps[marks++ % 16] = step; }
/* A chip that lost its power answers with all-ones. */
static int ReadPcie(void *b, int space, unsigned f, uint32_t off, unsigned width, uint32_t *v) {
    (void)b; (void)width; ++reads;
    *v = space != CEN_ECAM || f || power_lost ? UINT32_MAX : !off ? 0x1901106b : master_off ? 0x00100002 : 0x00100006; return 0;
}
static int ReadCore(void *b, int space, unsigned f, uint32_t off, uint32_t *v) {
    (void)b; ++reads; ++bar_reads; *v = space != CEN_BAR || f || off != 0x8000 || power_lost ? UINT32_MAX : 2; return 0;
}
/* Only the whole chip: a radio's own stop has no place in the bus's D3. */
static int Quiet(BUS_CONTEXT *b, int function) { (void)b; clamps += function == -1; return clamp_fails ? -1 : 0; }

#include "bus-sleep-production.inc"

static unsigned cases, failures;
static const char *scenario;
static void check(int good, const char *what) {
    ++cases; failures += !good;
    printf("{\"case\":\"%s\",\"check\":\"%s\",\"event\":\"%s\"}\n", scenario, what, good ? "pass" : "fail");
}
static int marked(ULONG step) {
    ULONG i;
    for (i = 0; i < marks && i < 16; i++) if (steps[i] == step) return 1;
    return 0;
}
static void sleep_with(const char *name, enum cen_phase phase, int error, int why) {
    static int one;
    scenario = name; memset(&bus, 0, sizeof(bus));
    bus.Provider.Core.phase = phase; bus.Provider.Core.error = error; bus.Provider.OwnerHeld = 1;
    bus.ResourcesHeld = 1; bus.ResumeWork = (WDFWORKITEM)(void *)&one; bus.Pcie.link_up = 1;
    action = why; clamps = power_lost = master_off = bar_reads = reads = queued = restarts = 0; marks = 0;
}
static void down(void) { check(BusD0Exit(&bus, WdfPowerDeviceD3) == STATUS_SUCCESS && !locked, "D3 is accepted"); }
static void reloads(void) {
    check(BusD0Entry(&bus, WdfPowerDeviceD3) == STATUS_SUCCESS && !locked, "D0 is accepted");
    check(queued == 1 && bus.ResumeRequested && bus.Provider.Closing, "D0 queues one reload");
    BusResumeRestart(bus.ResumeWork); check(restarts == 1, "the reload restarts the bus");
}
int main(void) {
    (void)InterlockedCompareExchange;
    static const struct { const char *name; int why; enum cen_phase phase; int error; } off[] = {
        {"hibernate", PowerActionHibernate, CEN_READY, 0},
        {"hibernate after a radio stopped alone", PowerActionHibernate, CEN_FAILED, CEN_QUARANTINED},
        {"hibernate after an I/O error", PowerActionHibernate, CEN_FAILED, CEN_IO},
        {"shutdown", PowerActionShutdownOff, CEN_READY, 0},
        {"shutdown after a radio stopped alone", PowerActionShutdownOff, CEN_FAILED, CEN_QUARANTINED}};
    unsigned i;
    for (i = 0; i < sizeof(off) / sizeof(off[0]); i++) {
        sleep_with(off[i].name, off[i].phase, off[i].error, off[i].why); down();
        check(clamps == 1 && bus.Suspended && marked(0x12), "the whole chip is clamped"); reloads();
    }
    sleep_with("clamp fails", CEN_FAILED, CEN_QUARANTINED, PowerActionHibernate); clamp_fails = 1; down();
    clamp_fails = 0; check(clamps == 1 && bus.Suspended, "it is recorded and still reloads"); reloads();
    sleep_with("hibernate out of standby", CEN_READY, 0, PowerActionHibernate); bus.StandbyClamped = 1; down();
    check(!clamps && bus.Suspended, "a clamped chip is left alone"); reloads();
    for (i = 0; i < 2; i++) {
        enum cen_phase phase = i ? CEN_FAILED : CEN_READY; int error = i ? CEN_QUARANTINED : 0;
        sleep_with(i ? "warm after a radio stopped alone" : "warm", phase, error, PowerActionNone); down();
        check(!clamps && bus.WarmSuspended && !bus.Suspended && marked(0x16), "the chip stays up");
        check(BusD0Entry(&bus, WdfPowerDeviceD3) == STATUS_SUCCESS && !locked, "D0 is accepted");
        check(reads && !queued && !bus.WarmSuspended && marked(0x15), "the chip is looked at, nothing to reload");
        sleep_with(i ? "warm, power lost, after a radio stopped alone" : "warm, power lost", phase, error, PowerActionNone);
        down(); power_lost = 1; reloads();
    }
    /* A standby clamp that failed half way (step 0x19): reset is on, the core failed. */
    sleep_with("warm, chip in reset", CEN_FAILED, CEN_IO, PowerActionNone); bus.Pcie.clamped = 1; bus.Pcie.link_up = 0;
    down(); reloads(); check(!reads, "nothing behind the port is read");
    sleep_with("warm, no link", CEN_FAILED, CEN_IO, PowerActionNone); bus.Pcie.link_up = 0;
    down(); reloads(); check(!reads, "nothing behind the port is read");
    /* The same clamp, given up earlier: the link is up, bus mastering is off. */
    sleep_with("warm, clamp given up", CEN_FAILED, CEN_QUARANTINED, PowerActionNone); master_off = 1;
    down(); reloads(); check(reads && !bar_reads, "no register of the chip is read");
    sleep_with("not started", CEN_NEW, 0, PowerActionHibernate); down();
    check(!clamps && !bus.Suspended && !bus.WarmSuspended, "nothing is touched");
    check(BusD0Entry(&bus, WdfPowerDeviceD3) == STATUS_DEVICE_NOT_READY && !queued && !reads, "no restart loop");
    sleep_with("removal", CEN_READY, 0, PowerActionShutdownOff);
    check(BusD0Exit(&bus, WdfPowerDeviceD3Final) == STATUS_SUCCESS && bus.Closing && !clamps, "release does the drain");
    printf("{\"event\":\"summary\",\"checks\":%u,\"failures\":%u,\"result\":\"%s\"}\n", cases, failures,
           failures ? "failed" : "passed");
    return failures != 0;
}
