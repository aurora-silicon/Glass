#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Build, embed-sign, catalog and stage the J414s SD host controller MINIPORT:
#
#   package/  AppleSdHost  (sdport.sys miniport, PCI\VEN_17A0&DEV_9755 -- the
#             FUNCTION driver, replacing inbox sdbus.sys, which cannot drive
#             this part because the GL9755 answers sub-word MMIO reads with
#             all-ones and because MSI never delivers on this platform)
#
# Same signing order as build-apple-sdhc-filter-macos.sh: the .sys is
# Authenticode-signed on the host FIRST, then WinPE's makecat hashes the signed
# binary into the catalog, then the catalog itself is signed.  That order is
# what makes the catalog cover the bytes that actually land on disk.
#
# THIS SCRIPT DOES NOT KEEP A SECOND COPY OF THE VERSION.  The sdhc package
# carried the driver revision in four places -- the INX, the telemetry header
# and two build scripts -- and three of them went stale on 2026-08-06, failing a
# package for carrying the CORRECT value.  Here the expected version is READ
# from the INX and cross-checked against the constant the .sys compiles in, so
# there is nothing to forget to update.
#
# This script builds and signs only.  It deploys nothing.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
driver_dir=$project_dir/drivers/AppleSdHost
input_dir=$project_dir/integration/hardware/m2-pro/sdhost
driver_build=${SDHOST_BUILD_DIR:-$project_dir/build/apple-sdhost}
stage=${STAGE_DIR:-$project_dir/build/apple-sdhost-stage}
stage_image=${STAGE_IMAGE:-$project_dir/build/apple-sdhost-stage.dmg}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
certs=$wdk/tools/certificates
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}

[[ $stage == $project_dir/build/apple-sdhost-stage ]] || {
    print -u2 "refusing an unexpected SD host stage directory: $stage"; exit 2
}
[[ $stage_image == $project_dir/build/apple-sdhost-stage.dmg ]] || {
    print -u2 "refusing an unexpected SD host stage image: $stage_image"; exit 2
}
for required in "$driver_dir/build-macos.sh" \
    "$driver_dir/check-access-width.py" \
    "$input_dir/AppleSdHost.cdf" \
    "$input_dir/make-apple-sdhost-catalog.cmd" \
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
for artifact in "$driver_build/AppleSdHost.sys" \
    "$driver_build/AppleSdHostFilter.sys" "$driver_build/AppleSdHost.inf"; do
    [[ -f $artifact ]] || { print -u2 "driver build did not produce $artifact"; exit 3; }
done

# The INF must bind the one hardware ID, and must claim the FUNCTION driver
# rather than a filter.  AddService flag 2 is SPSVCINST_ASSOCSERVICE; without
# it this package installs and binds nothing, which is indistinguishable from a
# ranking failure on the target.
grep -Fq 'PCI\VEN_17A0&DEV_9755' "$driver_build/AppleSdHost.inf" || {
    print -u2 'AppleSdHost.inf does not bind PCI\VEN_17A0&DEV_9755'; exit 3
}
grep -Eq '^AddService[[:space:]]*=[[:space:]]*AppleSdHost,[[:space:]]*2,' \
    "$driver_build/AppleSdHost.inf" || {
    print -u2 'AppleSdHost.inf does not install AppleSdHost as the function driver'
    exit 3
}
# It must NOT pull sdbus back in; both associated would fight for the devnode.
! grep -Eq '^Needs[[:space:]]*=[[:space:]]*SDHost\.Services' \
    "$driver_build/AppleSdHost.inf" || {
    print -u2 'AppleSdHost.inf re-adds sdbus as an associated service'; exit 3
}

# Version, read from the INF and cross-checked against the compiled constant.
python3 - "$driver_build/AppleSdHost.inf" "$driver_dir/AppleSdHost.h" <<'PY' || exit 3
import re, sys
inf, header = open(sys.argv[1]).read(), open(sys.argv[2]).read()
version = re.search(r'^DriverVer\s*=\s*[\d/]+,([\d.]+)\s*$', inf, re.M)
revision = re.search(r'#define APPLE_SDHOST_DRIVER_REVISION\s+(0x[0-9A-Fa-f]+)', header)
if not version or not revision:
    raise SystemExit("could not read DriverVer or APPLE_SDHOST_DRIVER_REVISION")
parts = [int(p) for p in version.group(1).split('.')]
while len(parts) < 4:
    parts.append(0)
encoded = (parts[0] << 24) | (parts[1] << 16) | (parts[2] << 8) | parts[3]
actual = int(revision.group(1), 16)
if encoded != actual:
    raise SystemExit(
        "DriverVer %s encodes 0x%08X but APPLE_SDHOST_DRIVER_REVISION is 0x%08X; "
        "the package and the binary would disagree about which build ran"
        % (version.group(1), encoded, actual))
