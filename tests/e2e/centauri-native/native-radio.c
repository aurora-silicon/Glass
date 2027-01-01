/* SPDX-License-Identifier: MIT */
/* Production CentauriWifiRadio.c, compiled unmodified by inclusion (as in
 * tests/e2e/centauri-scan/radio-runtime.c) so that system time can be
 * redirected. Around it: a scripted model of the N1 firmware as seen through
 * the 16 or 32 MiB DMA window and the ring index arrays. The model only reads what
 * the host wrote into the window (commands, descriptors, posted buffers) and
 * writes what firmware would write (control replies/events, RX completions,
 * TX completions, consumer indices). Ring geometry constants below are the
 * model's own copy, not the driver's. */
#define CEN_FILE_ID 2
#include "CentauriWifi.h"
#include "native.h"
static ULONGLONG Clock;
ULONGLONG ReplayInterruptTime(void);
static VOID ReplaySystemTime(PLARGE_INTEGER Time) {
    Time->QuadPart = 130000000000000000ULL + Clock * 10000;
}
#undef KeQuerySystemTime
#define KeQuerySystemTime ReplaySystemTime
#undef KeQueryInterruptTime
#define KeQueryInterruptTime ReplayInterruptTime
#include "CentauriWifiRadio.c"
#undef KeQuerySystemTime

#define FW_DEVICE_ADDRESS 0x10000000ULL
#define FW_TR_CONTROL(Ring) (0x400000u + ((ULONG)(Ring) - 1u) * 0x20000u)
static const ULONG FwControlBuffer[5] = {0, 0x600000, 0x640000, 0x6c0000, 0x700000};
static const USHORT FwControlSlots[5] = {0, 64, 192, 96, 192};
#define FW_CR_TX 0x200000u      /* CR192, 32-byte entries, 2048 slots */
#define FW_CR_RX 0x240000u      /* CR207, 32-byte entries, 512 slots */
#define FW_TR_RX 0x520000u      /* TR12 RX buffer posts, 16-byte descriptors */
#define FW_TR_EAPOL 0x500000u   /* TR24, 32-byte descriptors, 128 slots */
#define FW_TR_DATA 0x540000u    /* TR25, 32-byte descriptors, 256 slots */
#define FW_CR_OTHER 0x260000u   /* CR210 (ring 18), the second interface's receive completions */
#define FW_CR_EVENTS(Id) ((Id) == 78 ? 0x280000u : 0x2a0000u) /* CR194 and CR195 */
#define FW_EVENT_SLOTS 1024u
#define FW_TX_SLOTS 256u
#define FW_EAPOL_SLOTS 128u

static WIFI_DEVICE Device;
static __declspec(align(4096)) UCHAR Window[0x2000000];
static SIZE_T WindowLength = 0x1000000, WindowUsed = sizeof(Window);
static USHORT RxSlots; /* as TR12 was opened */
static BOOLEAN OtherOpen;
static USHORT Indices[4][1024];
static FW_COMMAND Commands[192];
static ULONG CommandCount;
static USHORT CommandSeen;
static FW_TX TxLog[96];
static ULONG TxCount;
static FW_RING_OPEN RingOpens[64];
static ULONG RingOpenCount;
static ULONG Exec = 2;
static ULONG Recoveries, Quiesces, Frees, Releases, ModelErrors, RxNoBuffer, Doorbells, ControlDoorbells;
static BOOLEAN RecoveryCapture;
static USHORT Producer[5];
static FW_AP Aps[48];
static ULONG ApCount;
static FW_CONNECT_SCRIPT Scripts[6];
static ULONG ScriptCount, ScriptUsed;
static BOOLEAN ScriptDefault; /* Scripts[0] is still FwReset's default */
static LONG DisconnectReply;
static ULONG DisconnectEvent;
static struct { ULONG Command; LONG Status; } ReplyPolicy[16];
static ULONG ReplyPolicyCount;
/* Reply payloads (after the 24-byte header) for read-only query commands. */
static struct { ULONG Command, Size; UCHAR Bytes[512]; } ReplyPayload[4];
static ULONG ReplyPayloadCount;
/* The answer to command 8 on the second interface, whose start values it names.
 * The values are made up; only the frame of the entries and the first byte of
 * 0xfe09, the number of peers, are the protocol's. */
static const UCHAR AwdlDefaults[] = {0x05, 0xff, 3, 0, 1, 2, 3, 0x01, 0xfe, 2, 0, 0x09, 0xfe,
                                     0x09, 0xfe, 5, 0, FW_AWDL_PEERS, 0, 0, 0, 0, 0x04, 0xff, 1, 0, 6};
/* What the driver did with the second interface, and what of it was wrong. */
static FW_SECOND Second;
static UCHAR SecondSlots[16]; /* the channels of its sequence */
static BOOLEAN TxHold[2], TxSilent[2];
static UCHAR TxStatus[2];
static BOOLEAN ScanActive;
static ULONG ScanStart;
static ULONG ScanTime = 2;
static BOOLEAN ScanSpoiled; /* it began while the second interface was running */
VOID (*FwTickHook)(ULONGLONG Now);
static BOOLEAN InHook;

static BOOLEAN IrqOn, IrqMuted, IrqRaise;
static ULONG DataDoorbells;
static VOID (*IrqNotify)(PVOID Context);
static PVOID IrqContext;

typedef struct _FW_ITEM {
    ULONGLONG Due;
    ULONG Order;
    UCHAR Kind;          /* 1 reply, 2 event, 3 beacon, 4 rx, 5 tx completion, 6 frame of the second interface */
    USHORT Ring, Sequence, Status, Cookie;
    ULONG Id, Padding, Length;
    UCHAR Interface;
    BOOLEAN Bit24, Bad; /* Bad: RX completion with a nonzero status word (+8) */
    UCHAR Bytes[2048];
} FW_ITEM;
static FW_ITEM Items[96];
static UCHAR ItemInterface;
static ULONG ItemCount, ItemOrder;

static VOID ModelError(const char *Text) {
    ++ModelErrors;
    ReplayCheck("infra", FALSE, Text);
}
static ULONG RingIndex(USHORT Ring) { return Ring == 24 ? 0 : 1; }

