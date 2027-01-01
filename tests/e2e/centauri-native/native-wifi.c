/* SPDX-License-Identifier: MIT */
/* Production AppleCentauriWifi.c, with a way to its standby callback: the driver
 * hands that to the bus in WifiEnter, which this rig does not run at the start. */
#include "AppleCentauriWifi.c"
#include "native.h"
BOOLEAN FwStandby(BOOLEAN Enter) { return WifiStandbyQuiet(FwDevice(), Enter); }
