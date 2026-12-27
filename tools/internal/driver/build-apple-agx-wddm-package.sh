#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Build, embed-sign, and stage the AppleAgxWddm package. MakeCat normally runs
# on the Windows ARM64 guest; QEMU WinPE is an explicit emergency fallback for
# times when that guest is unavailable. The host embed-signs every PE before
# MakeCat hashes it, then signs and verifies the completed catalog.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
driver_dir=$project_dir/drivers/AppleAgxWddm
input_dir=$project_dir/integration/hardware/m2-pro/agx-wddm
driver_build=${AGX_WDDM_BUILD_DIR:-$project_dir/build/apple-agx-wddm}
# The INF CopyFiles an atomic render bundle: Triton, its renamed DXVK pair,
# and the D3DKMT Honeykrisp ICD. Missing any member either makes SetupAPI reject
# the package or leaves a UMD that loads but cannot render.
umd_build=${AURORA_UMD_BUILD_DIR:-$project_dir/build/aurora-umd}
d3d12_build=${AURORA_D3D12_BUILD_DIR:-}
require_d3d12=${AGX_WDDM_REQUIRE_D3D12:-0}
honeykrisp_build=${HONEYKRISP_D3DKMT_BUILD_DIR:-$project_dir/build/honeykrisp-d3dkmt-windows/arm64}
pinned_render_dir=${AGX_WDDM_PINNED_SIGNED_RENDER_DIR:-}
pinned_triton_sha=${AGX_WDDM_PINNED_TRITON_SHA256:-}
pinned_d3d12_sha=${AGX_WDDM_PINNED_D3D12_SHA256:-}
pinned_d3d12_arm64_sha=${AGX_WDDM_PINNED_D3D12_ARM64_SHA256:-}
pinned_d3d12_ec_sha=${AGX_WDDM_PINNED_D3D12_EC_SHA256:-}
pinned_d3d11_sha=${AGX_WDDM_PINNED_DXVK_D3D11_SHA256:-}
pinned_dxgi_sha=${AGX_WDDM_PINNED_DXVK_DXGI_SHA256:-}
pinned_vulkan_sha=${AGX_WDDM_PINNED_VULKAN_SHA256:-}
pinned_icd_sha=${AGX_WDDM_PINNED_ICD_SHA256:-}
gpu_diag=${AGX_GPU_DIAG:-0}
stage=${STAGE_DIR:-$project_dir/build/apple-agx-wddm-stage}
stage_image=${STAGE_IMAGE:-$project_dir/build/apple-agx-wddm-stage.dmg}
catalog_method=${AGX_WDDM_CATALOG_METHOD:-guest}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
certs=$wdk/tools/certificates
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}
signtool=$sdk/bin/10.0.26100.0/arm64/signtool.exe

case $gpu_diag in
    0|1|2) ;;
    *) print -u2 "AGX_GPU_DIAG must be 0, 1, or 2"; exit 2 ;;
esac

[[ $stage == $project_dir/build/apple-agx-wddm-stage ]] || {
    print -u2 "refusing an unexpected AppleAgxWddm stage directory: $stage"; exit 2
}
[[ $stage_image == $project_dir/build/apple-agx-wddm-stage.dmg ]] || {
    print -u2 "refusing an unexpected AppleAgxWddm stage image: $stage_image"; exit 2
}
[[ $catalog_method == guest || $catalog_method == qemu ]] || {
    print -u2 'AGX_WDDM_CATALOG_METHOD must be guest or qemu'; exit 2
}
[[ $require_d3d12 == 0 || $require_d3d12 == 1 ]] || {
    print -u2 'AGX_WDDM_REQUIRE_D3D12 must be 0 or 1'; exit 2
}

