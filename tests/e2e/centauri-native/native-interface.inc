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
static void InterfaceScenarios(void) {
    ScenarioInterfaceEvents();
    ScenarioInterfaceScan();
    ScenarioInterfaceFrames();
}
