/* SPDX-License-Identifier: MIT */

#include <ntddk.h>

#define APPLE_SDHOST_FILTER_TAG 'fHdS'
#define APPLE_SDHOST_FILTER_MAX_RESOURCES 64u

/*
 * AppleSdHostFilter -- UpperFilter over sdport.sys / AppleSdHost.sys on
 * PCI\VEN_17A0&DEV_9755 (GL9755).
 *
 * 1. Raw MSI group patch during IRP_MN_START_DEVICE:
 *    Inbox sdport.sys rejects a valid group-0 raw MSI descriptor before
 *    calling the miniport. Patch raw group 0 -> 1 only while START runs
 *    and restore 0 on the way back up.
 *
 * 2. S4 -> S0 PoFx completion barrier (Glass#189):
 *    With DisableRuntimePower = 0 (required so SdPortRegisterPoFx initializes
 *    PendingRequestsList and ComponentActive = 1, preventing Glass#273 0xD1
 *    at sdport+0x3570), sdport.sys calls PoFxRegisterDevice(Version=2,
 *    Flags=0). On Apple Silicon Macs without PCI0 _OSC/_PRW/_S0W, pci.sys
 *    reports DeviceWakeDepthNotWakeable (0) to sdport's
 *    GUID_D3COLD_SUPPORT_INTERFACE::GetIdleWakeInfo(S0) query, so sdport
 *    skips PoFxStartDevicePowerManagement() and leaves GL9755 in D0 for
 *    native card-detect MSI hotplug.
 *
 *    During S4 entry, ntoskrnl!PopFxNotifyPostSIrpCompletion sets bit 11
 *    (0x800) on POP_FX_DEVICE::Status because DisableFastResume is 0. On
 *    S4 -> S0 resume, sdport restores D0 via SdhostFdoSetPower(D0) but skips
 *    PoFxReportDevicePoweredOn() (because DevicePowerRequiredCallback never
 *    fired), and ntoskrnl!PopCompleteRequestIrpWorker only calls
 *    PopFxCompleteSystemIrp() (which clears bit 11) on non-D0 device power
 *    IRPs. Consequently PopFxNotifyPostSIrpCompletion sees bit 11 still set
 *    on S0 completion, sets bit 10 (0x400), and holds the S0 IRP forever
 *    until bugcheck 0x9F (DRIVER_POWER_STATE_FAILURE).
 *
 *    Fix using 100% documented WDM power APIs: hold the S4 -> S0 IRP in our
 *    upper-filter completion routine (before ntoskrnl!PopSystemIrpCompletion
 *    runs), wait until sdport's real D0 IRP has completed, then issue a
 *    synthetic D3 -> D0 pair via PoRequestPowerIrp(PDO) that this upper
 *    filter intercepts and completes immediately with STATUS_SUCCESS without
 *    forwarding to sdport or pci.sys (zero hardware power cycle, zero SD
 *    card reset). Completing the synthetic D3 IRP clears bit 11 in the Power
 *    Manager; completing the synthetic D0 IRP restores D0 without setting
 *    bit 11; releasing the held S0 IRP then completes cleanly.
 */

typedef struct _APPLE_SDHOST_FILTER_EXTENSION {
    PDEVICE_OBJECT SelfDevice;
    PDEVICE_OBJECT LowerDevice;
    PDEVICE_OBJECT PhysicalDeviceObject;
    IO_REMOVE_LOCK RemoveLock;
    KSPIN_LOCK PowerLock;
    PIO_WORKITEM SyncD3WorkItem;
    PIO_WORKITEM SyncD0WorkItem;
    PIO_WORKITEM CompleteS0WorkItem;
    SYSTEM_POWER_STATE SystemPowerState;
    BOOLEAN InDeviceD3;
    BOOLEAN NeedPoFxSync;
    BOOLEAN WaitingForSdportD0;
    PIRP PendingS0Irp;
    volatile LONG SyntheticStage; /* 0 = idle, 1 = expect D3, 2 = expect D0 */
} APPLE_SDHOST_FILTER_EXTENSION, *PAPPLE_SDHOST_FILTER_EXTENSION;

static VOID
AppleSdHostFilterSyncD3Worker(_In_ PDEVICE_OBJECT DeviceObject,
                              _In_opt_ PVOID Context);
