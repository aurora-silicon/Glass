#!/bin/zsh
# SPDX-License-Identifier: MIT
# Build a RAM-only WinPE that initializes the signed candidate as its live HAL.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${script_dir:h}
base_wim=${BASE_WINPE_WIM:-$project_dir/build/j414s-aic-hal-recovery-winpe-v17/boot.wim}
base_ramdisk=${BASE_WINPE_RAMDISK:-$project_dir/build/j414s-aic-hal-recovery-winpe-v17/j414s-aic-hal-recovery-winpe-v17.img}
setup_tree=${WINDOWS_SETUP_TREE:?set WINDOWS_SETUP_TREE}
candidate_hal=${CANDIDATE_HAL:-$project_dir/build/aic-hal-timer-priority-v1/signed/HalExtAppleInterruptController.dll}
hal_cert=${HAL_EXTENSION_CERT:?set HAL_EXTENSION_CERT}
action_template=$project_dir/integration/hardware/m2-pro/ans-nvme/aic-hal-canary.cmd
shell=$project_dir/integration/hardware/m2-pro/ans-nvme/aic-hal-canary-winpeshl.ini
output=${1:-$project_dir/build/j414s-aic-hal-timer-priority-canary-v1}
output=${output:A}
boot_wim=$output/boot.wim
ramdisk=$output/${output:t}.img
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}

for required in \
    "$base_wim" "$base_ramdisk" "$candidate_hal" "$hal_cert" \
    "$setup_tree/efi/boot/bootaa64.efi" "$setup_tree/boot/boot.sdi" \
    "$action_template" "$shell" "$script_dir/build-winpe-fat-ramdisk.sh"; do
    [[ -f $required ]] || { print -u2 "missing live-canary input: $required"; exit 2; }
done
[[ ! -e $output ]] || { print -u2 "refusing to overwrite live-canary output: $output"; exit 2; }
for command_name in wimlib-imagex hivexsh shasum python3 hdiutil; do
    command -v $command_name >/dev/null || { print -u2 "$command_name is required"; exit 2; }
done
[[ -n $signer && -x $signer ]] || { print -u2 'missing osslsigncode'; exit 2; }

base_wim_sha=b805147fc751475744cfb1563cf744c5c503e7153393cae48fc2dfc98ebb5792
base_ramdisk_sha=9a8ec5c3fa52a855b643342b431e0aefc900d3508070a58c32c1ff8febf8664e
[[ $(shasum -a 256 "$base_wim" | awk '{print $1}') == $base_wim_sha ]] || {
    print -u2 'base WinPE WIM is not the hardware-proven v17 image'; exit 3
}
[[ $(shasum -a 256 "$base_ramdisk" | awk '{print $1}') == $base_ramdisk_sha ]] || {
    print -u2 'base WinPE RAM disk is not the hardware-proven v17 image'; exit 3
}
candidate_sha=$(shasum -a 256 "$candidate_hal" | awk '{print $1}')
if [[ -n ${CANDIDATE_HAL_SHA256:-} && $candidate_sha != $CANDIDATE_HAL_SHA256 ]]; then
    print -u2 "candidate HAL hash mismatch: expected $CANDIDATE_HAL_SHA256 got $candidate_sha"
    exit 3
fi

signature_output=$("$signer" verify -in "$candidate_hal" 2>&1 || true)
print -r -- "$signature_output" | grep -Fq \
    'Subject: CN=Windows OEM HAL Extension Test Cert 2017 (TEST ONLY)' || {
    print -u2 'candidate HAL has the wrong embedded signer'; exit 3
}
current_digest=$(print -r -- "$signature_output" | awk \
    '/Current message digest/ { print $NF; exit }')
calculated_digest=$(print -r -- "$signature_output" | awk \
    '/Calculated message digest/ { print $NF; exit }')
[[ -n $current_digest && $current_digest == $calculated_digest ]] || {
    print -u2 'candidate HAL Authenticode digest mismatch'; exit 3
}

sh "$project_dir/drivers/AppleAic/tests/run-host-tests.sh"

