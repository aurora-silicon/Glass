/* SPDX-License-Identifier: MIT */
/*
 * AppleLowPowerSwitch.c, as built for Windows, against a model of what Windows reports: three power
 * settings and the effective power mode. One process per scenario. The rules LS-1 to LS-7 are in
 * AppleLowPowerSwitch.h.
 */
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include "AppleLowPowerSwitch.c"

#define FAIL(...) do { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); exit(1); } while (0)
#define EXPECT(c, ...) do { if (!(c)) FAIL(__VA_ARGS__); } while (0)

/* -- Windows ---------------------------------------------------------------- */
static const GUID powerSaver = { 0xa1841308, 0x3541, 0x4fab, { 0xbc, 0x81, 0xf7, 0x15, 0x56, 0xf2, 0x0b, 0x4a } };
static const GUID balanced = { 0x381b4222, 0xf694, 0x41f0, { 0x96, 0x85, 0xff, 0x5b, 0xb2, 0x60, 0xdf, 0x2e } };
static struct { uint32_t name; PPOWER_SETTING_CALLBACK call; PVOID context; } settings[3];
static unsigned settingCount;
static PPO_EFFECTIVE_POWER_MODE_CALLBACK modeCall;
static bool old;                            /* Windows before 11 24H2 */
static bool booted;
static ULONG saver;                         /* 0 off, 1 standard, 2 high savings */
static GUID plan;
static PO_EFFECTIVE_POWER_MODE power = PoEffectivePowerModeBalanced;    /* what the person picked */
static PDEVICE_OBJECT const device = (PDEVICE_OBJECT)&settings;

static PO_EFFECTIVE_POWER_MODE effective(void)
{
    return saver == 2 ? PoEffectivePowerModeBatterySaver : saver ? PoEffectivePowerModeBetterBattery : power;
}
static void tellSetting(uint32_t name)
{
    for (unsigned i = 0; i < settingCount; i++) if (settings[i].name == name) {
        ULONG v = name == 0xe00958c0 ? saver != 0 : saver;
        if (name == 0x245d8541) settings[i].call(NULL, &plan, sizeof(plan), settings[i].context);
        else settings[i].call(NULL, &v, sizeof(v), settings[i].context);
    }
}
static void tellMode(void) { if (modeCall) modeCall(effective(), NULL); }

NTSTATUS PoRegisterPowerSettingCallback(PDEVICE_OBJECT d, LPCGUID s, PPOWER_SETTING_CALLBACK c, PVOID x, PVOID *h)
{
    EXPECT(d == device && settingCount < 3, "a setting too many");
    settings[settingCount].name = s->Data1; settings[settingCount].call = c; settings[settingCount].context = x;
    *h = &settings[settingCount++];
    if (s->Data1 == 0x550e8400 && old) return STATUS_SUCCESS;           /* it does not know this one: no report */
    tellSetting(s->Data1);
    return STATUS_SUCCESS;
}
static NTSTATUS registerMode(ULONG v, PPO_EFFECTIVE_POWER_MODE_CALLBACK c, PVOID x, PO_EPM_HANDLE *h, PDEVICE_OBJECT d)
{
    EXPECT(booted, "asks for the power mode before the boot drivers have started");
    EXPECT(v == PO_EFFECTIVE_POWER_MODE_V1 && !x && d == device && !modeCall, "asks for version %u", v);
    *h = (PO_EPM_HANDLE)&modeCall; modeCall = c; tellMode();
    return STATUS_SUCCESS;
}
PVOID MmGetSystemRoutineAddress(UNICODE_STRING *n)
{
    EXPECT(!wcscmp(n->Buffer, L"PoRegisterForEffectivePowerModeNotifications"), "looks up %ls", n->Buffer);
    return old ? NULL : (PVOID)registerMode;
}
VOID KeInitializeEvent(KEVENT *e, EVENT_TYPE t, BOOLEAN s)
{
    EXPECT(t == SynchronizationEvent, "event type");
    pthread_mutex_init(&e->Lock, NULL); pthread_cond_init(&e->Set, NULL); e->Signaled = s;
}
LONG KeSetEvent(KEVENT *e, LONG i, BOOLEAN w)
{
    (void)i; (void)w;
    pthread_mutex_lock(&e->Lock); e->Signaled = true; pthread_cond_signal(&e->Set); pthread_mutex_unlock(&e->Lock);
    return 0;
}
NTSTATUS KeWaitForSingleObject(KEVENT *e, int r, int m, BOOLEAN a, PVOID t)
{
    (void)r; (void)m; EXPECT(!a && !t, "gives up waiting");
    pthread_mutex_lock(&e->Lock);
    while (!e->Signaled) pthread_cond_wait(&e->Set, &e->Lock);
    e->Signaled = false; pthread_mutex_unlock(&e->Lock);
    return STATUS_SUCCESS;
}

