/* SPDX-License-Identifier: MIT */
/*
 * ApplePowerBudget.c, as built for Windows, against a model of the machine: the SMC with its keys, the
 * CPUs' energy counters, idle times, the GPU and a charger. One process per scenario. The rules PB-1 to
 * PB-9 are in ApplePowerBudgetCore.h; the policy itself has its own tests next to the driver.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "ApplePowerBudget.c"

#define FAIL(...) do { printf("FAIL line %d at %.0f ms: ", __LINE__, t); printf(__VA_ARGS__); \
                       printf("\n"); exit(1); } while (0)
#define EXPECT(c, ...) do { if (!(c)) FAIL(__VA_ARGS__); } while (0)
#define TPS 24000000ull

/* -- The machine ---------------------------------------------------------- */
static double t = 10000;                    /* ms */
static uint64_t energyTicks;                /* 25 pJ each, all of it in one window */
static double energyPj;
static bool noMap, powered = true, paused;
static unsigned maps, unmaps, counterReads, setCaps;
static double cpuLoad[2];                   /* busiest CPU: 6 E CPUs, then 4 P CPUs */
static double idleMs[10];
static ULONG cap[2];
static ULONG gpuCap;
static bool gpuTakes, gpuWorks;
static APPLE_CPUFREQ_RESOLVED_PROFILE resolvedSoc;
static const APPLE_CPUFREQ_SOC_PROFILE *soc;

enum { There, Missing, Silent };
static struct key { char name[5]; const char *type; ULONG size; int state; ULONG value; double watts; } keys[] = {
    { "PPSM", "flt ", 4, There, 0, 0 }, { "PHPC", "flt ", 4, There, 0, 0 }, { "PSTR", "flt ", 4, There, 0, 0 },
    { "CHIS", "ui32", 4, There, 0, 0 }, { "ACPW", "ui32", 4, There, 0, 0 }, { "BUIC", "ui8 ", 1, There, 80, 0 } };
static unsigned calls, asked[6], noticeCalls;
static int notice = -1;                     /* last mode told */
static NTSTATUS noticeAnswer = STATUS_SUCCESS;
static APPLE_SMC_CLIENT smcClient = { 1u };
static bool smcThere = true;
static NTSTATUS smcMidDropStatus = STATUS_SUCCESS;
static bool smcMidDropClearsOpen = false;

static struct key *key(const char *n)
{
    for (size_t i = 0; i < RTL_NUMBER_OF(keys); i++) if (!memcmp(keys[i].name, n, 4)) return &keys[i];
    FAIL("asks for an unknown key %.4s", n);
}

static double cpuWatts(void)
{
    const double e = AppleCpuFreqStateMhz(soc, 0, cap[0]) / 1000.0, p = AppleCpuFreqStateMhz(soc, 1, cap[1]) / 1000.0;
    return 6 * cpuLoad[0] * 0.03 * e * e * e + 4 * cpuLoad[1] * 0.07 * p * p * p;
}
static double gpuWatts(void) { return !gpuWorks ? 0 : gpuTakes && gpuCap ? gpuCap / 1000.0 : 20; }
static double socWatts(void) { return 0.4 + cpuWatts() + gpuWatts(); }

ULONG64 Now(void) { return (ULONG64)(t * (TPS / 1000)); }
ULONG64 TicksPerSecond(void) { return TPS; }
ULONGLONG KeQueryInterruptTime(void) { return (ULONGLONG)(t * 10000); }
PVOID MmMapIoSpaceEx(PHYSICAL_ADDRESS pa, size_t n, ULONG prot)
{
    EXPECT(n == 0x10 && prot == (PAGE_READONLY | PAGE_NOCACHE), "maps %zu bytes, %#x", n, prot);
    EXPECT(pa.QuadPart == (LONGLONG)soc->Energy->Pa[maps], "maps %#llx", (long long)pa.QuadPart);
    if (noMap && maps == 5) return NULL;
    return (PVOID)(uintptr_t)(0x1000 + 0x10 * maps++);
}
VOID MmUnmapIoSpace(PVOID va, size_t n) { (void)va; EXPECT(n == 0x10, "unmap"); unmaps++; }
ULONG READ_REGISTER_ULONG(volatile ULONG *r)
{
    const uintptr_t a = (uintptr_t)r - 0x1000;
    EXPECT(powered, "register access while the SoC is off");
    EXPECT(a < 0x10 * maps && a % 4 == 0, "reads %#lx", (unsigned long)a);
    counterReads++;
    if (a == 0) { energyTicks += 7; return (ULONG)energyTicks; }        /* it runs on between the reads */
    return a == 4 ? (ULONG)(energyTicks >> 32) : 0;
}