static VOID
AppleSdHostFilterSyncD0Worker(_In_ PDEVICE_OBJECT DeviceObject,
                              _In_opt_ PVOID Context);
static VOID
AppleSdHostFilterCompleteS0Worker(_In_ PDEVICE_OBJECT DeviceObject,
                                  _In_opt_ PVOID Context);

static VOID
AppleSdHostFilterCompletePendingS0(PAPPLE_SDHOST_FILTER_EXTENSION Extension)
{
    KIRQL oldIrql;
    PIRP s0Irp;

    KeAcquireSpinLock(&Extension->PowerLock, &oldIrql);
    s0Irp = Extension->PendingS0Irp;
    Extension->PendingS0Irp = NULL;
    Extension->NeedPoFxSync = FALSE;
    Extension->WaitingForSdportD0 = FALSE;
    KeReleaseSpinLock(&Extension->PowerLock, oldIrql);

    if (s0Irp != NULL) {
        IoCompleteRequest(s0Irp, IO_NO_INCREMENT);
        IoReleaseRemoveLock(&Extension->RemoveLock, s0Irp);
    }
}

static BOOLEAN
AppleSdHostFilterQueueWork(PAPPLE_SDHOST_FILTER_EXTENSION Extension,
                           PIO_WORKITEM WorkItem,
                           PIO_WORKITEM_ROUTINE WorkerRoutine)
{
    if (WorkItem == NULL)
        return FALSE;
    if (!NT_SUCCESS(IoAcquireRemoveLock(&Extension->RemoveLock, WorkItem)))
        return FALSE;
    IoQueueWorkItem(WorkItem, WorkerRoutine, DelayedWorkQueue, Extension);
    return TRUE;
}

static VOID
AppleSdHostFilterCompleteS0Worker(_In_ PDEVICE_OBJECT DeviceObject,
                                  _In_opt_ PVOID Context)
{
    PAPPLE_SDHOST_FILTER_EXTENSION extension =
        (PAPPLE_SDHOST_FILTER_EXTENSION)Context;

    UNREFERENCED_PARAMETER(DeviceObject);
    if (extension == NULL)
        return;

    AppleSdHostFilterCompletePendingS0(extension);
    IoReleaseRemoveLock(&extension->RemoveLock, extension->CompleteS0WorkItem);
}

static VOID
AppleSdHostFilterSyntheticD0Complete(_In_ PDEVICE_OBJECT DeviceObject,
                                     _In_ UCHAR MinorFunction,
                                     _In_ POWER_STATE PowerState,
                                     _In_opt_ PVOID Context,
                                     _In_ PIO_STATUS_BLOCK IoStatus)
{
    PAPPLE_SDHOST_FILTER_EXTENSION extension =
        (PAPPLE_SDHOST_FILTER_EXTENSION)Context;

    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(MinorFunction);
    UNREFERENCED_PARAMETER(PowerState);
    UNREFERENCED_PARAMETER(IoStatus);

    if (extension == NULL)
        return;

    (VOID)InterlockedExchange(&extension->SyntheticStage, 0);
    if (!AppleSdHostFilterQueueWork(extension, extension->CompleteS0WorkItem,
                                    AppleSdHostFilterCompleteS0Worker)) {
        AppleSdHostFilterCompletePendingS0(extension);
    }
}

static VOID
AppleSdHostFilterSyncD0Worker(_In_ PDEVICE_OBJECT DeviceObject,
                              _In_opt_ PVOID Context)
{
    PAPPLE_SDHOST_FILTER_EXTENSION extension =
        (PAPPLE_SDHOST_FILTER_EXTENSION)Context;
    POWER_STATE state;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(DeviceObject);
    if (extension == NULL)
        return;

    state.DeviceState = PowerDeviceD0;
    status = PoRequestPowerIrp(extension->PhysicalDeviceObject,
                               IRP_MN_SET_POWER, state,
                               AppleSdHostFilterSyntheticD0Complete,
                               extension, NULL);
    if (!NT_SUCCESS(status)) {
        (VOID)InterlockedExchange(&extension->SyntheticStage, 0);
        AppleSdHostFilterCompletePendingS0(extension);
    }

    IoReleaseRemoveLock(&extension->RemoveLock, extension->SyncD0WorkItem);
}

