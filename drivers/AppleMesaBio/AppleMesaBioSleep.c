/* SPDX-License-Identifier: MIT */
/*
 * AppleMesaBioSleep.c - the driver's half of Touch ID's SoC sleep: the gate, the
 * display state, the timers and what each WBDI request needs. The decisions are
 * in AppleMesaBioSleepCore.c, whose failure modes (B1..) are cited here; the
 * sensor and the mailbox are in AppleMesaBioJ804.c.
 *
 * On where Aura sleeps the SoC, unless the driver key's SocSleep says otherwise
 * (gate failure mode 30). The PEP, AppleSmcGpio,
 * AppleAopAudio, AppleMtpHid and this driver are built for one version of the
 * gate and go out together.
 */

#include "AppleMesaBio.h"

#if defined(MESA_BIO_ENABLE_J804) && MESA_BIO_ENABLE_J804

#define APPLE_MESA_BIO_SLEEP_STEP_MS 500U

/* GUID_CONSOLE_DISPLAY_STATE; 0: off. */
static const GUID kAppleMesaBioConsoleDisplayState = {
    0x6fe69556U, 0x704aU, 0x47a0U,
    { 0x8fU, 0x24U, 0xc2U, 0x8dU, 0x93U, 0x6fU, 0xdaU, 0x47U }
};

static int
AppleMesaBioSleepOpPark(void *Context)
{
    return MesaBioPark(&((PAPPLE_MESA_BIO_CONTEXT)Context)->J804);
}

static int
AppleMesaBioSleepOpDrain(void *Context)
{
    return MesaBioDrain(&((PAPPLE_MESA_BIO_CONTEXT)Context)->J804);
}

static int
AppleMesaBioSleepOpMailWaiting(void *Context)
{
    return MesaBioMailWaiting(&((PAPPLE_MESA_BIO_CONTEXT)Context)->J804);
}

static void
AppleMesaBioSleepOpVote(void *Context, int Down)
{
    PAPPLE_MESA_BIO_CONTEXT ctx = (PAPPLE_MESA_BIO_CONTEXT)Context;

    /* Whether the SoC slept makes no difference: the sensor always starts cold (B8). */
    if (Down)
        AppleSocSleepMemberStopped(&ctx->SleepMember);
    else
        (void)AppleSocSleepMemberStarting(&ctx->SleepMember);
}

static void
AppleMesaBioSleepOpUnpark(void *Context)
{
    MesaBioUnpark(&((PAPPLE_MESA_BIO_CONTEXT)Context)->J804);
}

static const APPLE_MESA_SLEEP_OPS kAppleMesaBioSleepOps = {
    AppleMesaBioSleepOpPark,
    AppleMesaBioSleepOpDrain,
    AppleMesaBioSleepOpMailWaiting,
    AppleMesaBioSleepOpVote,
    AppleMesaBioSleepOpUnpark,
};

static int64_t
AppleMesaBioSleepNow(VOID)
{
    ULONG64 qpc;

    return (int64_t)KeQueryInterruptTimePrecise(&qpc);
}

VOID
AppleMesaBioSleepKick(PAPPLE_MESA_BIO_CONTEXT ctx)
{
    if (ctx->SleepEnabled)
        WdfWorkItemEnqueue(ctx->SleepWork);
}

/* Device key value AppleMesaBioSleepV1: how the sleeps so far went. Counters only. */
static VOID
AppleMesaBioSleepPublish(PAPPLE_MESA_BIO_CONTEXT ctx)
{
    DECLARE_CONST_UNICODE_STRING(valueName, L"AppleMesaBioSleepV1");
    const APPLE_MESA_SLEEP *sleep = &ctx->Sleep;
    ULONG  v[11];
    WDFKEY key = NULL;

    v[0]  = 1U; /* layout version */
    v[1]  = ctx->SleepMember.Gate != NULL ? 1U : 0U;
    v[2]  = (ULONG)InterlockedCompareExchange64(&ctx->SleepEpoch, 0, 0);
    v[3]  = sleep->Parks;
    v[4]  = sleep->ParksRefused;
    v[5]  = sleep->Votes;
    v[6]  = sleep->Mails;
    v[7]  = sleep->Slept;
    v[8]  = sleep->Unparks;
    v[9]  = sleep->UnparksForUse;
    v[10] = ctx->J804.SensorBackFailures;
    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(ctx->Device, PLUGPLAY_REGKEY_DEVICE, KEY_WRITE,
                                             WDF_NO_OBJECT_ATTRIBUTES, &key)))
        return;
    (void)WdfRegistryAssignValue(key, &valueName, REG_BINARY, (ULONG)sizeof(v), v);
    WdfRegistryClose(key);
}

