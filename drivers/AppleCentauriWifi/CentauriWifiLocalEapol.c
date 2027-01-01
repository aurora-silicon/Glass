/* SPDX-License-Identifier: MIT */
/* Local IEEE 802.11i WPA2-PSK (RSN Key Descriptor Version 2) 4-way handshake
 * responder for WIFI_TUNE.FirmwareHandshake.
 *
 * On Windows 11, WlanSvc ignores WDI_ASSOCIATION_RESULT_PARAMETERS.PortAuthorized
 * for WDI_AUTH_ALGO_RSNA_PSK and tears down the link after 5 s waiting for
 * EAPOL-Key M1. With FirmwareHandshake enabled, the N1 firmware has already
 * completed the real over-the-air WPA3-SAE or WPA2-PSK 4-way handshake and owns
 * all hardware keys. This module runs a pure-C99, DISPATCH_LEVEL-safe local
 * 4-way exchange over W->Rx/W->Tx without transmitting on TR24/TR25, then lets
 * CxAddCipherKeys open the controlled port without touching firmware keys. */
#define CEN_FILE_ID 6
#include "CentauriWifi.h"

/* ----------------------------------------------------------- pure-C99 SHA-1 */

typedef struct _CEN_SHA1 {
    ULONG H[5];
    ULONG64 Bits;
    UCHAR Buf[64];
    ULONG Used;
} CEN_SHA1;

static __inline ULONG Sha1Rol(ULONG V, ULONG N) { return (V << N) | (V >> (32u - N)); }
static __inline ULONG Sha1Be32(const UCHAR *P) {
    return ((ULONG)P[0] << 24) | ((ULONG)P[1] << 16) | ((ULONG)P[2] << 8) | (ULONG)P[3];
}
static __inline VOID Sha1PutBe32(UCHAR *P, ULONG V) {
    P[0] = (UCHAR)(V >> 24); P[1] = (UCHAR)(V >> 16);
    P[2] = (UCHAR)(V >> 8);  P[3] = (UCHAR)V;
}

static VOID Sha1Block(ULONG H[5], const UCHAR Block[64]) {
    ULONG w[16], a = H[0], b = H[1], c = H[2], d = H[3], e = H[4], i;
    for (i = 0; i < 16; ++i) w[i] = Sha1Be32(Block + i * 4u);
    for (i = 0; i < 80; ++i) {
        ULONG f, k, wi, t;
        if (i < 16) {
            wi = w[i];
        } else {
            wi = Sha1Rol(w[(i - 3) & 15u] ^ w[(i - 8) & 15u] ^ w[(i - 14) & 15u] ^ w[i & 15u], 1);
            w[i & 15u] = wi;
        }
        if (i < 20)      { f = (b & c) | ((~b) & d);           k = 0x5a827999u; }
        else if (i < 40) { f = b ^ c ^ d;                      k = 0x6ed9eba1u; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d);    k = 0x8f1bbcdcu; }
        else             { f = b ^ c ^ d;                      k = 0xca62c1d6u; }
        t = Sha1Rol(a, 5) + f + e + k + wi;
        e = d; d = c; c = Sha1Rol(b, 30); b = a; a = t;
    }
    H[0] += a; H[1] += b; H[2] += c; H[3] += d; H[4] += e;
    RtlSecureZeroMemory(w, sizeof(w));
}

static VOID Sha1Init(CEN_SHA1 *S) {
    S->H[0] = 0x67452301u; S->H[1] = 0xefcdab89u; S->H[2] = 0x98badcfeu;
    S->H[3] = 0x10325476u; S->H[4] = 0xc3d2e1f0u;
    S->Bits = 0; S->Used = 0;
}

static VOID Sha1Update(CEN_SHA1 *S, const UCHAR *Data, ULONG Length) {
    S->Bits += (ULONG64)Length * 8u;
    while (Length) {
        ULONG take = 64u - S->Used;
        if (take > Length) take = Length;
        RtlCopyMemory(S->Buf + S->Used, Data, take);
        S->Used += take; Data += take; Length -= take;
        if (S->Used == 64u) { Sha1Block(S->H, S->Buf); S->Used = 0; }
    }
}

