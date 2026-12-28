#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
stage=${STAGE_DIR:-$project_dir/build/apple-nvme-stage}
image=${STAGE_IMAGE:-$project_dir/build/apple-nvme-stage.dmg}
package=${APPLE_NVME_PACKAGE_DIR:-${OUT_DIR:-$project_dir/build/apple-nvme}}
wdk_bin=$wdk/bin/10.0.26100.0
sdk_bin=$sdk/bin/10.0.26100.0
certs=$wdk/tools/certificates
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}

"$script_dir/build-apple-nvme-macos.sh"

typeset -a required
required=(
    "$package/AppleNvme.sys"
    "$package/AppleNvme.pdb"
    "$package/AppleNvme.inf"
    "$package/BUILD-MODE.txt"
    "$wdk/tools/10.0.26100.0/ARM64/infverif.exe"
    "$sdk_bin/arm64/signtool.exe"
    "$sdk_bin/arm64/makecat.exe"
    "$certs/OEM_Root_CA_2017.cer"
    "$certs/OEM_Intermediate_Cert_2017.cer"
    "$certs/OEM_Test_Cert_2017.cer"
    "$certs/OEM_Test_Cert_2017.pfx"
    "$project_dir/integration/qemu/nvme/install-apple-nvme.cmd"
    "$project_dir/integration/qemu/nvme/install-apple-nvme-offline.cmd"
    "$project_dir/integration/qemu/nvme/prepare-apple-nvme-internal-boot.cmd"
    "$project_dir/integration/qemu/nvme/set-qualified-ans-bcd.ps1"
    "$project_dir/integration/qemu/nvme/make-apple-nvme-catalog.cmd"
    "$project_dir/integration/qemu/nvme/validate-apple-nvme-hardware.cmd"
    "$project_dir/integration/qemu/nvme/AppleNvme.cdf"
)
for input in $required; do
    [[ -f $input ]] || { print -u2 "missing staging input: $input"; exit 2; }
done

[[ -n $signer && -x $signer ]] || {
    print -u2 "missing osslsigncode; set OSSLSIGNCODE to its executable"
    exit 2
}

# Setup's ARM64 WinPE image does not include certutil and cannot initialize the
# WDK SignTool dependency set. Embed the test signature on the host so WinPE
# only has to validate the INF and stage the package with DISM.
sign_dir=$(mktemp -d "${TMPDIR:-/tmp}/ntasi-apple-nvme-sign.XXXXXX")
signed_sys=$sign_dir/AppleNvme.sys
"$signer" sign \
    -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" \
    -pass '' -ac "$certs/OEM_Intermediate_Cert_2017.cer" \
    -h sha256 -n 'Aurora Silicon Apple ANS NVMe miniport' \
    -in "$package/AppleNvme.sys" -out "$signed_sys"
mv "$signed_sys" "$package/AppleNvme.sys"
rmdir "$sign_dir"

mkdir -p "$stage/package" "$stage/tools" "$stage/certs" "$stage/makecat"
rm -f "$stage/package/AppleNvme.cat" \
    "$stage/package/BUILD-MODE.txt" \
    "$stage/package/READONLY-PREFLIGHT.json" \
    "$stage/certs/OEM_HAL_Extension_Test_Cert_2017.cer" \
    "$stage/certs/OEM_HAL_Extension_Test_Cert_2017.pfx" \
    "$stage/certs/OEM_Test_Cert_2017.pfx" \
    "$stage/tools/Inf2Cat.exe" \
    "$stage/tools/DRIVERS.dll" \
    "$stage/tools/Microsoft.UniversalStore.HardwareWorkflow.Cabinets.dll" \
    "$stage/tools/Microsoft.UniversalStore.HardwareWorkflow.Catalogs.dll" \
    "$stage/tools/Microsoft.UniversalStore.HardwareWorkflow.InfReader.dll" \
    "$stage/tools/Microsoft.UniversalStore.HardwareWorkflow.SubmissionBuilder.dll" \
    "$stage/tools/WindowsPrefast.dll" \
    "$stage/tools/WindowsProtectedFiles.xml" \
    "$stage/tools/makecat.exe"
cp -f "$package/AppleNvme.sys" "$package/AppleNvme.pdb" \
    "$package/AppleNvme.inf" "$package/BUILD-MODE.txt" "$stage/package/"
cp -f "$project_dir/integration/qemu/nvme/AppleNvme.cdf" \
    "$stage/package/"
cp -f "$project_dir/integration/qemu/nvme/install-apple-nvme.cmd" \
    "$project_dir/integration/qemu/nvme/install-apple-nvme-offline.cmd" \
    "$project_dir/integration/qemu/nvme/prepare-apple-nvme-internal-boot.cmd" \
    "$project_dir/integration/qemu/nvme/set-qualified-ans-bcd.ps1" \
    "$project_dir/integration/qemu/nvme/make-apple-nvme-catalog.cmd" \
    "$project_dir/integration/qemu/nvme/validate-apple-nvme-hardware.cmd" \
    "$stage/"
