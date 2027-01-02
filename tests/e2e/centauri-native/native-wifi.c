/* SPDX-License-Identifier: MIT */
/* Production AppleCentauriWifi.c and CentauriWifiLocalEapol.c, redirecting
 * KeQueryInterruptTime away from KUSER_SHARED_DATA and exposing WifiStandbyQuiet. */
#include "CentauriWifi.h"
#include "native.h"
ULONGLONG ReplayInterruptTime(void);
#undef KeQueryInterruptTime
#define KeQueryInterruptTime ReplayInterruptTime
#include "AppleCentauriWifi.c"
#undef CEN_FILE_ID
#include "CentauriWifiLocalEapol.c"
#undef KeQueryInterruptTime
BOOLEAN FwStandby(BOOLEAN Enter) { return WifiStandbyQuiet(FwDevice(), Enter); }
