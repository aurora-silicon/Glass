#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-aop-audio
KMDF_MODEL=acx
KMDF_SIGN=optional
KMDF_SIGN_NAME="Aurora AppleAopAudio Driver"
KMDF_DRIVERVER_PREFIX="0.3"
KMDF_EXTRA_CFLAGS=(/DNTASI_SPKSAFE_OUTPUT_AUTHORISED=1)

aurora_kmdf_build_driver AppleAopAudio "$driver/AppleAopAudio.inx" \
    "$driver/AppleAopAudioCore.c" \
    "$driver/AppleAopPlatformCore.c" \
    "$driver/AppleAopAfkCore.c" \
    "$driver/AppleAopSleepCore.c" \
    "$driver/AppleAopHandoverCore.c" \
    "$driver/AppleAopBootCore.c" \
    "$driver/AppleAopCaptureCore.c" \
    "$driver/AppleAopT8152Core.c" \
    "$driver/AppleAopT8142Core.c" \
    "$driver/AppleAopT8152Hw.c" \
    "$driver/AppleAopT8152Acx.c" \
    "$driver/AppleAopT6030Core.c" \
    "$driver/AppleAopT6030Hw.c" \
    "$driver/AppleAopT6030Acx.c" \
    "$driver/AppleAopHw.c" \
    "$driver/AppleAopAcx.c" \
    "$driver/AppleAopAudio.c" \
    "$project_dir/common/audio/AppleAopMicDspCore.c" \
    "$project_dir/common/i2c/AppleI2cCore.c" \
    "$driver/../AppleRtkit/AppleAscCore.c" \
    "$driver/../AppleRtkit/AppleRtkitCore.c" \
    "$driver/../AppleMcaAudio/AppleAdmacCore.c" \
    "$driver/../AppleMcaAudio/AppleTas2764Core.c" \
    "$driver/../AppleMcaAudio/AppleCs42l84Core.c" \
    "$driver/../AppleMcaAudio/AppleSpeakerSafetyCore.c" \
    "$driver/../AppleMcaAudio/AppleMcaSgv2Core.c"
