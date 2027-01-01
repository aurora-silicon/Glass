/* SPDX-License-Identifier: MIT */
/*
 * The GPU's role in the SoC sleep gate (include/AppleSocSleepGate.h) on T8142,
 * unless the driver key's GpuSocSleep (DWORD) is 0; without that value only where Aura sleeps the
 * SoC (gate failure mode 30). Otherwise nothing here runs.
 *
 * During a standby epoch one thread holds the render session
 * (AgxwG17RenderSocHold), which votes the role down; whatever uses the session
 * next opens it again (AgxwG17rSocReleaseLocked) and kicks this thread, which
 * holds it again while the epoch lasts. The end of the epoch opens nothing: an
 * unused GPU may stay held. Failure modes W1-W14:
 * integration/agx-wddm-g17-boot/FAILURE-MODEL.md.
 */
#include "AppleAgxWddm.h"

/* ntifs.h has it, wdm.h not; ntoskrnl exports it. */
NTSYSAPI NTSTATUS NTAPI ZwWaitForSingleObject(HANDLE Handle, BOOLEAN Alertable,
                                              PLARGE_INTEGER Timeout);

/* W7: how soon a session that was busy is asked again. */
#define AGXW_SOC_SLEEP_RETRY_100NS (-2500000LL) /* 250 ms */

static VOID AgxwG17SocSleepGateNotify(PVOID Context, PVOID Argument1, PVOID Argument2)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;

    if (Argument1 != APPLE_SOC_SLEEP_GATE_ANNOUNCE && Argument1 != APPLE_SOC_SLEEP_GATE_QUERY)
        return;
    AppleSocSleepMemberQuery(&adapter->G17Soc.Member, (APPLE_SOC_SLEEP_GATE *)Argument2);
    (VOID)KeSetEvent(&adapter->G17Soc.Want, IO_NO_INCREMENT, FALSE);
}

/* One look at the gate. TRUE: the session was busy, ask again soon. */
static BOOLEAN AgxwG17SocSleepLook(PAGXW_ADAPTER Adapter)
{
    AGXW_G17_SOC_SLEEP *soc = &Adapter->G17Soc;
    APPLE_SOC_SLEEP_GATE *gate = soc->Member.Gate;
    NTSTATUS status;

    if (gate == NULL || gate->EpochActive == 0u)
        return FALSE;
    status = AgxwG17RenderSocHold(Adapter);
    if (status == STATUS_DEVICE_BUSY)
    {
        (VOID)InterlockedIncrement(&soc->Busy);
        return TRUE;
    }
    if (!NT_SUCCESS(status))
        (VOID)InterlockedIncrement(&soc->Refused);
    return FALSE;
}

