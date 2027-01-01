/* SPDX-License-Identifier: MIT */
/* Starting, refreshing and stopping the second interface (WifiAwdl = 2):
 * FAILURE-MODES.md N21 to N38. Included by native-replay.cpp after
 * native-interface.inc, whose helpers it uses. What the firmware must get is
 * written down here byte by byte; the start values it reports are made up. */

/* Bytes put together in order, little endian. */
struct Wire {
    UCHAR B[600];
    ULONG N;
    Wire &Byte(UCHAR V, ULONG Count = 1) { while (Count-- && N < sizeof(B)) B[N++] = V; return *this; }
    Wire &Bytes(const VOID *P, ULONG Count) { for (ULONG i = 0; i < Count; ++i) Byte(((const UCHAR *)P)[i]); return *this; }
    Wire &Count(UCHAR First, ULONG Count) { while (Count--) Byte(First++); return *this; }
    Wire &Le16(ULONG V) { return Byte((UCHAR)V).Byte((UCHAR)(V >> 8)); }
    Wire &Le32(ULONG V) { return Le16(V).Le16(V >> 16); }
    Wire &Entry(USHORT Tag, USHORT Length) { return Le16(Tag).Le16(Length); }
    Wire &Air(UCHAR Type, USHORT Length) { return Byte(Type).Le16(Length); } /* an entry inside a frame template */
    BOOLEAN Is(const FW_COMMAND *C) const { return C && C->Size == N + 24 && !memcmp(C->Bytes + 24, B, N); }
};

/* ------------------------------------------------- what the firmware reports */
enum { DEFAULTS_NONE, DEFAULTS_FULL, DEFAULTS_LONG, DEFAULTS_SHORT, DEFAULTS_ODD };
static const UCHAR OtherBssid[6] = {0x02, 0xb1, 0xb2, 0xb3, 0xb4, 0xb5};
static Wire SecondReply;
static struct { ULONG Command; LONG Status; } SecondPolicies[4];
static ULONG SecondPolicyCount;
static VOID SecondDefaults(ULONG Kind) {
    Wire &w = SecondReply;
    w.N = 0;
    if (Kind == DEFAULTS_NONE) return; /* the model's own few entries */
    ULONG more = Kind == DEFAULTS_LONG ? 4 : 0, less = Kind == DEFAULTS_SHORT;
    w.Entry(0xff05, (USHORT)(20 + more - less)).Byte(0x13).Le16(0x1122).Byte(0x44).Byte(0x55).Byte(0xee, 15 + more - less);
    w.Entry(0xfe09, 4).Byte(FW_AWDL_PEERS).Byte(0, 3);
    w.Entry(0xfe00, (USHORT)(44 + more - less)).Count(0x20, 44 + more - less);
    w.Entry(0xfe01, (USHORT)(20 + more - less)).Count(0x60, 6);
    if (Kind == DEFAULTS_LONG) w.Bytes(OtherBssid, 6); else w.Byte(0, 6);
    w.Count(0x6c, 8 + more - less);
    if (Kind == DEFAULTS_ODD) w.Entry(0xff04, 10).Count(0x90, 10);
    else w.Entry(0xff04, (USHORT)(less ? 3 : more ? 72 : 56)).Count(0x90, less ? 3 : more ? 72 : 56);
    w.Entry(0xff12, 40).Byte(0xcc, 40);
    w.Entry(0x00bf, (USHORT)(less ? 1 : more ? 16 : 14)).Byte(Kind == DEFAULTS_ODD ? 45 : 191);
    if (!less) w.Byte(12).Count(0xd0, more ? 14 : 12);
    if (Kind == DEFAULTS_ODD) w.Entry(0xfe01, 200).Byte(0x77, 60); /* longer than what is left */
}
static VOID SecondPolicy(void) {
    if (SecondReply.N) FwSetReplyPayload(8, SecondReply.B, SecondReply.N);
    for (ULONG i = 0; i < SecondPolicyCount; ++i) FwSetReply(FW_ON_SECOND | SecondPolicies[i].Command, SecondPolicies[i].Status);
}
static VOID SecondAnswer(ULONG Command, LONG Status) {
    SecondPolicies[SecondPolicyCount].Command = Command;
    SecondPolicies[SecondPolicyCount++].Status = Status;
}

/* ------------------------------------------------ what the firmware must get */
/* The sequence for a station on Channel (0: none): channel of each slot, and of
 * the master. Rows of four slots. */
struct Sequence { UCHAR Station, Master, Row[4], Slot8; };
static const Sequence Sequences[] = {
    {0, 6, {6, 0, 6, 149}, 6},      {1, 1, {1, 0, 1, 0}, 1},          {6, 6, {6, 0, 6, 0}, 6},
    {11, 11, {11, 0, 11, 0}, 11},   {36, 6, {36, 36, 36, 36}, 6},     {40, 6, {6, 0, 6, 149}, 6},
    {44, 6, {44, 44, 44, 44}, 6},   {100, 6, {100, 100, 100, 100}, 6}, {149, 6, {149, 149, 149, 149}, 6},
    {157, 6, {157, 157, 157, 157}, 6}, {161, 6, {6, 0, 6, 149}, 6},   {165, 6, {6, 0, 6, 149}, 6}};
