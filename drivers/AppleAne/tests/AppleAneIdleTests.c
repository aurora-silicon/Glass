/* SPDX-License-Identifier: MIT */
/* See run-host-tests.sh: the functions under test come from AppleAne.c. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TRUE 1
#define FALSE 0
#define _In_
#define _Out_
#define _Inout_
#define NT_SUCCESS(s) ((s) >= 0)
#define STATUS_SUCCESS 0
#define STATUS_DEVICE_NOT_READY (-1)
#define IO_NO_INCREMENT 0
#define ANE_MAX_PROGRAMS 4u
#define ANE_STAGE_READY 5u
#define ANE_STAGE_ERROR 0xffu
typedef int32_t NTSTATUS;
typedef unsigned char BOOLEAN;
typedef uint64_t ULONGLONG;
typedef int64_t LONGLONG;
typedef struct { LONGLONG QuadPart; } LARGE_INTEGER;
typedef struct { uint32_t IdleOffMs; } ANE_SOC_PROFILE;
typedef struct {
    const ANE_SOC_PROFILE *Profile;
    uint32_t Stage, LastError, FailStep, IdleOffCount;
    BOOLEAN Powered, Booted, PeerOn, PeerPlumbed, Suspended, IdleOff;
    volatile ULONGLONG IdleSince;
    struct { BOOLEAN Active, OnFirmware; } Programs[ANE_MAX_PROGRAMS];
    int PeerWake;
} ANE_DEVICE_STATE;

static const char *g_Case = "";
static ULONGLONG g_Now = 1000u; /* 100 ns units */
static int g_Stops, g_Boots;
static bool g_BootFails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s: %s\n", g_Case, #c); exit(1); } } while (0)

static const ANE_SOC_PROFILE *AneProf(const ANE_DEVICE_STATE *d) { return d->Profile; }
static ULONGLONG KeQueryInterruptTime(void) { return g_Now; }
static void KeSetEvent(int *e, int i, int w) { (void)i; (void)w; ++*e; }
static NTSTATUS AneCleanStop(ANE_DEVICE_STATE *d)
{
    CHECK(d->Powered && !d->PeerOn); /* a peer rings the doorbell of the gated block */
    ++g_Stops;
    d->Powered = d->Booted = FALSE;
    return STATUS_SUCCESS;
}
static NTSTATUS AneRestartLocked(ANE_DEVICE_STATE *d)
{
    ++g_Boots;
    d->IdleOff = FALSE;
    d->Powered = TRUE;
    if (g_BootFails) {
        d->Stage = ANE_STAGE_ERROR;
        return STATUS_DEVICE_NOT_READY;
    }
    d->Booted = TRUE;
    d->Stage = ANE_STAGE_READY;
    return STATUS_SUCCESS;
}

#include "idle.inc"

#define MS 10000ull
static const ANE_SOC_PROFILE g_Idle = { 2000u }, g_Resident = { 0u };

static ANE_DEVICE_STATE setup(const char *name, const ANE_SOC_PROFILE *p)
{
    ANE_DEVICE_STATE d;
    memset(&d, 0, sizeof(d));
    g_Case = name;
    g_Stops = g_Boots = 0;
    g_BootFails = false;
    d.Profile = p;
    d.Stage = ANE_STAGE_READY;
    d.Powered = d.Booted = d.PeerPlumbed = TRUE;
    d.Programs[1].Active = d.Programs[1].OnFirmware = TRUE;
    return d;
}

int main(void)
{
    LARGE_INTEGER t;

    ANE_DEVICE_STATE d = setup("off after the last work", &g_Idle);
    AneIdleStartLocked(&d);
    CHECK(d.PeerWake == 1);
    g_Now += 1500u * MS;
    AneIdleStartLocked(&d); /* more work: no second wake, but a later end */
    CHECK(d.PeerWake == 1);
    g_Now += 1999u * MS;
    AneIdlePowerOffLocked(&d);
    CHECK(d.Powered && AneIdleTimeout(&d, &t) && t.QuadPart == -(LONGLONG)MS);
    g_Now += MS;
    AneIdlePowerOffLocked(&d);
    CHECK(!d.Powered && d.IdleOff && g_Stops == 1 && d.IdleOffCount == 1u);
    CHECK(d.Stage == ANE_STAGE_READY && d.Programs[1].Active && !d.Programs[1].OnFirmware);
    CHECK(!AneIdleTimeout(&d, &t)); /* no timer while it is off */
    AneIdleStartLocked(&d);
    CHECK(!AneIdleTimeout(&d, &t));

    g_Case = "the next request boots it once";
    CHECK(AneWakeLocked(&d) == STATUS_SUCCESS && AneWakeLocked(&d) == STATUS_SUCCESS);
    CHECK(g_Boots == 1 && d.Powered && !d.IdleOff);

    g_Case = "not while the camera is attached";
    AneIdleStartLocked(&d);
    d.PeerOn = TRUE;
    g_Now += 60000u * MS;
    AneIdlePowerOffLocked(&d);
    CHECK(d.Powered && !AneIdleTimeout(&d, &t));
    d.PeerOn = FALSE;
    AneIdleStartLocked(&d); /* its detach */
    g_Now += 2000u * MS;
    AneIdlePowerOffLocked(&d);
    CHECK(!d.Powered && d.IdleOff);

    g_Case = "suspended: nothing starts it";
    g_Boots = 0;
    d.Suspended = TRUE;
    CHECK(AneWakeLocked(&d) == STATUS_DEVICE_NOT_READY && g_Boots == 0 && d.IdleOff);

    d = setup("an engine that failed goes off, and stays failed", &g_Idle);
    d.Stage = ANE_STAGE_ERROR;
    AneIdleStartLocked(&d);
    g_Now += 2000u * MS;
    AneIdlePowerOffLocked(&d);
    CHECK(!d.Powered && !d.IdleOff && d.Stage == ANE_STAGE_ERROR);

    d = setup("a wake that failed", &g_Idle);
    AneIdleStartLocked(&d);
    g_Now += 2000u * MS;
    AneIdlePowerOffLocked(&d);
    g_BootFails = true;
    CHECK(AneWakeLocked(&d) < 0 && d.Stage == ANE_STAGE_ERROR && d.Powered);
    AneIdleStartLocked(&d);
    g_Now += 2000u * MS;
    AneIdlePowerOffLocked(&d);
    CHECK(!d.Powered);

    d = setup("no idle time: stays on", &g_Resident);
    AneIdleStartLocked(&d);
    CHECK(d.PeerWake == 0 && !AneIdleTimeout(&d, &t));

    printf("apple-ane: idle power-off passed\n");
    return 0;
}
