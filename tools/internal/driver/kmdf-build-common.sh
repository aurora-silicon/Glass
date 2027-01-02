# SPDX-License-Identifier: MIT
# Shared macOS ARM64 cross-build helpers for Aurora Silicon Windows drivers.
# Sourced by drivers/*/build-macos.sh and tools/internal/driver/build-*-macos.sh.

aurora_kmdf_init() {
    driver=${1:A}
    local out_slug=$2
    project_dir=${AURORA_REPO_ROOT:-${driver:h:h}}
    asahi_root=${AURORA_ASAHI_WORKSPACE:-${ASI_ASAHI_WORKSPACE:-${NTASI_ASAHI_WORKSPACE:-}}}
    if [[ -n ${WDK_ROOT:-} ]]; then
        wdk=$WDK_ROOT
    elif [[ -n $asahi_root ]]; then
        wdk=$asahi_root/build/deps/wdk-arm64-26100.6584/package/c
    else
        print -u2 "error: set AURORA_ASAHI_WORKSPACE (or WDK_ROOT and SDK_ROOT)"
        exit 2
    fi
    if [[ -n ${SDK_ROOT:-} ]]; then
        sdk=$SDK_ROOT
    elif [[ -n $asahi_root ]]; then
        sdk=$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c
    else
        print -u2 "error: set AURORA_ASAHI_WORKSPACE (or WDK_ROOT and SDK_ROOT)"
        exit 2
    fi
    certs=${CERTS_ROOT:-$wdk/tools/certificates}
    compiler=${CLANG_CL:-$([[ -x /opt/homebrew/opt/llvm/bin/clang-cl ]] && echo /opt/homebrew/opt/llvm/bin/clang-cl || command -v clang-cl || echo /opt/homebrew/opt/llvm/bin/clang-cl)}
    linker=${LINKER:-$(command -v lld-link || ([[ -x /opt/homebrew/bin/lld-link ]] && echo /opt/homebrew/bin/lld-link) || echo /opt/homebrew/opt/lld/bin/lld-link)}
    readobj=${LLVM_READOBJ:-$([[ -x /opt/homebrew/opt/llvm/bin/llvm-readobj ]] && echo /opt/homebrew/opt/llvm/bin/llvm-readobj || command -v llvm-readobj || echo /opt/homebrew/opt/llvm/bin/llvm-readobj)}
    dlltool=${LLVM_DLLTOOL:-$([[ -x /opt/homebrew/opt/llvm/bin/llvm-dlltool ]] && echo /opt/homebrew/opt/llvm/bin/llvm-dlltool || command -v llvm-dlltool || echo /opt/homebrew/opt/llvm/bin/llvm-dlltool)}
    out=${OUT_DIR:-$project_dir/build/$out_slug}
    shim=$out/wdk-clang-include
    wdk_include=$wdk/Include/10.0.26100.0
    sdk_include=$sdk/Include/10.0.26100.0
    wdf_include=$wdk/Include/wdf/kmdf/1.33
    acx_include=$wdk_include/km/acx/km/1.1
    wdk_lib=$wdk/Lib/10.0.26100.0/km/ARM64
    wdf_lib=$wdk/Lib/wdf/kmdf/ARM64/1.33
    acx_lib=$wdk_lib/acx/km/1.1

    KMDF_MODEL=kmdf
    KMDF_VERSION_MAJOR=1
    KMDF_VERSION_MINOR=33
    KMDF_ENTRY=
    KMDF_GS_FLAG=/GS-
    KMDF_GUARD_CF=/guard:cf
    KMDF_GEN_REGS_ONLY=1
    KMDF_INTEGRITY_CHECK=0
    KMDF_SIGN=none
    KMDF_SIGN_NAME=
    KMDF_DRIVERVER_PREFIX=
    KMDF_DEFER_FINISH=0
    # Keep optimization and debug info opt-in, as in the individual builds.
    typeset -ga KMDF_OPT_FLAGS=()
    typeset -ga KMDF_WARN_FLAGS=(/W4 /WX)
    typeset -ga KMDF_CLI_WARN_FLAGS=(/W4 /WX)
    typeset -ga KMDF_CLI_EXTRA_INCLUDES=()
    typeset -ga KMDF_EXTRA_REQUIRED=()
    typeset -ga KMDF_EXTRA_INCLUDES=()
    typeset -ga KMDF_EXTRA_CFLAGS=()
    typeset -ga KMDF_EXTRA_LDFLAGS=()
    typeset -ga KMDF_EXTRA_LIBS=()
    typeset -ga KMDF_REQUIRE_IMPORTS=()
    typeset -ga KMDF_FORBID_IMPORTS=()
    typeset -ga KMDF_COPY_FILES=()
    typeset -ga KMDF_EXTRA_HASH_FILES=()
    typeset -ga includes=() flags=() objects=()
    sys_headers=
}