mkdir -p "$output/runtime" "$output/readback"

# The proven WIM has two images but boots only image 2. Exporting that image as
# the sole boot image preserves its files and metadata while removing 26 MiB
# that otherwise crosses USB on every canary iteration.
wimlib-imagex export "$base_wim" 2 "$boot_wim" \
    --compress=LZX --boot --check >"$output/wim-export.txt"
[[ $(wimlib-imagex info "$boot_wim" | awk '/Image Count:/ {print $3; exit}') == 1 ]] || {
    print -u2 'live-canary WIM must contain exactly one image'; exit 3
}
[[ $(wimlib-imagex info "$boot_wim" | awk '/Boot Index:/ {print $3; exit}') == 1 ]] || {
    print -u2 'live-canary WIM image 1 is not marked bootable'; exit 3
}

wimlib-imagex extract "$boot_wim" 1 Windows/System32/config/SYSTEM \
    --preserve-dir-structure --dest-dir="$output/runtime" >/dev/null
system_hive=$output/runtime/Windows/System32/config/SYSTEM
if printf 'cd \\ControlSet001\\Control\\OSExtensionDatabase\\VEN_APPL&DEV_0008\nquit\n' | \
    hivexsh "$system_hive" >/dev/null 2>&1; then
    print -u2 'base WinPE unexpectedly already contains the Apple AIC OSEDB key'
    exit 3
fi
hive_commands=$output/runtime/bind-aic-halext.hivex
{
    print -r -- 'cd \ControlSet001\Control\OSExtensionDatabase'
    print -r -- 'add VEN_APPL&DEV_0008'
    print -r -- 'cd VEN_APPL&DEV_0008'
    print -r -- 'setval 1'
    print -r -- 'HALExtension'
    # The early HAL-extension loader consumes an OSEDB module filename, not an
    # NT path.  This must match the installed INF and the hardware-proven
    # internal-Windows binding byte-for-byte.
    print -r -- 'string:HalExtAppleInterruptController.dll'
    print -r -- 'commit'
    print -r -- 'quit'
} >"$hive_commands"
hivexsh -w -f "$hive_commands" "$system_hive"
hive_binding=$(printf 'cd \\ControlSet001\\Control\\OSExtensionDatabase\\VEN_APPL&DEV_0008\nlsval HALExtension\nquit\n' | hivexsh "$system_hive")
expected_hive_binding='HalExtAppleInterruptController.dll'
[[ $hive_binding == $expected_hive_binding ]] || {
    print -u2 "live-canary OSEDB readback mismatch: $hive_binding"; exit 3
}

perl -pe "s/\@CANDIDATE_SHA256\@/$candidate_sha/g; s/\r?\n/\r\n/g" \
    "$action_template" >"$output/runtime/aic-hal-canary.cmd"
perl -pe 's/\r?\n/\r\n/g' "$shell" >"$output/runtime/winpeshl.ini"
manifest=$output/runtime/NTASI-AIC-CANARY.TAG
{
    print 'build=native-aic-live-winpe-canary-v2'
    print "candidate_sha256=$candidate_sha"
    print "base_wim_sha256=$base_wim_sha"
    print 'base_wim_source_image=2'
    print 'boot_wim_image=1'
    print 'internal_storage_write_policy=forbidden'
} >"$manifest"

wim_commands=$output/wim-update.txt
{
    print -r -- "add '$candidate_hal' '\\Windows\\System32\\HalExtAppleInterruptController.dll'"
    print -r -- "add '$system_hive' '\\Windows\\System32\\config\\SYSTEM'"
    print -r -- "add '$output/runtime/aic-hal-canary.cmd' '\\Windows\\System32\\aic-hal-canary.cmd'"
    print -r -- "add '$output/runtime/winpeshl.ini' '\\Windows\\System32\\winpeshl.ini'"
    print -r -- "add '$manifest' '\\NTASI-AIC-CANARY.TAG'"
    print -r -- "add '$hal_cert' '\\certs\\OEM_HAL_Extension_Test_Cert_2017.cer'"
} >"$wim_commands"
wimlib-imagex update "$boot_wim" 1 --check <"$wim_commands" >/dev/null
wimlib-imagex verify "$boot_wim" >"$output/wim-verify.txt"

