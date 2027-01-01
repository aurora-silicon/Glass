/* SPDX-License-Identifier: MIT */
/*
 * AppleMemoryFloor.c, as built for Windows, against a model of the T8142 voter registers, the
 * registry, the no-wake timer and the CPUs. One process per scenario, because the driver part has one
 * life per boot. The scenarios are named after the rules MF-1 to MF-11 in AppleMemoryFloorCore.h.
 */
#include <stdio.h>
#include <stdlib.h>
#if defined(__has_include) && __has_include(<uchar.h>)
#include <uchar.h>
#else
#include <stdint.h>
typedef uint16_t char16_t;
#endif
#include "AppleMemoryFloor.c"

#define FAIL(...) do { printf("FAIL line %d at %.1f ms: ", __LINE__, ms()); printf(__VA_ARGS__); \
                       printf("\n"); exit(1); } while (0)
#define EXPECT(c, ...) do { if (!(c)) FAIL(__VA_ARGS__); } while (0)
#define TPS 24000000ull
#define TPMS (TPS / 1000ull)
#define TICK_MS 15.6

/* -- The machine ---------------------------------------------------------- */
static uint64_t t = TPS;                 /* one second after power on */
static double ms(void);
static uint32_t voter[5], pending[5], enable[4];
static bool started, powered = true, stuck = false, stuckWord = false;
static unsigned pendingPolls = 0;
static APPLE_MEMORY_FLOOR_DESC activeDesc;
static const APPLE_MEMORY_FLOOR_DESC *t8142_desc(void)
{
    if (activeDesc.VotersPa == 0) {
        EXPECT(AppleMemoryFloorPolicyForChipId(0x8142u, &activeDesc), "T8142 policy");
        activeDesc.VotersPa = UINT64_C(0x382700000);
        activeDesc.VotersBytes = 0x10000u;
        activeDesc.RailsPa = UINT64_C(0x382806000);
        activeDesc.Agents = 4u;
        activeDesc.Rails = 3u;
        activeDesc.StaticAgents = (1u << 0) | (1u << 1) | (1u << 3);
        activeDesc.OwnAgent = 1u;
        activeDesc.PmpAgent = 0u;
        activeDesc.ApAgent = 3u;
    }
    return &activeDesc;
}
static const APPLE_MEMORY_FLOOR_DESC *t6050_desc(void)
{
    EXPECT(AppleMemoryFloorPolicyForChipId(0x6050u, &activeDesc), "T6050 policy");
    activeDesc.VotersPa = UINT64_C(0x286700000);
    activeDesc.VotersBytes = 0x14000u;
    activeDesc.RailsPa = UINT64_C(0x286806000);
    activeDesc.Agents = 5u;
    activeDesc.Rails = 4u;
    activeDesc.StaticAgents = (1u << 0) | (1u << 1) | (1u << 3);
    activeDesc.OwnAgent = 1u;
    activeDesc.PmpAgent = 0u;
    activeDesc.ApAgent = 3u;
    return &activeDesc;
}
static unsigned reads, writes;
static KSPIN_LOCK *held;
static struct { bool set, unlimited; uint64_t due; EXT_CALLBACK_FN fn; } timer;
static CALLBACK_FN hello;
static struct { const char16_t *name; uint32_t value; bool present; } reg[3] = {
    { u"MemFloorMode", 0, false }, { u"MemFloorOnce", 0, false }, { u"MemFloorRest", 0, false } };
static bool flushFails, flushed;
static uint8_t votersMap[1], railsMap[1];
static unsigned wakes;                   /* timer expiries that could wake an idle CPU */
static uint32_t stateNow[2] = { 2, 2 };  /* clocks: E, P */
static bool lowPower;
static double busy[2];                   /* load of CPU 0 (E) and CPU 6 (P), the rest idles */

static double ms(void) { return (double)t / TPMS; }
ULONG64 Now(void) { return t; }
ULONG64 TicksPerSecond(void) { return TPS; }
void KeInitializeSpinLock(KSPIN_LOCK *l) { l->Held = 0; }
void KeAcquireSpinLock(KSPIN_LOCK *l, KIRQL *i) { EXPECT(!l->Held, "lock taken twice"); l->Held = 1; held = l; *i = 0; }
void KeReleaseSpinLock(KSPIN_LOCK *l, KIRQL i) { (void)i; EXPECT(l->Held, "lock not held"); l->Held = 0; held = NULL; }

