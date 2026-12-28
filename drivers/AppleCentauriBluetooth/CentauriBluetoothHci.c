/* SPDX-License-Identifier: MIT */
#include "CentauriBluetoothHci.h"

#define OP_CREATE_CONNECTION   0x0405u
#define OP_SETUP_SYNC          0x0428u
#define OP_ACCEPT_SYNC         0x0429u
#define OP_RESET               0x0c03u
#define OP_READ_COMMANDS       0x1002u
#define OP_READ_BUFFER_SIZE    0x1005u
#define OP_LE_READ_BUFFER_SIZE 0x2002u
#define OP_LE_SCAN_PARAMS      0x200bu
#define OP_LE_SCAN_ENABLE      0x200cu
#define OP_LE_CREATE           0x200du
#define OP_LE_EXT_SCAN_PARAMS  0x2041u
#define OP_LE_EXT_SCAN_ENABLE  0x2042u
#define OP_LE_EXT_CREATE       0x2043u
#define OP_LE_READ_BUFFER_V2   0x2060u
#define OP_HRB_CREATE          0xff7bu
#define OP_HRB_SETUP_SYNC      0xfdc7u
#define OP_HRB_ACCEPT_SYNC     0xfdf8u
/* Bits the extended synchronous commands do not define in the packet types. */
#define HRB_SYNC_RESERVED      0x3c00u