static VOID Sha1Final(CEN_SHA1 *S, UCHAR Out[20]) {
    ULONG i;
    S->Buf[S->Used++] = 0x80u;
    if (S->Used > 56u) {
        while (S->Used < 64u) S->Buf[S->Used++] = 0;
        Sha1Block(S->H, S->Buf);
        S->Used = 0;
    }
    while (S->Used < 56u) S->Buf[S->Used++] = 0;
    Sha1PutBe32(S->Buf + 56, (ULONG)(S->Bits >> 32));
    Sha1PutBe32(S->Buf + 60, (ULONG)(S->Bits & 0xffffffffu));
    Sha1Block(S->H, S->Buf);
    for (i = 0; i < 5; ++i) Sha1PutBe32(Out + i * 4u, S->H[i]);
    RtlSecureZeroMemory(S, sizeof(*S));
}

/* Streaming HMAC-SHA1 over up to three contiguous spans. */
static VOID HmacSha1Parts(const UCHAR *Key, ULONG KeyLen,
                          const UCHAR *A, ULONG ALen,
                          const UCHAR *B, ULONG BLen,
                          const UCHAR *C, ULONG CLen,
                          UCHAR Out[20]) {
    UCHAR kBlock[64], pad[64], inner[20];
    CEN_SHA1 ctx;
    ULONG i;
    RtlZeroMemory(kBlock, sizeof(kBlock));
    if (KeyLen > 64u) {
        Sha1Init(&ctx); Sha1Update(&ctx, Key, KeyLen); Sha1Final(&ctx, kBlock);
    } else if (KeyLen) {
        RtlCopyMemory(kBlock, Key, KeyLen);
    }
    for (i = 0; i < 64u; ++i) pad[i] = (UCHAR)(kBlock[i] ^ 0x36u);
    Sha1Init(&ctx);
    Sha1Update(&ctx, pad, 64u);
    if (ALen) Sha1Update(&ctx, A, ALen);
    if (BLen) Sha1Update(&ctx, B, BLen);
    if (CLen) Sha1Update(&ctx, C, CLen);
    Sha1Final(&ctx, inner);
    for (i = 0; i < 64u; ++i) pad[i] = (UCHAR)(kBlock[i] ^ 0x5cu);
    Sha1Init(&ctx);
    Sha1Update(&ctx, pad, 64u);
    Sha1Update(&ctx, inner, 20u);
    Sha1Final(&ctx, Out);
    RtlSecureZeroMemory(kBlock, sizeof(kBlock));
    RtlSecureZeroMemory(pad, sizeof(pad));
    RtlSecureZeroMemory(inner, sizeof(inner));
}

static BOOLEAN LocalBytesLess(const UCHAR *A, const UCHAR *B, ULONG Len) {
    ULONG i;
    for (i = 0; i < Len; ++i)
        if (A[i] != B[i]) return A[i] < B[i];
    return FALSE;
}

/* IEEE 802.11i PRF-384 for WPA2-PSK (CCMP-128): produces KCK[16] || KEK[16] || TK[16]. */
static VOID WifiLocalPrf384(const UCHAR Pmk[32], const UCHAR Aa[6], const UCHAR Spa[6],
                            const UCHAR ANonce[32], const UCHAR SNonce[32], UCHAR Ptk[48]) {
    static const UCHAR label[23] = "Pairwise key expansion"; /* 22 chars + NUL */
    UCHAR context[77], digest[20];
    ULONG i;
    BOOLEAN aaFirst = LocalBytesLess(Aa, Spa, 6u);
    BOOLEAN anFirst = LocalBytesLess(ANonce, SNonce, 32u);
    RtlCopyMemory(context + 0,  aaFirst ? Aa : Spa, 6);
    RtlCopyMemory(context + 6,  aaFirst ? Spa : Aa, 6);
    RtlCopyMemory(context + 12, anFirst ? ANonce : SNonce, 32);
    RtlCopyMemory(context + 44, anFirst ? SNonce : ANonce, 32);
    for (i = 0; i < 3u; ++i) {
        ULONG off = i * 20u;
        ULONG take = (off + 20u <= 48u) ? 20u : (48u - off);
        context[76] = (UCHAR)i;
        HmacSha1Parts(Pmk, 32u, label, sizeof(label), context, sizeof(context), NULL, 0, digest);
        RtlCopyMemory(Ptk + off, digest, take);
    }
    RtlSecureZeroMemory(context, sizeof(context));
    RtlSecureZeroMemory(digest, sizeof(digest));
}

/* ------------------------------------------------- pure-C99 AES-128 + KW */

static const UCHAR AesSbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

