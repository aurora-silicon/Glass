#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Immutable-package verification for the J414s SMC battery miniport
# (AppleSmcBattery, ACPI\NTAS0053 = \_SB.BAT0) staged by
# tools/build-apple-smc-battery-package.sh.  Modeled on
# tools/verify-apple-sdhc-filter-package.sh.
#
# Fail-closed throughout: every check is a reason to refuse the package, and
# the script exits non-zero rather than reporting a partial pass.  The two
# checks that are not boilerplate are the BATTC.SYS import (without it this is
# not a battery miniport, it is a driver that happens to compile) and the
# read-only assertions, because this driver reads a coprocessor that is also
# the system PMU and must never acquire a write path.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
stage=${1:-$project_dir/build/apple-smc-battery-stage}
manifest=$stage/SHA256SUMS.txt
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
# A stale DriverVer makes dism silently keep an older package on an offline
# image, so the exact stamp is part of the contract, not a nicety.  AppleDart
# shipped 0.4.0.0 twice with different .sys bytes and dism kept the old image.
expected_driver_ver=${NTASI_SMC_BATTERY_DRIVER_VER:-12/30/2026,0.5.5.0}

for required in "$manifest" \
    "$stage/package/AppleSmcBattery.inf" "$stage/package/AppleSmcBattery.sys" \
    "$stage/package/AppleSmcBattery.cat"; do
    [[ -f $required ]] || {
        print -u2 "missing immutable SMC battery package input: $required"
        exit 2
    }
done
[[ -n $signer && -x $signer ]] || { print -u2 'missing osslsigncode'; exit 2; }
[[ -x $readobj ]] || { print -u2 "missing llvm-readobj: $readobj"; exit 2; }
if find "$stage" -type f -iname '*.pfx' -print -quit | grep -q .; then
    print -u2 'refusing an SMC battery stage containing a private-key PFX'
    exit 3
fi

(cd "$stage" && shasum -a 256 -c SHA256SUMS.txt >/dev/null)
for member in package/AppleSmcBattery.inf package/AppleSmcBattery.sys \
    package/AppleSmcBattery.cat; do
    grep -Eq "^[[:xdigit:]]{64}  ./$member$" "$manifest" || {
        print -u2 "SHA256SUMS.txt does not pin $member"
        exit 3
    }
done

inf=$stage/package/AppleSmcBattery.inf
grep -Eiq '^[[:space:]]*CatalogFile[[:space:]]*=[[:space:]]*AppleSmcBattery\.cat[[:space:]]*$' "$inf" || {
    print -u2 "$inf does not name AppleSmcBattery.cat"; exit 3
}
driver_ver_line=$(grep -Ei '^[[:space:]]*DriverVer[[:space:]]*=' "$inf" | head -1 || true)
[[ -n $driver_ver_line ]] || { print -u2 "$inf has no DriverVer"; exit 3; }
print -r -- "package DriverVer: $driver_ver_line"
grep -Eq "^DriverVer = ${expected_driver_ver//\//\\/}\$" "$inf" || {
    print -u2 "$inf does not carry DriverVer $expected_driver_ver"; exit 3
}

