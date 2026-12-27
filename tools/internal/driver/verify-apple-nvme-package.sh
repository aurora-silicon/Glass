#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
stage=${1:-$project_dir/build/apple-nvme-stage}
package=$stage/package
manifest=$stage/SHA256SUMS.txt
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}

for required in "$manifest" "$package/AppleNvme.inf" \
    "$package/AppleNvme.sys" "$package/AppleNvme.cat"; do
    [[ -f $required ]] || {
        print -u2 "missing immutable AppleNvme package input: $required"
        exit 2
    }
done
[[ -n $signer && -x $signer ]] || {
    print -u2 'missing osslsigncode'
    exit 2
}
[[ -x $readobj ]] || {
    print -u2 "missing llvm-readobj: $readobj"
    exit 2
}
if find "$stage" -type f -iname '*.pfx' -print -quit | grep -q .; then
    print -u2 'refusing an AppleNvme stage containing a private-key PFX'
    exit 3
fi

(cd "$stage" && shasum -a 256 -c SHA256SUMS.txt >/dev/null)
for member in AppleNvme.inf AppleNvme.sys AppleNvme.cat; do
    grep -Eq "^[[:xdigit:]]{64}  ./package/$member$" "$manifest" || {
        print -u2 "SHA256SUMS.txt does not pin package/$member"
        exit 3
    }
done

inf=$package/AppleNvme.inf
build_mode=standard
if [[ -f $package/BUILD-MODE.txt ]]; then
    build_mode=$(awk -F= '$1 == "mode" { print $2 }' "$package/BUILD-MODE.txt")
fi
grep -Eiq '^[[:space:]]*CatalogFile[[:space:]]*=[[:space:]]*AppleNvme\.cat[[:space:]]*$' "$inf"
grep -Fq 'ACPI\NTAS2002' "$inf"
# J414s/T6020 hardware is SART v3 (live ADT sart-version 3), so the package
# must bind ACPI\NTAS2003.
#
# External-boot and read-only packages keep both SART services DEMAND start
# (3): making an unused miniport boot-critical previously caused a 0x7B on the
# external USB boot path.  The explicit internal-boot package is different:
# only the J414s SART3 service is BOOT_START (0), so winload can preload it
# before the internal NTFS system volume changes from Mu to Windows ownership.
# SART2 remains demand-start in every mode.
grep -Fq 'ACPI\NTAS2003' "$inf"
grep -Fq 'ACPI\NTAS2004' "$inf"
grep -Eiq '^[[:space:]]*ServiceBinary[[:space:]]*=[[:space:]]*%13%\\AppleNvme\.sys[[:space:]]*$' "$inf"
expected_sart2=3
expected_sart3=3
expected_sart4=3
if [[ $build_mode == internal-boot ]]; then
    expected_sart2=3
    expected_sart3=0
    expected_sart4=0
    if [[ -f $package/BUILD-MODE.txt ]]; then
        bm_s2=$(awk -F= '$1 == "sart2_start_type" { print $2 }' "$package/BUILD-MODE.txt")
        bm_s3=$(awk -F= '$1 == "sart3_start_type" { print $2 }' "$package/BUILD-MODE.txt")
        bm_s4=$(awk -F= '$1 == "sart4_start_type" { print $2 }' "$package/BUILD-MODE.txt")
        [[ -n $bm_s2 ]] && expected_sart2=$bm_s2
        [[ -n $bm_s3 ]] && expected_sart3=$bm_s3
        [[ -n $bm_s4 ]] && expected_sart4=$bm_s4
    fi
fi
for modern_service in AppleNvme_Sart2_Service AppleNvme_Sart3_Service AppleNvme_Sart4_Service; do
    service_body=$(awk -v section="[$modern_service]" '
        $0 == section { active = 1; next }
        /^\[/ && active { exit }
        active { print }
    ' "$inf")
    case $modern_service in
        AppleNvme_Sart2_Service) expected_start=$expected_sart2 ;;
        AppleNvme_Sart3_Service) expected_start=$expected_sart3 ;;
        AppleNvme_Sart4_Service) expected_start=$expected_sart4 ;;
    esac
    print -r -- "$service_body" | grep -Eiq \
        "^[[:space:]]*StartType[[:space:]]*=[[:space:]]*${expected_start}[[:space:]]*$" || {
        print -u2 "$modern_service has the wrong StartType for mode=$build_mode (expected $expected_start)"
        exit 3
    }
done

if [[ -f $package/BUILD-MODE.txt ]]; then
    case $build_mode in
        readonly-validation)
            python3 "$script_dir/verify-apple-nvme-readonly-build.py" \
                "$package" --llvm-readobj "$readobj" >/dev/null
            ;;
        standard)
            grep -Fxq 'require_read_only=0' "$package/BUILD-MODE.txt" || {
                print -u2 'standard AppleNvme package has inconsistent build mode'
                exit 3
            }
            ;;
        internal-boot)
            grep -Fxq 'require_read_only=0' "$package/BUILD-MODE.txt" &&
            grep -Fxq 'internal_boot=1' "$package/BUILD-MODE.txt" &&
            (grep -Eq '^sart[234]_start_type=0$' "$package/BUILD-MODE.txt" ||
             grep -Fxq 'boot_sart=none' "$package/BUILD-MODE.txt") || {
                print -u2 'internal-boot AppleNvme package has inconsistent build mode'
                exit 3
            }
            ;;
        *)
            print -u2 "invalid AppleNvme build mode: $build_mode"
            exit 3
            ;;
    esac
fi

headers=$($readobj --file-headers --coff-imports "$package/AppleNvme.sys")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* ]] || {
    print -u2 'AppleNvme.sys is not ARM64'
    exit 3
}
[[ $headers == *'Name: storport.sys'* ]] || {
    print -u2 'AppleNvme.sys does not import StorPort'
    exit 3
}
[[ $headers == *'Symbol: StorPortSynchronizeAccess'* ]] || {
    print -u2 'AppleNvme.sys lacks the ISR/poller synchronization import'
    exit 3
}

# The packaged binary must implement both modern SART generations.  The
# driver selects its programming model by comparing these exact literals
# against the INF DriverParameter, so a stale pre-SARTv3 build is provably
# missing the v3 literal and would bind ACPI\NTAS2003 on J414s only to fail
# in HwFindAdapter.
for profile_literal in 'profile=modern;sart=2' 'profile=modern;sart=3'; do
    grep -qa -- "$profile_literal" "$package/AppleNvme.sys" || {
        print -u2 "AppleNvme.sys is missing the $profile_literal SART profile"
        exit 3
    }
done

set +e
verify_output=$($signer verify -catalog "$package/AppleNvme.cat" \
    -in "$package/AppleNvme.sys" 2>&1)
set -e
print -r -- "$verify_output" | grep -Fq \
    'Subject: CN=Windows OEM Test Cert 2017 (TEST ONLY)'
print -r -- "$verify_output" | grep -Fq \
    "File is signed in catalog: $package/AppleNvme.cat"
current_digest=$(print -r -- "$verify_output" | awk \
    '/Current message digest/ { print $NF; exit }')
calculated_digest=$(print -r -- "$verify_output" | awk \
    '/Calculated message digest/ { print $NF; exit }')
[[ -n $current_digest && $current_digest == $calculated_digest ]] || {
    print -u2 'AppleNvme catalog member digest mismatch'
    exit 4
}

print 'AppleNvme immutable package: PASS'
shasum -a 256 "$package/AppleNvme.inf" \
    "$package/AppleNvme.sys" "$package/AppleNvme.cat"