/* One step and the timer it asks for. With Lock. */
static VOID
AppleMesaBioSleepRun(PAPPLE_MESA_BIO_CONTEXT ctx)
{
    APPLE_SOC_SLEEP_GATE   *gate = ctx->SleepMember.Gate;
    APPLE_MESA_SLEEP_INPUTS in;

    RtlZeroMemory(&in, sizeof(in));
    in.Now       = AppleMesaBioSleepNow();
    in.Epoch     = InterlockedCompareExchange64(&ctx->SleepEpoch, 0, 0);
    in.Stopping  = InterlockedCompareExchange(&ctx->SleepStopping, 0, 0) != 0;
    in.DisplayOn = InterlockedCompareExchange(&ctx->SleepDisplayOn, 0, 0) != 0;
    if (gate != NULL) {
        in.Enabled     = 1;
        in.Generation  = gate->Generation(gate);
        in.EpochActive = gate->EpochActive != 0U;
    }
    /* B4: a capture of an enrolment is armed only while its session is open.
     * Keep awake while async post-S4 cold re-attach is in flight or SEP is not
     * yet attached, so we never vote DOWN before the guest sends 0xFE SHMEM. */
    in.Busy = ctx->Enroll.state != MESA_BIO_ENROLL_IDLE || ctx->J804.EnrolSessionOpen ||
              ctx->J804.KsPersistenceOwed ||
              InterlockedCompareExchange(&ctx->ReattachPending, 0, 0) != 0 ||
              !ctx->J804.SepAttached;

    switch (AppleMesaSleepStep(&ctx->Sleep, &in, &kAppleMesaBioSleepOps, ctx)) {
    case AppleMesaSleepNextSlow:
        (void)WdfTimerStart(ctx->SleepTimer, WDF_REL_TIMEOUT_IN_MS(APPLE_MESA_BIO_SLEEP_STEP_MS));
        break;
    case AppleMesaSleepNextLazy:
        (void)WdfTimerStart(ctx->SleepLazyTimer,
                            WDF_REL_TIMEOUT_IN_MS(APPLE_MESA_BIO_SLEEP_STEP_MS));
        break;
    default:
        break;
    }

    /* Only while awake: a write to the disk in the dark would hold up the sleep. */
    if (in.DisplayOn && ctx->Sleep.State == AppleMesaSleepAwake &&
        ctx->SleepPublished != ctx->Sleep.Unparks) {
        ctx->SleepPublished = ctx->Sleep.Unparks;
        AppleMesaBioSleepPublish(ctx);
    }
}

VOID
AppleMesaBioEvtSleepWork(WDFWORKITEM WorkItem)
{
    PAPPLE_MESA_BIO_CONTEXT ctx =
        AppleMesaBioGetContext((WDFDEVICE)WdfWorkItemGetParentObject(WorkItem));

    WdfWaitLockAcquire(ctx->Lock, NULL);
    AppleMesaBioSleepRun(ctx);
    WdfWaitLockRelease(ctx->Lock);
}

VOID
AppleMesaBioEvtSleepTimer(WDFTIMER Timer)
{
    AppleMesaBioSleepKick(AppleMesaBioGetContext((WDFDEVICE)WdfTimerGetParentObject(Timer)));
}

/*
 * B3. The vendor requests reach the enclave or its keystore. Windows' match
 * captures and wake requests are put aside by the backend while parked; an
 * enrolment's captures come only after a vendor request opened the session,
 * and Busy keeps the sensor up from there on. The rest asks the SEP nothing.
 */
VOID
AppleMesaBioSleepUse(PAPPLE_MESA_BIO_CONTEXT ctx, ULONG IoControlCode)
{
    int needs = IoControlCode == IOCTL_MESA_BIO_VENDOR ||
                IoControlCode == IOCTL_MESA_BIO_VENDOR_PRIVILEGED ||
                IoControlCode == IOCTL_BIOMETRIC_RESET;

    if (!ctx->SleepEnabled)
        return;
    if (AppleMesaSleepUse(&ctx->Sleep, AppleMesaBioSleepNow(), needs, &kAppleMesaBioSleepOps, ctx))
        AppleMesaBioSleepKick(ctx);
}