static VOID
AppleSdHostFilterSyntheticD3Complete(_In_ PDEVICE_OBJECT DeviceObject,
                                     _In_ UCHAR MinorFunction,
                                     _In_ POWER_STATE PowerState,
                                     _In_opt_ PVOID Context,
                                     _In_ PIO_STATUS_BLOCK IoStatus)
{
    PAPPLE_SDHOST_FILTER_EXTENSION extension =
        (PAPPLE_SDHOST_FILTER_EXTENSION)Context;

    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(MinorFunction);
    UNREFERENCED_PARAMETER(PowerState);

    if (extension == NULL)
        return;

    /* Only issue the follow-up synthetic D0 IRP if our dispatch intercepted
     * the synthetic D3 IRP (SyntheticStage transitioned 1 -> 2) and it
     * completed cleanly. */
    if (IoStatus == NULL || !NT_SUCCESS(IoStatus->Status) ||
        InterlockedCompareExchange(&extension->SyntheticStage, 2, 2) != 2) {
        (VOID)InterlockedExchange(&extension->SyntheticStage, 0);
        AppleSdHostFilterCompletePendingS0(extension);
        return;
    }

    if (!AppleSdHostFilterQueueWork(extension, extension->SyncD0WorkItem,
                                    AppleSdHostFilterSyncD0Worker)) {
        (VOID)InterlockedExchange(&extension->SyntheticStage, 0);
        AppleSdHostFilterCompletePendingS0(extension);
    }
}

static VOID
AppleSdHostFilterSyncD3Worker(_In_ PDEVICE_OBJECT DeviceObject,
                              _In_opt_ PVOID Context)
{
    PAPPLE_SDHOST_FILTER_EXTENSION extension =
        (PAPPLE_SDHOST_FILTER_EXTENSION)Context;
    POWER_STATE state;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(DeviceObject);
    if (extension == NULL)
        return;

    (VOID)InterlockedExchange(&extension->SyntheticStage, 1);
    state.DeviceState = PowerDeviceD3;
    status = PoRequestPowerIrp(extension->PhysicalDeviceObject,
                               IRP_MN_SET_POWER, state,
                               AppleSdHostFilterSyntheticD3Complete,
                               extension, NULL);
    if (!NT_SUCCESS(status)) {
        (VOID)InterlockedExchange(&extension->SyntheticStage, 0);
        AppleSdHostFilterCompletePendingS0(extension);
    }

    IoReleaseRemoveLock(&extension->RemoveLock, extension->SyncD3WorkItem);
}

static PUSHORT
AppleSdHostFilterFindRawMessageGroup(PCM_RESOURCE_LIST Resources)
{
    PCM_PARTIAL_RESOURCE_LIST partial;
    ULONG index;

    if (Resources == NULL || Resources->Count != 1u)
        return NULL;
    partial = &Resources->List[0].PartialResourceList;
    if (partial->Count > APPLE_SDHOST_FILTER_MAX_RESOURCES)
        return NULL;

    for (index = 0; index < partial->Count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            &partial->PartialDescriptors[index];

        if (descriptor->Type != CmResourceTypeInterrupt)
            continue;
        if ((descriptor->Flags & CM_RESOURCE_INTERRUPT_MESSAGE) == 0)
            return NULL;
        /* The current SDK hides Raw.Group unless NT_PROCESSOR_GROUPS is set.
         * It is the first USHORT in the documented Raw union either way. */
        PUSHORT group =
            (PUSHORT)(PVOID)&descriptor->u.MessageInterrupt.Raw;

        if (*group != 0u ||
            descriptor->u.MessageInterrupt.Raw.MessageCount == 0u)
            return NULL;
        return group;
    }
    return NULL;
}

static NTSTATUS
AppleSdHostFilterForwardStart(PAPPLE_SDHOST_FILTER_EXTENSION Extension,
                              PIRP Irp)
{
    if (!IoForwardIrpSynchronously(Extension->LowerDevice, Irp))
        return STATUS_INVALID_DEVICE_REQUEST;
    return Irp->IoStatus.Status;
}