static __inline UCHAR AesXtime(UCHAR X) {
    return (UCHAR)((X << 1) ^ ((X & 0x80u) ? 0x1bu : 0x00u));
}

static VOID Aes128Expand(const UCHAR Key[16], UCHAR Rk[176]) {
    static const UCHAR rcon[10] = {0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36};
    ULONG i;
    RtlCopyMemory(Rk, Key, 16u);
    for (i = 4; i < 44u; ++i) {
        UCHAR t[4];
        RtlCopyMemory(t, Rk + (i - 1u) * 4u, 4u);
        if ((i & 3u) == 0u) {
            UCHAR s0 = AesSbox[t[1]], s1 = AesSbox[t[2]], s2 = AesSbox[t[3]], s3 = AesSbox[t[0]];
            t[0] = (UCHAR)(s0 ^ rcon[(i / 4u) - 1u]); t[1] = s1; t[2] = s2; t[3] = s3;
        }
        Rk[i * 4u + 0u] = (UCHAR)(Rk[(i - 4u) * 4u + 0u] ^ t[0]);
        Rk[i * 4u + 1u] = (UCHAR)(Rk[(i - 4u) * 4u + 1u] ^ t[1]);
        Rk[i * 4u + 2u] = (UCHAR)(Rk[(i - 4u) * 4u + 2u] ^ t[2]);
        Rk[i * 4u + 3u] = (UCHAR)(Rk[(i - 4u) * 4u + 3u] ^ t[3]);
    }
}

static VOID Aes128EncryptBlock(const UCHAR Rk[176], const UCHAR In[16], UCHAR Out[16]) {
    UCHAR s[16], t;
    ULONG round, c, i;
    for (i = 0; i < 16u; ++i) s[i] = (UCHAR)(In[i] ^ Rk[i]);
    for (round = 1; round <= 10u; ++round) {
        for (i = 0; i < 16u; ++i) s[i] = AesSbox[s[i]];
        /* ShiftRows (column-major 4x4 state). */
        t = s[1]; s[1] = s[5]; s[5] = s[9];  s[9]  = s[13]; s[13] = t;
        t = s[2]; s[2] = s[10]; s[10] = t;
        t = s[6]; s[6] = s[14]; s[14] = t;
        t = s[15]; s[15] = s[11]; s[11] = s[7]; s[7] = s[3]; s[3] = t;
        if (round < 10u) {
            for (c = 0; c < 4u; ++c) {
                UCHAR *col = s + c * 4u;
                UCHAR a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
                UCHAR x = (UCHAR)(a0 ^ a1 ^ a2 ^ a3);
                col[0] ^= (UCHAR)(x ^ AesXtime((UCHAR)(a0 ^ a1)));
                col[1] ^= (UCHAR)(x ^ AesXtime((UCHAR)(a1 ^ a2)));
                col[2] ^= (UCHAR)(x ^ AesXtime((UCHAR)(a2 ^ a3)));
                col[3] ^= (UCHAR)(x ^ AesXtime((UCHAR)(a3 ^ a0)));
            }
        }
        for (i = 0; i < 16u; ++i) s[i] ^= Rk[round * 16u + i];
    }
    RtlCopyMemory(Out, s, 16u);
    RtlSecureZeroMemory(s, sizeof(s));
}

/* RFC 3394 AES-128 Key Wrap. PlainLen must be a multiple of 8 >= 16.
 * Out must hold PlainLen + 8 bytes. */
static BOOLEAN Aes128KeyWrap(const UCHAR Kek[16], const UCHAR *Plain, ULONG PlainLen, UCHAR *Out) {
    UCHAR rk[176], a[8], blk[16];
    ULONG n, j, i;
    if (PlainLen < 16u || (PlainLen & 7u) != 0u) return FALSE;
    n = PlainLen / 8u;
    Aes128Expand(Kek, rk);
    RtlFillMemory(a, sizeof(a), 0xa6u);
    RtlCopyMemory(Out + 8u, Plain, PlainLen);
    for (j = 0; j < 6u; ++j) {
        for (i = 1u; i <= n; ++i) {
            ULONG64 t = (ULONG64)n * j + i;
            UCHAR *ri = Out + i * 8u;
            RtlCopyMemory(blk, a, 8u);
            RtlCopyMemory(blk + 8u, ri, 8u);
            Aes128EncryptBlock(rk, blk, blk);
            RtlCopyMemory(a, blk, 8u);
            a[7] ^= (UCHAR)(t & 0xffu);
            a[6] ^= (UCHAR)((t >> 8) & 0xffu);
            a[5] ^= (UCHAR)((t >> 16) & 0xffu);
            a[4] ^= (UCHAR)((t >> 24) & 0xffu);
            RtlCopyMemory(ri, blk + 8u, 8u);
        }
    }
    RtlCopyMemory(Out, a, 8u);
    RtlSecureZeroMemory(rk, sizeof(rk));
    RtlSecureZeroMemory(a, sizeof(a));
    RtlSecureZeroMemory(blk, sizeof(blk));
    return TRUE;
}

