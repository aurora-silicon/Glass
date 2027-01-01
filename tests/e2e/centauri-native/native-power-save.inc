/* SPDX-License-Identifier: MIT */
/* Firmware power save (WifiPowerSave): FAILURE-MODES.md section M. Included by
 * native-replay.cpp. The rules themselves have a host test next to
 * CentauriWifiPowerSave.c. */
static const char PowerName[] = "AppleCentauriWifiPowerSaveV1";
enum { DOZE = 0, AWAKE = 3 };

static BOOLEAN PortOpened(const char *Ids) {
    if (!Associate(Ids)) return FALSE;
    ProbePort();
    KeySpec pw = Pairwise();
    KeyOutcome o = SendKeys(&pw, 1, Port);
    BOOLEAN open = o.Completed && NT_SUCCESS(o.Status) && GateState() == 2;
    ReplayCheck(Ids, open, "precondition: associated, keyed, port open");
    OsPump(20);
    return open;
}
static VOID SetTune(const char *Name, ULONG Value) { OsSetRegistryValue(Name, Value); }
/* Rounds frames, one at a time, each handled by the next pass of the poll. */
static BOOLEAN RxPrompt(ULONG Rounds) {
    UCHAR f[256];
    BOOLEAN ok = TRUE;
    for (ULONG k = 0; k < Rounds; ++k) {
        ULONG n = Ipv4(f, TRUE, (UCHAR)(0x80 + k)), from = OsRxCount();
        OsPump(7);
        FwQueueRx(1, f, n, 0, FALSE);
        OsPump(1);
        ok = ok && RxDelivered(f, n, from) >= 0;
    }
    return ok;
}
static BOOLEAN TxPrompt(ULONG Rounds) {
    UCHAR f[256];
    BOOLEAN ok = TRUE;
    for (ULONG k = 0; k < Rounds; ++k) {
        ULONG n = Ipv4(f, FALSE, (UCHAR)(0x80 + k)), from = FwTxCount();
        OsPump(7);
        ULONG token = OsTxSubmit(f, n);
        OsPump(2);
        ok = ok && TxReturned(token) && !TxIgnored(token) && TxOnRing(25, f, n, from);
    }
    return ok;
}

/* The setPowerSaveMode commands since the start of the radio. */
struct Modes {
    ULONG Count, InScan;
    UCHAR Mode[32];
    ULONGLONG Time[32];
    LONG Last(void) const { return Count && Count <= 32 ? Mode[Count - 1] : -1; }
    ULONGLONG LastTime(void) const { return Count && Count <= 32 ? Time[Count - 1] : 0; }
};
static Modes PowerModes(void) {
    Modes m = {};
    for (ULONG i = 0; i < FwCommandCount(); ++i) {
        const FW_COMMAND *c = FwCommand(i);
        if (c->Id != 7) continue;
        if (m.Count < 32) {
            m.Mode[m.Count] = c->Size == 25 ? c->Bytes[24] : 0xee;
            m.Time[m.Count] = c->Time;
        }
        m.InScan += c->ScanActive;
        ++m.Count;
    }
    return m;
}
static BOOLEAN PowerOpened(const char *Ids, ULONG On) {
    SetTune("WifiPowerSave", On);
    BOOLEAN open = PortOpened(Ids);
    SetTune(NULL, 0);
    return open;
}
static VOID SendFrame(UCHAR Tag) {
    UCHAR f[256];
    OsTxSubmit(f, Ipv4(f, FALSE, Tag));
}
static VOID ReceiveFrame(UCHAR Tag, BOOLEAN Broadcast) {
    UCHAR f[256];
    ULONG n = Ipv4(f, TRUE, Tag);
    if (Broadcast) memset(f, 0xff, 6);
    FwQueueRx(0, f, n, 0, FALSE);
}
/* A request and its answer Gap ms later. */
static VOID Exchange(UCHAR Tag, ULONG Gap = 20) {
    SendFrame(Tag);
    OsPump(Gap);
    ReceiveFrame(Tag, FALSE);
}
static ConnectRun Reconnect(ULONG AssocAfter = 5) {
    FW_CONNECT_SCRIPT s = Script(0);
    AddEvent(s, AssocAfter, 0x80000001, 0);
    FwSetConnectScript(&s);
    ConnectRun c = StartConnect(Wpa2());
    FinishConnect(c);
    OsPump(5);
    return c;
}
static BOOLEAN Keyed(void) {
    KeySpec pw = Pairwise();
    KeyOutcome o = SendKeys(&pw, 1, Port);
    ProbePort();
    return o.Completed && NT_SUCCESS(o.Status) && GateState() == 2;
}
/* What Windows is told: EnableAutoPSM, the first byte of the one TLV. */
static LONG AutoPowerSave(void) {
    WDI_MESSAGE_HEADER h = {};
    h.TransactionId = ++Tid;
    OS_REQUEST *r = OsSend(WDI_GET_AUTO_POWER_SAVE, (const UCHAR *)&h, sizeof(h));
    OsPump(2);
    if (!r || !r->Completed || !NT_SUCCESS(r->Status) || r->Written < sizeof(h) + 5) return -1;
    const UCHAR *tlv = r->Buffer + sizeof(h);
    return (tlv[0] | (tlv[1] << 8)) == WDI_TLV_GET_AUTO_POWER_SAVE ? tlv[4] : -1;
}
static VOID ModesNote(const char *Text, const Modes &M, ULONGLONG Since) {
    ReplayPrint("NOTE ");
    ReplayPrint(Text);
    ReplayPrint(": commands, last mode, ms ");
    ReplayPrintHex32(M.Count);
    ReplayPrintHex32((ULONG)M.Last());
    ReplayPrintHex32((ULONG)(M.LastTime() - Since));
    ReplayPrint("\n");
}

