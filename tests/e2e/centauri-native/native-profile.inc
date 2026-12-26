/* SPDX-License-Identifier: MIT */
/* The helper service's reader of saved Windows Wi-Fi profiles: FAILURE-MODES.md
 * K17. Included by native-replay.cpp. Runs the production CentauriWifiProfile.c;
 * every name and key below is invented. */
#include "CentauriWifiIoctl.h"
#include "CentauriWifiProfile.h"

/* The layout Windows writes: declaration, tabs, line ends, a namespace. */
#define XML_HEAD L"<?xml version=\"1.0\"?>\r\n<WLANProfile xmlns=\"http://www.microsoft.com/networking/WLAN/profile/v1\">\r\n" \
                 L"\t<name>any label</name>\r\n"
#define XML_SSIDS(X) L"\t<SSIDConfig>\r\n" X L"\t\t<nonBroadcast>false</nonBroadcast>\r\n\t</SSIDConfig>\r\n"
#define XML_SSID(X) L"\t\t<SSID>\r\n" X L"\t\t</SSID>\r\n"
#define XML_HEX(X) L"\t\t\t<hex>" X L"</hex>\r\n"
#define XML_NAME(X) L"\t\t\t<name>" X L"</name>\r\n"
#define XML_AUTH(A, E, X) L"\t\t\t<authEncryption>\r\n\t\t\t\t<authentication>" A L"</authentication>\r\n" \
                          L"\t\t\t\t<encryption>" E L"</encryption>\r\n\t\t\t\t<useOneX>" X L"</useOneX>\r\n" \
                          L"\t\t\t</authEncryption>\r\n"
#define XML_KEY(P, K) L"\t\t\t<sharedKey>\r\n\t\t\t\t<keyType>passPhrase</keyType>\r\n\t\t\t\t<protected>" P \
                      L"</protected>\r\n\t\t\t\t<keyMaterial>" K L"</keyMaterial>\r\n\t\t\t</sharedKey>\r\n"
#define XML_TAIL(X) L"\t<connectionType>ESS</connectionType>\r\n\t<connectionMode>auto</connectionMode>\r\n\t<MSM>\r\n" \
                    L"\t\t<security>\r\n" X L"\t\t</security>\r\n\t</MSM>\r\n" \
                    L"\t<MacRandomization xmlns=\"http://www.microsoft.com/networking/WLAN/profile/v3\">\r\n" \
                    L"\t\t<enableRandomization>false</enableRandomization>\r\n\t</MacRandomization>\r\n</WLANProfile>"
#define XML_WPA2 XML_AUTH(L"WPA2PSK", L"AES", L"false")
#define XML_THIS XML_SSIDS(XML_SSID(XML_HEX(L"4B656C70") XML_NAME(L"Kelp")))
#define XML_PLAIN L"tidal Pool 58"
#define XML_KELP XML_HEAD XML_THIS XML_TAIL(XML_WPA2 XML_KEY(L"false", XML_PLAIN)) L"\r\n"

static struct {
    UCHAR Before[16];
    CEN_PROFILE_KEY Key;
    UCHAR After[16];
} ProfileOut;
static BOOLEAN ProfileOverrun;
static CEN_PROFILE_RESULT ReadFor(const WCHAR *Xml, ULONG Length, const char *Ssid, ULONG SsidLength) {
    memset(&ProfileOut, 0xa5, sizeof(ProfileOut));
    CEN_PROFILE_RESULT result = CenProfileRead(Xml, Length, (const UCHAR *)Ssid, (UCHAR)SsidLength, &ProfileOut.Key);
    for (ULONG i = 0; i < 16; ++i)
        if (ProfileOut.Before[i] != 0xa5 || ProfileOut.After[i] != 0xa5) ProfileOverrun = TRUE;
    return result;
}
#define READ(Xml, Name) ReadFor(Xml, ARRAYSIZE(Xml) - 1, Name, sizeof(Name) - 1)
static BOOLEAN KeyIs(const char *Text, ULONG Length) {
    if (ProfileOut.Key.Length != Length) return FALSE;
    for (ULONG i = 0; i < Length; ++i)
        if (ProfileOut.Key.Text[i] != (UCHAR)Text[i]) return FALSE;
    return AllZero(ProfileOut.Key.Text + Length, CEN_PROFILE_KEY_MAX - Length);
}
#define KEY_IS(Text) KeyIs(Text, sizeof(Text) - 1)
static BOOLEAN NoKey(void) { return AllZero((const UCHAR *)&ProfileOut.Key, sizeof(ProfileOut.Key)); }
/* The profile gives this result and leaves nothing of the key behind. */
#define REFUSED(Xml, Name, Result) (READ(Xml, Name) == (Result) && NoKey())

