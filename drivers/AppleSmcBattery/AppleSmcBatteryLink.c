/* SPDX-License-Identifier: MIT */

#include "AppleSmcBatteryLink.h"
#include "AppleSmcBatteryPlan.h"

#define APPLE_SMC_BATTERY_LINK_TAG 'LbSA'

#ifndef APPLE_SMC_BATTERY_ENABLE_DIAGNOSTICS
#define APPLE_SMC_BATTERY_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_SMC_BATTERY_ENABLE_DIAGNOSTICS
#define LINK_LOG(_level, _format, ...)                                      \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                               \
               "AppleSmcBattery: " _format, __VA_ARGS__))
#else
#define LINK_LOG(_level, _format, ...) do { } while (0)
#endif

VOID
AppleSmcBatteryLinkInit(
    PAPPLE_SMC_BATTERY_LINK Link
    )
{
    RtlZeroMemory(Link, sizeof(*Link));
    AppleSmcClientInit(&Link->Client);
}

BOOLEAN
AppleSmcBatteryLinkIsOpen(
    const APPLE_SMC_BATTERY_LINK *Link
    )
{
    return AppleSmcClientIsOpen(&Link->Client);
}

VOID
AppleSmcBatteryLinkDrop(
    PAPPLE_SMC_BATTERY_LINK Link
    )
{
    AppleSmcClientDrop(&Link->Client);
    Link->SessionUp = 0;
    Link->PrevSessionUp = 0;
    Link->CachedShmemAddress = 0;
    Link->SessionEpoch++;
}

VOID
AppleSmcBatteryLinkClose(
    PAPPLE_SMC_BATTERY_LINK Link
    )
{
    AppleSmcBatteryLinkDrop(Link);
    AppleSmcClientClose(&Link->Client);
}

NTSTATUS
AppleSmcBatteryLinkOpen(
    PAPPLE_SMC_BATTERY_LINK Link
    )
{
    NTSTATUS status;

    PAGED_CODE();

    if (AppleSmcBatteryLinkIsOpen(Link))
        return STATUS_SUCCESS;

    /* FILE_READ_DATA only: the battery driver never needs write access. */
    status = AppleSmcClientOpen(&Link->Client,
                                WdfDriverWdmGetDriverObject(WdfGetDriver()),
                                FILE_READ_DATA);
    if (!NT_SUCCESS(status)) {
        Link->LastOpenStatus = status;
        return status;
    }

    Link->ConsecutiveFailures = 0;
    Link->LastOpenStatus = STATUS_SUCCESS;
    Link->PrevSessionUp = 0;
    Link->CachedShmemAddress = 0;
    Link->SessionEpoch++;
    if (Link->OpenCount != MAXULONG)
        Link->OpenCount++;
    LINK_LOG(DPFLTR_INFO_LEVEL, "SMC interface opened\n");
    return STATUS_SUCCESS;
}

/*
 * One controller-specific-function round trip.  METHOD_BUFFERED, so the I/O
 * manager copies both buffers and neither pointer escapes this frame.
 */
static NTSTATUS
AppleSmcBatteryLinkCall(
    PAPPLE_SMC_BATTERY_LINK Link,
    PAPPLE_SMCGPIO_DIAG_IN In,
    PAPPLE_SMCGPIO_DIAG_OUT Out
    )
{
    NTSTATUS status;

    PAGED_CODE();

    status = AppleSmcClientCall(&Link->Client, In, Out,
                                APPLE_SMC_CLIENT_IOCTL_TIMEOUT_MS);

    if (NT_SUCCESS(status)) {
        Link->SessionUp = Out->SessionUp;
        Link->Crashed = Out->Crashed;
        Link->ShmemAddress = Out->ShmemAddress;
        Link->LastResultCode = Out->LastResultCode;
        (void)ntasi_smc_battery_link_record_call_status(
            &Link->ConsecutiveFailures, (int32_t)status);

        /* Detect an underlying SMC session bounce (SessionUp drop, crash, or
         * fresh RTKit shared-memory address) and advance SessionEpoch so
         * cached GET_KEY_INFO widths are re-verified against the new session. */
        if (Out->SessionUp == 0u || Out->Crashed != 0u) {
            if (Link->PrevSessionUp != 0u || Link->CachedShmemAddress != 0u) {
                Link->SessionEpoch++;
                Link->PrevSessionUp = 0u;
                Link->CachedShmemAddress = 0u;
            }
        } else {
            if ((Link->PrevSessionUp == 0u && Link->CachedShmemAddress != 0u) ||
                (Link->CachedShmemAddress != 0u && Out->ShmemAddress != 0u &&
                 Out->ShmemAddress != Link->CachedShmemAddress)) {
                Link->SessionEpoch++;
            }
            Link->PrevSessionUp = 1u;
            if (Out->ShmemAddress != 0u)
                Link->CachedShmemAddress = Out->ShmemAddress;
        }
    } else {
        (void)ntasi_smc_battery_link_record_call_status(
            &Link->ConsecutiveFailures, (int32_t)status);
        /*
         * STATUS_REVISION_MISMATCH means the installed AppleSmcGpio.sys
         * predates the diagnostic surface this driver was built against.
         * That is exactly the fail-closed outcome we want -- no battery
         * rather than a battery decoded through a contract neither side
         * agrees on -- but it must be legible in a log.
         */
        if (status == STATUS_REVISION_MISMATCH) {
            LINK_LOG(DPFLTR_ERROR_LEVEL,
                     "SMC diagnostic surface version %u refused; the "
                     "installed AppleSmcGpio.sys is older than this driver\n",
                     APPLE_SMCGPIO_DIAG_VERSION);
        }
        /*
         * STATUS_INVALID_DEVICE_REQUEST here is NOT AppleSmcGpio refusing:
         * its handler never returns that status for a well-formed
         * version-%u call.  It is GpioClx declining to route the IOCTL at
         * all.  Measured on J414s (msgpioclx 26100 ARM64): the class
         * extension dispatches controller-specific functions to the
         * miniport only for resource-hub CONNECTION handles; on a handle
         * opened through the device interface -- the only handle this
         * driver can obtain -- it completes every function with this status
         * and the miniport never runs.  No retry, reopen or battery-side
         * change can clear it; the diagnostic surface has to be served
         * before GpioClx's queues, which is an AppleSmcGpio-side change.
         * See ntasi_smc_battery_link_classify() for the full argument.
         */
        if (status == STATUS_INVALID_DEVICE_REQUEST) {
            LINK_LOG(DPFLTR_ERROR_LEVEL,
                     "SMC diagnostic surface unroutable: GpioClx refused "
                     "IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION on the "
                     "interface handle (v%u call never reached "
                     "AppleSmcGpio)\n",
                     APPLE_SMCGPIO_DIAG_VERSION);
        }
    }
    return status;
}

