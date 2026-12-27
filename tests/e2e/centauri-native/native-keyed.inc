/* SPDX-License-Identifier: MIT */
/* Scenarios for the firmware-run handshake (WifiFirmwareHandshake = 1) and the
 * password hand-over: FAILURE-MODES.md section K. Included by
 * native-replay.cpp, whose fixtures it uses. The control-interface bytes and
 * the join request are built here from their written layout, not with the
 * driver's structures. Every secret is an invented test pattern. */

static const char TuneValue[] = "WifiFirmwareHandshake";
static const char TuneRecordName[] = "AppleCentauriWifiTuneV1";
static const char CredentialName[] = "AppleCentauriWifiCredentialV1";
static const char Secret[] = "kZ7-wQ2!vR9_xT4#mB";
static const UCHAR SecretPmk[32] = {0xc7, 0x1d, 0x86, 0x4b, 0xf2, 0x39, 0xae, 0x60, 0x95, 0x0c, 0xd8,
                                    0x73, 0x2a, 0xbf, 0x54, 0xe9, 0x17, 0x82, 0x6d, 0xfb, 0x30, 0xa4,
                                    0x5e, 0xcb, 0x08, 0x91, 0x7c, 0xe3, 0x46, 0xda, 0x25, 0xb0};
static const UCHAR CopyBssid[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0xe5};
enum { K_ASKED = 1, K_TAKEN, K_ANSWERED, K_REFUSED, K_TIMEOUTS, K_LAST, K_HELPER, K_AKM, K_OPENS, K_WORDS };
enum { AKM_PSK = 4, AKM_PSK256 = 6, AKM_SAE = 8 };
#define QUESTION_BYTES 44u /* version, id, SSID length, 3 reserved, SSID[32] */
#define ANSWER_BYTES 112u  /* version, id, status, password length, have PMK, 2 reserved, password[64], PMK[32] */

static ULONG Get32(const UCHAR *P) { return P[0] | (P[1] << 8) | (P[2] << 16) | ((ULONG)P[3] << 24); }
static ULONG CredentialSlot(ULONG Slot) {
    const OS_RECORD *r = OsLastRecord(CredentialName);
    return r && r->Length == K_WORDS * 4 && Slot < K_WORDS ? Get32(r->Bytes + Slot * 4) : 0xdeadbeefu;
}

/* ------------------------------------------------------------ helper model */
/* The helper service, running "on another thread" while the connect task
 * waits: it keeps one WAIT pending, and answers a question after AnswerAfter
 * milliseconds. All buffers are static so that no rig stack frame holds a
 * secret. */
struct HelperModel {
    BOOLEAN Present, Password, Pmk, Asked, Wiped;
    ULONGLONG PresentAt, AskedAt;
    ULONG AnswerAfter, Error, Questions, Answers;
    NTSTATUS SetStatus;
    const OS_IO *Wait;
    UCHAR Question[QUESTION_BYTES], Answer[ANSWER_BYTES];
    VOID (*Before)(void);
    VOID (*After)(void);
};
static HelperModel Helper;
static VOID (*ExtraHook)(ULONGLONG Now);
static BOOLEAN AllZero(const UCHAR *P, ULONG N) {
    for (ULONG i = 0; i < N; ++i)
        if (P[i]) return FALSE;
    return TRUE;
}
static VOID FillAnswer(UCHAR *A, ULONG Id, BOOLEAN Password, BOOLEAN Pmk, ULONG Error) {
    memset(A, 0, ANSWER_BYTES);
    Put32(A, 1);
    Put32(A + 4, Id);
    Put32(A + 8, Error);
    if (Password) {
        A[12] = sizeof(Secret) - 1;
        memcpy(A + 16, Secret, sizeof(Secret) - 1);
    }
    if (Pmk) {
        A[13] = 1;
        memcpy(A + 80, SecretPmk, 32);
    }
}
static VOID HelperTick(ULONGLONG Now) {
    if (!Helper.Present || Now < Helper.PresentAt) return;
    OsEnterThread();
    if (!Helper.Wait) {
        Helper.Wait = OsIoctlStart(Ioctl(0xa15), NULL, 0, Helper.Question, sizeof(Helper.Question));
    } else if (!Helper.Asked && Helper.Wait->Completed && NT_SUCCESS(Helper.Wait->Status)) {
        Helper.Asked = TRUE;
        Helper.AskedAt = Now;
        ++Helper.Questions;
    }
    if (Helper.Asked && Helper.AnswerAfter != MAXULONG && Now >= Helper.AskedAt + Helper.AnswerAfter) {
        if (Helper.Before) Helper.Before();
        FillAnswer(Helper.Answer, Get32(Helper.Question + 4), Helper.Password, Helper.Pmk, Helper.Error);
        Helper.SetStatus = OsIoctl(Ioctl(0xa16), Helper.Answer, sizeof(Helper.Answer), NULL, 0, NULL);
        Helper.Wiped = AllZero(Helper.Answer, sizeof(Helper.Answer));
        ++Helper.Answers;
        if (Helper.After) Helper.After();
        Helper.Asked = FALSE;
        Helper.Wait = NULL;
    }
    OsLeaveThread();
}
static VOID KeyedHook(ULONGLONG Now) {
    HelperTick(Now);
    if (ExtraHook) ExtraHook(Now);
}

/* ------------------------------------------------------------ fixtures */
static FW_AP KeyedAp(const UCHAR Bssid[6], UCHAR Channel, const char *Ssid, UCHAR Akms, USHORT Caps,
                     BOOLEAN Tail = FALSE, BOOLEAN Vendor = FALSE) {
    FW_AP a = {};
    memcpy(a.Bssid, Bssid, 6);
    a.Channel = Channel;
    while (Ssid[a.SsidLength]) ++a.SsidLength;
    memcpy(a.Ssid, Ssid, a.SsidLength);
    a.Rsn = Akms != 0;
    a.Akms = Akms;
    a.RsnCapabilities = Caps;
    a.RsnTail = Tail;
    a.Vendor = Vendor;
    return a;
}
static BOOLEAN KeyedBoot(const FW_AP *Aps, ULONG Count, ULONG Mode = 1) {
    OsSetRegistryValue(TuneValue, Mode);
    BOOLEAN ok = BootWith(Aps, Count);
    OsSetRegistryValue(NULL, 0);
    memset(&Helper, 0, sizeof(Helper));
    Helper.Present = Helper.Password = Helper.Pmk = TRUE;
    ExtraHook = NULL;
    FwTickHook = KeyedHook;
    return ok;
}
static ConnectSpec KeyedSpec(const FW_AP &Ap) {
    ConnectSpec s = {Ap.Bssid, Ap.Channel, Ap.Channel > 14 ? WDI_BAND_ID_5000 : WDI_BAND_ID_2400,
                     (const char *)Ap.Ssid, Ap.SsidLength, WDI_AUTH_ALGO_RSNA_PSK, WDI_CIPHER_ALGO_CCMP, FALSE};
    return s;
}
static VOID GoodScript(ULONG CompleteAt = 400) {
    FW_CONNECT_SCRIPT s = Script(0);
    AddEvent(s, 5, 0x80000001, 0);
    AddEvent(s, CompleteAt, 0x80000000, 0);
    FwSetConnectScript(&s);
}
/* The whole connect runs well below the frames that scan the stack later. */
static ConnectRun *DeepRun;
static ULONG DeepMs;
static VOID FinishDeep(PVOID) { FinishConnect(*DeepRun, DeepMs); }
static ConnectRun KeyedConnect(const ConnectSpec &S, ULONG MaxMs = 30000) {
    ConnectRun c = StartConnect(S);
    ReplayStackWipe(0x30000);
    DeepRun = &c;
    DeepMs = MaxMs;
    ReplayCallDeep(FinishDeep, NULL);
    return c;
}
static BOOLEAN Failed(const ConnectRun &C) {
    return C.Complete >= 0 && C.CompleteStatus != NDIS_STATUS_SUCCESS && !AnySuccessAssoc(C.From);
}
static BOOLEAN NoJoin(const ConnectRun &C) { return CountCommandsSince(131072, C.CommandFrom) == 0; }
static BOOLEAN PortNeverOpened(const ConnectRun &C) {
    return CountCommandsSince(131094, C.CommandFrom) == 0 && RingOpens(25) == 0;
}
static BOOLEAN Healthy(void) { return !FwFaulted() && FwRecoveryRequests() == 0; }
/* The secret may be in exactly one place, the join commands the firmware model
 * logged; their bytes are compared one by one elsewhere. */