/* The PEP's ANNOUNCE (gate ready) and QUERY (an epoch starts). PASSIVE_LEVEL. */
static VOID
AppleMesaBioSleepGateCallback(PVOID CallbackContext, PVOID Argument1, PVOID Argument2)
{
    PAPPLE_MESA_BIO_CONTEXT ctx = (PAPPLE_MESA_BIO_CONTEXT)CallbackContext;

    if (Argument1 != APPLE_SOC_SLEEP_GATE_ANNOUNCE && Argument1 != APPLE_SOC_SLEEP_GATE_QUERY)
        return;
    if (Argument1 == APPLE_SOC_SLEEP_GATE_QUERY)
        (void)InterlockedIncrement64(&ctx->SleepEpoch);
    AppleSocSleepMemberQuery(&ctx->SleepMember, (APPLE_SOC_SLEEP_GATE *)Argument2);
    AppleMesaBioSleepKick(ctx);
}

static NTSTATUS
AppleMesaBioSleepDisplayCallback(LPCGUID SettingGuid, PVOID Value, ULONG ValueLength,
                                 PVOID CallbackContext)
{
    PAPPLE_MESA_BIO_CONTEXT ctx = (PAPPLE_MESA_BIO_CONTEXT)CallbackContext;

    if (SettingGuid == NULL || Value == NULL || ValueLength < sizeof(ULONG) ||
        !IsEqualGUID(SettingGuid, &kAppleMesaBioConsoleDisplayState))
        return STATUS_SUCCESS;
    (void)InterlockedExchange(&ctx->SleepDisplayOn, *(const ULONG *)Value != 0U ? 1 : 0);
    AppleMesaBioSleepKick(ctx);
    return STATUS_SUCCESS;
}

/* Driver key value SocSleep (DWORD; 0: off; absent: as Aura says, gate failure mode 30). */
static BOOLEAN
AppleMesaBioReadSocSleep(WDFDEVICE Device)
{
    DECLARE_CONST_UNICODE_STRING(valueName, L"SocSleep");
    WDFKEY  key     = NULL;
    ULONG   value   = 0U;
    BOOLEAN present = FALSE;

    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DRIVER, KEY_READ,
                                            WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        present = NT_SUCCESS(WdfRegistryQueryULong(key, &valueName, &value)) ? TRUE : FALSE;
        WdfRegistryClose(key);
    }
    return AppleSocSleepShouldEnable(present, value, AppleSocSleepQueryAuraCaps()) ? TRUE : FALSE;
}

/* Kept for the device's life once made; a second start finds them. */
static NTSTATUS
AppleMesaBioSleepCreateObjects(PAPPLE_MESA_BIO_CONTEXT ctx)
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_WORKITEM_CONFIG   workConfig;
    WDF_TIMER_CONFIG      timerConfig;
    NTSTATUS              status = STATUS_SUCCESS;

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = ctx->Device;
    if (ctx->SleepWork == NULL) {
        WDF_WORKITEM_CONFIG_INIT(&workConfig, AppleMesaBioEvtSleepWork);
        workConfig.AutomaticSerialization = FALSE;
        status = WdfWorkItemCreate(&workConfig, &attributes, &ctx->SleepWork);
    }
    if (NT_SUCCESS(status) && ctx->SleepTimer == NULL) {
        WDF_TIMER_CONFIG_INIT(&timerConfig, AppleMesaBioEvtSleepTimer);
        timerConfig.AutomaticSerialization = FALSE;
        status = WdfTimerCreate(&timerConfig, &attributes, &ctx->SleepTimer);
    }
    if (NT_SUCCESS(status) && ctx->SleepLazyTimer == NULL) {
        WDF_TIMER_CONFIG_INIT(&timerConfig, AppleMesaBioEvtSleepTimer);
        timerConfig.AutomaticSerialization = FALSE;
        timerConfig.TolerableDelay         = TolerableDelayUnlimited; /* B11 */
        status = WdfTimerCreate(&timerConfig, &attributes, &ctx->SleepLazyTimer);
    }
    return status;
}