PVOID MmMapIoSpaceEx(PHYSICAL_ADDRESS pa, size_t n, ULONG prot)
{
    (void)prot;
    if ((pa.QuadPart == 0x382700000 && n == 0x10000) ||
        (pa.QuadPart == 0x286700000 && n == 0x14000))
        return (PVOID)(uintptr_t)0x10000000;
    if ((pa.QuadPart == 0x382806000 && n == 0x3000) ||
        (pa.QuadPart == 0x286806000 && n == 0x3000))
        return (PVOID)(uintptr_t)0x20000000;
    FAIL("maps %#llx (%zu)", (long long)pa.QuadPart, n);
}

static uint32_t counted(unsigned agent)
{
    uint32_t w = 0;
    unsigned rmax = activeDesc.Rails ? activeDesc.Rails : 3u;
    for (unsigned r = 0; r < rmax && r < 4u; r++)
        if (enable[r] & (1u << agent)) w |= voter[agent] & (0xfu << 4 * r);
    return w;
}

/* The states the rails run at. */
static uint32_t rails(void)
{
    uint32_t w = 0;
    unsigned amax = activeDesc.Agents ? activeDesc.Agents : 4u;
    for (unsigned a = 0; a < amax && a < 5u; a++) w = AppleMemoryFloorMax(w, counted(a));
    return w;
}

static uint32_t *reg32(uintptr_t a, bool write)
{
    EXPECT(powered, "register access while the SoC is off");
    EXPECT(held != NULL, "register access without the lock");
    if (a >= 0x10000000 && a < 0x10014000 && (a & 0x3fff) == 0) {
        unsigned idx = (unsigned)((a - 0x10000000) >> 14);
        EXPECT(idx < 5u, "agent out of range");
        EXPECT(!write || idx == 1u, "writes the floor of another agent");
        return &voter[idx];
    }
    if (!write && a >= 0x10000000 && a < 0x10014000 && (a & 0x3fff) == 4) {
        unsigned idx = (unsigned)((a - 0x10000000) >> 14);
        EXPECT(idx < 5u, "pending agent out of range");
        if (pending[idx] != 0u) {
            pendingPolls++;
            if (pendingPolls >= 2u)
                pending[idx] = 0u;
        }
        return &pending[idx];
    }
    if (a >= 0x20002000 && a <= 0x2000200c && (a & 3) == 0) return &enable[(a - 0x20002000) / 4];
    if (!write && a >= 0x20000000 && a <= 0x20000010 && (a & 3) == 0) {
        static uint32_t c;
        c = counted((unsigned)((a & 0x1f) / 4));
        return &c;
    }
    FAIL("%s of an unknown register %#lx", write ? "write" : "read", (unsigned long)a);
}
ULONG READ_REGISTER_ULONG(volatile ULONG *r)
{
    /* the first reads, in Start, come before anybody could hold the lock */
    static KSPIN_LOCK start;
    KSPIN_LOCK *was = held;
    if (!held && !started) held = &start;
    uint32_t v = *reg32((uintptr_t)r, false);
    held = was;
    reads++;
    return v;
}
void WRITE_REGISTER_ULONG(volatile ULONG *r, ULONG v)
{
    uint32_t *p = reg32((uintptr_t)r, true);
    writes++;
    if (!stuck && !(stuckWord && p == &voter[1])) *p = v;
}