static const Sequence &SequenceFor(UCHAR Station) {
    for (ULONG i = 0; i < RTL_NUMBER_OF(Sequences); ++i) if (Sequences[i].Station == Station) return Sequences[i];
    return Sequences[0];
}
static UCHAR SlotChannel(const Sequence &S, ULONG I) { return I == 8 ? S.Slot8 : S.Row[I / 4]; }
struct Want {
    ULONG Kind;
    const Sequence *S;
    const char *Country;
    BOOLEAN Known(void) const { return Kind != DEFAULTS_NONE && Kind != DEFAULTS_SHORT; }
    VOID Election(Wire &W) const {
        W.Entry(0xff05, 19).Byte(Known() ? 0x13 : 0).Le16(Known() ? 0x1122 : 0).Byte(0).Byte(Known() ? 0x55 : 0);
        W.Bytes(FwSecond()->Address, 6).Le32(65).Le32(65);
    }
    VOID Timing(Wire &W) const {
        W.Entry(0xfe00, 43).Byte(Known() ? 0x20 : 0).Byte(0xba).Byte(0, 2);
        if (Known()) W.Count(0x24, 4); else W.Byte(0, 4);
        W.Byte(1).Byte(2).Bytes(FwSecond()->Address, 6).Byte(0);
        if (Known()) W.Count(0x31, 26); else W.Byte(0, 26);
    }
    VOID Periods(Wire &W) const {
        static const UCHAR usual[6] = {0x00, 0x25, 0x00, 0xff, 0x94, 0x73};
        W.Entry(0xfe01, 20).Byte(1, 2);
        if (Known()) W.Count(0x62, 4); else W.Le16(16).Byte(4).Byte(3);
        W.Bytes(Kind == DEFAULTS_LONG ? OtherBssid : usual, 6).Le16(110).Le16(0);
        if (Known()) W.Count(0x70, 4); else W.Byte(0, 4);
    }
    VOID Mark(Wire &W) const {
        if (!Known()) return;
        if (Kind == DEFAULTS_ODD) { W.Entry(0xff04, 10).Count(0x90, 3).Byte(S->Master).Count(0x94, 6); return; }
        W.Entry(0xff04, 71).Count(0x90, 3).Byte(S->Master).Count(0x94, 13).Byte(3, 4).Count(0xa5, 13).Byte(1).Count(0xb3, 4);
        for (ULONG i = 0; i < 16; ++i) {
            UCHAR c = SlotChannel(*S, i);
            if (c && c <= 14) W.Byte(0x2b).Byte(c);
            else if (c) W.Byte(0x1d).Byte((UCHAR)(c + 2)); /* the tables above name lower channels only */
            else W.Byte(0, 2);
        }
    }
    VOID Channels(Wire &W) const {
        W.Entry(0xff12, 38).Byte(0x0f).Byte(3).Byte(0).Byte(3).Byte(0xff, 2);
        for (ULONG i = 0; i < 16; ++i) {
            UCHAR c = SlotChannel(*S, i);
            W.Byte(c).Byte(c == 0 ? 0 : c <= 14 ? 81 : 128);
        }
    }
    VOID Template(Wire &W, BOOLEAN Master) const {
        const UCHAR *own = FwSecond()->Address;
        USHORT map = 0;
        for (ULONG i = 0; i < 16; ++i) {
            UCHAR c = SlotChannel(*S, i);
            map |= c == 6 ? 1 : c == 44 ? 2 : c == 149 ? 4 : 0;
        }
        if (!Master) W.Air(0x06, 9).Byte(0, 9);
        W.Air(0x18, 40).Bytes(own, 6).Bytes(own, 6).Le32(0).Le32(0).Le32(65).Le32(65).Byte(0, 12);
        W.Air(0x0c, 47).Byte(0x23).Byte(0xab).Bytes(Country, 2).Byte(0).Le16(map ? map : 1).Byte(0, 8).Bytes(own, 6);
        W.Le16(4).Byte(0, 4).Le16(0x21).Byte(0, 18);
        W.Air(0x07, 20).Byte(0, 2).Byte(0x6f).Byte(0x88).Byte(0x1b).Byte(0xff, 2).Byte(0, 8).Byte(0x96).Byte(0).Byte(1).Byte(0, 2);
        if (Kind == DEFAULTS_FULL) W.Air(0x11, 14).Byte(191).Byte(12).Count(0xd0, 12);
        if (Kind == DEFAULTS_LONG) W.Air(0x11, 16).Byte(191).Byte(12).Count(0xd0, 14);
        W.Air(0x15, 2).Byte(0xa2).Byte(1);
        if (Master) W.Air(0x06, 9).Byte(0, 9);
    }
    /* The commands: the start, and the four sorts of parameters. */
    VOID Start(Wire &W) const {
        W.N = 0;
        W.Byte(2).Byte(6).Byte(0, 3).Entry(0xfe08, 3).Byte(0, 3);
        Election(W); Timing(W); Periods(W); Mark(W);
    }
    VOID Follow(Wire &W) const { W.N = 0; Channels(W); Mark(W); }
    VOID Master(Wire &W) const { W.N = 0; Election(W); Timing(W); Mark(W); }
    VOID Often(Wire &W) const { W.N = 0; Periods(W); Mark(W); }
    VOID Frames(Wire &W) const {
        static Wire sync, master;
        W.N = sync.N = master.N = 0;
        Template(sync, FALSE); Template(master, TRUE);
        W.Entry(0xfe02, (USHORT)sync.N).Bytes(sync.B, sync.N).Entry(0xfe03, (USHORT)master.N).Bytes(master.B, master.N);
    }
};
static Want Wanted(UCHAR Station, ULONG Kind = DEFAULTS_FULL, const char *Country = "US") {
    Want w = {Kind, &SequenceFor(Station), Country};
    return w;
}
static const Wire &Constant(void) {
    static Wire w;
    w.N = 0;
    return w.Entry(0xfe0a, 2).Byte(0x6e).Byte(1);
}

/* ------------------------------------------------- reading the transcript */
static BOOLEAN OnSecond(const FW_COMMAND *C) { return C->Bytes[13] == 1 && C->Id != 8; }
/* The next command on the second interface at or after *At; steps behind it. */
static const FW_COMMAND *SecondNext(ULONG *At) {
    while (*At < FwCommandCount()) {
        const FW_COMMAND *c = FwCommand((*At)++);
        if (OnSecond(c)) return c;
    }
    return NULL;
}
static ULONG SecondCount(ULONG From = 0) {
    ULONG n = 0;
    while (SecondNext(&From)) ++n;
    return n;
}
/* Address, start, ring 31, sequence, constant, templates: as written down, and
 * nothing between them. *At ends behind them. */
static BOOLEAN SecondStarted(const Want &W, ULONG *At) {
    static Wire w;
    const FW_COMMAND *address = SecondNext(At), *start = SecondNext(At);
    ULONG before = *At;
    const FW_COMMAND *follow = SecondNext(At), *constant = SecondNext(At), *frames = SecondNext(At);
    const FW_RING_OPEN *ring = NULL;
    for (ULONG i = 0; i < FwRingOpenCount(); ++i)
        if (FwRingOpen(i)->Kind == 1 && FwRingOpen(i)->Id == 31) ring = FwRingOpen(i); /* the last one */
    BOOLEAN ok = frames && address->Id == 1 && start->Id == 2 && follow->Id == 12 && constant->Id == 12 && frames->Id == 12;
    ok = ok && address->Size == 30 && !memcmp(address->Bytes + 24, FwSecond()->Address, 6);
    W.Start(w); ok = ok && w.Is(start);
    W.Follow(w); ok = ok && w.Is(follow);
    ok = ok && Constant().Is(constant);
    W.Frames(w); ok = ok && w.Is(frames);
    if (!ok) ReplayNote("the commands of the start differ from the written ones");
    ok = ok && ring && ring->Commands == before;
    if (!ring || ring->Commands != before) ReplayNote("ring 31 is not opened right behind the start");
    return ok;
}
/* The rounds of the refresh from From on. */
struct Rounds {
    ULONG Count, Other;  /* whole rounds as written down; commands that belong to none */
    ULONG InScan;
    ULONGLONG First, Last, Shortest, Longest;
};
static Rounds SecondRounds(const Want &W, ULONG From) {
    static Wire master, often, frames;
    Rounds r = {};
    r.Shortest = ~0ull;
    W.Master(master); W.Often(often); W.Frames(frames);
    for (ULONG at = From;;) {
        const FW_COMMAND *c = SecondNext(&at);
        if (!c) break;
        r.InScan += c->ScanActive;
        ULONG next = at;
        const FW_COMMAND *b = SecondNext(&next), *f = SecondNext(&next), *k = SecondNext(&next);
        if (c->Id != 12 || !master.Is(c) || !k || !often.Is(b) || !frames.Is(f) || !Constant().Is(k)) { ++r.Other; continue; }
        r.InScan += b->ScanActive + f->ScanActive + k->ScanActive;
        if (r.Count++) {
            ULONGLONG gap = c->Time - r.Last;
            if (gap < r.Shortest) r.Shortest = gap;
            if (gap > r.Longest) r.Longest = gap;
        } else {
            r.First = c->Time;
        }
        r.Last = c->Time;
        at = next;
    }
    return r;
}
static VOID RoundsNote(const char *Text, const Rounds &R) {
    ReplayPrint("NOTE ");
    ReplayPrint(Text);
    ReplayPrint(": rounds, other commands, shortest and longest gap ");
    ReplayPrintHex32(R.Count);
    ReplayPrintHex32(R.Other);
    ReplayPrintHex32((ULONG)R.Shortest);
    ReplayPrintHex32((ULONG)R.Longest);
    ReplayPrint("\n");
}
/* The driver's record of it: state, master channel, starts, rounds, refused, last status. */
enum { SECOND_OFF, SECOND_RUNS, SECOND_GIVEN_UP };
static BOOLEAN SecondRecord(ULONG State, UCHAR Master, ULONG Starts, ULONG Refused, ULONG Status, LONG RoundCount = -1) {
    ULONG r[FW_AWDL_RECORD];
    FwAwdlRecord(r);
    BOOLEAN ok = r[9] == (State | (ULONG)Master << 8 | Starts << 16) && r[11] == Refused && r[12] == Status &&
                 (RoundCount < 0 || r[10] == (ULONG)RoundCount);
    if (!ok) {
        ReplayPrint("NOTE the record of the second interface ");
        for (ULONG i = 9; i < 13; ++i) ReplayPrintHex32(r[i]);
        ReplayPrint("\n");
    }
    return ok;
}
/* The same in the registry, whose copy may be a few rounds older. */
static BOOLEAN SecondWritten(ULONG State, UCHAR Master, ULONG Starts, ULONG LeastRounds) {
    const OS_RECORD *r = OsLastRecord(AwdlName);
    return r && r->Length == 4 * FW_AWDL_RECORD && !memcmp(r->Bytes, "CWA2", 4) &&
           Get32(r->Bytes + 36) == (State | (ULONG)Master << 8 | Starts << 16) && Get32(r->Bytes + 40) >= LeastRounds;
}
static BOOLEAN Quietly(void) {
    return !FwFaulted() && !FwRecoveryRequests() && !FwSecond()->Wrong && !FwSecond()->Scans && !FwSecond()->Joins;
}