/* ----------------------------------------------------- local EAPOL machine */

static __inline VOID PutBe16(UCHAR *P, USHORT V) {
    P[0] = (UCHAR)(V >> 8); P[1] = (UCHAR)(V & 0xffu);
}

static VOID LocalEapolNonce(const WIFI_DEVICE *W, UCHAR Out[32]) {
    static volatile LONG salt = 0;
    LARGE_INTEGER qpc = KeQueryPerformanceCounter(NULL);
    ULONG64 it = KeQueryInterruptTime();
    LONG seq = InterlockedIncrement(&salt);
    UCHAR seed[32], d0[20], d1[20];
    CEN_SHA1 ctx;
    RtlZeroMemory(seed, sizeof(seed));
    RtlCopyMemory(seed + 0, &qpc.QuadPart, 8u);
    RtlCopyMemory(seed + 8, &it, 8u);
    RtlCopyMemory(seed + 16, W->Address, 6u);
    RtlCopyMemory(seed + 22, W->JoinBssid, 6u);
    RtlCopyMemory(seed + 28, &seq, 4u);
    Sha1Init(&ctx); Sha1Update(&ctx, seed, sizeof(seed)); Sha1Update(&ctx, (const UCHAR *)"\x00", 1u); Sha1Final(&ctx, d0);
    Sha1Init(&ctx); Sha1Update(&ctx, seed, sizeof(seed)); Sha1Update(&ctx, (const UCHAR *)"\x01", 1u); Sha1Final(&ctx, d1);
    RtlCopyMemory(Out, d0, 20u);
    RtlCopyMemory(Out + 20u, d1, 12u);
    RtlSecureZeroMemory(seed, sizeof(seed));
    RtlSecureZeroMemory(d0, sizeof(d0));
    RtlSecureZeroMemory(d1, sizeof(d1));
}

/* Extract the exact RSN IE (tag 48) and optional RSNXE IE (tag 244) TLVs from
 * a Beacon/ProbeResp frame so M3 matches the AP beacon Windows received
 * byte-for-byte (IEEE 802.11-2020 §12.7.6.4; nwifi.sys rejects M3 with
 * WLAN_REASON_CODE_MSMSEC_M3_MISSING_IE if Beacon carried RSNXE and M3 omits it). */
static UCHAR ExtractBeaconRsnIes(const WIFI_DEVICE *W, const UCHAR *Frame, ULONG FrameLen,
                                 UCHAR RsnOut[CEN_LOCAL_EAPOL_RSN_MAX],
                                 UCHAR RsnxeOut[CEN_LOCAL_EAPOL_RSNXE_MAX], UCHAR *RsnxeLenOut) {
    ULONG pos;
    UCHAR rsnLen = 0u, rsnxeLen = 0u;
    if (Frame && FrameLen > 36u) {
        for (pos = 36u; pos + 2u <= FrameLen;) {
            ULONG ieLen = Frame[pos + 1u];
            if (ieLen > FrameLen - pos - 2u) break;
            if (Frame[pos] == 48u && !rsnLen && ieLen >= 18u && 2u + ieLen <= CEN_LOCAL_EAPOL_RSN_MAX) {
                RtlCopyMemory(RsnOut, Frame + pos, 2u + ieLen);
                rsnLen = (UCHAR)(2u + ieLen);
            } else if (Frame[pos] == 244u && !rsnxeLen && ieLen >= 1u && 2u + ieLen <= CEN_LOCAL_EAPOL_RSNXE_MAX) {
                RtlCopyMemory(RsnxeOut, Frame + pos, 2u + ieLen);
                rsnxeLen = (UCHAR)(2u + ieLen);
            }
            pos += 2u + ieLen;
        }
    }
    if (!rsnLen && W->JoinRsnLength >= 18u && 2u + W->JoinRsnLength <= CEN_LOCAL_EAPOL_RSN_MAX) {
        RsnOut[0] = 48u;
        RsnOut[1] = (UCHAR)W->JoinRsnLength;
        RtlCopyMemory(RsnOut + 2u, W->JoinRsn, W->JoinRsnLength);
        rsnLen = (UCHAR)(2u + W->JoinRsnLength);
    }
    *RsnxeLenOut = rsnxeLen;
    return rsnLen;
}