static NTSTATUS
AppleSdHostFilterForwardCompletion(PDEVICE_OBJECT DeviceObject,
                                   PIRP Irp,
                                   PVOID Context)
{
    PAPPLE_SDHOST_FILTER_EXTENSION extension =
        (PAPPLE_SDHOST_FILTER_EXTENSION)Context;

    UNREFERENCED_PARAMETER(DeviceObject);
    if (Irp->PendingReturned)
        IoMarkIrpPending(Irp);
    IoReleaseRemoveLock(&extension->RemoveLock, Irp);
    return STATUS_CONTINUE_COMPLETION;
}

static NTSTATUS
AppleSdHostFilterRealD3Completion(PDEVICE_OBJECT DeviceObject,
                                  PIRP Irp,
                                  PVOID Context)
{
    PAPPLE_SDHOST_FILTER_EXTENSION extension =
        (PAPPLE_SDHOST_FILTER_EXTENSION)Context;
    KIRQL oldIrql;

    UNREFERENCED_PARAMETER(DeviceObject);
    if (Irp->PendingReturned)
        IoMarkIrpPending(Irp);
    if (!NT_SUCCESS(Irp->IoStatus.Status)) {
        KeAcquireSpinLock(&extension->PowerLock, &oldIrql);
        extension->InDeviceD3 = FALSE;
        KeReleaseSpinLock(&extension->PowerLock, oldIrql);
    }
    IoReleaseRemoveLock(&extension->RemoveLock, Irp);
    return STATUS_CONTINUE_COMPLETION;
}

static NTSTATUS
AppleSdHostFilterRealD0Completion(PDEVICE_OBJECT DeviceObject,
                                  PIRP Irp,
                                  PVOID Context)
{
    PAPPLE_SDHOST_FILTER_EXTENSION extension =
        (PAPPLE_SDHOST_FILTER_EXTENSION)Context;
    KIRQL oldIrql;
    BOOLEAN queueSync = FALSE;

    UNREFERENCED_PARAMETER(DeviceObject);
    if (Irp->PendingReturned)
        IoMarkIrpPending(Irp);

    KeAcquireSpinLock(&extension->PowerLock, &oldIrql);
    extension->InDeviceD3 = FALSE;
    if (extension->WaitingForSdportD0) {
        extension->WaitingForSdportD0 = FALSE;
        if (extension->NeedPoFxSync && extension->PendingS0Irp != NULL) {
            extension->NeedPoFxSync = FALSE;
            queueSync = TRUE;
        }
    }
    KeReleaseSpinLock(&extension->PowerLock, oldIrql);

    if (queueSync) {
        if (!AppleSdHostFilterQueueWork(extension, extension->SyncD3WorkItem,
                                        AppleSdHostFilterSyncD3Worker)) {
            AppleSdHostFilterCompletePendingS0(extension);
        }
    }

    IoReleaseRemoveLock(&extension->RemoveLock, Irp);
    return STATUS_CONTINUE_COMPLETION;
}

static NTSTATUS
AppleSdHostFilterS0Completion(PDEVICE_OBJECT DeviceObject,
                              PIRP Irp,
                              PVOID Context)
{
    PAPPLE_SDHOST_FILTER_EXTENSION extension =
        (PAPPLE_SDHOST_FILTER_EXTENSION)Context;
    KIRQL oldIrql;
    BOOLEAN holdS0 = FALSE;
    BOOLEAN queueSync = FALSE;

    UNREFERENCED_PARAMETER(DeviceObject);

    /* AppleSdHostFilterDispatchPower called IoMarkIrpPending(Irp) and returns
     * STATUS_PENDING on this branch, so we must not mark pending again here. */
    KeAcquireSpinLock(&extension->PowerLock, &oldIrql);
    if (NT_SUCCESS(Irp->IoStatus.Status) && extension->NeedPoFxSync) {
        extension->PendingS0Irp = Irp;
        holdS0 = TRUE;
        if (!extension->WaitingForSdportD0) {
            extension->NeedPoFxSync = FALSE;
            queueSync = TRUE;
        }
    } else {
        extension->NeedPoFxSync = FALSE;
        extension->WaitingForSdportD0 = FALSE;
    }
    KeReleaseSpinLock(&extension->PowerLock, oldIrql);

    if (!holdS0) {
        IoReleaseRemoveLock(&extension->RemoveLock, Irp);
        return STATUS_CONTINUE_COMPLETION;
    }

    if (queueSync) {
        if (!AppleSdHostFilterQueueWork(extension, extension->SyncD3WorkItem,
                                        AppleSdHostFilterSyncD3Worker)) {
            AppleSdHostFilterCompletePendingS0(extension);
        }
    }

    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS
AppleSdHostFilterForwardLocked(PAPPLE_SDHOST_FILTER_EXTENSION Extension,
                               PIRP Irp, BOOLEAN Power)
{
    /* Guard against under-allocated IRPs (e.g. CurrentLocation == 1) where
     * IoCopyCurrentIrpStackLocationToNext would write into the IRP header
     * itself and clobber Tail.Overlay.CurrentStackLocation. */
    if (Irp->CurrentLocation <= 1) {
        IoSkipCurrentIrpStackLocation(Irp);
        IoReleaseRemoveLock(&Extension->RemoveLock, Irp);
        return Power ? PoCallDriver(Extension->LowerDevice, Irp)
                     : IoCallDriver(Extension->LowerDevice, Irp);
    }
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, AppleSdHostFilterForwardCompletion,
                           Extension, TRUE, TRUE, TRUE);
    return Power ? PoCallDriver(Extension->LowerDevice, Irp)
                 : IoCallDriver(Extension->LowerDevice, Irp);
}