ULONG AppleSmcClientEpoch(const APPLE_SMC_CLIENT *c)
{
    return (c != NULL && c == &smcClient && smcThere) ? c->Epoch : 0u;
}

NTSTATUS AppleSmcClientCall(PAPPLE_SMC_CLIENT c, const APPLE_SMCGPIO_DIAG_IN *in,
                            APPLE_SMCGPIO_DIAG_OUT *out, ULONG timeout)
{
    struct key *k;
    EXPECT(timeout == APPLE_SMC_CLIENT_IOCTL_TIMEOUT_MS, "timeout %u", timeout);
    EXPECT(powered && !paused, "talks to the SMC in standby");
    EXPECT(c == &smcClient, "talks to unknown SMC client");
    if (smcMidDropStatus != STATUS_SUCCESS) {
        const NTSTATUS drop = smcMidDropStatus;
        smcMidDropStatus = STATUS_SUCCESS;
        if (smcMidDropClearsOpen) {
            smcMidDropClearsOpen = false;
            smcThere = false;
        }
        return drop;
    }
    EXPECT(smcThere, "talks to a closed SMC");
    EXPECT(in->Version == APPLE_SMCGPIO_DIAG_VERSION, "version %u", in->Version);
    calls++;
    memset(out, 0, sizeof(*out));
    if (in->Function == APPLE_SMCGPIO_DIAG_SET_POWER_MODE) {
        noticeCalls++;
        if (noticeAnswer == STATUS_SUCCESS) notice = (int)in->Size;
        return noticeAnswer;
    }
    k = key((const char *)in->Key);
    if (k->state == Silent) return STATUS_IO_TIMEOUT;
    if (k->state == Missing) return STATUS_UNSUCCESSFUL;
    if (in->Function == APPLE_SMCGPIO_DIAG_GET_KEY_INFO) {
        out->KeySize = k->size; memcpy(out->KeyTypeCode, k->type, 4); out->KeyFlags = 0xd0;
    } else {
        EXPECT(in->Function == APPLE_SMCGPIO_DIAG_READ_KEY && in->Size == k->size, "function %u size %u", in->Function, in->Size);
        asked[k - keys]++;
        out->Size = k->size; memcpy(out->Data, &k->value, k->size);
    }
    return STATUS_SUCCESS;
}

/* -- The rest of the driver ------------------------------------------------ */
static ULONG clusterOf(ULONG c) { return c < 6 ? 0 : c < 10 ? 1 : MAXULONG; }
static void setCap(ULONG c, ULONG s) { EXPECT(c < 2, "cluster %u", c); cap[c] = s; setCaps++; }
static BOOLEAN isPaused(void) { return paused; }
static const POWER_BUDGET_CPUS cpus = { 32, clusterOf, setCap, isPaused };
ULONG64 MemoryFloorIdleTicks(ULONG c, ULONG64 at) { (void)at; return c < 10 ? (ULONG64)(idleMs[c] * (TPS / 1000)) : at; }
VOID MemoryFloorGpu(PBOOLEAN takes, PBOOLEAN works) { *takes = gpuTakes; *works = gpuWorks; }
VOID MemoryFloorSetGpuPowerCap(ULONG mw) { gpuCap = mw; }

static bool lowPower;
static double due, smcDue, sum;             /* the thread's next round, the SMC's next refresh */
static unsigned rounds, sums;
static double peak;

static void refresh(struct key *k, double w) { float f = (float)w; memcpy(&k->value, &f, 4); k->watts = w; }

/* Time passes in 1 ms steps. The SMC refreshes its power keys once a second, the thread comes when it
 * asked to, or at once (due = t) as the driver's event does. */
