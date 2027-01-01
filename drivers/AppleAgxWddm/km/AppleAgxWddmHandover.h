/* SPDX-License-Identifier: MIT */
#ifndef APPLE_AGX_WDDM_HANDOVER_H
#define APPLE_AGX_WDDM_HANDOVER_H

/*
 * Updating the running driver without a restart: the plan, the record and its
 * place between two driver images (../FAILURE-MODES-live-update.md, U1-U21).
 *
 * The leaving driver: Query at query-remove, Hold in the stop, Save at the end
 * of RemoveDevice; Abandon whenever one of them does not work out. The arriving
 * one: Claim in AddDevice, Started at the end of StartDevice. PASSIVE_LEVEL,
 * all of them.
 */

#include "AppleAgxWddm.h"
#include "../core/agxw_handover.h"

typedef struct _AGXW_HANDOVER_RECORD {
    struct agxw_handover_header Header;
    AGXW_G17_HANDOVER Gpu;
    uint32_t HasDisplay; /* 1: built-in Direct DCP carried in Display; 0: desktop / DisplayExt-only */
#if APPLE_DISPLAY_DIRECT_SESSION
    APPLE_DISPLAY_DIRECT_HANDOVER Display;
#endif
} AGXW_HANDOVER_RECORD, *PAGXW_HANDOVER_RECORD;

/* What waits in the registry: where the record is. */
typedef struct _AGXW_HANDOVER_TICKET {
    struct agxw_handover_header Header;
    ULONG64 Record;
} AGXW_HANDOVER_TICKET;

VOID AgxwHandoverDriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath);

/* Is the query-remove an update this driver can leave the hardware to? */
BOOLEAN AgxwHandoverQuery(_In_ PAGXW_ADAPTER Adapter);
VOID AgxwHandoverCancel(VOID);
/* The stop's GPU step. FALSE: no hand-over, stop the firmware as usual. */
BOOLEAN AgxwHandoverHold(_Inout_ PAGXW_ADAPTER Adapter);
/* The stop did not work out: no hand-over, and nothing stays held for one. */
VOID AgxwHandoverAbandon(_Inout_ PAGXW_ADAPTER Adapter);
/* The last thing this driver does, behind its last thread and callback. */
VOID AgxwHandoverSave(_Inout_ PAGXW_ADAPTER Adapter);

/* Takes the record of the last driver, if there is one, and reads both
 * firmwares' mailboxes from here on. */
VOID AgxwHandoverClaim(_Inout_ PAGXW_ADAPTER Adapter);
/* Whether a claimed record can be started from; TRUE without one. */
BOOLEAN AgxwHandoverUsable(_In_ const AGXW_ADAPTER *Adapter);
/* The start's status: what is left of a record goes, and a start that failed
 * with one asks for a restart (U17). */
NTSTATUS AgxwHandoverStarted(_Inout_ PAGXW_ADAPTER Adapter, _In_ NTSTATUS Status);

#endif