# Binding must stay narrow.  Exactly one [Models] entry, and it must be the
# exact ACPI hardware ID: this driver has no resources of its own and would be
# meaningless on any other devnode.  Comments are stripped first -- the INX
# legitimately discusses NTAS0052 in prose.
models_body=$(awk '
    /^\[Models\./ { active = 1; next }
    /^\[/ && active { exit }
    active { sub(/;.*/, ""); if (NF) print }
' "$inf")
model_lines=$(print -r -- "$models_body" | grep -c . || true)
[[ $model_lines == 1 ]] || {
    print -u2 -r -- "$inf matches $model_lines devices; exactly one is required"
    exit 3
}
print -r -- "$models_body" | grep -Eq \
    '=[[:space:]]*AppleSmcBattery_Install,[[:space:]]*ACPI\\NTAS0053[[:space:]]*$' || {
    print -u2 -r -- "$inf does not bind exactly ACPI\\NTAS0053"
    print -u2 -r -- "$models_body"
    exit 3
}

# The Battery setup class, and the associated (function) service -- this is a
# battc miniport, not a filter.
grep -Eiq '^[[:space:]]*Class[[:space:]]*=[[:space:]]*Battery[[:space:]]*$' "$inf" || {
    print -u2 "$inf is not Class = Battery"; exit 3
}
grep -Fiq '{72631E54-78A4-11D0-BCF7-00AA00B7B32A}' "$inf" || {
    print -u2 "$inf does not carry the Battery ClassGuid"; exit 3
}
grep -Eq '^AddService = AppleSmcBattery, *%SPSVCINST_ASSOCSERVICE%, *AppleSmcBattery_Service$' "$inf" || {
    print -u2 "$inf does not add AppleSmcBattery as the associated service"
    exit 3
}

service_body=$(awk '
    $0 == "[AppleSmcBattery_Service]" { active = 1; next }
    /^\[/ && active { exit }
    active { print }
' "$inf")
# Demand start: this driver has never run on hardware and nothing on the boot
# path depends on it, so a devnode that fails to start must cost the battery
# icon and nothing else.
print -r -- "$service_body" | grep -Eiq '^[[:space:]]*StartType[[:space:]]*=[[:space:]]*3[[:space:]]*$' || {
    print -u2 'AppleSmcBattery_Service is not demand-start (StartType=3)'; exit 3
}
print -r -- "$service_body" | grep -Eiq '^[[:space:]]*ErrorControl[[:space:]]*=[[:space:]]*1[[:space:]]*$' || {
    print -u2 'AppleSmcBattery_Service is not ErrorControl=1 (normal, boot continues)'
    exit 3
}
# KMDF binding must be declared, because the image imports WDFLDR.SYS; an
# image WdfLdr can never bind is tests/test_kmdf_inf_binding.py's whole point.
grep -Eq '^KmdfService = AppleSmcBattery, AppleSmcBattery_Wdf$' "$inf" || {
    print -u2 "$inf does not register a KmdfService"; exit 3
}

sys=$stage/package/AppleSmcBattery.sys
headers=$("$readobj" --file-headers --coff-imports "$sys")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* ]] || {
    print -u2 "$sys is not ARM64"; exit 3
}
for import in 'Name: ntoskrnl.exe' 'Name: WDFLDR.SYS' 'Name: BATTC.SYS'; do
    [[ $headers == *"$import"* ]] || {
        print -u2 "$sys does not import ${import#Name: }"
        exit 3
    }
done
# BATTC.SYS specifically: without it this is not a battery miniport at all.
for symbol in BatteryClassInitializeDevice BatteryClassIoctl \
    BatteryClassStatusNotify BatteryClassUnload; do
    [[ $headers == *"$symbol"* ]] || {
        print -u2 "$sys does not import battc's $symbol"
        exit 3
    }
done
# Read-only by construction: the SMC is the system PMU.  No charge-control
# key, no charge limit, no notification arming may appear in the image.
for forbidden in CH0I CH0C CHTE CH0B CH0K CHWA CHLS NTAP BCF0; do
    if strings -a "$sys" | grep -Fq "$forbidden"; then
        print -u2 "$sys contains the forbidden SMC key $forbidden"
        exit 3
    fi
done

verify_output=$($signer verify -catalog "$stage/package/AppleSmcBattery.cat" -in "$sys" 2>&1 || true)
print -r -- "$verify_output" | grep -Fq \
    'Subject: CN=Windows OEM Test Cert 2017 (TEST ONLY)'
print -r -- "$verify_output" | grep -Fq \
    "File is signed in catalog: $stage/package/AppleSmcBattery.cat"
current_digest=$(print -r -- "$verify_output" | awk '/Current message digest/ { print $NF; exit }')
calculated_digest=$(print -r -- "$verify_output" | awk '/Calculated message digest/ { print $NF; exit }')
[[ -n $current_digest && $current_digest == $calculated_digest ]] || {
    print -u2 'AppleSmcBattery.cat member digest mismatch'; exit 4
}
verify_output=$($signer verify -in "$sys" 2>&1 || true)
print -r -- "$verify_output" | grep -Fq \
    'Subject: CN=Windows OEM Test Cert 2017 (TEST ONLY)' || {
    print -u2 "$sys lacks an embedded OEM test signature"; exit 4
}

print 'Apple SMC battery immutable package: PASS'
shasum -a 256 "$inf" "$sys" "$stage/package/AppleSmcBattery.cat"
