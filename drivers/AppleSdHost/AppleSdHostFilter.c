/* SPDX-License-Identifier: MIT */

#include <ntddk.h>

#define APPLE_SDHOST_FILTER_TAG 'fHdS'
#define APPLE_SDHOST_FILTER_MAX_RESOURCES 64u

/* GUID_D3COLD_SUPPORT_INTERFACE ({b38290e5-3cd0-4f9d-9937-f5fe2b44d47a}).
 * sdport.sys queries this interface at start to decide whether to call
 * PoFxStartDevicePowerManagement on removable slots. Failing the query for
 * GL9755 lets SdPortRegisterPoFx run (initializing PendingRequestsList so
 * card-present I/O never bugchecks 0xD1, Glass#273) while keeping sdport out
 * of runtime D3 so RuntimeD3Requested never stays stale across S4->S0 resume
 * (0x9F, Glass#189). */
static const GUID AppleSdHostGuidD3ColdSupportInterface = {
    0xb38290e5u,
    0x3cd0u,
    0x4f9du,
    { 0x99u, 0x37u, 0xf5u, 0xfeu, 0x2bu, 0x44u, 0xd4u, 0x7au }
};

typedef struct _APPLE_SDHOST_FILTER_EXTENSION {
    PDEVICE_OBJECT LowerDevice;
    IO_REMOVE_LOCK RemoveLock;
} APPLE_SDHOST_FILTER_EXTENSION, *PAPPLE_SDHOST_FILTER_EXTENSION;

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
AppleSdHostFilterForwardLocked(PAPPLE_SDHOST_FILTER_EXTENSION Extension,
                               PIRP Irp, BOOLEAN Power)
{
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

    if (stack->MinorFunction == IRP_MN_QUERY_INTERFACE &&
        stack->Parameters.QueryInterface.InterfaceType != NULL &&
        RtlEqualMemory(stack->Parameters.QueryInterface.InterfaceType,
                       &AppleSdHostGuidD3ColdSupportInterface,
                       sizeof(GUID))) {
        status = STATUS_NOT_SUPPORTED;
        Irp->IoStatus.Status = status;
        IoReleaseRemoveLock(&extension->RemoveLock, Irp);
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return status;
    }

    if (stack->MinorFunction == IRP_MN_REMOVE_DEVICE) {
        lower = extension->LowerDevice;
        /* The remove IRP must reach the lower stack before we wait: the bus
         * may need it to cancel an outstanding power IRP that owns one of our
         * remove-lock references. Drain before detaching or deleting. */
        Irp->IoStatus.Status = STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(Irp);
        status = IoCallDriver(lower, Irp);
        IoReleaseRemoveLockAndWait(&extension->RemoveLock, Irp);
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
    NTSTATUS status;

    status = IoAcquireRemoveLock(&extension->RemoveLock, Irp);
    if (!NT_SUCCESS(status)) {
        Irp->IoStatus.Status = status;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return status;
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
    IoInitializeRemoveLock(&extension->RemoveLock, APPLE_SDHOST_FILTER_TAG,
                           0, 0);
    status = IoAttachDeviceToDeviceStackSafe(deviceObject,
                                              PhysicalDeviceObject,
                                              &extension->LowerDevice);
    if (!NT_SUCCESS(status)) {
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

static VOID
AppleSdHostFilterUnload(PDRIVER_OBJECT DriverObject)
{
    UNREFERENCED_PARAMETER(DriverObject);
}

NTSTATUS
DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    ULONG index;

    UNREFERENCED_PARAMETER(RegistryPath);
    for (index = 0; index <= IRP_MJ_MAXIMUM_FUNCTION; index++)
        DriverObject->MajorFunction[index] = AppleSdHostFilterDispatchPass;
    DriverObject->MajorFunction[IRP_MJ_PNP] = AppleSdHostFilterDispatchPnp;
    DriverObject->MajorFunction[IRP_MJ_POWER] = AppleSdHostFilterDispatchPower;
    DriverObject->DriverExtension->AddDevice = AppleSdHostFilterAddDevice;
    DriverObject->DriverUnload = AppleSdHostFilterUnload;
    return STATUS_SUCCESS;
}