PEX_TIMER ExAllocateTimer(EXT_CALLBACK_FN f, PVOID c, ULONG a)
{
    (void)c;
    EXPECT(a == EX_TIMER_NO_WAKE, "timer may wake a CPU at any time");
    timer.fn = f;
    return (PEX_TIMER)&timer;
}
BOOLEAN ExSetTimer(PEX_TIMER x, LONGLONG due, LONGLONG period, EXT_SET_PARAMETERS *p)
{
    (void)x;
    EXPECT(due < 0 && period == 0, "timer form");
    timer.set = true;
    timer.unlimited = p->NoWakeTolerance == EX_TIMER_UNLIMITED_TOLERANCE;
    timer.due = t + (uint64_t)-due * TPS / 10000000ull;
    return TRUE;
}
BOOLEAN ExCancelTimer(PEX_TIMER x, PVOID p) { (void)x; (void)p; timer.set = false; return TRUE; }
NTSTATUS ExCreateCallback(PCALLBACK_OBJECT *c, OBJECT_ATTRIBUTES *o, BOOLEAN a, BOOLEAN b)
{ (void)o; (void)a; (void)b; *c = (PCALLBACK_OBJECT)&hello; return 0; }
PVOID ExRegisterCallback(PCALLBACK_OBJECT c, CALLBACK_FN f, PVOID x) { (void)c; (void)x; hello = f; return (PVOID)1; }

static int find(UNICODE_STRING *n)
{
    for (int i = 0; i < 3; i++) {
        const char16_t *a = reg[i].name, *b = (const char16_t *)n->Buffer;
        while (*a && *a == *b) a++, b++;
        if (*a == *b) return i;
    }
    FAIL("unknown value name");
}
NTSTATUS ZwQueryValueKey(HANDLE k, UNICODE_STRING *n, int cls, PVOID info, ULONG bytes, PULONG got)
{
    KEY_VALUE_PARTIAL_INFORMATION *kv = info;
    int i = find(n);
    (void)k; (void)cls;
    if (!reg[i].present) return -1;
    EXPECT(bytes >= offsetof(KEY_VALUE_PARTIAL_INFORMATION, Data) + 4, "buffer");
    kv->Type = REG_DWORD; kv->DataLength = 4; *got = 16;
    memcpy(kv->Data, &reg[i].value, 4);
    return 0;
}
NTSTATUS ZwDeleteValueKey(HANDLE k, UNICODE_STRING *n)
{
    int i = find(n);
    (void)k;
    if (!reg[i].present) return STATUS_OBJECT_NAME_NOT_FOUND;
    reg[i].present = false;
    return 0;
}
NTSTATUS ZwFlushKey(HANDLE k)
{
    (void)k;
    EXPECT(!reg[1].present, "flushed before the value was deleted");
    if (flushFails) return -1;
    flushed = true;
    return 0;
}

/* -- The PEP and the CPUs ------------------------------------------------- */
static ULONG clusterOf(ULONG c) { return c < 6 ? 0 : c < 10 ? 1 : MAXULONG; }
static ULONG levelPct(ULONG c) { return stateNow[c]; }
static BOOLEAN lowPowerNow(void) { return lowPower; }
static int aneTold = -1;
static unsigned aneCalls;
static void aneWorks(BOOLEAN w) { EXPECT(!held, "told under the lock"); aneTold = w; aneCalls++; }
static const MEMORY_FLOOR_CPUS cpus = { 2, 32, clusterOf, levelPct, lowPowerNow, aneWorks };
static void begin(const APPLE_MEMORY_FLOOR_DESC *d) { MemoryFloorStart(d, &cpus, (HANDLE)1); started = true; }
static bool idleNow[32], seesIdle = true;

static void setIdle(ULONG c, bool idle)
{
    if (!seesIdle || idle == idleNow[c]) return;
    idleNow[c] = idle;
    if (idle) MemoryFloorIdleEnter(c); else MemoryFloorIdleExit(c);
}

/* Lowest rails since the last reset of these. */
static uint32_t low = 0x77, high;
static void watch(void)
{
    uint32_t r = rails();
    if (r != AppleMemoryFloorMax(r, low)) low = ((r & 0xf) < (low & 0xf) ? r & 0xf : low & 0xf) |
                                                ((r & 0xf0) < (low & 0xf0) ? r & 0xf0 : low & 0xf0);
    high = AppleMemoryFloorMax(r, high);
}

/* Time passes in 0.1 ms steps. The timer runs at a clock tick, and if its tolerance is unlimited only
 * while some CPU is awake. */
