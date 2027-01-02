#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build and stage AppleDisplayExtIdd.dll (UMDF 2.33 / IddCx 1.10) for ARM64 Windows.
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-display-ext-idd
umdf_include=$wdk/Include/wdf/umdf/2.33
iddcx_include=$wdk_include/um/iddcx/1.10
umdf_lib=$wdk/Lib/wdf/umdf/ARM64/2.33
iddcx_lib=$wdk/Lib/10.0.26100.0/um/ARM64/iddcx/1.10
if [[ -n "${SDK_UM_LIB:-}" ]]; then
    sdk_lib=$SDK_UM_LIB
elif [[ -n "${SDK_LIB_ROOT:-}" ]]; then
    sdk_lib=$SDK_LIB_ROOT/um/arm64
elif [[ -d "$sdk/Lib/10.0.26100.0/um/arm64" ]]; then
    sdk_lib=$sdk/Lib/10.0.26100.0/um/arm64
elif [[ -d "$sdk/um/arm64" || -z $asahi_root ]]; then
    sdk_lib=$sdk/um/arm64
else
    # NuGet ships the ARM64 import libraries in their own package.
    sdk_lib=$asahi_root/build/deps/windows-sdk-cpp-arm64-26100.6584/package/c/um/arm64
fi

mkdir -p "$out" "$shim"
cp "$umdf_include/wdf.h" "$shim/wdf.h"
sed 's/\&##/\&/g' "$umdf_include/WudfWdm.h" > "$shim/WudfWdm.h"
python3 - "$iddcx_include/IddCx.h" "$shim/IddCx.h" <<'PY'
import re, sys
src = open(sys.argv[1], "r", errors="replace").read()
defs_struct = set(re.findall(r'(?m)^\s*struct\s+([A-Za-z_][A-Za-z0-9_]*)\s*(?:;|\r?\n\s*\{|\{)', src))
src = re.sub(r'(?m)^(\s*enum\s+[A-Za-z_][A-Za-z0-9_]*)\s*:\s*[A-Za-z0-9_]+', r'\1', src)
defs_enum = set(re.findall(r'(?m)^\s*enum\s+([A-Za-z_][A-Za-z0-9_]*)\s*(?:;|\r?\n\s*\{|\{)', src))
fwd = [f"typedef struct {t} {t};" for t in sorted(defs_struct)] + \
      [f"typedef enum {t} {t};" for t in sorted(defs_enum)]
m = re.search(r'(?m)^WDF_EXTERN_C_START\s*$', src)
if m:
    ins = m.end()
    src = src[:ins] + "\n#ifndef __cplusplus\n" + "\n".join(fwd) + "\n#endif\n" + src[ins:]
open(sys.argv[2], "w").write(src)
PY

"$compiler" --target=aarch64-pc-windows-msvc /nologo /c /O2 /Z7 /W3 /GS- /guard:cf /Zl \
    /D_ARM64_ /DARM64 /D_WIN64 /DUMDF_VERSION_MAJOR=2 /DUMDF_VERSION_MINOR=33 \
    /DIDDCX_VERSION_MAJOR=1 /DIDDCX_VERSION_MINOR=10 \
    /I "$shim" /I "$umdf_include" /I "$iddcx_include" /I "$wdk_include/um" /I "$wdk_include/shared" \
    /I "$sdk_include/um" /I "$sdk_include/shared" /I "$wdk_include/km/crt" \
    /I "$driver" /I "$project_dir/drivers/AppleDisplayExt" \
    "/Fo$out/AppleDisplayExtIdd.obj" -- "$driver/AppleDisplayExtIdd.c"

typeset -a implibs=()
for spec in \
    "kernel32:AcquireSRWLockExclusive,AcquireSRWLockShared,CancelIoEx,CancelSynchronousIo,CloseHandle,CreateEventW,CreateFileA,CreateThread,DeviceIoControl,FreeLibrary,GetCurrentThread,GetLastError,GetOverlappedResult,GetProcAddress,GetProcessHeap,GetTickCount64,HeapAlloc,HeapFree,LoadLibraryA,ReleaseSRWLockExclusive,ReleaseSRWLockShared,ResetEvent,SetEvent,SetThreadPriority,WaitForMultipleObjects,WaitForSingleObject" \
    "cfgmgr32:CM_Register_Notification,CM_Unregister_Notification" \
    "d3d11:D3D11CreateDevice" \
    "dxgi:CreateDXGIFactory1" \
    "ntdll:DbgPrintEx"
do
    dll=${spec%%:*}
    syms_csv=${spec#*:}
    { print "LIBRARY ${dll}.dll"; print "EXPORTS"; print -l ${(s:,:)syms_csv}; } > "$out/idd_${dll}.def"
    "$dlltool" -m arm64 -d "$out/idd_${dll}.def" -l "$out/idd_${dll}.lib"
    implibs+=("$out/idd_${dll}.lib")
done

"$linker" /nologo /machine:ARM64 /dll /subsystem:windows,6.0 /entry:DllMain /nodefaultlib /debug \
    /align:0x1000 /nxcompat /dynamicbase /highentropyva /guard:cf \
    /merge:_guard_check_icall_=.rdata /merge:_guard_dispatch_icall_=.rdata \
    /section:.data,RW \
    /libpath:"$sdk_lib" /libpath:"$wdk/Lib/10.0.26100.0/um/ARM64" \
    "/out:$out/AppleDisplayExtIdd.dll" "$out/AppleDisplayExtIdd.obj" \
    "$umdf_lib/WdfDriverStubUm.lib" "$iddcx_lib/iddcxstub.lib" "$sdk_lib/Uuid.Lib" \
    "$sdk_lib/BufferOverflowU.lib" \
    "${implibs[@]}"
aurora_kmdf_stamp_inf "$driver/AppleDisplayExtIdd.inx" "$out/AppleDisplayExtIdd.inf"
