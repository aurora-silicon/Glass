/* SPDX-License-Identifier: MIT */
/* The firmware's second interface (AWDL): FAILURE-MODES.md section N. Included by
 * native-replay.cpp after native-power-save.inc, whose helpers it uses. */
static VOID OtherEvents(ULONG Rounds, ULONG Gap) {
    static const struct { ULONG Id; USHORT Status; } events[] = {
        {0x80000000, 1}, {0x80000001, 0}, {0x80000003, 0}, {0x80000004, 0}, {0x80000000, 0}};
    FwSetInterface(1);
    for (ULONG k = 0; k < Rounds; ++k)
        for (ULONG i = 0; i < RTL_NUMBER_OF(events); ++i) FwQueueEvent(1 + k * Gap, events[i].Id, events[i].Status);
    FwSetInterface(0);
}
static VOID OtherFrame(ULONG DelayMs, const UCHAR *Frame, ULONG Length) {
    FwSetInterface(1);
    FwQueueRx(DelayMs, Frame, Length, 0, FALSE);
    FwSetInterface(0);
}
static BOOLEAN Listed(const UCHAR *Bssid) {
    for (LONG i = OsFindIndication(WDI_INDICATION_BSS_ENTRY_LIST, 0); i >= 0;
         i = OsFindIndication(WDI_INDICATION_BSS_ENTRY_LIST, (ULONG)i + 1)) {
        const OS_INDICATION *n = OsIndication((ULONG)i);
        for (ULONG k = 0; k + 6 <= n->Length; ++k)
            if (!memcmp(n->Bytes + k, Bssid, 6)) return TRUE;
    }
    return FALSE;
}
static void ScenarioInterfaceEvents(void) {
    Scenario("events of the second interface");
    if (!Boot()) { Teardown(); return; }
    FW_CONNECT_SCRIPT s = Script(0);
    AddEvent(s, 80, 0x80000001, 0);
    FwSetConnectScript(&s);
    ULONGLONG start = FwNow();
    OtherEvents(15, 5);
    ConnectRun c = StartConnect(Wpa2());
    FinishConnect(c);
    OsPump(5);
    LONG join = FwFindCommand(131072, c.CommandFrom);
    ReplayCheck("N1", join >= 0 && FwCommand((ULONG)join)->Time < start + 60 && Succeeded(c) &&
                          ConnectSlot(C_ASSOC_N) == 1 && ConnectSlot(C_DISC) == 0,
                "a join waits for its own association and ignores the other interface");
    if (!Succeeded(c)) { Teardown(); return; }
    ULONG from = OsIndicationCount();
    ProbePort();
    BOOLEAN waiting = GateState() == 1;
    OtherEvents(3, 2);
    OsPump(20);
    ProbePort();
    ReplayCheck("N1", waiting && GateState() == 1 && OsFindIndication(WDI_INDICATION_DISASSOCIATION, from) < 0,
                "the handshake goes on");
    BOOLEAN open = Keyed();
    OtherEvents(3, 2);
    OsPump(20);
    ProbePort();
    UCHAR f[256];
    ULONG n = Ipv4(f, TRUE, 0x21), rx = OsRxCount();
    FwQueueRx(1, f, n, 0, FALSE);
    OsPump(5);
    ReplayCheck("N1", open && GateState() == 2 && OsFindIndication(WDI_INDICATION_DISASSOCIATION, from) < 0 &&
                          RxDelivered(f, n, rx) >= 0 && !FwFaulted(),
                "an open port stays open and receives");
    Teardown();
}
static void ScenarioInterfaceScan(void) {
    Scenario("a management frame of the second interface during a scan");
    for (UCHAR k = 0; k < 2; ++k) {
        FW_AP aps[2] = {};
        for (ULONG i = 0; i < 2; ++i) {
            memcpy(aps[i].Bssid, i ? OpenBssid : ApBssid, 6);
            aps[i].Channel = i ? 6 : 36;
            aps[i].SsidLength = i ? sizeof(OpenSsid) - 1 : sizeof(ApSsid) - 1;
            memcpy(aps[i].Ssid, i ? OpenSsid : ApSsid, aps[i].SsidLength);
            aps[i].Rsn = !i;
        }
        aps[1].Interface = k;
        if (!BootWith(aps, 2)) { Teardown(); return; }
        ReplayCheck("N2", Listed(ApBssid) && Listed(OpenBssid) == !k,
                    k ? "the second interface's frame is not listed, the station's is" : "both frames of the station are listed");
        Teardown();
    }
}
/* One frame of each interface, then more frames of the second one than there
 * are receive buffers. Data says which path of the driver takes them. */
