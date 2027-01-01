#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# REFUSE to ship a stage whose binaries do not actually contain the code we
# think we built. Content check, never timestamps.
#
# WHY: twice on 2026-08-15 a full boot was spent measuring a behaviour whose
# code was not in the binary.
#   1. dxvk_d3d11.dll was 3 DAYS stale: patch 0007-aurora-runtime-owned-resource
#      was written 06:39, the shipped DLL was built 08-12. umd/build-macos.sh only
#      COPIES DXVK, and the package script only copies again -- both refresh the
#      mtime, so every timestamp looked current while the CONTENT was ancient.
#   2. vulkan_asahi.dll shipped WITHOUT the HK RUNTIME-RESOURCE routing after a
#      regenerated overlay silently dropped it.
# Each cost a boot and sent agents theorising about code that never ran.
#
# So: grep the artifacts for markers that only exist if the change compiled in.
# Timestamps are worthless here (copies refresh them); strings are ground truth.
#
# usage: [AGX_WDDM_D3D11_BACKEND=native|triton] verify-artifacts.sh <stage-dir>
set -uo pipefail
stage="${1:?usage: verify-artifacts.sh <stage-dir>}"
pkg="$stage/package"
[ -d "$pkg" ] || { echo "verify-artifacts: no package/ under $stage" >&2; exit 2; }

backend="${AGX_WDDM_D3D11_BACKEND-native}"
case "$backend" in
  native|triton) ;;
  *)
    echo "verify-artifacts: AGX_WDDM_D3D11_BACKEND must be native or triton (got '$backend')" >&2
    exit 2 ;;
esac

fail=0
check() {  # check <file> <marker> <why>
  local f="$pkg/$1" marker="$2" why="$3"
  if [ ! -f "$f" ]; then
    echo "  MISSING FILE  $1" >&2; fail=1; return
  fi
  # NOT `grep -q`: with `set -o pipefail`, grep -q exits on first match and
  # closes the pipe, strings takes SIGPIPE, and the PIPELINE reports failure --
  # so a present marker reads as missing. Count instead; it drains the stream.
  local n
  n=$(strings -a "$f" 2>/dev/null | grep -cF "$marker" || true)
  if [ "${n:-0}" -gt 0 ]; then
    printf "  ok    %-24s %s\n" "$1" "$marker"
  else
    printf "  STALE %-24s missing %-38s (%s)\n" "$1" "$marker" "$why" >&2
    fail=1
  fi
}

check_exists() {  # check_exists <file> <why>
  local f="$pkg/$1" why="$2"
  if [ -f "$f" ]; then
    printf "  ok    %-24s present (%s)\n" "$1" "$why"
  else
    printf "  MISSING FILE  %-24s (%s)\n" "$1" "$why" >&2
    fail=1
  fi
}

forbid_marker() {  # forbid_marker <file> <marker> <why>
  local f="$pkg/$1" marker="$2" why="$3"
  [ -f "$f" ] || return 0
  local n
  n=$(strings -a "$f" 2>/dev/null | grep -cF "$marker" || true)
  if [ "${n:-0}" -gt 0 ]; then
    printf "  BAD   %-24s contains %-37s (%s)\n" "$1" "$marker" "$why" >&2
    fail=1
  fi
}

# Validate both registration sections, selected files and the native PE
# exports with the same rules used before signing. The shared D3DKMT code
# contains AuroraGpuBridge names in both binaries, even without DXVK.
driver=$(cd "$(dirname "$0")/../../drivers/AppleAgxWddm" && pwd)
python3 "$driver/render_inf.py" "$backend" --check "$pkg" || exit 1

echo "== artifact content verification (backend=$backend) =="
if [ "$backend" = native ]; then
  # Vulkan ICD
  check vulkan_asahi.dll       "vk_icdGetInstanceProcAddr"               "Vulkan ICD entry point"
  check vulkan_asahi.dll       "vk_icdNegotiateLoaderICDInterfaceVersion" "Vulkan ICD loader negotiation"
  check_exists asahi_d3dkmt_icd.json "Vulkan ICD manifest"
  forbid_marker AuroraD3D11.dll "dxvk_d3d11.dll"                         "DXVK reference in native AuroraD3D11.dll"