build_mode=$(awk -F= '$1 == "mode" { print $2 }' "$package/BUILD-MODE.txt")
[[ $build_mode == standard || $build_mode == readonly-validation || \
   $build_mode == internal-boot ]] || {
    print -u2 "invalid AppleNvme build mode: $build_mode"
    exit 3
}
print "NT-for-ASi Apple ANS/NVMe package stage v1 mode=$build_mode" \
    > "$stage/NTASI-APPLE-NVME-STAGE.TAG"

if [[ $build_mode == readonly-validation ]]; then
    python3 "$script_dir/verify-apple-nvme-readonly-build.py" \
        "$stage/package" \
        --json-out "$stage/package/READONLY-PREFLIGHT.json" >/dev/null
fi
if [[ $build_mode == internal-boot ]]; then
    grep -Fxq 'internal_boot=1' "$package/BUILD-MODE.txt" || {
        print -u2 'internal-boot package is missing its ownership marker'
        exit 3
    }
    grep -Eq '^sart[234]_start_type=0$' "$package/BUILD-MODE.txt" ||
        grep -Fxq 'boot_sart=none' "$package/BUILD-MODE.txt" || {
        print -u2 'internal-boot package does not declare a valid SART boot_start configuration'
        exit 3
    }
fi

cp -f "$certs/OEM_Root_CA_2017.cer" \
    "$certs/OEM_Intermediate_Cert_2017.cer" \
    "$certs/OEM_Test_Cert_2017.cer" "$stage/certs/"

# InfVerif and SignTool are native ARM64 guest tools. The private signing key
# stays on the build host; deployment media contains only public certificates
# and the already-signed SYS/catalog pair.
cp -f "$wdk/tools/10.0.26100.0/ARM64/infverif.exe" "$stage/tools/"
# Keep MakeCat away from SignTool's private wintrust.dll; otherwise the loader
# shadows WinPE's system WinTrust and MakeCat fails with STATUS_DLL_INIT_FAILED.
cp -f "$sdk_bin/arm64/makecat.exe" "$stage/makecat/"
cp -f "$sdk_bin/arm64/signtool.exe" \
    "$sdk_bin/arm64/signtool.exe.manifest" \
    "$sdk_bin/arm64/appxpackaging.dll" \
    "$sdk_bin/arm64/appxsip.dll" \
    "$sdk_bin/arm64/mssign32.dll" \
    "$sdk_bin/arm64/opcservices.dll" \
    "$sdk_bin/arm64/wintrust.dll" \
    "$sdk_bin/arm64/wintrust.dll.ini" "$stage/tools/"
for manifest in \
    Microsoft.Windows.Build.Appx.AppxPackaging.dll.manifest \
    Microsoft.Windows.Build.Appx.AppxSip.dll.manifest \
    Microsoft.Windows.Build.Appx.OpcServices.dll.manifest \
    Microsoft.Windows.Build.Signing.mssign32.dll.manifest \
    Microsoft.Windows.Build.Signing.wintrust.dll.manifest; do
    cp -f "$sdk_bin/arm64/$manifest" "$stage/tools/"
done

find "$stage" -name .DS_Store -delete

(cd "$stage" && find . -type f ! -name SHA256SUMS.txt -print0 | sort -z | \
    xargs -0 shasum -a 256) > "$stage/SHA256SUMS.txt"

hdiutil create -size 128m -fs MS-DOS -volname NTASI_NVME \
    -layout NONE -ov "$image" >/dev/null
[[ -f $image ]] || { print -u2 "stage image was not created: $image"; exit 3; }
attach_output=$(hdiutil attach -nomount "$image") || {
    print -u2 "failed to attach stage image: $image"
    exit 3
}
device=$(print -r -- "$attach_output" | awk 'NR == 1 { print $1 }')
[[ -n $device ]] || { print -u2 "failed to attach stage image"; exit 3; }
mounted=0
cleanup() {
    if (( mounted )); then
        diskutil unmountDisk "$device" >/dev/null 2>&1 || true
    fi
    diskutil eject "$device" >/dev/null 2>&1 || true
}
trap cleanup EXIT HUP INT TERM
diskutil mount "$device" >/dev/null
mounted=1
mount_point=$(diskutil info "$device" | awk -F: \
    '/Mount Point/ { sub(/^[[:space:]]+/, "", $2); print $2 }')
[[ -d $mount_point ]] || { print -u2 "stage image did not mount"; exit 3; }
COPYFILE_DISABLE=1 cp -R "$stage/." "$mount_point/"
/usr/sbin/dot_clean -m "$mount_point"
sync
diskutil unmountDisk "$device" >/dev/null
mounted=0
diskutil eject "$device" >/dev/null
trap - EXIT HUP INT TERM

print "AppleNvme Windows stage directory: $stage"
print "AppleNvme Windows stage image: $image"
print -r -- 'Guest command: %DRIVE%\install-apple-nvme.cmd %DRIVE%\'
print -r -- 'WinPE command: %DRIVE%\install-apple-nvme-offline.cmd %DRIVE%\ %WINDOWS_DRIVE%'
print -r -- 'Internal audit: %DRIVE%\prepare-apple-nvme-internal-boot.cmd %DRIVE%\ %ESP_DRIVE% %WINDOWS_DRIVE% %DISK_GUID% %ESP_GUID% %WINDOWS_GUID%'
print -r -- 'Internal apply (only after exact GUID proof): add APPLY-CONFIRMED as the final argument'
