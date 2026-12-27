#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-compile AppleMesaBio.sys (j804 + stub + optional sep) and AppleMesaBioAdapter.dll.
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-mesa-bio
repo_root=${project_dir:h}
touchid=$repo_root/touchid
clang_bin=${CLANG:-${compiler:h}/clang}
mingw_sysroot=${MINGW_SYSROOT:-$asahi_root/deps/llvm-mingw-20261104/opt/aarch64-w64-mingw32}
KMDF_EXTRA_REQUIRED=(
    "$sdk_include/shared/winbio_ioctl.h"
    "$sdk_include/um/winbio_adapter.h"
)
KMDF_EXTRA_LIBS=("$wdk_lib/ksecdd.lib")
aurora_kmdf_prepare_shim

base_out=$out
build_driver() {
    local variant=$1 j804_enabled=$2 sep_enabled=$3
    out=$base_out/$variant
    mkdir -p "$out"
    KMDF_EXTRA_INCLUDES=()
    KMDF_EXTRA_CFLAGS=(
        "/DMESA_BIO_ENABLE_J804=$j804_enabled"
        "/DMESA_BIO_ENABLE_SEP=$sep_enabled"
        "-DTOUCHID_FREESTANDING=$sep_enabled"
    )
    local -a sources=(
        "$driver/AppleMesaBioCore.c"
        "$driver/AppleMesaBioStub.c"
        "$driver/AppleMesaBio.c"
    )
    if (( j804_enabled )); then
        sources+=(
            "$driver/AppleMesaBioJ804Proto.c"
            "$driver/AppleMesaBioJ804Xart.c"
            "$driver/AppleMesaBioJ804.c"
            "$driver/AppleMesaBioJ804Keystore.c"
            "$driver/AppleMesaBioSleepCore.c"
            "$driver/AppleMesaBioSleep.c"
        )
    fi
    if (( sep_enabled )); then
        KMDF_EXTRA_INCLUDES=(
            "$touchid/include" "$touchid/sep" "$touchid/sbio"
            "$touchid/xart" "$touchid/mesa"
        )
        sources+=(
            "$touchid/sep/sep_mailbox.c" "$touchid/sep/gt.c"
            "$touchid/sbio/sbio_client.c" "$touchid/xart/xart_client.c"
            "$driver/AppleMesaBioPlat.c" "$driver/AppleMesaBioSep.c"
        )
    fi
    aurora_kmdf_compile_and_link AppleMesaBio "${sources[@]}"
    aurora_kmdf_verify_sys "$out/AppleMesaBio.sys"
    print "  $variant: $out/AppleMesaBio.sys"
}

build_adapter() {
    local adapter=$driver/adapters adapter_out=$base_out/adapter
    local winbio_inc=$base_out/winbio-sdk-include dll_path=$adapter_out/AppleMesaBioAdapter.dll
    [[ -d $mingw_sysroot && -x $clang_bin ]] || {
        print -u2 "missing llvm-mingw sysroot ($mingw_sysroot) or clang ($clang_bin)"; exit 2
    }
    mkdir -p "$adapter_out" "$winbio_inc"
    cp "$sdk_include/shared/winbio_types.h" "$sdk_include/shared/winbio_ioctl.h" \
       "$sdk_include/shared/winbio_err.h" "$sdk_include/um/winbio_adapter.h" "$winbio_inc/"

    local -a um_flags=(
        --target=aarch64-w64-mingw32 "--sysroot=$mingw_sysroot"
        -std=c11 -O2 -Wall -Wextra -Werror
        -Wno-unknown-pragmas -Wno-pragma-pack -Wno-missing-braces
        -Wno-unused-parameter -Wno-microsoft-anon-tag -Wno-ignored-attributes
        -D_ARM64_ -DARM64 -D_WIN64 -DWIN32_LEAN_AND_MEAN
        -DNTDDI_VERSION=0x0A000010 -D_WIN32_WINNT=0x0A00
        -I "$adapter" -I "$driver" -isystem "$winbio_inc"
    )
    local -a ad_objs=()
    local source object
    for source in "$adapter/AdapterCommon.c" "$adapter/SensorAdapter.c" \
                  "$adapter/EngineAdapter.c" "$adapter/StorageAdapter.c" \
                  "$driver/AppleMesaBioCore.c"; do
        object=$adapter_out/${source:t:r}.o
        "$clang_bin" "${um_flags[@]}" -c "$source" -o "$object"
        ad_objs+=("$object")
    done

    local -a mingw_clang_res=(${mingw_sysroot:h}/lib/clang/*(/N))
    (( ${#mingw_clang_res} > 0 )) || {
        print -u2 "missing compiler-rt resource dir under ${mingw_sysroot:h}/lib/clang"; exit 2
    }
    "$clang_bin" --target=aarch64-w64-mingw32 "--sysroot=$mingw_sysroot" \
        -resource-dir="${mingw_clang_res[1]}" -rtlib=compiler-rt -unwindlib=none \
        -fuse-ld=lld -shared -Wl,--kill-at -Wl,--no-insert-timestamp \
        -Wl,-Xlink=-integritycheck "${ad_objs[@]}" "$adapter/AppleMesaBioAdapter.def" \
        -lkernel32 -o "$dll_path"

    local dll_info=$("$readobj" --file-headers --coff-exports "$dll_path")
    [[ $dll_info == *IMAGE_FILE_MACHINE_ARM64* && $dll_info == *IMAGE_DLL_CHARACTERISTICS_FORCE_INTEGRITY* ]] || {
        print -u2 "AppleMesaBioAdapter.dll missing ARM64 or FORCE_INTEGRITY"; exit 3
    }
    for exp in WbioQuerySensorInterface WbioQueryEngineInterface WbioQueryStorageInterface; do
        [[ $dll_info == *"Name: $exp"* ]] || {
            print -u2 "AppleMesaBioAdapter.dll missing export: $exp"; exit 3
        }
    done
    cp "$dll_path" "$base_out/AppleMesaBioAdapter.dll"
    print "  adapter: $dll_path (exports verified)"
}

print "AppleMesaBio ARM64 build"
build_driver j804 1 0
build_driver stub 0 0
typeset -a hash_files=("$base_out/j804/AppleMesaBio.sys" "$base_out/stub/AppleMesaBio.sys")
if [[ -d $touchid/sep ]]; then
    build_driver sep 0 1
    hash_files+=("$base_out/sep/AppleMesaBio.sys")
fi
build_adapter

out=$base_out
cp "$out/j804/AppleMesaBio.sys" "$out/AppleMesaBio.sys"
aurora_kmdf_stamp_inf "$driver/AppleMesaBio.inx" "$out/AppleMesaBio.inf"
hash_files+=("$out/AppleMesaBio.sys" "$out/AppleMesaBioAdapter.dll" "$out/AppleMesaBio.inf")
aurora_kmdf_finish AppleMesaBio "${hash_files[@]}"
