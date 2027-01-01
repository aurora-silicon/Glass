/* SPDX-License-Identifier: MIT */
#ifdef _KERNEL_MODE
#include <ntddk.h>
#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#endif
#include "CentauriWifiIoctl.h"
#include "CentauriWifiProfile.h"

/* A strict reader for the part of XML that Windows writes: one root element,
 * matching tags, quoted attributes, comments, CDATA and character references.
 * Anything else, a document type included, makes the profile "damaged": no
 * password is better than one from a file that was read wrongly. */
#define PROFILE_DEPTH 32u
#define PROFILE_WORD 65u /* the longest value that means anything is a 64-digit SSID */
enum { LeafNone, LeafHex, LeafName, LeafAuth, LeafOneX, LeafProtected, LeafKey, LeafCount };
static const char *const LeafPath[LeafCount] = {
    "", "WLANProfile/SSIDConfig/SSID/hex", "WLANProfile/SSIDConfig/SSID/name",
    "WLANProfile/MSM/security/authEncryption/authentication", "WLANProfile/MSM/security/authEncryption/useOneX",
    "WLANProfile/MSM/security/sharedKey/protected", "WLANProfile/MSM/security/sharedKey/keyMaterial"};
static const char SsidPath[] = "WLANProfile/SSIDConfig/SSID";

typedef struct _PROFILE_NAME {
    const WCHAR *Text;
    ULONG Length;
} PROFILE_NAME;
typedef struct _PROFILE_READER {
    const WCHAR *At, *End;
    PROFILE_NAME Open[PROFILE_DEPTH];
    ULONG Depth, Leaf, Seen; /* Seen: bit per leaf of the one security section */
    /* The value being read, unless it is the key. Length counts on past the end. */
    WCHAR Word[PROFILE_WORD];
    ULONG WordLength;
    const UCHAR *Ssid;
    UCHAR SsidLength, HexState; /* of this SSID element: 0 no hex, 1 other, 2 this one */
    BOOLEAN NameMatches, Matches, Personal, OneX, KeyBad, RootDone;
    CEN_PROFILE_KEY *Key;
} PROFILE_READER;

