#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Build and embed-sign the J414s ISP (FaceTime camera) AVStream bring-up
# driver, then stage the catalog inputs for the WinPE makecat step.  Follows
# the AppleDart / AppleMcaAudio order: the .sys is Authenticode-signed on the
# host first, then WinPE's makecat hashes the signed binary into the catalog.
#
# NOTE: none of this driver has executed on the target.  It enumerates the
# ISP, measures whether the firmware carveout survived the boot chain, runs the
# three-stage firmware handshake, configures a capture channel and runs the
# buffer-exchange loop that turns rendered frames into KS samples -- but the
# first boot with it installed is the first time any of that happens.  Read the
# frame-loop counters through the private KS property set afterwards; see
# drivers/AppleIsp/README.md.
#
# The SSDT this driver binds to is integration/hardware/m2-pro/isp/ISP.asl and
# is NOT built here: it has to be compiled into Mu by whoever owns Mu's
# AcpiPlatformDxe.  This script only produces the Windows-side package.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
driver_dir=$project_dir/drivers/AppleIsp
input_dir=$project_dir/integration/hardware/m2-pro/isp
build=${ISP_BUILD_DIR:-$project_dir/build/apple-isp}
stage=${STAGE_DIR:-$project_dir/build/apple-isp-stage}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
certs=$wdk/tools/certificates
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}

[[ $stage == $project_dir/build/apple-isp-stage ]] || {
    print -u2 "refusing an unexpected AppleIsp stage directory: $stage"; exit 2
}
for required in "$driver_dir/build-macos.sh" \
    "$driver_dir/tests/run-host-tests.sh" \
    "$input_dir/AppleIsp.cdf" \
    "$input_dir/make-apple-isp-catalog.cmd" \
    "$input_dir/ISP.asl" \
    "$sdk/bin/10.0.26100.0/arm64/makecat.exe" \
    "$certs/OEM_Test_Cert_2017.pfx" \
    "$certs/OEM_Intermediate_Cert_2017.cer"; do
    [[ -f $required ]] || { print -u2 "missing package input: $required"; exit 2; }
done
[[ -n $signer && -x $signer ]] || { print -u2 'missing osslsigncode'; exit 2; }

# The host tests gate the package.  Among other things they pin the config-0
# rule (any other sensor preset crashes the ISP firmware, because it needs the
# Neural Engine) and the T8110 TTBR shift, and they re-verify the ISP topology
# against the pinned live-ADT capture when it is available.  A build whose
# cores do not hold must not reach the machine.
sh "$driver_dir/tests/run-host-tests.sh"

OUT_DIR="$build" zsh "$driver_dir/build-macos.sh"
for artifact in "$build/AppleIsp.sys" "$build/AppleIsp.pdb" "$build/AppleIsp.inf"; do
    [[ -f $artifact ]] || { print -u2 "driver build did not produce $artifact"; exit 3; }
done

sign_dir=$(mktemp -d "${TMPDIR:-/tmp}/ntasi-apple-isp-sign.XXXXXX")
trap '[[ -d $sign_dir ]] && rm -rf "$sign_dir"' EXIT HUP INT TERM
"$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
    -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
    -n 'Aurora Silicon Apple ISP camera bring-up' \
    -in "$build/AppleIsp.sys" -out "$sign_dir/AppleIsp.sys" >/dev/null
mv "$sign_dir/AppleIsp.sys" "$build/AppleIsp.sys"

# The camera plug-in, when this build has it (see drivers/AppleIsp/build-macos.sh).
plugin=()
if grep -q '^AuroraCameraMft.dll' "$build/AppleIsp.inf"; then
    "$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
        -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
        -n 'Aurora Silicon camera effects' \
        -in "$build/AuroraCameraMft.dll" -out "$sign_dir/AuroraCameraMft.dll" >/dev/null
    mv "$sign_dir/AuroraCameraMft.dll" "$build/AuroraCameraMft.dll"
    plugin=("$build/AuroraCameraMft.dll")
fi

rm -rf "$stage"
mkdir -p "$stage/package" "$stage/makecat" "$stage/results"
cp -f "$build/AppleIsp.sys" "$build/AppleIsp.pdb" "$build/AppleIsp.inf" $plugin \
    "$input_dir/AppleIsp.cdf" "$stage/package/"
(( $#plugin )) && print '<hash>AuroraCameraMft.dll=AuroraCameraMft.dll' >> "$stage/package/AppleIsp.cdf"
cp -f "$input_dir/make-apple-isp-catalog.cmd" "$stage/"
cp -f "$sdk/bin/10.0.26100.0/arm64/makecat.exe" "$stage/makecat/"
# The SSDT travels with the package as a reference copy so that whoever
# installs the driver can diff it against what Mu actually published.
cp -f "$input_dir/ISP.asl" "$stage/"
print 'Aurora Silicon Apple ISP catalog stage v1' > "$stage/NTASI-APPLE-ISP-STAGE.TAG"

shasum -a 256 "$build/AppleIsp.sys" "$build/AppleIsp.inf" "$build/AppleIsp.pdb" $plugin \
    > "$build/SHA256SUMS.signed.txt"
print "AppleIsp signed package staged at $stage"
cat "$build/SHA256SUMS.signed.txt"