static VOID AgxwG17SocSleepThread(PVOID Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    AGXW_G17_SOC_SLEEP *soc = &adapter->G17Soc;
    LARGE_INTEGER retry;
    BOOLEAN again = FALSE;

    retry.QuadPart = AGXW_SOC_SLEEP_RETRY_100NS;
    for (;;)
    {
        (VOID)KeWaitForSingleObject(&soc->Want, Executive, KernelMode, FALSE,
                                    again ? &retry : NULL);
        if (InterlockedCompareExchange(&soc->Stop, 0, 0) != 0)
            break;
        again = AgxwG17SocSleepLook(adapter);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static NTSTATUS AgxwG17SocSleepStartThread(PAGXW_ADAPTER Adapter)
{
    OBJECT_ATTRIBUTES attributes;
    HANDLE handle = NULL;
    NTSTATUS status;

    InitializeObjectAttributes(&attributes, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    status = PsCreateSystemThread(&handle, THREAD_ALL_ACCESS, &attributes, NULL, NULL,
                                  AgxwG17SocSleepThread, Adapter);
    if (!NT_SUCCESS(status))
        return status;
    status = ObReferenceObjectByHandle(handle, THREAD_ALL_ACCESS, NULL, KernelMode,
                                       (PVOID *)&Adapter->G17Soc.Thread, NULL);
    if (!NT_SUCCESS(status))
    {
        /* W11: this kernel handle to a live thread is the only thing to wait
         * on, and the thread must be gone before the adapter may be. */
        (VOID)InterlockedExchange(&Adapter->G17Soc.Stop, 1);
        (VOID)KeSetEvent(&Adapter->G17Soc.Want, IO_NO_INCREMENT, FALSE);
        (VOID)ZwWaitForSingleObject(handle, FALSE, NULL);
        Adapter->G17Soc.Thread = NULL;
    }
    (VOID)ZwClose(handle);
    return status;
}

/* W12: without the gate's callback the thread just never wakes up. */
static VOID AgxwG17SocSleepJoinGate(PAGXW_ADAPTER Adapter)
{
    AGXW_G17_SOC_SLEEP *soc = &Adapter->G17Soc;
    OBJECT_ATTRIBUTES attributes;
    UNICODE_STRING name;
    APPLE_SOC_SLEEP_GATE *gate = NULL;

    RtlInitUnicodeString(&name, APPLE_SOC_SLEEP_GATE_CALLBACK_NAME);
    InitializeObjectAttributes(&attributes, &name,
                               OBJ_CASE_INSENSITIVE | OBJ_PERMANENT | OBJ_KERNEL_HANDLE, NULL,
                               NULL);
    if (!NT_SUCCESS(ExCreateCallback(&soc->GateObject, &attributes, TRUE, TRUE)))
    {
        soc->GateObject = NULL;
        return;
    }
    soc->GateRegistration =
        ExRegisterCallback(soc->GateObject, AgxwG17SocSleepGateNotify, Adapter);
    if (soc->GateRegistration == NULL)
        return;
    ExNotifyCallback(soc->GateObject, APPLE_SOC_SLEEP_GATE_HELLO, &gate);
    if (gate != NULL)
        AgxwG17SocSleepGateNotify(Adapter, APPLE_SOC_SLEEP_GATE_QUERY, gate);
}

_Use_decl_annotations_
VOID AgxwG17SocSleepStart(PAGXW_ADAPTER Adapter)
{
    AGXW_G17_SOC_SLEEP *soc;
    ULONG value = 0u;
    BOOLEAN present;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL || Adapter->G17Soc.Started ||
        !AgxwUsesAgx3Backend(Adapter))
        return;
    present = AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"GpuSocSleep", &value);
    if (!AppleSocSleepShouldEnable(present, value, AppleSocSleepQueryAuraCaps()))
        return;
    soc = &Adapter->G17Soc;
    AppleSocSleepMemberInit(&soc->Member, APPLE_SOC_ROLE_GPU);
    KeInitializeEvent(&soc->Want, SynchronizationEvent, FALSE);
    (VOID)InterlockedExchange(&soc->Stop, 0);
    if (!NT_SUCCESS(AgxwG17SocSleepStartThread(Adapter)))
        return;
    soc->Started = TRUE;
    AgxwG17SocSleepJoinGate(Adapter);
}

/* W11: the callback, the thread, the session, the role, in that order. */
_Use_decl_annotations_
VOID AgxwG17SocSleepStop(PAGXW_ADAPTER Adapter)
{
    AGXW_G17_SOC_SLEEP *soc;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL || !Adapter->G17Soc.Started)
        return;
    soc = &Adapter->G17Soc;
    if (soc->GateRegistration != NULL)
        ExUnregisterCallback(soc->GateRegistration); /* waits for a running one */
    if (soc->GateObject != NULL)
        ObDereferenceObject(soc->GateObject);
    soc->GateRegistration = NULL;
    soc->GateObject = NULL;
    (VOID)InterlockedExchange(&soc->Stop, 1);
    (VOID)KeSetEvent(&soc->Want, IO_NO_INCREMENT, FALSE);
    (VOID)KeWaitForSingleObject(soc->Thread, Executive, KernelMode, FALSE, NULL);
    ObDereferenceObject(soc->Thread);
    soc->Thread = NULL;
    AgxwG17RenderSocRelease(Adapter);
    AppleSocSleepMemberLeave(&soc->Member);
    soc->Started = FALSE;
}

_Use_decl_annotations_
VOID AgxwG17SocSleepKick(PAGXW_ADAPTER Adapter)
{
    if (Adapter->G17Soc.Started)
        (VOID)KeSetEvent(&Adapter->G17Soc.Want, IO_NO_INCREMENT, FALSE);
}
