#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-smc-gpio
KMDF_EXTRA_REQUIRED=("$wdk_include/km/gpioclx.h" "$wdk_lib/msgpioclxstub.lib")
KMDF_EXTRA_LIBS=("$wdk_lib/msgpioclxstub.lib")
KMDF_DEFER_FINISH=1

aurora_kmdf_build_driver AppleSmcGpio "$driver/AppleSmcGpio.inx" \
    "$driver/AppleSmcGpioCore.c" \
    "$driver/AppleSmcGpio.c" \
    "$driver/../AppleSmc/AppleSmcCore.c" \
    "$driver/../AppleSmc/AppleSmcSessionCore.c" \
    "$driver/AppleSmcGpioHw.c" \
    "$driver/../AppleRtkit/AppleAscCore.c" \
    "$driver/../AppleRtkit/AppleRtkitCore.c" \
    "$driver/../../common/acpi/agx_dsd.c"

python3 - "$out/AppleSmcGpio.sys" <<'PY'
import sys
data = open(sys.argv[1], "rb").read()
if data.find("GPIOClx".encode("utf-16-le")) < 0:
    raise SystemExit("missing GPIOClx class-bind name; msgpioclxstub not linked")
if data.find(b"FxGetNextClassBindInfo") < 0:
    raise SystemExit("missing KMDF class-bind walker; wdfdriverentry stub broken")
PY
aurora_kmdf_finish AppleSmcGpio "$out/AppleSmcGpio.sys" "$out/AppleSmcGpio.pdb" "$out/AppleSmcGpio.inf"
