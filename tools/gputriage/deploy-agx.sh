#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Install a staged AppleAgxWddm package on the guest and prove it will bind on
# the NEXT boot. Install -> purge older packages -> verify Best Ranked. It never
# reboots and never restarts the devnode: that is a separate, explicit step.
#
# WHY THIS ORDER
#   pnputil's /install triggers an automatic devnode restart. If the GPU node is
#   live, that restart races the driver's own start and the start is cancelled
#   (STATUS_CANCELLED), which looks exactly like a driver bug. So deploy with the
#   GPU absent or stopped, then COLD BOOT. Never substitute /restart-device.
#   (memory: driver-deploy-order-install-purge-coldboot)
#
#   Older packages must be deleted, not merely outranked. Windows picks the Best
#   Ranked match at enumeration, and a leftover package with an equal or better
#   rank silently wins -- you then measure the OLD driver and conclude the fix
#   did nothing. (memory: verify-driver-installs-by-measuring-running-code)
#
# Usage: [AGX_WDDM_D3D11_BACKEND=native|triton] deploy-agx.sh <stage-dir>
#        e.g. deploy-agx.sh build/apple-agx-wddm-stage-308
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
GUEST="${AURORA_GUEST:-j414s}"

stage="${1:-}"
[ -n "$stage" ] || { echo "usage: deploy-agx.sh <stage-dir>" >&2; exit 2; }
[ -d "$stage/package" ] || { echo "no package/ under $stage" >&2; exit 2; }

backend="${AGX_WDDM_D3D11_BACKEND-native}"
inf="$stage/package/AppleAgxWddm.inf"
# This legacy utility rewrites the NTAS0024 class key. Share package checks
# with the signer and refuse mismatched files before contacting Windows.
python3 "$REPO/drivers/AppleAgxWddm/render_inf.py" "$backend" --check "$stage/package"
if [ "$backend" = native ]; then
  sync_bundle=(AuroraD3D11.dll)
else
  sync_bundle=(AuroraD3D11Triton.dll dxvk_d3d11.dll dxvk_dxgi.dll)
fi
sync_bundle+=(vulkan_asahi.dll asahi_d3dkmt_icd.json)
if [ -f "$stage/package/AuroraD3D12.dll" ]; then
  sync_bundle+=(AuroraD3D12.dll AuroraD3D12_arm64.dll AuroraD3D12_ec.dll)
fi
ps_join() {
  local out="" item
  for item in "$@"; do
    out="${out:+$out, }'$item'"
  done
  printf '%s' "$out"
}
ps_sync_bundle=$(ps_join "${sync_bundle[@]}")

ver=$(grep -i '^DriverVer' "$inf" | head -1 | sed 's/.*,//' | tr -d ' \r')
echo "package : $stage"
echo "version : $ver"
echo "backend : $backend"

# 1. Refuse to deploy onto a live GPU node.
state=$("$HERE/guest-ps.sh" '
  if (Get-PnpDevice -PresentOnly -ErrorAction Stop | Where-Object {
    $_.InstanceId -like "ACPI\AURAAGX0\*" -or
    ($_.Service -eq "AppleAgxWddm" -and $_.InstanceId -ne "ACPI\NTAS0024\0")
  }) {
    "UNIFIED"
    return
  }
  $d = Get-PnpDevice -InstanceId "ACPI\NTAS0024\0" -ErrorAction SilentlyContinue
  if ($d) { $d.Problem } else { "ABSENT" }' | tr -d '\r' | head -1)
echo "gpu node: $state"
case "$state" in
  UNIFIED)
    echo "This NTAS0024 lab helper cannot rewrite the unified AGX adapter. Install the signed INF with PnP." >&2
    exit 3 ;;
  CM_PROB_NONE)
    # The refusal exists because pnputil /install triggers an automatic devnode
    # restart that races the driver's own start. Measured on this target that
    # restart does NOT happen for this package, so an operator who knows the
    # node will not be hot-restarted can stage onto a live GPU and cold boot
    # afterwards. Still opt-in: the default stays the safe path.
    if [ "${AURORA_ALLOW_LIVE_DEPLOY:-0}" = "1" ]; then
      echo "gpu node: LIVE, staging anyway (AURORA_ALLOW_LIVE_DEPLOY=1)"
      echo "  the devnode is NOT restarted; a cold boot is still required"
    else
      echo "REFUSING: the GPU devnode is live. Boot a no-GPU profile first," >&2
      echo "  e.g. abg boot run --profile internal-storage-gpu-noacpi --no-gpu-initdata" >&2
      echo "  (or set AURORA_ALLOW_LIVE_DEPLOY=1 if this node will not hot-restart)" >&2
      exit 3
    fi ;;
  ABSENT|CM_PROB_PHANTOM) ;;
  *) echo "Refusing unrecognized GPU state: $state" >&2; exit 3 ;;
