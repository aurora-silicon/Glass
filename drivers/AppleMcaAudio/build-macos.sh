#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-mca-audio
KMDF_OPT_FLAGS=(/O2)
KMDF_MODEL=acx
KMDF_EXTRA_INCLUDES=("$driver/../../common/adt")
if [[ -n ${EXTRA_CFLAGS:-} ]]; then
    KMDF_EXTRA_CFLAGS=(${=EXTRA_CFLAGS})
fi

aurora_kmdf_build_driver AppleMcaAudio "$driver/AppleMcaAudio.inx" \
    "$driver/AppleMcaCore.c" \
    "$driver/AppleAdmacCore.c" \
    "$driver/AppleNcoCore.c" \
    "$driver/AppleTas2764Core.c" \
    "$driver/AppleTas5770Core.c" \
    "$driver/AppleSpeakerSafetyCore.c" \
    "$driver/AppleAtspCore.c" \
    "$driver/AppleCs42l84Core.c" \
    "$driver/AppleMcaDmaCore.c" \
    "$driver/AppleMcaCaptureCore.c" \
    "$driver/AppleMcaRenderCore.c" \
    "$driver/AppleMcaSocCore.c" \
    "$driver/AppleMcaSpeakerDspCore.c" \
    "$driver/AppleMcaSgv2Core.c" \
    "$driver/AppleMcaHw.c" \
    "$driver/AppleMcaSpeakerSafety.c" \
    "$driver/AppleMcaAmp.c" \
    "$driver/AppleMcaMca.c" \
    "$driver/AppleMcaDma.c" \
    "$driver/AppleMcaSense.c" \
    "$driver/AppleMcaRender.c" \
    "$driver/AppleMcaJack.c" \
    "$driver/AppleMcaAcx.c" \
    "$driver/AppleMcaAcxRender.c" \
    "$driver/AppleMcaAudio.c" \
    "$project_dir/common/i2c/AppleI2cCore.c" \
    "$driver/../AppleDart/AppleDartCore.c" \
    "$driver/../AppleDart/AppleDartRuntimeCore.c" \
    "$driver/../../common/acpi/agx_dsd.c"