wimlib-imagex extract "$boot_wim" 1 \
    Windows/System32/HalExtAppleInterruptController.dll \
    Windows/System32/config/SYSTEM Windows/System32/aic-hal-canary.cmd \
    Windows/System32/winpeshl.ini NTASI-AIC-CANARY.TAG \
    certs/OEM_HAL_Extension_Test_Cert_2017.cer \
    --preserve-dir-structure --dest-dir="$output/readback" >/dev/null
cmp -s "$output/readback/Windows/System32/HalExtAppleInterruptController.dll" "$candidate_hal"
cmp -s "$output/readback/Windows/System32/config/SYSTEM" "$system_hive"
cmp -s "$output/readback/Windows/System32/aic-hal-canary.cmd" "$output/runtime/aic-hal-canary.cmd"
cmp -s "$output/readback/Windows/System32/winpeshl.ini" "$output/runtime/winpeshl.ini"
cmp -s "$output/readback/NTASI-AIC-CANARY.TAG" "$manifest"
cmp -s "$output/readback/certs/OEM_HAL_Extension_Test_Cert_2017.cer" "$hal_cert"
readback_binding=$(printf 'cd \\ControlSet001\\Control\\OSExtensionDatabase\\VEN_APPL&DEV_0008\nlsval HALExtension\nquit\n' | \
    hivexsh "$output/readback/Windows/System32/config/SYSTEM")
[[ $readback_binding == "$hive_binding" ]] || {
    print -u2 'live-canary WIM hive binding changed during update'; exit 3
}

# Keep the complete hardware-proven boot tree, but reserve only 32 MiB instead
# of 128 MiB of FAT slack. The builder fails rather than silently undersizing.
WINDOWS_SETUP_TREE="$setup_tree" \
WINPE_BOOT_BCD="$project_dir/build/j414s-aic-hal-recovery-winpe-v17/runtime/boot-bcd" \
WINPE_FAT_SLACK_MIB=32 \
    "$script_dir/build-winpe-fat-ramdisk.sh" "$boot_wim" "$ramdisk" >/dev/null

ramdisk_plist=$output/runtime/canary-ramdisk-attach.plist
ramdisk_device=
cleanup_ramdisk_mount() {
    [[ -z $ramdisk_device ]] || hdiutil detach "$ramdisk_device" >/dev/null 2>&1 || true
}
trap cleanup_ramdisk_mount EXIT
hdiutil attach -readonly -nobrowse -plist "$ramdisk" >"$ramdisk_plist"
IFS=$'\t' read -r ramdisk_device ramdisk_mount < <(
    python3 - "$ramdisk_plist" <<'PY'
import plistlib
from pathlib import Path
import sys

entities = plistlib.loads(Path(sys.argv[1]).read_bytes()).get("system-entities", [])
devices = [item.get("dev-entry") for item in entities
           if item.get("content-hint") == "GUID_partition_scheme"]
mounts = [item.get("mount-point") for item in entities if item.get("mount-point")]
if len(devices) != 1 or len(mounts) != 1:
    raise SystemExit(f"expected one GPT device and mount, got {devices!r} {mounts!r}")
print(f"{devices[0]}\t{mounts[0]}")
PY
)
cmp -s "$ramdisk_mount/sources/boot.wim" "$boot_wim"
cmp -s "$ramdisk_mount/efi/microsoft/boot/bcd" \
    "$project_dir/build/j414s-aic-hal-recovery-winpe-v17/runtime/boot-bcd"
cmp -s "$ramdisk_mount/efi/microsoft/boot/bootmgfw.efi" \
    "$ramdisk_mount/efi/boot/bootaa64.efi"
hdiutil detach "$ramdisk_device" >/dev/null
ramdisk_device=
trap - EXIT

print "J414s live native-AIC WinPE canary ready: $ramdisk"
shasum -a 256 "$ramdisk" "$boot_wim" "$candidate_hal"
