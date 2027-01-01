/* SPDX-License-Identifier: MIT */
/* Low Power Mode's switches in Windows. The rules LS-1 to LS-7 are in AppleLowPowerSwitch.h. */
#include "AppleLowPowerSwitch.h"
#include "AppleCpuFreqPepIoctl.h"

/* wdm.h's names, defined here (no INITGUID unit). */
static const GUID kPowerSavingStatus = {        /* GUID_POWER_SAVING_STATUS, before Windows 11 24H2 */
    0xe00958c0u, 0xc213u, 0x4aceu, { 0xacu, 0x77u, 0xfeu, 0xccu, 0xedu, 0x2eu, 0xeeu, 0xa5u }
};
static const GUID kEnergySaverStatus = {        /* GUID_ENERGY_SAVER_STATUS */
    0x550e8400u, 0xe29bu, 0x41d4u, { 0xa7u, 0x16u, 0x44u, 0x66u, 0x55u, 0x44u, 0x00u, 0x00u }
};
static const GUID kPowerSchemePersonality = {   /* GUID_POWERSCHEME_PERSONALITY */
    0x245d8541u, 0x3943u, 0x4422u, { 0xb0u, 0x25u, 0x13u, 0xa7u, 0x84u, 0xf6u, 0x79u, 0xb7u }
};
static const GUID kMaxPowerSavings = {          /* GUID_MAX_POWER_SAVINGS */
    0xa1841308u, 0x3541u, 0x4fabu, { 0xbcu, 0x81u, 0xf7u, 0x15u, 0x56u, 0xf2u, 0x0bu, 0x4au }
};

typedef NTSTATUS (*REGISTER_EFFECTIVE_POWER_MODE)(ULONG Version, PPO_EFFECTIVE_POWER_MODE_CALLBACK Callback,
                                                  PVOID Context, PO_EPM_HANDLE *Handle, PDEVICE_OBJECT Device);

static KEVENT gLock;                            /* PASSIVE_LEVEL (LS-3) */
static VOID (*gChanged)(BOOLEAN On) = NULL;
static volatile LONG gSwitches = 0;
static volatile LONG gPowerMode = (LONG)APPLE_LOW_POWER_MODE_UNKNOWN;
static PVOID gSettingHandle[3] = { NULL, NULL, NULL };
static PO_EPM_HANDLE gModeHandle = NULL;

static VOID
Switch(LONG Which, BOOLEAN On)
{
    LONG before;
    LONG after;

    (VOID)KeWaitForSingleObject(&gLock, Executive, KernelMode, FALSE, NULL);
    before = gSwitches;
    after = On ? (before | Which) : (before & ~Which);
    InterlockedExchange(&gSwitches, after);
    if ((before != 0) != (after != 0))
        gChanged(after != 0);
    (VOID)KeSetEvent(&gLock, IO_NO_INCREMENT, FALSE);
}

/* PASSIVE_LEVEL; once at registration with the current value, then on every change. */
static NTSTATUS
SettingCallback(LPCGUID Setting, PVOID Value, ULONG Length, PVOID Context)
{
    const LONG which = (LONG)(LONG_PTR)Context;
    BOOLEAN on = FALSE;

    UNREFERENCED_PARAMETER(Setting);
    if (which == APPLE_LOW_POWER_SWITCH_PLAN)
        on = Value != NULL && Length >= sizeof(GUID) &&
             RtlCompareMemory(Value, &kMaxPowerSavings, sizeof(GUID)) == sizeof(GUID);
    else
        on = Value != NULL && Length >= sizeof(ULONG) && *(const ULONG *)Value != 0u;
    Switch(which, on);
    return STATUS_SUCCESS;
}

/* The same rules. "Best power efficiency" and the energy saver's standard level are one mode here. */
static VOID
ModeCallback(PO_EFFECTIVE_POWER_MODE Mode, VOID *Context)
{
    UNREFERENCED_PARAMETER(Context);
    InterlockedExchange(&gPowerMode, (LONG)Mode);
    Switch(APPLE_LOW_POWER_SWITCH_MODE,
           Mode == PoEffectivePowerModeBatterySaver || Mode == PoEffectivePowerModeBetterBattery);
}

VOID
LowPowerSwitchStart(PDEVICE_OBJECT Device, VOID (*Changed)(BOOLEAN On))
{
    static const struct { const GUID *Setting; LONG Which; } settings[3] = {
        { &kPowerSavingStatus, APPLE_LOW_POWER_SWITCH_BATTERY_SAVER },
        { &kEnergySaverStatus, APPLE_LOW_POWER_SWITCH_ENERGY_SAVER },
        { &kPowerSchemePersonality, APPLE_LOW_POWER_SWITCH_PLAN },
    };
    ULONG i;

    KeInitializeEvent(&gLock, SynchronizationEvent, TRUE);
    gChanged = Changed;
    for (i = 0u; i < RTL_NUMBER_OF(settings); i++)
        (VOID)PoRegisterPowerSettingCallback(Device, settings[i].Setting, SettingCallback,
                                             (PVOID)(LONG_PTR)settings[i].Which, &gSettingHandle[i]);
}

VOID
LowPowerSwitchBooted(PDEVICE_OBJECT Device)
{
    UNICODE_STRING name;
    REGISTER_EFFECTIVE_POWER_MODE registerMode;
    NTSTATUS status;

    RtlInitUnicodeString(&name, L"PoRegisterForEffectivePowerModeNotifications");
    registerMode = (REGISTER_EFFECTIVE_POWER_MODE)MmGetSystemRoutineAddress(&name);
    if (registerMode == NULL) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
                   "AppleCpuFreqPep: PoRegisterForEffectivePowerModeNotifications unavailable\n");
        return;
    }
    /* Never unregistered: the CPU driver does not unload. */
    status = registerMode(PO_EFFECTIVE_POWER_MODE_V1, ModeCallback, NULL, &gModeHandle, Device);
    DbgPrintEx(DPFLTR_IHVDRIVER_ID,
               NT_SUCCESS(status) ? DPFLTR_INFO_LEVEL : DPFLTR_WARNING_LEVEL,
               "AppleCpuFreqPep: PoRegisterForEffectivePowerModeNotifications -> 0x%08x\n",
               (ULONG)status);
}

VOID
LowPowerSwitchStatus(PULONG Switches, PULONG PowerMode)
{
    *Switches = (ULONG)InterlockedCompareExchange(&gSwitches, 0, 0);
    *PowerMode = (ULONG)InterlockedCompareExchange(&gPowerMode, 0, 0);
}