aurora_kmdf_prepare_shim() {
    local -a req=("$compiler" "$linker" "$readobj" "$wdk_include/km/wdm.h" "$wdk_lib/ntoskrnl.lib")
    if [[ $KMDF_MODEL == kmdf || $KMDF_MODEL == acx ]]; then
        req+=("$wdf_lib/wdfdriverentry.lib" "$wdf_lib/wdfldr.lib")
    fi
    if [[ $KMDF_MODEL == acx ]]; then
        req+=("$acx_lib/acxstub.lib" "$acx_include/acx.h")
    fi
    req+=("${KMDF_EXTRA_REQUIRED[@]}")
    local required
    for required in "${req[@]}"; do
        [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
    done
    mkdir -p "$out" "$shim"
    sed 's/\&##_variable/\&_variable/' "$wdk_include/km/wdm.h" > "$shim/wdm.h"
}

aurora_kmdf_setup_compile_args() {
    includes=(/I "$shim")
    if [[ $KMDF_MODEL == kmdf || $KMDF_MODEL == acx ]]; then
        includes+=(/I "$wdf_include")
    fi
    if [[ $KMDF_MODEL == acx ]]; then
        includes+=(/I "$acx_include")
    fi
    includes+=(
        /I "$wdk_include/km/crt" /I "$wdk_include/km" /I "$wdk_include/shared"
        /I "$sdk_include/shared" /I "$sdk_include/ucrt" /I "$driver"
    )
    local inc
    for inc in "${KMDF_EXTRA_INCLUDES[@]}"; do
        includes+=(/I "$inc")
    done

    flags=(
        --target=aarch64-pc-windows-msvc /nologo /c
        "${KMDF_OPT_FLAGS[@]}" "${KMDF_WARN_FLAGS[@]}" /kernel "$KMDF_GS_FLAG"
    )
    [[ -n $KMDF_GUARD_CF ]] && flags+=("$KMDF_GUARD_CF")
    flags+=(/Zl)
    (( KMDF_GEN_REGS_ONLY )) && flags+=(/clang:-mgeneral-regs-only)
    # Device memory refuses unaligned accesses (bug check 0x7E, 0x80000002).
    # Clang joins byte reads into a wider one, since 23.1.7 without /O2 too.
    flags+=(/clang:-mstrict-align)
    flags+=(
        /clang:-Wno-unknown-pragmas
        /clang:-Wno-ignored-attributes /clang:-Wno-nonportable-include-path
        /clang:-Wno-ignored-pragma-intrinsic /clang:-Wno-pragma-pack
        /clang:-Wno-microsoft-enum-forward-reference /clang:-Wno-visibility
        /clang:-Wno-deprecated-declarations /clang:-Wno-microsoft-anon-tag
        /clang:-Wno-unused-but-set-variable /clang:-Wno-switch
        /clang:-Wno-extra-tokens /clang:-Wno-static-in-inline
        /clang:-Wno-unused-function /clang:-Wno-microsoft-include
        /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE /DPOOL_NX_OPTIN=1
        /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
    )
    if [[ $KMDF_MODEL == kmdf || $KMDF_MODEL == acx ]]; then
        flags+=(/DKMDF_VERSION_MAJOR=$KMDF_VERSION_MAJOR /DKMDF_VERSION_MINOR=$KMDF_VERSION_MINOR)
    fi
    if [[ $KMDF_MODEL == acx ]]; then
        flags+=(/DACX_VERSION_MAJOR=1 /DACX_VERSION_MINOR=1)
    fi
    flags+=("${KMDF_EXTRA_CFLAGS[@]}")
}

aurora_kmdf_compile_and_link() {
    local name=$1
    shift
    local link_out=$out/$name.sys
    case $KMDF_SIGN in
        none) ;;
        required|optional)
            # A failed rebuild must not leave a previous package looking current.
            rm -f "$out/$name.sys" "$out/$name.unsigned.sys" "$out/SHA256SUMS.txt"
            if [[ -f "$certs/OEM_Test_Cert_2017.pfx" ]] && command -v osslsigncode >/dev/null 2>&1; then
                link_out=$out/$name.unsigned.sys
                KMDF_EXTRA_REQUIRED+=("$certs/OEM_Intermediate_Cert_2017.cer")
            elif [[ $KMDF_SIGN == required ]]; then
                print -u2 "$name requires osslsigncode and OEM_Test_Cert_2017.pfx for test signing"
                exit 2
            else
                print -u2 "warning: building $name unsigned without a test certificate or osslsigncode"
            fi
            ;;
        *) print -u2 "invalid KMDF_SIGN setting: $KMDF_SIGN"; exit 2 ;;
    esac
    aurora_kmdf_prepare_shim
    aurora_kmdf_setup_compile_args

    objects=()
    local source object
    for source in "$@"; do
        object=$out/${source:t:r}.obj
        "$compiler" "${flags[@]}" "${includes[@]}" "/Fo$object" -- "$source"
        objects+=("$object")
    done

    local entry=$KMDF_ENTRY
    if [[ -z $entry ]]; then
        [[ $KMDF_MODEL == wdm ]] && entry=DriverEntry || entry=FxDriverEntry
    fi

    local -a ldflags=(
        /driver /machine:arm64 /subsystem:native,10.0 /osversion:10.0
        /align:0x1000 /nxcompat /dynamicbase /highentropyva
        /stack:0x40000 /guard:cf /nodefaultlib /tsaware:no
        /merge:memcmp_=.text /merge:memcpy_=.text /merge:memmove_=.text
        /merge:memset_=.text /merge:strlen_=.text
        /merge:_guard_check_icall_=.rdata /merge:_guard_dispatch_icall_=.rdata
        /section:.text,ERP /section:.rdata,RP /section:.data,RWP /section:.pdata,RP
        "/entry:$entry" /debug:full /timestamp:0
    )
    (( KMDF_INTEGRITY_CHECK )) && ldflags+=(/integritycheck)
    ldflags+=("${KMDF_EXTRA_LDFLAGS[@]}")

    local -a libs=("${KMDF_EXTRA_LIBS[@]}")
    [[ $KMDF_MODEL == acx ]] && libs+=("$acx_lib/acxstub.lib")
    if [[ $KMDF_MODEL == kmdf || $KMDF_MODEL == acx ]]; then
        libs+=("$wdf_lib/wdfdriverentry.lib" "$wdf_lib/wdfldr.lib")
    fi
    libs+=("$wdk_lib/ntoskrnl.lib" "$wdk_lib/hal.lib" "$wdk_lib/libcntpr.lib")
    [[ $KMDF_MODEL == acx ]] && libs+=("$wdk_lib/ksguid.lib")
    libs+=("$wdk_lib/bufferoverflowfastfailk.lib")

    "$linker" "${ldflags[@]}" "/out:$link_out" "/pdb:$out/$name.pdb" "${objects[@]}" "${libs[@]}"

    if [[ $link_out != "$out/$name.sys" ]]; then
        if ! osslsigncode sign \
            -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" \
            -pass "" \
            -ac "$certs/OEM_Intermediate_Cert_2017.cer" \
            -h sha256 \
            -n "${KMDF_SIGN_NAME:-Aurora $name Driver}" \
            -in "$link_out" \
            -out "$out/$name.sys"; then
            rm -f "$out/$name.sys" "$link_out"
            exit 2
        fi
        rm -f "$link_out"
    fi
}

