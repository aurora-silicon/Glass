#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build and test-sign AppleUsb4Net.sys (NDIS 6.30) + install-usb4net.exe.
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-usb4-net
KMDF_OPT_FLAGS=(/O2 /Z7)
KMDF_MODEL=wdm
KMDF_INTEGRITY_CHECK=1
KMDF_SIGN=optional
KMDF_SIGN_NAME="Aurora AppleUsb4Net Driver"
KMDF_EXTRA_REQUIRED=("$wdk_lib/ndis.lib")
KMDF_EXTRA_INCLUDES=("$driver/..")
KMDF_EXTRA_CFLAGS=(/DNDIS_MINIPORT_DRIVER=1 /DNDIS630_MINIPORT=1)
KMDF_EXTRA_LIBS=("$wdk_lib/ndis.lib")
KMDF_REQUIRE_IMPORTS=("Name: NDIS.SYS")
KMDF_DEFER_FINISH=1

aurora_kmdf_build_driver AppleUsb4Net "$driver/AppleUsb4Net.inx" "$driver/AppleUsb4Net.c"

aurora_kmdf_build_cli install-usb4net.exe "$driver/install-usb4net.c" \
    "kernel32:GetLastError,GetStdHandle,WriteFile,GetCommandLineA,ExitProcess" \
    "ntdll:_vsnprintf" \
    "setupapi:SetupDiCreateDeviceInfoList,SetupDiCreateDeviceInfoA,SetupDiSetDeviceRegistryPropertyA,SetupDiCallClassInstaller,SetupDiDestroyDeviceInfoList" \
    "newdev:UpdateDriverForPlugAndPlayDevicesA"

aurora_kmdf_finish AppleUsb4Net "$out/AppleUsb4Net.sys" "$out/AppleUsb4Net.pdb" \
    "$out/AppleUsb4Net.inf" "$out/install-usb4net.exe"