static BOOLEAN NoResidue(void) {
    Residue p = ScanEverything((const UCHAR *)Secret), k = ScanEverything(SecretPmk);
    return p.Total == p.Commands && k.Total == k.Commands;
}
static BOOLEAN DataBothWays(void) {
    UCHAR f[256], g[256];
    ULONG n = Ipv4(f, FALSE, 0x51), m = Ipv4(g, TRUE, 0x52), txFrom = FwTxCount(), rxFrom = OsRxCount();
    (void)OsTxSubmit(f, n);
    OsPump(10);
    FwQueueRx(1, g, m, 0, FALSE);
    OsPump(10);
    return RingCount(25, txFrom) == 1 && RxDelivered(g, m, rxFrom) >= 0;
}

/* ------------------------------------------------------------ K3 K4 K6 */
static UCHAR Expected[1024], PasswordTlv[66];
static ULONG ExpectedKeyed(const FW_AP &Ap, UCHAR Akm) {
    UCHAR *p = Expected, zero = 0, t[20], ssid[35] = {1, 4, Ap.SsidLength};
    static const ULONG durations[] = {260, 6000, 2000, 15000, 300};
    /* The element names 802.11 suites: 2 for PSK, which the firmware calls 4. */
    UCHAR rsn[20] = {1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac,
                     (UCHAR)(Akm == AKM_PSK ? 2 : Akm), (UCHAR)(Ap.RsnCapabilities & 0xc0), 0};
    static const UCHAR mld[12] = {1, 0, 1, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 3};
    memset(p, 0, sizeof(Expected));
    p[0] = 1;
    memcpy(p + 1, Ap.Bssid, 6);
    p[7] = Ap.Channel;
    p[8] = Ap.Channel > 14;
    p[0x46] = Akm == AKM_SAE ? 3 : 0;
    p[0x47] = Akm;
    p[0x48] = 4;
    if (Akm != AKM_SAE) {
        p[0x4a] = 32;
        memcpy(p + 0x4c, SecretPmk, 32);
    }
    ULONG n = Tlv(p, 130, 304, &zero, 1);
    for (ULONG i = 0; i < 20; ++i) t[i] = (UCHAR)(durations[i / 4] >> (8 * (i % 4)));
    n = Tlv(p, n, 0xf913, t, 20);
    memcpy(ssid + 3, Ap.Ssid, Ap.SsidLength);
    n = Tlv(p, n, 342, ssid, (USHORT)(3 + Ap.SsidLength));
    n = Tlv(p, n, 48, rsn, 20);
    if (Akm == AKM_SAE) {
        memset(PasswordTlv, 0, sizeof(PasswordTlv));
        PasswordTlv[0] = sizeof(Secret) - 1;
        memcpy(PasswordTlv + 2, Secret, sizeof(Secret) - 1);
        n = Tlv(p, n, 313, PasswordTlv, (USHORT)(2 + sizeof(Secret) - 1));
    }
    UCHAR pmf = Akm == AKM_SAE ? 0x06 : 0x00;
    n = Tlv(p, n, 316, &pmf, 1);
    return Tlv(p, n, 376, mld, sizeof(mld));
}
static BOOLEAN JoinIs(const ConnectRun &C, const FW_AP &Ap, UCHAR Akm) {
    LONG at = FwFindCommand(131072, C.CommandFrom);
    const FW_COMMAND *join = at >= 0 ? FwCommand((ULONG)at) : NULL;
    ULONG n = ExpectedKeyed(Ap, Akm);
    if (join && join->Size == n + 24 && !memcmp(join->Bytes + 24, Expected, n)) return TRUE;
    ReplayHex("keyed-join-expected", Expected, n);
    return FALSE;
}
/* What Windows gets as this station's association request: capability,
 * listen interval, SSID, and the element of the WPA2-Personal network shown. */