static uint16_t Get16(const uint8_t *P) { return (uint16_t)(P[0] | ((uint16_t)P[1] << 8)); }
static void Put16(uint8_t *P, uint16_t V) { P[0] = (uint8_t)V; P[1] = (uint8_t)(V >> 8); }
static int SameAddress(const uint8_t *A, const uint8_t *B) {
    unsigned i;
    for (i = 0; i < 6; ++i) if (A[i] != B[i]) return 0;
    return 1;
}
static CEN_BT_LINK *LinkByHandle(CEN_BT_HCI *Hci, uint16_t Handle) {
    unsigned i;
    for (i = 0; i < CEN_BT_LINKS; ++i)
        if (Hci->Links[i].Used && Hci->Links[i].Handle == (Handle & 0xfff)) return &Hci->Links[i];
    return 0;
}
static CEN_BT_LINK *LinkByAddress(CEN_BT_HCI *Hci, const uint8_t *Address) {
    unsigned i;
    for (i = 0; i < CEN_BT_LINKS; ++i)
        if (Hci->Links[i].Used && SameAddress(Hci->Links[i].Address, Address)) return &Hci->Links[i];
    return 0;
}
static void LinkAdd(CEN_BT_HCI *Hci, uint16_t Handle, const uint8_t *Address) {
    CEN_BT_LINK *link = LinkByHandle(Hci, Handle);
    unsigned i;
    for (i = 0; !link && i < CEN_BT_LINKS; ++i) if (!Hci->Links[i].Used) link = &Hci->Links[i];
    if (!link) return;
    link->Used = 1; link->Handle = (uint16_t)(Handle & 0xfff);
    for (i = 0; i < 6; ++i) link->Address[i] = Address[i];
}
static void SetLinkType(CEN_BT_HCI *Hci, uint16_t Handle, uint8_t Type) {
    uint8_t *type = &Hci->LinkType[Handle & 0xfff];
    if (!*type && Type) Hci->LinksUp++;
    else if (*type && !Type) Hci->LinksUp--;
    *type = Type;
}
static void ScoDown(CEN_BT_HCI *Hci) {
    CEN_BT_SCO_LINK *s = &Hci->Sco;
    if (!s->Up) return;
    s->Up = 0; s->LinkType = s->AirMode = 0; s->Handle = s->RxLength = s->TxLength = 0;
    s->Generation++;
}
void CenBtHciReset(CEN_BT_HCI *Hci)
{
    unsigned i;
    ScoDown(Hci);
    Hci->CreatePending = 0; Hci->SyncWire = Hci->SyncStandard = 0;
    for (i = 0; i < CEN_BT_LINKS; ++i) Hci->Links[i].Used = 0;
    for (i = 0; i < sizeof(Hci->LinkType); ++i) Hci->LinkType[i] = 0;
    Hci->LinksUp = 0;
}
int CenBtCommandValid(const uint8_t *Packet, size_t Length)
{
    if (Length < 3 || Length > 258 || Length != 3u + (size_t)Packet[2]) return 0;
    switch (Get16(Packet)) {
    /* The firmware's own forms are produced here only, with their status
     * mapped back; a stack command must not be mistaken for one. */
    case OP_HRB_CREATE: case OP_HRB_SETUP_SYNC: case OP_HRB_ACCEPT_SYNC: return 0;
    case OP_CREATE_CONNECTION: return Length == 16;
    case OP_SETUP_SYNC: return Length == 20;
    case OP_ACCEPT_SYNC: return Length == 24;
    default: return 1;
    }
}
size_t CenBtPrepareCommand(CEN_BT_HCI *Hci, uint8_t *Packet, size_t Length, size_t Capacity)
{
    uint8_t *p = Packet + 3;
    if (!CenBtCommandValid(Packet, Length)) return Length;
    switch (Get16(Packet)) {
    case OP_RESET: CenBtHciReset(Hci); break;
    case OP_CREATE_CONNECTION:
        if (!Hci->Hrb) break;
        if (Hci->CreatePending || Capacity < 18) return 0;
        Put16(Packet, OP_HRB_CREATE); Packet[2] = 15;
        p[9] = 0; p[12] = 0; p[13] = 0; p[14] = 0;
        Hci->CreatePending = 1;
        return 18;
    case OP_SETUP_SYNC:
        /* Transparent (wideband) voice needs the 16-bit input format here. */
        if (Get16(p + 12) == 0x0003) Put16(p + 12, 0x0063);
        if (!Hci->Hrb || !LinkByHandle(Hci, Get16(p))) break;
        if (Hci->SyncWire || Capacity < 21) return 0;
        Put16(Packet, OP_HRB_SETUP_SYNC); Packet[2] = 18;
        Put16(p + 15, (uint16_t)(Get16(p + 15) & ~HRB_SYNC_RESERVED)); p[17] = 0;
        Hci->SyncWire = OP_HRB_SETUP_SYNC; Hci->SyncStandard = OP_SETUP_SYNC;
        Hci->ExtendedSyncs++;
        return 21;
    case OP_ACCEPT_SYNC:
        if (Get16(p + 16) == 0x0003) Put16(p + 16, 0x0063);
        if (!Hci->Hrb || !LinkByAddress(Hci, p)) break;
        if (Hci->SyncWire || Capacity < 25) return 0;
        Put16(Packet, OP_HRB_ACCEPT_SYNC); Packet[2] = 22;
        Put16(p + 19, (uint16_t)(Get16(p + 19) & ~HRB_SYNC_RESERVED)); p[21] = 0;
        Hci->SyncWire = OP_HRB_ACCEPT_SYNC; Hci->SyncStandard = OP_ACCEPT_SYNC;
        Hci->ExtendedSyncs++;
        return 25;
    /* The firmware keeps its LE duplicate filter across scans, so a second
     * discovery would miss every device already seen. Scan without it. */
    case OP_LE_SCAN_ENABLE: case OP_LE_EXT_SCAN_ENABLE:
        if (Length >= 5 && p[0] && p[1]) p[1] = 0;
        break;
    /* With the filter accept list selected the firmware reports nothing at
     * all, so a paired LE device would never be found again. Scan unfiltered:
     * the stack matches the reports itself. Bit 0 selects the list; bit 1
     * (directed advertising to a private address) is kept. */
    case OP_LE_SCAN_PARAMS:
        if (Length == 10 && (p[6] & 1)) { p[6] &= 0xfe; Hci->AcceptListScans++; }
        break;
    case OP_LE_EXT_SCAN_PARAMS:
        if (Length >= 6 && (p[1] & 1)) { p[1] &= 0xfe; Hci->AcceptListScans++; }
        break;
    /* Only counted: connecting through the list names no peer to rewrite to. */
    case OP_LE_CREATE: if (Length == 28 && p[4] == 1) Hci->AcceptListConnects++; break;
    case OP_LE_EXT_CREATE: if (Length >= 13 && p[0] == 1) Hci->AcceptListConnects++; break;
    default: break;
    }
    return Length;
}
static void ClampBuffer(CEN_BT_HCI *Hci, uint8_t *Field, uint16_t Limit) {
    if (Get16(Field) > Limit) { Put16(Field, Limit); Hci->BufferClamps++; }
}
/* Replies that describe the controller to the stack: never announce packets
 * longer than a ring slot, nor commands the firmware refuses. */