static VOID OtherFrames(BOOLEAN Data, const char *Text, const char *Buffers) {
    UCHAR f[256], g[256];
    ULONG n = Data ? Ipv4(f, TRUE, 0x31) : Eapol(f, TRUE, 0x31), m = Data ? Ipv4(g, TRUE, 0x32) : Eapol(g, TRUE, 0x32);
    ULONG from = OsRxCount(), noBuffer = FwRxNoBuffer();
    OtherFrame(1, f, n);
    FwQueueRx(1, g, m, 0, FALSE);
    OtherFrame(2, f, n);
    OsPump(10);
    ReplayCheck("N3", RxDelivered(f, n, from) < 0 && RxDelivered(g, m, from) >= 0 && OsRxCount() == from + 1, Text);
    for (ULONG k = 0; k < 20; ++k) {
        for (ULONG i = 0; i < 60; ++i) OtherFrame(1 + i / 8, f, n);
        OsPump(12);
    }
    from = OsRxCount();
    FwQueueRx(1, g, m, 0, FALSE);
    OsPump(10);
    ReplayCheck("N4", RxDelivered(g, m, from) >= 0 && FwRxNoBuffer() == noBuffer && !FwFaulted(), Buffers);
}
static void ScenarioInterfaceFrames(void) {
    Scenario("data frames of the second interface");
    if (!Associate("N3,N4")) { Teardown(); return; }
    OtherFrames(FALSE, "before the keys: only the station's frame reaches Windows",
                "before the keys: 1200 such frames later the station still receives");
    ReplayCheck("N3", Keyed(), "the handshake completes");
    OsPump(20);
    OtherFrames(TRUE, "on an open port: only the station's frame reaches Windows",
                "on an open port: 1200 such frames later the station still receives");
    Teardown();
}
/* ------------------------------------------- its memory and rings (N5-N20) */
static const char AwdlName[] = "AppleCentauriWifiAwdlV1";
/* Off: the value is absent, as after an installation. */
static VOID AwdlBoot(ULONG On, ULONG Window) { SetTune(On ? "WifiAwdl" : NULL, On); FwSetWindow(Window); }
static VOID AwdlDone(void) { SetTune(NULL, 0); FwSetWindow(0x1000000); }
static const FW_RING_OPEN *Opened(UCHAR Kind, USHORT Id) {
    const FW_RING_OPEN *found = NULL;
    for (ULONG i = 0; i < FwRingOpenCount(); ++i)
        if (FwRingOpen(i)->Kind == Kind && FwRingOpen(i)->Id == Id) {
            if (found) return NULL; /* once */
            found = FwRingOpen(i);
        }
    return found;
}
static USHORT Get16(const UCHAR *P) { return (USHORT)(P[0] | (P[1] << 8)); }
static ULONG OpenedSlots(const FW_RING_OPEN *O) { return Get16(O->Bytes + (O->Kind == 1 ? 0x18 : 0x10)); }
/* A completion ring as written down: every byte that is not named is 0. */
static BOOLEAN OpenedAs(USHORT Id, USHORT Vector, ULONG Offset, USHORT Slots, USHORT Pool, USHORT Bell, USHORT Irq,
                        UCHAR Interface) {
    const FW_RING_OPEN *o = Opened(2, Id);
    UCHAR m[0x2c + 10] = {2, 0, 4};
    if (!o || o->Length != sizeof(m)) return FALSE;
    m[4] = (UCHAR)Id; m[6] = (UCHAR)Vector;
    Put32(m + 8, 0x10000000 + Offset);
    m[0x10] = (UCHAR)Slots; m[0x11] = (UCHAR)(Slots >> 8);
    m[0x12] = (UCHAR)Pool; m[0x13] = (UCHAR)(Pool >> 8);
    m[0x14] = (UCHAR)Bell; m[0x18] = !Interface; m[0x1c] = (UCHAR)Irq;
    m[0x2d] = Interface;
    return !memcmp(o->Bytes, m, sizeof(m));
}
/* Open rings share no memory with each other, the buffers or the firmware's part. */
static BOOLEAN RingsApart(ULONG First, ULONG Last) {
    for (ULONG i = 0; i < FwRingOpenCount(); ++i) {
        const FW_RING_OPEN *a = FwRingOpen(i);
        ULONG from = a->Offset, to = from + OpenedSlots(a) * (a->Kind == 1 && a->Id <= 12 ? 16 : 32);
        if (to > FwWindowSize() || (from < 0xd00000 && to > 0x800000) || (from < Last + 4096 && to > First)) return FALSE;
        for (ULONG k = 0; k < i; ++k) {
            const FW_RING_OPEN *b = FwRingOpen(k);
            if (from < b->Offset + OpenedSlots(b) * (b->Kind == 1 && b->Id <= 12 ? 16 : 32) && to > b->Offset) return FALSE;
        }
    }
    return TRUE;
}
static BOOLEAN StationReceives(UCHAR Tag, BOOLEAN Data = TRUE) {
    UCHAR f[256];
    ULONG n = Data ? Ipv4(f, TRUE, Tag) : Eapol(f, TRUE, Tag), from = OsRxCount();
    FwQueueRx(1, f, n, 0, FALSE);
    OsPump(10);
    return RxDelivered(f, n, from) >= 0;
}
static void ScenarioAwdlOff(void) {
    static const struct { ULONG On, Window; const char *Text; } runs[] = {
        {0, 0x1000000, "not set: the station's rings with 512 places and none of the new ones"},
        {0, 0x2000000, "not set, a larger window: the same"},
        {1, 0x1000000, "set, but only 16 MiB to be had: the same"}};
    Scenario("the second interface's rings are not wanted or do not fit");
    for (ULONG i = 0; i < RTL_NUMBER_OF(runs); ++i) {
        ULONG first, last;
        const char *id = i == 2 ? "N6" : "N5";
        AwdlBoot(runs[i].On, runs[i].Window);
        BOOLEAN open = PortOpened(id);
        ReplayCheck(id, FwRxPool(&first, &last) == 511 && first == 0xe00000 && last == 0xe00000 + 510 * 4096 &&
                            OpenedAs(15, 207, 0x240000, 512, 12, 11, 8, 0) && OpenedAs(76, 192, 0x200000, 2048, 0xffff, 18, 3, 0) &&
                            Opened(1, 12) && OpenedSlots(Opened(1, 12)) == 512 && Opened(1, 12)->Offset == 0x520000 &&
                            !Opened(2, 18) && !Opened(2, 78) && !Opened(2, 79) && RingsApart(first, last),
                    runs[i].Text);
        ReplayCheck(id, open && StationReceives(0x35), "and the station receives");
        OsPump(11000);
        const OS_RECORD *r = OsLastRecord(AwdlName);
        ReplayCheck(id, runs[i].On ? r && r->Length == 4 * FW_AWDL_RECORD && !memcmp(r->Bytes, "CWA2", 4) && Get32(r->Bytes + 4) == 16 &&
                                         Get32(r->Bytes + 8) == 511 && !Get32(r->Bytes + 32)
                                   : !r,
                    runs[i].On ? "the record says 16 MiB, no rings, 511 buffers and not asked" : "there is no record of it");
        ReplayCheck("N19", !FwCountCommand(8), "the firmware is not asked for the interface");
        Teardown();
    }
    AwdlDone();
}
static void ScenarioAwdlMemory(void) {
    Scenario("the second interface's rings and memory");
    ULONG first, last;
    AwdlBoot(1, 0x2000000);
    if (!Associate("N7")) { Teardown(); AwdlDone(); return; }
    ReplayCheck("N7", FwRxPool(&first, &last) == 2047 && first >= 0x1000000 && last < 0x1800000 && RingsApart(first, last),
                "2047 different buffers in the second 16 MiB, nothing overlaps");
    ReplayCheck("N12", OpenedAs(18, 210, 0x260000, 2048, 12, 11, 8, 1) && OpenedAs(78, 194, 0x280000, 1024, 0xffff, 18, 4, 1) &&
                           OpenedAs(79, 195, 0x2a0000, 1024, 0xffff, 18, 7, 1),
                "rings 18, 78 and 79 are opened for interface 1");
    ReplayCheck("N12", OpenedAs(15, 207, 0x240000, 2048, 12, 11, 8, 0) && OpenedAs(76, 192, 0x200000, 2048, 0xffff, 18, 3, 0) &&
                           Opened(1, 12) && OpenedSlots(Opened(1, 12)) == 2048,
                "the station's rings stay the station's, the receive ones with 2048 places");
    BOOLEAN ok = TRUE;
    UCHAR g[256];
    ULONG noBuffer = FwRxNoBuffer(), m = Ipv4(g, TRUE, 0x3c), from = OsRxCount();
    for (ULONG k = 0; k < 42; ++k) {
        for (ULONG i = 0; i < 60; ++i) FwQueueRx(1 + i / 8, g, m, 0, FALSE);
        OsPump(12);
    }
    ReplayCheck("N8", OsRxCount() == from && FwIndex(2, 207) == 2520 - 2048 && FwRxPool(&first, &last) == 2047 &&
                          StationReceives(0x3d, FALSE),
                "before the keys: 2520 data frames are dropped, and every buffer is still there");
    ReplayCheck("N8", Keyed(), "the handshake completes");
    OsPump(20);
    for (ULONG k = 0; k < 84 && ok; ++k) {
        static UCHAR f[60][256];
        static ULONG n[60];
        OsForgetRx();
        for (ULONG i = 0; i < 60; ++i) {
            n[i] = Ipv4(f[i], TRUE, (UCHAR)i);
            f[i][n[i] - 1] = (UCHAR)k;
            FwQueueRx(1 + i / 8, f[i], n[i], 0, FALSE);
        }
        OsPump(12);
        ok = OsRxCount() == 60;
        for (ULONG i = 0; i < 60 && ok; ++i)
            ok = !OsRx(i)->Ignore && OsRx(i)->Length == n[i] && !memcmp(OsRx(i)->Bytes, f[i], n[i]);
    }
    ReplayCheck("N8", ok && FwRxNoBuffer() == noBuffer && FwRxPool(&first, &last) == 2047 && !FwFaulted(),
                "5040 frames arrive in order and complete, and every buffer is still there");
    OsForgetRx();
    OsSetRxPosting(FALSE);
    for (ULONG i = 0; i < 90; ++i) FwQueueRx(1 + i / 8, g, m, 0, FALSE);
    OsPump(20);
    BOOLEAN waiting = FwIndex(2, 207) >= 512 && FwIndex(2, 207) != FwIndex(0, 207);
    ULONG size = 0, dropped = FwRxDropped();
    Send(WDI_TASK_DISCONNECT, DisconnectM1(&size, ++Tid), &size);
    OsPump(50);
    ReplayCheck("N8", waiting && FwIndex(2, 207) == FwIndex(0, 207) && FwRxPool(&first, &last) == 2047 &&
                          FwRxDropped() == dropped && !FwFaulted(),
                "a disconnect takes the waiting frames itself and gives their buffers back");
    OsSetRxPosting(TRUE);
    Reconnect();
    OsPump(11000);
    const OS_RECORD *r = OsLastRecord(AwdlName);
    ReplayCheck("N7", r && r->Length == 4 * FW_AWDL_RECORD && Get32(r->Bytes + 4) == (32 | 1 << 8) && Get32(r->Bytes + 8) == 2047 &&
                          !Get32(r->Bytes + 28) && Get32(r->Bytes + 32) == (FW_AWDL_PEERS | 1 << 8),
                "the record says 32 MiB, rings open, 2047 buffers and the peer limit");
    Teardown();
    AwdlDone();
}
/* More frames on ring 18 than there are buffers. */
static BOOLEAN OtherFlood(BOOLEAN Data) {
    UCHAR f[256];
    ULONG n = Data ? Ipv4(f, TRUE, 0x36) : Eapol(f, TRUE, 0x36), from = OsRxCount(), noBuffer = FwRxNoBuffer(), first, last;
    for (ULONG k = 0; k < 40; ++k) {
        for (ULONG i = 0; i < 60; ++i) OtherFrame(1 + i / 8, f, n);
        OsPump(12);
    }
    return OsRxCount() == from && FwRxNoBuffer() == noBuffer && FwRxPool(&first, &last) == 2047 && !FwFaulted();
}
static BOOLEAN ReceivesFrames(void) {
    BOOLEAN all = TRUE;
    OsForgetRx();
    for (ULONG i = 0; i < 40; ++i) all = StationReceives(0x3e) && all;
    return all;
}
static void ScenarioAwdlDrain(void) {
    Scenario("entries on the second interface's rings");
    ULONG first, last;
    AwdlBoot(1, 0x2000000);
    if (!Associate("N9")) { Teardown(); AwdlDone(); return; }
    ReplayCheck("N9", OtherFlood(FALSE) && FwIndex(0, 210) == 2400 - 2048 && StationReceives(0x37, FALSE),
                "before the keys: none of 2400 frames reaches Windows, the station still receives");
    ReplayCheck("N9", Keyed(), "the handshake completes");
    OsPump(20);
    ReplayCheck("N9", OtherFlood(TRUE) && StationReceives(0x38), "on an open port: the same");

    OsPump(150); /* past the time in which the poll runs often for another reason */
    UCHAR f[256];
    ULONG n = Ipv4(f, TRUE, 0x39), slow = 0;
    for (ULONG k = 0; k < 5; ++k) {
        OtherFrame(1, f, n);
        (VOID)FwOtherEvents(78, 1); (VOID)FwOtherEvents(79, 1);
        OsPump(5);
        slow += FwIndex(0, 210) != FwIndex(2, 210) || FwIndex(0, 194) != FwIndex(2, 194) || FwIndex(0, 195) != FwIndex(2, 195);
        OsPump(37);
    }
    ReplayCheck("N13", !slow, "all three rings are empty 5 ms after an entry");

    USHORT post = FwIndex(3, 12);
    FwForeignBuffer(0); FwForeignBuffer(2048); FwForeignBuffer(0xffff);
    OsPump(120);
    BOOLEAN unknown = FwIndex(2, 210) == FwIndex(0, 210) && FwIndex(3, 12) == post && FwRxPool(&first, &last) == 2047;
    FwSetInterface(1);
    FwQueueRxBad(1);
    FwSetInterface(0);
    OtherFrame(2, f, n);
    OsPump(120);
    ReplayCheck("N10", unknown && FwIndex(2, 210) == FwIndex(0, 210) && FwIndex(3, 12) == (post + 2) % 2048 &&
                           FwRxPool(&first, &last) == 2047 && StationReceives(0x3a) && !FwFaulted(),
                "malformed entries: a known buffer comes back, an unknown one is not posted, the ring goes on");

    BOOLEAN all = TRUE;
    for (ULONG k = 0; k < 5; ++k) {
        all = FwOtherEvents(78, 1000) == 1000 && FwOtherEvents(79, 700) == 700 && all;
        OsPump(120);
    }
    ReplayCheck("N11", all && FwIndex(2, 194) == FwIndex(0, 194) && FwIndex(2, 195) == FwIndex(0, 195) && StationReceives(0x3b),
                "rings 78 and 79 are emptied, over their end and again");
    OsPump(11000);
    const OS_RECORD *r = OsLastRecord(AwdlName);
    ReplayCheck("N11", r && Get32(r->Bytes + 12) == 4806 && Get32(r->Bytes + 16) == 4 && Get32(r->Bytes + 20) == 5005 &&
                           Get32(r->Bytes + 24) == 3505,
                "the record counts them");
    Teardown();
    /* Its rings are no reason to end the station's session. */
    static const struct { USHORT Ring, Value; ULONG Array; } wild[] = {{210, 2048, 0}, {210, 0xffff, 2}, {194, 1024, 0},
                                                                       {194, 0xffff, 2}, {195, 0xffff, 0}, {195, 1024, 2}};
    BOOLEAN alive = TRUE, still = TRUE, counted = TRUE, back = TRUE;
    for (ULONG i = 0; i < RTL_NUMBER_OF(wild); ++i) {
        if (!PortOpened("N14")) { alive = FALSE; Teardown(); break; }
        OsPump(300);
        USHORT was = FwIndex(wild[i].Array, wild[i].Ring);
        alive = ReceivesFrames() && alive;
        FwSetIndex(wild[i].Array, wild[i].Ring, wild[i].Value);
        alive = ReceivesFrames() && alive;
        still = FwIndex(wild[i].Array, wild[i].Ring) == wild[i].Value && still;
        alive = alive && !FwFaulted() && !FwRecoveryRequests();
        OsPump(11000);
        r = OsLastRecord(AwdlName);
        counted = counted && r && Get32(r->Bytes + 28) && !Get32(r->Bytes + 12) && !Get32(r->Bytes + 20) && !Get32(r->Bytes + 24);
        FwSetIndex(wild[i].Array, wild[i].Ring, was);
        for (ULONG k = 0; k < 3; ++k) OtherFrame(1, f, n);
        (VOID)FwOtherEvents(78, 3); (VOID)FwOtherEvents(79, 3);
        OsPump(120);
        back = back && FwIndex(2, 210) == FwIndex(0, 210) && FwIndex(2, 194) == FwIndex(0, 194) &&
               FwIndex(2, 195) == FwIndex(0, 195) && FwIndex(0, 210) == 3 && FwIndex(0, 194) == 3 && !FwFaulted();
        Teardown();
    }
    ReplayCheck("N14", alive, "an index outside one of the rings: no fault, and the station still receives");
    ReplayCheck("N14", still, "it is left alone");
    ReplayCheck("N14", counted, "the record counts it, and no entry");
    ReplayCheck("N14", back, "a good index again: the ring is emptied");
    AwdlDone();
}
/* What the firmware answers when it is asked for the second interface. */
static struct { LONG Status; ULONG Size; UCHAR Bytes[16]; } AwdlAnswer;
static VOID AwdlPolicy(void) {
    FwSetReply(8, AwdlAnswer.Status);
    if (AwdlAnswer.Status == 0 && AwdlAnswer.Size != MAXULONG) FwSetReplyPayload(8, AwdlAnswer.Bytes, AwdlAnswer.Size);
}
static BOOLEAN NoNewRings(void) { return !Opened(2, 18) && !Opened(2, 78) && !Opened(2, 79); }
static void ScenarioAwdlQuestion(void) {
    static const struct { LONG Status; ULONG Size; UCHAR Bytes[16]; ULONG Record; const char *Text; } answers[] = {
        {5, 0, {0}, 2 << 8, "the question is refused"},
        {0, 0, {0}, 1 << 8, "an empty answer"},
        {0, 11, {0x05, 0xff, 3, 0, 1, 2, 3, 0x01, 0xfe, 0, 0}, 1 << 8, "an answer without the peer limit"},
        {0, 7, {0x09, 0xfe, 3, 0, 0, 1, 1}, 1 << 8, "a peer limit of 0"},
        {0, 9, {0x09, 0xfe, 0, 0, 0x05, 0xff, 1, 0, 9}, 1 << 8, "a peer limit without a value"},
        {0, 5, {0x09, 0xfe, 2, 0, 7}, 1 << 8, "a peer limit longer than the answer"},
        {0, 3, {0x09, 0xfe, 1}, 1 << 8, "half an entry"},
        {FW_NONE, 0, {0}, 3 << 8, "no answer"}};
    Scenario("asking for the second interface");
    AwdlBoot(1, 0x2000000);
    for (ULONG i = 0; i < RTL_NUMBER_OF(answers); ++i) {
        const char *id = answers[i].Status == FW_NONE ? "N18" : "N17";
        AwdlAnswer.Status = answers[i].Status; AwdlAnswer.Size = answers[i].Size;
        memcpy(AwdlAnswer.Bytes, answers[i].Bytes, sizeof(AwdlAnswer.Bytes));
        BOOLEAN up = Boot(FALSE, AwdlPolicy) && JoinKeyless(id);
        if (up && answers[i].Status == FW_NONE) { FwAnswerLate(8); OsPump(200); }
        up = up && FwCountCommand(8) == 1 && NoNewRings() && StationReceives(0x3f, FALSE) && !FwFaulted() && !FwRecoveryRequests();
        OsPump(11000);
        const OS_RECORD *r = OsLastRecord(AwdlName);
        ReplayCheck(id, up && r && r->Length == 4 * FW_AWDL_RECORD && Get32(r->Bytes + 4) == 32 && Get32(r->Bytes + 32) == answers[i].Record,
                    answers[i].Text);
        Teardown();
    }
    if (!Associate("N19")) { Teardown(); AwdlDone(); return; }
    const FW_RING_OPEN *first = Opened(2, 18);
    LONG at = FwFindCommand(8, 0);
    ReplayCheck("N19", FwCountCommand(8) == 1 && at >= 0 && FwCommand((ULONG)at)->Bytes[13] == 1 && FwCommand((ULONG)at)->Size == 24 &&
                           first && first->Commands > (ULONG)at && Opened(2, 78) && Opened(2, 79),
                "one empty command 8 on interface 1, before the first of the rings");
    ReplayCheck("N20", Keyed(), "the handshake completes");
    OsPump(500);
    BOOLEAN station = TRUE;
    for (ULONG i = 0; i < FwCommandCount(); ++i) station = station && (FwCommand(i)->Id == 8 || !FwCommand(i)->Bytes[13]);
    ReplayCheck("N20", station && FwCommandCount() > 10, "every other command has interface 0");
    Teardown();
    AwdlDone();
}
static void ScenarioAwdlPrepare(void) {
    Scenario("asking for the larger window");
    FW_PREPARE p;
    FwPrepare(1, 0, 0, &p);
    ReplayCheck("N15", NT_SUCCESS(p.Status) && p.Requests == 2 && p.Asked[1] == 0x1000000 && p.Length == 0x1000000,
                "without the setting: one request, 16 MiB");
    FwPrepare(1, 0x2000000, 0, &p);
    ReplayCheck("N15", NT_SUCCESS(p.Status) && p.Requests == 2 && p.Asked[1] == 0x2000000 && p.Length == 0x2000000,
                "with it: one request, 32 MiB");
    FwPrepare(1, 0x2000000, 1, &p);
    ReplayCheck("N15", NT_SUCCESS(p.Status) && p.Requests == 3 && p.Asked[2] == 0x1000000 && p.Length == 0x1000000,
                "32 MiB refused: 16 MiB");
    FwPrepare(1, 0x2000000, 2, &p);
    ReplayCheck("N15", p.Status == STATUS_INSUFFICIENT_RESOURCES && p.Requests == 3 && p.Freed == 1 && p.Released == 1,
                "both refused: no start, and everything is given back");
    FwPrepare(1, 0, 1, &p);
    ReplayCheck("N15", p.Status == STATUS_INSUFFICIENT_RESOURCES && p.Requests == 2 && p.Released == 1,
                "16 MiB refused without the setting: no second request");
    FwPrepare(2, 0x2000000, 0, &p);
    ReplayCheck("N15", NT_SUCCESS(p.Status) && p.Requests == 1 && p.Asked[0] == 0x100000, "Bluetooth asks for its 1 MiB");
}
/* ------------------------------------------- more receive buffers (O1-O4) */
#define FILL_FRAMES 700u
/* Windows takes no frames while FILL_FRAMES arrive, more than 511 buffers and the
 * driver's own queue hold, and takes frames again afterwards. */