static BOOLEAN AssocShowsPsk(const Assoc &A, const FW_AP &Ap) {
    static const UCHAR rsn[20] = {48, 18, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 2};
    ULONG n = 6u + Ap.SsidLength;
    return A.RequestPresent && A.RequestLength == n + sizeof(rsn) && A.Request[0] == 0x11 && A.Request[4] == 0 &&
           A.Request[5] == Ap.SsidLength && !memcmp(A.Request + 6, Ap.Ssid, Ap.SsidLength) &&
           !memcmp(A.Request + n, rsn, sizeof(rsn));
}
struct KeyedCase {
    const char *Ids, *Name;
    UCHAR Akms;
    USHORT Caps;
    BOOLEAN Password, Pmk;
    UCHAR Akm; /* expected firmware key management; 0 = refused */
};
static void ScenarioKeyedRequests(void) {
    static const KeyedCase cases[] = {
        {"K3,K4,K7", "WPA3-only network: SAE request, byte for byte", FW_AP_SAE, 0xc0, TRUE, TRUE, AKM_SAE},
        {"K3,K4", "WPA2/WPA3 network: SAE is chosen, byte for byte", FW_AP_PSK | FW_AP_SAE, 0x80, TRUE, TRUE, AKM_SAE},
        {"K4", "WPA2/WPA3 network and a saved 64-digit key: PSK with that key", FW_AP_PSK | FW_AP_SAE, 0x80, FALSE, TRUE,
         AKM_PSK},
        {"K4", "SAE offered without management frame protection: PSK", FW_AP_PSK | FW_AP_SAE, 0, TRUE, TRUE, AKM_PSK},
        {"K3,K4", "WPA2 network: PSK request, byte for byte", FW_AP_PSK, 0, TRUE, TRUE, AKM_PSK},
        {"K3,K4", "WPA2 network that requires frame protection: PSK with that requirement", FW_AP_PSK, 0xc0, TRUE, TRUE,
         AKM_PSK},
        {"K3,K4,K7", "PSK-SHA256 network: PSK-SHA256 request, byte for byte", FW_AP_PSK256, 0xc0, TRUE, TRUE, AKM_PSK256},
        {"K4", "PSK and PSK-SHA256 offered: PSK-SHA256 is chosen", FW_AP_PSK | FW_AP_PSK256, 0x80, TRUE, TRUE, AKM_PSK256},
        {"K4", "WPA3-only network and a saved 64-digit key: refused before any command", FW_AP_SAE, 0xc0, FALSE, TRUE, 0},
        {"K4", "WPA3-only network without frame protection: refused before any command", FW_AP_SAE, 0, TRUE, FALSE, 0},
    };
    for (ULONG i = 0; i < RTL_NUMBER_OF(cases); ++i) {
        const KeyedCase &k = cases[i];
        Scenario(k.Name);
        FW_AP ap = KeyedAp(ApBssid, 36, ApSsid, k.Akms, k.Caps, TRUE, TRUE);
        if (!KeyedBoot(&ap, 1)) { Teardown(); continue; }
        Helper.Password = k.Password;
        Helper.Pmk = k.Pmk;
        GoodScript();
        ConnectRun c = KeyedConnect(KeyedSpec(ap));
        OsPump(5);
        if (!k.Akm) {
            ReplayCheck(k.Ids, Failed(c) && NoJoin(c) && Healthy(), k.Name);
        } else {
            ReplayCheck(k.Ids, JoinIs(c, ap, k.Akm), k.Name);
            Assoc a = ParseAssoc(c.Assoc);
            ReplayCheck("K6", Succeeded(c) && a.Authorized && (PortSlot(P_GATE) & 0xff) == 2,
                        "Windows is told PortAuthorized = 1 and the port is open");
            ReplayCheck("K6", AssocShowsPsk(a, ap), "the association request given to Windows carries the WPA2-Personal element");
            ReplayCheck("K4", CredentialSlot(K_AKM) == k.Akm && CredentialSlot(K_OPENS) == 1,
                        "the record names the key management used and one port opened");
        }
        ReplayCheck("K10", Helper.Questions == 1 && Helper.Question[8] == ap.SsidLength &&
                               !memcmp(Helper.Question + 12, ap.Ssid, ap.SsidLength) && Get32(Helper.Question) == 1,
                    "the helper is asked once, for this network's name");
        ReplayCheck("K12", NoResidue() && Helper.Wiped, "the secret is nowhere but in the join command; the caller's buffer is zero");
        Teardown();
    }
}

