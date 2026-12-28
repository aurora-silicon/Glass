#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Build (if needed), deploy and run the AppleAgxWddm diagnostics probe.
#
# THE TRAP THIS EXISTS TO PREVENT: the miniport only returns the big
# agxw_paging_diagnostics record when the caller passes its EXACT sizeof.
# A probe built against an older contract passes a smaller size, so the driver
# answers with the ordinary 48-byte adapter identity instead -- and the probe
# happily prints 7600 bytes of uninitialized stack as "all counters zero".
# That looks exactly like a driver that never did anything.
#
# So we always rebuild from the current header and refuse to run a probe whose
# reported record version/size does not match the tree.
#
# Usage: agx-probe.sh [--no-build] [probe args...]   (default: --paging-diagnostics)
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
PROBE="$REPO/build/apple-agx-wddm-tools/agxw-memory-probe.exe"
CONTRACT="$REPO/drivers/AppleAgxWddm/core/agxw_diagnostics.h"

build=1
if [ "${1:-}" = "--no-build" ]; then build=0; shift; fi
[ $# -gt 0 ] || set -- --paging-diagnostics

want_ver=$(grep -o 'AGXW_PAGING_DIAGNOSTICS_VERSION[[:space:]]*[0-9]*u' "$CONTRACT" | grep -o '[0-9]*' | head -1)
want_size=$(grep -o 'sizeof(struct agxw_paging_diagnostics) == [0-9]*' "$CONTRACT" | grep -o '[0-9]*$' | head -1)
echo "contract: paging diagnostics v${want_ver}, ${want_size} bytes" >&2

if [ "$build" = 1 ]; then
  AURORA_ASAHI_WORKSPACE="${AURORA_ASAHI_WORKSPACE:-$HOME/Developer/Asahi/windows-on-apple-silicon}" \
    zsh "$REPO/drivers/AppleAgxWddm/tools/build-memory-probe-macos.sh" >/dev/null
fi
[ -f "$PROBE" ] || { echo "no probe at $PROBE" >&2; exit 2; }

# Version-stamp the remote name so a stale copy can never be run by accident.
remote="C:\\aurora\\tools\\agxw-memory-probe-v${want_ver}.exe"
sum=$(shasum -a 256 "$PROBE" | cut -d' ' -f1)
echo "probe   : v${want_ver} sha256=${sum:0:16}..." >&2

"$HERE/guest-ps.sh" 'New-Item -ItemType Directory -Force -Path "C:\aurora\tools" | Out-Null' >/dev/null
scp -q -o ConnectTimeout=10 "$PROBE" "${AURORA_GUEST:-j414s}:C:/aurora/tools/agxw-memory-probe-v${want_ver}.exe"

out=$("$HERE/guest-ps.sh" "& '$remote' $* 2>&1 | Out-String -Width 4000")

# Refuse to report numbers from a record the driver did not actually fill.
hdr=$(printf '%s' "$out" | grep -m1 '^PAGING_DIAG ' || true)
if [ -n "$hdr" ]; then
  gotver=$(printf '%s' "$hdr" | sed -n 's/.* version=\([0-9]*\) .*/\1/p')
  gotsize=$(printf '%s' "$hdr" | sed -n 's/.* size=\([0-9]*\) .*/\1/p')
  if [ "$gotver" != "$want_ver" ] || [ "$gotsize" != "$want_size" ]; then
    echo "STALE RECORD: driver returned version=$gotver size=$gotsize, tree expects v$want_ver/$want_size" >&2
    echo "  -> the miniport fell back to the 48-byte adapter identity; every counter below is stack garbage." >&2
    echo "  -> rebuild the probe against the RUNNING driver's contract before believing any of it." >&2
    printf '%s\n' "$out"
    exit 4
  fi
  echo "record  : v$gotver/$gotsize bytes -- matches tree, counters are real" >&2
fi
echo >&2
printf '%s\n' "$out"