static BOOLEAN IsSpace(WCHAR C) { return C == ' ' || C == '\t' || C == '\r' || C == '\n'; }
static LONG HexDigit(ULONG C) {
    if (C >= '0' && C <= '9') return (LONG)(C - '0');
    if (C >= 'a' && C <= 'f') return (LONG)(C - 'a' + 10);
    if (C >= 'A' && C <= 'F') return (LONG)(C - 'A' + 10);
    return -1;
}
static VOID Wipe(PVOID Buffer, SIZE_T Length) {
    volatile UCHAR *p = Buffer;
    while (Length--) *p++ = 0;
}
/* True, and moves past it, when the document goes on with Text. */
static BOOLEAN Skip(PROFILE_READER *R, const char *Text) {
    const WCHAR *p = R->At;
    for (; *Text; ++Text, ++p)
        if (p >= R->End || *p != (WCHAR)*Text) return FALSE;
    R->At = p;
    return TRUE;
}
static BOOLEAN SkipPast(PROFILE_READER *R, const char *Text) {
    for (; R->At < R->End; ++R->At)
        if (Skip(R, Text)) return TRUE;
    return FALSE;
}
/* Are the open elements exactly this path? */
static BOOLEAN PathIs(const PROFILE_READER *R, const char *Path) {
    ULONG level, i;
    for (level = 0; level < R->Depth; ++level) {
        const PROFILE_NAME *name = &R->Open[level];
        if (level && *Path++ != '/') return FALSE;
        for (i = 0; i < name->Length; ++i, ++Path)
            if (!*Path || name->Text[i] != (WCHAR)*Path) return FALSE;
    }
    return R->Depth && !*Path;
}
static BOOLEAN WordIs(const PROFILE_READER *R, const char *Text) {
    ULONG i;
    for (i = 0; i < R->WordLength; ++i)
        if (!Text[i] || R->Word[i] != (WCHAR)Text[i]) return FALSE;
    return !Text[i];
}
/* One character of the value being read. */
static VOID Append(PROFILE_READER *R, ULONG C) {
    if (R->Leaf == LeafKey) {
        if (C < 0x20 || C > 0x7e || R->Key->Length == CEN_PROFILE_KEY_MAX) R->KeyBad = TRUE;
        else R->Key->Text[R->Key->Length++] = (UCHAR)C;
    } else if (R->Leaf != LeafNone) {
        if (R->WordLength < PROFILE_WORD) R->Word[R->WordLength] = C > 0xffff ? 0xfffd : (WCHAR)C;
        if (R->WordLength <= PROFILE_WORD) ++R->WordLength;
    }
}
static BOOLEAN Reference(PROFILE_READER *R) {
    static const struct { const char *Text; ULONG C; } named[] = {
        {"lt;", '<'}, {"gt;", '>'}, {"amp;", '&'}, {"quot;", '"'}, {"apos;", '\''}};
    ULONG i, value = 0, digits = 0, radix = 10;
    for (i = 0; i < ARRAYSIZE(named); ++i)
        if (Skip(R, named[i].Text)) { Append(R, named[i].C); return TRUE; }
    if (!Skip(R, "#")) return FALSE;
    if (Skip(R, "x")) radix = 16;
    for (; R->At < R->End && *R->At != ';'; ++R->At, ++digits) {
        LONG digit = HexDigit(*R->At);
        if (digit < 0 || (ULONG)digit >= radix || digits == 8) return FALSE;
        value = value * radix + (ULONG)digit;
    }
    if (!digits || !Skip(R, ";") || !value || value > 0x10ffff) return FALSE;
    Append(R, value);
    return TRUE;
}
static BOOLEAN OpenTag(PROFILE_READER *R) {
    PROFILE_NAME name = {R->At, 0};
    BOOLEAN empty = FALSE;
    ULONG i;
    while (R->At < R->End && !IsSpace(*R->At) && *R->At != '/' && *R->At != '>') {
        if (*R->At == '<' || *R->At == '&' || *R->At == '"' || *R->At == '\'' || *R->At == '=') return FALSE;
        ++R->At;
    }
    name.Length = (ULONG)(R->At - name.Text);
    /* A value that matters holds text only; there is one root element. */
    if (!name.Length || R->Leaf != LeafNone || R->Depth == PROFILE_DEPTH || (!R->Depth && R->RootDone)) return FALSE;
    for (;;) {
        WCHAR quote;
        while (R->At < R->End && IsSpace(*R->At)) ++R->At;
        if (Skip(R, "/>")) { empty = TRUE; break; }
        if (Skip(R, ">")) break;
        while (R->At < R->End && *R->At != '=' && *R->At != '<' && *R->At != '>') ++R->At;
        if (!Skip(R, "=")) return FALSE;
        while (R->At < R->End && IsSpace(*R->At)) ++R->At;
        if (R->At == R->End || (*R->At != '"' && *R->At != '\'')) return FALSE;
        quote = *R->At++;
        while (R->At < R->End && *R->At != quote && *R->At != '<') ++R->At;
        if (R->At == R->End || *R->At++ != quote) return FALSE;
    }
    R->Open[R->Depth++] = name;
    if (R->Depth == 1 && !PathIs(R, "WLANProfile")) return FALSE;
    if (PathIs(R, SsidPath)) {
        R->HexState = 0;
        R->NameMatches = FALSE;
    }
    for (i = LeafNone + 1u; i < LeafCount; ++i)
        if (PathIs(R, LeafPath[i])) R->Leaf = i;
    R->WordLength = 0;
    if (R->Leaf >= LeafAuth) { /* a second key or key type: which one counts? */
        if (R->Seen & (1u << R->Leaf)) return FALSE;
        R->Seen |= 1u << R->Leaf;
    }
    if (empty) { /* as if the end tag followed */
        R->Leaf = LeafNone;
        --R->Depth;
        if (!R->Depth) R->RootDone = TRUE;
    }
    return TRUE;
}
static BOOLEAN CloseLeaf(PROFILE_READER *R) {
    ULONG i;
    if (R->Leaf != LeafName && R->Leaf != LeafKey && R->WordLength <= PROFILE_WORD) { /* line breaks around a value */
        ULONG first = 0;
        while (R->WordLength && IsSpace(R->Word[R->WordLength - 1u])) --R->WordLength;
        while (first < R->WordLength && IsSpace(R->Word[first])) ++first;
        for (i = first; i < R->WordLength; ++i) R->Word[i - first] = R->Word[i];
        R->WordLength -= first;
    }
    switch (R->Leaf) {
    case LeafHex:
        if (R->WordLength > 64 || !R->WordLength || (R->WordLength & 1u)) return FALSE;
        R->HexState = R->WordLength == 2u * R->SsidLength ? 2 : 1;
        for (i = 0; i < R->WordLength; i += 2) {
            LONG high = HexDigit(R->Word[i]), low = HexDigit(R->Word[i + 1u]);
            if (high < 0 || low < 0) return FALSE;
            if (R->HexState == 2 && R->Ssid[i / 2u] != (UCHAR)(high << 4 | low)) R->HexState = 1;
        }
        break;
    case LeafName: /* counts only without a hex form, and then is plain ASCII */
        R->NameMatches = R->WordLength == R->SsidLength;
        for (i = 0; R->NameMatches && i < R->SsidLength; ++i)
            if (R->Word[i] > 0x7e || R->Word[i] != R->Ssid[i]) R->NameMatches = FALSE;
        break;
    case LeafAuth:
        R->Personal = WordIs(R, "WPA2PSK") || WordIs(R, "WPA3SAE");
        break;
    case LeafOneX:
        R->OneX = !WordIs(R, "false") && !WordIs(R, "0");
        break;
    case LeafProtected:
        R->Key->Protected = WordIs(R, "true") || WordIs(R, "1");
        if (!R->Key->Protected && !WordIs(R, "false") && !WordIs(R, "0")) return FALSE;
        break;
    default:
        break;
    }
    R->Leaf = LeafNone;
    return TRUE;
}
static BOOLEAN CloseTag(PROFILE_READER *R) {
    const PROFILE_NAME *name;
    ULONG i;
    if (!R->Depth) return FALSE;
    name = &R->Open[R->Depth - 1u];
    for (i = 0; i < name->Length; ++i, ++R->At)
        if (R->At >= R->End || *R->At != name->Text[i]) return FALSE;
    while (R->At < R->End && IsSpace(*R->At)) ++R->At;
    if (!Skip(R, ">") || (R->Leaf != LeafNone && !CloseLeaf(R))) return FALSE;
    if (PathIs(R, SsidPath) && (R->HexState == 2 || (!R->HexState && R->NameMatches))) R->Matches = TRUE;
    if (!--R->Depth) R->RootDone = TRUE;
    return TRUE;
}
static BOOLEAN ReadDocument(PROFILE_READER *R) {
    if (R->At < R->End && *R->At == 0xfeff) ++R->At;
    while (R->At < R->End) {
        if (Skip(R, "<?")) {
            if (R->Leaf != LeafNone || !SkipPast(R, "?>")) return FALSE;
        } else if (Skip(R, "<!--")) {
            if (!SkipPast(R, "-->")) return FALSE;
        } else if (Skip(R, "<![CDATA[")) {
            if (!R->Depth) return FALSE;
            while (!Skip(R, "]]>")) {
                if (R->At == R->End || !*R->At) return FALSE;
                Append(R, *R->At++);
            }
        } else if (Skip(R, "</")) {
            if (!CloseTag(R)) return FALSE;
        } else if (Skip(R, "<!")) { /* a document type */
            return FALSE;
        } else if (Skip(R, "<")) {
            if (!OpenTag(R)) return FALSE;
        } else if (Skip(R, "&")) {
            if (!R->Depth || !Reference(R)) return FALSE;
        } else {
            WCHAR c = *R->At++;
            if (!c || (!R->Depth && !IsSpace(c))) return FALSE;
            Append(R, c);
        }
    }
    return R->RootDone && !R->Depth;
}

