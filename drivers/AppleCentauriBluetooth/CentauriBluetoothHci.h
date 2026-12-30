/* SPDX-License-Identifier: MIT */
#pragma once
#include <stddef.h>
#include <stdint.h>
/* Packet rules of the N1 Bluetooth function, free of any Windows dependency so
 * tests/e2e/centauri-bluetooth can run them on a host. All buffers are
 * caller-owned copies, never device-visible DMA storage, except the command
 * descriptor of CenBtPrepareCommand, which is not posted yet. */

/* Ring slot payloads (footers) that bound what the stack may send. */
#define CEN_BT_ACL_FOOTER 2592u
#define CEN_BT_LE_FOOTER   256u
#define CEN_BT_ISO_FOOTER  260u
#define CEN_BT_LINKS 8u

typedef struct _CEN_BT_REPORT_COUNTS {
    uint32_t Reports, PhyFixed, ScanResponseFixed, Truncated;
} CEN_BT_REPORT_COUNTS;
typedef struct _CEN_BT_LINK {
    uint8_t Used, Address[6];
    uint16_t Handle;
} CEN_BT_LINK;
/* Voice (SCO/eSCO) data: a 3-byte header (handle and status flags, length)
 * and at most 255 bytes, on ring 3 out and ring 9 in. The transport reports
 * one voice link (BTHX MaxScoChannels), the one the stack set up last. */
#define CEN_BT_SCO_MAX 258u
#define CEN_BT_SCO_SLOTS 32u
typedef struct _CEN_BT_SCO_LINK {
    uint8_t Up, LinkType, AirMode; /* Synchronous Connection Complete fields */
    uint16_t Handle, RxLength, TxLength;
    uint32_t Generation; /* changes whenever a voice link comes or goes */
} CEN_BT_SCO_LINK;
/* Whole voice packets; the caller serializes access. */
typedef struct _CEN_BT_SCO_QUEUE {
    uint32_t Read, Write, Overwritten;
    uint16_t Length[CEN_BT_SCO_SLOTS];
    uint8_t Bytes[CEN_BT_SCO_SLOTS][CEN_BT_SCO_MAX];
} CEN_BT_SCO_QUEUE;
typedef struct _CEN_BT_HCI {
    uint8_t Hrb;            /* firmware has the extended (HRB) link commands */
    uint8_t CreatePending;  /* one extended Create Connection awaits status */
    uint16_t SyncWire, SyncStandard; /* same for a synchronous setup */
    CEN_BT_LINK Links[CEN_BT_LINKS]; /* ACL links of an extended type */
    uint8_t LinkType[4096]; /* by handle: 0 none, 1 BR/EDR, 2 LE */
    uint32_t LinksUp;       /* handles with a type */
    CEN_BT_SCO_LINK Sco;
    uint32_t ExtendedLinks, ExtendedSyncs, BufferClamps;
    uint32_t AcceptListScans, AcceptListConnects;
    uint32_t ScoLinks;      /* voice links that came up */
} CEN_BT_HCI;

/* Host Reset: every connection and pending translation is gone. */
void CenBtHciReset(CEN_BT_HCI *Hci);
/* Nonzero if the stack may send this command. */
int CenBtCommandValid(const uint8_t *Packet, size_t Length);
/* Rewrite a validated command in place for the firmware. Capacity is the size
 * of the buffer. Returns the new length, or 0 to retry later. */
size_t CenBtPrepareCommand(CEN_BT_HCI *Hci, uint8_t *Packet, size_t Length, size_t Capacity);
/* Rewrite an event in place for the stack and track links. */
void CenBtNormalizeEvent(CEN_BT_HCI *Hci, uint8_t *Packet, size_t Length);
CEN_BT_REPORT_COUNTS CenBtNormalizeScanReports(uint8_t *Data, size_t Length);
/* Nonzero for an LE advertising report. While the stack scans, these arrive
 * without end and say nothing about traffic to come. */
int CenBtScanReport(const uint8_t *Packet, size_t Length);
/* The radio raises no interrupt for its rings (Linux polls them as well): how
 * long to wait before looking again, in ms.
 * IdleMs  since the last packet for the stack or from it other than a scan report
 * Linked  a connection exists
 * Reports scan reports found by this look
 * Without a connection the first event may wait, as on Linux, but scan reports
 * must not fill the event ring (16 buffers): the more there were, the sooner
 * the next look. Waits up to CEN_BT_POLL_FINE need the high-resolution timer. */
#define CEN_BT_POLL_GRACE  100u
#define CEN_BT_POLL_ACTIVE   1u
#define CEN_BT_POLL_BURST    5u
#define CEN_BT_POLL_LINKED   8u
#define CEN_BT_POLL_FINE     8u
#define CEN_BT_POLL_SCAN    20u
#define CEN_BT_POLL_IDLE    50u
uint32_t CenBtPollDelay(uint64_t IdleMs, int Linked, uint32_t Reports);
/* HCI length of a received ring payload of Wire bytes; 0 if malformed. */
size_t CenBtEventLength(const uint8_t *Packet, size_t Wire);
size_t CenBtAclLength(const uint8_t *Packet, size_t Wire);
/* HCI length of a received voice payload of Wire bytes; 0 if malformed. */
size_t CenBtScoLength(const uint8_t *Packet, size_t Wire);
/* Nonzero if a received voice packet belongs to the current voice link. */
int CenBtScoCurrent(const CEN_BT_HCI *Hci, const uint8_t *Packet, size_t Length);
/* Nonzero if a voice packet may be sent: well formed, no status flags, and
 * for the current voice link. */
int CenBtScoSendable(const CEN_BT_HCI *Hci, const uint8_t *Packet, size_t Length);
void CenBtScoClear(CEN_BT_SCO_QUEUE *Q);
uint32_t CenBtScoCount(const CEN_BT_SCO_QUEUE *Q);
/* Queue a copy. When full: Overwrite drops the oldest packet (receive, where
 * stale voice is worth less than new), otherwise the push fails (send). */
int CenBtScoPush(CEN_BT_SCO_QUEUE *Q, const uint8_t *Packet, size_t Length, int Overwrite);
/* The oldest packet, or 0 if empty; it stays queued until CenBtScoPop. */
size_t CenBtScoPeek(const CEN_BT_SCO_QUEUE *Q, const uint8_t **Packet);
void CenBtScoPop(CEN_BT_SCO_QUEUE *Q);
/* Move whole packets, oldest first, into Out while they fit; returns bytes. */
size_t CenBtScoDrain(CEN_BT_SCO_QUEUE *Q, uint8_t *Out, size_t Capacity);