/* DataLock held. */
VOID WifiLocalEapolResetLocked(WIFI_DEVICE *W) {
    RtlSecureZeroMemory(&W->LocalEapol, FIELD_OFFSET(CEN_LOCAL_EAPOL, M1Sent));
}

/* Bus.Lock held (or PASSIVE_LEVEL teardown). Clears FIFOs if active so a
 * queued synthetic M4 can never leak onto TR25 after WifiPortOpen. */
VOID WifiLocalEapolReset(WIFI_DEVICE *W) {
    KIRQL irql;
    WifiDataLockAcquire(W, &irql);
    if (W->LocalEapol.Active) {
        CenFifoClear(&W->Tx);
        CenFifoClear(&W->Rx);
    }
    WifiLocalEapolResetLocked(W);
    WifiDataLockRelease(W, irql);
}

/* Bus.Lock held. Starts a local WPA2-PSK 4-way handshake after firmware-run
 * join succeeded (Port == CenPortEapolOnly, RxHold == 1) by queueing synthetic
 * EAPOL-Key M1 into W->Rx. */
BOOLEAN WifiLocalEapolStart(WIFI_DEVICE *W, const CEN_WIFI_CREDENTIAL *Credential,
                            const UCHAR *BeaconFrame, ULONG BeaconLength) {
    UCHAR rsnIe[CEN_LOCAL_EAPOL_RSN_MAX], rsnxeIe[CEN_LOCAL_EAPOL_RSNXE_MAX], anonce[32], m1[113];
    UCHAR rsnLen, rsnxeLen = 0u;
    KIRQL irql;
    BOOLEAN pushed;
    if (!W || !Credential || !Credential->HavePmk || W->Port != CenPortEapolOnly) return FALSE;
    rsnLen = ExtractBeaconRsnIes(W, BeaconFrame, BeaconLength, rsnIe, rsnxeIe, &rsnxeLen);
    if (!rsnLen) return FALSE;
    LocalEapolNonce(W, anonce);
    RtlZeroMemory(m1, sizeof(m1));
    RtlCopyMemory(m1 + 0, W->Address, 6u);
    RtlCopyMemory(m1 + 6, W->JoinBssid, 6u);
    m1[12] = 0x88u; m1[13] = 0x8eu;
    m1[14] = 0x02u; /* 802.1X-2004 */
    m1[15] = 0x03u; /* EAPOL-Key */
    PutBe16(m1 + 16, 95u);
    m1[18] = 0x02u; /* RSN Key Descriptor */
    PutBe16(m1 + 19, 0x008au); /* Ver=2 | Pairwise | ACK */
    PutBe16(m1 + 21, 16u);     /* CCMP-128 key length */
    m1[30] = 1u;               /* Replay Counter = 1 */
    RtlCopyMemory(m1 + 31, anonce, 32u);

    WifiDataLockAcquire(W, &irql);
    CenFifoClear(&W->Tx);
    CenFifoClear(&W->Rx);
    RtlZeroMemory(&W->LocalEapol, sizeof(W->LocalEapol));
    W->LocalEapol.Active = TRUE;
    W->LocalEapol.State = 1u;
    W->LocalEapol.PmkValid = 1u;
    W->LocalEapol.RsnLength = rsnLen;
    W->LocalEapol.RsnxeLength = rsnxeLen;
    W->LocalEapol.DiagFrameLen = BeaconLength;
    W->LocalEapol.DiagRsnHdr = (rsnLen >= 4u) ? ((ULONG)rsnIe[0] | ((ULONG)rsnIe[1] << 8) | ((ULONG)rsnIe[2] << 16) | ((ULONG)rsnIe[3] << 24)) : 0u;
    RtlCopyMemory(W->LocalEapol.Pmk, Credential->Pmk, 32u);
    RtlCopyMemory(W->LocalEapol.ANonce, anonce, 32u);
    RtlCopyMemory(W->LocalEapol.RsnIe, rsnIe, rsnLen);
    if (rsnxeLen) RtlCopyMemory(W->LocalEapol.RsnxeIe, rsnxeIe, rsnxeLen);
    pushed = CenFifoPush(&W->Rx, m1, sizeof(m1));
    if (pushed) {
        W->LocalEapol.M1Sent = 1u;
        if (!W->Gate.EapolRx++) W->Gate.FirstEapolRxTime = CenNow();
        W->Gate.EapolRxLength = sizeof(m1);
    } else {
        WifiLocalEapolResetLocked(W);
    }
    WifiDataLockRelease(W, irql);

    RtlSecureZeroMemory(m1, sizeof(m1));
    RtlSecureZeroMemory(anonce, sizeof(anonce));
    RtlSecureZeroMemory(rsnIe, sizeof(rsnIe));
    RtlSecureZeroMemory(rsnxeIe, sizeof(rsnxeIe));
    return pushed;
}

