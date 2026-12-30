/* SPDX-License-Identifier: MIT */
#pragma once
/* Include windows.h/winioctl.h or ntddk.h first. Read-only, administrator-only. */
#define IOCTL_CEN_BT_DIAGNOSTIC CTL_CODE(FILE_DEVICE_UNKNOWN, 0xa20, METHOD_BUFFERED, FILE_READ_ACCESS)
typedef struct _CEN_BT_DIAGNOSTIC {
    ULONG Size, Version, Ready, Faulted, LastStatus;
    ULONG CommandsSent, InquiryCommands;
    ULONG LeLegacyParamCommands, LeLegacyEnableCommands, LeExtParamCommands, LeExtEnableCommands;
    ULONG ScanReplies, LastScanOpcode, LastScanStatus;
    ULONG EventsQueued, EventsDelivered, ExtendedReports, PhyFixedReports;
    ULONG ScanResponseFixedReports, TruncatedReportEvents, FifoBackpressure;
    /* Appended: HCI Resets after the first (radio turned back on). */
    ULONG Resets;
    /* Appended: frames dropped, rewrites for the firmware, recovery. */
    ULONG MalformedFrames, UnsupportedFrames, VoiceRouteFailed;
    ULONG ExtendedLinks, ExtendedSyncs, BufferClamps;
    ULONG AcceptListScans, AcceptListConnects, RecoveryRequested;
    /* Appended: 1 while the controller has Secure Connections turned on. */
    ULONG SecureConnections;
    /* Appended: voice links and their packets on rings 3 and 9. RxStale counts
     * packets for no current link, RxOverwritten ones no reader took in time,
     * TxRefused packets a reader offered that were not for the current link. */
    ULONG ScoUp, ScoLinks, ScoTxPackets, ScoRxPackets;
    ULONG ScoRxStale, ScoRxOverwritten, ScoTxRefused, ScoMalformed;
    /* Appended: looks at the rings and the wait before the next one, events
     * that were scan reports, connections. */
    ULONG Looks, NextLookMs, ScanReportEvents, LinksUp;
} CEN_BT_DIAGNOSTIC;

/* Voice data for an audio driver serving the HFP HCI bypass. Kernel callers
 * only (IRP_MJ_INTERNAL_DEVICE_CONTROL on \Device\AppleCentauriBluetooth), at
 * PASSIVE_LEVEL.
 * STATE returns CEN_BT_SCO_STATE.
 * WRITE takes whole HCI SCO packets back to back and queues them while they
 * are for the current link and there is room; it returns the bytes taken as a
 * ULONG in the output buffer. It stops at a malformed packet or one for
 * another link; if that is the first, it fails with STATUS_INVALID_PARAMETER
 * or STATUS_INVALID_DEVICE_STATE. A full queue takes fewer bytes, maybe 0.
 * READ returns whole received packets of the current link back to back,
 * oldest first, as many as fit in an output buffer of at least
 * CEN_BT_SCO_PACKET_MAX bytes. It does not wait: 0 bytes if none. */
#define CEN_BT_SCO_PACKET_MAX 258
#define IOCTL_CEN_BT_SCO_STATE CTL_CODE(FILE_DEVICE_UNKNOWN, 0xa28, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_CEN_BT_SCO_WRITE CTL_CODE(FILE_DEVICE_UNKNOWN, 0xa29, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_CEN_BT_SCO_READ  CTL_CODE(FILE_DEVICE_UNKNOWN, 0xa2a, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define CEN_BT_SCO_STATE_VERSION 1
typedef struct _CEN_BT_SCO_STATE {
    ULONG Size, Version;
    ULONG Ready;      /* the radio is up */
    ULONG Up;         /* a voice link exists */
    /* As in Synchronous Connection Complete: LinkType 0 SCO, 2 eSCO; AirMode
     * 2 CVSD, 3 transparent. RxLength and TxLength are eSCO payload sizes and
     * 0 for SCO: size sent packets like the ones received. */
    ULONG Handle, LinkType, AirMode, RxLength, TxLength;
    ULONG Generation; /* changes whenever a voice link comes or goes */
    ULONG TxQueued, RxQueued;
} CEN_BT_SCO_STATE;
