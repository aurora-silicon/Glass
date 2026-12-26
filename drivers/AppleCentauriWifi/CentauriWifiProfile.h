/* SPDX-License-Identifier: MIT */
#pragma once
/* Reads one saved Windows Wi-Fi profile (the WLANProfile XML) for the helper
 * service. No Windows calls, so tests/e2e/centauri-native runs the same code.
 * Include windows.h or ntddk.h, then CentauriWifiIoctl.h, first. */
#define CEN_PROFILE_KEY_MAX 2048u
typedef enum _CEN_PROFILE_RESULT {
    CenProfileKey = 0,  /* a personal profile of this network, with a key */
    CenProfileOther,    /* another network */
    CenProfileUnusable, /* this network, but open, Enterprise or without a key */
    CenProfileDamaged   /* not one complete profile document */
} CEN_PROFILE_RESULT;
typedef struct _CEN_PROFILE_KEY {
    ULONG Length;
    BOOLEAN Protected; /* Text is an encrypted key in hexadecimal */
    UCHAR Text[CEN_PROFILE_KEY_MAX];
} CEN_PROFILE_KEY;
#ifdef __cplusplus
extern "C" {
#endif
/* Key holds something only after CenProfileKey; the caller wipes it. */
CEN_PROFILE_RESULT CenProfileRead(const WCHAR *Xml, ULONG Length, const UCHAR *Ssid, UCHAR SsidLength,
                                  CEN_PROFILE_KEY *Key);
/* Turns the hexadecimal text of a protected key into its bytes, in place. */
BOOLEAN CenProfileUnhex(CEN_PROFILE_KEY *Key);
/* Puts a plain key into the answer: 8 to 63 printable characters are a
 * password, 64 hexadecimal digits are the 256-bit key itself. */
BOOLEAN CenProfileSecret(const UCHAR *Plain, ULONG Length, CEN_WIFI_CREDENTIAL *Answer);
#ifdef __cplusplus
}
#endif