static NTSTATUS
AppleSdHostFilterDispatchPnp(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PAPPLE_SDHOST_FILTER_EXTENSION extension;
    PIO_STACK_LOCATION stack;
    PDEVICE_OBJECT lower;
    NTSTATUS status;

    extension = (PAPPLE_SDHOST_FILTER_EXTENSION)DeviceObject->DeviceExtension;
    stack = IoGetCurrentIrpStackLocation(Irp);
    status = IoAcquireRemoveLock(&extension->RemoveLock, Irp);
    if (!NT_SUCCESS(status)) {
        Irp->IoStatus.Status = status;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return status;
    }

    if (stack->MinorFunction == IRP_MN_START_DEVICE) {
        PUSHORT rawGroup =
            AppleSdHostFilterFindRawMessageGroup(
                stack->Parameters.StartDevice.AllocatedResources);

        if (rawGroup != NULL)
            *rawGroup = 1u;
        status = AppleSdHostFilterForwardStart(extension, Irp);
        if (rawGroup != NULL)
            *rawGroup = 0u;
        Irp->IoStatus.Status = status;
        IoReleaseRemoveLock(&extension->RemoveLock, Irp);
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return status;
    }

    if (stack->MinorFunction == IRP_MN_REMOVE_DEVICE) {
        lower = extension->LowerDevice;
        /* The remove IRP must reach the lower stack before we wait: the bus
         * may need it to cancel an outstanding power IRP that owns one of our
         * remove-lock references. Drain before freeing work items, detaching
         * or deleting. */
        Irp->IoStatus.Status = STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(Irp);
        status = IoCallDriver(lower, Irp);
        IoReleaseRemoveLockAndWait(&extension->RemoveLock, Irp);
        if (extension->SyncD3WorkItem != NULL) {
            IoFreeWorkItem(extension->SyncD3WorkItem);
            extension->SyncD3WorkItem = NULL;
        }
        if (extension->SyncD0WorkItem != NULL) {
            IoFreeWorkItem(extension->SyncD0WorkItem);
            extension->SyncD0WorkItem = NULL;
        }
        if (extension->CompleteS0WorkItem != NULL) {
            IoFreeWorkItem(extension->CompleteS0WorkItem);
            extension->CompleteS0WorkItem = NULL;
        }
        IoDetachDevice(lower);
        IoDeleteDevice(DeviceObject);
        return status;
    }

    return AppleSdHostFilterForwardLocked(extension, Irp, FALSE);
}

