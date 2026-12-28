#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build and test-sign AppleTso.sys (ARM64 Windows kernel driver for Apple Silicon hardware TSO).
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-tso
KMDF_OPT_FLAGS=(/O2 /Z7)
KMDF_MODEL=wdm
KMDF_INTEGRITY_CHECK=1
KMDF_SIGN=optional
KMDF_SIGN_NAME="Aurora AppleTso Driver"
KMDF_EXTRA_REQUIRED=("$wdk_lib/wdmsec.lib")
KMDF_EXTRA_INCLUDES=("$project_dir/include")
KMDF_EXTRA_LIBS=("$wdk_lib/wdmsec.lib")

aurora_kmdf_build_driver AppleTso - "$driver/AppleTso.c"