/* Whatever fails here leaves the role without a vote and Touch ID as it was. */
VOID
AppleMesaBioSleepOpen(PAPPLE_MESA_BIO_CONTEXT ctx)
{
    APPLE_SOC_SLEEP_GATE *gate = NULL;
    OBJECT_ATTRIBUTES     attributes;
    UNICODE_STRING        name;

    if (ctx->Backend != &ctx->J804.base || !AppleMesaBioReadSocSleep(ctx->Device) ||
        !NT_SUCCESS(AppleMesaBioSleepCreateObjects(ctx)))
        return;
    AppleSocSleepMemberInit(&ctx->SleepMember, APPLE_SOC_ROLE_SEP);
    RtlZeroMemory(&ctx->Sleep, sizeof(ctx->Sleep));
    ctx->SleepPublished = 0U;
    (void)InterlockedExchange(&ctx->SleepStopping, 1); /* until D0 entry */
    (void)InterlockedExchange(&ctx->SleepDisplayOn, 1);

    RtlInitUnicodeString(&name, APPLE_SOC_SLEEP_GATE_CALLBACK_NAME);
    InitializeObjectAttributes(&attributes, &name,
                               OBJ_CASE_INSENSITIVE | OBJ_PERMANENT | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(ExCreateCallback(&ctx->SleepGateObject, &attributes, TRUE, TRUE))) {
        ctx->SleepGateObject = NULL;
        return;
    }
    ctx->SleepEnabled = TRUE;
    ctx->SleepGateRegistration =
        ExRegisterCallback(ctx->SleepGateObject, AppleMesaBioSleepGateCallback, ctx);
    if (ctx->SleepGateRegistration == NULL) {
        ctx->SleepEnabled = FALSE;
        ObDereferenceObject(ctx->SleepGateObject);
        ctx->SleepGateObject = NULL;
        return;
    }
    /* Delivers the current state at once. Until then, or without it, the display
     * counts as on and the sensor is never parked. */
    if (!NT_SUCCESS(PoRegisterPowerSettingCallback(
            WdfDeviceWdmGetDeviceObject(ctx->Device), &kAppleMesaBioConsoleDisplayState,
            AppleMesaBioSleepDisplayCallback, ctx, &ctx->SleepDisplayRegistration)))
        ctx->SleepDisplayRegistration = NULL;

    ExNotifyCallback(ctx->SleepGateObject, APPLE_SOC_SLEEP_GATE_HELLO, &gate);
    if (gate != NULL)
        AppleSocSleepMemberQuery(&ctx->SleepMember, gate);
    AppleMesaBioSleepPublish(ctx);
}

VOID
AppleMesaBioSleepStart(PAPPLE_MESA_BIO_CONTEXT ctx)
{
    if (!ctx->SleepEnabled)
        return;
    (void)InterlockedExchange(&ctx->SleepStopping, 0);
    AppleMesaBioSleepKick(ctx); /* B12: the sensor may still be parked */
}

/* Not with Lock: the flushed step takes it. Nothing arms a timer again, as every later step sees
 * SleepStopping; the flushed one may have, so twice. */
static VOID
AppleMesaBioSleepDrainSteps(PAPPLE_MESA_BIO_CONTEXT ctx)
{
    ULONG round;

    for (round = 0U; round < 2U; round++) {
        (void)WdfTimerStop(ctx->SleepTimer, TRUE);
        (void)WdfTimerStop(ctx->SleepLazyTimer, TRUE);
        WdfWorkItemFlush(ctx->SleepWork);
    }
}

VOID
AppleMesaBioSleepStop(PAPPLE_MESA_BIO_CONTEXT ctx)
{
    if (!ctx->SleepEnabled)
        return;
    (void)InterlockedExchange(&ctx->SleepStopping, 1);
    WdfWaitLockAcquire(ctx->Lock, NULL);
    AppleMesaSleepLeave(&ctx->Sleep, &kAppleMesaBioSleepOps, ctx);
    WdfWaitLockRelease(ctx->Lock);
    AppleMesaBioSleepDrainSteps(ctx);
}

VOID
AppleMesaBioSleepClose(PAPPLE_MESA_BIO_CONTEXT ctx)
{
    if (!ctx->SleepEnabled)
        return;
    (void)InterlockedExchange(&ctx->SleepStopping, 1);
    if (ctx->SleepDisplayRegistration != NULL) {
        (void)PoUnregisterPowerSettingCallback(ctx->SleepDisplayRegistration);
        ctx->SleepDisplayRegistration = NULL;
    }
    ExUnregisterCallback(ctx->SleepGateRegistration);
    ctx->SleepGateRegistration = NULL;
    ObDereferenceObject(ctx->SleepGateObject);
    ctx->SleepGateObject = NULL;
    AppleMesaBioSleepDrainSteps(ctx);
    ctx->SleepEnabled = FALSE;
    AppleSocSleepMemberLeave(&ctx->SleepMember);
}

#endif /* MESA_BIO_ENABLE_J804 */
