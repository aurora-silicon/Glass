#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Run a Windows binary in the INTERACTIVE desktop session and return its output.
#
# WHY THIS EXISTS: ssh lands in its own session with no desktop, and
# D3D11CreateDevice(HARDWARE) fails there for reasons that have nothing to do
# with the driver. Anything that touches the GPU, a window, or a swapchain has
# to run in session 1 on WinSta0 or the result is meaningless. A scheduled task
# with an Interactive principal is the only reliable way in without a
# third-party tool.
#
# Usage: run-in-session.sh <local-exe> [args...]
#   Copies <local-exe> to C:\aurora\tools\ and runs it, printing stdout+stderr.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
GUEST="${AURORA_GUEST:-j414s}"
USER_NAME="${AURORA_GUEST_USER:-auroratest}"
WAIT="${AURORA_RUN_WAIT:-20}"

exe="${1:-}"
[ -n "$exe" ] || { echo "usage: run-in-session.sh <local-exe> [args...]" >&2; exit 2; }
[ -f "$exe" ] || { echo "no such file: $exe" >&2; exit 2; }
shift || true
args="$*"
base="$(basename "$exe")"
stem="${base%.exe}"
env_prefix=""
if [ "${AGX_WDDM_D3D11_BACKEND+x}" = x ]; then
  case "$AGX_WDDM_D3D11_BACKEND" in
    native|triton)
      env_prefix="set AGX_WDDM_D3D11_BACKEND=$AGX_WDDM_D3D11_BACKEND&& " ;;
    *)
      echo "run-in-session: AGX_WDDM_D3D11_BACKEND must be native or triton (got '$AGX_WDDM_D3D11_BACKEND')" >&2
      exit 2 ;;
  esac
fi

scp -q -o ConnectTimeout=15 "$exe" "$GUEST:C:/aurora/tools/$base"

"$HERE/guest-ps.sh" "
  \$out = 'C:\\aurora\\logs\\${stem}.txt'
  Remove-Item \$out -EA SilentlyContinue
  \$cmd = '/c ${env_prefix}C:\\aurora\\tools\\$base $args > ' + \$out + ' 2>&1'
  \$a = New-ScheduledTaskAction -Execute 'cmd.exe' -Argument \$cmd
  \$p = New-ScheduledTaskPrincipal -UserId '$USER_NAME' -LogonType Interactive -RunLevel Highest
  \$s = New-ScheduledTaskSettingsSet -ExecutionTimeLimit (New-TimeSpan -Seconds $((WAIT + 5)))
  Register-ScheduledTask -TaskName 'AuroraRun_$stem' -Action \$a -Principal \$p -Settings \$s -Force | Out-Null
  Start-ScheduledTask -TaskName 'AuroraRun_$stem'
  \$deadline = (Get-Date).AddSeconds($WAIT)
  do {
    Start-Sleep -Milliseconds 500
    \$st = (Get-ScheduledTask -TaskName 'AuroraRun_$stem').State
  } while (\$st -ne 'Ready' -and (Get-Date) -lt \$deadline)
  if (Test-Path \$out) { Get-Content \$out } else { '(no output; task state ' + \$st + ')' }
  \$timedOut = \$st -ne 'Ready'
  if (\$timedOut) {
    Write-Output ('RUN_IN_SESSION TIMEOUT state=' + \$st + ' wait=${WAIT}s')
    Stop-ScheduledTask -TaskName 'AuroraRun_$stem' -ErrorAction SilentlyContinue
  }
  Unregister-ScheduledTask -TaskName 'AuroraRun_$stem' -Confirm:\$false -EA SilentlyContinue
  if (\$timedOut) { exit 124 }"
