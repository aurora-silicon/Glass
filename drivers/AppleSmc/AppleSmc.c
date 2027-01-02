/* SPDX-License-Identifier: MIT */

#include "AppleSmc.h"

/* Read-only KMDF diagnostic surface for the Apple SMC. */

#ifndef APPLE_SMC_ENABLE_DIAGNOSTICS
#define APPLE_SMC_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_SMC_ENABLE_DIAGNOSTICS
#define SMC_LOG(_level, _format, ...)                                      \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                              \
               "AppleSmc: " _format, __VA_ARGS__))
#else
#define SMC_LOG(_level, _format, ...) do { } while (0)
#endif

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);
    WDF_DRIVER_CONFIG_INIT(&config, AppleSmcEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

NTSTATUS
AppleSmcEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    WDF_IO_QUEUE_CONFIG queueConfig;
    PAPPLE_SMC_DEVICE_CONTEXT context;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleSmcEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = AppleSmcEvtReleaseHardware;
    callbacks.EvtDeviceD0Entry = AppleSmcEvtD0Entry;
    callbacks.EvtDeviceD0Exit = AppleSmcEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,
                                             APPLE_SMC_DEVICE_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    context = AppleSmcGetContext(device);
    status = WdfDeviceCreateDeviceInterface(
        device, &GUID_DEVINTERFACE_APPLE_SMC, NULL);
    if (!NT_SUCCESS(status))
        return status;

    /* Power-managed sequential queue: IOCTLs arrive only in D0, one at a
     * time -- the session core is single-threaded by design, exactly like
     * m1n1's smc_cmd. */
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig,
                                           WdfIoQueueDispatchSequential);
    queueConfig.EvtIoDeviceControl = AppleSmcEvtIoDeviceControl;
    return WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES,
                            WDF_NO_HANDLE);
}

NTSTATUS
AppleSmcEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_SMC_DEVICE_CONTEXT context = AppleSmcGetContext(Device);
    NTSTATUS status;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    status = AppleSmcHwPrepare(&context->Hw, ResourcesTranslated);
    if (!NT_SUCCESS(status)) {
        SMC_LOG(DPFLTR_ERROR_LEVEL,
                "resource contract violated (%08lX)\n", (ULONG)status);
        return status;
    }
    SMC_LOG(DPFLTR_INFO_LEVEL,
            "ASC window %08lX bytes, SRAM %08lX bytes at %llx\n",
            context->Hw.Asc.Length, context->Hw.Sram.Length,
            context->Hw.Sram.Physical);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_SMC_DEVICE_CONTEXT context = AppleSmcGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    AppleSmcHwRelease(&context->Hw);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcEvtD0Entry(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PAPPLE_SMC_DEVICE_CONTEXT context = AppleSmcGetContext(Device);
    NTSTATUS status;

    UNREFERENCED_PARAMETER(PreviousState);

    status = AppleSmcHwStart(&context->Hw);
    if (!NT_SUCCESS(status)) {
        SMC_LOG(DPFLTR_ERROR_LEVEL,
                "SMC session boot failed (%08lX)\n", (ULONG)status);
        return status;
    }
    SMC_LOG(DPFLTR_INFO_LEVEL, "SMC session up, shmem %llx\n",
            context->Hw.Session.shmem_address);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcEvtD0Exit(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE TargetState
    )
{
    PAPPLE_SMC_DEVICE_CONTEXT context = AppleSmcGetContext(Device);

    UNREFERENCED_PARAMETER(TargetState);
    AppleSmcHwStop(&context->Hw);
    return STATUS_SUCCESS;
}

VOID
AppleSmcEvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode
    )
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PAPPLE_SMC_DEVICE_CONTEXT context = AppleSmcGetContext(device);
    size_t bytes = 0;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    switch (IoControlCode) {
    case IOCTL_APPLE_SMC_GET_STATUS: {
        PAPPLE_SMC_STATUS_OUT out;

        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                                (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;
        RtlZeroMemory(out, sizeof(*out));
        out->SessionUp = AppleSmcHwIsUp(&context->Hw) ? 1u : 0u;
        out->Crashed = context->Hw.Session.crashed ? 1u : 0u;
        out->ShmemAddress = context->Hw.Session.shmem_address;
        out->NotificationCount = context->Hw.Session.notification_count;
        out->LastNotification = context->Hw.Session.last_notification;
        out->LastResultCode = context->Hw.Session.last_result_code;
        bytes = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_APPLE_SMC_READ_KEY: {
        PAPPLE_SMC_READ_KEY_IN in;
        PAPPLE_SMC_READ_KEY_OUT out;
        UINT32 key;
        UINT32 size;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in),
                                               (PVOID *)&in, NULL);
        if (!NT_SUCCESS(status))
            break;
        size = in->Size;
        key = ntasi_smc_key_encode((const char *)in->Key);
        if (size == 0u || size > APPLE_SMC_MAX_READ) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                                (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;
        RtlZeroMemory(out, sizeof(*out));
        status = AppleSmcHwRead(
            &context->Hw, key, (UCHAR)size, out->Data);
        if (!NT_SUCCESS(status))
            break;
        out->Size = size;
        bytes = sizeof(*out);
        break;
    }

    case IOCTL_APPLE_SMC_GET_KEY_INFO: {
        PAPPLE_SMC_KEY_INFO_IN in;
        PAPPLE_SMC_KEY_INFO_OUT out;
        struct ntasi_smc_key_info info;
        UINT32 key;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in),
                                               (PVOID *)&in, NULL);
        if (!NT_SUCCESS(status))
            break;
        key = ntasi_smc_key_encode((const char *)in->Key);
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                                (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;
        status = AppleSmcHwGetKeyInfo(&context->Hw, key, &info);
        if (!NT_SUCCESS(status))
            break;
        RtlZeroMemory(out, sizeof(*out));
        out->Size = info.size;
        ntasi_smc_key_decode(info.type_code, (char *)out->TypeCode);
        out->Flags = info.flags;
        bytes = sizeof(*out);
        break;
    }

    case IOCTL_APPLE_SMC_GET_KEY_BY_INDEX: {
        PAPPLE_SMC_KEY_BY_INDEX_IN in;
        PAPPLE_SMC_KEY_BY_INDEX_OUT out;
        UINT32 index;
        uint32_t key;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in),
                                               (PVOID *)&in, NULL);
        if (!NT_SUCCESS(status))
            break;
        index = in->Index;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                                (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;
        status = AppleSmcHwGetKeyByIndex(&context->Hw, index, &key);
        if (!NT_SUCCESS(status))
            break;
        ntasi_smc_key_decode(key, (char *)out->Key);
        bytes = sizeof(*out);
        break;
    }

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, bytes);
}