/* ------------------------------------------------------- driver seams */
static VOID FwDeref(PVOID Context) { UNREFERENCED_PARAMETER(Context); }
static BOOLEAN FwQuiesce(PVOID Lease) { UNREFERENCED_PARAMETER(Lease); ++Quiesces; return TRUE; }
static VOID FwFree(PVOID Lease, CEN_DMA *Buffer) {
    UNREFERENCED_PARAMETER(Lease); UNREFERENCED_PARAMETER(Buffer); ++Frees;
}
static VOID FwRelease(PVOID Lease) { UNREFERENCED_PARAMETER(Lease); ++Releases; }
static VOID FwRecovery(PVOID Lease, ULONG Reason, BOOLEAN Capture) {
    UNREFERENCED_PARAMETER(Lease); UNREFERENCED_PARAMETER(Reason);
    ++Recoveries; RecoveryCapture = Capture;
}
static VOID (*IrqUnregisterHook)(VOID (*Notify)(PVOID Context), PVOID Context);
VOID FwSetInterruptUnregisterHook(VOID (*Hook)(VOID (*Notify)(PVOID Context), PVOID Context)) {
    IrqUnregisterHook = Hook;
}
static BOOLEAN FwRegisterInterrupt(PVOID Lease, VOID (*Notify)(PVOID Context), PVOID Context) {
    UNREFERENCED_PARAMETER(Lease);
    if (!Notify && IrqNotify && IrqUnregisterHook) {
        VOID (*oldNotify)(PVOID) = IrqNotify;
        PVOID oldContext = IrqContext;
        VOID (*hook)(VOID (*)(PVOID), PVOID) = IrqUnregisterHook;
        IrqUnregisterHook = NULL;
        hook(oldNotify, oldContext);
    }
    IrqNotify = Notify; IrqContext = Context;
    return TRUE;
}
VOID FwFireInterruptNow(void) {
    if (IrqNotify) OsInterrupt(IrqNotify, IrqContext);
}
VOID FwSetInterrupts(BOOLEAN On) { IrqOn = On; }
VOID FwMuteInterrupts(BOOLEAN Mute) { IrqMuted = Mute; }
BOOLEAN FwInterruptRegistered(void) { return IrqNotify != NULL; }
ULONGLONG ReplayInterruptTime(void) { return Clock * 10000; }
ULONG ReplayRegisterRead(volatile ULONG *Register) {
    return (PUCHAR)Register == Device.Bus.Bar + Device.Bus.ExecRegister ? Exec : 2;
}
VOID ReplayUnmapIoSpace(PVOID Base, SIZE_T Length) {
    UNREFERENCED_PARAMETER(Base); UNREFERENCED_PARAMETER(Length);
}

USHORT CenGet16(const VOID *P) {
    const UCHAR *p = P;
    return (USHORT)(p[0] | (p[1] << 8));
}
ULONG CenGet32(const VOID *P) {
    const UCHAR *p = P;
    return CenGet16(p) | ((ULONG)CenGet16(p + 2) << 16);
}
static UINT64 FwGet64(const UCHAR *P) { return CenGet32(P) | ((UINT64)CenGet32(P + 4) << 32); }
VOID CenPut16(VOID *P, USHORT V) {
    UCHAR *p = P;
    p[0] = (UCHAR)V;
    p[1] = (UCHAR)(V >> 8);
}
VOID CenPut32(VOID *P, ULONG V) {
    CenPut16(P, (USHORT)V);
    CenPut16((UCHAR *)P + 2, (USHORT)(V >> 16));
}
VOID CenPut64(VOID *P, UINT64 V) {
    CenPut32(P, (ULONG)V);
    CenPut32((UCHAR *)P + 4, (ULONG)(V >> 32));
}
UINT64 CenNow(VOID) { return Clock; }
VOID CenDelay(ULONG Ms) {
    Clock += Ms;
    FwStep();
}
/* Same contract as the production CenHealthy for the Alpha function: exec
 * stage 2 is healthy; anything else records the first-fault registers and
 * faults the session through the production CenFaultAt. */
BOOLEAN CenHealthy(CEN_DEVICE *C) {
    if (InterlockedCompareExchange(&C->StandbyQuiet, 0, 0) || C->Faulted || !C->Lease) return FALSE;
    if (Exec != 2) {
        if (!C->FaultCount) {
            C->FaultExec = Exec; C->FaultIpc = 0xBADC0DE2u; C->FaultRegsValid = TRUE;
        }
        CenFaultAt(C, STATUS_DEVICE_HARDWARE_ERROR, 0xfe0001u);
        return FALSE;
    }
    return TRUE;
}
ULONG CenRaw(CEN_DEVICE *C, ULONG Offset) {
    if (C->Faulted) return 0xBADC0DE2u;
    return Offset == C->ExecRegister ? Exec : 2;
}
USHORT CenRawIndex(CEN_DEVICE *C, ULONG A, USHORT R) {
    UNREFERENCED_PARAMETER(C);
    return A < 4 && R < 1024 ? Indices[A][R] : MAXUSHORT;
}
USHORT CenIndex(CEN_DEVICE *C, ULONG A, USHORT R) {
    if (A > 3 || R >= 1024) return (USHORT)CenFaultAt(C, STATUS_INVALID_PARAMETER, 0xfe0002u);
    return Indices[A][R];
}
/* The size of an entry in the commands of the second interface; 0: no such entry. */
static BOOLEAN SecondEntrySize(USHORT Tag, USHORT Size) {
    switch (Tag) {
    case 0xfe00: return Size == 43;
    case 0xfe01: return Size == 20;
    case 0xfe02: case 0xfe03: return Size > 0 && Size <= 400;
    case 0xfe08: return Size == 3;
    case 0xfe0a: return Size == 2;
    case 0xff04: return Size == 71 || (Size >= 4 && Size < 39); /* a short one goes back as it came */
    case 0xff05: return Size == 19;
    case 0xff12: return Size == 38;
    default: return FALSE;
    }
}
static BOOLEAN SecondEntries(const UCHAR *P, ULONG Size) {
    USHORT seen[8];
    ULONG at = 0, n = 0, i;
    while (at < Size) {
        USHORT tag, length;
        if (Size - at < 4) return FALSE;
        tag = CenGet16(P + at); length = CenGet16(P + at + 2);
        if (length > Size - at - 4 || !SecondEntrySize(tag, length) || n >= RTL_NUMBER_OF(seen)) return FALSE;
        for (i = 0; i < n; ++i) if (seen[i] == tag) return FALSE;
        seen[n++] = tag; at += 4u + length;
    }
    return n > 0;
}
/* A command of the second interface but its question (8). The order is: address,
 * start, transmit ring, parameters, ring closed, stop. Answers 1 to anything else. */
