/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

#include "AppleSmcButtonsLink.h"
#include "AppleSmcButtonsCore.h"

#ifndef APPLE_SMC_BUTTONS_ENABLE_DIAGNOSTICS
#define APPLE_SMC_BUTTONS_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_SMC_BUTTONS_ENABLE_DIAGNOSTICS
#define LINK_LOG(_level, _format, ...)                                      \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                               \
               "AppleSmcButtons: " _format, __VA_ARGS__))
#else
#define LINK_LOG(_level, _format, ...) do { } while (0)
#endif

VOID
AppleSmcButtonsLinkInit(
    PAPPLE_SMC_BUTTONS_LINK Link
    )
{
    RtlZeroMemory(Link, sizeof(*Link));
    AppleSmcClientInit(&Link->Client);
}

BOOLEAN
AppleSmcButtonsLinkIsOpen(
    const APPLE_SMC_BUTTONS_LINK *Link
    )
{
    return AppleSmcClientIsOpen(&Link->Client);
}

VOID
AppleSmcButtonsLinkDrop(
    PAPPLE_SMC_BUTTONS_LINK Link
    )
{
    AppleSmcClientDrop(&Link->Client);
    Link->SessionUp = 0;
    /* A re-open may land on a different owner; re-learn the key widths. */
    Link->PowerKeyWidth = 0;
    Link->LidKeyWidth = 0;
    Link->PowerKeyState = NTASI_SMCBTN_KEY_UNKNOWN;
    Link->LidKeyState = NTASI_SMCBTN_KEY_UNKNOWN;
    Link->PowerKeyMissing = FALSE;
    Link->LidKeyMissing = FALSE;
}

VOID
AppleSmcButtonsLinkClose(
    PAPPLE_SMC_BUTTONS_LINK Link
    )
{
    AppleSmcButtonsLinkDrop(Link);
    AppleSmcClientClose(&Link->Client);
}

NTSTATUS
AppleSmcButtonsLinkOpen(
    PAPPLE_SMC_BUTTONS_LINK Link
    )
{
    NTSTATUS status;

    PAGED_CODE();

    if (AppleSmcButtonsLinkIsOpen(Link))
        return STATUS_SUCCESS;

    AppleSmcButtonsLinkDrop(Link); /* Windows may have closed it, not we */
    status = AppleSmcClientOpen(&Link->Client,
                                WdfDriverWdmGetDriverObject(WdfGetDriver()),
                                FILE_READ_DATA);
    if (!NT_SUCCESS(status)) {
        Link->LastOpenStatus = status;
        return status;
    }

    Link->ConsecutiveFailures = 0;
    Link->LastOpenStatus = STATUS_SUCCESS;
    if (Link->OpenCount != MAXULONG)
        Link->OpenCount++;
    LINK_LOG(DPFLTR_INFO_LEVEL, "SMC interface opened\n");
    return STATUS_SUCCESS;
}

/*
 * One diagnostic-surface round-trip on the AppleSmcGpio owner.  Mirrors the
 * session counters on success and folds in the consecutive-failure bookkeeping,
 * exactly as AppleSmcBatteryLinkCall does.
 */
static NTSTATUS
AppleSmcButtonsLinkCall(
    PAPPLE_SMC_BUTTONS_LINK Link,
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
        Link->NotificationCount = Out->NotificationCount;
        Link->LastNotification = Out->LastResultCode;
        Link->ConsecutiveFailures = 0;
    } else if (Link->ConsecutiveFailures != MAXULONG) {
        Link->ConsecutiveFailures++;
    }
    return status;
}

NTSTATUS
AppleSmcButtonsLinkQueryStatus(
    PAPPLE_SMC_BUTTONS_LINK Link
    )
{
    APPLE_SMCGPIO_DIAG_IN in;
    APPLE_SMCGPIO_DIAG_OUT out;

    PAGED_CODE();

    RtlZeroMemory(&in, sizeof(in));
    in.Function = APPLE_SMCGPIO_DIAG_GET_STATUS;
    Link->LastStatusStatus = AppleSmcButtonsLinkCall(Link, &in, &out);
    return Link->LastStatusStatus;
}

/*
 * Classify a GET_KEY_INFO failure status.  AppleSmcGpio maps a live SMC
 * command rejection (NTASI_SMC_SESSION_ERR_COMMAND, e.g. 0x84 key-not-found)
 * exclusively to STATUS_UNSUCCESSFUL, while every transport, session, timeout,
 * crash, protocol, or unpublished-controller error maps to a distinct status
 * (STATUS_DEVICE_NOT_READY, STATUS_IO_TIMEOUT, STATUS_IO_DEVICE_ERROR,
 * STATUS_DEVICE_HARDWARE_ERROR, STATUS_INVALID_DEVICE_REQUEST, etc.).
 */