static void run(double ms)
{
    const double end = t + ms;
    while (t < end) {
        t += 1;
        if (powered) energyPj += cpuWatts() * 1e9;          /* W * 1 ms in pJ */
        energyTicks += (uint64_t)(energyPj / 25); energyPj = fmod(energyPj, 25);
        for (int c = 0; c < 10; c++) idleMs[c] += 1 - (c == 0 ? cpuLoad[0] : c == 6 ? cpuLoad[1] : 0);
        sum += socWatts(); sums++; if (socWatts() > peak) peak = socWatts();
        if (t >= smcDue) {
            const double w = socWatts() + (fmod(smcDue / 1000, 2) < 1 ? 0.002 : 0);  /* a sensor never repeats itself */
            refresh(key("PPSM"), w); refresh(key("PHPC"), w); refresh(key("PSTR"), w + 6);
            smcDue = t + 1000;
        }
        if (t >= due) {
            ULONG wait;
            if (paused) { PowerBudgetPause(); due = 1e18; continue; }
            wait = PowerBudgetRun(&smcClient, lowPower);
            EXPECT(wait > 0, "asks to spin");
            rounds++;
            due = t + (wait > 1000 ? 1000 : wait);          /* the sensors' round, once a second */
        }
    }
}
static double mean(double ms) { sum = 0; sums = 0; peak = 0; run(ms); return sum / sums; }
static void mode(bool on) { lowPower = on; due = t; }
static APPLE_CPUFREQ_POWER_BUDGET_STATUS st(void) { APPLE_CPUFREQ_POWER_BUDGET_STATUS s; PowerBudgetStatus(&s); return s; }

static ULONG ceilingP(void) { return AppleCpuFreqStateAtLeast(soc, 1, 2508); }
static bool open(void) { return cap[0] == soc->Domains[0].MaxState && cap[1] == soc->Domains[1].MaxState && gpuCap == 0; }

static void writeLe32(uint8_t *b, size_t *o, uint32_t v)
{
    b[(*o)++] = (uint8_t)(v & 0xffu); b[(*o)++] = (uint8_t)((v >> 8) & 0xffu);
    b[(*o)++] = (uint8_t)((v >> 16) & 0xffu); b[(*o)++] = (uint8_t)((v >> 24) & 0xffu);
}
static void writeLe64(uint8_t *b, size_t *o, uint64_t v)
{
    writeLe32(b, o, (uint32_t)(v & 0xffffffffu)); writeLe32(b, o, (uint32_t)(v >> 32));
}
static void writeProp(uint8_t *b, size_t *o, const char *name, const uint8_t *val, uint32_t sz)
{
    char n[32] = { 0 };
    size_t l = strlen(name);
    if (l >= sizeof(n)) l = sizeof(n) - 1;
    memcpy(n, name, l); memcpy(b + *o, n, 32); *o += 32;
    writeLe32(b, o, sz); memcpy(b + *o, val, sz); *o += sz;
    while ((*o & 3u) != 0u) b[(*o)++] = 0;
}
static void beginNode(uint8_t *b, size_t *o, const char *name, uint32_t extraProps, uint32_t children)
{
    writeLe32(b, o, 1u + extraProps); writeLe32(b, o, children);
    writeProp(b, o, "name", (const uint8_t *)name, (uint32_t)(strlen(name) + 1));
}
static size_t buildT8142EnergyAdt(uint8_t *buf)
{
    static const uint64_t cpuBases[10] = {
        0x210050000ull, 0x210150000ull, 0x210250000ull, 0x210350000ull, 0x210450000ull, 0x210550000ull,
        0x211050000ull, 0x211150000ull, 0x211250000ull, 0x211350000ull
    };
    uint8_t ranges[24], pmgrReg[32];
    size_t o = 0, ro = 0, po = 0;
    writeLe64(ranges, &ro, 0x0ull); writeLe64(ranges, &ro, 0x200000000ull); writeLe64(ranges, &ro, 0x200000000ull);
    writeLe64(pmgrReg, &po, 0x10e40000ull); writeLe64(pmgrReg, &po, 0xc028ull);
    writeLe64(pmgrReg, &po, 0x11e40000ull); writeLe64(pmgrReg, &po, 0xc028ull);
    beginNode(buf, &o, "device-tree", 0, 2);
    beginNode(buf, &o, "cpus", 0, 10);
    for (uint32_t c = 0; c < 10; c++) {
        char cname[16];
        uint8_t impl[16];
        size_t io = 0;
        snprintf(cname, sizeof(cname), "cpu%u", c);
        writeLe64(impl, &io, cpuBases[c]); writeLe64(impl, &io, 0x9010ull);
        beginNode(buf, &o, cname, 1, 0);
        writeProp(buf, &o, "cpu-impl-reg", impl, 16);
    }
    beginNode(buf, &o, "arm-io", 1, 1);
    writeProp(buf, &o, "ranges", ranges, (uint32_t)ro);
    beginNode(buf, &o, "pmgr", 1, 0);
    writeProp(buf, &o, "reg", pmgrReg, (uint32_t)po);
    return o;
}