aurora_kmdf_verify_sys() {
    local sys_path=$1
    sys_headers=$("$readobj" --file-headers --coff-imports "$sys_path")
    [[ $sys_headers == *IMAGE_FILE_MACHINE_ARM64* ]] || {
        print -u2 "${sys_path:t} is not ARM64"; exit 3
    }
    [[ $sys_headers != *IMAGE_DLL_CHARACTERISTICS_TERMINAL_SERVER_AWARE* ]] || {
        print -u2 "${sys_path:t} is terminal-server aware"; exit 3
    }
    if [[ $KMDF_MODEL == kmdf || $KMDF_MODEL == acx ]]; then
        [[ $sys_headers == *"Name: WDFLDR.SYS"* ]] || {
            print -u2 "${sys_path:t} does not import WDFLDR.SYS"; exit 3
        }
    fi
    local imp
    for imp in "${KMDF_REQUIRE_IMPORTS[@]}"; do
        [[ $sys_headers == *"$imp"* ]] || {
            print -u2 "${sys_path:t} missing required import: $imp"; exit 3
        }
    done
    for imp in "${KMDF_FORBID_IMPORTS[@]}"; do
        [[ $sys_headers != *"$imp"* ]] || {
            print -u2 "${sys_path:t} unexpectedly imports: $imp"; exit 3
        }
    done
}