/* ------------------------------------------------------------ K1 K2 K7 */
static ULONG Elements(UCHAR *P, const FW_AP &Ap, BOOLEAN AsPsk) {
    static const UCHAR rates[10] = {1, 8, 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c};
    static const UCHAR psk[22] = {48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 2, 0, 0};
    static const UCHAR tail[6] = {0, 0, 0, 0x0f, 0xac, 6};
    static const UCHAR vendor[11] = {221, 9, 0x02, 0x00, 0x01, 0x77, 0x31, 0x42, 0x53, 0x64, 0x75};
    static const UCHAR suites[3][2] = {{FW_AP_PSK, 2}, {FW_AP_SAE, 8}, {FW_AP_PSK256, 6}};
    ULONG n = 0;
    P[n++] = 0;
    P[n++] = Ap.SsidLength;
    memcpy(P + n, Ap.Ssid, Ap.SsidLength);
    n += Ap.SsidLength;
    memcpy(P + n, rates, sizeof(rates));
    n += sizeof(rates);
    P[n++] = 3;
    P[n++] = 1;
    P[n++] = Ap.Channel;
    if (AsPsk) {
        memcpy(P + n, psk, sizeof(psk));
        n += sizeof(psk);
    } else {
        ULONG start = n;
        memcpy(P + n, psk, 14);
        n += 14;
        P[n++] = 0;
        P[n++] = 0;
        for (ULONG i = 0; i < 3; ++i)
            if (Ap.Akms & suites[i][0]) {
                ++P[start + 14];
                P[n++] = 0; P[n++] = 0x0f; P[n++] = 0xac; P[n++] = suites[i][1];
            }
        P[n++] = (UCHAR)Ap.RsnCapabilities;
        P[n++] = (UCHAR)(Ap.RsnCapabilities >> 8);
        if (Ap.RsnTail) {
            memcpy(P + n, tail, sizeof(tail));
            n += sizeof(tail);
        }
        P[start + 1] = (UCHAR)(n - start - 2);
    }
    if (Ap.Vendor) {
        memcpy(P + n, vendor, sizeof(vendor));
        n += sizeof(vendor);
    }
    return n;
}
static BOOLEAN WindowsSees(const FW_AP &Ap, BOOLEAN AsPsk) {
    UCHAR want[256];
    ULONG n = Elements(want, Ap, AsPsk);
    for (LONG i = OsFindIndication(WDI_INDICATION_BSS_ENTRY_LIST, 0); i >= 0;
         i = OsFindIndication(WDI_INDICATION_BSS_ENTRY_LIST, (ULONG)i + 1)) {
        const OS_INDICATION *b = OsIndication((ULONG)i);
        for (ULONG at = 16; at + n <= b->Length; ++at)
            if (!memcmp(b->Bytes + at, want, n)) return TRUE;
    }
    return FALSE;
}
static ULONG MixedAps(FW_AP Aps[4]) {
    static const UCHAR b[4][6] = {{2, 0, 0, 0, 0, 0x11}, {2, 0, 0, 0, 0, 0x22}, {2, 0, 0, 0, 0, 0x33}, {2, 0, 0, 0, 0, 0x44}};
    Aps[0] = KeyedAp(b[0], 36, "K-sae", FW_AP_SAE, 0xc0, TRUE, TRUE);
    Aps[1] = KeyedAp(b[1], 40, "K-mixed", FW_AP_PSK | FW_AP_SAE, 0x80, TRUE, TRUE);
    Aps[2] = KeyedAp(b[2], 44, "K-psk-mfp", FW_AP_PSK, 0xc0, FALSE, TRUE);
    Aps[3] = KeyedAp(b[3], 1, "K-psk256", FW_AP_PSK256, 0x00, FALSE, TRUE);
    return 4;
}
static void ScenarioDefaultMode(void) {
    Scenario("default mode: nothing of the firmware-run handshake exists");
    FW_AP aps[4];
    ULONG n = MixedAps(aps);
    static UCHAR buffer[ANSWER_BYTES];
    if (!KeyedBoot(aps, n, 0)) { Teardown(); return; }
    ReplayCheck("K1", FwCountCommand(0x33) == 1, "the firmware's EAPOL rule is turned off at radio start");
    ReplayCheck("K1", WindowsSees(aps[0], FALSE) && WindowsSees(aps[1], FALSE) && WindowsSees(aps[2], FALSE) &&
                          WindowsSees(aps[3], FALSE),
                "every beacon reaches Windows as the access point sent it");
    FillAnswer(buffer, 1, TRUE, TRUE, 0);
    NTSTATUS wait = OsIoctl(Ioctl(0xa15), NULL, 0, buffer, QUESTION_BYTES, NULL);
    NTSTATUS set = OsIoctl(Ioctl(0xa16), buffer, sizeof(buffer), NULL, 0, NULL);
    ReplayCheck("K1", wait == STATUS_INVALID_DEVICE_REQUEST && set == STATUS_INVALID_DEVICE_REQUEST,
                "the credential controls 0xa15 and 0xa16 are invalid device requests");
    Helper.Present = FALSE;
    ConnectRun sae = KeyedConnect(KeyedSpec(aps[0]));
    ReplayCheck("K1", Failed(sae) && NoJoin(sae), "a WPA3-only network is still refused with no command");
    FW_CONNECT_SCRIPT s = Script(0);
    AddEvent(s, 5, 0x80000001, 0);
    FwSetConnectScript(&s);
    ConnectRun c = KeyedConnect(KeyedSpec(aps[1]));
    ReplayCheck("K1", Succeeded(c) && !ParseAssoc(c.Assoc).Authorized,
                "a WPA2/WPA3 network is joined without a key and its port left to Windows' handshake");
    ReplayCheck("K1", !OsLastRecord(CredentialName) && NoResidue(), "no password is asked for and none is kept");
    const OS_RECORD *t = OsLastRecord(TuneRecordName);
    ReplayCheck("K1", t && t->Length == 64 && t->Bytes[0] == 'C' && t->Bytes[3] == '2' && Get32(t->Bytes + 14 * 4) == 0,
                "AppleCentauriWifiTuneV1 is 16 DWORDs starting CWU2 and shows the mode off");
    Teardown();
    if (KeyedBoot(aps, n, 2))
        ReplayCheck("K1", OsIoctl(Ioctl(0xa15), NULL, 0, buffer, QUESTION_BYTES, NULL) == STATUS_INVALID_DEVICE_REQUEST &&
                              FwCountCommand(0x33) == 1,
                    "a value outside 0 and 1 keeps the default");
    Teardown();
}
static void ScenarioModeWhole(void) {
    Scenario("firmware-run mode: applied as a whole");
    FW_AP aps[4];
    ULONG n = MixedAps(aps);
    if (!KeyedBoot(aps, n)) { Teardown(); return; }
    ReplayCheck("K2", FwCountCommand(0x33) == 0, "the firmware keeps its EAPOL rule");
    OS_CAPS caps;
    OsCaps(&caps);
    BOOLEAN enterprise = FALSE, psk = FALSE;
    for (ULONG i = 0; i < caps.Unicast + caps.Multicast && i < 16; ++i) {
        enterprise = enterprise || caps.Pairs[i][0] == DOT11_AUTH_ALGO_RSNA;
        psk = psk || caps.Pairs[i][0] == DOT11_AUTH_ALGO_RSNA_PSK;
    }
    const OS_RECORD *t = OsLastRecord(TuneRecordName);
    ReplayCheck("K2", caps.Station && psk && !enterprise, "WPA2-Enterprise is not advertised, WPA2-Personal is");
    ReplayCheck("K2", t && Get32(t->Bytes + 14 * 4) == 1 && Get32(t->Bytes + 11 * 4) == 0,
                "the tunables record shows the mode on and Enterprise off");
    ConnectSpec s = KeyedSpec(aps[1]);
    s.Auth = WDI_AUTH_ALGO_RSNA;
    ConnectRun e = KeyedConnect(s);
    ReplayCheck("K2", Failed(e) && NoJoin(e) && !Helper.Questions, "an 802.1X connect is refused with no command and no question");
    ReplayCheck("K7", WindowsSees(aps[0], TRUE) && !WindowsSees(aps[0], FALSE),
                "a WPA3-only network is shown as WPA2-Personal, the elements behind it intact");
    ReplayCheck("K7", WindowsSees(aps[1], FALSE) && !WindowsSees(aps[1], TRUE), "a WPA2/WPA3 network is shown as it is");
    ReplayCheck("K7", WindowsSees(aps[2], TRUE) && !WindowsSees(aps[2], FALSE),
                "a WPA2 network that requires frame protection is shown without the requirement");
    ReplayCheck("K7", WindowsSees(aps[3], TRUE) && !WindowsSees(aps[3], FALSE), "a PSK-SHA256 network is shown as WPA2-Personal");
    Teardown();
    FW_AP open = KeyedAp(OpenBssid, 6, OpenSsid, 0, 0);
    if (!KeyedBoot(&open, 1)) { Teardown(); return; }
    s = KeyedSpec(open);
    s.Auth = WDI_AUTH_ALGO_80211_OPEN;
    s.Cipher = WDI_CIPHER_ALGO_NONE;
    FW_CONNECT_SCRIPT good = Script(0);
    AddEvent(good, 5, 0x80000001, 0);
    FwSetConnectScript(&good);
    ConnectRun o = KeyedConnect(s);
    ReplayCheck("K2", Succeeded(o) && ParseAssoc(o.Assoc).Authorized && !Helper.Questions && DataBothWays(),
                "an open network is joined as before, without a question");
    Teardown();
}

