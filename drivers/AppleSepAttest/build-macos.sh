#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build AppleSepAttest.sys (KMDF 1.33, ARM64) + aurora-attest.exe.
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-sep-attest
KMDF_OPT_FLAGS=(/O2 /Z7)
KMDF_INTEGRITY_CHECK=1
KMDF_SIGN=optional
KMDF_SIGN_NAME="Aurora AppleSepAttest Driver"
KMDF_EXTRA_REQUIRED=("$wdk_lib/wdmsec.lib")
KMDF_EXTRA_LIBS=("$wdk_lib/wdmsec.lib")
KMDF_COPY_FILES=("$driver/AppleSepAttest.cdf")
KMDF_DEFER_FINISH=1

aurora_kmdf_build_driver AppleSepAttest "$driver/AppleSepAttest.inx" "$driver/AppleSepAttest.c"

aurora_kmdf_build_cli aurora-attest.exe "$driver/cli/aurora_attest.c" \
    "kernel32:CloseHandle,CreateFileW,DeviceIoControl,ExitProcess,GetCommandLineW,GetCurrentProcess,GetFirmwareEnvironmentVariableW,GetLastError,GetProcessHeap,GetStdHandle,HeapAlloc,HeapFree,WriteFile" \
    "advapi32:AdjustTokenPrivileges,LookupPrivilegeValueW,OpenProcessToken" \
    "bcrypt:BCryptGenRandom"

exe_headers=$("$readobj" --file-headers --coff-imports "$out/aurora-attest.exe")
[[ $exe_headers == *IMAGE_FILE_MACHINE_ARM64* ]] || {
    print -u2 "aurora-attest.exe architecture is invalid"; exit 4
}
python3 - "$exe_headers" <<'PY'
import re, sys
headers = sys.argv[1]
dlls = sorted({m.group(1).lower() for m in re.finditer(r"^\s*Name:\s*(\S+\.dll)\s*$", headers, re.M | re.I)})
allowed = {"kernel32.dll", "advapi32.dll", "bcrypt.dll"}
unexpected = [d for d in dlls if d not in allowed]
if not dlls or unexpected:
    sys.exit(f"aurora-attest.exe has forbidden or missing imports: dlls={dlls} unexpected={unexpected}")
print(f"aurora-attest.exe imports verified clean: {', '.join(dlls)}")
PY

aurora_kmdf_finish AppleSepAttest "$out/AppleSepAttest.sys" "$out/AppleSepAttest.pdb" \
    "$out/AppleSepAttest.inf" "$out/aurora-attest.exe"