static void NormalizeReply(CEN_BT_HCI *Hci, uint8_t *P, size_t Length) {
    if (P[5]) return;
    switch (Get16(P + 3)) {
    case OP_READ_COMMANDS:
        /* Enhanced Setup/Accept Synchronous (octet 29 bits 3 and 4) are listed
         * but refused; the stack then uses the standard forms. */
        if (Length == 70) P[6 + 29] &= 0xe7;
        break;
    case OP_READ_BUFFER_SIZE:
        if (Length != 13) break;
        ClampBuffer(Hci, P + 6, CEN_BT_ACL_FOOTER - 4);
        if (!P[8]) P[8] = 60;
        if (!Get16(P + 11)) Put16(P + 11, 8);
        break;
    case OP_LE_READ_BUFFER_SIZE:
        if (Length == 9) ClampBuffer(Hci, P + 6, CEN_BT_LE_FOOTER - 4);
        break;
    case OP_LE_READ_BUFFER_V2:
        if (Length != 12) break;
        ClampBuffer(Hci, P + 6, CEN_BT_LE_FOOTER - 4);
        ClampBuffer(Hci, P + 9, CEN_BT_ISO_FOOTER - 1 - 4);
        break;
    default: break;
    }
}
void CenBtNormalizeEvent(CEN_BT_HCI *Hci, uint8_t *P, size_t Length)
{
    uint16_t handle, opcode;
    if (Length < 2 || (size_t)P[1] != Length - 2) return;
    switch (P[0]) {
    case 0x03: /* Connection Complete */
        if (Length != 13) break;
        handle = (uint16_t)(Get16(P + 3) & 0xfff);
        if (Hci->Hrb && (P[11] & 0xfe) == 0xf0) {
            P[11] = 1;
            if (!P[2]) { LinkAdd(Hci, handle, P + 5); Hci->ExtendedLinks++; }
        }
        if (!P[2]) SetLinkType(Hci, handle, P[11] == 1 ? 1 : 0);
        break;
    case 0x04: /* Connection Request: an incoming ACL or voice link */
        if (Length != 12 || !Hci->Hrb) break;
        if ((P[11] & 0xfe) == 0xf0) P[11] = 1;
        else if ((P[11] & 0xfe) == 0xf2) P[11] = 2;
        break;
    case 0x05: /* Disconnection Complete */
        if (Length != 6 || P[2]) break;
        handle = (uint16_t)(Get16(P + 3) & 0xfff);
        SetLinkType(Hci, handle, 0);
        { CEN_BT_LINK *link = LinkByHandle(Hci, handle); if (link) link->Used = 0; }
        if (Hci->Sco.Up && Hci->Sco.Handle == handle) ScoDown(Hci);
        break;
    case 0x0e: /* Command Complete */
        if (Length >= 6) NormalizeReply(Hci, P, Length);
        break;
    case 0x0f: /* Command Status: give back the opcode the stack sent */
        if (Length != 6) break;
        opcode = Get16(P + 4);
        if (opcode == OP_HRB_CREATE && Hci->CreatePending) {
            Put16(P + 4, OP_CREATE_CONNECTION); Hci->CreatePending = 0;
        } else if (opcode && opcode == Hci->SyncWire) {
            Put16(P + 4, Hci->SyncStandard); Hci->SyncWire = Hci->SyncStandard = 0;
        }
        break;
    case 0x2c: /* Synchronous Connection Complete */
        if (Length != 19) break;
        if (Hci->Hrb && P[11] >= 0xf0) P[11] = 2;
        /* A new link replaces the one tracked: the stack sets up one at a time. */
        if (!P[2] && (P[11] == 0 || P[11] == 2)) {
            ScoDown(Hci);
            Hci->Sco.Up = 1; Hci->Sco.Handle = (uint16_t)(Get16(P + 3) & 0xfff);
            Hci->Sco.LinkType = P[11]; Hci->Sco.AirMode = P[18];
            Hci->Sco.RxLength = Get16(P + 14); Hci->Sco.TxLength = Get16(P + 16);
            Hci->Sco.Generation++; Hci->ScoLinks++;
        }
        break;
    case 0x3e: /* LE connection complete, its two later forms */
        if (Length >= 6 && (P[2] == 0x01 || P[2] == 0x0a || P[2] == 0x29) && !P[3])
            SetLinkType(Hci, Get16(P + 4), 2);
        break;
    default: break;
    }
}
int CenBtScanReport(const uint8_t *Packet, size_t Length)
{
    /* Legacy, directed and extended advertising reports. */
    return Length >= 4 && Packet[0] == 0x3e && (Packet[2] == 0x02 || Packet[2] == 0x0b || Packet[2] == 0x0d);
}
uint32_t CenBtPollDelay(uint64_t IdleMs, int Linked, uint32_t Reports)
{
    if (IdleMs < CEN_BT_POLL_GRACE) return CEN_BT_POLL_ACTIVE;
    if (Reports > 4) return CEN_BT_POLL_BURST;
    if (Linked) return CEN_BT_POLL_LINKED;
    return Reports ? CEN_BT_POLL_SCAN : CEN_BT_POLL_IDLE;
}
size_t CenBtEventLength(const uint8_t *Packet, size_t Wire)
{
    return Wire >= 2 && Wire == 2u + (size_t)Packet[1] ? Wire : 0;
}
/* The firmware may append its own records after the ACL packet. They are not
 * part of it, whatever their type, so only the ACL header decides. */
