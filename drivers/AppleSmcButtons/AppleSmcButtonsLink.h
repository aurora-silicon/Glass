/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#pragma once

#include <ntddk.h>
#include <wdf.h>

#include "AppleSmcButtonsCore.h"
#include "../AppleSmc/AppleSmcIoctl.h"         /* GUID_DEVINTERFACE_APPLE_SMC */
#include "../../common/smc/AppleSmcClient.h"   /* APPLE_SMC_CLIENT + DIAG_*   */

/*
 * The button driver's transport to the SMC.
 *
 * WHY AN IOCTL AND NOT AN MMIO MAPPING.  The SMC ASC mailbox has exactly one
 * owner.  \_SB.SMCG (ACPI\NTAS0052, AppleSmcGpio) -- or the diagnostic
 * \_SB.SMC0 (ACPI\NTAS0032, AppleSmc) when that profile is built -- claims the
 * ASC block and the coprocessor SRAM as exclusive _CRS ranges and runs the
 * single RTKit session.  A second RTKit client on that one mailbox would
 * corrupt both sessions.  This
 * devnode (ACPI\NTAS0054) therefore publishes an EMPTY _CRS and reaches the
 * SMC only through the owner's GUID_DEVINTERFACE_APPLE_SMC device interface --
 * exactly the pattern drivers/AppleSmcBattery uses.
 *
 * WHICH IOCTLS.  This link speaks the SHIPPING AppleSmcGpio (NTAS0052) owner's
 * read-only diagnostic surface -- the identical transport AppleSmcBattery uses
 * and the ONLY one that carries a byte on the shipping profile.  It is
 * IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION carrying an APPLE_SMCGPIO_DIAG_IN
 * with function APPLE_SMCGPIO_DIAG_GET_STATUS (session/notification counters)
 * or APPLE_SMCGPIO_DIAG_READ_KEY ("bHLD", the u32 power-button-held key).
 * AppleSmcGpio serves this ahead of GpioClx via a WDM DEVICE_CONTROL
 * preprocess, so a device-interface handle -- the only handle this empty-_CRS
 * devnode can obtain -- reaches the miniport (see AppleSmcGpio.c).  Reading
 * bHLD each poll both (a) gives the authoritative current pressed state and
 * (b) forces an SMC command round-trip, which drains any button/lid
 * NOTIFICATION the SMC has queued on the mailbox.
 *
 * (The earlier legacy AppleSmc/NTAS0032 surface -- IOCTL_APPLE_SMC_READ_KEY --
 * exists only in the diagnostic profile and is NOT served by the shipping
 * AppleSmcGpio owner, so polling it there failed every tick and the button did
 * nothing.  That was the whole bug.)
 *
 * PASSIVE_LEVEL only.  Every call blocks on a bounded mailbox poll in the
 * owning driver, so this module runs only on the button driver's poll thread.
 */

typedef struct _APPLE_SMC_BUTTONS_LINK {
    APPLE_SMC_CLIENT Client; /* Windows may close it (AppleSmcClient.h) */

    /* Mirrored from the last GET_STATUS. */
    UINT32 SessionUp;
    UINT32 Crashed;
    UINT32 NotificationCount;
    UINT32 LastNotification;

    UINT32 ConsecutiveFailures;
    UINT32 OpenCount;

    /* Firmware width and presence of "bHLD" and "MSLD", learned once per
     * link lifetime via GET_KEY_INFO.  Only genuine key-not-found marks a key
     * absent; transient transport errors leave state UNKNOWN so the next tick
     * retries without poisoning. */
    UCHAR PowerKeyWidth;
    UCHAR LidKeyWidth;
    enum ntasi_smcbtn_key_probe PowerKeyState;
    enum ntasi_smcbtn_key_probe LidKeyState;
    BOOLEAN PowerKeyMissing;
    BOOLEAN LidKeyMissing;

    /* Real statuses, recorded where produced (the poll loop swallows them). */
    NTSTATUS LastOpenStatus;
    NTSTATUS LastStatusStatus;
    NTSTATUS LastReadKeyStatus;
    NTSTATUS LastLidKeyStatus;
} APPLE_SMC_BUTTONS_LINK, *PAPPLE_SMC_BUTTONS_LINK;

_IRQL_requires_(PASSIVE_LEVEL)
VOID
AppleSmcButtonsLinkInit(
    _Out_ PAPPLE_SMC_BUTTONS_LINK Link
    );

/*
 * Find and open the SMC device interface.  Idempotent for an already-open
 * link.  Returns STATUS_DEVICE_DOES_NOT_EXIST when no driver publishes the
 * interface -- normal and recoverable early in boot.
 */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
AppleSmcButtonsLinkOpen(
    _Inout_ PAPPLE_SMC_BUTTONS_LINK Link
    );

BOOLEAN
AppleSmcButtonsLinkIsOpen(
    _In_ const APPLE_SMC_BUTTONS_LINK *Link
    );

/* After a failure: the next open starts afresh and learns the key widths again. */
_IRQL_requires_(PASSIVE_LEVEL)
VOID
AppleSmcButtonsLinkDrop(
    _Inout_ PAPPLE_SMC_BUTTONS_LINK Link
    );

/* The polling thread has ended. */
_IRQL_requires_(PASSIVE_LEVEL)
VOID
AppleSmcButtonsLinkClose(
    _Inout_ PAPPLE_SMC_BUTTONS_LINK Link
    );

/* Refresh cached session diagnostics (notification_count / last_notification). */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
AppleSmcButtonsLinkQueryStatus(
    _Inout_ PAPPLE_SMC_BUTTONS_LINK Link
    );

/*
 * Read the "bHLD" power-button-held key (u32).  On success *DownOut is TRUE
 * iff the button is currently held (bit 0).  This is the authoritative poll
 * path and also drains queued notifications.
 */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
AppleSmcButtonsLinkReadPowerHeld(
    _Inout_ PAPPLE_SMC_BUTTONS_LINK Link,
    _Out_ PBOOLEAN DownOut
    );

/*
 * Read the "MSLD" lid-closed key (u8; non-zero == closed, 0 == open, per
 * Asahi Linux macsmc-input.c).
 */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
AppleSmcButtonsLinkReadLidClosed(
    _Inout_ PAPPLE_SMC_BUTTONS_LINK Link,
    _Out_ PBOOLEAN ClosedOut
    );