else
  # Borealis ICD (Triton runtime-resource bridge)
  check vulkan_asahi.dll       "BRIDGE REVOKED"        "bridge ABI v2 revocation"
  # Release builds omit diagnostic counters and routing log strings.
  check vulkan_asahi.dll "AuroraGpuResourceBridgeAcquireCurrentThread" "runtime allocation handoff"
  check vulkan_asahi.dll "AuroraGpuResourceBridgeCompleteCurrentThread" "runtime allocation completion"
  check vulkan_asahi.dll "No compression: Aurora runtime resource" "runtime-owned image handling"
  check_exists asahi_d3dkmt_icd.json "Vulkan ICD manifest"
  # renamed DXVK
  check dxvk_d3d11.dll         "Invalid Aurora runtime-owned texture" "dxvk patch 0007-aurora-runtime-owned-resource"
  check dxvk_d3d11.dll         "Invalid Aurora linear scanout texture" "dxvk patch 0005-umd-linear-scanout-import"
  check_exists dxvk_dxgi.dll "renamed DXVK DXGI"
  # Triton UMD
  check AuroraD3D11Triton.dll  "OpenAdapter10_2"       "UMD entry point"
  check AuroraD3D11Triton.dll  "AuroraGpuBridgeAcquireCurrentThread" "UMD bridge exports"
  # Do not require AGX_GPU_DIAG=2-only log strings here. Shipping that diagnostic
  # level solely to satisfy an artifact marker adds logging and formatting work
  # to the resource-handoff hot path, invalidating performance and idle-power
  # measurements. The bridge export above is present in release builds and is
  # the stable content proof for this component.
fi

if [ $fail -ne 0 ]; then
  echo >&2
  echo "verify-artifacts: STALE OR MISMATCHED ARTIFACTS (backend=$backend) -- refusing to ship." >&2
  if [ "$backend" = native ]; then
    echo "  If verifying a Triton stage, pass AGX_WDDM_D3D11_BACKEND=triton explicitly." >&2
    echo "  Rebuild the component that owns the missing marker. Note NOTHING" >&2
    echo "  rebuilds transitively in this repo:" >&2
    echo "    D3D11: set AURORA_D3D11_BUILD_DIR to the Mesa aurora_d3d11 build output" >&2
    echo "    ICD  : MESA_SOURCE=/tmp/mesa-pin TOOLCHAINS=~/Toolchains \\" >&2
    echo "           zsh gpu/honeykrisp-port/build-windows.sh arm64 d3dkmt" >&2
    echo "    pkg  : zsh tools/internal/driver/build-apple-agx-wddm-package.sh" >&2
  else
    echo "  Rebuild the component that owns the missing marker. Note NOTHING" >&2
    echo "  rebuilds transitively in this repo:" >&2
    echo "    DXVK : DXVK_SOURCE=/path/to/toolchains/src/dxvk TOOLCHAINS=~/Toolchains \\" >&2
    echo "           zsh gpu/dxvk-port/build-d3d11-windows.sh arm64 umd" >&2
    echo "    ICD  : MESA_SOURCE=/tmp/mesa-pin TOOLCHAINS=~/Toolchains \\" >&2
    echo "           zsh gpu/honeykrisp-port/build-windows.sh arm64 d3dkmt" >&2
    echo "    UMD  : zsh umd/build-macos.sh   (copies DXVK; does NOT build it)" >&2
    echo "    pkg  : AGX_WDDM_D3D11_BACKEND=triton zsh tools/internal/driver/build-apple-agx-wddm-package.sh" >&2
  fi
  exit 1
fi
echo "== all artifacts carry their expected code (backend=$backend) =="
