#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Cross-compile the J414s SD host controller miniport (AppleSdHost.sys) on
# macOS.  Modeled on drivers/AppleSdhc/build-macos.sh; the differences are all
# consequences of this being an sdport.sys miniport rather than a WDM filter:
#
#   - it links $wdk_lib/sdport.lib and must import sdport.sys;
#   - it must NOT import WDFLDR.SYS.  sdport.sys itself imports only
#     ntoskrnl.exe and HAL.dll -- it is not a KMDF driver -- so a miniport that
#     dragged in the KMDF loader would be a KMDF client whose INX registers no
#     KmdfService, which is exactly the failure tests/test_kmdf_inf_binding.py
#     exists to prevent.
set -euo pipefail

driver=${0:A:h}
project_dir=${driver:h:h}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
compiler=${CLANG_CL:-/opt/homebrew/opt/llvm/bin/clang-cl}
linker=${LINKER:-/opt/homebrew/bin/lld-link}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
out=${OUT_DIR:-$project_dir/build/apple-sdhost}
shim=$out/wdk-clang-include
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
wdk_lib=$wdk/Lib/10.0.26100.0/km/ARM64

for required in "$compiler" "$linker" "$readobj" \
    "$wdk_include/km/wdm.h" "$wdk_include/km/ntddk.h" \
    "$wdk_include/km/sdport.h" \
    "$sdk_include/shared/ntdef.h" \
    "$wdk_lib/ntoskrnl.lib" "$wdk_lib/hal.lib" "$wdk_lib/sdport.lib"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

mkdir -p "$out" "$shim"
cp "$wdk_include/km/wdm.h" "$shim/wdm.h"
sed -i '' 's/\&##_variable/\&_variable/' "$shim/wdm.h"

typeset -a includes flags sources objects
includes=(
    /I "$shim"
    /I "$wdk_include/km/crt" /I "$wdk_include/km" /I "$wdk_include/shared"
    /I "$sdk_include/shared" /I "$sdk_include/ucrt" /I "$driver"
    /I "$project_dir/common/adt"
)
flags=(
    --target=aarch64-pc-windows-msvc /nologo /c /W4 /WX /kernel /GS-
    /guard:cf /Zl /clang:-Wno-unknown-pragmas
    /clang:-Wno-ignored-attributes /clang:-Wno-nonportable-include-path
    /clang:-Wno-ignored-pragma-intrinsic /clang:-Wno-pragma-pack
    /clang:-Wno-microsoft-enum-forward-reference /clang:-Wno-visibility
    /clang:-Wno-deprecated-declarations /clang:-Wno-microsoft-anon-tag
    /clang:-Wno-unused-but-set-variable /clang:-Wno-switch
    /clang:-Wno-extra-tokens /clang:-Wno-static-in-inline
    /clang:-Wno-zero-length-array
    /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE
    /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
)
sources=(
    "$driver/AppleSdHostAdmaCore.c"
    "$driver/AppleSdHostCore.c"
    "$driver/AppleSdHostDartCore.c"
    "$driver/AppleSdHostGliCore.c"
    "$driver/AppleSdHost.c"
)
objects=()
for source in $sources; do
    object=$out/${source:t:r}.obj
    "$compiler" $flags $includes "/Fo$object" -- "$source"
    objects+=("$object")
done

"$linker" /driver /machine:arm64 /subsystem:native,10.0 /osversion:10.0 \
    /stack:0x40000 /guard:cf /nodefaultlib /tsaware:no \
    /merge:memcmp_=.text /merge:memcpy_=.text /merge:memmove_=.text \
    /merge:memset_=.text /section:.text,ERP /section:.rdata,RP \
    /section:.data,RWP /section:.pdata,RP /entry:DriverEntry \
    /debug:full /timestamp:0 "/out:$out/AppleSdHost.sys" \
    "/pdb:$out/AppleSdHost.pdb" $objects \
    "$wdk_lib/ntoskrnl.lib" "$wdk_lib/hal.lib" "$wdk_lib/sdport.lib" \
    "$wdk_lib/libcntpr.lib" "$wdk_lib/bufferoverflowfastfailk.lib"

