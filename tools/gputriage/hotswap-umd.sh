#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Swap the USER-MODE graphics stack without a reboot, and without touching the
# devnode: stage the DLLs to a scratch dir, repoint the user-mode registrations
# at it, then restart the compositor so it reloads them.
#
# WHY: AppleAgxWddm.sys is the only kernel component in the package. The ICD
# (vulkan_asahi.dll), the D3D11 UMD (native AuroraD3D11.dll by default, or
# AuroraD3D11Triton.dll + dxvk pair with AGX_WDDM_D3D11_BACKEND=triton), and
# the ICD manifest are ALL user mode, loaded per-process by the D3D runtime and
# the Vulkan loader from paths held in the registry. Nothing about changing
# them requires PnP to rebind or the machine to cold boot -- the previous full
# cycle (build, no-GPU boot, deploy, GPU boot) cost ~10 minutes per iteration;
# this costs about one.
#
# NOT a substitute for a cold boot when:
#   - AppleAgxWddm.sys changed (kernel; use deploy-agx.sh + reboot-into.sh),
#   - you are testing StartDevice ordering, Mu handoff, initdata, or anything
#     that only happens once per boot,
#   - you need a clean per-boot log epoch (this deliberately rotates instead).
# hotswap-agx.sh is a different thing again: it rebinds the KERNEL driver via
# devnode disable/enable, and cannot swap a build that has already started.
#
# MEASURED SCOPE (2026-08-15, verified by reading dwm.exe's loaded modules):
#   vulkan_asahi.dll  HOTSWAPS  -- the Vulkan loader honours VulkanDriverName /
#                                 the Khronos ICD path, so DWM loaded it from
#                                 C:\AuroraDeploy\umd-hot.
#   AuroraD3D11.dll / AuroraD3D11Triton.dll / dxvk_*.dll  DO NOT  -- DWM kept
#                                 loading the D3D11 UMD from the DriverStore
#                                 package dir even with UserModeDriverName
#                                 repointed. The D3D runtime does not honour a
#                                 UMD outside the installed package, and Triton
#                                 loads its DXVK pair from its OWN directory.
#
# So this is the fast path for HONEYKRISP/ICD work (the bridge, the VMA arena,
# hk_AllocateMemory -- i.e. most current iteration): ~1 minute instead of ~10.
# A D3D11 UMD change still needs deploy-agx.sh + a cold boot. ALWAYS confirm
# what actually loaded before trusting a hotswap measurement:
#   Get-Process dwm | %{ $_.Modules } | ? { $_.ModuleName -match "vulkan_asahi|AuroraD3D11|dxvk" }
#
# The DriverStore copy is never modified: we point the registrations elsewhere,
# so `--revert` restores the installed package exactly. Note deploy-agx.sh also
# repoints everything back to the DriverStore, so a later full deploy
# automatically undoes this.
#
# Usage: [AGX_WDDM_D3D11_BACKEND=native|triton] hotswap-umd.sh <stage-dir>
#        [AGX_WDDM_D3D11_BACKEND=native|triton] hotswap-umd.sh --revert
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
GUEST="${AURORA_GUEST:-j414s}"
backend="${AGX_WDDM_D3D11_BACKEND-native}"
case "$backend" in
  native)
    UMD_DLL="AuroraD3D11.dll"
    UMD_STEM="AuroraD3D11"
    UMD_FILES=(vulkan_asahi.dll AuroraD3D11.dll asahi_d3dkmt_icd.json)
    ;;
  triton)
    UMD_DLL="AuroraD3D11Triton.dll"
    UMD_STEM="AuroraD3D11Triton"
    UMD_FILES=(vulkan_asahi.dll dxvk_d3d11.dll dxvk_dxgi.dll AuroraD3D11Triton.dll asahi_d3dkmt_icd.json)
    ;;
  *)
    echo "hotswap-umd: AGX_WDDM_D3D11_BACKEND must be native or triton (got '$backend')" >&2
    exit 2 ;;
esac
# A FRESH directory per swap. Reusing one path fails on the second swap:
# dwm/LogonUI have the DLLs mapped, so scp gets "dest open ... Failure" (Windows
# refuses to overwrite an image in use). A new dir sidesteps it entirely, and the
# registrations are repointed at the new dir anyway. Measured 2026-08-15.
REMOTE_TAG="$(date +%H%M%S)"
REMOTE_DIR="C:\\AuroraDeploy\\umd-hot-${REMOTE_TAG}"
REMOTE_DIR_FWD="C:/AuroraDeploy/umd-hot-${REMOTE_TAG}"

restart_compositor() {
  # DWM respawns automatically; killing it is how a new UMD gets loaded. LogonUI
  # is a CLIENT of DWM (same session), so it is restarted too -- otherwise it
  # keeps the old DLLs mapped and its own device alive.
  "$HERE/guest-ps.sh" '
    foreach ($n in "dwm","LogonUI") {
      Get-Process $n -EA SilentlyContinue | ForEach-Object {
        try { Stop-Process -Id $_.Id -Force -EA Stop; "    killed $n (pid " + $_.Id + ")" }
        catch { "    could not kill $n : " + $_.Exception.Message }
      }
    }
    Start-Sleep -Seconds 5
    foreach ($n in "dwm","LogonUI") {
      $p = Get-Process $n -EA SilentlyContinue | Select-Object -First 1
      if ($p) { "    {0} respawned pid={1} start={2:HH:mm:ss}" -f $n,$p.Id,$p.StartTime }
      else    { "    {0} NOT running" -f $n }
    }'
}

if [ "${1:-}" = "--revert" ]; then
  echo "==> reverting user-mode registrations to the installed package (backend=$backend)"
  AGX_WDDM_D3D11_BACKEND="$backend" "$HERE/repoint-registrations.sh"
  echo "==> restarting compositor"
  restart_compositor
  exit 0