static void run(double forMs)
{
    const uint64_t end = t + (uint64_t)(forMs * TPMS);
    while (t < end) {
        t += TPMS / 10;
        const double phase = (double)(t / (TPMS / 10) % 40) / 40.0; /* 4 ms bursts */
        for (ULONG c = 0; c < 10; c++)
            setIdle(c, !((c == 0 && phase < busy[0]) || (c == 6 && phase < busy[1])));
        bool awake = false;
        for (ULONG c = 0; c < 10; c++) awake |= !idleNow[c];
        const uint64_t tick = (uint64_t)(TICK_MS * TPMS);
        if (powered && timer.set && t >= timer.due && t / tick != (t - TPMS / 10) / tick &&
            (awake || !timer.unlimited)) {
            timer.set = false;
            if (!awake) wakes++;
            timer.fn(NULL, NULL);
        }
        watch();
    }
}

static APPLE_MEMORY_FLOOR_INTERFACE *say_hello(void)
{
    APPLE_MEMORY_FLOOR_INTERFACE *i = NULL;
    if (hello) hello(NULL, APPLE_MEMORY_FLOOR_HELLO, &i);
    return i;
}
static APPLE_CPUFREQ_MEMORY_FLOOR_STATUS st(void) { APPLE_CPUFREQ_MEMORY_FLOOR_STATUS s; MemoryFloorStatus(&s); return s; }

static APPLE_MEMORY_FLOOR_INTERFACE *boot(uint32_t mode, bool once, uint32_t rest, bool gpu)
{
    APPLE_MEMORY_FLOOR_INTERFACE *i;
    reg[once ? 1 : 0].value = mode; reg[once ? 1 : 0].present = true;
    reg[2].value = rest; reg[2].present = true;
    begin(t8142_desc());
    EXPECT(writes == 0, "writes before anybody asked");
    i = say_hello();
    if (gpu) {
        EXPECT(i && i->Version == 1 && i->Size == sizeof(*i), "no interface");
        EXPECT(i->Attach(AppleMemoryFloorGpu), "GPU refused");
        EXPECT(rails() == 0x47, "GPU attached but the rails are at %#x", rails());
        EXPECT(enable[0] == 2 && enable[1] == 2 && enable[2] == 0, "more than the GPU driver did, before Arm");
    }
    run(200);
    EXPECT(!gpu || rails() == 0x47, "floor moved before Arm");
    MemoryFloorArm();
    return i;
}
static void settle(void) { run(700); low = 0x77; high = 0; wakes = 0; }