esac

# A no-GPU ACPI profile leaves the prior NTAS0024 devnode as a phantom. Merely
# staging a newer package against that phantom preserves its old driver-node
# metadata across the next enumeration: measured after the 0.1.659 deploy, the
# service loaded the new SYS while DEVPKEY_Device_DriverInfPath still named the
# removed 0.1.658 package. Remove the absent node now; the next real ACPI
# enumeration will create it cleanly and select the sole remaining package.
if [ "$state" = CM_PROB_PHANTOM ]; then
  echo "removing stale phantom driver node ..."
  "$HERE/guest-ps.sh" '
    pnputil /remove-device "ACPI\NTAS0024\0" 2>&1 |
      ForEach-Object { "  " + $_ }' || true
  remaining=$("$HERE/guest-ps.sh" '
    $d = Get-PnpDevice -InstanceId "ACPI\NTAS0024\0" -ErrorAction SilentlyContinue
    if ($d) { $d.Problem } else { "ABSENT" }' | tr -d '\r' | head -1)
  [ "$remaining" = ABSENT ] || {
    echo "REFUSING: NTAS0024 remained after phantom removal ($remaining)" >&2
    exit 4
  }
fi

# 2. Copy the package over.
remote="C:\\AuroraDeploy\\agxw-$ver"
echo "copying to $remote ..."
"$HERE/guest-ps.sh" "
  \$p = '$remote'
  if (Test-Path -LiteralPath \$p) { Remove-Item -LiteralPath \$p -Recurse -Force }
  New-Item -ItemType Directory -Force -Path \$p | Out-Null" >/dev/null
scp -q -o ConnectTimeout=10 -r "$stage/package/." "$GUEST:/C:/AuroraDeploy/agxw-$ver/"

# 3. Install, then delete every other AppleAgxWddm package, then prove ranking.
"$HERE/guest-ps.sh" "
\$ErrorActionPreference = 'Continue'
\$inf = Join-Path '$remote' '$(basename "$inf")'
Write-Output '--- add-driver ---'
\$add = (pnputil /add-driver \$inf /install 2>&1) -join \"\`n\"
\$add -split \"\`n\" | ForEach-Object { '  ' + \$_ }
\$published = if (\$add -match 'Published Name:\s*(oem\d+\.inf)') {
  \$Matches[1]
} else { '' }
if (-not \$published) { throw 'pnputil did not report the installed Published Name' }
Write-Output ('  selected=' + \$published)

Write-Output ''
Write-Output '--- installed AppleAgxWddm packages ---'
\$txt = (pnputil /enum-drivers /class Display 2>&1) -join \"\`n\"
\$blocks = \$txt -split \"(?m)^Published Name:\" | Where-Object { \$_ -match 'appleagxwddm' }
\$mine = @()
foreach (\$b in \$blocks) {
  \$name = (\$b -split \"\`n\")[0].Trim()
  \$v = if (\$b -match 'Driver Version:\s*\S+\s+(\S+)') { \$Matches[1] } else { '?' }
  \$mine += [pscustomobject]@{ Name = \$name; Version = \$v }
  Write-Output ('  ' + \$name + '  ' + \$v)
}

Write-Output ''
Write-Output '--- purging older AppleAgxWddm packages ---'
foreach (\$m in \$mine) {
  if (\$m.Name -ne \$published) {
    Write-Output ('  delete ' + \$m.Name + ' (' + \$m.Version +
                 '; keeping ' + \$published + ')')
    pnputil /delete-driver \$m.Name /uninstall /force 2>&1 | ForEach-Object { '    ' + \$_ }
  }
}

Write-Output ''
Write-Output '--- remaining AppleAgxWddm packages ---'
\$txt = (pnputil /enum-drivers /class Display 2>&1) -join \"\`n\"
\$left = \$txt -split \"(?m)^Published Name:\" | Where-Object { \$_ -match 'appleagxwddm' }
foreach (\$b in \$left) {
  \$name = (\$b -split \"\`n\")[0].Trim()
  \$v = if (\$b -match 'Driver Version:\s*\S+\s+(\S+)') { \$Matches[1] } else { '?' }
  Write-Output ('  ' + \$name + '  ' + \$v)
}
Write-Output ('  COUNT=' + @(\$left).Count)
"
echo
# The old split-adapter packages authored a GLOBAL GraphicsDrivers value. INF
# DelReg is the right declarative cleanup, but SetupAPI reference-counts global
# registry writes by driver-package source. This target has accumulated many
# historical packages and setupapi.dev.log records the deletion being refused
# as "still in use by N sources" even after pnputil purges every older active
# AppleAgxWddm package. Leaving it set defeats the standard WDDM POST handoff:
# BasicDisplay cannot adopt the framebuffer after NTAS0024 stops, so WARP has
# no display owner. Perform the one-time migration explicitly after the purge,
# flush it, and fail the deployment if the exact value survives. New installs
# never create the value; this only repairs machines upgraded from <=0.1.649.
echo "--- removing obsolete global POST suppressor ---"
"$HERE/guest-ps.sh" '
$ErrorActionPreference = "Stop"
$key = "HKLM:\SYSTEM\CurrentControlSet\Control\GraphicsDrivers"
$name = "DisableAutoAcpiPostDeivce"
$props = Get-ItemProperty -LiteralPath $key -EA Stop
$before = if ($props.PSObject.Properties.Name -contains $name) {
  $props.$name
} else { $null }
if ($null -ne $before) {
  Remove-ItemProperty -LiteralPath $key -Name $name -Force
}
$rk = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey(
  "SYSTEM\CurrentControlSet\Control\GraphicsDrivers", $true)
if ($rk) { $rk.Flush(); $rk.Close() }
$props = Get-ItemProperty -LiteralPath $key -EA Stop
$after = if ($props.PSObject.Properties.Name -contains $name) {
  $props.$name
} else { $null }
if ($null -ne $after) {
  throw ("obsolete POST suppressor survived cleanup: " + $after)
}
"POST suppressor absent (was {0}); registry flushed" -f $(if ($null -eq $before) { "absent" } else { $before })'

# Installing into a new DriverStore directory and purging the old ones leaves
# the service ImagePath, the Vulkan ICD registration and UserModeDriverName all
# pointing at deleted directories -- see repoint-registrations.sh for what each
# one breaks. Never skip this: two of the three fail SILENTLY by running the
# previous build.
# NOT `|| true`. A repoint that fails leaves ImagePath aimed at the directory
# this deploy just deleted, so the next boot comes up CM_PROB_DRIVER_FAILED_LOAD
# with the GPU absent -- and because D3D11CreateDevice then silently succeeds on
# Microsoft Basic Render, every GPU measurement taken afterwards is of WARP, not
# of this driver. That cost a boot on 2026-08-15: the repoint timed out, printed
# nothing, `|| true` swallowed it, and the deploy still said "Deployed."
if ! AGX_WDDM_D3D11_BACKEND="$backend" "$HERE/repoint-registrations.sh"; then
    echo >&2
    echo "DEPLOY FAILED: registrations were NOT repointed." >&2
    echo "  The package is installed but the driver cannot load. Fix with:" >&2
    echo "    AGX_WDDM_D3D11_BACKEND=$backend tools/gputriage/repoint-registrations.sh" >&2
    echo "  Do NOT boot to test until it reports every registration ok." >&2
    exit 6
fi

# Prove it, rather than trusting the apply pass we just ran.
if ! AGX_WDDM_D3D11_BACKEND="$backend" "$HERE/repoint-registrations.sh" --check; then
    echo "DEPLOY FAILED: registrations still stale after repoint." >&2
    exit 7
fi

# A devnode keeps the binding it was configured with. Installing a package does
# NOT re-bind an already-configured device, so after install+purge the GPU
# devnode can still name a package this deploy just DELETED. Measured
# 2026-08-18: the store held exactly one package (oem210.inf, 0.1.529) while
# ACPI\NTAS0024\0 still reported inf=oem182.inf ver=0.1.496 and
# System32\drivers\AppleAgxWddm.sys was MISSING -- a whole session of
# black-desktop work was measured against a driver that no longer existed on
# disk. Rebinding happens at ENUMERATION, so the fix is to delete the devnode
# here and let the cold boot enumerate it fresh against Best Ranked.
echo "--- checking devnode binding ---"
"$HERE/guest-ps.sh" "
\$id = 'ACPI\\NTAS0024\\0'
\$dev = Get-PnpDevice -InstanceId \$id -EA SilentlyContinue
if (-not \$dev) { Write-Output '  devnode absent; nothing bound (fresh bind at boot)'; exit 0 }
\$inf = (Get-PnpDeviceProperty -InstanceId \$id -KeyName DEVPKEY_Device_DriverInfPath -EA SilentlyContinue).Data
\$dv  = (Get-PnpDeviceProperty -InstanceId \$id -KeyName DEVPKEY_Device_DriverVersion  -EA SilentlyContinue).Data
Write-Output ('  bound: inf=' + \$inf + ' ver=' + \$dv)
\$store = (pnputil /enum-drivers | Out-String)
\$gone  = \$inf -and (\$store -notmatch [regex]::Escape(\$inf))
if ((\$dv -ne '$ver') -or \$gone) {
  Write-Output ('  STALE (expected $ver' + \$(if (\$gone) { '; bound package no longer in store' } else { '' }) + ') -- removing devnode so it re-enumerates')
  pnputil /remove-device \$id 2>&1 | ForEach-Object { '    ' + \$_ }
} else {
  Write-Output '  binding matches the installed package'
}" || echo "WARNING: devnode binding check failed" >&2

# InstalledDisplayDrivers is a basename table. On this Windows build the D3D
# runtime resolves that legacy table from System32 even though the parallel
# UserModeDriverName entries are absolute DriverStore paths. Leaving an older
# System32 copy produced a split stack: 0.1.658 Triton with the 0.1.659 KMD and
# backend, and every hardware CreateDevice failed before presentation. Because
# this deployer already refuses a live GPU, no AGX client can have these files
# mapped. Stage and hash the complete bundle before replacing any member, then
# verify the final set byte-for-byte so a partial update can never be booted.
echo
echo "--- synchronizing legacy System32 render bundle (backend=$backend) ---"
"$HERE/guest-ps.sh" "
\$ErrorActionPreference = 'Stop'
\$source = '$remote'
\$destination = Join-Path \$env:SystemRoot 'System32'
\$members = @(
  $ps_sync_bundle
)
foreach (\$name in \$members) {
  \$from = Join-Path \$source \$name
  \$temp = Join-Path \$destination (\$name + '.aurora-new')
  if (-not (Test-Path -LiteralPath \$from -PathType Leaf)) {
    throw ('missing render-bundle source ' + \$from)
  }
  Copy-Item -LiteralPath \$from -Destination \$temp -Force
  if ((Get-FileHash -LiteralPath \$from -Algorithm SHA256).Hash -ne
      (Get-FileHash -LiteralPath \$temp -Algorithm SHA256).Hash) {
    throw ('staged render-bundle hash mismatch for ' + \$name)
  }
}
foreach (\$name in \$members) {
  \$temp = Join-Path \$destination (\$name + '.aurora-new')
  \$to = Join-Path \$destination \$name
  Move-Item -LiteralPath \$temp -Destination \$to -Force
}
Write-VolumeCache -DriveLetter C
foreach (\$name in \$members) {
  \$from = Join-Path \$source \$name
  \$to = Join-Path \$destination \$name
  \$want = (Get-FileHash -LiteralPath \$from -Algorithm SHA256).Hash
  \$got = (Get-FileHash -LiteralPath \$to -Algorithm SHA256).Hash
  if (\$want -ne \$got) {
    throw ('installed render-bundle hash mismatch for ' + \$name)
  }
  Write-Output ('  ' + \$name + ' ' + \$got)
}
"

# Begin every installed version with a provably empty guest log epoch. The
# guest is reset at the m1n1 level, so deleting files without flushing NTFS can
# resurrect their directory entries on the next boot and mix two driver builds
# into one apparently current log. Fail the deploy if either deletion or the
# durable epoch marker cannot be verified.
echo
echo "--- clearing guest GPU logs (new measurement epoch) ---"
"$HERE/guest-ps.sh" "
\$ErrorActionPreference = 'Stop'
\$paths = @(
  'C:\dxvklogs\*.log*',
  'C:\aurora\logs\gpu-log-epoch.txt*',
  'C:\aurora\logs\triton.log*',
  'C:\aurora\logs\triton-abort.log*',
  'C:\aurora\logs\*_d3d11.log*',
  'C:\aurora\logs\*_dxgi.log*',
  'C:\aurora\logs\*triton.log*',
  'C:\aurora\logs\agx_d3dkmt_fail.log*',
  'C:\aurora\logs\agx_d3dkmt_sync.log*',
  'C:\aurora\logs\agx-pack-assert.log*',
  'C:\aurora\logs\autoprobe.txt*',
  'C:\ProgramData\AuroraSilicon\honeykrisp-va.log*',
  'C:\ProgramData\AuroraSilicon\honeykrisp-gpuva-guard.log*',
  'C:\ProgramData\AuroraSilicon\kif-probe.log*'
)
\$cleared = 0
foreach (\$path in \$paths) {
  foreach (\$item in @(Get-Item -Path \$path -ErrorAction SilentlyContinue)) {
    Remove-Item -LiteralPath \$item.FullName -Force
    \$cleared++
  }
}
Write-VolumeCache -DriveLetter C
\$left = @(foreach (\$path in \$paths) {
  Get-Item -Path \$path -ErrorAction SilentlyContinue
})
if (\$left.Count -ne 0) {
  throw ('GPU log clear verification failed: ' +
         ((\$left.FullName) -join ', '))
}
\$epochDir = 'C:\aurora\logs'
New-Item -ItemType Directory -Force -Path \$epochDir | Out-Null
\$epoch = [guid]::NewGuid().ToString('D')
@('kind=deploy', 'driver=$ver', 'backend=$backend',
  ('utc=' + [DateTime]::UtcNow.ToString('o')), ('epoch=' + \$epoch)) |
  Set-Content -LiteralPath (Join-Path \$epochDir 'gpu-log-epoch.txt') -Encoding Ascii
Write-VolumeCache -DriveLetter C
\$marker = Get-Content -LiteralPath (Join-Path \$epochDir 'gpu-log-epoch.txt')
if (\$marker -notcontains 'driver=$ver') {
  throw 'GPU log epoch marker verification failed'
}
Write-Output ('  cleared ' + \$cleared +
              ' log file(s); verified empty; backend=$backend; epoch=' + \$epoch)
"

# The devnode must come up ENABLED on the next boot, whoever disabled it.
#
# Disable-PnpDevice persists the stop as ConfigFlags=1, and a boot that comes up
# with the GPU disabled leaves the panel black -- there is no Basic Display to
# fall back to on this platform, so the user simply loses their screen. That
# happened three times in one session because the clear lived in reboot-into.sh
# AFTER the shutdown, behind an ssh probe that fails once the guest is down, so
# it silently never ran.
#
# Clear it here instead, where the guest is definitely still up, and VERIFY the
# readback rather than trusting the write: these sessions end in an m1n1-level
# reset and Windows never writes the hive on a hard reset, so an unflushed or
# failed write is lost without a word.
echo "--- ensuring the devnode comes up enabled next boot ---"
"$HERE/guest-ps.sh" '
  try {
    $k = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey(
           "SYSTEM\CurrentControlSet\Enum\ACPI\NTAS0024\0", $true)
    if ($k -eq $null) { "  FAILED: enum key not found"; exit }
    $k.SetValue("ConfigFlags", 0, [Microsoft.Win32.RegistryValueKind]::DWord)
    $k.Flush()
    $read = $k.GetValue("ConfigFlags", -1)
    $k.Close()
    if ($read -eq 0) { "  ConfigFlags=0 written and verified" }
    else { "  FAILED: ConfigFlags reads back " + $read }
  } catch { "  FAILED: " + $_.Exception.Message }' | sed 's/^/  /'

echo "Deployed. The devnode was NOT restarted -- cold boot to bind:"
echo "  abg boot run --profile internal-storage --gpu-initdata"