/* --------------------------------------------------------------- scenarios */
/* The station's network on Channel; Boot's on 36. The scan of the boot comes
 * before the interface runs, so that it is started once, behind that scan. */
static BOOLEAN SecondBoot(ULONG Kind, UCHAR Channel = 36) {
    FW_AP ap = {};
    memcpy(ap.Bssid, ApBssid, 6);
    ap.Channel = Channel;
    ap.SsidLength = sizeof(ApSsid) - 1;
    memcpy(ap.Ssid, ApSsid, ap.SsidLength);
    ap.Rsn = TRUE;
    SecondDefaults(Kind);
    return BootWith(&ap, 1, SecondPolicy, TRUE);
}
static BOOLEAN SecondJoin(const char *Ids, UCHAR Channel = 36) {
    FW_CONNECT_SCRIPT s = Script(0);
    AddEvent(s, 5, 0x80000001, 0);
    FwSetConnectScript(&s);
    ConnectSpec spec = Wpa2();
    spec.Channel = Channel;
    spec.Band = Channel <= 14 ? WDI_BAND_ID_2400 : WDI_BAND_ID_5000;
    ConnectRun c = StartConnect(spec);
    FinishConnect(c);
    OsPump(5);
    if (!Succeeded(c)) ReplayCheck(Ids, FALSE, "precondition: associated (scenario not run further)");
    return Succeeded(c);
}
static VOID SecondDone(void) { SecondPolicyCount = 0; Teardown(); }