static void ScenarioPowerOff(void) {
    Scenario("power save not allowed (the default)");
    if (!PortOpened("M1")) { Teardown(); return; }
    Modes m = PowerModes();
    ReplayCheck("M1", m.Count == 3 && m.Mode[0] == DOZE && m.Mode[1] == AWAKE && m.Mode[2] == AWAKE,
                "the radio is told to stay awake after the start and after the port open");
    for (UCHAR k = 0; k < 5; ++k) { Exchange(k); OsPump(600); }
    for (UCHAR k = 0; k < 60; ++k) { ReceiveFrame(k, FALSE); OsPump(1); }
    OsPump(3000);
    OsSleepWarm();
    FwAdvance(500);
    OsWakeWarm();
    Exchange(9);
    OsPump(500);
    ReplayCheck("M1", PowerModes().Count == 3 && !OsCountRecord(PowerName),
                "and nothing else, whatever the traffic, also across a sleep, and no record");
    ReplayCheck("M10", AutoPowerSave() == 0, "Windows is told that power save is off");
    Teardown();
}
static void ScenarioPowerIdle(void) {
    Scenario("power save on an idle link, broadcasts and unanswered frames");
    if (!PowerOpened("M2", 1)) { Teardown(); return; }
    const OS_RECORD *t = OsLastRecord(TuneRecordName);
    ReplayCheck("M10", t && Get32(t->Bytes + 15 * 4) == 1 && AutoPowerSave() == 1,
                "the tunables record and the answer to Windows show it on");
    OsPump(3000);
    Modes m = PowerModes();
    ReplayCheck("M2", m.Count == 3 && m.Mode[1] == DOZE && m.Mode[2] == DOZE,
                "it may doze after the start and after the port open, and is not told again");
    for (UCHAR k = 0; k < 60; ++k) {
        ReceiveFrame(k, TRUE);
        if (k % 7 == 0) SendFrame(k);
        OsPump(50);
    }
    ReplayCheck("M4", PowerModes().Count == 3, "broadcasts and a keepalive nobody answers do not wake it");
    Teardown();
}
static void ScenarioPowerExchange(void) {
    Scenario("power save with requests and answers");
    if (!PowerOpened("M3", 1)) { Teardown(); return; }
    BOOLEAN woke = TRUE, dozed = TRUE;
    for (ULONG k = 0; k < 4; ++k) {
        ULONG before = PowerModes().Count;
        OsPump(600 + 31 * k);
        Exchange((UCHAR)k);
        ULONGLONG answer = FwNow();
        OsPump(3);
        Modes m = PowerModes();
        woke = woke && m.Count == before + 1 && m.Last() == AWAKE && m.LastTime() <= answer + 2;
        OsPump(700);
        m = PowerModes();
        ModesNote("dozing after an exchange", m, answer);
        dozed = dozed && m.Count == before + 2 && m.Last() == DOZE && m.LastTime() >= answer + 395 &&
                m.LastTime() <= answer + 520;
    }
    ReplayCheck("M3", woke, "the first answer has the radio awake within two milliseconds");
    ReplayCheck("M3", dozed, "it dozes again about 400 ms after the last frame");
    ULONG before = PowerModes().Count;
    SendFrame(0x51);
    OsPump(100);
    BOOLEAN one = PowerModes().Count == before;
    SendFrame(0x52);
    ULONGLONG second = FwNow();
    OsPump(3);
    Modes m = PowerModes();
    ReplayCheck("M3", one && m.Count == before + 1 && m.Last() == AWAKE && m.LastTime() <= second + 2,
                "a second frame sent within 250 ms wakes it before there is an answer");
    Teardown();
}
static void ScenarioPowerBurst(void) {
    Scenario("power save with a transfer in one direction");
    for (ULONG sent = 0; sent < 2; ++sent) {
        if (!PowerOpened("M5", 1)) { Teardown(); return; }
        ULONG before = PowerModes().Count;
        for (UCHAR k = 0; k < 60; ++k) {
            if (sent) SendFrame(k); else ReceiveFrame(k, FALSE);
            OsPump(2);
        }
        ULONGLONG end = FwNow();
        OsPump(1800);
        Modes m = PowerModes();
        ReplayCheck("M5", m.Count == before + 1 && m.Last() == AWAKE,
                    sent ? "sending: one command, and still awake long after the last frame"
                         : "receiving: one command, and still awake long after the last frame");
        OsPump(1000);
        m = PowerModes();
        ModesNote("dozing after a burst", m, end);
        ReplayCheck("M5", m.Count == before + 2 && m.Last() == DOZE && m.LastTime() >= end + 1900,
                    "it dozes about two seconds after it");
        Teardown();
    }
}
static void ScenarioPowerBusy(void) {
    Scenario("power save commands keep out of scans and joins");
    if (!PowerOpened("M6", 1)) { Teardown(); return; }
    ULONG before = PowerModes().Count;
    BOOLEAN done = TRUE;
    for (ULONG k = 0; k < 6; ++k) {
        ULONG size = 0, from = OsIndicationCount();
        Send(WDI_TASK_SCAN, ScanM1(&size, ++Tid), &size);
        OsPump(1 + k);
        Exchange((UCHAR)k, 1);
        done = done && OsPumpUntilIndication(WDI_INDICATION_SCAN_COMPLETE, from, 4000);
        OsPump(600);
    }
    Modes m = PowerModes();
    ReplayCheck("M6", done && !m.InScan, "none is sent while the firmware scans");
    ReplayCheck("M6", m.Count > before && m.Last() == DOZE, "traffic during a scan counts when it is over");
    /* A refused command is due again 500 ms later, here in the middle of a join. */
    Exchange(0x61);
    OsPump(3);
    FwSetReply(7, 5);
    FwQueueEvent(1, 0x80000003, 0);
    OsPump(20);
    before = PowerModes().Count;
    ConnectRun c = Reconnect(700);
    OsPump(1200);
    ReplayCheck("M6", Succeeded(c) && PowerModes().Count == before,
                "none is sent between the join and the end of the handshake");
    FwSetReply(7, 0);
    BOOLEAN open = Keyed();
    m = PowerModes();
    ReplayCheck("M6,M8", open && m.Count == before + 1 && m.Last() == DOZE, "the open port gets the mode");
    Teardown();
}
static void ScenarioPowerRefused(void) {
    Scenario("the firmware refuses power save commands, or does not answer them");
    for (ULONG silent = 0; silent < 2; ++silent) {
        if (!PowerOpened("M7", 1)) { Teardown(); return; }
        ULONG before = PowerModes().Count;
        FwSetReply(7, silent ? FW_NONE : 5);
        for (ULONG k = 0; k < 10; ++k) { Exchange((UCHAR)k); OsPump(400); }
        Modes m = PowerModes();
        ReplayCheck("M7", m.Count == before + (silent ? 1u : 3u),
                    silent ? "one that is not answered is not repeated" : "one that is refused is tried three times");
        ReplayCheck("M7", !FwFaulted() && !FwRecoveryRequests() && RxPrompt(5) && TxPrompt(5),
                    "the session goes on, and so does the traffic");
        FwSetReply(7, 0);
        FwQueueEvent(1, 0x80000003, 0);
        OsPump(20);
        before = PowerModes().Count;
        ConnectRun c = Reconnect();
        BOOLEAN open = Succeeded(c) && Keyed();
        Exchange(0x33);
        OsPump(3);
        m = PowerModes();
        ReplayCheck("M7", open && m.Count == before + 2 && m.Last() == AWAKE, "the next link tries again");
        Teardown();
    }
}
static void ScenarioPowerLink(void) {
    Scenario("the link ends while the radio is held awake");
    if (!PowerOpened("M8", 1)) { Teardown(); return; }
    Exchange(0x21);
    OsPump(10);
    ULONG before = PowerModes().Count;
    BOOLEAN held = PowerModes().Last() == AWAKE;
    ULONGLONG lost = FwNow();
    FwQueueEvent(0, 0x80000003, 0);
    OsPump(3);
    Modes m = PowerModes();
    ReplayCheck("M8", held && m.Count == before + 1 && m.Last() == DOZE && m.LastTime() <= lost + 2,
                "it dozes at once when the link is lost");
    ConnectRun c = Reconnect();
    before = PowerModes().Count;
    BOOLEAN open = Succeeded(c) && Keyed();
    OsPump(300);
    m = PowerModes();
    ReplayCheck("M8", open && m.Count == before + 1 && m.Last() == DOZE,
                "the new link is told the mode once more and starts without a hold");
    Teardown();
}
static void ScenarioPowerSleep(void) {
    Scenario("sleep with the firmware alive while the radio is held awake");
    if (!PowerOpened("M9", 1)) { Teardown(); return; }
    Exchange(0x41);
    OsPump(10);
    Modes m = PowerModes();
    ULONG before = m.Count;
    BOOLEAN held = m.Last() == AWAKE;
    BOOLEAN slept = OsSleepWarm();
    m = PowerModes();
    ReplayCheck("M9", held && slept && m.Count == before + 1 && m.Last() == DOZE, "it dozes when the driver goes quiet");
    FwAdvance(5000);
    ReplayCheck("M9", PowerModes().Count == before + 1 && OsWakeWarm(), "nothing happens until the resume");
    OsPump(300);
    before = PowerModes().Count;
    Exchange(0x42);
    ULONGLONG answer = FwNow();
    OsPump(3);
    m = PowerModes();
    ReplayCheck("M9", m.Count == before + 1 && m.Last() == AWAKE && m.LastTime() <= answer + 2,
                "the first exchange after it wakes the radio");
    OsPump(600);
    ReplayCheck("M9", PowerModes().Last() == DOZE, "and it dozes again");
    Teardown();
}
static void ScenarioPowerRecord(void) {
    Scenario("the power save record");
    if (!PowerOpened("M10", 1)) { Teardown(); return; }
    ULONG records = OsCountRecord(PowerName);
    for (ULONG k = 0; k < 3; ++k) { Exchange((UCHAR)k); OsPump(900); }
    for (UCHAR k = 0; k < 60; ++k) { ReceiveFrame(k, FALSE); OsPump(1); }
    for (ULONG ms = 0; ms < 11000 && OsCountRecord(PowerName) == records; ms += 10) OsPump(10);
    const OS_RECORD *r = OsLastRecord(PowerName);
    Modes m = PowerModes();
    ULONGLONG awake = 0;
    for (ULONG i = 1; i < m.Count && i < 32; ++i)
        if (m.Mode[i] == AWAKE) awake += (i + 1 < m.Count ? m.Time[i + 1] : FwNow()) - m.Time[i];
    BOOLEAN shape = r && OsCountRecord(PowerName) > records && r->Length == 9 * 4 && r->Bytes[0] == 'C' &&
                    r->Bytes[1] == 'W' && r->Bytes[2] == 'E' && r->Bytes[3] == '1';
    ReplayCheck("M10", shape && Get32(r->Bytes + 4) == DOZE && !Get32(r->Bytes + 8) &&
                           Get32(r->Bytes + 12) == m.Count - 1 && !Get32(r->Bytes + 16) &&
                           Get32(r->Bytes + 20) == 3 && Get32(r->Bytes + 24) == 1,
                "AppleCentauriWifiPowerSaveV1 has the mode, the commands, three exchanges and one burst");
    ULONGLONG told = shape ? Get32(r->Bytes + 28) : 0, since = shape ? Get32(r->Bytes + 32) : 0;
    ReplayCheck("M10", told + 20 >= awake && told <= awake + 20 && since <= FwNow() - m.Time[1] + 5 && since > 9000,
                "and the time awake agrees with the commands");
    Teardown();
}
static void PowerSaveScenarios(void) {
    ScenarioPowerOff();
    ScenarioPowerIdle();
    ScenarioPowerExchange();
    ScenarioPowerBurst();
    ScenarioPowerBusy();
    ScenarioPowerRefused();
    ScenarioPowerLink();
    ScenarioPowerSleep();
    ScenarioPowerRecord();
}