static NTSTATUS
AppleSdHostFilterDispatchPower(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PAPPLE_SDHOST_FILTER_EXTENSION extension =
        (PAPPLE_SDHOST_FILTER_EXTENSION)DeviceObject->DeviceExtension;
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS status;

    status = IoAcquireRemoveLock(&extension->RemoveLock, Irp);
    if (!NT_SUCCESS(status)) {
        PoStartNextPowerIrp(Irp);
        Irp->IoStatus.Status = status;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return status;
    }

    if (stack->MinorFunction == IRP_MN_SET_POWER) {
        if (stack->Parameters.Power.Type == SystemPowerState) {
            SYSTEM_POWER_STATE targetS =
                stack->Parameters.Power.State.SystemState;
            SYSTEM_POWER_STATE prevS;
            BOOLEAN armPoFxBarrier = FALSE;
            KIRQL oldIrql;

            KeAcquireSpinLock(&extension->PowerLock, &oldIrql);
            prevS = extension->SystemPowerState;
            extension->SystemPowerState = targetS;
            if (targetS == PowerSystemWorking &&
                prevS > PowerSystemWorking &&
                Irp->CurrentLocation > 1) {
                extension->NeedPoFxSync = TRUE;
                extension->WaitingForSdportD0 = extension->InDeviceD3;
                extension->PendingS0Irp = NULL;
                armPoFxBarrier = TRUE;
            } else if (targetS > PowerSystemWorking) {
                extension->NeedPoFxSync = FALSE;
                extension->WaitingForSdportD0 = FALSE;
            }
            KeReleaseSpinLock(&extension->PowerLock, oldIrql);

            if (armPoFxBarrier) {
                IoMarkIrpPending(Irp);
                IoCopyCurrentIrpStackLocationToNext(Irp);
                IoSetCompletionRoutine(Irp, AppleSdHostFilterS0Completion,
                                       extension, TRUE, TRUE, TRUE);
                (VOID)PoCallDriver(extension->LowerDevice, Irp);
                return STATUS_PENDING;
            }
        } else if (stack->Parameters.Power.Type == DevicePowerState) {
            DEVICE_POWER_STATE targetD =
                stack->Parameters.Power.State.DeviceState;

            if (targetD == PowerDeviceD3 &&
                InterlockedCompareExchange(&extension->SyntheticStage, 2, 1) == 1) {
                PoStartNextPowerIrp(Irp);
                Irp->IoStatus.Status = STATUS_SUCCESS;
                Irp->IoStatus.Information = 0;
                IoReleaseRemoveLock(&extension->RemoveLock, Irp);
                IoCompleteRequest(Irp, IO_NO_INCREMENT);
                return STATUS_SUCCESS;
            }
            if (targetD == PowerDeviceD0 &&
                InterlockedCompareExchange(&extension->SyntheticStage, 0, 2) == 2) {
                PoStartNextPowerIrp(Irp);
                Irp->IoStatus.Status = STATUS_SUCCESS;
                Irp->IoStatus.Information = 0;
                IoReleaseRemoveLock(&extension->RemoveLock, Irp);
                IoCompleteRequest(Irp, IO_NO_INCREMENT);
                return STATUS_SUCCESS;
            }

            if (targetD >= PowerDeviceD3) {
                KIRQL oldIrql;

                KeAcquireSpinLock(&extension->PowerLock, &oldIrql);
                extension->InDeviceD3 = TRUE;
                KeReleaseSpinLock(&extension->PowerLock, oldIrql);

                if (Irp->CurrentLocation > 1) {
                    IoCopyCurrentIrpStackLocationToNext(Irp);
                    IoSetCompletionRoutine(Irp, AppleSdHostFilterRealD3Completion,
                                           extension, TRUE, TRUE, TRUE);
                    return PoCallDriver(extension->LowerDevice, Irp);
                }
            } else if (targetD == PowerDeviceD0 && Irp->CurrentLocation > 1) {
                IoCopyCurrentIrpStackLocationToNext(Irp);
                IoSetCompletionRoutine(Irp, AppleSdHostFilterRealD0Completion,
                                       extension, TRUE, TRUE, TRUE);
                return PoCallDriver(extension->LowerDevice, Irp);
            }
        }
    }

    return AppleSdHostFilterForwardLocked(extension, Irp, TRUE);
}

static NTSTATUS
AppleSdHostFilterDispatchPass(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PAPPLE_SDHOST_FILTER_EXTENSION extension =
        (PAPPLE_SDHOST_FILTER_EXTENSION)DeviceObject->DeviceExtension;
    NTSTATUS status;

    status = IoAcquireRemoveLock(&extension->RemoveLock, Irp);
    if (!NT_SUCCESS(status)) {
        Irp->IoStatus.Status = status;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return status;
    }
    return AppleSdHostFilterForwardLocked(extension, Irp, FALSE);
}