/* ------------------------------------------------------------ K5 K9 K15 */
static ULONG SeenAuthorize, SeenTr25, SeenResults;
static BOOLEAN SeenAt300;
static VOID MidHandshake(ULONGLONG Now) {
    LONG j = FwFindCommand(131072, 0);
    if (SeenAt300 || j < 0 || Now < FwCommand((ULONG)j)->Time + 300) return;
    SeenAt300 = TRUE;
    SeenAuthorize = FwCountCommand(131094);
    SeenTr25 = RingOpens(25);
    SeenResults = OsCountIndication(WDI_INDICATION_ASSOCIATION_RESULT);
}
static void ScenarioKeyedPort(void) {
    Scenario("firmware-run handshake: the port waits for connect-complete");
    FW_AP ap = KeyedAp(ApBssid, 36, ApSsid, FW_AP_SAE, 0xc0);
    if (!KeyedBoot(&ap, 1)) { Teardown(); return; }
    SeenAt300 = FALSE;
    ExtraHook = MidHandshake;
    GoodScript(600);
    ConnectRun c = KeyedConnect(KeyedSpec(ap));
    ExtraHook = NULL;
    ReplayCheck("K5", SeenAt300 && !SeenAuthorize && !SeenTr25 && !SeenResults,
                "300 ms after the association event: no authorize, no TR25, no result to Windows");
    ReplayCheck("K5", Succeeded(c) && CountCommandsSince(131094, c.CommandFrom) == 1 && RingOpens(25) == 1,
                "connect-complete opens the port once");
    ReplayCheck("K5", CountCommandsSince(KeyCommand, 0) == 0 && DataBothWays(), "data flows both ways with no key from Windows");
    KeySpec pw = Pairwise();
    KeyOutcome o = SendKeys(&pw, 1, Port);
    ReplayCheck("K15", o.Failed && o.Zeroed && CountCommandsSince(KeyCommand, 0) == 0,
                "a pairwise key from Windows is refused and never reaches the firmware");
    KeySpec g = Group(1);
    o = SendKeys(&g, 1, Port);
    ReplayCheck("K15", o.Failed && CountCommandsSince(KeyCommand, 0) == 0 && DataBothWays() && Healthy(),
                "a group key is refused too and the link goes on");
    ULONG size = 0;
    Send(WDI_TASK_DISCONNECT, DisconnectM1(&size, ++Tid), &size);
    OsPump(200);
    ReplayCheck("K5", (PortSlot(P_GATE) & 0xff) == 0, "a disconnect closes the port");
    Teardown();

    Scenario("firmware-run handshake: association without connect-complete");
    if (!KeyedBoot(&ap, 1)) { Teardown(); return; }
    FW_CONNECT_SCRIPT half = Script(0);
    AddEvent(half, 5, 0x80000001, 0);
    FwSetConnectScript(&half);
    c = KeyedConnect(KeyedSpec(ap), 40000);
    ReplayCheck("K5", Failed(c) && PortNeverOpened(c), "the association event alone is no success and opens nothing");
    ReplayCheck("K5", CountCommandsSince(131073, c.CommandFrom) >= 1 && Healthy(), "the join is withdrawn at the deadline without a fault");
    ReplayCheck("K12", NoResidue(), "the timed-out join leaves no secret behind");
    Teardown();
}
static void ScenarioWrongPassword(void) {
    static const ULONG events[] = {0x80000000, 0x80000003};
    static const char *names[] = {"wrong password: connect-complete with an error", "wrong password: the access point disconnects"};
    for (ULONG i = 0; i < 2; ++i) {
        Scenario(names[i]);
        FW_AP ap = KeyedAp(ApBssid, 36, ApSsid, i ? FW_AP_PSK : FW_AP_SAE, i ? 0 : 0xc0);
        if (!KeyedBoot(&ap, 1)) { Teardown(); continue; }
        FW_CONNECT_SCRIPT bad = Script(0);
        AddEvent(bad, 5, 0x80000001, 0);
        AddEvent(bad, 900, events[i], 15);
        FwSetConnectScript(&bad);
        ConnectRun c = KeyedConnect(KeyedSpec(ap));
        ReplayCheck("K9", Failed(c) && PortNeverOpened(c) && Healthy(), "clean failure: no port, no fault, no recovery");
        ReplayCheck("K12", NoResidue(), "the failed join leaves no secret behind");
        OsPump(50);
        GoodScript();
        c = KeyedConnect(KeyedSpec(ap));
        ReplayCheck("K9", Succeeded(c) && Helper.Questions == 2, "the next connect asks again and works");
        Teardown();
    }
}

/* ------------------------------------------------------------ K8 */
static ULONG JoinsTo(const UCHAR Bssid[6]) {
    ULONG n = 0;
    for (ULONG i = 0; i < FwCommandCount(); ++i)
        n += FwCommand(i)->Id == 131072 && !memcmp(FwCommand(i)->Bytes + 25, Bssid, 6);
    return n;
}
static void ScenarioWeakerCopy(void) {
    static const struct { const char *Name; UCHAR Akms; USHORT Caps; } copies[] = {
        {"a WPA2 copy of a WPA3-only network", FW_AP_PSK, 0},
        {"a WPA2/WPA3 copy without frame protection", FW_AP_PSK | FW_AP_SAE, 0},
        {"a PSK-SHA256 copy of a WPA3-only network", FW_AP_PSK256, 0x80},
    };
    for (ULONG i = 0; i < RTL_NUMBER_OF(copies); ++i) {
        Scenario(copies[i].Name);
        FW_AP aps[2] = {KeyedAp(ApBssid, 36, ApSsid, FW_AP_SAE, 0xc0), KeyedAp(CopyBssid, 6, ApSsid, copies[i].Akms, copies[i].Caps)};
        if (!KeyedBoot(aps, 2)) { Teardown(); continue; }
        /* Windows prefers the copy; the real one fails first, then works. */
        FW_CONNECT_SCRIPT refused = Script(0x187);
        FwSetConnectScript(&refused);
        ConnectRun c = KeyedConnect(KeyedSpec(aps[1]));
        ReplayCheck("K8", Failed(c) && JoinsTo(CopyBssid) == 0, "the copy is not joined although the real one failed");
        OsPump(50);
        GoodScript();
        c = KeyedConnect(KeyedSpec(aps[1]));
        ReplayCheck("K8", Succeeded(c) && JoinsTo(CopyBssid) == 0 && !memcmp(ParseAssoc(c.Assoc).Bssid, ApBssid, 6),
                    "asked for the copy, the driver joins the WPA3 one");
        Teardown();
    }
}

static BOOLEAN Rescan(const FW_AP *Aps, ULONG Count) {
    ULONG size = 0, from = OsIndicationCount(), scans = FwCountCommand(65551);
    FwSetAps(Aps, Count);
    Send(WDI_TASK_SCAN, ScanM1(&size, ++Tid), &size);
    return OsPumpUntilIndication(WDI_INDICATION_SCAN_COMPLETE, from, 4000) && FwCountCommand(65551) > scans;
}
/* A scan that hears 44 access points no other call uses. */
static BOOLEAN RescanCrowd(UCHAR Round, UCHAR Akms, USHORT Caps) {
    static FW_AP crowd[44];
    for (UCHAR k = 0; k < RTL_NUMBER_OF(crowd); ++k) {
        UCHAR bssid[6] = {2, 0, 0, 7, Round, k};
        char name[] = "K-crowd-00";
        name[8] = (char)('0' + Round);
        name[9] = (char)('0' + k);
        crowd[k] = KeyedAp(bssid, 11, name, Akms, Caps);
    }
    return Rescan(crowd, RTL_NUMBER_OF(crowd));
}
static void KeyedLeave(void) {
    ULONG size = 0;
    Send(WDI_TASK_DISCONNECT, DisconnectM1(&size, ++Tid), &size);
    OsPump(3000); /* a scan soon after traffic is answered from the cache */
}
static void ScenarioWeakerCopyLater(void) {
    FW_AP real = KeyedAp(ApBssid, 36, ApSsid, FW_AP_SAE, 0xc0);
    FW_AP copy = KeyedAp(CopyBssid, 6, ApSsid, FW_AP_PSK, 0), twin = KeyedAp(ApBssid, 36, ApSsid, FW_AP_PSK, 0);
    for (ULONG i = 0; i < 2; ++i) {
        const FW_AP &fake = i ? twin : copy;
        Scenario(i ? "a WPA2 copy with the address of the WPA3-only network"
                   : "a WPA2 copy after 132 other access points");
        /* The real one second: the cache of beacons keeps its first entry longest. */
        FW_AP first[2] = {KeyedAp(OpenBssid, 1, "K-first", FW_AP_PSK, 0), real};
        if (!KeyedBoot(first, 2)) { Teardown(); continue; }
        BOOLEAN ok = TRUE;
        for (UCHAR round = 0; !i && round < 3; ++round) ok = ok && RescanCrowd(round, FW_AP_PSK, 0);
        ok = ok && Rescan(&fake, 1);
        ReplayCheck("infra", ok, "the later scans run in the firmware");
        GoodScript();
        ConnectRun c = KeyedConnect(KeyedSpec(fake));
        ReplayCheck("K8", Failed(c) && NoJoin(c) && NoResidue(), "the copy is not joined and the password is wiped");
        FW_AP both[2] = {real, copy};
        ok = Rescan(both, 2);
        GoodScript();
        c = KeyedConnect(KeyedSpec(copy));
        ReplayCheck("K8", ok && Succeeded(c) && JoinsTo(CopyBssid) == 0 && !memcmp(ParseAssoc(c.Assoc).Bssid, ApBssid, 6),
                    "once the real one is back it is joined");
        Teardown();
    }
}

