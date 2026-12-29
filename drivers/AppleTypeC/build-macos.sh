#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build and test-sign AppleTypeC.sys (KMDF) + typec-status.exe.
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-typec
KMDF_OPT_FLAGS=(/O2 /Z7)
KMDF_INTEGRITY_CHECK=1
KMDF_SIGN=optional
KMDF_SIGN_NAME="Aurora AppleTypeC Driver"
KMDF_EXTRA_LDFLAGS=(/merge:_guard_check_icall_=.rdata /merge:_guard_dispatch_icall_=.rdata)
KMDF_DEFER_FINISH=1

aurora_kmdf_build_driver AppleTypeC "$driver/AppleTypeC.inx" "$driver/AppleTypeC.c"

aurora_kmdf_build_cli typec-status.exe "$driver/typec-status.c" \
    "kernel32:CreateFileA,DeviceIoControl,CloseHandle,GetLastError,GetStdHandle,WriteFile,GetCommandLineA,ExitProcess" \
    "ntdll:_vsnprintf"

aurora_kmdf_finish AppleTypeC "$out/AppleTypeC.sys" "$out/AppleTypeC.pdb" \
    "$out/AppleTypeC.inf" "$out/typec-status.exe"
