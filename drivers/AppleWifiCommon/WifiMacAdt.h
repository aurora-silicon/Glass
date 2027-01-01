/* SPDX-License-Identifier: MIT */
#ifndef APPLE_WIFI_MAC_ADT_H
#define APPLE_WIFI_MAC_ADT_H

/*
 * Public pure-C11 / KMDF entry point for AppleWifiCommon's unified
 * Registry -> Live ADT -> fail-closed Wi-Fi MAC & Bluetooth BD_ADDR resolver.
 *
 * The implementation lives in WifiCountryWin.h so Centauri's pinned-source
 * cross-build receipt shares the exact same single source of truth without
 * duplication.
 */
#ifndef APPLE_WIFI_COMMON_MAC_ONLY
#define APPLE_WIFI_COMMON_MAC_ONLY 1
#endif
#include "WifiCountryWin.h"

#endif /* APPLE_WIFI_MAC_ADT_H */