CEN_PROFILE_RESULT CenProfileRead(const WCHAR *Xml, ULONG Length, const UCHAR *Ssid, UCHAR SsidLength,
                                  CEN_PROFILE_KEY *Key) {
    PROFILE_READER r;
    CEN_PROFILE_RESULT result;
    Wipe(Key, sizeof(*Key));
    Wipe(&r, sizeof(r));
    r.At = Xml;
    r.End = Xml + Length;
    r.Ssid = Ssid;
    r.SsidLength = SsidLength;
    r.Key = Key;
    if (!SsidLength || SsidLength > 32 || !ReadDocument(&r)) result = CenProfileDamaged;
    else if (!r.Matches) result = CenProfileOther;
    else if (!r.Personal || r.OneX || r.KeyBad || !Key->Length) result = CenProfileUnusable;
    else result = CenProfileKey;
    if (result != CenProfileKey) Wipe(Key, sizeof(*Key));
    return result;
}
BOOLEAN CenProfileUnhex(CEN_PROFILE_KEY *Key) {
    ULONG i;
    if (!Key->Length || Key->Length > CEN_PROFILE_KEY_MAX || (Key->Length & 1u)) return FALSE;
    for (i = 0; i < Key->Length; i += 2) {
        LONG high = HexDigit(Key->Text[i]), low = HexDigit(Key->Text[i + 1u]);
        if (high < 0 || low < 0) return FALSE;
        Key->Text[i / 2u] = (UCHAR)(high << 4 | low);
    }
    Key->Length /= 2u;
    Wipe(Key->Text + Key->Length, Key->Length);
    return TRUE;
}
BOOLEAN CenProfileSecret(const UCHAR *Plain, ULONG Length, CEN_WIFI_CREDENTIAL *Answer) {
    ULONG i;
    if (Length && !Plain[Length - 1u]) --Length; /* a decrypted key can end with its terminator */
    if (Length == 2u * sizeof(Answer->Pmk)) {
        for (i = 0; i < Length; ++i)
            if (HexDigit(Plain[i]) < 0) return FALSE;
        for (i = 0; i < Length; i += 2)
            Answer->Pmk[i / 2u] = (UCHAR)(HexDigit(Plain[i]) << 4 | HexDigit(Plain[i + 1u]));
        Answer->HavePmk = 1;
        return TRUE;
    }
    if (Length < 8 || Length > CEN_WIFI_PASSWORD_MAX) return FALSE;
    for (i = 0; i < Length; ++i)
        if (Plain[i] < 0x20 || Plain[i] > 0x7e) return FALSE;
    for (i = 0; i < Length; ++i) Answer->Password[i] = Plain[i];
    Answer->PasswordLength = (UCHAR)Length;
    return TRUE;
}