size_t CenBtAclLength(const uint8_t *Packet, size_t Wire)
{
    size_t length;
    if (Wire < 4) return 0;
    length = 4u + (size_t)Get16(Packet + 2);
    return length <= Wire ? length : 0;
}
/* As for ACL, records the firmware appends are not part of the packet. */
size_t CenBtScoLength(const uint8_t *Packet, size_t Wire)
{
    size_t length;
    if (Wire < 3) return 0;
    length = 3u + (size_t)Packet[2];
    return length <= Wire ? length : 0;
}
int CenBtScoCurrent(const CEN_BT_HCI *Hci, const uint8_t *Packet, size_t Length)
{
    return Length >= 3 && Hci->Sco.Up && (Get16(Packet) & 0xfff) == Hci->Sco.Handle;
}
int CenBtScoSendable(const CEN_BT_HCI *Hci, const uint8_t *Packet, size_t Length)
{
    return Length >= 3 && Length == 3u + (size_t)Packet[2] && !(Get16(Packet) & 0xf000) &&
        CenBtScoCurrent(Hci, Packet, Length);
}
void CenBtScoClear(CEN_BT_SCO_QUEUE *Q) { Q->Read = Q->Write = 0; }
uint32_t CenBtScoCount(const CEN_BT_SCO_QUEUE *Q)
{
    return (Q->Write + CEN_BT_SCO_SLOTS - Q->Read) % CEN_BT_SCO_SLOTS;
}
int CenBtScoPush(CEN_BT_SCO_QUEUE *Q, const uint8_t *Packet, size_t Length, int Overwrite)
{
    uint32_t next = (Q->Write + 1) % CEN_BT_SCO_SLOTS;
    size_t i;
    if (!Length || Length > CEN_BT_SCO_MAX || Q->Read >= CEN_BT_SCO_SLOTS || Q->Write >= CEN_BT_SCO_SLOTS)
        return 0;
    if (next == Q->Read) {
        if (!Overwrite) return 0;
        Q->Read = (Q->Read + 1) % CEN_BT_SCO_SLOTS; Q->Overwritten++;
    }
    for (i = 0; i < Length; ++i) Q->Bytes[Q->Write][i] = Packet[i];
    Q->Length[Q->Write] = (uint16_t)Length;
    Q->Write = next;
    return 1;
}
size_t CenBtScoPeek(const CEN_BT_SCO_QUEUE *Q, const uint8_t **Packet)
{
    if (Q->Read == Q->Write || Q->Read >= CEN_BT_SCO_SLOTS) return 0;
    *Packet = Q->Bytes[Q->Read];
    return Q->Length[Q->Read];
}
void CenBtScoPop(CEN_BT_SCO_QUEUE *Q)
{
    if (Q->Read != Q->Write && Q->Read < CEN_BT_SCO_SLOTS) Q->Read = (Q->Read + 1) % CEN_BT_SCO_SLOTS;
}
size_t CenBtScoDrain(CEN_BT_SCO_QUEUE *Q, uint8_t *Out, size_t Capacity)
{
    size_t used = 0, length, i;
    const uint8_t *packet;
    while ((length = CenBtScoPeek(Q, &packet)) != 0 && length <= Capacity - used) {
        for (i = 0; i < length; ++i) Out[used + i] = packet[i];
        used += length; CenBtScoPop(Q);
    }
    return used;
}
/* Port of AppleBcmBtFixupLeExtAdvReportPhy (working M2 Windows transport),
 * also requested by Linux btcentauri's HCI_QUIRK_FIXUP_LE_EXT_ADV_REPORT_PHY.
 * The scan-response bit correction follows btcentauri.c:cen_fixup_scan_response
 * for N1 firmware. No BCM-specific capability stripping applies here. */