NTSTATUS
AppleSmcBatteryLinkQueryStatus(
    PAPPLE_SMC_BATTERY_LINK Link
    )
{
    APPLE_SMCGPIO_DIAG_IN in;
    APPLE_SMCGPIO_DIAG_OUT out;

    RtlZeroMemory(&in, sizeof(in));
    in.Function = APPLE_SMCGPIO_DIAG_GET_STATUS;
    Link->LastQueryStatus = AppleSmcBatteryLinkCall(Link, &in, &out);
    return Link->LastQueryStatus;
}

NTSTATUS
AppleSmcBatteryLinkGetKeyInfo(
    PAPPLE_SMC_BATTERY_LINK Link,
    const UCHAR *Key,
    PUCHAR SizeOut
    )
{
    APPLE_SMCGPIO_DIAG_IN in;
    APPLE_SMCGPIO_DIAG_OUT out;
    NTSTATUS status;

    *SizeOut = 0;
    RtlZeroMemory(&in, sizeof(in));
    in.Function = APPLE_SMCGPIO_DIAG_GET_KEY_INFO;
    RtlCopyMemory(in.Key, Key, 4);

    status = AppleSmcBatteryLinkCall(Link, &in, &out);
    if (!NT_SUCCESS(status)) {
        Link->LastKeyInfoStatus = status;
        return status;
    }

    /*
     * A width the diagnostic read path cannot carry is refused here rather
     * than silently truncated at the read.  Nothing in the battery catalogue
     * is wider than 8 bytes, so this can only fire on a firmware that changed
     * a key's meaning.
     */
    if (out.KeySize == 0 || out.KeySize > APPLE_SMCGPIO_DIAG_MAX_READ) {
        Link->LastKeyInfoStatus = STATUS_INVALID_DEVICE_STATE;
        return STATUS_INVALID_DEVICE_STATE;
    }

    *SizeOut = (UCHAR)out.KeySize;
    Link->LastKeyInfoStatus = STATUS_SUCCESS;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcBatteryLinkReadKey(
    PAPPLE_SMC_BATTERY_LINK Link,
    const UCHAR *Key,
    UCHAR Size,
    PUCHAR Out
    )
{
    APPLE_SMCGPIO_DIAG_IN in;
    APPLE_SMCGPIO_DIAG_OUT out;
    NTSTATUS status;

    if (Size == 0 || Size > APPLE_SMCGPIO_DIAG_MAX_READ) {
        Link->LastReadKeyStatus = STATUS_INVALID_PARAMETER;
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(&in, sizeof(in));
    in.Function = APPLE_SMCGPIO_DIAG_READ_KEY;
    RtlCopyMemory(in.Key, Key, 4);
    in.Size = Size;

    status = AppleSmcBatteryLinkCall(Link, &in, &out);
    if (!NT_SUCCESS(status)) {
        Link->LastReadKeyStatus = status;
        return status;
    }

    /* The owning driver reports what it actually read; a short answer is a
     * different value, not a partial one. */
    if (out.Size != Size) {
        Link->LastReadKeyStatus = STATUS_INVALID_DEVICE_STATE;
        return STATUS_INVALID_DEVICE_STATE;
    }

    RtlCopyMemory(Out, out.Data, Size);
    Link->LastReadKeyStatus = STATUS_SUCCESS;
    return STATUS_SUCCESS;
}
