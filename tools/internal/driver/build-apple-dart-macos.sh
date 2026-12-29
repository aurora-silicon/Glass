#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir=${0:A:h}
repo=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
source "$script_dir/kmdf-build-common.sh"
aurora_kmdf_init "$repo/drivers/AppleDart" apple-dart
KMDF_EXTRA_REQUIRED=("$sdk_include/shared/ntdef.h" "$wdf_include/wdf.h")
KMDF_EXTRA_CFLAGS=(/DAPPLE_DART_ENABLE_DIAGNOSTICS=1 /DDBG=1)

aurora_kmdf_build_driver AppleDart "$driver/AppleDart.inx" \
    "$driver/AppleDart.c" \
    "$driver/AppleDartAcpiDiscoveryCore.c" \
    "$driver/AppleDartCore.c" \
    "$driver/AppleDartRuntimeCore.c" \
    "$driver/AppleDartT8110DomainCore.c" \
    "$driver/AppleDartWirelessCore.c" \
    "$driver/AppleDartWirelessHandoffCore.c" \
    "$driver/AppleDartClientTableCore.c" \
    "$driver/AppleDartClientServer.c" \
    "$driver/../AppleBcmCommon/AppleDartClientAbi.c"
