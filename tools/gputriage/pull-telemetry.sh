#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Pull an AppleDisplay/AGX REG_BINARY telemetry record off the guest and decode
# it locally with the matching tools/decode-*.py.
#
# The record lives under the ACTIVE devnode's Device Parameters key. Reading the
# "newest looking" key is a known trap: phantom devnodes keep stale, shorter,
# older-version records that decode into a confident wrong answer (see memory
# wifi-telemetry-stale-record-trap). So we default to the devnode that PnP
# reports as OK, and print the record length + version so a mismatch is visible.
#
# Usage:
#   pull-telemetry.sh                 # runtime record off the live display devnode
#   pull-telemetry.sh start           # start record
#   pull-telemetry.sh runtime <dev>   # explicit devnode, e.g. ACPI\NTAS0024\0
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
OUTDIR="${AURORA_TRIAGE_OUT:-$REPO/build/gputriage}"
mkdir -p "$OUTDIR"

kind="${1:-runtime}"
devnode="${2:-}"

case "$kind" in
  runtime) value="AppleDisplayRuntimeTelemetryV1"; decoder="decode-apple-display-runtime-telemetry.py" ;;
  start)   value="AppleDisplayStartTelemetryV1";   decoder="decode-apple-display-start-telemetry.py" ;;
  srccensus) value="AppleDisplaySourceModeCensusV1"; decoder="decode-apple-display-mode-set-census.py" ;;
  tgtcensus) value="AppleDisplayTargetModeCensusV1"; decoder="decode-apple-display-mode-set-census.py" ;;
  *) echo "unknown record kind: $kind" >&2; exit 2 ;;
esac

# Resolve the live devnode unless the caller pinned one.
if [ -z "$devnode" ]; then
  devnode=$("$HERE/guest-ps.sh" '
    $d = Get-PnpDevice -Class Display -ErrorAction SilentlyContinue |
         Where-Object { $_.Problem -eq "CM_PROB_NONE" -and $_.InstanceId -like "ACPI\NTAS*" } |
         Select-Object -First 1
    if ($d) { Write-Output $d.InstanceId }' | tr -d '\r' | head -1)
  [ -n "$devnode" ] || { echo "no display devnode with CM_PROB_NONE -- driver is not started" >&2; exit 3; }
fi

echo "devnode : $devnode" >&2
echo "value   : $value" >&2

hex=$("$HERE/guest-ps.sh" "
  \$p = 'HKLM:\SYSTEM\CurrentControlSet\Enum\\$devnode\Device Parameters'
  if (-not (Test-Path -LiteralPath \$p)) { Write-Output 'ERR:nokey'; exit }
  \$v = (Get-Item -LiteralPath \$p).GetValue('$value')
  if (\$null -eq \$v) { Write-Output 'ERR:novalue'; exit }
  -join (\$v | ForEach-Object { \$_.ToString('x2') })" | tr -d '\r \n')

case "$hex" in
  ERR:nokey)   echo "device key not found: $devnode" >&2; exit 4 ;;
  ERR:novalue) echo "$value not published under $devnode -- driver never wrote it" >&2; exit 5 ;;
  "")          echo "empty read for $value" >&2; exit 6 ;;
esac

stamp=$(date +%Y%m%d-%H%M%S)
bin="$OUTDIR/${kind}-${stamp}.bin"
printf '%s' "$hex" | xxd -r -p > "$bin"
echo "bytes   : $(wc -c < "$bin" | tr -d ' ')  -> $bin" >&2
echo >&2

python3 "$REPO/tools/$decoder" --raw "$bin"