# Reconcile the optional ARM64X D3D12 triad (AuroraD3D12.dll + _arm64 + _ec).
# Either all three members are present and staged together, or none are staged
# and the rendered INF/CDF omit D3D12 in lockstep. A partial triad always fails
# closed so the ARM64X forwarder can never ship without both implementation DLLs.
d3d12_triad=(AuroraD3D12.dll AuroraD3D12_arm64.dll AuroraD3D12_ec.dll)
d3d12_source_dir=''
d3d12_from_pinned=0
check_d3d12_dir() {
    local dir=$1
    local count=0
    local member
    for member in $d3d12_triad; do
        [[ -f $dir/$member ]] && count=$((count + 1))
    done
    if (( count > 0 && count < ${#d3d12_triad} )); then
        print -u2 "partial AuroraD3D12 triad in $dir (found $count of ${#d3d12_triad}: requires ${d3d12_triad[*]})"
        exit 2
    fi
    (( count == ${#d3d12_triad} ))
}
if [[ -n $d3d12_build ]]; then
    if ! check_d3d12_dir "$d3d12_build"; then
        print -u2 "AURORA_D3D12_BUILD_DIR ($d3d12_build) is missing ${d3d12_triad[*]}"
        exit 2
    fi
    d3d12_source_dir=$d3d12_build
elif [[ -n $pinned_render_dir ]] && check_d3d12_dir "$pinned_render_dir"; then
    d3d12_source_dir=$pinned_render_dir
    d3d12_from_pinned=1
elif check_d3d12_dir "$umd_build"; then
    d3d12_source_dir=$umd_build
elif (( require_d3d12 )); then
    print -u2 'AGX_WDDM_REQUIRE_D3D12=1 set, but AuroraD3D12 triad not found (set AURORA_D3D12_BUILD_DIR)'
    exit 2
fi
for required in "$driver_dir/build-macos.sh" "$driver_dir/AppleAgxWddm.cdf" \
    "$driver_dir/asahi_d3dkmt_icd.json" \
    "$input_dir/make-apple-agx-wddm-catalog.cmd" \
    "$umd_build/AuroraD3D11Triton.dll" \
    "$umd_build/dxvk_d3d11.dll" "$umd_build/dxvk_dxgi.dll" \
    "$umd_build/TRITON-BUILD-MANIFEST.txt" \
    "$honeykrisp_build/bin/vulkan_asahi.dll" \
    "$honeykrisp_build/icd/asahi_icd.json" \
    "$honeykrisp_build/BUILD-MANIFEST.txt" \
    "$sdk/bin/10.0.26100.0/arm64/makecat.exe" "$signtool" \
    "$certs/OEM_Test_Cert_2017.pfx" \
    "$certs/OEM_Intermediate_Cert_2017.cer" \
    "$wdk/tools/10.0.26100.0/ARM64/devcon.exe"; do
    [[ -f $required ]] || { print -u2 "missing package input: $required"; exit 2; }
done
if [[ -n $pinned_render_dir ]]; then
    [[ -n $pinned_triton_sha && -n $pinned_d3d11_sha &&
       -n $pinned_dxgi_sha && -n $pinned_vulkan_sha &&
       -n $pinned_icd_sha ]] || {
        print -u2 'a pinned render stack requires every expected SHA-256 value'
        exit 2
    }
    for pinned_member in AuroraD3D11Triton.dll dxvk_d3d11.dll \
                         dxvk_dxgi.dll vulkan_asahi.dll \
                         asahi_d3dkmt_icd.json; do
        [[ -f $pinned_render_dir/$pinned_member ]] || {
            print -u2 "missing pinned render member: $pinned_render_dir/$pinned_member"
            exit 2
        }
    done
    actual_triton_sha=$(shasum -a 256 "$pinned_render_dir/AuroraD3D11Triton.dll" | awk '{print $1}')
    actual_d3d11_sha=$(shasum -a 256 "$pinned_render_dir/dxvk_d3d11.dll" | awk '{print $1}')
    actual_dxgi_sha=$(shasum -a 256 "$pinned_render_dir/dxvk_dxgi.dll" | awk '{print $1}')
    actual_vulkan_sha=$(shasum -a 256 "$pinned_render_dir/vulkan_asahi.dll" | awk '{print $1}')
    actual_icd_sha=$(shasum -a 256 "$pinned_render_dir/asahi_d3dkmt_icd.json" | awk '{print $1}')
    [[ ${actual_triton_sha:l} == ${pinned_triton_sha:l} &&
       ${actual_d3d11_sha:l} == ${pinned_d3d11_sha:l} &&
       ${actual_dxgi_sha:l} == ${pinned_dxgi_sha:l} &&
       ${actual_vulkan_sha:l} == ${pinned_vulkan_sha:l} &&
       ${actual_icd_sha:l} == ${pinned_icd_sha:l} ]] || {
        print -u2 'pinned render bytes do not match their required SHA-256 values'
        print -u2 "  triton: $actual_triton_sha"
        print -u2 "  d3d11: $actual_d3d11_sha"
        print -u2 "  dxgi : $actual_dxgi_sha"
        print -u2 "  vulkan: $actual_vulkan_sha"
        print -u2 "  icd: $actual_icd_sha"
        exit 2
    }
    if (( d3d12_from_pinned )) && [[ -n $pinned_d3d12_sha || -n $pinned_d3d12_arm64_sha || -n $pinned_d3d12_ec_sha ]]; then
        [[ -n $pinned_d3d12_sha && -n $pinned_d3d12_arm64_sha && -n $pinned_d3d12_ec_sha ]] || {
            print -u2 'pinning D3D12 requires all three SHA-256 values (D3D12, D3D12_ARM64, D3D12_EC)'
            exit 2
        }
        actual_d3d12_sha=$(shasum -a 256 "$pinned_render_dir/AuroraD3D12.dll" | awk '{print $1}')
        actual_d3d12_arm64_sha=$(shasum -a 256 "$pinned_render_dir/AuroraD3D12_arm64.dll" | awk '{print $1}')
        actual_d3d12_ec_sha=$(shasum -a 256 "$pinned_render_dir/AuroraD3D12_ec.dll" | awk '{print $1}')
        [[ ${actual_d3d12_sha:l} == ${pinned_d3d12_sha:l} &&
           ${actual_d3d12_arm64_sha:l} == ${pinned_d3d12_arm64_sha:l} &&
           ${actual_d3d12_ec_sha:l} == ${pinned_d3d12_ec_sha:l} ]] || {
            print -u2 'pinned D3D12 render bytes do not match their required SHA-256 values'
            exit 2
        }
    fi
fi
grep -Fq 'Winsys backend: d3dkmt' "$honeykrisp_build/BUILD-MANIFEST.txt" || {
    print -u2 'Honeykrisp package input is not the D3DKMT winsys build'; exit 2
}
for manifest in "$umd_build/TRITON-BUILD-MANIFEST.txt" \
                "$honeykrisp_build/BUILD-MANIFEST.txt"; do
    grep -Fxq "GPU diagnostics: $gpu_diag" "$manifest" || {
        print -u2 "$manifest does not match requested AGX_GPU_DIAG=$gpu_diag"
        print -u2 'rebuild both UMD and Honeykrisp with the same explicit diagnostic level'
        exit 2
    }
done
grep -Fxq 'MSAA attachment sample counts: 1,2,4' \
    "$honeykrisp_build/BUILD-MANIFEST.txt" || {
    print -u2 'Honeykrisp package input does not satisfy Triton MSAA contract'
    exit 2
}
python3 - "$driver_dir/asahi_d3dkmt_icd.json" \
    "$honeykrisp_build/icd/asahi_icd.json" <<'PYEOF'
import json, pathlib, sys
flat = json.loads(pathlib.Path(sys.argv[1]).read_text())
source = json.loads(pathlib.Path(sys.argv[2]).read_text())
if flat.get("file_format_version") != "1.0.0":
    raise SystemExit("flat ICD manifest has unsupported file_format_version")
icd = flat.get("ICD", {})
if icd.get("library_path") != ".\\vulkan_asahi.dll":
    raise SystemExit("flat ICD manifest must load .\\vulkan_asahi.dll")
if icd.get("library_arch") != "64":
    raise SystemExit("flat ICD manifest must declare library_arch 64")
if icd.get("api_version") != source.get("ICD", {}).get("api_version"):
    raise SystemExit("flat ICD API version differs from Honeykrisp build manifest")
PYEOF
[[ -n $signer && -x $signer ]] || {
    print -u2 'missing osslsigncode; set OSSLSIGNCODE to its executable'; exit 2
}
for command_name in hdiutil du; do
    command -v "$command_name" >/dev/null || { print -u2 "missing command: $command_name"; exit 2; }
done

OUT_DIR="$driver_build" zsh "$driver_dir/build-macos.sh"
for artifact in "$driver_build/AppleAgxWddm.sys" \
    "$driver_build/AppleAgxWddm.inf"; do
    [[ -f $artifact ]] || { print -u2 "driver build did not produce $artifact"; exit 3; }
done

# WinPE cannot run SignTool. Sign every PE before MakeCat hashes it so the
# catalog covers the exact bytes Windows will load.
sign_dir=$(mktemp -d "${TMPDIR:-/tmp}/ntasi-agx-wddm-sign.XXXXXX")
trap '[[ -d $sign_dir ]] && rm -rf "$sign_dir"' EXIT HUP INT TERM
"$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
    -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
    -n 'Aurora Silicon Apple T6020 AGX WDDM render miniport' \
    -in "$driver_build/AppleAgxWddm.sys" -out "$sign_dir/AppleAgxWddm.sys" >/dev/null
mv "$sign_dir/AppleAgxWddm.sys" "$driver_build/AppleAgxWddm.sys"
if [[ -n $pinned_render_dir ]]; then
    # A KMD-only hardware iteration must not silently pick up whatever render
    # binaries happen to be in the component build directories. These files
    # are already signed and digest-pinned, so preserve every byte.
    cp -f "$pinned_render_dir/AuroraD3D11Triton.dll" \
        "$pinned_render_dir/dxvk_d3d11.dll" \
        "$pinned_render_dir/dxvk_dxgi.dll" \
        "$pinned_render_dir/vulkan_asahi.dll" \
        "$pinned_render_dir/asahi_d3dkmt_icd.json" "$driver_build/"
else
    for render_member in AuroraD3D11Triton.dll dxvk_d3d11.dll \
                         dxvk_dxgi.dll; do
        "$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
            -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
            -n 'Aurora Silicon D3D11 render userspace' \
            -in "$umd_build/$render_member" -out "$sign_dir/$render_member" >/dev/null
        mv "$sign_dir/$render_member" "$driver_build/$render_member"
    done
    "$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
        -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
        -n 'Aurora Silicon Honeykrisp D3DKMT Vulkan ICD' \
        -in "$honeykrisp_build/bin/vulkan_asahi.dll" \
        -out "$sign_dir/vulkan_asahi.dll" >/dev/null
    mv "$sign_dir/vulkan_asahi.dll" "$driver_build/vulkan_asahi.dll"
    cp -f "$driver_dir/asahi_d3dkmt_icd.json" \
        "$driver_build/asahi_d3dkmt_icd.json"
fi
if [[ -n $d3d12_source_dir ]]; then
    if (( d3d12_from_pinned )); then
        cp -f "$d3d12_source_dir/AuroraD3D12.dll" \
            "$d3d12_source_dir/AuroraD3D12_arm64.dll" \
            "$d3d12_source_dir/AuroraD3D12_ec.dll" "$driver_build/"
    else
        for d3d12_member in $d3d12_triad; do
            "$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
                -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
                -n 'Aurora Silicon D3D12 ARM64X render userspace' \
                -in "$d3d12_source_dir/$d3d12_member" \
                -out "$sign_dir/$d3d12_member" >/dev/null
            mv "$sign_dir/$d3d12_member" "$driver_build/$d3d12_member"
        done
    fi
fi
package_members=(
    AppleAgxWddm.sys AppleAgxWddm.inf
    AuroraD3D11Triton.dll dxvk_d3d11.dll dxvk_dxgi.dll
    vulkan_asahi.dll asahi_d3dkmt_icd.json
)
if [[ -n $d3d12_source_dir ]]; then
    package_members+=($d3d12_triad)
fi

rm -rf "$stage" "$stage_image"
mkdir -p "$stage/package" "$stage/makecat" "$stage/signing" "$stage/results"
for member in $package_members; do
    cp -f "$driver_build/$member" "$stage/package/"
done

# Synchronize staged AppleAgxWddm.inf and dynamically generate AppleAgxWddm.cdf
# from the exact staged [SourceDisksFiles] set, then enforce a fail-closed
# completeness gate across [SourceDisksFiles], CopyFiles, [CatalogFiles], and
# on-disk package files so pnputil/MakeCat can never disagree.
python3 - "$stage/package/AppleAgxWddm.inf" "$driver_dir/AppleAgxWddm.cdf" \
    "$stage/package/AppleAgxWddm.cdf" "$stage/package" \
    "$([[ -n $d3d12_source_dir ]] && echo 1 || echo 0)" <<'PYEOF'
import re, sys
from pathlib import Path

inf_path, cdf_template_path, cdf_out_path, package_dir = (
    Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3]), Path(sys.argv[4])
)
include_d3d12 = sys.argv[5] == "1"
d3d12_names = {"aurorad3d12.dll", "aurorad3d12_arm64.dll", "aurorad3d12_ec.dll"}

text = inf_path.read_text(encoding="utf-8", errors="replace")
if not include_d3d12:
    pruned = []
    for line in text.splitlines():
        code = line.split(";", 1)[0].strip()
        head = re.split(r"[=,]", code, maxsplit=1)[0].strip().lower()
        if head in d3d12_names:
            continue
        if re.match(r"^\s*HKR\s*,\s*,\s*InstalledDisplayDrivers\b", code, re.I):
            line = re.sub(r",\s*AuroraD3D12\b", "", line, flags=re.I)
        elif re.match(r"^\s*HKR\s*,\s*,\s*UserModeDriverName\b", code, re.I):
            line = re.sub(r',\s*"?%13%\\AuroraD3D12\.dll"?', "", line, flags=re.I)
        pruned.append(line)
    text = "\n".join(pruned) + "\n"
    inf_path.write_text(text, encoding="ascii")

m = re.search(r"^\[SourceDisksFiles\]\s*$(.*?)(?=^\[|\Z)", text,
              re.MULTILINE | re.DOTALL)
if not m:
    sys.exit("AppleAgxWddm.inf has no [SourceDisksFiles] section")
source_files = []
for line in m.group(1).splitlines():
    line = line.split(";", 1)[0].strip()
    if not line or "=" not in line:
        continue
    source_files.append(line.split("=", 1)[0].strip())

copy_files = []
for section in ("AppleAgxWddm_Driver", "AppleAgxWddm_UMD"):
    sm = re.search(rf"^\[{section}\]\s*$(.*?)(?=^\[|\Z)", text,
                   re.MULTILINE | re.DOTALL)
    if not sm:
        sys.exit(f"AppleAgxWddm.inf is missing [{section}]")
    for line in sm.group(1).splitlines():
        clean = line.split(";", 1)[0].strip()
        if clean:
            copy_files.append(clean.split(",", 1)[0].strip())
if set(copy_files) != set(source_files):
    sys.exit(f"INF CopyFiles {sorted(set(copy_files))} != [SourceDisksFiles] {sorted(set(source_files))}")

cdf_template = cdf_template_path.read_text(encoding="utf-8")
header_split = re.split(r"^\[CatalogFiles\]\s*$", cdf_template, maxsplit=1, flags=re.MULTILINE)
if len(header_split) != 2:
    sys.exit("AppleAgxWddm.cdf template is missing [CatalogFiles]")
catalog_entries = ["AppleAgxWddm.inf", *source_files]
cdf_rendered = (
    header_split[0].rstrip()
    + "\n\n[CatalogFiles]\n"
    + "\n".join(f"<HASH>{name}={name}" for name in catalog_entries)
    + "\n"
)
cdf_out_path.write_text(cdf_rendered, encoding="ascii")

missing = [name for name in catalog_entries if not (package_dir / name).is_file()]
if missing:
    sys.exit("package is missing [SourceDisksFiles]/[CatalogFiles] members "
             f"{missing}; pnputil/MakeCat would refuse the whole package")
print(f"package completeness: all {len(catalog_entries)} INF/CDF members present (d3d12={include_d3d12})")
PYEOF
cp -f "$stage/package/AppleAgxWddm.inf" "$driver_build/AppleAgxWddm.inf"
(cd "$driver_build" && shasum -a 256 $package_members > SHA256SUMS.txt)
cp -f "$input_dir/make-apple-agx-wddm-catalog.cmd" "$stage/"
# devcon creates the root-enumerated node the caps probe installs against
# (CAPS-PROBE.md). Staged with the package so the target needs nothing else.
cp -f "$wdk/tools/10.0.26100.0/ARM64/devcon.exe" "$stage/package/"
cp -f "$sdk/bin/10.0.26100.0/arm64/makecat.exe" "$stage/makecat/"
cp -f "$signtool" "$stage/signing/"
cp -f "$certs/OEM_Test_Cert_2017.pfx" \
    "$certs/OEM_Intermediate_Cert_2017.cer" "$stage/signing/"
print 'Aurora Silicon Apple T6020 AGX WDDM WinPE catalog stage v1' \
    > "$stage/NTASI-APPLE-AGX-WDDM-STAGE.TAG"

stage_mb=$(( $(du -sm "$stage" | awk '{print $1}') + 48 ))
hdiutil create -size "${stage_mb}m" -fs MS-DOS -volname NTASI_AGXW \
    -layout NONE -ov "$stage_image" >/dev/null
attach_output=$(hdiutil attach -nobrowse "$stage_image")
device=$(print -r -- "$attach_output" | awk 'NR == 1 { print $1 }')
mount=$(print -r -- "$attach_output" | awk -F '\t' \
    'NF >= 3 && $NF ~ /^\/Volumes\// { result = $NF } END { print result }')
if [[ -z $device || ! -d $mount ]]; then
    print -u2 'failed to mount AppleAgxWddm catalog stage'
    exit 3
fi
cleanup() {
    if [[ -n ${device:-} ]]; then
        hdiutil detach "$device" -force >/dev/null 2>&1 || true
    fi
    [[ -d $sign_dir ]] && rm -rf "$sign_dir"
}
trap cleanup EXIT HUP INT TERM
COPYFILE_DISABLE=1 cp -R "$stage/." "$mount/"
/usr/sbin/dot_clean -m "$mount"
sync
cleanup
device=
trap - EXIT HUP INT TERM

case $catalog_method in
    guest)
        bash "$project_dir/tools/gputriage/make-catalog-on-guest.sh" "$stage"
        rm -rf "$stage/signing"
        (cd "$stage" && find . -type f ! -name SHA256SUMS.txt -print0 | \
            LC_ALL=C sort -z | xargs -0 shasum -a 256) > "$stage/SHA256SUMS.txt"
        "$script_dir/verify-apple-agx-wddm-package.sh" "$stage"
        ;;
    qemu)
        STAGE_DIR="$stage" STAGE_IMAGE="$stage_image" \
            zsh "$script_dir/make-apple-agx-wddm-catalog-qemu.sh"
        ;;
esac
cp -f "$stage/package/AppleAgxWddm.cat" "$driver_build/AppleAgxWddm.cat"
(cd "$driver_build" && shasum -a 256 AppleAgxWddm.cat $package_members > SHA256SUMS.txt)
print 'AppleAgxWddm signed package ready:'
print "  $stage/package (AppleAgxWddm; ACPI\\NTAS0024 and Root\\AppleAgxWddm)"
print ''
print 'Caps probe: see drivers/AppleAgxWddm/CAPS-PROBE.md.'
print 'The package ships AgxwStartMode = 2 (FULL unified GPU/display start).'
print 'Probe mode remains a manual diagnostic setting and is never the default.'