static BOOLEAN
AppleSmcButtonsStatusIsKeyNotFound(
    NTSTATUS Status
    )
{
    return (Status == STATUS_OBJECT_NAME_NOT_FOUND ||
            Status == STATUS_NOT_FOUND ||
            Status == STATUS_UNSUCCESSFUL) ? TRUE : FALSE;
}

/* Learn the firmware's width for "bHLD" once and cache it.  A key whose width
 * we cannot carry is refused rather than truncated.  Genuine key absence is
 * cached for the link lifetime; transient transport errors are never cached. */
static NTSTATUS
AppleSmcButtonsLinkLearnPowerWidth(
    PAPPLE_SMC_BUTTONS_LINK Link
    )
{
    static const UCHAR key[4] = NTASI_SMCBTN_KEY_POWER; /* "bHLD" */
    APPLE_SMCGPIO_DIAG_IN in;
    APPLE_SMCGPIO_DIAG_OUT out;
    NTSTATUS status;

    if (Link->PowerKeyWidth != 0)
        return STATUS_SUCCESS;
    if (Link->PowerKeyState == NTASI_SMCBTN_KEY_ABSENT)
        return STATUS_OBJECT_NAME_NOT_FOUND;

    RtlZeroMemory(&in, sizeof(in));
    in.Function = APPLE_SMCGPIO_DIAG_GET_KEY_INFO;
    RtlCopyMemory(in.Key, key, 4);

    status = AppleSmcButtonsLinkCall(Link, &in, &out);
    if (!NT_SUCCESS(status)) {
        if (AppleSmcButtonsStatusIsKeyNotFound(status)) {
            ntasi_smcbtn_key_probe_update(&Link->PowerKeyState,
                                          NTASI_SMCBTN_PROBE_NOT_FOUND);
            Link->PowerKeyMissing =
                (Link->PowerKeyState == NTASI_SMCBTN_KEY_ABSENT) ? TRUE : FALSE;
            LINK_LOG(DPFLTR_INFO_LEVEL,
                     "bHLD key absent on this Mac; disabling power-button polling\n");
            return STATUS_OBJECT_NAME_NOT_FOUND;
        }
        ntasi_smcbtn_key_probe_update(&Link->PowerKeyState,
                                      NTASI_SMCBTN_PROBE_TRANSIENT_ERR);
        return status;
    }
    if (out.KeySize == 0 || out.KeySize > APPLE_SMCGPIO_DIAG_MAX_READ) {
        ntasi_smcbtn_key_probe_update(&Link->PowerKeyState,
                                      NTASI_SMCBTN_PROBE_BAD_WIDTH);
        return STATUS_INVALID_DEVICE_STATE;
    }

    Link->PowerKeyWidth = (UCHAR)out.KeySize;
    ntasi_smcbtn_key_probe_update(&Link->PowerKeyState, NTASI_SMCBTN_PROBE_OK);
    Link->PowerKeyMissing = FALSE;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcButtonsLinkReadPowerHeld(
    PAPPLE_SMC_BUTTONS_LINK Link,
    PBOOLEAN DownOut
    )
{
    static const UCHAR key[4] = NTASI_SMCBTN_KEY_POWER; /* "bHLD" */
    APPLE_SMCGPIO_DIAG_IN in;
    APPLE_SMCGPIO_DIAG_OUT out;
    NTSTATUS status;
    UINT32 value;

    PAGED_CODE();

    *DownOut = FALSE;
    if (!AppleSmcButtonsLinkIsOpen(Link))
        return STATUS_DEVICE_NOT_READY;

    status = AppleSmcButtonsLinkLearnPowerWidth(Link);
    if (!NT_SUCCESS(status)) {
        Link->LastReadKeyStatus = status;
        return status;
    }

    RtlZeroMemory(&in, sizeof(in));
    in.Function = APPLE_SMCGPIO_DIAG_READ_KEY;
    RtlCopyMemory(in.Key, key, 4);
    in.Size = Link->PowerKeyWidth;

    status = AppleSmcButtonsLinkCall(Link, &in, &out);
    Link->LastReadKeyStatus = status;
    if (!NT_SUCCESS(status))
        return status;
    if (out.Size != Link->PowerKeyWidth) {
        Link->LastReadKeyStatus = STATUS_INVALID_DEVICE_STATE;
        return STATUS_INVALID_DEVICE_STATE;
    }

    /*
     * bHLD is a little-endian integer; only bit 0 is the "held" flag, which
     * lives in the low byte regardless of the key's width.  Assemble whatever
     * width the firmware gave us for the decoder, which masks bit 0.
     */
    value = 0;
    for (UCHAR i = 0; i < Link->PowerKeyWidth && i < 4; i++)
        value |= (UINT32)out.Data[i] << (8u * i);
    *DownOut = ntasi_smcbtn_bhld_is_down(value) ? TRUE : FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleSmcButtonsLinkLearnLidWidth(
    PAPPLE_SMC_BUTTONS_LINK Link
    )
{
    static const UCHAR key[4] = NTASI_SMCBTN_KEY_LID; /* "MSLD" */
    APPLE_SMCGPIO_DIAG_IN in;
    APPLE_SMCGPIO_DIAG_OUT out;
    NTSTATUS status;

    if (Link->LidKeyWidth != 0)
        return STATUS_SUCCESS;
    if (Link->LidKeyState == NTASI_SMCBTN_KEY_ABSENT)
        return STATUS_OBJECT_NAME_NOT_FOUND;

    RtlZeroMemory(&in, sizeof(in));
    in.Function = APPLE_SMCGPIO_DIAG_GET_KEY_INFO;
    RtlCopyMemory(in.Key, key, 4);

    status = AppleSmcButtonsLinkCall(Link, &in, &out);
    if (!NT_SUCCESS(status)) {
        if (AppleSmcButtonsStatusIsKeyNotFound(status)) {
            ntasi_smcbtn_key_probe_update(&Link->LidKeyState,
                                          NTASI_SMCBTN_PROBE_NOT_FOUND);
            Link->LidKeyMissing =
                (Link->LidKeyState == NTASI_SMCBTN_KEY_ABSENT) ? TRUE : FALSE;
            LINK_LOG(DPFLTR_INFO_LEVEL,
                     "MSLD key absent on this Mac; disabling lid polling\n");
            return STATUS_OBJECT_NAME_NOT_FOUND;
        }
        ntasi_smcbtn_key_probe_update(&Link->LidKeyState,
                                      NTASI_SMCBTN_PROBE_TRANSIENT_ERR);
        return status;
    }
    if (out.KeySize == 0 || out.KeySize > APPLE_SMCGPIO_DIAG_MAX_READ) {
        ntasi_smcbtn_key_probe_update(&Link->LidKeyState,
                                      NTASI_SMCBTN_PROBE_BAD_WIDTH);
        return STATUS_INVALID_DEVICE_STATE;
    }

    Link->LidKeyWidth = (UCHAR)out.KeySize;
    ntasi_smcbtn_key_probe_update(&Link->LidKeyState, NTASI_SMCBTN_PROBE_OK);
    Link->LidKeyMissing = FALSE;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcButtonsLinkReadLidClosed(
    PAPPLE_SMC_BUTTONS_LINK Link,
    PBOOLEAN ClosedOut
    )
{
    static const UCHAR key[4] = NTASI_SMCBTN_KEY_LID; /* "MSLD" */
    APPLE_SMCGPIO_DIAG_IN in;
    APPLE_SMCGPIO_DIAG_OUT out;
    NTSTATUS status;
    UINT32 value;

    PAGED_CODE();

    *ClosedOut = FALSE;
    if (!AppleSmcButtonsLinkIsOpen(Link))
        return STATUS_DEVICE_NOT_READY;

    status = AppleSmcButtonsLinkLearnLidWidth(Link);
    if (!NT_SUCCESS(status)) {
        Link->LastLidKeyStatus = status;
        return status;
    }

    RtlZeroMemory(&in, sizeof(in));
    in.Function = APPLE_SMCGPIO_DIAG_READ_KEY;
    RtlCopyMemory(in.Key, key, 4);
    in.Size = Link->LidKeyWidth;

    status = AppleSmcButtonsLinkCall(Link, &in, &out);
    Link->LastLidKeyStatus = status;
    if (!NT_SUCCESS(status))
        return status;
    if (out.Size != Link->LidKeyWidth) {
        Link->LastLidKeyStatus = STATUS_INVALID_DEVICE_STATE;
        return STATUS_INVALID_DEVICE_STATE;
    }

    value = 0;
    for (UCHAR i = 0; i < Link->LidKeyWidth && i < 4; i++)
        value |= (UINT32)out.Data[i] << (8u * i);
    /* macsmc-input.c: MSLD non-zero == lid closed, 0 == lid open. */
    *ClosedOut = (value != 0u) ? TRUE : FALSE;
    return STATUS_SUCCESS;
}
