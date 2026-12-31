/* SPDX-License-Identifier: MIT */
/* Interrupts from the bus: FAILURE-MODES.md section L. Included by
 * native-replay.cpp. Clock steps are 1 ms, timers and queues run every 250 us,
 * so "within a millisecond" is one or two OsPump steps after the event. */
static FW_IRQ Irq(void) {
    FW_IRQ i;
    FwIrq(&i);
    return i;
}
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
/* Rounds frames at 30 different places between two safety passes. */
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
static VOID RatesNote(const char *Text, const FW_IRQ &A, const FW_IRQ &B) {
    ReplayPrint("NOTE ");
    ReplayPrint(Text);
    ReplayPrint(": interrupts, polls, data-timer passes ");
    ReplayPrintHex32(B.Count - A.Count);
    ReplayPrintHex32(B.Polls - A.Polls);
    ReplayPrintHex32(B.DataPasses - A.DataPasses);
    ReplayPrint("\n");
}

static void ScenarioNoInterrupt(void) {
    Scenario("bus without an interrupt");
    if (!PortOpened("L1")) { Teardown(); return; }
    FW_IRQ a = Irq();
    OsPump(1000);
    FW_IRQ b = Irq();
    ReplayCheck("L1", !b.Taken && !b.Live && !b.Count && b.Polls - a.Polls >= 990,
                "without an interrupt the radio polls every millisecond and the record says so");
    ReplayCheck("L1", RxPrompt(5) && TxPrompt(5), "traffic flows");
    Teardown();
}
static void ScenarioInterruptRates(void) {
    Scenario("idle and busy with interrupts");
    if (!Boot()) { Teardown(); return; }
    FW_IRQ a = Irq();
    OsPump(1000);
    FW_IRQ b = Irq();
    RatesNote("one idle second, not associated", a, b);
    ReplayCheck("L2", b.Taken && b.Live && b.Polls - a.Polls <= 12 && b.DataPasses - a.DataPasses <= 2,
                "after the first scan an idle radio only makes the ten safety passes a second");
    Teardown();
    if (!PortOpened("L2,L3")) { Teardown(); return; }
    OsPump(500);
    a = Irq();
    OsPump(2000);
    b = Irq();
    RatesNote("two idle seconds, associated", a, b);
    ReplayCheck("L2", b.Live && b.Polls - a.Polls <= 40 && b.DataPasses - a.DataPasses <= 10,
                "associated and idle, link statistics included: no more than twenty passes a second");
    ReplayCheck("L3", RxPrompt(30), "a received frame reaches Windows within a millisecond");
    ReplayCheck("L3", TxPrompt(30), "a frame from Windows is sent within a millisecond");
    a = Irq();
    ReplayCheck("L3", a.Live && !a.Off && !a.Late, "no safety pass found work an interrupt had not announced");
    FwSetDisplayOff(1);
    ReplayCheck("L3", RxPrompt(15) && TxPrompt(15), "the same with the display off");
    FwSetDisplayOff(0);
    OsPump(33);
    ULONG from = OsIndicationCount();
    FwQueueEvent(1, 0x80000003, 0);
    OsPump(2);
    ReplayCheck("L3", OsFindIndication(WDI_INDICATION_DISASSOCIATION, from) >= 0,
                "Windows hears of a disconnect within two milliseconds");
    Teardown();
    ReplayCheck("L9", !FwInterruptRegistered(), "the stopped device is registered for no interrupt");
    UCHAR f[256];
    FwQueueRx(0, f, Ipv4(f, TRUE, 0x33), 0, FALSE);
    FwStep();
    ReplayCheck("L9", !OsShimErrors(), "one that fires afterwards reaches nobody");
}
static void ScenarioInterruptTxFull(void) {
    Scenario("transmit ring full with interrupts");
    SetTune("WifiTxInflightMax", 4);
    BOOLEAN open = PortOpened("L4");
    SetTune(NULL, 0);
    if (!open) { Teardown(); return; }
    UCHAR f[256];
    ULONG n = 0, token = 0, from = FwTxCount();
    FwSetTxHold(25, TRUE);
    for (UCHAR k = 0; k < 10; ++k) {
        n = Ipv4(f, FALSE, (UCHAR)(0x20 + k));
        token = OsTxSubmit(f, n);
    }
    OsPump(3);
    FW_IRQ a = Irq();
    ULONG advances = OsAdvances(FALSE);
    OsPump(200);
    FW_IRQ b = Irq();
    RatesNote("200 ms with a full transmit ring", a, b);
    ReplayCheck("L4", !TxReturned(token) && b.DataPasses - a.DataPasses <= 4 && OsAdvances(FALSE) - advances <= 6,
                "while nothing completes the queue rests");
    FwSetTxHold(25, FALSE);
    OsPump(9);
    ReplayCheck("L4", TxReturned(token) && RingCount(25, from) == 10 && TxOnRing(25, f, n, from),
                "each completion lets the next frames out, without a safety pass");
    Teardown();
}
static ULONG RaceRuns;
static BOOLEAN RaceReceive;
static UCHAR RaceFrame[256];
static ULONG RaceLength;
static VOID ArmRace(BOOLEAN Receive) {
    if (Receive != RaceReceive || RaceRuns) return;
    ++RaceRuns;
    if (Receive) FwQueueRx(1, RaceFrame, RaceLength, 0, FALSE);
    FwAdvance(2);
}
static void ScenarioInterruptArmRace(void) {
    Scenario("work arrives between the last look and arming");
    SetTune("WifiTxInflightMax", 1);
    BOOLEAN open = PortOpened("L5");
    SetTune(NULL, 0);
    if (!open) { Teardown(); return; }
    BOOLEAN tx = TRUE, rx = TRUE;
    UCHAR f[256];
    for (UCHAR k = 0; k < 12; ++k) {
        ULONG n = Ipv4(f, FALSE, (UCHAR)(0x40 + k)), from = FwTxCount();
        OsPump(9);
        OsTxSubmit(f, n);
        ULONG token = OsTxSubmit(f, n);
        RaceRuns = 0; RaceReceive = FALSE; OsArmHook = ArmRace;
        OsPump(2);
        OsArmHook = NULL;
        tx = tx && RaceRuns && TxReturned(token) && RingCount(25, from) == 2;
    }
    ReplayCheck("L5", tx, "room in the ring that was made before the queue was armed is used at once");
    for (UCHAR k = 0; k < 12; ++k) {
        ULONG n = Ipv4(f, TRUE, (UCHAR)(0x60 + k)), from = OsRxCount();
        RaceLength = Ipv4(RaceFrame, TRUE, (UCHAR)(0xa0 + k));
        OsPump(9);
        FwQueueRx(1, f, n, 0, FALSE);
        RaceRuns = 0; RaceReceive = TRUE; OsArmHook = ArmRace;
        OsPump(1);
        OsArmHook = NULL;
        rx = rx && RaceRuns && RxDelivered(f, n, from) >= 0 && RxDelivered(RaceFrame, RaceLength, from) >= 0;
    }
    ReplayCheck("L5", rx, "a frame that came before the queue was armed is delivered at once");
    Teardown();
}
static void ScenarioInterruptStarved(void) {
    Scenario("no receive buffers with interrupts");
    if (!PortOpened("L6")) { Teardown(); return; }
    UCHAR f[256];
    ULONG n = Ipv4(f, TRUE, 0x71), from = OsRxCount();
    OsSetRxPosting(FALSE);
    OsPump(3);
    FwQueueRx(1, f, n, 0, FALSE);
    OsPump(3);
    FW_IRQ a = Irq();
    ULONG advances = OsAdvances(TRUE);
    OsPump(900);
    FW_IRQ b = Irq();
    RatesNote("900 ms with a frame and no buffer for it", a, b);
    ReplayCheck("L6", RxDelivered(f, n, from) < 0 && b.DataPasses - a.DataPasses <= 4 && OsAdvances(TRUE) - advances <= 20,
                "the driver waits without spinning");
    ReplayCheck("L6", b.Live && !b.Off && !b.Late, "the waiting frame does not count as a lost interrupt");
    OsSetRxPosting(TRUE);
    OsPump(1);
    ReplayCheck("L6", RxDelivered(f, n, from) >= 0, "the first buffer takes the frame");
    Teardown();
}
static void ScenarioInterruptLost(void) {
    Scenario("the interrupt line dies");
    if (!PortOpened("L7")) { Teardown(); return; }
    OsPump(150);
    FwMuteInterrupts(TRUE);
    UCHAR f[256];
    BOOLEAN found = TRUE;
    FW_IRQ start = Irq();
    /* Sparse traffic: safety passes without work lie between the frames. */
    for (UCHAR k = 0; k < 3; ++k) {
        ULONG n = Ipv4(f, TRUE, (UCHAR)(0x90 + k)), from = OsRxCount();
        FwQueueRx(1, f, n, 0, FALSE);
        OsPump(102);
        found = found && RxDelivered(f, n, from) >= 0;
        if (k < 2) OsPump(230);
    }
    ReplayCheck("L7", found, "the safety pass finds a frame nobody announced within a tenth of a second");
    FW_IRQ a = Irq();
    ReplayCheck("L7", start.Live && a.Off && !a.Live && a.Late >= 3 && a.Count == start.Count,
                "after three of them the driver gives the interrupt up and records it");
    OsPump(1000);
    FW_IRQ b = Irq();
    ReplayCheck("L7", b.Polls - a.Polls >= 990 && b.DataPasses - a.DataPasses >= 900 && RxPrompt(10) && TxPrompt(10),
                "it polls again, and traffic is as prompt as without an interrupt");
    FwMuteInterrupts(FALSE);
    ReplayCheck("L7", RxPrompt(5) && !Irq().Live, "an interrupt after that does not bring the slow pass back");
    Teardown();
    if (!PortOpened("L7")) { Teardown(); return; }
    ReplayCheck("L7", Irq().Live && !Irq().Off, "the next start uses the interrupt again");
    Teardown();
}
static VOID KickDuringPass(BOOLEAN Receive) {
    UNREFERENCED_PARAMETER(Receive);
    if (RaceRuns++) return;
    FwQueueEvent(0, 0x80000003, 0);
    FwStep();
}
static void ScenarioInterruptKick(void) {
    Scenario("an event arrives while the safety pass ends");
    if (!PortOpened("L8")) { Teardown(); return; }
    OsPump(300);
    ULONG from = OsIndicationCount();
    RaceRuns = 0;
    OsNotifyHook = KickDuringPass; /* the pass wakes both queues last */
    for (ULONG ms = 0; ms < 250 && !RaceRuns; ++ms) OsPump(1);
    OsNotifyHook = NULL;
    BOOLEAN ran = RaceRuns != 0;
    OsPump(2);
    ReplayCheck("L8", ran && OsFindIndication(WDI_INDICATION_DISASSOCIATION, from) >= 0,
                "the poll that was asked for runs right after the pass");
    Teardown();
}
static void ScenarioInterruptDoorbell(void) {
    Scenario("held back doorbells with interrupts");
    SetTune("WifiDoorbellMinUs", 2000);
    BOOLEAN open = PortOpened("L10");
    SetTune(NULL, 0);
    if (!open) { Teardown(); return; }
    BOOLEAN ok = TRUE;
    UCHAR f[256];
    FwSetTxSilent(25, TRUE); /* no completion doorbells in between */
    for (UCHAR k = 0; k < 16; ++k) {
        FwSetDisplayOff(k & 1);
        ULONG n = Ipv4(f, FALSE, k);
        OsPump(11);
        OsTxSubmit(f, n);
        OsPump(1);
        ULONG before = FwDataDoorbells();
        OsTxSubmit(f, n);
        OsPump(1);
        ok = ok && FwDataDoorbells() == before + 1;
    }
    FwSetDisplayOff(0);
    ReplayCheck("L10", ok, "a doorbell held back is rung within a millisecond, display on or off");
    Teardown();
}
static ULONG FallbackDrainRuns;
static VOID LateIrqDuringStop(VOID (*Notify)(PVOID Context), PVOID Context) {
    ++FallbackDrainRuns;
    OsInterrupt(Notify, Context);
}
static void ScenarioInterruptFallbackRace(void) {
    Scenario("late interrupt races with fallback");
    if (!PortOpened("L11")) { Teardown(); return; }
    OsPump(150);
    FwMuteInterrupts(TRUE);
    FallbackDrainRuns = 0;
    FwSetInterruptUnregisterHook(LateIrqDuringStop);
    UCHAR f[256];
    for (UCHAR k = 0; k < 3; ++k) {
        ULONG n = Ipv4(f, TRUE, (UCHAR)(0xb0 + k));
        FwQueueRx(1, f, n, 0, FALSE);
        OsPump(102);
        if (k < 2) OsPump(230);
    }
    FwSetInterruptUnregisterHook(NULL);
    FW_IRQ a = Irq();
    ReplayCheck("L11", !FwInterruptRegistered() && FallbackDrainRuns == 1,
                "fallback unregisters and drains any in-flight interrupt callback");
    ReplayCheck("L11", a.Off && !a.Live,
                "a drained late interrupt cannot leave IrqLive set alongside IrqOff");
    FwMuteInterrupts(FALSE);
    FwFireInterruptNow();
    OsPump(1000);
    FW_IRQ b = Irq();
    ReplayCheck("L11", !b.Live && b.Off && b.Polls - a.Polls >= 990 && b.DataPasses - a.DataPasses >= 900 &&
                RxPrompt(5) && TxPrompt(5),
                "after the race the radio polls normally and traffic flows");
    Teardown();
}
static VOID DisplayOffDuringDataTimer(BOOLEAN Receive) {
    if (!Receive || RaceRuns++) return;
    FwSetDisplayOff(1);
}
static VOID IrqLiveDuringDataTimer(BOOLEAN Receive) {
    /* Trigger on TX completion notify: CR192 is already drained, so the nested
     * WifiInterrupt() -> WifiDataService() does not re-enter WifiWakeQueue()
     * while QueueLock is held across the notify callback. */
    if (Receive || RaceRuns++) return;
    FwMuteInterrupts(FALSE);
    FwFireInterruptNow();
}
static void ScenarioDataTimerFastRace(void) {
    Scenario("DataTimerFast cannot stick at 1 when WifiDataTimer skips re-arm");
    SetTune("WifiDoorbellMinUs", 2000);
    BOOLEAN open = PortOpened("L12");
    SetTune(NULL, 0);
    if (!open) { Teardown(); return; }
    /* Put the driver back into pre-first-interrupt polling (IrqTaken=1, IrqLive=0). */
    FwMuteInterrupts(TRUE);
    FwInterruptStart();
    UCHAR f[256];
    ULONG n = Ipv4(f, FALSE, 0xc1);
    OsTxSubmit(f, n);
    OsPump(5);
    ReplayCheck("L12", Irq().Taken && !Irq().Live && !Irq().Off,
                "precondition: polling with DataTimer before the first interrupt");
    RaceRuns = 0;
    OsNotifyHook = DisplayOffDuringDataTimer;
    n = Ipv4(f, TRUE, 0xc2);
    FwQueueRx(0, f, n, 0, FALSE);
    OsPump(2);
    OsNotifyHook = NULL;
    ReplayCheck("L12", RaceRuns == 1, "DisplayOff arrived inside WifiDataTimer before the re-arm guard");
    /* First interrupt arrives while DisplayOff=1, then DisplayOn takes the IrqLive branch. */
    FwMuteInterrupts(FALSE);
    n = Ipv4(f, TRUE, 0xc3);
    FwQueueRx(0, f, n, 0, FALSE);
    OsPump(2);
    FwSetDisplayOff(0);
    OsPump(2);
    ReplayCheck("L12", Irq().Live && !Irq().Off, "interrupt became live before display-on");
    BOOLEAN ok = TRUE;
    FwSetTxSilent(25, TRUE);
    for (UCHAR k = 0; k < 4; ++k) {
        n = Ipv4(f, FALSE, (UCHAR)(0xc4 + k));
        OsPump(11);
        OsTxSubmit(f, n);
        OsPump(1);
        ULONG before = FwDataDoorbells();
        OsTxSubmit(f, n);
        OsPump(1);
        ok = ok && FwDataDoorbells() == before + 1;
    }
    ReplayCheck("L12", ok, "coalesced doorbells still ring after DisplayOff raced with WifiDataTimer");
    Teardown();

    /* Second case: IrqLive flips 0 -> 1 inside WifiDataTimer while DisplayOff=0. */
    SetTune("WifiDoorbellMinUs", 2000);
    open = PortOpened("L12");
    SetTune(NULL, 0);
    if (!open) { Teardown(); return; }
    FwMuteInterrupts(TRUE);
    FwInterruptStart();
    n = Ipv4(f, FALSE, 0xd1);
    OsTxSubmit(f, n);
    OsPump(5);
    RaceRuns = 0;
    OsNotifyHook = IrqLiveDuringDataTimer;
    n = Ipv4(f, FALSE, 0xd2);
    OsTxSubmit(f, n);
    OsPump(3);
    OsNotifyHook = NULL;
    ReplayCheck("L12", RaceRuns == 1 && Irq().Live && !Irq().Off,
                "IrqLive became 1 inside WifiDataTimer");
    FW_IRQ a = Irq();
    OsPump(200);
    FW_IRQ b = Irq();
    ok = b.DataPasses - a.DataPasses <= 4;
    FwSetTxSilent(25, TRUE);
    for (UCHAR k = 0; k < 4; ++k) {
        n = Ipv4(f, FALSE, (UCHAR)(0xd4 + k));
        OsPump(11);
        OsTxSubmit(f, n);
        OsPump(1);
        ULONG before = FwDataDoorbells();
        OsTxSubmit(f, n);
        OsPump(1);
        ok = ok && FwDataDoorbells() == before + 1;
    }
    ReplayCheck("L12", ok, "DataTimer stops polling and coalesced doorbells still ring after IrqLive raced with WifiDataTimer");
    Teardown();
}
static void InterruptScenarios(void) {
    ScenarioInterruptRates();
    ScenarioInterruptTxFull();
    ScenarioInterruptArmRace();
    ScenarioInterruptStarved();
    ScenarioInterruptLost();
    ScenarioInterruptKick();
    ScenarioInterruptDoorbell();
    ScenarioInterruptFallbackRace();
    ScenarioDataTimerFastRace();
}