static void ScenarioSecondNotWanted(void) {
    Scenario("the second interface is not started unasked");
    for (ULONG on = 0; on < 2; ++on) {
        AwdlBoot(on, 0x2000000);
        BOOLEAN up = SecondBoot(DEFAULTS_FULL) && SecondJoin("N21") && Keyed();
        OsPump(7000);
        BOOLEAN standby = FwStandby(TRUE) && FwStandby(FALSE);
        OsSleepWarm();
        OsWakeWarm();
        OsPump(200);
        ReplayCheck("N21", up && standby && !SecondCount() && !Opened(1, 31) && Quietly() && StationReceives(0x41),
                    on ? "WifiAwdl = 1: nothing but the question, also across a sleep" : "without the setting: nothing at all");
        SecondDone();
    }
    AwdlBoot(2, 0x1000000);
    BOOLEAN up = SecondBoot(DEFAULTS_FULL) && SecondJoin("N21") && Keyed();
    OsPump(4000);
    ReplayCheck("N21", up && !SecondCount() && Quietly() && StationReceives(0x42) && SecondRecord(SECOND_OFF, 0, 0, 0, 0),
                "WifiAwdl = 2 without room for its rings: nothing");
    SecondDone();
    AwdlDone();
}
static void ScenarioSecondStart(void) {
    Scenario("the start and the refresh of the second interface");
    AwdlBoot(2, 0x2000000);
    if (!SecondBoot(DEFAULTS_FULL)) { SecondDone(); AwdlDone(); return; }
    OsPump(200);
    ULONG at = 0;
    Rounds r;
    ReplayCheck("N22", SecondStarted(Wanted(0), &at) && SecondCount() == 5 && Quietly(),
                "address, start, ring 31, sequence, constant and templates, byte for byte");
    const FW_RING_OPEN *o = Opened(1, 31);
    UCHAR m[0x34 + 10] = {1, 0, 4, 0, 31, 0, 31};
    Put32(m + 8, 0x10560000);
    memset(m + 0x10, 0xff, 8);
    m[0x19] = 1; m[0x1a] = 78; m[0x1c] = 18; m[0x20] = 16; m[0x24] = 4;
    static const UCHAR client[10] = {0, 1, 6, 3, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    memcpy(m + 0x34, client, 10);
    ULONG first, last;
    ReplayCheck("N22", o && o->Length == sizeof(m) && !memcmp(o->Bytes, m, sizeof(m)) &&
                           FwRxPool(&first, &last) == 2047 && RingsApart(first, last),
                "ring 31 has 256 places of its own, for broadcasts of interface 1");
    static const UCHAR station[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    const UCHAR *own = FwSecond()->Address;
    ReplayCheck("N23", (own[0] & 3) == 2 && memcmp(own, station, 6), "a local address that is not the station's");
    ULONGLONG started = FwCommand(at - 1)->Time;

    /* Without a link. */
    OsPump(10000);
    r = SecondRounds(Wanted(0), at);
    RoundsNote("without a link", r);
    ReplayCheck("N24", r.Count == 3 && !r.Other && r.Shortest >= 3150 && r.Longest <= 3270 && r.First - started <= 3270 &&
                           r.First - started >= 3100,
                "one round of four commands every 3150 ms, the first as long after the start");
    ReplayCheck("N34", SecondWritten(SECOND_RUNS, 6, 1, 1), "the registry has the record without a link");
    /* A join and a slow handshake. */
    OsPump(1500);
    ULONG from = FwCommandCount();
    BOOLEAN joined = SecondJoin("N24");
    OsPump(4000);
    ReplayCheck("N24", joined && !SecondCount(from), "nothing during a join and a handshake of 4 s");
    from = FwCommandCount();
    ReplayCheck("N24", Keyed(), "the handshake completes");
    OsPump(150);
    static Wire w;
    Want want = Wanted(36);
    want.Follow(w);
    at = from;
    const FW_COMMAND *follow = SecondNext(&at);
    ReplayCheck("N29", follow && follow->Id == 12 && w.Is(follow), "then the station's channel is in the sequence");
    r = SecondRounds(want, at);
    ReplayCheck("N24", r.Count == 1 && !r.Other, "and one round, not several, makes up for the wait");
    /* A scan that is running when the next round is due. */
    from = FwCommandCount();
    OsPump(2900);
    FwSetScanTime(600);
    ULONG size = 0, indications = OsIndicationCount();
    Send(WDI_TASK_SCAN, ScanM1(&size, ++Tid), &size);
    ULONG scan = FwCommandCount();
    BOOLEAN done = OsPumpUntilIndication(WDI_INDICATION_SCAN_COMPLETE, indications, 20000);
    LONG run = FwFindCommand(65551, scan);
    ULONGLONG end = FwNow();
    BOOLEAN waited = run >= 0 && !SecondCount((ULONG)run) && !FwSecond()->On && !FwSecond()->Ring;
    const FW_COMMAND *stop = SecondNext(&scan);
    ReplayCheck("N36", done && waited && stop && stop->Id == 3 && scan == (ULONG)run && end - FwCommand((ULONG)run)->Time >= 600 &&
                           end - FwCommand((ULONG)run)->Time < 7000,
                "it is stopped right before the scan, which completes");
    at = (ULONG)run;
    UCHAR before[6];
    memcpy(before, FwSecond()->Address, 6);
    OsPump(300);
    ReplayCheck("N36", SecondStarted(want, &at) && !SecondNext(&at) && FwSecond()->Starts == 2 && !memcmp(before, FwSecond()->Address, 6),
                "then the whole start, once, for the station's channel");
    OsPump(3200);
    r = SecondRounds(want, at);
    ReplayCheck("N24", r.Count == 1 && !r.Other && !r.InScan, "none during a scan of 600 ms, one its time after the new start");
    ReplayCheck("N24", StationReceives(0x43) && Quietly(), "the station receives");
    /* The country of the station. */
    from = FwCommandCount();
    FwSetCountry("DE");
    OsPump(3400);
    BOOLEAN german = SecondRounds(Wanted(36, DEFAULTS_FULL, "DE"), from).Count == 1;
    from = FwCommandCount();
    FwSetCountry(NULL);
    OsPump(3400);
    ReplayCheck("N31", german && SecondRounds(want, from).Count == 1, "the templates carry the station's country, without one US");
    /* The record, by now also one written to the registry. */
    ULONG all = 0;
    for (ULONG i = 0; i < FwCommandCount(); ++i) {
        const FW_COMMAND *c = FwCommand(i);
        all += OnSecond(c) && c->Id == 12 && Get16(c->Bytes + 24) == 0xff05;
    }
    ReplayCheck("N34", SecondRecord(SECOND_RUNS, 6, 2, 0, 0, (LONG)all), "the record: runs, two starts, every round, nothing refused");
    OsPump(11000);
    ReplayCheck("N34", SecondWritten(SECOND_RUNS, 6, 2, all + 1), "the same in the registry");
    /* The link ends. */
    from = FwCommandCount();
    Send(WDI_TASK_DISCONNECT, DisconnectM1(&size, ++Tid), &size);
    OsPump(200);
    at = from;
    Wanted(0).Follow(w);
    follow = SecondNext(&at);
    ReplayCheck("N29", w.Is(follow), "after a disconnect 6 and 149 again");
    SecondDone();
    AwdlDone();
}
static void ScenarioSecondAddress(void) {
    Scenario("the address of the second interface");
    UCHAR first[6] = {};
    AwdlBoot(2, 0x2000000);
    BOOLEAN ok = TRUE;
    for (ULONG i = 0; i < 6; ++i) {
        OsSetRandom(0x1234567 * (i + 1));
        ok = SecondBoot(DEFAULTS_FULL) && ok;
        OsPump(200);
        const UCHAR *own = FwSecond()->Address;
        ok = ok && FwSecond()->On && (own[0] & 3) == 2 && memcmp(own, first, 6);
        memcpy(first, own, 6);
        SecondDone();
    }
    ReplayCheck("N23", ok, "with each start of the device another local address, never a group");
    OsSetRandom(0);
    BOOLEAN up = SecondBoot(DEFAULTS_FULL) && SecondJoin("N23") && Keyed();
    OsPump(4000);
    ReplayCheck("N23", up && !SecondCount() && Quietly() && StationReceives(0x44) &&
                           SecondRecord(SECOND_GIVEN_UP, 6, 0, 0, (ULONG)STATUS_UNSUCCESSFUL),
                "without random numbers it is not started");
    OsSetRandom(1);
    SecondDone();
    AwdlDone();
}
static void ScenarioSecondRefused(void) {
    Scenario("the firmware refuses commands of the second interface");
    AwdlBoot(2, 0x2000000);
    for (ULONG id = 1; id <= 2; ++id) {
        SecondAnswer(id, 5);
        BOOLEAN up = SecondBoot(DEFAULTS_FULL);
        OsPump(200);
        BOOLEAN written = SecondWritten(SECOND_GIVEN_UP, 6, 0, 0);
        OsPump(3800);
        up = up && SecondJoin("N25") && Keyed();
        OsPump(4000);
        ReplayCheck("N25", up && SecondCount() == id && !Opened(1, 31) && Quietly() && StationReceives(0x45),
                    id == 1 ? "the address: nothing more is sent" : "the start: nothing more is sent, ring 31 stays closed");
        ReplayCheck("N34", written && SecondRecord(SECOND_GIVEN_UP, 6, 0, 1, (ULONG)STATUS_DEVICE_PROTOCOL_ERROR, 0),
                    "the record: given up, one command refused");
        SecondDone();
    }
    BOOLEAN up = SecondBoot(DEFAULTS_FULL) && SecondJoin("N25") && Keyed();
    OsPump(200);
    Want want = Wanted(36);
    ULONG from = FwCommandCount();
    FwSetReply(FW_ON_SECOND | 12, 5);
    OsPump(3300);
    FwSetReply(FW_ON_SECOND | 12, 0);
    OsPump(6500);
    Rounds r = SecondRounds(want, from);
    RoundsNote("one round refused", r);
    ReplayCheck("N25", up && r.Count == 3 && !r.Other && r.Shortest >= 3150 && r.Longest <= 3270 && Quietly() && StationReceives(0x46) &&
                           !FwSecond()->Stops,
                "a refused round: the next one comes at its time");
    ReplayCheck("N34", SecondRecord(SECOND_RUNS, 6, 1, 4, (ULONG)STATUS_DEVICE_PROTOCOL_ERROR), "the record counts its four commands");
    SecondDone();
    AwdlDone();
}
static void ScenarioSecondSilent(void) {
    static const struct { ULONG Id, Starts, Commands, Stops; BOOLEAN StopToo; const char *Text; } runs[] = {
        {1, 0, 1, 0, FALSE, "no answer to the address: nothing more is sent"},
        {2, 0, 3, 1, FALSE, "no answer to the start: one stop, then nothing"},
        {12, 1, 7, 1, FALSE, "no answer to a refresh: ring closed, one stop, then nothing"},
        {12, 1, 7, 1, TRUE, "no answer to a refresh and none to the stop: the same"}};
    Scenario("the firmware does not answer the second interface");
    AwdlBoot(2, 0x2000000);
    for (ULONG i = 0; i < RTL_NUMBER_OF(runs); ++i) {
        if (runs[i].Id != 12) SecondAnswer(runs[i].Id, FW_NONE);
        if (runs[i].StopToo) SecondAnswer(3, FW_NONE);
        BOOLEAN up = SecondBoot(DEFAULTS_FULL);
        OsPump(200);
        if (runs[i].Id == 12) FwSetReply(FW_ON_SECOND | 12, FW_NONE);
        OsPump(7000);
        BOOLEAN silent = !FwSecond()->On && !FwSecond()->Ring && FwSecond()->Stops == runs[i].Stops && SecondCount() == runs[i].Commands;
        FwAnswerLate(runs[i].Id == 12 ? 12 : runs[i].Id);
        up = up && SecondJoin("N26") && Keyed();
        OsPump(6000);
        OsSleepWarm();
        OsWakeWarm();
        OsPump(300);
        ReplayCheck("N26", up && silent && SecondCount() == runs[i].Commands && Quietly() && StationReceives(0x47), runs[i].Text);
        ReplayCheck("N34", SecondRecord(SECOND_GIVEN_UP, 6, runs[i].Starts, 0, (ULONG)STATUS_IO_TIMEOUT), "the record: given up, no answer");
        SecondDone();
    }
    AwdlDone();
}
static VOID HaltAtStop(ULONGLONG);
static BOOLEAN StandbyRaceResult;
static ULONG StandbyRaceWorkers, StandbyRaceRecords;
static VOID StandbyRaceDuringTimer(void) {
    StandbyRaceResult = FwStandby(TRUE);
    StandbyRaceWorkers = OsWorkerRuns();
    StandbyRaceRecords = OsRecordCount();
}
static void ScenarioSecondSleep(void) {
    Scenario("sleep and quiet while the second interface runs");
    AwdlBoot(2, 0x2000000);
    for (ULONG kind = 0; kind < 4; ++kind) {
        BOOLEAN standby = kind & 1, linked = kind & 2;
        BOOLEAN up = SecondBoot(DEFAULTS_FULL) && (!linked || (SecondJoin("N28") && Keyed()));
        OsPump(3300);
        UCHAR own[6];
        memcpy(own, FwSecond()->Address, 6);
        BOOLEAN on = FwSecond()->On && FwSecond()->Ring;
        BOOLEAN slept = standby ? FwStandby(TRUE) : OsSleepWarm();
        ULONG at = FwCommandCount();
        ReplayCheck("N27", up && on && slept && !FwSecond()->On && !FwSecond()->Ring && FwSecond()->Stops == 1 && Quietly(),
                    standby ? "quiet: the ring is closed, then the interface stopped" : "sleep: the ring is closed, then the interface stopped");
        OsPump(5000);
        ReplayCheck("N28", FwCommandCount() == at && Quietly(), "nothing is sent until the resume");
        BOOLEAN woke = standby ? FwStandby(FALSE) : OsWakeWarm();
        OsPump(300);
        BOOLEAN again = SecondStarted(Wanted(linked ? 36 : 0), &at);
        ReplayCheck("N28", woke && again && !SecondCount(at) && FwSecond()->Starts == 2 && FwSecond()->On && FwSecond()->Ring && Quietly(),
                    "then the whole start, once");
        ReplayCheck("N23", !memcmp(own, FwSecond()->Address, 6), "with the same address");
        OsPump(3200);
        ReplayCheck("N28", SecondRounds(Wanted(linked ? 36 : 0), at).Count == 1 && SecondRecord(SECOND_RUNS, 6, 2, 0, 0) &&
                               (!linked || StationReceives(0x48)),
                    "and the refresh as before");
        SecondDone();
    }
    /* The stop gets no answer. */
    for (ULONG standby = 0; standby < 2; ++standby) {
        SecondAnswer(3, FW_NONE);
        BOOLEAN up = SecondBoot(DEFAULTS_FULL) && SecondJoin("N26") && Keyed();
        OsPump(200);
        up = up && FwSecond()->On && (standby ? FwStandby(TRUE) : OsSleepWarm());
        OsPump(1000);
        up = up && (standby ? FwStandby(FALSE) : OsWakeWarm());
        ULONG at = FwCommandCount();
        OsPump(4000);
        ReplayCheck("N26", up && FwSecond()->Stops == 1 && !SecondCount(at) && Quietly() && StationReceives(0x4a) &&
                               SecondRecord(SECOND_GIVEN_UP, 6, 1, 0, (ULONG)STATUS_IO_TIMEOUT),
                    standby ? "no answer to the stop before the quiet: it is not started again"
                            : "no answer to the stop before the sleep: it is not started again");
        SecondDone();
    }
    /* A scan has stopped it already. */
    BOOLEAN up = SecondBoot(DEFAULTS_FULL);
    OsPump(200);
    ULONG size = 0;
    FwSetScanTime(600);
    Send(WDI_TASK_SCAN, ScanM1(&size, ++Tid), &size);
    OsPump(100);
    BOOLEAN scan = FwScanActiveInFirmware(), quiet = FwStandby(TRUE);
    ReplayCheck("N28", up && scan && quiet && !FwSecond()->On && FwSecond()->Stops == 1 && Quietly(), "quiet during a scan: no second stop");
    ULONG quietFrom = FwCommandCount();
    OsPump(3000);
    BOOLEAN nothing = !SecondCount(quietFrom);
    FwStandby(FALSE);
    OsPump(5000);
    ReplayCheck("N28", nothing && FwSecond()->On && FwSecond()->Starts == 2 && Quietly(), "and started again after both");
    SecondDone();
    /* WifiTimer racing WifiStandbyQuiet(TRUE) during WifiAwdlStop: the timer
     * passed its pre-lock StandbyQuiet check, then blocked on Bus.Lock while
     * WifiStandbyQuiet stopped AWDL and set StandbyQuiet = 1. After acquiring
     * Bus.Lock, WifiTimer must re-check Stopping/StandbyQuiet and bail out
     * without running WifiPoll, WifiCxTick, registry snapshots, or teardown. */
    {
        BOOLEAN up = SecondBoot(DEFAULTS_FULL) && SecondJoin("N28") && Keyed();
        OsPump(200);
        /* Advance past LinkStatsNext (2 s) and PerfRecordNext (10 s) without
         * firing the timer yet so a racing WifiTimer that forgets to re-check
         * StandbyQuiet after Bus.Lock would enqueue Cx.Worker and write PerfV1
         * while quiet. */
        FwAdvance(10000);
        BOOLEAN on = FwSecond()->On && FwSecond()->Ring && FwReady();
        ULONG indBefore = OsIndicationCount();
        StandbyRaceResult = FALSE;
        StandbyRaceWorkers = StandbyRaceRecords = 0;
        OsWaitLockHook = StandbyRaceDuringTimer;
        OsRunTimer();
        OsWaitLockHook = NULL;
        ULONG at = FwCommandCount();
        BOOLEAN intact = up && on && StandbyRaceResult && FwReady() && !FwSecond()->On &&
                         !FwSecond()->Ring && FwSecond()->Stops == 1 && !OsTimerArmed() &&
                         OsRecordCount() == StandbyRaceRecords &&
                         OsFindIndication(WDI_INDICATION_DISASSOCIATION, indBefore) < 0 && Quietly();
        OsPump(2000);
        BOOLEAN quietSilent = FwCommandCount() == at && !OsTimerArmed() &&
                              OsWorkerRuns() == StandbyRaceWorkers &&
                              OsRecordCount() == StandbyRaceRecords && Quietly();
        BOOLEAN woke = FwStandby(FALSE);
        OsPump(300);
        ReplayCheck("N28", intact && quietSilent && woke && FwReady() && FwSecond()->On &&
                           FwSecond()->Starts == 2 && StationReceives(0x4d) && Quietly(),
                    "poll timer racing standby quiet during AWDL stop does not run poll/tick/records");
        SecondDone();
    }
    /* Same race when WifiAwdlStop faults: without the post-lock StandbyQuiet
     * re-check, the racing timer enters WifiPoll (which returns Bus.LastError),
     * clears Ready, closes the port, and records a fault while still quiet. */
    {
        BOOLEAN up = SecondBoot(DEFAULTS_FULL) && SecondJoin("N35") && Keyed();
        OsPump(200);
        BOOLEAN on = FwSecond()->On && FwReady();
        ULONG indBefore = OsIndicationCount();
        StandbyRaceResult = FALSE;
        StandbyRaceWorkers = StandbyRaceRecords = 0;
        FwTickHook = HaltAtStop;
        OsWaitLockHook = StandbyRaceDuringTimer;
        OsRunTimer();
        OsWaitLockHook = NULL;
        FwTickHook = NULL;
        BOOLEAN heldDuringQuiet = up && on && StandbyRaceResult && FwFaulted() && FwReady() &&
                                  !OsTimerArmed() && OsRecordCount() == StandbyRaceRecords &&
                                  OsFindIndication(WDI_INDICATION_DISASSOCIATION, indBefore) < 0;
        OsPump(2000);
        heldDuringQuiet = heldDuringQuiet && FwReady() && OsWorkerRuns() == StandbyRaceWorkers &&
                          OsRecordCount() == StandbyRaceRecords && !FwRecoveryRequests();
        BOOLEAN woke = FwStandby(FALSE);
        OsPump(3000);
        ReplayCheck("N35", heldDuringQuiet && woke &&
                           OsFindIndication(WDI_INDICATION_DISASSOCIATION, indBefore) >= 0 &&
                           FwRecoveryRequests() == 1 && OsRegistryValue("WifiAwdl") == 1,
                    "poll timer racing a faulting AWDL stop stays quiet until standby ends");
        SecondDone();
    }
    AwdlDone();
}
/* Scans without a link, one after the other, and one whose stop gets no answer. */
static void ScenarioSecondScans(void) {
    Scenario("scans while the second interface runs");
    AwdlBoot(2, 0x2000000);
    BOOLEAN up = SecondBoot(DEFAULTS_FULL), good = TRUE;
    OsPump(1500);
    for (ULONG i = 0; i < 3; ++i) {
        ULONG size = 0, indications = OsIndicationCount(), at = FwCommandCount();
        ULONGLONG begin = FwNow();
        BOOLEAN on = FwSecond()->On && FwSecond()->Ring;
        Send(WDI_TASK_SCAN, ScanM1(&size, ++Tid), &size);
        good = good && on && OsPumpUntilIndication(WDI_INDICATION_SCAN_COMPLETE, indications, 20000) && FwNow() - begin < 3000;
        const FW_COMMAND *stop = SecondNext(&at);
        LONG run = FwFindCommand(65551, at - 1);
        good = good && stop && stop->Id == 3 && run == (LONG)at;
        OsPump(300);
        good = good && SecondStarted(Wanted(0), &at) && !SecondNext(&at) && FwSecond()->Starts == i + 2 && FwSecond()->Stops == i + 1;
    }
    OsPump(12000); /* the registry has it at the latest 10 s after the last time */
    ReplayCheck("N36", up && good && Quietly(), "three scans without a link: stopped, scanned to the end, started, each time");
    ReplayCheck("N34", SecondRecord(SECOND_RUNS, 6, 4, 0, 0) && SecondWritten(SECOND_RUNS, 6, 4, 1), "the record: four starts");
    SecondDone();
    SecondAnswer(3, FW_NONE);
    up = SecondBoot(DEFAULTS_FULL);
    OsPump(200);
    ULONG size = 0, indications = OsIndicationCount();
    ULONGLONG begin = FwNow();
    Send(WDI_TASK_SCAN, ScanM1(&size, ++Tid), &size);
    up = up && OsPumpUntilIndication(WDI_INDICATION_SCAN_COMPLETE, indications, 20000) && FwNow() - begin < 4500;
    OsPump(200);
    ULONG after = FwCommandCount();
    up = up && SecondJoin("N36") && Keyed();
    OsPump(4000);
    ReplayCheck("N36", up && FwSecond()->Stops == 1 && !SecondCount(after) && Quietly() && StationReceives(0x4b) &&
                           SecondRecord(SECOND_GIVEN_UP, 6, 1, 0, (ULONG)STATUS_IO_TIMEOUT),
                "no answer to the stop: the scan completes all the same, and it is not started again");
    SecondDone();
    AwdlDone();
}
/* What the firmware says about the interface, and frames of its neighbours. */
static void ScenarioSecondReports(void) {
    Scenario("reports of the second interface are counted");
    AwdlBoot(2, 0x2000000);
    FW_AP aps[2] = {};
    for (ULONG i = 0; i < 2; ++i) {
        memcpy(aps[i].Bssid, i ? OtherBssid : ApBssid, 6);
        aps[i].Channel = 36;
        aps[i].SsidLength = sizeof(ApSsid) - 1;
        memcpy(aps[i].Ssid, ApSsid, aps[i].SsidLength);
        aps[i].Rsn = TRUE;
        aps[i].Interface = (UCHAR)i; /* the second one is a neighbour's frame */
    }
    SecondDefaults(DEFAULTS_FULL);
    BOOLEAN up = BootWith(aps, 2, SecondPolicy, TRUE) && SecondJoin("N34") && Keyed();
    ULONG size = 0, indications = OsIndicationCount();
    Send(WDI_TASK_SCAN, ScanM1(&size, ++Tid), &size);
    up = up && OsPumpUntilIndication(WDI_INDICATION_SCAN_COMPLETE, indications, 20000);
    OsPump(300);
    for (ULONG i = 0; i < 7; ++i) FwSecondEvent(0x8000001c, (UCHAR)(i + 1));
    for (ULONG i = 0; i < 3; ++i) FwSecondEvent(0x8000001d, 0x71);
    for (ULONG i = 0; i < 2; ++i) FwSecondEvent(0x8000002c, 0x72);
    for (ULONG i = 0; i < 4; ++i) FwSecondEvent(0x80000001, 0x73);
    FwSetInterface(1);
    FwQueueEvent(0, 0x8000001c, 0); /* without the byte: counted, the state stays */
    FwSetInterface(0);
    OsPump(20);
    ULONG r[FW_AWDL_RECORD];
    FwAwdlRecord(r);
    ReplayCheck("N34", up && r[13] == 8 && r[14] == 7 && r[15] == 3 && r[16] == 2 && r[17] == 4 && r[18] == FwCountCommand(65551) && r[18] && Quietly() && StationReceives(0x4c),
                "each sort on its own, with the last state");
    SecondDone();
    AwdlDone();
}
/* An action frame with the marks of this protocol At bytes behind a header that
 * says it is Named bytes long; Size bytes in all. */
static VOID SecondFrame(const UCHAR *Sender, UCHAR Kind, ULONG Size = 300, ULONG Named = 0x60, ULONG At = 0x60, UCHAR Type = 0xd0, UCHAR Mark = 0x17) {
    static UCHAR b[2048];
    memset(b, 0, sizeof(b));
    b[2] = (UCHAR)Named; b[3] = (UCHAR)(Named >> 8);
    UCHAR *f = b + At;
    f[0] = Type;
    memset(f + 4, 0xff, 6);
    memcpy(f + 10, Sender, 6);
    f[24] = 0x7f; f[26] = Mark; f[27] = 0xf2; f[28] = 8; f[29] = 0x10; f[30] = Kind;
    FwSecondFrame(b, Size);
}
/* As in the record: length, kind, 1 readable | 2 ours | 4 the station's address | 8 not where the header says. */
static ULONG Note(ULONG Size, UCHAR Kind, UCHAR Flags) { return Size | (ULONG)Kind << 16 | (ULONG)Flags << 24; }
static void ScenarioSecondFrames(void) {
    Scenario("frames of the second interface: ours and others");
    static const UCHAR one[6] = {0x02, 0xc1, 0xc2, 0xc3, 0xc4, 0xc5}, station[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55} /* FwBind */, none[6] = {}, group[6] = {0x03, 0xc1, 0xc2, 0xc3, 0xc4, 0xc5};
    AwdlBoot(2, 0x2000000);
    BOOLEAN up = SecondBoot(DEFAULTS_FULL) && SecondJoin("N38") && Keyed();
    OsPump(100);
    ULONG r[FW_AWDL_RECORD];
    FwAwdlRecord(r);
    BOOLEAN clean = TRUE;
    for (ULONG i = 18; i < FW_AWDL_RECORD; ++i) if (r[i]) clean = FALSE;
    ReplayCheck("N38", up && FwSecond()->On && clean, "nothing before the first frame");
    UCHAR own[6], near[6];
    memcpy(own, FwSecond()->Address, 6);
    memcpy(near, own, 6); near[5] ^= 1; /* one bit away from ours */
    SecondFrame(own, 0);
    SecondFrame(own, 3, 280);
    SecondFrame(station, 0, 260);
    SecondFrame(own, 0, 300, 0x20); /* the header is longer than it says */
    SecondFrame(own, 3, 290);
    OsPump(20);
    FwAwdlRecord(r);
    ReplayCheck("N38", r[18] == 5 && r[19] == 5 && !r[20], "our own frames are ours, from either address");
    ReplayCheck("N38", r[21] == Note(300, 0, 3) && r[22] == Note(280, 3, 3) && r[23] == Note(260, 0, 5) && r[24] == Note(300, 0, 11) && !r[25],
                "the first four of them, no more");
    SecondFrame(near, 0, 310);
    SecondFrame(one, 3, 320, 0x18, 0x18);
    SecondFrame(one, 0, 0x60 + 40);                    /* the shortest one */
    SecondFrame(OtherBssid, 5, 2024, 2024 - 40, 2024 - 40); /* the last bytes of the buffer */
    SecondFrame(one, 0);
    OsPump(20);
    FwAwdlRecord(r);
    ReplayCheck("N38", r[18] == 10 && r[19] == 5 && r[20] == 5, "every other sender is foreign");
    ReplayCheck("N38", r[25] == Note(310, 0, 1) && r[26] == Note(320, 3, 1) && r[27] == Note(0x60 + 40, 0, 1) && r[28] == Note(2024, 5, 1) &&
                           r[21] == Note(300, 0, 3) && r[24] == Note(300, 0, 11),
                "the first four of those");
    SecondFrame(one, 0, 0x60 + 39);                     /* one byte short */
    SecondFrame(one, 0, 2024, 2024 - 39, 2024 - 39);
    SecondFrame(one, 0, 300, 0x60, 0x60, 0x80);         /* a beacon */
    SecondFrame(one, 0, 300, 0x60, 0x60, 0xd0, 0x18);   /* another vendor */
    SecondFrame(none, 0);
    SecondFrame(group, 0);
    SecondFrame(one, 0, 300, 0xffff, 0x20);             /* a header longer than all there is */
    for (ULONG size = 0; size < 5; ++size) SecondFrame(one, 0, size);
    OsPump(20);
    FwAwdlRecord(r);
    ReplayCheck("N38", r[18] == 22 && r[19] == 5 && r[20] == 5 && Quietly() && StationReceives(0x4d), "what cannot be read is neither, and does no harm");
    SecondDone();
    /* Unreadable ones only: they are in the record too. */
    AwdlBoot(2, 0x2000000);
    up = SecondBoot(DEFAULTS_FULL) && SecondJoin("N38") && Keyed();
    OsPump(100);
    SecondFrame(one, 0, 300, 0x60, 0x60, 0x80);
    SecondFrame(one, 0, 0x60);
    OsPump(20);
    FwAwdlRecord(r);
    ReplayCheck("N38", up && r[18] == 2 && !r[19] && !r[20] && r[21] == Note(300, 0x80, 0) && r[22] == Note(0x60, 0xff, 0) && !r[23] && !r[25],
                "an unreadable one is noted with the first byte behind the header");
    SecondDone();
    AwdlDone();
}
static void ScenarioSecondChannels(void) {
    Scenario("the channel sequence follows the station");
    AwdlBoot(2, 0x2000000);
    BOOLEAN all = TRUE, rounds = TRUE, joins = TRUE;
    static Wire w;
    for (ULONG i = 1; i < RTL_NUMBER_OF(Sequences); ++i) {
        const Sequence &s = Sequences[i];
        BOOLEAN up = SecondBoot(DEFAULTS_FULL, s.Station);
        OsPump(200);
        ULONG at = FwCommandCount();
        BOOLEAN low = s.Station <= 14;
        up = up && SecondJoin("N29", s.Station);
        LONG join = FwFindCommand(131072, at);
        const FW_COMMAND *c = low ? SecondNext(&at) : NULL;
        if (!(low ? c && c->Id == 3 && (LONG)at <= join && !FwSecond()->On : FwSecond()->On && FwSecond()->Stops == 0)) joins = FALSE;
        up = up && Keyed();
        OsPump(300);
        BOOLEAN same = s.Row[0] == 6 && s.Row[3] == 149; /* as without a link */
        BOOLEAN ok = up;
        if (low) {
            ok = ok && SecondStarted(Wanted(s.Station), &at);
        } else {
            c = SecondNext(&at);
            Wanted(s.Station).Follow(w);
            ok = ok && (same ? !c : c && w.Is(c));
        }
        ok = ok && !SecondNext(&at) && SecondRecord(SECOND_RUNS, s.Master, low ? 2 : 1, 0, 0);
        at = FwCommandCount();
        OsPump(3300);
        Rounds r = SecondRounds(Wanted(s.Station), at);
        if (!ok || r.Count != 1 || r.Other) { ReplayPrint("NOTE station channel "); ReplayPrintHex32(s.Station); ReplayPrint("\n"); }
        all = all && ok && Quietly();
        rounds = rounds && r.Count == 1 && !r.Other;
        SecondDone();
    }
    ReplayCheck("N29", all, "eleven station channels: the written sequence at the next pass, once, or none if it is the old one");
    ReplayCheck("N29", rounds, "and the refresh and the templates agree with it");
    ReplayCheck("N37", joins, "stopped before a join on 2.4 GHz, not before one on 5 GHz");
    /* The change is refused. */
    BOOLEAN up = SecondBoot(DEFAULTS_FULL, 44);
    OsPump(200);
    FwSetReply(FW_ON_SECOND | 12, 5);
    up = up && SecondJoin("N29", 44);
    ULONG at = FwCommandCount();
    up = up && Keyed();
    OsPump(150);
    FwSetReply(FW_ON_SECOND | 12, 0);
    ULONG tries = SecondCount(at);
    at = FwCommandCount();
    OsPump(6600);
    Rounds r = SecondRounds(Wanted(0), at);
    ReplayCheck("N29", up && tries == 1 && r.Count == 2 && !r.Other && SecondRecord(SECOND_RUNS, 6, 1, 1, (ULONG)STATUS_DEVICE_PROTOCOL_ERROR),
                "a refused change is not tried again, and the refresh keeps the old sequence");
    SecondDone();
    /* The access point refuses the join on channel 11. */
    up = SecondBoot(DEFAULTS_FULL, 11);
    OsPump(200);
    FW_CONNECT_SCRIPT refuse = Script(0);
    AddEvent(refuse, 5, 0x80000000, 1);
    FwSetConnectScript(&refuse);
    ConnectSpec spec = Wpa2();
    spec.Channel = 11;
    spec.Band = WDI_BAND_ID_2400;
    at = FwCommandCount();
    ConnectRun c = StartConnect(spec);
    FinishConnect(c);
    OsPump(300);
    const FW_COMMAND *stop = SecondNext(&at);
    ReplayCheck("N37", up && !Succeeded(c) && stop && stop->Id == 3 && SecondStarted(Wanted(0), &at) && !SecondNext(&at) && Quietly(),
                "a join that fails: then it runs as before");
    SecondDone();
    AwdlDone();
}
static void ScenarioSecondDefaults(void) {
    static const struct { ULONG Kind; const char *Text; } kinds[] = {
        {DEFAULTS_NONE, "start values left out: the driver's own"},
        {DEFAULTS_SHORT, "each one byte too short: the driver's own"},
        {DEFAULTS_LONG, "longer ones: their known part, and the network id they name"},
        {DEFAULTS_ODD, "a short mark goes back as it came, a capability element of another kind is left out"}};
    Scenario("the start values the firmware reports");
    AwdlBoot(2, 0x2000000);
    for (ULONG i = 0; i < RTL_NUMBER_OF(kinds); ++i) {
        BOOLEAN up = SecondBoot(kinds[i].Kind);
        OsPump(200);
        ULONG at = 0;
        BOOLEAN ok = SecondStarted(Wanted(0, kinds[i].Kind), &at);
        OsPump(3300);
        ReplayCheck("N30", up && ok && SecondRounds(Wanted(0, kinds[i].Kind), at).Count == 1 && Quietly(), kinds[i].Text);
        SecondDone();
    }
    AwdlDone();
}
static void ScenarioSecondPowerSave(void) {
    Scenario("power save and the second interface");
    AwdlBoot(2, 0x2000000);
    OsAddRegistryValue("WifiPowerSave", 1);
    BOOLEAN up = SecondBoot(DEFAULTS_FULL) && SecondJoin("N32") && Keyed();
    OsPump(4000);
    Modes m = PowerModes();
    ReplayCheck("N32", up && m.Count == 3 && m.Mode[0] == DOZE && m.Mode[1] == AWAKE && m.Mode[2] == AWAKE && AutoPowerSave() == 0,
                "the radio stays awake, and Windows is told so");
    SecondDone();
    AwdlDone();
}
/* Halts the firmware when it gets the start of the second interface. */
static VOID HaltAtStart(ULONGLONG) {
    if (FwSecond()->Starts) FwSetExec(3);
}
static VOID HaltAtStop(ULONGLONG) {
    if (FwSecond()->Stops) FwSetExec(3);
}
static void ScenarioSecondFault(void) {
    static const char *const text[] = {"the firmware halts while it runs: the setting is 1 afterwards",
                                       "the start itself halts it: the same"};
    Scenario("a halt of the firmware with the second interface");
    for (ULONG kind = 0; kind < 2; ++kind) {
        AwdlBoot(2, 0x2000000);
        if (kind) SecondAnswer(2, FW_NONE); /* it halts while it works on the start */
        BOOLEAN up = SecondBoot(DEFAULTS_FULL);
        if (kind) FwTickHook = HaltAtStart;
        OsPump(200);
        if (!kind) { up = up && FwSecond()->On && OsRegistryValue("WifiAwdl") == 2; FwSetExec(3); }
        OsPump(2500);
        ReplayCheck("N33", up && FwSecond()->Starts == 1 && FwFaulted() && FwRecoveryRequests() == 1 && OsRegistryValue("WifiAwdl") == 1,
                    text[kind]);
        SecondDone();
        up = SecondBoot(DEFAULTS_FULL) && SecondJoin("N33") && Keyed();
        OsPump(4000);
        ReplayCheck("N33", up && Opened(2, 18) && !SecondCount() && StationReceives(0x49) && Quietly(), "the restart comes up without it");
        SecondDone();
    }
    for (ULONG standby = 0; standby < 2; ++standby) {
        AwdlBoot(2, 0x2000000);
        BOOLEAN up = SecondBoot(DEFAULTS_FULL);
        OsPump(200);
        up = up && FwSecond()->On;
        FwTickHook = HaltAtStop;
        if (standby) FwStandby(TRUE); else OsSleepWarm();
        FwTickHook = NULL;
        up = up && OsRegistryValue("WifiAwdl") == 1; /* at once: it may never wake up */
        OsPump(3000);
        if (standby) FwStandby(FALSE); else OsWakeWarm();
        OsPump(3000);
        ReplayCheck("N35", up && FwSecond()->Stops == 1 && FwFaulted() && FwRecoveryRequests() == 1 && OsRegistryValue("WifiAwdl") == 1,
                    standby ? "a halt at the stop before the quiet: the restart is asked for afterwards"
                            : "a halt at the stop before the sleep: the resume asks for the restart");
        SecondDone();
    }
    AwdlBoot(2, 0x1000000);
    BOOLEAN up = SecondBoot(DEFAULTS_FULL);
    OsPump(200);
    FwSetExec(3);
    OsPump(2500);
    ReplayCheck("N33", up && FwFaulted() && OsRegistryValue("WifiAwdl") == 2, "a halt without it leaves the setting");
    SecondDone();
    AwdlDone();
}
static void SecondScenarios(void) {
    ScenarioSecondNotWanted();
    ScenarioSecondStart();
    ScenarioSecondAddress();
    ScenarioSecondRefused();
    ScenarioSecondSilent();
    ScenarioSecondSleep();
    ScenarioSecondScans();
    ScenarioSecondReports();
    ScenarioSecondFrames();
    ScenarioSecondChannels();
    ScenarioSecondDefaults();
    ScenarioSecondPowerSave();
    ScenarioSecondFault();
}
