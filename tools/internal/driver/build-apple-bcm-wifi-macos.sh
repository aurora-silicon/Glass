#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir=${0:A:h}
repo=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
source "$script_dir/kmdf-build-common.sh"
aurora_kmdf_init "$repo/drivers/AppleBcmWifi" apple-bcm-wifi

# Overridable NetAdapterCx / WiFiCx class-extension versions (bound by name at load).
NET_VER=${NET_VER:-2.5}
WIFI_VER=${WIFI_VER:-1.2}
netcx_include=$wdk_include/km/netcx/kmdf/adapter/$NET_VER
netcx_shared=$sdk_include/shared/netcx/shared/1.0
netcx_lib=$wdk_lib/netcx/kmdf/adapter/$NET_VER
wificx_include=$wdk_include/km/wificx/$WIFI_VER
wificx_lib=$wdk_lib/wificx/$WIFI_VER
wlan_tlv_lib=$wdk_lib/wlan/2.0/WificxTLVGenParse.lib

KMDF_EXTRA_REQUIRED=(
    "$wificx_include/wificx.h" "$netcx_include/netadaptercx.h"
    "$wificx_lib/wificxstub.lib" "$netcx_lib/netadaptercxstub.lib" "$wlan_tlv_lib"
)
KMDF_EXTRA_INCLUDES=("$netcx_include" "$netcx_shared" "$wificx_include")
KMDF_EXTRA_CFLAGS=(
    /DDBG=1
    /DNET_VERSION_MAJOR=${NET_VER%%.*} /DNET_VERSION_MINOR=${NET_VER##*.}
    /DWIFI_VERSION_MAJOR=${WIFI_VER%%.*} /DWIFI_VERSION_MINOR=${WIFI_VER##*.}
)
KMDF_EXTRA_LIBS=(
    "$wificx_lib/wificxstub.lib" "$netcx_lib/netadaptercxstub.lib"
    "$wlan_tlv_lib" "$wdk_lib/ksecdd.lib"
)

aurora_kmdf_build_driver AppleBcmWifi "$driver/AppleBcmWifi.inx" \
    "$driver/AppleBcmWifi.c" \
    "$driver/AppleBcmWifiCore.c" \
    "$driver/AppleBcmWifiSignedBoot.c" \
    "$driver/AppleBcmWifiHardware.c" \
    "$driver/AppleBcmWifiScanCore.c" \
    "$driver/AppleBcmWifiWdi.c" \
    "$driver/AppleBcmWifiWdiAlloc.cpp" \
    "$driver/../AppleWifiCommon/WifiCountry.c" \
    "$driver/../AppleBcmCommon/AppleDartClientAbi.c" \
    "$driver/../AppleBcmCommon/AppleBcmMsiDiag.c" \
    "$driver/../AppleBcmCommon/AppleBcmInterruptDiag.c" \
    "$driver/../AppleBcmCommon/AppleBcmDartClient.c"