static void ScenarioWeakerCopyFlood(void) {
    FW_AP real = KeyedAp(ApBssid, 36, ApSsid, FW_AP_SAE, 0xc0), copy = KeyedAp(CopyBssid, 6, ApSsid, FW_AP_PSK, 0);
    FW_AP both[2] = {real, copy}, first = KeyedAp(OpenBssid, 1, "K-first", FW_AP_PSK, 0);
    Scenario("88 invented WPA3-only names before the real network is heard");
    if (!KeyedBoot(&first, 1)) { Teardown(); return; }
    BOOLEAN ok = RescanCrowd(0, FW_AP_SAE, 0xc0) && RescanCrowd(1, FW_AP_SAE, 0xc0) && Rescan(both, 2);
    ReplayCheck("infra", ok, "the later scans run in the firmware");
    FW_CONNECT_SCRIPT refused = Script(0x187);
    FwSetConnectScript(&refused);
    ConnectRun c = KeyedConnect(KeyedSpec(copy));
    ReplayCheck("K8", Failed(c) && JoinsTo(ApBssid) && !JoinsTo(CopyBssid), "the copy is not joined while the real one is in range");
    OsPump(50);
    GoodScript();
    c = KeyedConnect(KeyedSpec(copy));
    ReplayCheck("K8", Succeeded(c) && !JoinsTo(CopyBssid), "asked for the copy, the driver joins the WPA3 one");
    KeyedLeave();
    ok = TRUE;
    for (UCHAR round = 2; round < 5; ++round) ok = ok && RescanCrowd(round, FW_AP_SAE, 0xc0);
    ok = ok && Rescan(&copy, 1);
    ReplayCheck("infra", ok, "the later scans run in the firmware");
    GoodScript();
    c = KeyedConnect(KeyedSpec(copy));
    ReplayCheck("K8", Failed(c) && NoJoin(c) && NoResidue(), "a network joined once stays protected after another 132 invented names");
    Teardown();

    Scenario("a WPA2 access point of a joined WPA2/WPA3 network");
    real = KeyedAp(ApBssid, 36, ApSsid, FW_AP_PSK | FW_AP_SAE, 0x80);
    both[0] = first; /* the cache of beacons keeps its first entry longest */
    both[1] = real;
    if (!KeyedBoot(both, 2)) { Teardown(); return; }
    GoodScript();
    c = KeyedConnect(KeyedSpec(real));
    KeyedLeave();
    ok = Succeeded(c);
    /* While the cache has the first access point, the driver prefers that one. */
    for (UCHAR round = 0; round < 3; ++round) ok = ok && RescanCrowd(round, FW_AP_PSK, 0);
    ok = ok && Rescan(&copy, 1);
    GoodScript();
    c = KeyedConnect(KeyedSpec(copy));
    ReplayCheck("K8", ok && Succeeded(c) && JoinsTo(CopyBssid) == 1, "it is joined: the network itself offers WPA2");
    Teardown();
}