print("version pin: DriverVer %s == APPLE_SDHOST_DRIVER_REVISION 0x%08X"
      % (version.group(1), actual))
PY

# The access-width contract, re-checked here on the UNSIGNED image.  It is
# already checked inside build-macos.sh; repeating it costs nothing and means a
# package can never ship a binary that reads this device sub-word.
python3 "$driver_dir/check-access-width.py" "$driver_build/AppleSdHost.sys" || exit 3

sign_dir=$(mktemp -d "${TMPDIR:-/tmp}/ntasi-sdhost-sign.XXXXXX")
trap '[[ -d $sign_dir ]] && rm -rf "$sign_dir"' EXIT HUP INT TERM
"$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
    -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
    -n 'Aurora Silicon Apple SD host controller miniport' \
    -in "$driver_build/AppleSdHost.sys" -out "$sign_dir/AppleSdHost.sys"
mv "$sign_dir/AppleSdHost.sys" "$driver_build/AppleSdHost.sys"
"$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
    -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
    -n 'Aurora Silicon Apple SD host resource filter' \
    -in "$driver_build/AppleSdHostFilter.sys" \
    -out "$sign_dir/AppleSdHostFilter.sys"
mv "$sign_dir/AppleSdHostFilter.sys" "$driver_build/AppleSdHostFilter.sys"

rm -rf "$stage" "$stage_image"
mkdir -p "$stage/package" "$stage/makecat" "$stage/results"
cp -f "$driver_build/AppleSdHost.sys" \
    "$driver_build/AppleSdHostFilter.sys" "$driver_build/AppleSdHost.inf" \
    "$input_dir/AppleSdHost.cdf" "$stage/package/"
cp -f "$input_dir/make-apple-sdhost-catalog.cmd" "$stage/"
cp -f "$sdk/bin/10.0.26100.0/arm64/makecat.exe" "$stage/makecat/"
print 'Aurora Silicon Apple SD host controller miniport WinPE catalog stage v1' \
    > "$stage/NTASI-APPLE-SDHOST-STAGE.TAG"

hdiutil create -size 64m -fs MS-DOS -volname NTASI_SDHOST -layout NONE -ov "$stage_image" >/dev/null
attach_output=$(hdiutil attach -nobrowse "$stage_image")
device=$(print -r -- "$attach_output" | awk 'NR == 1 { print $1 }')
mount=$(print -r -- "$attach_output" | awk -F '\t' 'NF >= 3 && $NF ~ /^\/Volumes\// { result = $NF } END { print result }')
[[ -n $device && -d $mount ]] || { print -u2 "failed to mount SD host catalog stage"; exit 3; }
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

STAGE_DIR="$stage" STAGE_IMAGE="$stage_image" zsh "$script_dir/make-apple-sdhost-catalog-qemu.sh"

# THE CATALOG MUST COVER THE BYTES BEING SHIPPED.  Three catalog-class failures
# on 2026-08-06 all built cleanly and failed only at pnputil on the target.
[[ -f $stage/package/AppleSdHost.cat ]] || {
    print -u2 "catalog stage produced no $stage/package/AppleSdHost.cat"; exit 3
}
python3 "$script_dir/verify-catalog-hashes.py" "$stage/package/AppleSdHost.cat" \
    "$stage/package/AppleSdHost.sys" "$stage/package/AppleSdHostFilter.sys" \
    "$stage/package/AppleSdHost.inf" || exit 3

# Everything the INF says it copies must actually be in the package.  This is
# the AgxWddm failure -- an INF naming two DLLs nobody staged.
python3 - "$stage/package/AppleSdHost.inf" "$stage/package" <<'PY' || exit 3
import os, re, sys
inf = open(sys.argv[1]).read()
section = re.search(r'^\[AppleSdHost_CopyFiles\]\s*$(.*?)(^\[|\Z)', inf,
                    re.M | re.S)
if not section:
    raise SystemExit("AppleSdHost.inf has no [AppleSdHost_CopyFiles] section")
missing = []
for line in section.group(1).splitlines():
    name = line.split(';')[0].strip().split(',')[0].strip()
    if name and not os.path.isfile(os.path.join(sys.argv[2], name)):
        missing.append(name)
if missing:
    raise SystemExit("INF copies files the package does not contain: %s"
                     % ", ".join(missing))
print("CopyFiles: every file the INF names is staged")
PY

shasum -a 256 "$stage/package/AppleSdHost.sys" \
    "$stage/package/AppleSdHostFilter.sys" "$stage/package/AppleSdHost.inf" \
    "$stage/package/AppleSdHost.cat" > "$stage/SHA256SUMS.txt"
print "Apple SD host controller miniport signed package ready:"
print '  '"$stage"'/package (AppleSdHost, PCI\VEN_17A0&DEV_9755)'
cat "$stage/SHA256SUMS.txt"