static void ScenarioProfileNetwork(void) {
    static const WCHAR kelp[] = XML_KELP;
    static const WCHAR nameLies[] = XML_HEAD XML_SSIDS(XML_SSID(XML_HEX(L"4b656c70") XML_NAME(L"Moss")))
        XML_TAIL(XML_WPA2 XML_KEY(L"false", XML_PLAIN));
    static const WCHAR hexIsOther[] = XML_HEAD XML_SSIDS(XML_SSID(XML_NAME(L"Kelp") XML_HEX(L"4d6f7373")))
        XML_TAIL(XML_WPA2 XML_KEY(L"false", XML_PLAIN));
    static const WCHAR several[] = XML_HEAD XML_SSIDS(XML_SSID(XML_HEX(L"4d6f7373") XML_NAME(L"Moss"))
        XML_SSID(XML_HEX(L"4b656c70")) XML_SSID(XML_NAME(L"Fern"))) XML_TAIL(XML_WPA2 XML_KEY(L"false", XML_PLAIN));
    static const WCHAR escaped[] = XML_HEAD XML_SSIDS(XML_SSID(XML_NAME(L"&lt;R&amp;D&gt; &#51;&#x47;")))
        XML_TAIL(XML_WPA2 XML_KEY(L"false", XML_PLAIN));
    static const WCHAR accent[] = XML_HEAD XML_SSIDS(XML_SSID(XML_HEX(L"436166C3A9") XML_NAME(L"Caf\x00e9")))
        XML_TAIL(XML_WPA2 XML_KEY(L"false", XML_PLAIN));
    static const WCHAR oddHex[] = XML_HEAD XML_SSIDS(XML_SSID(XML_HEX(L"4b656c7") XML_NAME(L"Kelp")))
        XML_TAIL(XML_WPA2 XML_KEY(L"false", XML_PLAIN));
    static const WCHAR label[] = L"<WLANProfile><name>Kelp</name>" XML_SSIDS(XML_SSID(XML_HEX(L"4d6f7373")))
        XML_TAIL(XML_WPA2 XML_KEY(L"false", XML_PLAIN));
    Scenario("which network a saved profile is for");
    ReplayCheck("K17", READ(kelp, "Kelp") == CenProfileKey && KEY_IS("tidal Pool 58") && !ProfileOut.Key.Protected,
                "the profile of this network gives its password");
    ReplayCheck("K17", REFUSED(kelp, "Moss", CenProfileOther) && REFUSED(kelp, "Kel", CenProfileOther) &&
                           REFUSED(kelp, "Kelp2", CenProfileOther) && REFUSED(kelp, "kelp", CenProfileOther),
                "another name, a shorter, a longer and a differently written one give nothing");
    ReplayCheck("K17", READ(nameLies, "Kelp") == CenProfileKey && REFUSED(nameLies, "Moss", CenProfileOther) &&
                           READ(hexIsOther, "Moss") == CenProfileKey && REFUSED(hexIsOther, "Kelp", CenProfileOther),
                "the hexadecimal name decides, in either order");
    ReplayCheck("K17", READ(several, "Moss") == CenProfileKey && READ(several, "Kelp") == CenProfileKey &&
                           READ(several, "Fern") == CenProfileKey && REFUSED(several, "Dune", CenProfileOther),
                "each of several names in one profile is found");
    ReplayCheck("K17", READ(escaped, "<R&D> 3G") == CenProfileKey && REFUSED(escaped, "&lt;R&amp;D&gt; 3G", CenProfileOther),
                "an escaped name is compared as the characters it stands for");
    ReplayCheck("K17", READ(accent, "Caf\xc3\xa9") == CenProfileKey && REFUSED(accent, "Caf\xe9", CenProfileOther),
                "a name outside ASCII is compared by its bytes");
    ReplayCheck("K17", REFUSED(oddHex, "Kelp", CenProfileDamaged), "half a byte in the hexadecimal name is damage");
    ReplayCheck("K17", REFUSED(label, "Kelp", CenProfileOther), "the profile's own label is not the network's name");
}
static void ScenarioProfileKey(void) {
    static const WCHAR marks[] = XML_HEAD XML_THIS
        XML_TAIL(XML_WPA2 XML_KEY(L"false", L" &lt;&amp;&gt;&quot;&apos;&#65;&#x7e;<![CDATA[<&]]> "));
    static const WCHAR sae[] = XML_HEAD XML_THIS XML_TAIL(
        L"<authEncryption><authentication>WPA3SAE</authentication><encryption>AES</encryption><useOneX>false</useOneX>"
        L"<transitionMode xmlns=\"http://www.microsoft.com/networking/WLAN/profile/v4\">true</transitionMode></authEncryption>"
        XML_KEY(L"false", XML_PLAIN));
    static const WCHAR hidden[] = XML_HEAD XML_THIS XML_TAIL(XML_WPA2 XML_KEY(L"true", L"01000000D08c9ddf"));
    static const WCHAR wide[] = XML_HEAD XML_THIS XML_TAIL(XML_WPA2 XML_KEY(L"false", L"tidal P\x00f6\x00f6l 58"));
    static const WCHAR broken[] = XML_HEAD XML_THIS XML_TAIL(XML_WPA2 XML_KEY(L"false", L"tidal\r\nPool 58"));
    static const WCHAR noKey[] = XML_HEAD XML_THIS XML_TAIL(XML_WPA2);
    static const WCHAR emptyKey[] = XML_HEAD XML_THIS XML_TAIL(XML_WPA2 XML_KEY(L"false", L""));
    static const WCHAR open[] = XML_HEAD XML_THIS XML_TAIL(XML_AUTH(L"open", L"none", L"false"));
    static const WCHAR wep[] = XML_HEAD XML_THIS XML_TAIL(XML_AUTH(L"open", L"WEP", L"false") XML_KEY(L"false", L"0123456789"));
    static const WCHAR company[] = XML_HEAD XML_THIS XML_TAIL(XML_AUTH(L"WPA2", L"AES", L"true") XML_KEY(L"false", XML_PLAIN)
        L"<OneX xmlns=\"http://www.microsoft.com/networking/OneX/v1\"><EAPConfig><e:Eap xmlns:e='x'><e:T>25</e:T></e:Eap></EAPConfig></OneX>");
    static const WCHAR oneX[] = XML_HEAD XML_THIS XML_TAIL(XML_AUTH(L"WPA2PSK", L"AES", L"true") XML_KEY(L"false", XML_PLAIN));
    Scenario("which key a saved profile holds");
    ReplayCheck("K17", READ(marks, "Kelp") == CenProfileKey && KEY_IS(" <&>\"'A~<& "),
                "escaped characters, a CDATA part and spaces at both ends of a password survive");
    ReplayCheck("K17", READ(sae, "Kelp") == CenProfileKey && KEY_IS("tidal Pool 58"), "a WPA3 profile gives its password");
    BOOLEAN shown = READ(hidden, "Kelp") == CenProfileKey && ProfileOut.Key.Protected && KEY_IS("01000000D08c9ddf");
    ReplayCheck("K17", shown && CenProfileUnhex(&ProfileOut.Key) && KeyIs("\x01\0\0\0\xd0\x8c\x9d\xdf", 8),
                "an encrypted key is marked as one and turned into its bytes");
    ProfileOut.Key.Length = 7;
    BOOLEAN odd = CenProfileUnhex(&ProfileOut.Key);
    ProfileOut.Key.Length = 8;
    memcpy(ProfileOut.Key.Text, "0123456g", 8);
    ReplayCheck("K17", !odd && !CenProfileUnhex(&ProfileOut.Key), "encrypted text that is not hexadecimal is refused");
    ReplayCheck("K17", REFUSED(wide, "Kelp", CenProfileUnusable) && REFUSED(broken, "Kelp", CenProfileUnusable),
                "a password with characters no Wi-Fi password has is not passed on in parts");
    ReplayCheck("K17", REFUSED(noKey, "Kelp", CenProfileUnusable) && REFUSED(emptyKey, "Kelp", CenProfileUnusable),
                "a profile without a key gives none");
    ReplayCheck("K17", REFUSED(open, "Kelp", CenProfileUnusable) && REFUSED(wep, "Kelp", CenProfileUnusable) &&
                           REFUSED(company, "Kelp", CenProfileUnusable) && REFUSED(oneX, "Kelp", CenProfileUnusable),
                "open, WEP and Enterprise profiles give no key");

    static CEN_WIFI_CREDENTIAL a;
    static const char digits[] = "00112233445566778899aabbccddeeffFFEEDDCCBBAA99887766554433221100";
#define SECRET_FROM(Text, Length) (memset(&a, 0, sizeof(a)), CenProfileSecret((const UCHAR *)(Text), Length, &a))
    BOOLEAN pmk = SECRET_FROM(digits, 64);
    ReplayCheck("K17", pmk && a.HavePmk == 1 && !a.PasswordLength && AllZero(a.Password, sizeof(a.Password)) &&
                           a.Pmk[1] == 0x11 && a.Pmk[16] == 0xff && a.Pmk[31] == 0, "64 hexadecimal digits are the key, not a password");
    BOOLEAN longest = SECRET_FROM(digits, 63) && a.PasswordLength == 63 && !a.HavePmk && !memcmp(a.Password, digits, 63);
    BOOLEAN shortest = SECRET_FROM("8 chars.", 8) && a.PasswordLength == 8;
    BOOLEAN ended = SECRET_FROM("8 chars.", 9) && a.PasswordLength == 8;
    ReplayCheck("K17", longest && shortest && ended, "8 to 63 characters are a password, with or without a terminator");
    static const char noKeyDigits[] = "0011223344556677889gaabbccddeeffFFEEDDCCBBAA998877665544332211000";
    BOOLEAN refused = !SECRET_FROM("7 chars", 7) && AllZero((UCHAR *)&a, sizeof(a)) && !SECRET_FROM("", 0) &&
                      !SECRET_FROM(noKeyDigits, 64) && !SECRET_FROM(noKeyDigits, 65) && !SECRET_FROM("tab\there!", 9) &&
                      !SECRET_FROM("eight\0ab", 8) && AllZero((UCHAR *)&a, sizeof(a));
    ReplayCheck("K17", refused, "anything else is refused and leaves the answer empty");
#undef SECRET_FROM
}
static void ScenarioProfileDamage(void) {
    static const WCHAR kelp[] = XML_KELP;
    static WCHAR copy[ARRAYSIZE(kelp)];
    static const WCHAR crossed[] = L"<WLANProfile>" XML_THIS L"<MSM><security></MSM></security></WLANProfile>";
    static const WCHAR twoKeys[] = XML_HEAD XML_THIS XML_TAIL(XML_WPA2 XML_KEY(L"false", XML_PLAIN) XML_KEY(L"false", L"another key"));
    static const WCHAR twoRoots[] = XML_KELP L"<WLANProfile></WLANProfile>";
    static const WCHAR textAfter[] = XML_KELP L"x";
    static const WCHAR otherRoot[] = L"<Profile>" XML_THIS L"</Profile>";
    static const WCHAR docType[] = L"<!DOCTYPE WLANProfile [<!ENTITY k \"tidal Pool 58\">]>" XML_KELP;
    static const WCHAR entity[] = XML_HEAD XML_THIS XML_TAIL(XML_WPA2 XML_KEY(L"false", L"tidal &k; 58"));
    static const WCHAR zero[] = XML_HEAD XML_THIS XML_TAIL(XML_WPA2 XML_KEY(L"false", L"tidal &#0; Pool"));
    static const WCHAR tagInKey[] = XML_HEAD XML_THIS XML_TAIL(XML_WPA2 XML_KEY(L"false", L"tidal <b>Pool</b> 58"));
    static const WCHAR maybe[] = XML_HEAD XML_THIS XML_TAIL(XML_WPA2 XML_KEY(L"maybe", XML_PLAIN));
    static const WCHAR comment[] = XML_HEAD XML_THIS XML_TAIL(XML_WPA2 L"<!--" XML_KEY(L"false", L"an old one") L"-->"
        XML_KEY(L"false", XML_PLAIN));
    static const WCHAR elsewhere[] = XML_HEAD XML_THIS L"<sharedKey><keyMaterial>not this one</keyMaterial></sharedKey>"
        XML_TAIL(XML_WPA2 XML_KEY(L"false", XML_PLAIN));
    static const WCHAR odd[] = L"<>&\"'/=! \0";
    static WCHAR deep[40 * 3 + 40 * 4 + 64], big[4096];
    Scenario("a damaged saved profile");
    ULONG whole = ARRAYSIZE(kelp) - 1, last = whole - 2, wrong = 0;
    for (ULONG n = 0; n < last; ++n)
        if (ReadFor(kelp, n, "Kelp", 4) != CenProfileDamaged || !NoKey()) ++wrong;
    ReplayCheck("K17", !wrong, "a profile cut off at any character gives nothing");
    ULONG kept = 0;
    for (ULONG at = 0; at < whole; ++at) {
        for (ULONG c = 0; c < ARRAYSIZE(odd) - 1; ++c) {
            memcpy(copy, kelp, sizeof(kelp));
            copy[at] = odd[c];
            CEN_PROFILE_RESULT r = ReadFor(copy, whole, "Kelp", 4);
            if (r == CenProfileKey) ++kept;
            else if (!NoKey()) ++wrong;
        }
    }
    ReplayCheck("K17", !wrong && kept, "one changed character never leaves a key behind a refusal");
    ReplayCheck("K17", REFUSED(crossed, "Kelp", CenProfileDamaged) && REFUSED(twoRoots, "Kelp", CenProfileDamaged) &&
                           REFUSED(textAfter, "Kelp", CenProfileDamaged) && REFUSED(otherRoot, "Kelp", CenProfileDamaged) &&
                           REFUSED(docType, "Kelp", CenProfileDamaged) && REFUSED(entity, "Kelp", CenProfileDamaged) &&
                           REFUSED(zero, "Kelp", CenProfileDamaged) && REFUSED(tagInKey, "Kelp", CenProfileDamaged) &&
                           REFUSED(maybe, "Kelp", CenProfileDamaged), "crossed tags, extra parts and unknown references are damage");
    ReplayCheck("K17", REFUSED(twoKeys, "Kelp", CenProfileDamaged), "of two keys none is chosen");
    ReplayCheck("K17", READ(comment, "Kelp") == CenProfileKey && KEY_IS("tidal Pool 58") &&
                           READ(elsewhere, "Kelp") == CenProfileKey && KEY_IS("tidal Pool 58"),
                "a key in a comment or in another place of the profile is not taken");
    ULONG n = 0;
    for (ULONG i = 0; i < 40; ++i) { deep[n++] = '<'; deep[n++] = 'a'; deep[n++] = '>'; }
    BOOLEAN tooDeep = ReadFor(deep, n, "Kelp", 4) == CenProfileDamaged;
    n = 0;
    for (const WCHAR *p = XML_HEAD XML_THIS L"<MSM><security>" XML_WPA2 L"<sharedKey><keyMaterial>"; *p; ++p) big[n++] = *p;
    for (ULONG i = 0; i < CEN_PROFILE_KEY_MAX + 1u; ++i) big[n++] = '5';
    for (const WCHAR *p = L"</keyMaterial></sharedKey></security></MSM></WLANProfile>"; *p; ++p) big[n++] = *p;
    BOOLEAN tooLong = ReadFor(big, n, "Kelp", 4) == CenProfileUnusable && NoKey();
    ReplayCheck("K17", tooDeep && tooLong && !ProfileOverrun, "deep nesting and an endless key stay inside their buffers");
    ReplayCheck("K17", ReadFor(kelp, whole, "", 0) == CenProfileDamaged && NoKey(), "a question without a name gives nothing");
}

static void ProfileScenarios(void) {
    ScenarioProfileNetwork();
    ScenarioProfileKey();
    ScenarioProfileDamage();
}