fi

stage="${1:?usage: hotswap-umd.sh <stage-dir> | --revert}"
pkg="$stage/package"
[ -d "$pkg" ] || { echo "no package/ under $stage" >&2; exit 2; }
python3 "$HERE/../../drivers/AppleAgxWddm/render_inf.py" "$backend" --check "$pkg"
if [ -f "$pkg/AuroraD3D12.dll" ]; then
  UMD_FILES+=(AuroraD3D12.dll AuroraD3D12_arm64.dll AuroraD3D12_ec.dll)
fi

echo "==> staging user-mode files to $REMOTE_DIR (backend=$backend)"
"$HERE/guest-ps.sh" "New-Item -ItemType Directory -Path '$REMOTE_DIR' -Force | Out-Null; 'ready'" >/dev/null
for f in "${UMD_FILES[@]}"; do
  scp -o ConnectTimeout=10 -q "$pkg/$f" "$GUEST:$REMOTE_DIR_FWD/$f" || { echo "scp failed: $f" >&2; exit 3; }
  echo "    staged $f"
done

echo "==> repointing user-mode registrations (kernel ImagePath untouched)"
"$HERE/guest-ps.sh" "
\$ErrorActionPreference = 'Stop'
\$node = Get-PnpDevice -PresentOnly -InstanceId 'ACPI\\NTAS0024\\0'
if (\$node.Service -ne 'AppleAgxWddm') { throw 'Expected the NTAS0024 AppleAgxWddm lab device' }
\$dir  = '$REMOTE_DIR'
\$icd  = Join-Path \$dir 'asahi_d3dkmt_icd.json'
\$umd  = Join-Path \$dir '$UMD_DLL'
\$d3d12 = Join-Path \$dir 'AuroraD3D12.dll'
\$hasD3d12 = Test-Path -LiteralPath \$d3d12 -PathType Leaf
\$umdList = if (\$hasD3d12) { [string[]]@(\$umd,\$umd,\$umd,\$d3d12) } else { [string[]]@(\$umd,\$umd,\$umd) }
\$instList = if (\$hasD3d12) { [string[]]@('$UMD_STEM','$UMD_STEM','$UMD_STEM','AuroraD3D12') } else { [string[]]@('$UMD_STEM','$UMD_STEM','$UMD_STEM') }
\$drv  = (Get-ItemProperty -LiteralPath 'HKLM:\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\NTAS0024\\0').Driver
if (-not \$drv) { throw 'No display class key on NTAS0024' }
\$ck   = 'SYSTEM\\CurrentControlSet\\Control\\Class\\' + \$drv
\$c = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey(\$ck, \$true)
\$c.SetValue('UserModeDriverName', \$umdList, [Microsoft.Win32.RegistryValueKind]::MultiString)
\$c.SetValue('InstalledDisplayDrivers', \$instList, [Microsoft.Win32.RegistryValueKind]::MultiString)
\$c.SetValue('VulkanDriverName', \$icd, [Microsoft.Win32.RegistryValueKind]::String)
\$c.Flush(); \$c.Close()
\$v = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey('SOFTWARE\\Khronos\\Vulkan\\Drivers', \$true)
foreach (\$n in @(\$v.GetValueNames())) {
  if ([IO.Path]::GetFileName(\$n) -eq 'asahi_d3dkmt_icd.json') { \$v.DeleteValue(\$n, \$false) }
}
\$v.SetValue(\$icd, 0, [Microsoft.Win32.RegistryValueKind]::DWord)
\$v.Flush(); \$v.Close()
'    UserModeDriverName      -> ' + (\$umdList -join ', ')
'    InstalledDisplayDrivers -> ' + (\$instList -join ', ')
'    VulkanDriverName        -> ' + \$icd
'    Khronos ICD             -> ' + \$icd"

echo "==> rotating guest logs (clean epoch for this swap)"
"$HERE/guest-ps.sh" "
  # triton.log MUST be here: TR_LOG lines carry no timestamp, so a log that
  # spans swaps cannot be time-scoped and its counts silently mix builds.
  \$paths = @('C:\dxvklogs\*.log',
             'C:\aurora\logs\triton.log',
             'C:\aurora\logs\triton-abort.log',
             'C:\aurora\logs\agx_d3dkmt_fail.log',
             'C:\aurora\logs\agx-pack-assert.log',
             'C:\ProgramData\AuroraSilicon\honeykrisp-va.log',
             'C:\ProgramData\AuroraSilicon\honeykrisp-gpuva-guard.log',
             'C:\ProgramData\AuroraSilicon\kif-probe.log')
  \$n = 0
  foreach (\$p in \$paths) { Get-Item \$p -EA SilentlyContinue | ForEach-Object { Move-Item \$_.FullName (\$_.FullName + '.prev') -Force -EA SilentlyContinue; \$n++ } }
  \$epochPath = 'C:\aurora\logs\gpu-log-epoch.txt'
  if (Test-Path -LiteralPath \$epochPath) { Move-Item \$epochPath (\$epochPath + '.prev') -Force }
  \$epoch = [guid]::NewGuid().ToString('D')
  @('kind=umd-hotswap', 'backend=$backend', ('utc=' + [DateTime]::UtcNow.ToString('o')), ('epoch=' + \$epoch)) |
    Set-Content -LiteralPath \$epochPath -Encoding Ascii
  Write-VolumeCache -DriveLetter C
  \"    rotated \$n log file(s); backend=$backend; epoch=\$epoch\""

echo "==> restarting compositor to load the new user-mode stack"
restart_compositor
echo "==> done. Verify with: tools/gputriage/check-compositor-health.sh 1"
