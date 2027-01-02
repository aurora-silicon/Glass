#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build and Authenticode-sign aurora-ensure-root-devnode.exe (ARM64 zero-CRT) on macOS.
set -euo pipefail

tool_dir=${0:A:h}
project_dir=${tool_dir:h:h}
asahi_root=${AURORA_ASAHI_WORKSPACE:-${project_dir:h}}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
certs=${CERTS_ROOT:-$wdk/tools/certificates}
compiler=${CLANG_CL:-/opt/homebrew/opt/llvm/bin/clang-cl}
linker=${LINKER:-$(command -v lld-link || echo /opt/homebrew/opt/lld/bin/lld-link)}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
dlltool=${LLVM_DLLTOOL:-/opt/homebrew/opt/llvm/bin/llvm-dlltool}
out=${OUT_DIR:-$project_dir/build/root-devnode-tool}
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0

for required in "$compiler" "$linker" "$readobj" "$dlltool" "$sdk_include/um/setupapi.h"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

mkdir -p "$out"

"$compiler" --target=aarch64-pc-windows-msvc /nologo /c /O2 /GS- /Zl /W4 /WX \
    /clang:-fno-builtin \
    /clang:-Wno-unknown-pragmas /clang:-Wno-ignored-attributes \
    /clang:-Wno-nonportable-include-path /clang:-Wno-pragma-pack \
    /clang:-Wno-microsoft-enum-forward-reference /clang:-Wno-unused-function \
    /D_ARM64_ /D_WIN64 /DUNICODE /D_UNICODE /D_WIN32_WINNT=0x0A00 \
    -imsvc "$sdk_include/um" -imsvc "$sdk_include/shared" -imsvc "$wdk_include/km/crt" \
    /I "$tool_dir" \
    "/Fo$out/ensure-root-devnode.obj" -- "$tool_dir/ensure-root-devnode.c"

cat > "$out/kernel32.def" <<'DEF'
LIBRARY kernel32.dll
EXPORTS
GetLastError
GetStdHandle
WriteFile
GetCommandLineW
GetFullPathNameW
GetFileAttributesW
WideCharToMultiByte
ExitProcess
DEF

cat > "$out/ntdll.def" <<'DEF'
LIBRARY ntdll.dll
EXPORTS
_vsnprintf
DEF

cat > "$out/setupapi.def" <<'DEF'
LIBRARY setupapi.dll
EXPORTS
SetupDiGetClassDevsW
SetupDiEnumDeviceInfo
SetupDiGetDeviceRegistryPropertyW
SetupDiGetINFClassW
SetupDiCreateDeviceInfoList
SetupDiCreateDeviceInfoW
SetupDiSetDeviceRegistryPropertyW
SetupDiCallClassInstaller
SetupDiDestroyDeviceInfoList
DEF

cat > "$out/newdev.def" <<'DEF'
LIBRARY newdev.dll
EXPORTS
UpdateDriverForPlugAndPlayDevicesW
DEF

"$dlltool" -m arm64 -d "$out/kernel32.def" -l "$out/kernel32.lib"
"$dlltool" -m arm64 -d "$out/ntdll.def" -l "$out/ntdll.lib"
"$dlltool" -m arm64 -d "$out/setupapi.def" -l "$out/setupapi.lib"
"$dlltool" -m arm64 -d "$out/newdev.def" -l "$out/newdev.lib"

"$linker" /machine:arm64 /subsystem:console /osversion:10.0 /nodefaultlib \
    /entry:mainCRTStartup /timestamp:0 /dynamicbase /nxcompat \
    "/out:$out/aurora-ensure-root-devnode.unsigned.exe" \
    "$out/ensure-root-devnode.obj" \
    "$out/kernel32.lib" "$out/ntdll.lib" "$out/setupapi.lib" "$out/newdev.lib"

rm -f "$out/aurora-ensure-root-devnode.exe"
if [[ -f "$certs/OEM_Test_Cert_2017.pfx" ]] && command -v osslsigncode >/dev/null 2>&1; then
    osslsigncode sign \
        -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" \
        -pass "" \
        -ac "$certs/OEM_Intermediate_Cert_2017.cer" \
        -h sha256 \
        -n "Aurora Silicon Root Devnode Installer" \
        -in "$out/aurora-ensure-root-devnode.unsigned.exe" \
        -out "$out/aurora-ensure-root-devnode.exe" >/dev/null
    rm -f "$out/aurora-ensure-root-devnode.unsigned.exe"
else
    mv "$out/aurora-ensure-root-devnode.unsigned.exe" "$out/aurora-ensure-root-devnode.exe"
fi

headers=$("$readobj" --file-headers --coff-imports "$out/aurora-ensure-root-devnode.exe")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* &&
   $headers == *"Name: setupapi.dll"* &&
   $headers == *"Name: newdev.dll"* ]] || {
    print -u2 "aurora-ensure-root-devnode.exe architecture or imports invalid"
    exit 3
}

shasum -a 256 "$out/aurora-ensure-root-devnode.exe" > "$out/SHA256SUMS.txt"
cat "$out/SHA256SUMS.txt"
