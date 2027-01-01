/* SPDX-License-Identifier: MIT */
/* Local IEEE 802.11i WPA2-PSK 4-way EAPOL responder state for
 * WIFI_TUNE.FirmwareHandshake (implemented in CentauriWifiLocalEapol.c).
 *
 * Protected by DataLock and scrubbed with RtlSecureZeroMemory as soon as
 * EAPOL-Key M3 is built or the port closes. */
#ifndef CENTAURI_WIFI_LOCAL_EAPOL_H
#define CENTAURI_WIFI_LOCAL_EAPOL_H

#include "CentauriWifiIoctl.h"

#define CEN_LOCAL_EAPOL_RSN_MAX 128u
#define CEN_LOCAL_EAPOL_RSNXE_MAX 18u

typedef struct _CEN_LOCAL_EAPOL {
    BOOLEAN Active;
    UCHAR State; /* 0 idle, 1 M1 sent, 2 M3 sent, 3 M4 seen */
    UCHAR PmkValid;
    UCHAR RsnLength;
    UCHAR RsnxeLength;
    UCHAR Pmk[32];
    UCHAR ANonce[32];
    UCHAR RsnIe[CEN_LOCAL_EAPOL_RSN_MAX];
    UCHAR RsnxeIe[CEN_LOCAL_EAPOL_RSNXE_MAX];
    ULONG M1Sent, M2Seen, M2BadMic, M3Sent, M4Seen;
    ULONG DiagFrameLen, DiagPlainLen, DiagRsnHdr, DiagPlain0, DiagPlainMid, DiagPlainEnd;
} CEN_LOCAL_EAPOL;

#ifdef __cplusplus
extern "C" {
#endif

typedef struct _WIFI_DEVICE WIFI_DEVICE;

VOID WifiLocalEapolResetLocked(WIFI_DEVICE *W);
VOID WifiLocalEapolReset(WIFI_DEVICE *W);
BOOLEAN WifiLocalEapolStart(WIFI_DEVICE *W, const CEN_WIFI_CREDENTIAL *Credential,
                            const UCHAR *BeaconFrame, ULONG BeaconLength);
VOID WifiLocalEapolOnTx(WIFI_DEVICE *W, const UCHAR *Frame, ULONG Length);

#ifdef __cplusplus
}
#endif

#endif