CEN_BT_REPORT_COUNTS CenBtNormalizeScanReports(uint8_t *Data, size_t Length)
{
    CEN_BT_REPORT_COUNTS counts = {0, 0, 0, 0};
    size_t offset = 4;
    uint8_t remaining;
    if (!Data || Length < 4 || Data[0] != 0x3e || Data[2] != 0x0d ||
        (size_t)Data[1] != Length - 2)
        return counts;
    remaining = Data[3];
    while (remaining--) {
        uint8_t bytes;
        uint16_t type;
        if (Length - offset < 24) { counts.Truncated = 1; break; }
        bytes = Data[offset + 23];
        if ((size_t)bytes > Length - offset - 24) { counts.Truncated = 1; break; }
        counts.Reports++;
        if ((Data[offset + 9] | Data[offset + 10]) & 0xe0) {
            Data[offset + 9] &= 0x1f;
            Data[offset + 10] &= 0x1f;
            counts.PhyFixed++;
        }
        type = (uint16_t)(Data[offset] | ((uint16_t)Data[offset + 1] << 8));
        if ((type & 0x007f) == 0x0018) {
            type |= 0x0002;
            Data[offset] = (uint8_t)type;
            Data[offset + 1] = (uint8_t)(type >> 8);
            counts.ScanResponseFixed++;
        }
        offset += 24 + (size_t)bytes;
    }
    return counts;
}
