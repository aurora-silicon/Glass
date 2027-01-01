/* SPDX-License-Identifier: MIT */
#ifndef APPLE_DISPLAY_DIRECT_PLATFORM_H
#define APPLE_DISPLAY_DIRECT_PLATFORM_H

#include <ntddk.h>
#include "AppleDisplayDirectCore.h"

/*
 * J813 StartDevice stage 1: the read-only DCP probe.
 *
 * Returns with *Handled = FALSE (and STATUS_SUCCESS) when the translated
 * resources are not the exact ACPI\AURA8180 set; the caller then continues
 * with its normal J414s path. With *Handled = TRUE the caller must return the
 * status unchanged from StartDevice, BEFORE DxgkCbAcquirePostDisplayOwnership:
 * it is always a failure, so BasicDisplay keeps the panel.
 *
 * Armed only by REG_DWORD Parameters\DcpProbeArm = 'D13P' (0x44313350)
 * in the driver key; the value is deleted before any MMIO, so each arm runs
 * the probe once. The record is REG_BINARY AppleDisplayDirectProbeV1 in the
 * device key, written armed or not.
 *
 * In AppleDisplay.sys (APPLE_DISPLAY_DIRECT_SESSION) REG_DWORD
 * Parameters\DcpSessionArm = 'D13B' (0x44313342, gate 5b), 'D13C'
 * (0x44313343, gate 5c) or 'D13D' (0x44313344, gate 5d: 5c, then blank,
 * hold and restore) runs the probe and then, if it is clean, the DCP
 * session gate (AppleDisplayDirectSessionPlatform.h), which writes
 * AppleDisplayDirectSessionV1. Both arms are consumed; StartDevice still fails.
 * 'D13G' (0x44313347, gate 6) instead starts the panel owner and, if it is
 * up, returns *Handled = FALSE so StartDevice continues on the POST-only
 * path and AppleDisplay owns the panel for the rest of the boot.
 */
/* Resolve a verified static board descriptor or dynamically synthesize one from
 * validated _CRS display windows plus live Aura EL2 ADT (PASSIVE_LEVEL).
 * Returns NULL (fail closed) on invalid windows, missing/corrupt ADT, or T6032. */
const struct asi_dcp_board_config *AppleDisplayDirectPlatformResolveBoard(
    _In_reads_(Count) const struct asi_direct_range *Memory,
    _In_ SIZE_T Count);

NTSTATUS AppleDisplayDirectPlatformProbeStart(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject,
    _In_opt_ PCM_RESOURCE_LIST TranslatedResources,
    _Out_ PBOOLEAN Handled);

NTSTATUS AppleDisplayDirectPlatformProbeInventoryStart(
    PDEVICE_OBJECT PhysicalDeviceObject, const struct asi_direct_range *Memory,
    SIZE_T Count, PBOOLEAN Handled);

#if APPLE_DISPLAY_DIRECT_SESSION
#include "AppleDisplayDirectSessionPlatform.h"

/* The next start takes over the last driver's session: no probe and no arm.
 * It fails with STATUS_PNP_REBOOT_REQUIRED when the hand-over does not fit. */
VOID AppleDisplayDirectPlatformAccept(
    _In_ const APPLE_DISPLAY_DIRECT_HANDOVER *In);
#endif

/* The read-only probe again, without an arm and without a record, for the
 * panel owner's resume after a cold boot (S4). PASSIVE_LEVEL. Success only
 * on a clean probe; Result is filled either way. */
NTSTATUS AppleDisplayDirectPlatformProbeCollect(
    _In_ const struct asi_dcp_board_config *Board,
    _Out_ struct asi_direct_probe_result *Result);

#endif