/* DataLock held (DISPATCH_LEVEL). Handles Windows' EAPOL-Key M2 and M4 locally
 * without touching TR24/TR25. */
VOID WifiLocalEapolOnTx(WIFI_DEVICE *W, const UCHAR *Frame, ULONG Length) {
    CEN_LOCAL_EAPOL *le = &W->LocalEapol;
    const UCHAR *eapol;
    ULONG avail, bodyLen, eapolTotal;
    USHORT keyInfo;
    if (!le->Active || !Frame || Length < 113u || !WifiIsEapol(Frame, Length)) return;
    eapol = Frame + 14u;
    avail = Length - 14u;
    if ((eapol[0] != 1u && eapol[0] != 2u) || eapol[1] != 3u || eapol[4] != 2u) return;
    bodyLen = ((ULONG)eapol[2] << 8) | eapol[3];
    eapolTotal = 4u + bodyLen;
    if (bodyLen < 95u || eapolTotal > avail) return;
    keyInfo = (USHORT)(((USHORT)eapol[5] << 8) | eapol[6]);
    /* Must be Pairwise (0x0008), MIC set (0x0100), ACK clear (0x0080), Ver 2. */
    if ((keyInfo & 0x018fu) != 0x010au) return;

    if (le->State == 1u && (keyInfo & 0x0200u) == 0u) {
        /* EAPOL-Key M2: verify Replay=1 and MIC, scrub PMK, send M3. */
        static const UCHAR zeroMic[16] = {0};
        UCHAR ptk[48], mic[20], plain[CEN_LOCAL_EAPOL_RSN_MAX + CEN_LOCAL_EAPOL_RSNXE_MAX + 32u];
        UCHAR m3[14u + 99u + CEN_LOCAL_EAPOL_RSN_MAX + CEN_LOCAL_EAPOL_RSNXE_MAX + 40u];
        UCHAR dummyGtk[20];
        CEN_SHA1 gctx;
        ULONG i, plainLen, wrappedLen, m3Len;
        UCHAR diff = 0;
        if (!le->PmkValid) return;
        for (i = 0; i < 7u; ++i) if (eapol[9u + i] != 0u) return;
        if (eapol[16] != 1u) return;
        ++le->M2Seen;
        WifiLocalPrf384(le->Pmk, W->JoinBssid, W->Address, le->ANonce, eapol + 17u, ptk);
        HmacSha1Parts(ptk, 16u, eapol, 81u, zeroMic, 16u, eapol + 97u, eapolTotal - 97u, mic);
        for (i = 0; i < 16u; ++i) diff |= (UCHAR)(mic[i] ^ eapol[81u + i]);
        if (diff != 0u) {
            ++le->M2BadMic;
            RtlSecureZeroMemory(ptk, sizeof(ptk));
            RtlSecureZeroMemory(mic, sizeof(mic));
            return;
        }
        /* PMK is no longer needed; scrub it immediately. */
        RtlSecureZeroMemory(le->Pmk, sizeof(le->Pmk));
        le->PmkValid = 0u;

        /* Derive a non-zero dummy GTK for Windows' M3 parser (never hits HW). */
        Sha1Init(&gctx);
        Sha1Update(&gctx, (const UCHAR *)"GTK", 3u);
        Sha1Update(&gctx, le->ANonce, 32u);
        Sha1Update(&gctx, eapol + 17u, 32u);
        Sha1Final(&gctx, dummyGtk);

        /* M3 Key Data plaintext: AP RSN IE + optional RSNXE IE + GTK KDE (KeyID 1) + 802.11i pad. */
        RtlZeroMemory(plain, sizeof(plain));
        plainLen = le->RsnLength;
        RtlCopyMemory(plain, le->RsnIe, plainLen);
        if (le->RsnxeLength) {
            RtlCopyMemory(plain + plainLen, le->RsnxeIe, le->RsnxeLength);
            plainLen += le->RsnxeLength;
        }
        plain[plainLen++] = 0xddu;
        plain[plainLen++] = 22u;
        plain[plainLen++] = 0x00u; plain[plainLen++] = 0x0fu; plain[plainLen++] = 0xacu;
        plain[plainLen++] = 0x01u; /* GTK KDE */
        plain[plainLen++] = 0x01u; /* KeyID = 1, Tx = 0 */
        plain[plainLen++] = 0x00u;
        RtlCopyMemory(plain + plainLen, dummyGtk, 16u);
        plainLen += 16u;
        if ((plainLen & 7u) != 0u) {
            plain[plainLen++] = 0xddu;
            while ((plainLen & 7u) != 0u) plain[plainLen++] = 0x00u;
        }
        le->DiagPlainLen = plainLen | ((ULONG)le->RsnLength << 8) | ((ULONG)le->RsnxeLength << 16);
        le->DiagPlain0 = (ULONG)plain[0] | ((ULONG)plain[1] << 8) | ((ULONG)plain[2] << 16) | ((ULONG)plain[3] << 24);
        le->DiagPlainMid = (plainLen >= 32u) ? ((ULONG)plain[le->RsnLength] | ((ULONG)plain[le->RsnLength + 1u] << 8) | ((ULONG)plain[le->RsnLength + 2u] << 16) | ((ULONG)plain[le->RsnLength + 3u] << 24)) : 0u;
        le->DiagPlainEnd = (plainLen >= 8u) ? ((ULONG)plain[plainLen - 4u] | ((ULONG)plain[plainLen - 3u] << 8) | ((ULONG)plain[plainLen - 2u] << 16) | ((ULONG)plain[plainLen - 1u] << 24)) : 0u;
        wrappedLen = plainLen + 8u;
        m3Len = 14u + 99u + wrappedLen;

        RtlZeroMemory(m3, m3Len);
        RtlCopyMemory(m3 + 0, W->Address, 6u);
        RtlCopyMemory(m3 + 6, W->JoinBssid, 6u);
        m3[12] = 0x88u; m3[13] = 0x8eu;
        m3[14] = 0x02u; /* 802.1X-2004 */
        m3[15] = 0x03u; /* EAPOL-Key */
        PutBe16(m3 + 16, (USHORT)(95u + wrappedLen));
        m3[18] = 0x02u; /* RSN */
        PutBe16(m3 + 19, 0x13cau); /* Ver=2 | Pairwise | Install | ACK | MIC | Secure | EncKeyData */
        PutBe16(m3 + 21, 16u);
        m3[30] = 2u; /* Replay Counter = 2 */
        RtlCopyMemory(m3 + 31, le->ANonce, 32u);
        PutBe16(m3 + 111, (USHORT)wrappedLen);
        if (Aes128KeyWrap(ptk + 16u, plain, plainLen, m3 + 113u)) {
            HmacSha1Parts(ptk, 16u, m3 + 14u, 99u + wrappedLen, NULL, 0, NULL, 0, mic);
            RtlCopyMemory(m3 + 95u, mic, 16u);
            if (CenFifoPush(&W->Rx, m3, m3Len)) {
                le->State = 2u;
                ++le->M3Sent;
                ++W->Gate.EapolRx;
                W->Gate.EapolRxLength = m3Len;
            }
        }
        RtlSecureZeroMemory(ptk, sizeof(ptk));
        RtlSecureZeroMemory(mic, sizeof(mic));
        RtlSecureZeroMemory(plain, sizeof(plain));
        RtlSecureZeroMemory(m3, m3Len);
        RtlSecureZeroMemory(dummyGtk, sizeof(dummyGtk));
    } else if (le->State == 2u && (keyInfo & 0x0200u) != 0u) {
        /* EAPOL-Key M4: handshake complete; discard silently. */
        ++le->M4Seen;
        le->State = 3u;
    }
}