static void bootChip(uint32_t chipId, ULONG targetMw)
{
    uint32_t top[APPLE_CPUFREQ_CORE_MAX_DOMAINS] = { 0 };
    uint8_t adt[4096];
    const size_t adtSz = buildT8142EnergyAdt(adt);
    EXPECT(AppleCpuFreqResolveProfileFromAdt(chipId, adt, (uint32_t)adtSz, &resolvedSoc), "no profile");
    soc = &resolvedSoc.Profile;
    EXPECT(resolvedSoc.EnergyPresent && soc->Energy && soc->DomainCount == 2, "no energy");
    top[0] = cap[0] = soc->Domains[0].MaxState; cap[1] = soc->Domains[1].MaxState;
    top[1] = ceilingP();
    PowerBudgetStart(soc, top, targetMw, &cpus);
    EXPECT(calls == 0, "talks to the SMC at the start");
}
static void boot(ULONG targetMw) { bootChip(0x8142u, targetMw); }

/* -- Scenarios ------------------------------------------------------------ */
static void quiet(void)          /* normal use: no caps, and next to no work */
{
    boot(5000); run(5000); calls = 0; cpuLoad[0] = cpuLoad[1] = 1; gpuWorks = true; run(60000);
    EXPECT(open() && setCaps == 0, "caps without a reason");
    EXPECT(calls <= 6 && counterReads == 0 && noticeCalls == 0, "%u calls, %u counter reads, %u notices in a minute", calls, counterReads, noticeCalls);
}
static void cpu_load(void)       /* on, load, off */
{
    double w;
    boot(5000); run(3000); cpuLoad[0] = cpuLoad[1] = 1; run(5000);
    mode(true); run(5);
    EXPECT(notice == 1 && noticeCalls == 1, "SMC told %d, %u times", notice, noticeCalls);
    EXPECT(cap[1] <= ceilingP(), "no ceiling at once");
    run(30000); w = mean(30000);
    EXPECT(w > 4.2 && w <= 5.05 && peak < 5.6, "%.2f W, %.2f at most", w, peak);
    EXPECT(noticeCalls == 1, "%u notices", noticeCalls);
    cpuLoad[0] = cpuLoad[1] = 0.05; run(60000);
    EXPECT(cap[0] == soc->Domains[0].MaxState && cap[1] == ceilingP(), "light use stays at %u, %u", cap[0], cap[1]);
    mode(false); run(5);
    EXPECT(open() && notice == 0 && noticeCalls == 2, "off: %u %u %u, told %d", cap[0], cap[1], gpuCap, notice);
    cpuLoad[0] = cpuLoad[1] = 1; run(20000); cpuLoad[0] = cpuLoad[1] = 0.05; mode(true); run(3);
    EXPECT(st().EnergyMw == APPLE_POWER_BUDGET_NONE, "%d mW from before the mode", st().EnergyMw);
    printf("  CPU load at %.2f W, %.2f W at most\n", w, peak);
}
static void below_5w(void)       /* PB-2: a reading below 5 W is a reading, and the machine's total is none */
{
    boot(5000); mode(true); cpuLoad[0] = 0.3; run(30000);
    EXPECT(st().SmcMw > 300 && st().SmcMw < 4000, "PPSM read as %d mW", st().SmcMw);
    EXPECT(cap[0] == soc->Domains[0].MaxState && cap[1] == ceilingP(), "walked down at %d mW", st().SmcMw);
    EXPECT(asked[2] == 0 || st().AdapterActive, "asks for the machine's total");
}
static void gpu_load(void)       /* the GPU gives first */
{
    double w;
    boot(5000); gpuTakes = gpuWorks = true; mode(true); run(150);
    EXPECT(gpuCap != 0 && gpuCap <= 5000, "GPU limit %u", gpuCap);
    cpuLoad[1] = 1; run(60000); w = mean(20000);
    EXPECT(w > 4 && w <= 5.3 && gpuCap >= 1250, "%.2f W, GPU at %u mW", w, gpuCap);
    gpuWorks = false; cpuLoad[1] = 0; run(60000); EXPECT(gpuCap == 5000 && cap[1] == ceilingP(), "stays at %u", gpuCap);
    mode(false); run(5); EXPECT(open(), "GPU limit %u after the mode", gpuCap);
    printf("  GPU and CPU load at %.2f W\n", w);
}
static void old_gpu(void)        /* PB-8 */
{
    boot(5000); gpuTakes = false; gpuWorks = true; mode(true); cpuLoad[1] = 1; run(20000);
    EXPECT(gpuCap == 0 && cap[1] < ceilingP(), "GPU limit %u, P at %u", gpuCap, cap[1]);
}
static void one_reading(void)    /* PB-1: without the counters, one step per refresh */
{
    noMap = true; boot(5000); EXPECT(maps == 5 && unmaps == 5 && st().Counters == 0, "half of the CPUs");
    cpuLoad[0] = cpuLoad[1] = 1; run(2000); mode(true); run(10);
    const ULONG was = st().StepsDown; run(5000);
    EXPECT(st().StepsDown - was <= 6, "%u steps in 5 readings", st().StepsDown - was);
    run(30000); EXPECT(mean(20000) <= 5.1, "over the target");
}
static void no_key(void)         /* PB-2: neither key: only the ceiling */
{
    key("PPSM")->state = key("PHPC")->state = Missing; noMap = true;
    boot(5000); mode(true); cpuLoad[0] = cpuLoad[1] = 1; run(20000);
    EXPECT(cap[0] == soc->Domains[0].MaxState && cap[1] == ceilingP() && asked[2] == 0, "caps %u %u", cap[0], cap[1]);
}
static void second_key(void)
{
    key("PPSM")->state = Missing; boot(5000); mode(true); cpuLoad[1] = 1; run(40000);
    EXPECT(!memcmp(st().PackageKey, "PHPC", 4) && mean(10000) <= 5.1, "key %.4s", (const char *)st().PackageKey);
}
static void late_key(void)       /* no answer is not a no */
{
    for (size_t i = 0; i < RTL_NUMBER_OF(keys); i++) keys[i].state = Silent;
    boot(5000); mode(true); cpuLoad[0] = cpuLoad[1] = 1; run(10000); calls = 0; run(10000);
    EXPECT(calls >= 10 && calls <= 40, "%u calls in 10 s", calls);
    for (size_t i = 0; i < RTL_NUMBER_OF(keys); i++) keys[i].state = There;
    run(30000); EXPECT(mean(10000) <= 5.1 && st().AdapterKeys == APPLE_POWER_BUDGET_KEYS_THERE, "never found them");
}
static void late_smc(void)       /* the mode is on before the SMC driver is there, and it restarts later */
{
    smcThere = false; boot(5000); mode(true); run(5000); EXPECT(noticeCalls == 0 && cap[1] == ceilingP(), "notices %u", noticeCalls);
    smcThere = true; run(2000); EXPECT(notice == 1, "never told");
    PowerBudgetSmcRestarted(); notice = -1; run(2000); EXPECT(notice == 1 && noticeCalls == 2, "not told again");
    mode(false); run(2000); PowerBudgetSmcRestarted(); run(2000); EXPECT(notice == 0 && noticeCalls == 3, "a new SMC is automatic anyway: %u", noticeCalls);
}
static void refused(void)        /* the budget holds without the notice, and nobody insists */
{
    noticeAnswer = STATUS_NOT_SUPPORTED; boot(5000); mode(true); cpuLoad[0] = cpuLoad[1] = 1; run(60000);
    EXPECT(noticeCalls == 1 && mean(10000) <= 5.1 && st().Notices == 0 && st().NoticeStatus == STATUS_NOT_SUPPORTED, "%u notices", noticeCalls);
}
static void standby(void)        /* PB-4 */
{
    boot(5000); mode(true); cpuLoad[0] = cpuLoad[1] = 1; run(30000); EXPECT(cap[1] < ceilingP(), "no limit");
    paused = true; due = t; run(10); powered = false; cpuLoad[0] = cpuLoad[1] = 0; run(100000);
    energyTicks = 0; cap[0] = soc->Domains[0].MaxState;     /* the counters begin again */
    powered = true; PowerBudgetSmcRestarted(); paused = false; due = t; run(10);
    EXPECT(cap[0] == soc->Domains[0].MaxState && cap[1] == ceilingP() && notice == 1 && noticeCalls == 2, "after: %u %u", cap[0], cap[1]);
    EXPECT(st().EnergyMw <= 5000, "a power of %d mW out of the gap", st().EnergyMw);
    run(10000); EXPECT(cap[0] == soc->Domains[0].MaxState && cap[1] == ceilingP(), "walks down after the sleep");
}
static void race(void)           /* the display goes off in the middle of a round */
{
    boot(5000); mode(true); run(1000); t += 200;
    paused = true; EXPECT(PowerBudgetRun(&smcClient, TRUE) > 0, "spins");
}
static void device_tree(void)    /* PB-9: the target as the device tree has it */
{
    const ULONG target = ApplePowerBudgetTargetMw(5u << 24);
    EXPECT(target == 5000 && ApplePowerBudgetTargetMw((4u << 24) | (1u << 23)) == 4500, "5 W read as %u mW", target);
    EXPECT(!ApplePowerBudgetTargetMw(0) && !ApplePowerBudgetTargetMw(5000) && !ApplePowerBudgetTargetMw(255u << 24),
           "a target out of nothing, of 0.3 mW, or of 255 W");
    boot(target); mode(true); cpuLoad[0] = cpuLoad[1] = 1; run(60000);
    EXPECT(mean(20000) <= 5.1 && st().StepsDown > 0, "%.2f W at a target of 5 W", mean(1000));
}
static void no_target(void)      /* a machine without pkg-lpm-power-target */
{
    boot(0); mode(true); cpuLoad[0] = cpuLoad[1] = 1; gpuTakes = gpuWorks = true; run(10000);
    EXPECT(cap[1] == ceilingP() && gpuCap == 0 && counterReads == 0 && asked[0] == 0 && notice == 1, "caps %u, GPU %u", cap[1], gpuCap);
}
static void charger(void)        /* a weak charger and a nearly empty battery */
{
    double w;
    key("BUIC")->value = 20; key("CHIS")->value = 1; key("ACPW")->value = 20000;
    gpuTakes = gpuWorks = true; boot(5000); cpuLoad[0] = cpuLoad[1] = 1; run(120000); w = mean(20000) + 6;
    EXPECT(st().AdapterActive && w <= 18.9, "%.1f W from a 20 W charger", w);
    key("BUIC")->value = 31; run(5000); EXPECT(open() && !st().AdapterActive, "still limits at 31 %%");
    key("BUIC")->value = 20; run(60000); EXPECT(!open(), "does not limit again");
    key("CHIS")->value = 0; run(3000); EXPECT(open(), "limits without a charger");
    key("CHIS")->value = 1; run(60000); EXPECT(!open(), "does not limit again");
    key("PSTR")->state = Silent; run(6000); EXPECT(open(), "PB-7: caps without readings");
    printf("  %.1f W from a 20 W charger\n", w);
}
static void no_charger_keys(void)
{
    key("BUIC")->state = Missing; boot(5000); run(5000); calls = 0; run(60000); EXPECT(calls == 0, "%u calls", calls);
}
static void uncalibrated_soc(void) /* PjPerTick == 0: zero MMIO maps, SMC PPSM drives budget */
{
    bootChip(0x8152u, 5000);
    EXPECT(maps == 0 && st().Counters == 0, "mapped %u counters on uncalibrated SoC", maps);
    mode(true); cpuLoad[0] = cpuLoad[1] = 1; run(40000);
    EXPECT(counterReads == 0 && mean(10000) <= 5.1 && st().StepsDown > 0, "SMC fallback failed: %.2f W", mean(1000));
}
static void smc_live_update(void) /* AppleSmcGpio drops during live update and returns with a new epoch */
{
    boot(5000); run(2000);
    EXPECT(st().AdapterKeys == APPLE_POWER_BUDGET_KEYS_THERE, "initial probe");

    /* 1. Handle already closed before Acquire: STATUS_DEVICE_NOT_READY */
    smcMidDropStatus = STATUS_DEVICE_NOT_READY; smcMidDropClearsOpen = true;
    mode(true); run(100);
    EXPECT(notice == -1 && !smcThere, "mid-round NOT_READY must not latch mode notice");
    run(2000);
    smcClient.Epoch++; smcThere = true;
    run(2000);
    EXPECT(notice == 1 && noticeCalls == 1 && st().AdapterKeys == APPLE_POWER_BUDGET_KEYS_THERE,
           "notice=%d calls=%u adapter=%u after NOT_READY", notice, noticeCalls, st().AdapterKeys);

    /* 2. Mid-IOCTL transport-gone (STATUS_DELETE_PENDING + auto-drop clears open) */
    smcMidDropStatus = STATUS_DELETE_PENDING; smcMidDropClearsOpen = true;
    mode(false); run(100);
    EXPECT(notice == 1 && !smcThere, "mid-IOCTL DELETE_PENDING must not latch mode notice");
    run(2000);
    smcClient.Epoch++; smcThere = true;
    run(2000);
    EXPECT(notice == 0 && noticeCalls == 2 && st().AdapterKeys == APPLE_POWER_BUDGET_KEYS_THERE,
           "notice=%d calls=%u adapter=%u after DELETE_PENDING", notice, noticeCalls, st().AdapterKeys);

    /* 3. Mid-IOCTL 500 ms cancel timeout (STATUS_CANCELLED, handle still open until drop) */
    smcMidDropStatus = STATUS_CANCELLED; smcMidDropClearsOpen = false;
    mode(true); run(100);
    EXPECT(notice == 0, "mid-IOCTL CANCELLED must not latch mode notice");
    run(2000);
    EXPECT(notice == 1 && noticeCalls == 3,
           "notice=%d calls=%u after CANCELLED retry", notice, noticeCalls);
}
static void both(void)           /* PB-6 */
{
    key("BUIC")->value = 10; key("CHIS")->value = 1; key("ACPW")->value = 20000; gpuTakes = gpuWorks = true;
    boot(5000); cpuLoad[0] = cpuLoad[1] = 1; run(60000); mode(true); run(60000);
    EXPECT(mean(10000) <= 5.3, "the higher budget won"); mode(false); run(10);
    EXPECT(cap[1] <= soc->Domains[1].MaxState && gpuCap != 5000, "GPU at %u", gpuCap);
    run(60000); EXPECT(mean(10000) + 6 <= 18.9, "the charger's budget is gone");
}

int main(int argc, char **argv)
{
    static const struct { const char *name; void (*fn)(void); } all[] = {
        { "quiet", quiet }, { "cpu_load", cpu_load }, { "below_5w", below_5w }, { "gpu_load", gpu_load }, { "old_gpu", old_gpu },
        { "one_reading", one_reading }, { "no_key", no_key }, { "second_key", second_key }, { "late_key", late_key },
        { "late_smc", late_smc }, { "refused", refused }, { "standby", standby }, { "race", race }, { "no_target", no_target },
        { "device_tree", device_tree }, { "uncalibrated_soc", uncalibrated_soc },
        { "smc_live_update", smc_live_update },
        { "charger", charger }, { "no_charger_keys", no_charger_keys }, { "both", both } };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        if (argc < 2) puts(all[i].name);
        else if (!strcmp(argv[1], all[i].name)) {
            all[i].fn();
            printf("ok %s: %u rounds, %u steps down, %u up\n", argv[1], rounds, gStatus.StepsDown, gStatus.StepsUp);
            return 0;
        }
    }
    return argc < 2 ? 0 : 2;
}