static void RxFillRun(ULONG On, ULONG Window, const char *Id, const char *Layout, const char *Burst, const char *Told) {
    static UCHAR f[256];
    ULONG first, last, big = On && Window == 0x2000000, buffers = big ? 2047 : 511;
    SetTune(On ? "WifiRxLarge" : NULL, On); FwSetWindow(Window);
    if (!PortOpened(Id)) { Teardown(); return; }
    ReplayCheck(Id, FwRxPool(&first, &last) == buffers && first == (big ? 0x1000000u : 0xe00000u) &&
                        last == first + (buffers - 1) * 4096 && last + 4096 <= Window && RingsApart(first, last) &&
                        OpenedAs(15, 207, 0x240000, (USHORT)(buffers + 1), 12, 11, 8, 0) &&
                        OpenedAs(76, 192, 0x200000, 2048, 0xffff, 18, 3, 0) &&
                        Opened(1, 12) && OpenedSlots(Opened(1, 12)) == buffers + 1,
                Layout);
    ReplayCheck("O2", !Opened(2, 18) && !Opened(2, 78) && !Opened(2, 79) && !FwCountCommand(8) && !OsLastRecord(AwdlName),
                "nothing of the second interface: no ring, no question, no record");
    ULONG n = Ipv4(f, TRUE, 0x41), lost = FwRxNoBuffer();
    OsForgetRx();
    OsSetRxPosting(FALSE);
    for (ULONG i = 0; i < FILL_FRAMES; ++i) {
        f[n - 2] = (UCHAR)(i >> 8); f[n - 1] = (UCHAR)i;
        FwQueueRx(1, f, n, 0, FALSE);
        if (i % 50 == 49) OsPump(3);
    }
    lost = FwRxNoBuffer() - lost;
    OsSetRxPosting(TRUE);
    OsPump(100);
    BOOLEAN order = OsRxCount() + lost == FILL_FRAMES;
    for (ULONG i = 0; i < OsRxCount() && order; ++i) {
        f[n - 2] = (UCHAR)(i >> 8); f[n - 1] = (UCHAR)i;
        order = !OsRx(i)->Ignore && OsRx(i)->Length == n && !memcmp(OsRx(i)->Bytes, f, n);
    }
    ReplayCheck("O3", order && (big ? !lost : lost != 0) && FwRxPool(&first, &last) == buffers && !FwFaulted(), Burst);
    OsForgetRx();
    ReplayCheck("O3", StationReceives(0x42), "and the station still receives");
    OsPump(11000);
    const OS_RECORD *r = OsLastRecord("AppleCentauriWifiRxFillV1");
    ReplayCheck("O4", r && r->Length == 24 && !memcmp(r->Bytes, "CWB1", 4) && Get32(r->Bytes + 4) == buffers &&
                          Get32(r->Bytes + 8) == Window >> 20 &&
                          (big ? Get32(r->Bytes + 12) >= 600 && Get32(r->Bytes + 12) < 1024 && !Get32(r->Bytes + 16) && !Get32(r->Bytes + 20)
                               : Get32(r->Bytes + 12) == 511 && Get32(r->Bytes + 16) && Get32(r->Bytes + 20)),
                Told);
    Teardown();
}
static void ScenarioRxLarge(void) {
    Scenario("more receive buffers for the station");
    RxFillRun(0, 0x2000000, "O1", "not set: 511 buffers where they always were",
              "a burst of 700 while Windows takes nothing: the firmware runs out, the rest arrives in order",
              "the record says all 511 were waiting");
    RxFillRun(1, 0x2000000, "O1", "set: 2047 buffers in the second 16 MiB, nothing overlaps",
              "the same burst: none is lost, all arrive in order", "the record says fewer than half were waiting");
    RxFillRun(1, 0x1000000, "O1", "set, but only 16 MiB to be had: 511 buffers as before",
              "the same burst runs out again", "the record says 16 MiB and 511 buffers");
    SetTune(NULL, 0); FwSetWindow(0x1000000);
}
static void ScenarioMessages(void) {
    Scenario("more messages than the message ring has places");
    FW_MESSAGES m;
    FwMessages(66000, &m);
    ReplayCheck("N16", NT_SUCCESS(m.Status) && m.Doorbells == 66000 && !m.Wrong, "every message goes out whole and in its place");
    ReplayCheck("N16", !m.FirstMirror && !m.Stale, "the second index follows from the second message on");
}
static void InterfaceScenarios(void) {
    ScenarioMessages();
    ScenarioInterfaceEvents();
    ScenarioInterfaceScan();
    ScenarioInterfaceFrames();
    ScenarioAwdlOff();
    ScenarioAwdlMemory();
    ScenarioAwdlDrain();
    ScenarioAwdlQuestion();
    ScenarioAwdlPrepare();
    ScenarioRxLarge();
}
