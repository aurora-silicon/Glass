#!/bin/zsh
# SPDX-License-Identifier: GPL-2.0-only OR MIT
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-mtp-hid
KMDF_EXTRA_REQUIRED=("$sdk_include/shared/vhf.h" "$wdk_lib/vhfkm.lib")
KMDF_EXTRA_LIBS=("$wdk_lib/vhfkm.lib")

aurora_kmdf_build_driver AppleMtpHid "$driver/AppleMtpHid.inx" \
    "$driver/AppleDockChannel.c" \
    "$driver/AppleKeyboardFn.c" \
    "$driver/AppleMtpSleepCore.c" \
    "$driver/AppleMtpStream.c" \
    "$driver/AppleMtpScmTransport.c" \
    "$driver/AppleMtpProtocol.c" \
    "$driver/AppleMtpBootstrap.c" \
    "$driver/AppleMtpHid.c" \
    "$driver/AppleTrackpadHaptics.c" \
    "$driver/../AppleSpiHid/AppleTrackpadMouse.c" \
    "$driver/../AppleSpiHid/AppleTrackpadPrecision.c" \
    "$driver/AppleMtpHidDriver.c"
