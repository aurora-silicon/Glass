#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build and test-sign AppleUsb4.sys (KMDF) + usb4-status.exe.
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-usb4
KMDF_OPT_FLAGS=(/O2 /Z7)
KMDF_INTEGRITY_CHECK=1
KMDF_SIGN=optional
KMDF_SIGN_NAME="Aurora AppleUsb4 Driver"
KMDF_EXTRA_INCLUDES=("$driver/..")
KMDF_DEFER_FINISH=1

aurora_kmdf_build_driver AppleUsb4 "$driver/AppleUsb4.inx" \
    "$driver/AppleUsb4.c" \
    "$driver/AppleUsb4RouterCore.c" \
    "$driver/AppleUsb4TunnelCore.c" \
    "$driver/AppleUsb4PcieCore.c" \
    "$driver/AppleUsb4DpCore.c"

aurora_kmdf_build_cli usb4-status.exe "$driver/usb4-status.c" \
    "kernel32:CreateFileA,DeviceIoControl,CloseHandle,GetLastError,GetStdHandle,WriteFile,GetCommandLineA,ExitProcess" \
    "ntdll:_vsnprintf"

aurora_kmdf_finish AppleUsb4 "$out/AppleUsb4.sys" "$out/AppleUsb4.pdb" \
    "$out/AppleUsb4.inf" "$out/usb4-status.exe"
