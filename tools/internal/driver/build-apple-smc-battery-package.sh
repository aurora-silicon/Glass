#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Build, embed-sign, and stage the J414s SMC battery miniport:
#
#   package/  AppleSmcBattery  (battc.sys miniport, ACPI\NTAS0053 = \_SB.BAT0 --
#             reads the SMC through AppleSmcGpio's device interface, maps no
#             MMIO of its own, and writes nothing, ever)
#
# Follows the AppleNvme signing order (tools/build-apple-sdhc-filter-macos.sh,
# originally tools/stage-apple-nvme-windows.sh): the .sys is Authenticode-signed
# on the host first, then WinPE's makecat hashes the signed binary into the
# catalog, then the catalog itself is signed
# (tools/make-apple-smc-battery-catalog-qemu.sh).
#
# This script builds and signs only.  It deploys nothing and touches no
# physical disk.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
driver_dir=$project_dir/drivers/AppleSmcBattery
input_dir=$project_dir/integration/hardware/m2-pro/smc-battery
driver_build=${SMC_BATTERY_BUILD_DIR:-$project_dir/build/apple-smc-battery}
stage=${STAGE_DIR:-$project_dir/build/apple-smc-battery-stage}
stage_image=${STAGE_IMAGE:-$project_dir/build/apple-smc-battery-stage.dmg}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
certs=$wdk/tools/certificates
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}
expected_driver_ver=${NTASI_SMC_BATTERY_DRIVER_VER:-12/27/2026,0.5.4.5}

[[ $stage == $project_dir/build/apple-smc-battery-stage ]] || {
    print -u2 "refusing an unexpected SMC battery stage directory: $stage"; exit 2
}
[[ $stage_image == $project_dir/build/apple-smc-battery-stage.dmg ]] || {
    print -u2 "refusing an unexpected SMC battery stage image: $stage_image"; exit 2
}
for required in "$driver_dir/build-macos.sh" \
    "$input_dir/AppleSmcBattery.cdf" \
    "$input_dir/make-apple-smc-battery-catalog.cmd" \
    "$sdk/bin/10.0.26100.0/arm64/makecat.exe" \
    "$certs/OEM_Test_Cert_2017.pfx" \
    "$certs/OEM_Intermediate_Cert_2017.cer"; do
    [[ -f $required ]] || { print -u2 "missing package input: $required"; exit 2; }
done
[[ -n $signer && -x $signer ]] || {
    print -u2 "missing osslsigncode; set OSSLSIGNCODE to its executable"; exit 2
}
for command_name in hdiutil diskutil; do
    command -v "$command_name" >/dev/null || { print -u2 "missing command: $command_name"; exit 2; }
done

OUT_DIR="$driver_build" "$driver_dir/build-macos.sh"
for artifact in "$driver_build/AppleSmcBattery.sys" "$driver_build/AppleSmcBattery.inf"; do
    [[ -f $artifact ]] || { print -u2 "driver build did not produce $artifact"; exit 3; }
done

# A stale DriverVer makes dism silently keep an old package, so pin the one the
# INX is supposed to carry rather than trusting a hand edit.  AppleDart shipped
# 0.4.0.0 twice with different .sys bytes and dism kept the old image.
grep -Eq "^DriverVer = ${expected_driver_ver//\//\\/}\$" "$driver_build/AppleSmcBattery.inf" || {
    print -u2 "AppleSmcBattery.inf does not carry DriverVer $expected_driver_ver"
    exit 3
}
grep -Fq 'ACPI\NTAS0053' "$driver_build/AppleSmcBattery.inf" || {
    print -u2 'AppleSmcBattery.inf does not bind ACPI\NTAS0053'
    exit 3
}

# Embed the test signature before catalog generation, exactly like
# build-apple-sdhc-filter-macos.sh: WinPE cannot run SignTool, so the host
# signs and the catalog then covers the signed bytes.
sign_dir=$(mktemp -d "${TMPDIR:-/tmp}/ntasi-smc-battery-sign.XXXXXX")
trap '[[ -d $sign_dir ]] && rm -rf "$sign_dir"' EXIT HUP INT TERM
"$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
    -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
    -n 'Aurora Silicon Apple SMC battery miniport' \
    -in "$driver_build/AppleSmcBattery.sys" -out "$sign_dir/AppleSmcBattery.sys"
mv "$sign_dir/AppleSmcBattery.sys" "$driver_build/AppleSmcBattery.sys"

rm -rf "$stage" "$stage_image"
mkdir -p "$stage/package" "$stage/makecat" "$stage/results"
cp -f "$driver_build/AppleSmcBattery.sys" "$driver_build/AppleSmcBattery.inf" \
    "$input_dir/AppleSmcBattery.cdf" "$stage/package/"
cp -f "$input_dir/make-apple-smc-battery-catalog.cmd" "$stage/"
cp -f "$sdk/bin/10.0.26100.0/arm64/makecat.exe" "$stage/makecat/"
print 'Aurora Silicon Apple SMC battery WinPE catalog stage v1' \
    > "$stage/NTASI-APPLE-SMC-BATTERY-STAGE.TAG"

# Size the FAT image from the actual payload plus slack.  A fixed 64m silently
# truncates into "No space left on device" partway through the copy once a
# payload grows past it, and the failure surfaces much later as a missing file.
stage_mb=$(( $(du -sm "$stage" | awk '{print $1}') + 48 ))
hdiutil create -size "${stage_mb}m" -fs MS-DOS -volname NTASI_BATT -layout NONE -ov "$stage_image" >/dev/null
attach_output=$(hdiutil attach -nobrowse "$stage_image")
device=$(print -r -- "$attach_output" | awk 'NR == 1 { print $1 }')
mount=$(print -r -- "$attach_output" | awk -F '\t' 'NF >= 3 && $NF ~ /^\/Volumes\// { result = $NF } END { print result }')
[[ -n $device && -d $mount ]] || { print -u2 "failed to mount SMC battery catalog stage"; exit 3; }
cleanup() {
    diskutil unmountDisk "$device" >/dev/null 2>&1 || true
    diskutil eject "$device" >/dev/null 2>&1 || true
    [[ -d $sign_dir ]] && rm -rf "$sign_dir"
}
trap cleanup EXIT HUP INT TERM
COPYFILE_DISABLE=1 cp -R "$stage/." "$mount/"
/usr/sbin/dot_clean -m "$mount"
sync
cleanup
trap - EXIT HUP INT TERM

STAGE_DIR="$stage" STAGE_IMAGE="$stage_image" zsh "$script_dir/make-apple-smc-battery-catalog-qemu.sh"
print "Apple SMC battery signed package ready:"
print "  $stage/package (AppleSmcBattery, ACPI\\NTAS0053)"
print "  NOTE: the battery only appears if AppleSmcGpio (ACPI\\NTAS0052) is"
print "        installed too -- it owns the SMC mailbox and publishes the"
print "        interface this driver's entire transport goes through."