/* -- Scenarios ------------------------------------------------------------ */
/* The floor is nobody's, but the reports arrive: the power budgets need them in every mode. */
static void reports_only(const APPLE_MEMORY_FLOOR_DESC *desc)
{
    APPLE_MEMORY_FLOOR_INTERFACE *i;
    BOOLEAN takes = 9, works = 9;
    uint64_t idle;
    reg[0].present = true;
    begin(desc);
    MemoryFloorArm(); MemoryFloorRising(1); MemoryFloorDisplay(TRUE); MemoryFloorSuspend(TRUE); MemoryFloorSuspend(FALSE);
    i = say_hello();
    EXPECT(i && i->Version == 1 && i->Size == sizeof(*i), "no interface");
    EXPECT(!i->Attach(AppleMemoryFloorGpu) && !i->Attach(AppleMemoryFloorAne), "takes a floor that it does not hold");
    MemoryFloorSetGpuPowerCap(3750); MemoryFloorGpu(&takes, &works); EXPECT(!takes && !works, "GPU: %d %d", takes, works);
    EXPECT(i->GpuPowerCapMw() == 3750, "cap"); i->Report(AppleMemoryFloorGpu, true);
    MemoryFloorGpu(&takes, &works); EXPECT(takes && works, "GPU: %d %d", takes, works);
    i->Report(AppleMemoryFloorGpu, false); MemoryFloorGpu(&takes, &works); EXPECT(takes && !works, "GPU: %d %d", takes, works);
    i->Report(AppleMemoryFloorAne, true); i->Report(AppleMemoryFloorAne, true); EXPECT(aneTold == 1 && aneCalls == 1, "ANE: %d", aneTold);
    i->Report(AppleMemoryFloorAne, false); EXPECT(aneTold == 0 && aneCalls == 2, "ANE: %d", aneTold);
    run(8); idle = MemoryFloorIdleTicks(6, t); busy[1] = 0.5; run(500);
    idle = MemoryFloorIdleTicks(6, t) - idle; EXPECT(idle > 240 * TPMS && idle < 260 * TPMS, "idle %.1f of 500 ms", (double)idle / TPMS);
    EXPECT(reads == 0 && writes == 0 && !timer.set, "off, but not quiet");
}
static void off(void) { reports_only(t8142_desc()); }
static void other_soc(void) { reports_only(NULL); }
static void voters(void)         /* MF-2: what the PMP asks counts, and no floor of ours */
{
    voter[0] = 0x200; voter[1] = 0x47; enable[0] = enable[1] = 2; enable[2] = 4;    /* 4: not ours to clear */
    boot(1, false, 0, false);
    run(100);
    EXPECT(enable[0] == 0xb && enable[1] == 0xb && enable[2] == 0xf, "enables %x %x %x", enable[0], enable[1], enable[2]);
    EXPECT(rails() == 0x247 && voter[1] == 0x47, "rails %#x", rails());
}
static void desktop(void)        /* MF-4, MF-5: frames of 2 ms, then rest, then heavy work */
{
    APPLE_MEMORY_FLOOR_INTERFACE *i = boot(2, false, 0x01, true);
    for (int f = 0; f < 90; f++) { i->Report(AppleMemoryFloorGpu, true); run(2); i->Report(AppleMemoryFloorGpu, false); run(14.6); if (f == 60) { low = 0x77; high = 0; } }
    EXPECT(high == 0x01 && low == 0x01, "light frames ran at %#x..%#x", low, high);
    settle(); run(2000);
    EXPECT(low == 0x01 && high == 0x01, "rest is %#x..%#x", low, high);
    EXPECT(wakes == 0, "%u wakes at rest", wakes);
    for (int f = 0; f < 60; f++) { i->Report(AppleMemoryFloorGpu, true); run(15); i->Report(AppleMemoryFloorGpu, false); run(1.6); if (f == 15) low = 0x77; }
    EXPECT(low == 0x47, "heavy frames ran at %#x", low);
    run(60);
    EXPECT(rails() == 0x01, "still %#x after the work", rails());
}
static void longjob(void)        /* MF-11, MF-10 */
{
    APPLE_MEMORY_FLOOR_INTERFACE *i = boot(2, false, 0, true);
    settle(); i->Report(AppleMemoryFloorGpu, true);
    EXPECT(rails() >= 1, "nothing at the report");
    run(48); EXPECT(rails() == 0x47, "a long job runs at %#x", rails());
    low = 0x77; run(10000); EXPECT(low == 0x47, "fell to %#x under work", low);
    i->Attach(AppleMemoryFloorGpu); run(60); EXPECT(rails() == 0, "%#x after a restart of the GPU", rails());
}
static void cpu(void)            /* bursts and background work */
{
    boot(2, false, 0, true); settle();
    stateNow[0] = 100; busy[0] = 0.8; run(200); EXPECT(rails() == 0x13, "E cluster at full clock: %#x", rails());
    busy[0] = 0.1; run(200); EXPECT(rails() == 0, "light E work holds %#x", rails());
    stateNow[1] = 95; busy[1] = 1; MemoryFloorRising(1); EXPECT(rails() == 0x47, "P burst: %#x at once", rails());
    run(300); EXPECT(rails() == 0x47, "P load: %#x", rails());
    busy[1] = 0; run(80); EXPECT(rails() == 0, "after the load: %#x", rails());
    busy[1] = 1; run(120); EXPECT(rails() == 0x47, "a load at a fixed clock is never seen: %#x", rails());
    seesIdle = false; run(500); EXPECT(rails() == 0x47, "MF-7: %#x", rails());
}
static void old_gpu(void)        /* MF-3: a GPU driver that never attaches */
{
    reg[0].value = 2; reg[0].present = true;
    begin(t8142_desc());
    voter[1] = 0x47; run(200); MemoryFloorArm(); run(3000); busy[1] = 1; stateNow[1] = 100; MemoryFloorRising(1); run(500); busy[1] = 0; run(500);
    EXPECT(voter[1] == 0x47 && !st().Following, "moved another driver's floor to %#x", voter[1]);
}
static void foreign(void)        /* MF-3: somebody else writes the word later */
{
    APPLE_MEMORY_FLOOR_INTERFACE *i = boot(2, false, 0, true);
    settle(); voter[1] = 0x35; i->Report(AppleMemoryFloorGpu, true); run(500);
    EXPECT(voter[1] == 0x35 && st().GaveUp == 1, "overwrote it with %#x", voter[1]);
}
static void soc_sleep(void)      /* MF-1, MF-6, MF-8 */
{
    APPLE_MEMORY_FLOOR_INTERFACE *i = boot(2, false, 0x13, true);
    settle(); busy[0] = 0.3;
    MemoryFloorDisplay(TRUE); EXPECT(rails() == 0, "display off: %#x", rails());
    run(100); EXPECT(!timer.set, "a timer in standby");
    powered = false; run(1000); voter[0] = voter[1] = voter[2] = voter[3] = enable[0] = enable[1] = enable[2] = 0; powered = true;
    run(100); MemoryFloorDisplay(FALSE);
    EXPECT(enable[0] == 0xb && enable[1] == 0xb && enable[2] == 0xb && rails() == 0x13, "after the sleep: %x, %#x", enable[0], rails());
    i->Report(AppleMemoryFloorGpu, true); run(60); EXPECT(rails() == 0x47 && st().GaveUp == 0 && st().EnableLost == 1, "work after the sleep: %#x", rails());
}
static void hibernate(void)      /* MF-1, MF-8 */
{
    APPLE_MEMORY_FLOOR_INTERFACE *i = boot(2, false, 0, true);
    settle(); MemoryFloorSuspend(TRUE); EXPECT(rails() == 0x47, "the image is written at %#x", rails());
    powered = false; MemoryFloorSuspend(TRUE); i->Report(AppleMemoryFloorGpu, true); i->Report(AppleMemoryFloorGpu, false); MemoryFloorRising(1); MemoryFloorDisplay(TRUE); (void)st(); run(300);
    voter[1] = enable[0] = enable[1] = enable[2] = 0; powered = true; t += 3600 * TPS;
    MemoryFloorSuspend(FALSE); EXPECT(enable[0] == 0xb && enable[2] == 0xb, "enables %x", enable[0]);
    i->Report(AppleMemoryFloorGpu, true); run(60); EXPECT(rails() == 0x47 && st().GaveUp == 0, "%#x", rails());
    /* the same with firmware that sets the bits itself and clears only the word */
    i->Report(AppleMemoryFloorGpu, false); run(60); MemoryFloorSuspend(TRUE); voter[1] = 0; MemoryFloorSuspend(FALSE);
    i->Report(AppleMemoryFloorGpu, true); run(60); EXPECT(rails() == 0x47 && st().GaveUp == 0, "second time: %#x, gave up %u", rails(), st().GaveUp);
}
static void stuck_word(void)     /* MF-9: the bits stick, the floor does not */
{
    stuckWord = true; reg[0].value = 2; reg[0].present = true;
    begin(t8142_desc());
    EXPECT(say_hello(), "no interface"); say_hello()->Attach(AppleMemoryFloorGpu); MemoryFloorArm();
    say_hello()->Report(AppleMemoryFloorGpu, true); run(1000);
    EXPECT(st().GaveUp == 2 && writes < 20, "gave up %u, %u writes", st().GaveUp, writes);
}
static void stuck_regs(void)     /* MF-9 */
{
    reg[0].value = 2; reg[0].present = true; stuck = true;
    begin(t8142_desc());
    say_hello()->Attach(AppleMemoryFloorGpu); MemoryFloorArm(); run(1000);
    EXPECT(st().GaveUp == 2 && writes < 20, "%u writes", writes);
}
static void once(void)           /* one boot only */
{
    boot(2, true, 0, true); EXPECT(flushed && !reg[1].present, "not on the disk"); run(700); EXPECT(rails() == 0, "does not follow");
}
static void once_unsaved(void)
{
    flushFails = true; boot(2, true, 0, true); busy[1] = 0.2; run(5000);
    EXPECT(rails() == 0x47 && enable[0] == 2, "went on although a hang would repeat");
    EXPECT(!MemoryFloorArm(), "gave up on the disk"); EXPECT(rails() == 0x47 && enable[0] == 2, "went on at the second try");
    flushFails = false; EXPECT(MemoryFloorArm(), "the disk works again"); busy[1] = 0; run(700); EXPECT(rails() == 0, "does not follow after a late save");
}
static void ane(void)
{
    APPLE_MEMORY_FLOOR_INTERFACE *i = boot(2, false, 0, true);
    EXPECT(i->Attach(AppleMemoryFloorAne), "ANE refused"); settle();
    i->Report(AppleMemoryFloorAne, true); EXPECT(rails() == 0x37 && aneTold == 1, "ANE: %#x", rails());
    i->Report(AppleMemoryFloorGpu, true); EXPECT(rails() == 0x47, "with the GPU: %#x", rails());
    i->Report(AppleMemoryFloorGpu, false); i->Report(AppleMemoryFloorAne, false); run(60); EXPECT(rails() == 0, "after: %#x", rails());
}
static void t6050_pending_and_agent_rails(void)
{
    APPLE_MEMORY_FLOOR_INTERFACE *i;
    reg[0].value = 2; reg[0].present = true;
    MemoryFloorStart(t6050_desc(), &cpus, (HANDLE)1);
    i = say_hello();
    EXPECT(i != NULL && i->Attach(AppleMemoryFloorGpu), "T6050 GPU attach");
    MemoryFloorArm();
    /* T6050 AgentRails = 0x3: rails 0 and 1 enabled, rail 2/3 left untouched */
    EXPECT(enable[0] == 0xb && enable[1] == 0xb && enable[2] == 0 && enable[3] == 0,
           "T6050 enables: %x %x %x %x", enable[0], enable[1], enable[2], enable[3]);
    /* Simulate pending bit set on OwnAgent (bit 1); poll must wait until cleared. */
    pending[1] = 1u << 1;
    pendingPolls = 0;
    i->Report(AppleMemoryFloorGpu, true);
    EXPECT(pendingPolls >= 2u && pending[1] == 0u, "pending bit polled (%u)", pendingPolls);
    EXPECT(rails() == 0x12, "T6050 GPU initial floor: %#x", rails());
    run(60);
    EXPECT(rails() == 0x26, "T6050 GPU sustained top floor: %#x", rails());
    /* Deep sleep wake restores wiped enables and floor via MemoryFloorWake(). */
    enable[0] = enable[1] = voter[1] = 0;
    MemoryFloorWake();
    EXPECT(enable[0] == 0xb && enable[1] == 0xb && enable[2] == 0 && rails() == 0x26,
           "T6050 wake restore: en=%x/%x/%x rails=%#x", enable[0], enable[1], enable[2], rails());
}

int main(int argc, char **argv)
{
    static const struct { const char *name; void (*fn)(void); } all[] = {
        { "off", off }, { "other_soc", other_soc }, { "voters", voters }, { "desktop", desktop }, { "longjob", longjob }, { "cpu", cpu },
        { "old_gpu", old_gpu }, { "foreign", foreign }, { "soc_sleep", soc_sleep }, { "hibernate", hibernate },
        { "stuck_word", stuck_word }, { "stuck_regs", stuck_regs }, { "once", once }, { "once_unsaved", once_unsaved },
        { "ane", ane }, { "t6050_pending_and_agent_rails", t6050_pending_and_agent_rails } };
    (void)votersMap; (void)railsMap;
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        if (argc < 2) puts(all[i].name);
        else if (!strcmp(argv[1], all[i].name)) {
            all[i].fn();
            APPLE_CPUFREQ_MEMORY_FLOOR_STATUS s = gStatus;
            printf("ok %s: %u samples, %u writes, enables lost %u\n", argv[1], s.Samples, s.Writes, s.EnableLost);
            return 0;
        }
    }
    return argc < 2 ? 0 : 2;
}
