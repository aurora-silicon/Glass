#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build and stage AppleDisplayExt.sys (KMDF) + dispext_ctl.exe.
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-display-ext
KMDF_OPT_FLAGS=(/O2 /Z7)
KMDF_WARN_FLAGS=(/W3)
KMDF_GUARD_CF=
KMDF_INTEGRITY_CHECK=1
KMDF_EXTRA_LDFLAGS=(/merge:_guard_check_icall_=.rdata /merge:_guard_dispatch_icall_=.rdata)
KMDF_EXTRA_INCLUDES=(
    "$project_dir/common/adt" "$project_dir/common/dcp"
    "$project_dir/common/display" "$project_dir/drivers/AppleDart"
    "$project_dir/drivers/AppleRtkit" "$project_dir/drivers/AppleTypeC"
)
KMDF_DEFER_FINISH=1

aurora_kmdf_build_driver AppleDisplayExt "$driver/AppleDisplayExt.inx" \
    "$driver/AppleDisplayExt.c" \
    "$driver/AppleDisplayExtAdtCore.c" \
    "$driver/AppleDisplayExtSleepCore.c" \
    "$driver/AppleDisplayExtHandoverCore.c" \
    "$project_dir/common/display/AppleDisplayDartPlatform.c" \
    "$project_dir/drivers/AppleDart/AppleDartCore.c" \
    "$project_dir/drivers/AppleDart/AppleDartHandoffCore.c" \
    "$project_dir/drivers/AppleDart/AppleDartInheritedLookupCore.c" \
    "$project_dir/drivers/AppleDart/AppleDartT8110DomainCore.c" \
    "$project_dir/drivers/AppleDart/AppleDartT8110HandoffMmioCore.c" \
    "$project_dir/drivers/AppleRtkit/AppleAscCore.c" \
    "$project_dir/drivers/AppleRtkit/AppleRtkitCore.c" \
    "$project_dir/drivers/AppleRtkit/AppleRtkitRuntimeCore.c" \
    "$project_dir/drivers/AppleRtkit/AppleAfkCore.c" \
    "$project_dir/drivers/AppleRtkit/AppleAfkRuntimeCore.c" \
    "$project_dir/common/dcp/AppleDcpRtkitTransportCore.c" \
    "$project_dir/common/dcp/AppleDcpAfkTransportCore.c" \
    "$project_dir/common/dcp/AppleDcpServiceCore.c" \
    "$project_dir/common/dcp/AppleDcpIbootCore.c" \
    "$project_dir/common/dcp/AppleDcpIbootRuntimeCore.c" \
    "$project_dir/common/dcp/AppleDcpDptxCore.c" \
    "$project_dir/common/dcp/AppleDcpAvAudioCore.c"

KMDF_CLI_WARN_FLAGS=(/W3)
KMDF_CLI_EXTRA_INCLUDES=("$project_dir/drivers/AppleTypeC")
aurora_kmdf_build_cli dispext_ctl.exe "$driver/dispext_ctl.c" \
    "kernel32:CreateFileA,DeviceIoControl,CloseHandle,GetLastError,GetStdHandle,WriteFile,GetCommandLineA,ExitProcess,MultiByteToWideChar" \
    "user32:wvsprintfA" \
    "setupapi:SetupDiGetINFClassW,SetupDiCreateDeviceInfoList,SetupDiCreateDeviceInfoW,SetupDiSetDeviceRegistryPropertyW,SetupDiCallClassInstaller,SetupDiDestroyDeviceInfoList" \
    "newdev:UpdateDriverForPlugAndPlayDevicesW" \
    "ntdll:strcmp,atoi,wcslen"

aurora_kmdf_finish AppleDisplayExt "$out/AppleDisplayExt.sys" "$out/AppleDisplayExt.pdb" \
    "$out/AppleDisplayExt.inf" "$out/dispext_ctl.exe"