/* ------------------------------------------------------------ K10 K11 */
static BOOLEAN StatusAsked, StatusAnswered;
static ULONGLONG StatusAt;
static VOID StatusWhileWaiting(ULONGLONG Now) {
    if (StatusAsked || Now < StatusAt) return;
    static UCHAR out[64];
    StatusAsked = TRUE;
    OsEnterThread();
    StatusAnswered = NT_SUCCESS(OsIoctl((0x22u << 16) | (1u << 14) | (0xa10u << 2), NULL, 0, out, sizeof(out), NULL));
    OsLeaveThread();
}
static ULONG Took(const ConnectRun &C, ULONGLONG Start) {
    return C.Complete >= 0 ? (ULONG)(OsIndication((ULONG)C.Complete)->Time - Start) : MAXULONG;
}
static void ScenarioHelperAbsent(void) {
    FW_AP ap = KeyedAp(ApBssid, 36, ApSsid, FW_AP_SAE, 0xc0);
    Scenario("no helper, a late one, a silent one, one without the password");
    if (!KeyedBoot(&ap, 1)) { Teardown(); return; }
    Helper.Present = FALSE;
    StatusAsked = StatusAnswered = FALSE;
    ULONGLONG start = FwNow();
    StatusAt = start + 1000;
    ExtraHook = StatusWhileWaiting;
    ULONG shim = OsShimErrors();
    ConnectRun c = KeyedConnect(KeyedSpec(ap));
    ExtraHook = NULL;
    ReplayCheck("K10", Failed(c) && NoJoin(c) && Took(c, start) <= 4100 && Healthy(),
                "no helper: the connect fails within 4.1 s and no join is sent");
    ReplayCheck("K10", StatusAsked && StatusAnswered && OsShimErrors() == shim,
                "another control is answered meanwhile: the device lock is free");
    ReplayCheck("K10", CredentialSlot(K_ASKED) == 1 && CredentialSlot(K_TAKEN) == 0 && CredentialSlot(K_TIMEOUTS) == 1,
                "the record shows a question nobody took");
    GoodScript();
    Helper.Present = TRUE;
    Helper.PresentAt = FwNow() + 2000;
    c = KeyedConnect(KeyedSpec(ap));
    ReplayCheck("K10", Succeeded(c), "a helper that starts 2 s into the connect is still in time");
    ULONG size = 0;
    Send(WDI_TASK_DISCONNECT, DisconnectM1(&size, ++Tid), &size);
    OsPump(200);
    Helper.AnswerAfter = MAXULONG;
    start = FwNow();
    c = KeyedConnect(KeyedSpec(ap));
    ReplayCheck("K10", Failed(c) && NoJoin(c) && Took(c, start) <= 5200 && Healthy(),
                "a helper that never answers: the connect fails within 5.2 s and no join is sent");
    static UCHAR late[ANSWER_BYTES];
    FillAnswer(late, Get32(Helper.Question + 4), TRUE, TRUE, 0);
    ReplayCheck("K11", OsIoctl(Ioctl(0xa16), late, sizeof(late), NULL, 0, NULL) == STATUS_INVALID_DEVICE_STATE &&
                           AllZero(late, sizeof(late)) && NoResidue(),
                "its answer after the deadline is refused and wiped");
    Helper.Asked = FALSE;
    Helper.Wait = NULL;
    Helper.AnswerAfter = 0;
    Helper.Error = 1168; /* ERROR_NOT_FOUND */
    Helper.Password = Helper.Pmk = FALSE;
    start = FwNow();
    c = KeyedConnect(KeyedSpec(ap));
    ReplayCheck("K10", Failed(c) && NoJoin(c) && Took(c, start) <= 200 && CredentialSlot(K_HELPER) == 1168,
                "a helper without the password: the connect fails at once and the record has its error");
    Teardown();
}
static ULONG BadCount, BadOk;
static UCHAR Bad[ANSWER_BYTES + 8];
static VOID TryBad(ULONG Size, NTSTATUS Want) {
    ++BadCount;
    NTSTATUS got = OsIoctl(Ioctl(0xa16), Bad, Size, NULL, 0, NULL);
    if (got == Want && AllZero(Bad, Size)) ++BadOk;
    memset(Bad, 0, sizeof(Bad));
}
static VOID BadAnswers(void) {
    ULONG id = Get32(Helper.Question + 4);
    static const ULONG sizes[] = {4, ANSWER_BYTES - 1, ANSWER_BYTES + 1};
    for (ULONG i = 0; i < RTL_NUMBER_OF(sizes); ++i) {
        FillAnswer(Bad, id, TRUE, TRUE, 0);
        TryBad(sizes[i], STATUS_INVALID_PARAMETER);
    }
    FillAnswer(Bad, id, TRUE, TRUE, 0); Bad[0] = 2; TryBad(ANSWER_BYTES, STATUS_INVALID_PARAMETER);
    FillAnswer(Bad, id, TRUE, TRUE, 0); Bad[12] = 64; TryBad(ANSWER_BYTES, STATUS_INVALID_PARAMETER);
    FillAnswer(Bad, id, TRUE, TRUE, 0); Bad[12] = 255; TryBad(ANSWER_BYTES, STATUS_INVALID_PARAMETER);
    FillAnswer(Bad, id, TRUE, TRUE, 0); Bad[13] = 2; TryBad(ANSWER_BYTES, STATUS_INVALID_PARAMETER);
    FillAnswer(Bad, id, FALSE, FALSE, 0); TryBad(ANSWER_BYTES, STATUS_INVALID_PARAMETER);
    FillAnswer(Bad, id - 1, TRUE, TRUE, 0); TryBad(ANSWER_BYTES, STATUS_INVALID_DEVICE_STATE);
    FillAnswer(Bad, id + 1, TRUE, TRUE, 0); TryBad(ANSWER_BYTES, STATUS_INVALID_DEVICE_STATE);
}
static VOID SecondAnswer(void) {
    FillAnswer(Bad, Get32(Helper.Question + 4), TRUE, FALSE, 0);
    TryBad(ANSWER_BYTES, STATUS_INVALID_DEVICE_STATE);
}
static void ScenarioBadAnswers(void) {
    Scenario("answers that do not belong to the open question");
    FW_AP ap = KeyedAp(ApBssid, 36, ApSsid, FW_AP_SAE, 0xc0);
    if (!KeyedBoot(&ap, 1)) { Teardown(); return; }
    BadCount = BadOk = 0;
    for (ULONG id = 0; id < 2; ++id) {
        FillAnswer(Bad, id, TRUE, TRUE, 0);
        TryBad(ANSWER_BYTES, STATUS_INVALID_DEVICE_STATE);
    }
    ReplayCheck("K11", BadOk == BadCount, "an answer without a question is refused and wiped");
    static UCHAR question[QUESTION_BYTES];
    ReplayCheck("K11", OsIoctl(Ioctl(0xa15), NULL, 0, question, sizeof(question) - 1, NULL) == STATUS_BUFFER_TOO_SMALL,
                "a waiting request with too small a buffer is refused");
    BadCount = BadOk = 0;
    Helper.Before = BadAnswers;
    Helper.After = SecondAnswer;
    Helper.AnswerAfter = 50;
    GoodScript();
    ConnectRun c = KeyedConnect(KeyedSpec(ap));
    ReplayCheck("K11", BadCount == 11 && BadOk == BadCount, "every wrong answer and the second one are refused and wiped");
    ReplayCheck("K11", NT_SUCCESS(Helper.SetStatus) && Succeeded(c) && JoinIs(c, ap, AKM_SAE),
                "the question stays open and the right answer is the one used");
    ReplayCheck("K11", CredentialSlot(K_ASKED) == 1 && CredentialSlot(K_ANSWERED) == 1 && CredentialSlot(K_REFUSED) == 13,
                "the record counts one answer and thirteen refused");
    ReplayCheck("K12", NoResidue(), "refused answers leave no secret behind");
    Teardown();
}