static NTSTATUS
AppleSdHostFilterAddDevice(PDRIVER_OBJECT DriverObject,
                           PDEVICE_OBJECT PhysicalDeviceObject)
{
    PAPPLE_SDHOST_FILTER_EXTENSION extension;
    PDEVICE_OBJECT deviceObject;
    NTSTATUS status;

    status = IoCreateDevice(DriverObject, sizeof(*extension), NULL,
                            FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN,
                            FALSE, &deviceObject);
    if (!NT_SUCCESS(status))
        return status;

    extension =
        (PAPPLE_SDHOST_FILTER_EXTENSION)deviceObject->DeviceExtension;
    RtlZeroMemory(extension, sizeof(*extension));
    extension->SelfDevice = deviceObject;
    extension->PhysicalDeviceObject = PhysicalDeviceObject;
    extension->SystemPowerState = PowerSystemWorking;
    KeInitializeSpinLock(&extension->PowerLock);
    IoInitializeRemoveLock(&extension->RemoveLock, APPLE_SDHOST_FILTER_TAG,
                           0, 0);

    extension->SyncD3WorkItem = IoAllocateWorkItem(deviceObject);
    extension->SyncD0WorkItem = IoAllocateWorkItem(deviceObject);
    extension->CompleteS0WorkItem = IoAllocateWorkItem(deviceObject);
    if (extension->SyncD3WorkItem == NULL ||
        extension->SyncD0WorkItem == NULL ||
        extension->CompleteS0WorkItem == NULL) {
        if (extension->SyncD3WorkItem != NULL)
            IoFreeWorkItem(extension->SyncD3WorkItem);
        if (extension->SyncD0WorkItem != NULL)
            IoFreeWorkItem(extension->SyncD0WorkItem);
        if (extension->CompleteS0WorkItem != NULL)
            IoFreeWorkItem(extension->CompleteS0WorkItem);
        IoDeleteDevice(deviceObject);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    status = IoAttachDeviceToDeviceStackSafe(deviceObject,
                                              PhysicalDeviceObject,
                                              &extension->LowerDevice);
    if (!NT_SUCCESS(status)) {
        IoFreeWorkItem(extension->SyncD3WorkItem);
        IoFreeWorkItem(extension->SyncD0WorkItem);
        IoFreeWorkItem(extension->CompleteS0WorkItem);
        IoDeleteDevice(deviceObject);
        return status;
    }

    deviceObject->DeviceType = extension->LowerDevice->DeviceType;
    deviceObject->Characteristics |= extension->LowerDevice->Characteristics;
    deviceObject->Flags |= extension->LowerDevice->Flags &
                           (DO_BUFFERED_IO | DO_DIRECT_IO | DO_POWER_PAGABLE |
                            DO_POWER_INRUSH);
    deviceObject->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

/* Intentionally do not set DriverObject->DriverUnload.
 *
 * Inbox sdport.sys (SdhostFdoStartDeviceWorker) calls
 * IoGetAttachedDeviceReference(FdoExt->DeviceObject) to send
 * IRP_MN_QUERY_INTERFACE(GUID_D3COLD_SUPPORT_INTERFACE) to the top of the
 * stack (our upper filter DO), and only calls ObfDereferenceObject on the
 * error path -- leaking +1 reference on our DO whenever the query succeeds.
 * Registering DriverUnload causes PnP to mark \Driver\AppleSdHostFilter
 * unload-pending when the leaked DO stays DO_DELETE_PENDING after remove,
 * breaking every subsequent Disable/Enable or restart with
 * STATUS_DRIVER_FAILED_PRIOR_UNLOAD (0xC000038E / Code 38). */
NTSTATUS
DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    ULONG index;

    UNREFERENCED_PARAMETER(RegistryPath);
    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);
    for (index = 0; index <= IRP_MJ_MAXIMUM_FUNCTION; index++)
        DriverObject->MajorFunction[index] = AppleSdHostFilterDispatchPass;
    DriverObject->MajorFunction[IRP_MJ_PNP] = AppleSdHostFilterDispatchPnp;
    DriverObject->MajorFunction[IRP_MJ_POWER] = AppleSdHostFilterDispatchPower;
    DriverObject->DriverExtension->AddDevice = AppleSdHostFilterAddDevice;
    return STATUS_SUCCESS;
}