static LONG SecondCommand(ULONG Id, const UCHAR *P, ULONG Size) {
    static const UCHAR head[5] = {2, 6, 0, 0, 0}, none[5];
    BOOLEAN ok = FALSE;
    switch (Id) {
    case 1:
        ok = Size == 6 && !Second.On && !(P[0] & 1) && (P[0] & 2);
        if (ok) { RtlCopyMemory(Second.Address, P, 6); Second.Addressed = TRUE; }
        break;
    case 2:
        ok = Second.Addressed && !Second.On && Size > 5 && RtlCompareMemory(P, head, 5) == 5 && SecondEntries(P + 5, Size - 5);
        if (ok) { Second.On = TRUE; ++Second.Starts; RtlZeroMemory(SecondSlots, sizeof(SecondSlots)); }
        break;
    case 3:
        ok = Second.On && !Second.Ring && Size == 5 && RtlCompareMemory(P, none, 5) == 5;
        if (ok) { Second.On = FALSE; ++Second.Stops; }
        break;
    case 0xc:
        ok = Second.On && Second.Ring && SecondEntries(P, Size);
        if (ok && CenGet16(P) == 0xff12) for (ULONG i = 0; i < 16; ++i) SecondSlots[i] = P[4 + 6 + 2 * i];
        break;
    default: break;
    }
    if (ok) return 0;
    ++Second.Wrong;
    ReplayHex("second-wrong", P - 24, Size + 24);
    return 1;
}
/* With the second interface running a join on 2.4 GHz works only on one of its channels. */
static BOOLEAN SecondInTheWay(UCHAR Channel) {
    ULONG i;
    if (!Second.On || Channel > 14) return FALSE;
    for (i = 0; i < 16; ++i) if (SecondSlots[i] == Channel) return FALSE;
    return TRUE;
}
static VOID CaptureCommands(USHORT Head) {
    while (CommandSeen != Head) {
        USHORT slot = CommandSeen;
        const UCHAR *d = Window + FW_TR_CONTROL(1) + slot * 16;
        const UCHAR *p = Window + FwControlBuffer[1] + slot * 2048;
        ULONG size = CenGet32(d) >> 8;
        if ((CenGet32(d) & 0xff) != 1 || size < 24 || size > 2048 || CenGet16(p + 0x10) != size ||
            FwGet64(d + 4) != FW_DEVICE_ADDRESS + FwControlBuffer[1] + slot * 2048u) {
            ModelError("firmware model: malformed command descriptor");
            size = 24;
        }
        if (CommandCount < RTL_NUMBER_OF(Commands)) {
            FW_COMMAND *c = &Commands[CommandCount++];
            ULONG id = CenGet32(p + 0x14), i, at;
            LONG status = 0;
            BOOLEAN second = p[13] == 1 && id != 8;
            RtlZeroMemory(c, sizeof(*c));
            c->Id = id; c->Sequence = CenGet16(p + 0x12); c->Size = (USHORT)size; c->Time = Clock;
            c->ScanActive = ScanActive;
            RtlCopyMemory(c->Bytes, p, size);
            if (!second && (id >= 131072 || (id != 0 && id != 1 && id != 2 && id != 6 && id != 7 && id != 9 &&
                                 id != 10 && id != 19 && id != 43 && id != 49 && id != 51 && id != 52 &&
                                 id != 65551 && id != 65537)))
                ReplayHex("aci-command", p, size);
            if (id == 0x33 && !second) status = 0x187;
            for (i = 0; i < ReplyPolicyCount; ++i)
                if (ReplyPolicy[i].Command == (second ? id | FW_ON_SECOND : id)) status = ReplyPolicy[i].Status;
            /* One that is refused has no effect, one that is not answered has. */
            if (second && (status == 0 || status == FW_NONE)) {
                LONG own = SecondCommand(id, p + 24, size - 24);
                if (own && !status) status = own;
            }
            if (second) {
                /* no events */
            } else if (id == 131072 && SecondInTheWay(p[24 + 7])) {
                ++Second.Joins;
                FwQueueEvent(950, 0x80000000, 1);
            } else if (id == 131072) {
                const FW_CONNECT_SCRIPT *s = &Scripts[ScriptUsed < ScriptCount ? ScriptUsed : ScriptCount - 1];
                ++ScriptUsed;
                status = s->Reply;
                if (status != FW_NONE) {
                    for (i = 0; i < s->EventCount; ++i) {
                        at = s->Events[i].AtMs;
                        FwQueueEvent(at, s->Events[i].Id, s->Events[i].Status);
                        if (s->Events[i].Rx)
                            FwQueueRx(at, s->Events[i].Rx, s->Events[i].RxLength, 0, FALSE);
                    }
                }
            } else if (id == 131073) {
                status = DisconnectReply;
                if (status == 0 && DisconnectEvent) FwQueueEvent(1, DisconnectEvent, 0);
            } else if (id == 65551) {
                ScanActive = TRUE; ScanStart = (ULONG)Clock;
                ScanSpoiled = Second.On;
                if (ScanSpoiled) ++Second.Scans;
            }
            if (status != FW_NONE && ItemCount < RTL_NUMBER_OF(Items)) {
                FW_ITEM *it = &Items[ItemCount++];
                RtlZeroMemory(it, FIELD_OFFSET(FW_ITEM, Bytes));
                it->Due = Clock; it->Order = ++ItemOrder; it->Kind = 1; it->Ring = 2;
                it->Id = id; it->Sequence = c->Sequence; it->Status = (USHORT)status;
                it->Interface = p[13];
                if (id == 8 && it->Interface == 1 && !status) {
                    it->Length = sizeof(AwdlDefaults);
                    RtlCopyMemory(it->Bytes, AwdlDefaults, sizeof(AwdlDefaults));
                }
                for (i = 0; i < ReplyPayloadCount; ++i)
                    if (ReplyPayload[i].Command == id && !second) {
                        it->Length = ReplyPayload[i].Size;
                        RtlCopyMemory(it->Bytes, ReplyPayload[i].Bytes, it->Length);
                    }
            }
            if (second) {
                /* no events */
            } else if (status == 0 && id == 65551) {
                for (i = 0; i < ApCount; ++i) {
                    FW_ITEM *it = ItemCount < RTL_NUMBER_OF(Items) ? &Items[ItemCount++] : NULL;
                    if (!it) break;
                    RtlZeroMemory(it, FIELD_OFFSET(FW_ITEM, Bytes));
                    it->Due = Clock + 1; it->Order = ++ItemOrder; it->Kind = 3; it->Ring = 4; it->Id = i;
                }
                for (i = 0; i < (ScanSpoiled ? 6u : 8u); ++i) FwQueueEvent(ScanTime, 0x80000030, 0);
            } else if (status == 0 && id == 65537) {
                FwQueueEvent(1, 0x80000005, ScanSpoiled); /* status 1: the worst that may come */
            }
        } else {
            ModelError("firmware model: command transcript bound");
        }
        CommandSeen = (USHORT)((slot + 1) % 64);
        Indices[1][1] = CommandSeen; /* firmware fetched the command */
    }
}
VOID CenPublish(CEN_DEVICE *C, ULONG A, USHORT R, USHORT V) {
    UNREFERENCED_PARAMETER(C);
    if (A > 3 || R >= 1024) { ModelError("firmware model: index publish out of range"); return; }
    Indices[A][R] = V;
    if (A == 3 && R == 1) CaptureCommands(V);
}
VOID CenDoorbell(CEN_DEVICE *C, ULONG R, ULONG V) {
    UNREFERENCED_PARAMETER(V);
    if (InterlockedCompareExchange(&C->StandbyQuiet, 0, 0)) return;
    if (C->Faulted) { CenFaultAt(C, STATUS_DEVICE_CONFIGURATION_ERROR, 0xfe0003u); return; }
    ++Doorbells;
    if (R == 0x1004) ++ControlDoorbells;
    if (R == 0x1030 || R == 0x1050) ++DataDoorbells;
}
NTSTATUS CenMessage(CEN_DEVICE *C, const VOID *M, USHORT L) {
    const UCHAR *m = M;
    if (!L || L > 512 || !m || !C->Running || !CenHealthy(C)) return STATUS_INVALID_DEVICE_STATE;
    if (m[0] == 3) { /* closes a transfer ring; the driver has only one to close */
        if (L == 4 && !m[1] && CenGet16(m + 2) == 31 && Second.Ring) Second.Ring = FALSE;
        else ++Second.Wrong;
        return STATUS_SUCCESS;
    }
    if (m[0] == 1 && CenGet16(m + 4) == 31) {
        if (Second.On && !Second.Ring && !Indices[1][31] && !Indices[3][31]) Second.Ring = TRUE;
        else ++Second.Wrong;
    }
    if (RingOpenCount < RTL_NUMBER_OF(RingOpens)) {
        FW_RING_OPEN *o = &RingOpens[RingOpenCount++];
        o->Kind = m[0]; o->Id = CenGet16(m + 4); o->Length = L;
        o->Offset = (ULONG)(FwGet64(m + 8) - FW_DEVICE_ADDRESS); o->Commands = CommandCount;
        RtlZeroMemory(o->Bytes, sizeof(o->Bytes));
        RtlCopyMemory(o->Bytes, m, L > sizeof(o->Bytes) ? sizeof(o->Bytes) : L);
    }
    if (m[0] == 1 && CenGet16(m + 4) == 12) RxSlots = CenGet16(m + 0x18);
    if (m[0] == 2 && CenGet16(m + 4) == 18) OtherOpen = TRUE;
    if (m[0] == 1 && CenGet16(m + 4) >= 24) ReplayHex("ring-open", m, L);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------- model */
static BOOLEAN WriteControl(USHORT Ring, ULONG Id, USHORT Sequence, USHORT Status,
                            const UCHAR *Payload, ULONG Size, UCHAR Interface) {
    USHORT slot = Producer[Ring];
    UCHAR *d = Window + FW_TR_CONTROL(Ring) + slot * 16;
    UCHAR *p = Window + FwControlBuffer[Ring] + slot * 2048;
    if (CenGet32(d) != (1u | (2048u << 8)) || (d[15] & 4) ||
        FwGet64(d + 4) != FW_DEVICE_ADDRESS + FwControlBuffer[Ring] + slot * 2048u || Size + 24 > 2048) {
        return FALSE; /* host has not posted this slot yet */
    }
    RtlZeroMemory(p, 2048);
    p[13] = Interface; CenPut16(p + 14, Status);
    CenPut16(p + 16, (USHORT)(Size + 24));
    CenPut16(p + 18, Sequence);
    CenPut32(p + 20, Id);
    if (Size) RtlCopyMemory(p + 24, Payload, Size);
    d[15] |= 4;
    Producer[Ring] = (USHORT)((slot + 1) % FwControlSlots[Ring]);
    if (Ring == 3) ReplayHex("aci-event", p, 24);
    return TRUE;
}
static ULONG BuildFrame(const FW_AP *Ap, UCHAR *F) {
    ULONG n = 0, i;
    static const UCHAR rates[] = {0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c};
    RtlZeroMemory(F, 256);
    F[0] = Ap->Probe ? 0x50 : 0x80;
    for (i = 0; i < 6; ++i) F[4 + i] = Ap->Probe ? Device.Address[i] : 0xff;
    RtlCopyMemory(F + 10, Ap->Bssid, 6); RtlCopyMemory(F + 16, Ap->Bssid, 6);
    n = 24;
    for (i = 0; i < 8; ++i) F[n + i] = (UCHAR)(0x10 + i); /* timestamp */
    n += 8; F[n++] = 100; F[n++] = 0; F[n++] = Ap->Rsn ? 0x11 : 0x01; F[n++] = 0;
    F[n++] = 0; F[n++] = Ap->SsidLength; RtlCopyMemory(F + n, Ap->Ssid, Ap->SsidLength); n += Ap->SsidLength;
    F[n++] = 1; F[n++] = sizeof(rates); RtlCopyMemory(F + n, rates, sizeof(rates)); n += sizeof(rates);
    F[n++] = 3; F[n++] = 1; F[n++] = Ap->Channel;
    if (Ap->Rsn) {
        static const UCHAR ciphers[] = {1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4};
        static const UCHAR tail[] = {0, 0, 0, 0x0f, 0xac, 6};
        static const UCHAR suites[3][2] = {{FW_AP_PSK, 2}, {FW_AP_SAE, 8}, {FW_AP_PSK256, 6}};
        UCHAR akms = Ap->Akms ? Ap->Akms : FW_AP_PSK;
        ULONG start = n, count;
        F[n++] = 48; F[n++] = 0;
        RtlCopyMemory(F + n, ciphers, sizeof(ciphers)); n += sizeof(ciphers);
        count = n; F[n++] = 0; F[n++] = 0;
        for (i = 0; i < 3; ++i)
            if (akms & suites[i][0]) { F[n++] = 0; F[n++] = 0x0f; F[n++] = 0xac; F[n++] = suites[i][1]; ++F[count]; }
        F[n++] = (UCHAR)Ap->RsnCapabilities; F[n++] = (UCHAR)(Ap->RsnCapabilities >> 8);
        if (Ap->RsnTail) { RtlCopyMemory(F + n, tail, sizeof(tail)); n += sizeof(tail); }
        F[start + 1] = (UCHAR)(n - start - 2);
    }
    if (Ap->Vendor) {
        static const UCHAR vendor[] = {221, 9, 0x02, 0x00, 0x01, 0x77, 0x31, 0x42, 0x53, 0x64, 0x75};
        RtlCopyMemory(F + n, vendor, sizeof(vendor)); n += sizeof(vendor);
    }
    return n;
}
static BOOLEAN DeliverRx(const FW_ITEM *It) {
    USHORT ring = It->Interface && OtherOpen ? 210 : 207;
    USHORT slot = Indices[1][12], head = Indices[0][ring];
    UCHAR *d = Window + FW_TR_RX + slot * 16, *c;
    ULONG offset, total = It->Padding + It->Length;
    USHORT cookie;
    if (slot >= RxSlots || head >= RxSlots) { ModelError("firmware model: RX indices out of range"); return TRUE; }
    if (slot == Indices[3][12]) { ++RxNoBuffer; return TRUE; } /* no posted buffer: firmware drops */
    cookie = CenGet16(d + 12);
    offset = (ULONG)(FwGet64(d + 4) - FW_DEVICE_ADDRESS);
    if ((CenGet32(d) & 0xff) != 1 || (CenGet32(d) >> 8) < total || !cookie ||
        offset > WindowLength - 4096) {
        ModelError("firmware model: malformed RX buffer post");
        return TRUE;
    }
    RtlZeroMemory(Window + offset, total);
    RtlCopyMemory(Window + offset + It->Padding, It->Bytes, It->Length);
    /* Footer bit 24 with room for it: an extended prefix whose 16-bit value at
     * +2 is the frame offset (Linux data_rx_frame). Bit 24 with no padding
     * leaves the frame's own bytes there. */
    if (It->Bit24 && It->Padding >= 4) CenPut16(Window + offset + 2, (USHORT)It->Padding);
    c = Window + (ring == 210 ? FW_CR_OTHER : FW_CR_RX) + head * 32;
    RtlZeroMemory(c, 32);
    CenPut32(c, 12u << 16);
    CenPut16(c + 4, cookie);
    CenPut16(c + 6, (USHORT)total);
    CenPut32(c + 12, (It->Padding << 12) | ((ULONG)It->Interface << 8) | (It->Bit24 ? 1u << 24 : 0));
    if (It->Bad) CenPut32(c + 8, 1);
    Indices[1][12] = (USHORT)((slot + 1u) % RxSlots);
    Indices[0][ring] = (USHORT)((head + 1u) % RxSlots);
    return TRUE;
}
static BOOLEAN DeliverTxCompletion(const FW_ITEM *It) {
    USHORT head = Indices[0][192];
    UCHAR *e;
    if (head >= 2048) { ModelError("firmware model: CR192 head out of range"); return TRUE; }
    e = Window + FW_CR_TX + head * 32;
    RtlZeroMemory(e, 32);
    CenPut32(e, ((ULONG)It->Ring << 16) | 0x100u);
    CenPut16(e + 4, It->Cookie);
    CenPut16(e + 9, 1);
    e[12] = (UCHAR)It->Status;
    Indices[0][192] = (USHORT)((head + 1) % 2048);
    ReplayHex("cr192-completion", e, 32);
    return TRUE;
}
static VOID ScanTx(USHORT Ring) {
    ULONG base = Ring == 24 ? FW_TR_EAPOL : FW_TR_DATA, r = RingIndex(Ring);
    ULONG slots = Ring == 24 ? FW_EAPOL_SLOTS : FW_TX_SLOTS;
    while (!TxHold[r] && Indices[1][Ring] != Indices[3][Ring]) {
        USHORT slot = Indices[1][Ring];
        const UCHAR *d = Window + base + slot * 32;
        FW_TX *t = TxCount < RTL_NUMBER_OF(TxLog) ? &TxLog[TxCount++] : NULL;
        ULONG length = CenGet32(d) >> 8;
        UINT64 offset = FwGet64(d + 4) - FW_DEVICE_ADDRESS;
        if (slot >= slots || Indices[3][Ring] >= slots) { ModelError("firmware model: TX indices out of range"); return; }
        if (!t) { ModelError("firmware model: TX transcript bound"); return; }
        RtlZeroMemory(t, sizeof(*t));
        t->Ring = Ring; t->Slot = slot; t->Cookie = CenGet16(d + 12); t->Length = length; t->Time = Clock;
        RtlCopyMemory(t->Descriptor, d, 32);
        t->Valid = length >= 14 && length <= 2048 && offset < sizeof(Window) && offset + length <= sizeof(Window);
        if (t->Valid) RtlCopyMemory(t->Bytes, Window + offset, length);
        ReplayHex(Ring == 24 ? "tr24-descriptor" : "tr25-descriptor", d, 32);
        if (t->Valid) ReplayHex(Ring == 24 ? "tr24-frame" : "tr25-frame", t->Bytes, length);
        Indices[1][Ring] = (USHORT)((slot + 1u) % slots);
        if (!TxSilent[r] && ItemCount < RTL_NUMBER_OF(Items)) {
            FW_ITEM *it = &Items[ItemCount++];
            RtlZeroMemory(it, FIELD_OFFSET(FW_ITEM, Bytes));
            it->Due = Clock + 1; it->Order = ++ItemOrder; it->Kind = 5; it->Ring = Ring;
            it->Cookie = t->Cookie; it->Status = TxStatus[r];
        }
    }
}
VOID FwStep(void) {
    for (;;) {
        ULONG i, best = MAXULONG;
        BOOLEAN done = TRUE;
        for (i = 0; i < ItemCount; ++i)
            if (Items[i].Due <= Clock && (best == MAXULONG || Items[i].Due < Items[best].Due ||
                                          (Items[i].Due == Items[best].Due && Items[i].Order < Items[best].Order)))
                best = i;
        if (best == MAXULONG) break;
        {
            FW_ITEM *it = &Items[best];
            switch (it->Kind) {
            case 1: done = WriteControl(2, it->Id, it->Sequence, it->Status, it->Length ? it->Bytes : NULL, it->Length, it->Interface); break;
            case 2:
                done = WriteControl(3, it->Id, 0, it->Status, it->Length ? it->Bytes : NULL, it->Length, it->Interface);
                if (done && it->Id == 0x80000005 && !it->Interface) ScanActive = FALSE;
                break;
            case 3: {
                UCHAR frame[256], payload[96 + 256];
                ULONG n = BuildFrame(&Aps[it->Id], frame);
                RtlZeroMemory(payload, sizeof(payload));
                payload[0x16] = (UCHAR)-48; payload[0x17] = (UCHAR)-60;
                RtlCopyMemory(payload + 96, frame, n);
                done = WriteControl(4, 0, 0, 0, payload, 96 + n, Aps[it->Id].Interface);
                break;
            }
            case 4: done = DeliverRx(it); break;
            case 5: done = DeliverTxCompletion(it); break;
            case 6: done = WriteControl(4, 0, 0, 0, it->Bytes, it->Length, 1); break;
            default: break;
            }
            if (!done) break; /* ring not posted yet: retry on a later step */
            IrqRaise = TRUE;
            Items[best] = Items[--ItemCount];
        }
    }
    ScanTx(24);
    ScanTx(25);
    if (IrqRaise) {
        IrqRaise = FALSE;
        if (IrqNotify && !IrqMuted) OsInterrupt(IrqNotify, IrqContext);
    }
    if (FwTickHook && !InHook) {
        InHook = TRUE;
        FwTickHook(Clock);
        InHook = FALSE;
    }
}
VOID FwAdvance(ULONG Ms) {
    while (Ms--) { ++Clock; FwStep(); }
}
ULONGLONG FwNow(void) { return Clock; }
VOID FwQueueEvent(ULONG DelayMs, ULONG Id, USHORT Status) {
    FW_ITEM *it;
    if (ItemCount >= RTL_NUMBER_OF(Items)) { ModelError("firmware model: event queue bound"); return; }
    it = &Items[ItemCount++];
    RtlZeroMemory(it, FIELD_OFFSET(FW_ITEM, Bytes));
    it->Due = Clock + DelayMs; it->Order = ++ItemOrder; it->Kind = 2; it->Ring = 3;
    it->Id = Id; it->Status = Status; it->Interface = ItemInterface;
}
VOID FwQueueRx(ULONG DelayMs, const UCHAR *Frame, ULONG Length, ULONG Padding, BOOLEAN Bit24) {
    FW_ITEM *it;
    if (ItemCount >= RTL_NUMBER_OF(Items) || Length > sizeof(it->Bytes) || Padding > 15) {
        ModelError("firmware model: RX queue bound");
        return;
    }
    it = &Items[ItemCount++];
    RtlZeroMemory(it, FIELD_OFFSET(FW_ITEM, Bytes));
    it->Due = Clock + DelayMs; it->Order = ++ItemOrder; it->Kind = 4;
    it->Padding = Padding; it->Bit24 = Bit24; it->Length = Length; it->Interface = ItemInterface;
    RtlCopyMemory(it->Bytes, Frame, Length);
}
VOID FwSetInterface(UCHAR Interface) { ItemInterface = Interface; }
VOID FwSecondEvent(ULONG Id, UCHAR State) {
    FW_ITEM *it;
    if (ItemCount >= RTL_NUMBER_OF(Items)) { ModelError("firmware model: event queue bound"); return; }
    it = &Items[ItemCount++];
    RtlZeroMemory(it, FIELD_OFFSET(FW_ITEM, Bytes));
    it->Due = Clock; it->Order = ++ItemOrder; it->Kind = 2; it->Ring = 3;
    it->Id = Id; it->Interface = 1; it->Length = 8;
    RtlZeroMemory(it->Bytes, 8); it->Bytes[4] = State;
}
VOID FwSecondFrame(const UCHAR *Payload, ULONG Size) {
    FW_ITEM *it;
    if (ItemCount >= RTL_NUMBER_OF(Items) || Size > 2024) { ModelError("firmware model: frame bound"); return; }
    it = &Items[ItemCount++];
    RtlZeroMemory(it, FIELD_OFFSET(FW_ITEM, Bytes));
    it->Due = Clock; it->Order = ++ItemOrder; it->Kind = 6; it->Ring = 4; it->Length = Size;
    if (Size) RtlCopyMemory(it->Bytes, Payload, Size);
}
VOID FwReset(void) {
    ItemInterface = 0;
    RtlZeroMemory(&Device, sizeof(Device));
    RtlZeroMemory(Window, WindowUsed);
    WindowUsed = WindowLength; RxSlots = 0; OtherOpen = FALSE;
    RtlZeroMemory(&Second, sizeof(Second));
    RtlZeroMemory(Indices, sizeof(Indices));
    RtlZeroMemory(Producer, sizeof(Producer));
    Clock = 100;
    CommandCount = CommandSeen = TxCount = RingOpenCount = ItemCount = ItemOrder = 0;
    IrqMuted = IrqRaise = FALSE; IrqNotify = NULL; IrqContext = NULL; IrqUnregisterHook = NULL; DataDoorbells = 0;
    Recoveries = Quiesces = Frees = Releases = ModelErrors = RxNoBuffer = Doorbells = ControlDoorbells = 0;
    RecoveryCapture = FALSE;
    Exec = 2;
    ScriptCount = 1; ScriptUsed = 0; ScriptDefault = TRUE;
    RtlZeroMemory(Scripts, sizeof(Scripts));
    Scripts[0].Reply = 0; Scripts[0].EventCount = 1;
    Scripts[0].Events[0].AtMs = 5; Scripts[0].Events[0].Id = 0x80000001;
    DisconnectReply = 0; DisconnectEvent = 0x80000003;
    ReplyPolicyCount = 0; ReplyPayloadCount = 0;
    TxHold[0] = TxHold[1] = TxSilent[0] = TxSilent[1] = FALSE;
    TxStatus[0] = TxStatus[1] = 0;
    ScanActive = FALSE; ScanStart = 0; ScanTime = 2;
    FwTickHook = NULL;
}
static UCHAR ContextMemory[0x1000];
struct _WIFI_DEVICE *FwDevice(void) { return &Device; }
VOID FwBind(PVOID DeviceHandle, PVOID Lock, PVOID Timer) {
    static const UCHAR address[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    Device.Bus.Device = (WDFDEVICE)DeviceHandle;
    Device.Bus.Lock = (WDFWAITLOCK)Lock;
    Device.Timer = (WDFTIMER)Timer;
    Device.Stopping = 1; /* WifiAddSteps: stopped until D0 entry */
    KeInitializeSpinLock(&Device.QueueLock);
    KeInitializeSpinLock(&Device.DataLock);
    CenFifoInitialize(&Device.Tx);
    CenFifoInitialize(&Device.Rx);
    RtlCopyMemory(Device.Address, address, 6);
    Device.Country[0] = 'U'; Device.Country[1] = 'S'; Device.Country[2] = 1;
    Device.CountryValid = TRUE; Device.CountryPinned = TRUE;
    Device.CountrySource = APPLE_WIFI_COUNTRY_SRC_REGISTRY;
    Device.Bus.Lease = &Device;
    Device.Bus.Function = CEN_ALPHA;
    Device.Bus.Bar = (PUCHAR)(ULONG_PTR)0xb80200000ULL;
    Device.Bus.BarLength = 0x4000;
    Device.Bus.ExecRegister = 8;
    Device.Bus.IpcRegister = 12;
    Device.Bus.Window.Va = Window;
    Device.Bus.Window.DeviceAddress = FW_DEVICE_ADDRESS;
    Device.Bus.Window.Length = WindowLength;
    Device.Bus.Window.Token = (PVOID)1;
    Device.Bus.Context.Token = (PVOID)2;
    /* Production checks Context.Va before taking the NetAdapterCx fast paths
     * (WifiAdvanceTx/Rx post and drain the data rings directly). The model
     * keeps the ring indices in Indices[] (CenIndex/CenRawIndex/CenPublish
     * above), so the context only has to exist for those paths to run as they
     * do on hardware. */
    Device.Bus.Context.Va = ContextMemory;
    Device.Bus.Context.Length = sizeof(ContextMemory);
    Device.Bus.Platform.Header.Size = sizeof(CEN_PLATFORM_INTERFACE);
    Device.Bus.Platform.Header.Version = CEN_PLATFORM_VERSION;
    Device.Bus.Platform.Header.InterfaceDereference = FwDeref;
    Device.Bus.Platform.Quiesce = FwQuiesce;
    Device.Bus.Platform.Free = FwFree;
    Device.Bus.Platform.Release = FwRelease;
    Device.Bus.Platform.RequestRecovery = FwRecovery;
    if (IrqOn) Device.Bus.RegisterInterrupt = FwRegisterInterrupt;
    Device.Bus.Published = TRUE;
    Device.Bus.Running = TRUE; /* CenStart completed (not modelled) */
    /* WifiPrepare loads the registry tunables before the capabilities; the
     * fake registry has none, so this is the shipping defaults. */
    WifiTuneLoad(&Device);
}
/* Production radio start against the firmware model. WifiEnter itself is not
 * run: CenStart's register handshake is outside this model. */
NTSTATUS FwRadioStart(void) { return WifiRadioStart(&Device); }
VOID FwSetAps(const FW_AP *A, ULONG Count) {
    ApCount = Count > RTL_NUMBER_OF(Aps) ? RTL_NUMBER_OF(Aps) : Count;
    RtlCopyMemory(Aps, A, ApCount * sizeof(*A));
}
/* The first script a scenario sets replaces FwReset's default (status-0 reply
 * and association); it must not queue behind it, or the scenario's first
 * connect would run the default instead of the script under test. Later calls
 * queue, and once every queued script has been used the next call starts a
 * new queue. */
VOID FwSetConnectScript(const FW_CONNECT_SCRIPT *S) {
    if (ScriptDefault || ScriptUsed >= ScriptCount) { ScriptCount = 0; ScriptUsed = 0; ScriptDefault = FALSE; }
    if (ScriptCount < RTL_NUMBER_OF(Scripts)) Scripts[ScriptCount++] = *S;
}
VOID FwSetReply(ULONG Command, LONG Status) {
    ULONG i;
    for (i = 0; i < ReplyPolicyCount; ++i)
        if (ReplyPolicy[i].Command == Command) { ReplyPolicy[i].Status = Status; return; }
    if (ReplyPolicyCount < RTL_NUMBER_OF(ReplyPolicy)) {
        ReplyPolicy[ReplyPolicyCount].Command = Command;
        ReplyPolicy[ReplyPolicyCount++].Status = Status;
    }
}
VOID FwSetReplyPayload(ULONG Command, const UCHAR *Payload, ULONG Size) {
    if (ReplyPayloadCount < RTL_NUMBER_OF(ReplyPayload) && Size <= sizeof(ReplyPayload[0].Bytes)) {
        ReplyPayload[ReplyPayloadCount].Command = Command;
        ReplyPayload[ReplyPayloadCount].Size = Size;
        RtlCopyMemory(ReplyPayload[ReplyPayloadCount++].Bytes, Payload, Size);
    }
}
/* The answer to a command that got none (FW_NONE), as if it had come now. */
VOID FwAnswerLate(ULONG Command) {
    LONG at = -1; ULONG i;
    for (i = 0; i < CommandCount; ++i) if (Commands[i].Id == Command) at = (LONG)i;
    if (at < 0 || ItemCount >= RTL_NUMBER_OF(Items)) { ModelError("firmware model: no command to answer"); return; }
    {
        FW_ITEM *it = &Items[ItemCount++];
        RtlZeroMemory(it, FIELD_OFFSET(FW_ITEM, Bytes));
        it->Due = Clock; it->Order = ++ItemOrder; it->Kind = 1; it->Ring = 2;
        it->Id = Command; it->Sequence = Commands[at].Sequence; it->Interface = Commands[at].Bytes[13];
        if (Command == 8) { it->Length = sizeof(AwdlDefaults); RtlCopyMemory(it->Bytes, AwdlDefaults, sizeof(AwdlDefaults)); }
    }
}
VOID FwQueueRxBad(ULONG DelayMs) {
    UCHAR frame[14] = {0};
    FwQueueRx(DelayMs, frame, sizeof(frame), 0, FALSE);
    if (ItemCount) Items[ItemCount - 1].Bad = TRUE;
}
VOID FwSetDisconnect(LONG ReplyStatus, ULONG EventId) { DisconnectReply = ReplyStatus; DisconnectEvent = EventId; }
VOID FwSetTxHold(USHORT Ring, BOOLEAN Hold) { TxHold[RingIndex(Ring)] = Hold; }
VOID FwSetTxStatus(USHORT Ring, UCHAR Status) { TxStatus[RingIndex(Ring)] = Status; }
VOID FwSetTxSilent(USHORT Ring, BOOLEAN Silent) { TxSilent[RingIndex(Ring)] = Silent; }
VOID FwSetExec(ULONG Value) { Exec = Value; }
ULONG FwCommandCount(void) { return CommandCount; }
const FW_COMMAND *FwCommand(ULONG I) { return I < CommandCount ? &Commands[I] : NULL; }
ULONG FwCountCommand(ULONG Id) {
    ULONG i, n = 0;
    for (i = 0; i < CommandCount; ++i) n += Commands[i].Id == Id;
    return n;
}
LONG FwFindCommand(ULONG Id, ULONG From) {
    ULONG i;
    for (i = From; i < CommandCount; ++i) if (Commands[i].Id == Id) return (LONG)i;
    return -1;
}
ULONG FwTxCount(void) { return TxCount; }
const FW_TX *FwTx(ULONG I) { return I < TxCount ? &TxLog[I] : NULL; }
ULONG FwRingOpenCount(void) { return RingOpenCount; }
const FW_RING_OPEN *FwRingOpen(ULONG I) { return I < RingOpenCount ? &RingOpens[I] : NULL; }
ULONG FwRecoveryRequests(void) { return Recoveries; }
BOOLEAN FwRecoveryCapture(void) { return RecoveryCapture; }
ULONG FwQuiesceCalls(void) { return Quiesces; }
ULONG FwModelErrors(void) { return ModelErrors; }
ULONG FwRxNoBuffer(void) { return RxNoBuffer; }
ULONG FwRxDropped(void) { return Device.RxDropped; }
ULONG FwPendingItems(void) { return ItemCount; }
BOOLEAN FwScanActiveInFirmware(void) { return ScanActive; }
VOID FwSetScanTime(ULONG Ms) { ScanTime = Ms; }
ULONG FwScanStartTime(void) { return ScanStart; }
const UCHAR *FwWindow(void) { return Window; }
SIZE_T FwWindowSize(void) { return WindowUsed; }
VOID FwSetWindow(ULONG Length) { WindowLength = Length; }
VOID FwSetIndex(ULONG Array, USHORT Ring, USHORT Value) { Indices[Array][Ring] = Value; }
const FW_SECOND *FwSecond(void) { return &Second; }
VOID FwAwdlRecord(ULONG Record[FW_AWDL_RECORD]) { C_ASSERT(WIFI_AWDL_RECORD == FW_AWDL_RECORD); (void)WifiAwdlSnapshot(&Device, Record); }
VOID FwSetCountry(const char *Alpha2) {
    Device.CountryValid = Alpha2 != NULL;
    if (Alpha2) { Device.Country[0] = (UCHAR)Alpha2[0]; Device.Country[1] = (UCHAR)Alpha2[1]; }
}
USHORT FwIndex(ULONG Array, USHORT Ring) { return Indices[Array][Ring]; }
/* A completion on ring 18 that names a buffer the firmware does not have. */
VOID FwForeignBuffer(USHORT Cookie) {
    UCHAR *c = Window + FW_CR_OTHER + Indices[0][210] * 32;
    RtlZeroMemory(c, 32);
    CenPut32(c, 12u << 16); CenPut16(c + 4, Cookie); CenPut16(c + 6, 64);
    Indices[0][210] = (USHORT)((Indices[0][210] + 1u) % RxSlots);
    IrqRaise = TRUE;
}
/* Entries on ring 78 or 79, as many as fit now: a full ring stops the firmware. */
ULONG FwOtherEvents(USHORT Id, ULONG Count) {
    USHORT v = Id == 78 ? 194 : 195;
    ULONG n;
    for (n = 0; n < Count && (Indices[0][v] + 1u) % FW_EVENT_SLOTS != Indices[2][v]; ++n) {
        UCHAR *c = Window + FW_CR_EVENTS(Id) + Indices[0][v] * 32;
        RtlFillMemory(c, 32, 0xa5);
        Indices[0][v] = (USHORT)((Indices[0][v] + 1u) % FW_EVENT_SLOTS);
    }
    if (n) IrqRaise = TRUE;
    return n;
}
/* The receive buffers the firmware has now: how many different ones, and where. */
ULONG FwRxPool(ULONG *First, ULONG *Last) {
    static UCHAR seen[sizeof(Window) / 4096];
    ULONG n = 0;
    USHORT i;
    RtlZeroMemory(seen, sizeof(seen));
    *First = MAXULONG; *Last = 0;
    for (i = Indices[1][12]; i != Indices[3][12]; i = (USHORT)((i + 1u) % RxSlots)) {
        const UCHAR *d = Window + FW_TR_RX + i * 16;
        UINT64 a = FwGet64(d + 4) - FW_DEVICE_ADDRESS;
        if ((a & 4095) || a > WindowLength - 4096 || CenGet32(d) != (1u | (4096u << 8)) || seen[a / 4096]) return 0;
        seen[a / 4096] = 1; ++n;
        if (a < *First) *First = (ULONG)a;
        if (a > *Last) *Last = (ULONG)a;
    }
    return n;
}
const UCHAR *FwDeviceBytes(void) { return (const UCHAR *)&Device; }
SIZE_T FwDeviceSize(void) { return sizeof(Device); }
BOOLEAN FwFaulted(void) { return Device.Bus.Faulted; }
BOOLEAN FwReady(void) { return Device.Ready; }
VOID FwSetReady(BOOLEAN Ready) { Device.Ready = Ready; }
VOID FwSetStopping(LONG Stopping) { InterlockedExchange(&Device.Stopping, Stopping); }
ULONG FwControlDoorbells(void) { return ControlDoorbells; }
ULONG FwDataDoorbells(void) { return DataDoorbells; }
VOID FwInterruptStart(void) { WifiInterruptStart(&Device); }
VOID FwSetDisplayOff(LONG Off) { InterlockedExchange(&Device.DisplayOff, Off); }
VOID FwSetDataTimer(PVOID Timer) { Device.DataTimer = (WDFTIMER)Timer; }
VOID FwIrq(FW_IRQ *I) {
    ULONG r[WIFI_INTERRUPT_RECORD];
    (void)WifiInterruptSnapshot(&Device, r);
    I->Taken = r[1] & 1; I->Live = (r[1] >> 8) & 1; I->Off = (r[1] >> 16) & 1;
    I->Count = r[2]; I->Polls = r[3]; I->DataPasses = r[4]; I->Late = r[5]; I->Missed = r[6];
}