/* ------------------------------------------------------------ K12 K13 K14 K16 */
static USHORT KeyedAbortId; /* 0: the device stops */
static ULONGLONG KeyedAbortAt;
static BOOLEAN KeyedAbortSent;
static ULONG KeyedAbortTransaction;
static VOID KeyedAbort(ULONGLONG Now) {
    if (KeyedAbortSent || Now < KeyedAbortAt) return;
    KeyedAbortSent = TRUE;
    if (!KeyedAbortId) { FwSetStopping(1); return; }
    ULONG size = 0;
    UCHAR *m1 = KeyedAbortId == WDI_ABORT_TASK ? AbortM1(&size, ++Tid, KeyedAbortTransaction)
              : KeyedAbortId == WDI_TASK_DISCONNECT ? DisconnectM1(&size, ++Tid)
              : KeyedAbortId == WDI_TASK_SET_RADIO_STATE ? RadioM1(&size, ++Tid, FALSE) : ResetM1(&size, ++Tid);
    OsEnterThread();
    Send(KeyedAbortId, m1, &size);
    OsLeaveThread();
}
static void ScenarioKeyedAborts(void) {
    static const struct { USHORT Id; const char *Name; } aborts[] = {
        {WDI_ABORT_TASK, "Windows aborts the connect while the helper is asked"},
        {WDI_TASK_DISCONNECT, "Windows disconnects while the helper is asked"},
        {WDI_TASK_DOT11_RESET, "Windows resets while the helper is asked"},
        {WDI_TASK_SET_RADIO_STATE, "Windows turns the radio off while the helper is asked"},
    };
    FW_AP ap = KeyedAp(ApBssid, 36, ApSsid, FW_AP_SAE, 0xc0);
    for (ULONG i = 0; i < RTL_NUMBER_OF(aborts); ++i) {
        Scenario(aborts[i].Name);
        if (!KeyedBoot(&ap, 1)) { Teardown(); continue; }
        /* Even with a helper that has the question and will answer later. */
        Helper.AnswerAfter = i & 1 ? 3000 : MAXULONG;
        KeyedAbortId = aborts[i].Id;
        KeyedAbortAt = FwNow() + 100;
        KeyedAbortSent = FALSE;
        KeyedAbortTransaction = Tid + 1;
        ExtraHook = KeyedAbort;
        ULONGLONG start = FwNow();
        ConnectRun c = KeyedConnect(KeyedSpec(ap), 3000);
        ExtraHook = NULL;
        Helper.Present = FALSE;
        ReplayCheck("K13", KeyedAbortSent && c.Complete >= 0 && c.CompleteStatus == NDIS_STATUS_REQUEST_ABORTED &&
                               Took(c, start) <= 200,
                    "the connect ends cancelled within 100 ms");
        ReplayCheck("K13", NoJoin(c) && PortNeverOpened(c) && Healthy(), "no join command, no port, no fault");
        OsPump(50);
        if (aborts[i].Id == WDI_TASK_SET_RADIO_STATE) {
            ULONG size = 0;
            Send(WDI_TASK_SET_RADIO_STATE, RadioM1(&size, ++Tid, TRUE), &size);
            OsPump(50);
        }
        memset(&Helper, 0, sizeof(Helper));
        Helper.Present = Helper.Password = Helper.Pmk = TRUE;
        GoodScript();
        c = KeyedConnect(KeyedSpec(ap));
        ReplayCheck("K13", Succeeded(c), "the next connect works");
        Teardown();
    }
    Scenario("the device stops while the helper is asked");
    if (!KeyedBoot(&ap, 1)) { Teardown(); return; }
    Helper.AnswerAfter = MAXULONG;
    KeyedAbortId = 0;
    KeyedAbortAt = FwNow() + 100;
    KeyedAbortSent = FALSE;
    ExtraHook = KeyedAbort;
    ULONGLONG start = FwNow();
    ConnectRun c = StartConnect(KeyedSpec(ap));
    OsPump(2);
    ExtraHook = NULL;
    ReplayCheck("K13", KeyedAbortSent && FwNow() - start <= 200 && NoJoin(c) && !AnySuccessAssoc(c.From),
                "the wait ends within 100 ms and nothing is joined");
    Teardown();

    Scenario("Windows aborts a join the firmware is running");
    if (!KeyedBoot(&ap, 1)) { Teardown(); return; }
    FW_CONNECT_SCRIPT half = Script(0);
    AddEvent(half, 5, 0x80000001, 0);
    FwSetConnectScript(&half);
    AbortId = WDI_ABORT_TASK;
    AbortAt = 200;
    AbortSent = FALSE;
    AbortRequest = NULL;
    AbortTransaction = Tid + 1;
    ExtraHook = AbortHook;
    c = KeyedConnect(KeyedSpec(ap), 5000);
    ExtraHook = NULL;
    ReplayCheck("K13", AbortSent && c.CompleteStatus == NDIS_STATUS_REQUEST_ABORTED && PortNeverOpened(c) &&
                           CountCommandsSince(131073, c.CommandFrom) == 1 && Healthy(),
                "the join is withdrawn with 131073 and no port opens");
    ReplayCheck("K12", NoResidue(), "the aborted join leaves no secret behind");
    Teardown();
}
static void ScenarioWaiters(void) {
    Scenario("the helper's waiting request and the end of the device");
    FW_AP ap = KeyedAp(ApBssid, 36, ApSsid, FW_AP_SAE, 0xc0);
    static UCHAR q[3][QUESTION_BYTES];
    if (!KeyedBoot(&ap, 1)) { Teardown(); return; }
    Helper.Present = FALSE;
    ReplayCheck("K14", !OsManualQueuePowerManaged(), "the waiting request sits in a queue that is not power managed");
    const OS_IO *first = OsIoctlStart(Ioctl(0xa15), NULL, 0, q[0], QUESTION_BYTES);
    const OS_IO *second = OsIoctlStart(Ioctl(0xa15), NULL, 0, q[1], QUESTION_BYTES);
    ReplayCheck("K14", !first->Completed && !second->Completed, "it stays pending while nothing is asked");
    FwSetStopping(1);
    ReplayCheck("K14", OsIoctl(Ioctl(0xa15), NULL, 0, q[2], QUESTION_BYTES, NULL) == STATUS_DEVICE_NOT_READY,
                "a new one is refused while the device stops");
    FwSetStopping(0);
    Teardown();
    ReplayCheck("K14", first->Completed && second->Completed && first->Status == STATUS_NO_SUCH_DEVICE &&
                           second->Status == STATUS_NO_SUCH_DEVICE && !OsPendingIo(),
                "release completes every waiting request with an error");
}
static BOOLEAN FaultDone;
static VOID FaultOnJoin(ULONGLONG) {
    if (FaultDone || FwCountCommand(131072) == 0) return;
    FaultDone = TRUE;
    FwSetExec(3);
}
static void ScenarioKeyedFault(void) {
    static const UCHAR akms[] = {FW_AP_SAE, FW_AP_PSK};
    for (ULONG i = 0; i < 2; ++i) {
        Scenario(i ? "the firmware dies with the network key in the command" : "the firmware dies with the password in the command");
        FW_AP ap = KeyedAp(ApBssid, 36, ApSsid, akms[i], i ? 0 : 0xc0);
        if (!KeyedBoot(&ap, 1)) { Teardown(); continue; }
        FW_CONNECT_SCRIPT silent = Script(FW_NONE);
        FwSetConnectScript(&silent);
        FaultDone = FALSE;
        ExtraHook = FaultOnJoin;
        ConnectRun c = KeyedConnect(KeyedSpec(ap), 3000);
        OsPump(1500);
        ExtraHook = NULL;
        ReplayCheck("K16", FaultDone && FwFaulted() && FwRecoveryRequests() == 1 && !FwRecoveryCapture(),
                    "one recovery is requested, and it may not capture firmware memory");
        ReplayCheck("K16", !AnySuccessAssoc(c.From), "the connect does not succeed");
        FwSetExec(2);
        Teardown();
        ReplayCheck("K12", NoResidue(), "after release the command memory holds no secret");
    }
}

static void KeyedScenarios(void) {
    ScenarioDefaultMode();
    ScenarioModeWhole();
    ScenarioKeyedRequests();
    ScenarioKeyedPort();
    ScenarioWrongPassword();
    ScenarioWeakerCopy();
    ScenarioWeakerCopyLater();
    ScenarioWeakerCopyFlood();
    ScenarioHelperAbsent();
    ScenarioBadAnswers();
    ScenarioKeyedAborts();
    ScenarioWaiters();
    ScenarioKeyedFault();
}
