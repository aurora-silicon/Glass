/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>

#include "../AppleSmc/AppleSmcIoctl.h"
#include "../../common/smc/AppleSmcClient.h"

/*
 * The battery driver's transport to the SMC.
 *
 * WHY THIS IS AN IOCTL AND NOT AN MMIO MAPPING.  The SMC ASC mailbox has
 * exactly one owner.  \_SB.SMCG (ACPI\NTAS0052) claims the ASC block and the
 * coprocessor SRAM as exclusive _CRS ranges and AppleSmcGpio.sys drives them
 * for the MTP trackpad reset lines.  \_SB.BAT0 (ACPI\NTAS0053) therefore
 * publishes an EMPTY _CRS on purpose: a second claimant on either window would
 * be CM_PROB_NORMAL_CONFLICT (Code 12) on one of the two devnodes, and a
 * second RTKit client on one mailbox would corrupt both sessions.
 *
 * KMDF QueryInterface travels down a device stack, not across, so it cannot
 * reach a sibling devnode.  What can is the device interface: AppleSmcGpio
 * publishes GUID_DEVINTERFACE_APPLE_SMC, this module opens it by GUID and
 * sends IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION, which GpioClx dispatches to
 * that miniport's CLIENT_ControllerSpecificFunction.  The functions reachable
 * that way are GET_STATUS, GET_KEY_INFO and READ_KEY -- there is no write.
 *
 * PASSIVE_LEVEL only.  Every call here blocks on a bounded mailbox poll in
 * the owning driver, so this module is only ever called from the battery
 * driver's own polling thread.
 */

typedef struct _APPLE_SMC_BATTERY_LINK {
    APPLE_SMC_CLIENT Client; /* Windows may close it (AppleSmcClient.h) */
    /* Diagnostics, mirrored from the last GET_STATUS. */
    UINT32 SessionUp;
    UINT32 Crashed;
    UINT64 ShmemAddress;
    UINT32 LastResultCode;
    /* Consecutive failures since the last success; the caller uses this to
     * decide when to tear the link down and look for the interface again. */
    UINT32 ConsecutiveFailures;
    /*
     * Kept for AppleSmcBatteryTelemetry.h.  Each is the REAL status the call
     * below returned, recorded where it was produced: the poll loop swallows
     * every one of them (it must -- a missing transport early in boot is
     * normal and recoverable), so after the fact they exist nowhere else.
     * STATUS_DEVICE_DOES_NOT_EXIST in LastOpenStatus specifically means
     * AppleSmcGpio.sys never published GUID_DEVINTERFACE_APPLE_SMC.
     */
    NTSTATUS LastOpenStatus;
    NTSTATUS LastQueryStatus;
    NTSTATUS LastKeyInfoStatus;
    NTSTATUS LastReadKeyStatus;
    UINT32 OpenCount;
    /* Incremented on every link open/close or observed SMC session bounce
     * (SessionUp drop, crash, or ShmemAddress change) to invalidate cached
     * GET_KEY_INFO widths. */
    UINT32 SessionEpoch;
    UINT32 PrevSessionUp;
    UINT64 CachedShmemAddress;
} APPLE_SMC_BATTERY_LINK, *PAPPLE_SMC_BATTERY_LINK;

_IRQL_requires_(PASSIVE_LEVEL)
VOID
AppleSmcBatteryLinkInit(
    _Out_ PAPPLE_SMC_BATTERY_LINK Link
    );

/*
 * Find and open the SMC device interface.  Idempotent for an already-open
 * link.  Returns STATUS_DEVICE_DOES_NOT_EXIST when no driver publishes the
 * interface, which on this platform means AppleSmcGpio has not started -- a
 * normal, recoverable state early in boot, not an error to be loud about.
 */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
AppleSmcBatteryLinkOpen(
    _Inout_ PAPPLE_SMC_BATTERY_LINK Link
    );

BOOLEAN
AppleSmcBatteryLinkIsOpen(
    _In_ const APPLE_SMC_BATTERY_LINK *Link
    );

/* After failures: the next open starts afresh. */
_IRQL_requires_(PASSIVE_LEVEL)
VOID
AppleSmcBatteryLinkDrop(
    _Inout_ PAPPLE_SMC_BATTERY_LINK Link
    );

/* The polling thread has ended. */
_IRQL_requires_(PASSIVE_LEVEL)
VOID
AppleSmcBatteryLinkClose(
    _Inout_ PAPPLE_SMC_BATTERY_LINK Link
    );

/* Refresh the cached session diagnostics. */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
AppleSmcBatteryLinkQueryStatus(
    _Inout_ PAPPLE_SMC_BATTERY_LINK Link
    );

/*
 * The firmware's own width and type for a key.  The battery decoder refuses
 * any payload whose width is not the one that key has always had, so the
 * driver must learn widths from the SMC instead of assuming them.
 */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
AppleSmcBatteryLinkGetKeyInfo(
    _Inout_ PAPPLE_SMC_BATTERY_LINK Link,
    _In_reads_(4) const UCHAR *Key,
    _Out_ PUCHAR SizeOut
    );

/*
 * Read one key.  `Size` must be 1..APPLE_SMCGPIO_DIAG_MAX_READ and should be
 * the width GetKeyInfo reported.
 */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
AppleSmcBatteryLinkReadKey(
    _Inout_ PAPPLE_SMC_BATTERY_LINK Link,
    _In_reads_(4) const UCHAR *Key,
    _In_ UCHAR Size,
    _Out_writes_bytes_(Size) PUCHAR Out
    );