"$compiler" $flags $includes "/Fo$out/AppleSdHostFilter.obj" -- \
    "$driver/AppleSdHostFilter.c"
"$linker" /driver /machine:arm64 /subsystem:native,10.0 /osversion:10.0 \
    /stack:0x40000 /guard:cf /nodefaultlib /tsaware:no \
    /section:.text,ERP /section:.rdata,RP /section:.data,RWP \
    /section:.pdata,RP /entry:DriverEntry /debug:full /timestamp:0 \
    "/out:$out/AppleSdHostFilter.sys" "/pdb:$out/AppleSdHostFilter.pdb" \
    "$out/AppleSdHostFilter.obj" "$wdk_lib/ntoskrnl.lib" \
    "$wdk_lib/hal.lib" "$wdk_lib/libcntpr.lib" \
    "$wdk_lib/bufferoverflowfastfailk.lib"

sed 's/\$ARCH\$/arm64/g' "$driver/AppleSdHost.inx" > "$out/AppleSdHost.inf"

headers=$("$readobj" --file-headers --coff-imports "$out/AppleSdHost.sys")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* ]] || {
    print -u2 'AppleSdHost.sys is not ARM64'
    exit 3
}
[[ $headers == *"Name: ntoskrnl.exe"* ]] || {
    print -u2 'AppleSdHost.sys does not import ntoskrnl.exe'
    exit 3
}
# The whole design rests on being an sdport miniport.  If this import ever
# disappears the driver has silently become something else.
[[ $headers == *"Name: sdport.sys"* ]] || {
    print -u2 'AppleSdHost.sys does not import sdport.sys'
    exit 3
}
[[ $headers != *"Name: WDFLDR.SYS"* ]] || {
    print -u2 'AppleSdHost.sys unexpectedly imports WDFLDR.SYS'
    exit 3
}

filter_headers=$("$readobj" --file-headers --coff-imports \
    "$out/AppleSdHostFilter.sys")
[[ $filter_headers == *IMAGE_FILE_MACHINE_ARM64* ]] || {
    print -u2 'AppleSdHostFilter.sys is not ARM64'
    exit 3
}
[[ $filter_headers == *"Name: ntoskrnl.exe"* ]] || {
    print -u2 'AppleSdHostFilter.sys does not import ntoskrnl.exe'
    exit 3
}
[[ $filter_headers != *"Name: sdport.sys"* ]] || {
    print -u2 'AppleSdHostFilter.sys unexpectedly imports sdport.sys'
    exit 3
}

# The four sdport entry points the miniport cannot work without: register
# itself, read the aperture 32 bits at a time, complete a request, and stall.
python3 - "$out/AppleSdHost.sys" <<'PY'
import sys
data = open(sys.argv[1], "rb").read()
for symbol in (b"SdPortInitialize", b"SdPortReadRegisterUlong",
               b"SdPortCompleteRequest", b"SdPortWait",
               b"SdPortGetPciConfigSpace"):
    if data.find(symbol) < 0:
        raise SystemExit("missing import %s" % symbol.decode())
PY

# The access-width contract, checked against the BUILT IMAGE rather than the
# source.  A grep of the disassembly for symbol names does not work -- a linked
# driver has no symbol table, so such a grep reports zero for everything and
# passes unconditionally.  check-access-width.py resolves the import address
# table instead and counts real call sites.
python3 "$driver/check-access-width.py" "$out/AppleSdHost.sys"

shasum -a 256 "$out/AppleSdHost.sys" "$out/AppleSdHost.pdb" \
    "$out/AppleSdHostFilter.sys" "$out/AppleSdHostFilter.pdb" \
    "$out/AppleSdHost.inf" \
    > "$out/SHA256SUMS.txt"
print "AppleSdHost ARM64 miniport built at $out"
cat "$out/SHA256SUMS.txt"