/* -- The rest of the driver -------------------------------------------------- */
static int mode;                            /* what the CPU driver was told last */
static unsigned changes;
static volatile int inside;
static VOID changed(BOOLEAN on)
{
    EXPECT(__sync_add_and_fetch(&inside, 1) == 1, "two changes at the same moment");
    EXPECT(on != mode, "told the same again: %d", on);
    sched_yield(); mode = on; changes++;
    __sync_sub_and_fetch(&inside, 1);
}
static ULONG switches(void) { ULONG s, m; LowPowerSwitchStatus(&s, &m); return s; }
static ULONG reported(void) { ULONG s, m; LowPowerSwitchStatus(&s, &m); return m; }
static void start(void) { plan = balanced; LowPowerSwitchStart(device, changed); }
static void boot(void) { booted = true; LowPowerSwitchBooted(device); }

/* -- Scenarios ---------------------------------------------------------------- */
static void energySaver(void)
{
    start(); boot(); EXPECT(!mode && !changes, "on without a reason");
    for (ULONG level = 1; level <= 2; level++) {
        saver = level; tellSetting(0xe00958c0); tellSetting(0x550e8400); tellMode();
        EXPECT(mode && switches() == 11, "level %u: mode %d switches %u", level, mode, switches());
        saver = 0; tellSetting(0xe00958c0); tellSetting(0x550e8400); tellMode();
        EXPECT(!mode && !switches(), "stays on after level %u", level);
    }
    EXPECT(changes == 4, "%u changes", changes);
}
/* The button's only report is the power mode. */
static void energySaverModeOnly(void)
{
    start(); boot(); saver = 1; tellMode(); EXPECT(mode && switches() == 8, "not heard");
    saver = 0; tellMode(); EXPECT(!mode, "stays on");
}
static void bestEfficiency(void)
{
    start(); boot(); power = PoEffectivePowerModeBetterBattery; tellMode();
    EXPECT(mode && switches() == 8 && reported() == 1, "mode %d switches %u", mode, switches());
    power = PoEffectivePowerModeMaxPerformance; tellMode(); EXPECT(!mode && reported() == 4, "stays on");
}
static void everyOtherMode(void)
{
    start(); boot();
    for (int m = PoEffectivePowerModeBalanced; m < 20; m++) {
        modeCall((PO_EFFECTIVE_POWER_MODE)m, NULL); EXPECT(!mode, "mode %d turns it on", m);
    }
    modeCall((PO_EFFECTIVE_POWER_MODE)-1, NULL); EXPECT(!mode, "mode -1 turns it on");
}
static void powerPlan(void)
{
    start(); boot(); plan = powerSaver; tellSetting(0x245d8541); EXPECT(mode && switches() == 4, "not heard");
    plan = balanced; tellSetting(0x245d8541); EXPECT(!mode, "stays on");
}
static void onAtStart(void)
{
    power = PoEffectivePowerModeBetterBattery; start(); EXPECT(!mode, "known too early");
    boot(); EXPECT(mode && changes == 1, "the choice from before the start is not taken over");
}
static void oneAfterTheOther(void)
{
    start(); boot(); power = PoEffectivePowerModeBetterBattery; tellMode();
    saver = 1; tellSetting(0x550e8400); tellMode();
    saver = 0; tellSetting(0x550e8400); EXPECT(mode, "ends with the first switch"); tellMode(); EXPECT(mode, "ends with the first switch");
    power = PoEffectivePowerModeBalanced; tellMode(); EXPECT(!mode && changes == 2, "%u changes", changes);
}
static void repeats(void)
{
    start(); boot(); saver = 2;
    for (int i = 0; i < 5; i++) { tellSetting(0xe00958c0); tellSetting(0x550e8400); tellMode(); }
    EXPECT(mode && changes == 1, "%u changes", changes);
}
static void oldWindows(void)
{
    old = true; start(); boot(); EXPECT(!modeCall && !mode, "asked");
    saver = 1; tellSetting(0xe00958c0); EXPECT(mode && switches() == 1, "battery saver not heard");
    EXPECT(reported() == APPLE_LOW_POWER_MODE_UNKNOWN, "claims mode %u", reported());
    saver = 0; tellSetting(0xe00958c0); EXPECT(!mode, "stays on");
}
static void shortValues(void)
{
    start(); boot();
    for (unsigned i = 0; i < 3; i++) {
        UCHAR one[2] = { 1, 1 };
        settings[i].call(NULL, NULL, 0, settings[i].context); settings[i].call(NULL, one, sizeof(one), settings[i].context);
    }
    EXPECT(!mode, "a value without a value turns it on");
}
/* The button pressed 20000 times, each report on its own thread. */
static pthread_barrier_t gate;
static void *setting0(void *x) { for (int i = 0; i < 20000; i++) { pthread_barrier_wait(&gate); tellSetting(0xe00958c0); pthread_barrier_wait(&gate); } return x; }
static void *setting1(void *x) { for (int i = 0; i < 20000; i++) { pthread_barrier_wait(&gate); tellSetting(0x550e8400); pthread_barrier_wait(&gate); } return x; }
static void *mode3(void *x) { for (int i = 0; i < 20000; i++) { pthread_barrier_wait(&gate); tellMode(); pthread_barrier_wait(&gate); } return x; }
static void atTheSameMoment(void)
{
    pthread_t t[3];
    start(); boot(); pthread_barrier_init(&gate, NULL, 4);
    pthread_create(&t[0], NULL, setting0, NULL); pthread_create(&t[1], NULL, setting1, NULL); pthread_create(&t[2], NULL, mode3, NULL);
    for (int i = 0; i < 20000; i++) {
        saver = !saver; pthread_barrier_wait(&gate); pthread_barrier_wait(&gate);
        EXPECT(mode == (int)saver, "press %d: the button is %s, the mode is %s", i, saver ? "on" : "off", mode ? "on" : "off");
    }
    for (int i = 0; i < 3; i++) pthread_join(t[i], NULL);
    EXPECT(changes == 20000, "%u changes", changes);
}

static const struct { const char *name; void (*run)(void); } scenarios[] = {
    { "energy-saver", energySaver }, { "energy-saver-power-mode-only", energySaverModeOnly },
    { "best-power-efficiency", bestEfficiency }, { "every-other-mode", everyOtherMode }, { "power-plan", powerPlan },
    { "on-at-start", onAtStart }, { "one-after-the-other", oneAfterTheOther }, { "repeats", repeats },
    { "windows-before-24h2", oldWindows }, { "short-values", shortValues }, { "at-the-same-moment", atTheSameMoment } };

int main(int argc, char **argv)
{
    for (size_t i = 0; i < RTL_NUMBER_OF(scenarios); i++) {
        if (argc < 2) printf("%s\n", scenarios[i].name);
        else if (!strcmp(argv[1], scenarios[i].name)) { scenarios[i].run(); printf("PASS %s, %u changes\n", argv[1], changes); return 0; }
    }
    return argc < 2 ? 0 : 2;
}