aurora_kmdf_stamp_inf() {
    local inx_path=$1
    local inf_path=${2:-$out/${inx_path:t:r}.inf}
    if [[ -n $KMDF_DRIVERVER_PREFIX ]]; then
        local driver_date epoch_2026 epoch_days minute_of_day driver_ver
        driver_date=$(date -u +%m/%d/%Y)
        epoch_2026=$(date -u -j -f %Y-%m-%d 2026-01-01 +%s 2>/dev/null || date -u -d 2026-01-01 +%s)
        epoch_days=$(( ( $(date -u +%s) - epoch_2026 ) / 86400 ))
        minute_of_day=$(( 10#$(date -u +%H) * 60 + 10#$(date -u +%M) ))
        driver_ver="${driver_date},${KMDF_DRIVERVER_PREFIX}.${epoch_days}.${minute_of_day}"
        (( epoch_days >= 0 && epoch_days <= 65535 && minute_of_day <= 65535 )) || {
            print -u2 "generated DriverVer is out of range: $driver_ver"; exit 3
        }
        sed -e 's/\$ARCH\$/arm64/g' -e "s|[\$]DRIVERVER[\$]|$driver_ver|g" "$inx_path" > "$inf_path"
        grep -qE '^DriverVer[[:space:]]*=[[:space:]]*[0-9]' "$inf_path" || {
            print -u2 "DriverVer substitution failed in ${inf_path:t}"; exit 3
        }
    else
        sed 's/\$ARCH\$/arm64/g' "$inx_path" > "$inf_path"
    fi
    if grep -qE '\$[A-Za-z][A-Za-z0-9_]*\$' "$inf_path"; then
        print -u2 "${inf_path:t} contains unresolved stamp variables"; exit 3
    fi
}

aurora_kmdf_build_cli() {
    local exe_name=$1 src=$2
    shift 2
    [[ -e $dlltool ]] || { print -u2 "missing dependency: $dlltool"; exit 2; }
    local obj=$out/${src:t:r}.obj
    local -a cli_inc=(-imsvc "$sdk_include/um" -imsvc "$sdk_include/shared" -imsvc "$wdk_include/km/crt" /I "$driver")
    local inc
    for inc in "${KMDF_CLI_EXTRA_INCLUDES[@]}"; do
        cli_inc+=(/I "$inc")
    done
    "$compiler" --target=aarch64-pc-windows-msvc /nologo /c /O2 /GS- /Zl \
        "${KMDF_CLI_WARN_FLAGS[@]}" /clang:-fno-builtin \
        /clang:-Wno-unknown-pragmas /clang:-Wno-ignored-attributes \
        /clang:-Wno-nonportable-include-path /clang:-Wno-pragma-pack \
        /clang:-Wno-microsoft-enum-forward-reference /clang:-Wno-unused-function \
        /clang:-Wno-ignored-pragma-intrinsic /clang:-Wno-microsoft-anon-tag \
        /clang:-Wno-visibility /clang:-Wno-deprecated-declarations \
        /D_ARM64_ /DARM64 /D_WIN64 /D_WIN32_WINNT=0x0A00 \
        "${cli_inc[@]}" "/Fo$obj" -- "$src"

    local -a implibs=()
    local spec dll syms_csv def_file lib_file
    for spec in "$@"; do
        dll=${spec%%:*}
        syms_csv=${spec#*:}
        def_file=$out/cli_${dll}.def
        lib_file=$out/cli_${dll}.lib
        {
            print "LIBRARY ${dll}.dll"
            print "EXPORTS"
            print -l ${(s:,:)syms_csv}
        } > "$def_file"
        "$dlltool" -m arm64 -d "$def_file" -l "$lib_file"
        implibs+=("$lib_file")
    done
    "$linker" /machine:arm64 /subsystem:console /osversion:10.0 /nodefaultlib \
        /entry:mainCRTStartup /timestamp:0 /dynamicbase /nxcompat \
        "/out:$out/$exe_name" "$obj" "${implibs[@]}"
}

aurora_kmdf_finish() {
    local label=$1
    shift
    shasum -a 256 "$@" > "$out/SHA256SUMS.txt"
    print "$label ARM64 package built at $out"
    cat "$out/SHA256SUMS.txt"
}

aurora_kmdf_build_driver() {
    local name=$1 inx=$2
    shift 2
    aurora_kmdf_compile_and_link "$name" "$@"
    aurora_kmdf_verify_sys "$out/$name.sys"
    local -a hashes=("$out/$name.sys" "$out/$name.pdb")
    if [[ $inx != - ]]; then
        aurora_kmdf_stamp_inf "$inx" "$out/$name.inf"
        hashes+=("$out/$name.inf")
    fi
    local f
    for f in "${KMDF_COPY_FILES[@]}"; do
        cp "$f" "$out/${f:t}"
        hashes+=("$out/${f:t}")
    done
    hashes+=("${KMDF_EXTRA_HASH_FILES[@]}")
    (( KMDF_DEFER_FINISH )) || aurora_kmdf_finish "$name" "${hashes[@]}"
}
