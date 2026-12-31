#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Point every AppleAgxWddm registration at the package that is actually installed.
#
# WHY THIS EXISTS: pnputil installs a new package into a NEW DriverStore
# directory, and purging the old packages deletes the directories they lived in
# -- but three registrations keep pointing at the deleted directory, and nothing
# updates them unless PnP performs a full rebind. All three bit in one session:
#
#   1. Services\AppleAgxWddm\ImagePath
#        -> the driver never loads AT ALL. CM_PROB_DRIVER_FAILED_LOAD with
#           Kernel-PnP status 0xC000026C, and DriverEntry never executes, so it
#           looks exactly like a code regression. Hours were spent diffing PE
#           imports, sections, checksums, CFG config and signatures of a binary
#           Windows was never even opening.
#   2. SOFTWARE\Khronos\Vulkan\Drivers
#        -> Vulkan silently loads the OLD honeykrisp ICD, so a freshly deployed
#           Mesa/honeykrisp fix appears to do nothing.
#   3. Class\{4d36e968-...}\NNNN UserModeDriverName
#        -> DWM silently loads the OLD user-mode driver, so a freshly deployed
#           UMD fix appears to do nothing.
#
# Symptoms 2 and 3 are the dangerous ones: everything "works", the counters just
# report the previous build's behaviour, and you conclude the fix failed.
#
# Everything is flushed because these sessions end with an m1n1-level reset and
# Windows never writes the registry hive on a hard reset.
#
# Usage: [AGX_WDDM_D3D11_BACKEND=native|triton] repoint-registrations.sh          # repoint + report
#        [AGX_WDDM_D3D11_BACKEND=native|triton] repoint-registrations.sh --check  # report only, non-zero if stale
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MODE="${1:-apply}"
case "$MODE" in
  apply|--check) ;;
  *)
    echo "usage: repoint-registrations.sh [--check]" >&2
    exit 2 ;;
esac

backend="${AGX_WDDM_D3D11_BACKEND-native}"
case "$backend" in
  native)
    UMD_DLL="AuroraD3D11.dll"
    UMD_STEM="AuroraD3D11"
    OTHER_UMD_DLL="AuroraD3D11Triton.dll"
    ;;
  triton)
    UMD_DLL="AuroraD3D11Triton.dll"
    UMD_STEM="AuroraD3D11Triton"
    OTHER_UMD_DLL="AuroraD3D11.dll"
    ;;
  *)
    echo "repoint-registrations: AGX_WDDM_D3D11_BACKEND must be native or triton (got '$backend')" >&2
    exit 2 ;;
esac

read -r -d '' PS <<'PSEOF' || true
$apply = "__APPLY__" -eq "apply"
# This recovery tool is for the legacy NTAS0024 registry layout only.
$ErrorActionPreference = "Stop"
if (Get-PnpDevice -PresentOnly | Where-Object {
    $_.InstanceId -like "ACPI\AURAAGX0\*" -or
    ($_.Service -eq "AppleAgxWddm" -and $_.InstanceId -ne "ACPI\NTAS0024\0")
}) {
  Write-Output "ERROR: use the signed INF for a unified AGX device"
  exit 1
}
$pkgdir = Get-ChildItem "C:\Windows\System32\DriverStore\FileRepository" -Directory -Filter "appleagxwddm.inf_*" -ErrorAction SilentlyContinue |
           Sort-Object LastWriteTime -Descending |
           Where-Object { Test-Path (Join-Path $_.FullName "AppleAgxWddm.sys") } |
           Select-Object -First 1
if (-not $pkgdir) { Write-Output "ERROR: no installed AppleAgxWddm.sys"; exit 1 }
$sys = Get-Item (Join-Path $pkgdir.FullName "AppleAgxWddm.sys")
$dir = $pkgdir.FullName
Write-Output ("package dir : " + $dir)
Write-Output ("d3d11 mode  : __BACKEND__ (__UMD_DLL__)")
$stale = 0

# Fail closed if the installed package does not match the requested backend.
$umd = Join-Path $dir "__UMD_DLL__"
$otherUmd = Join-Path $dir "__OTHER_UMD_DLL__"
if (-not (Test-Path -LiteralPath $umd -PathType Leaf)) {
  $hint = if ("__BACKEND__" -eq "native" -and (Test-Path -LiteralPath $otherUmd -PathType Leaf)) {
    " (found __OTHER_UMD_DLL__; set AGX_WDDM_D3D11_BACKEND=triton for Triton packages)"
  } else { "" }
  Write-Output ("ERROR: installed package lacks __UMD_DLL__ for backend __BACKEND__" + $hint)
  exit 1
}
if (Test-Path -LiteralPath $otherUmd -PathType Leaf) {
  Write-Output "ERROR: installed package mixes __UMD_DLL__ and __OTHER_UMD_DLL__"
  exit 1
}

foreach ($name in "dxvk_d3d11.dll","dxvk_dxgi.dll") {
  if ((Test-Path -LiteralPath (Join-Path $dir $name) -PathType Leaf) -ne ("__BACKEND__" -eq "triton")) {
    Write-Output "ERROR: $name disagrees with __BACKEND__"
    exit 1
  }
}

# 1. service ImagePath
$want = "\SystemRoot\System32\DriverStore\FileRepository\" + $pkgdir.Name + "\AppleAgxWddm.sys"
$cur  = (Get-ItemProperty -LiteralPath "HKLM:\SYSTEM\CurrentControlSet\Services\AppleAgxWddm" -ErrorAction SilentlyContinue).ImagePath
if ($cur -ne $want) {
  $stale++
  Write-Output ("ImagePath   : STALE -> " + $cur)
  if ($apply) {
    $k = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey("SYSTEM\CurrentControlSet\Services\AppleAgxWddm", $true)
    if ($k) { $k.SetValue("ImagePath", $want, [Microsoft.Win32.RegistryValueKind]::ExpandString); $k.Flush(); $k.Close(); Write-Output "ImagePath   : repointed" }
  }
} else { Write-Output "ImagePath   : ok" }

# 2. Vulkan ICD
$icd = Join-Path $dir "asahi_d3dkmt_icd.json"
if (Test-Path $icd) {
  $v = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey("SOFTWARE\Khronos\Vulkan\Drivers", $true)
  if ($v) {
    $names = @($v.GetValueNames())
    $bad = @($names | Where-Object {
      $_ -ne $icd -and [IO.Path]::GetFileName($_) -eq "asahi_d3dkmt_icd.json"
    })
    if ($bad.Count -gt 0 -or $names -notcontains $icd) {
      $stale++
      Write-Output ("VulkanICD   : STALE (" + $bad.Count + " wrong/dead entries)")
      if ($apply) {
        foreach ($n in $bad) { $v.DeleteValue($n, $false) }
        $v.SetValue($icd, 0, [Microsoft.Win32.RegistryValueKind]::DWord)
        $v.Flush(); Write-Output "VulkanICD   : repointed"
      }
    } else { Write-Output "VulkanICD   : ok" }
    $v.Close()
  }
}

# 3. UserModeDriverName and InstalledDisplayDrivers on the GPU devnode's class key
$d3d12 = Join-Path $dir "AuroraD3D12.dll"
$hasD3d12 = Test-Path -LiteralPath $d3d12 -PathType Leaf
$drv = (Get-ItemProperty -LiteralPath "HKLM:\SYSTEM\CurrentControlSet\Enum\ACPI\NTAS0024\0" -ErrorAction SilentlyContinue).Driver
if ($drv) {
  $ck  = "SYSTEM\CurrentControlSet\Control\Class\" + $drv
  $props = Get-ItemProperty -LiteralPath ("HKLM:\" + $ck) -ErrorAction SilentlyContinue
  $wantUmd = if ($hasD3d12) { [string[]]@($umd,$umd,$umd,$d3d12) } else { [string[]]@($umd,$umd,$umd) }
  $now = if ($null -ne $props -and $props.PSObject.Properties.Name -contains "UserModeDriverName" -and $null -ne $props.UserModeDriverName) {
    @($props.UserModeDriverName)
  } else { @() }
  $umdOk = ($now.Count -eq $wantUmd.Count)
  if ($umdOk) {
    for ($i = 0; $i -lt $wantUmd.Count; $i++) {
      if ([string]$now[$i] -ine $wantUmd[$i]) { $umdOk = $false; break }
    }
  }
  if (-not $umdOk) {
    $stale++
    Write-Output ("UMD name    : STALE -> " + ($now -join ", "))
    if ($apply) {
      $c = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($ck, $true)
      if ($c) { $c.SetValue("UserModeDriverName", $wantUmd, [Microsoft.Win32.RegistryValueKind]::MultiString); $c.Flush(); $c.Close(); Write-Output "UMD name    : repointed" }
    }
  } else { Write-Output "UMD name    : ok" }

  $wantInst = if ($hasD3d12) { [string[]]@("__UMD_STEM__","__UMD_STEM__","__UMD_STEM__","AuroraD3D12") } else { [string[]]@("__UMD_STEM__","__UMD_STEM__","__UMD_STEM__") }
  $nowInst = if ($null -ne $props -and $props.PSObject.Properties.Name -contains "InstalledDisplayDrivers" -and $null -ne $props.InstalledDisplayDrivers) {
    @($props.InstalledDisplayDrivers)
  } else { @() }
  $instOk = ($nowInst.Count -eq $wantInst.Count)
  if ($instOk) {
    for ($i = 0; $i -lt $wantInst.Count; $i++) {
      if ([string]$nowInst[$i] -ine $wantInst[$i]) { $instOk = $false; break }
    }
  }
  if (-not $instOk) {
    $stale++
    Write-Output ("InstDrivers : STALE -> " + ($nowInst -join ", "))
    if ($apply) {
      $cInst = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($ck, $true)
      if ($cInst) { $cInst.SetValue("InstalledDisplayDrivers", $wantInst, [Microsoft.Win32.RegistryValueKind]::MultiString); $cInst.Flush(); $cInst.Close(); Write-Output "InstDrivers : repointed" }
    }
  } else { Write-Output "InstDrivers : ok" }
}

# 4. VulkanDriverName on the devnode's class key -- the PnP-registry ICD path.
#    The Vulkan loader reads this SEPARATELY from HKLM\SOFTWARE\Khronos and adds
#    it FIRST; if it is stale the loader then DISCARDS the correct Khronos entry
#    as a duplicate, fails to open the dead file, and vkCreateInstance returns
#    VK_ERROR_INCOMPATIBLE_DRIVER with zero drivers (breaking Vulkan apps and
#    the explicit Triton/DXVK path).
if ($drv -and (Test-Path $icd)) {
  $ck2 = "SYSTEM\CurrentControlSet\Control\Class\" + $drv
  $cur2 = (Get-ItemProperty -LiteralPath ("HKLM:\" + $ck2) -ErrorAction SilentlyContinue).VulkanDriverName
  if ($cur2 -ne $icd) {
    $stale++
    Write-Output ("VulkanDrvNam: STALE -> " + $cur2)
    if ($apply) {
      $c2 = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($ck2, $true)
      if ($c2) { $c2.SetValue("VulkanDriverName", $icd, [Microsoft.Win32.RegistryValueKind]::String); $c2.Flush(); $c2.Close(); Write-Output "VulkanDrvNam: repointed" }
    }
  } else { Write-Output "VulkanDrvNam: ok" }
}

Write-Output ("stale count : " + $stale)
if (-not $apply -and $stale -gt 0) { exit 1 }
PSEOF

if [ "$MODE" = "--check" ]; then PS="${PS//__APPLY__/check}"; else PS="${PS//__APPLY__/apply}"; fi
PS="${PS//__BACKEND__/$backend}"
PS="${PS//__UMD_DLL__/$UMD_DLL}"
PS="${PS//__UMD_STEM__/$UMD_STEM}"
PS="${PS//__OTHER_UMD_DLL__/$OTHER_UMD_DLL}"
# `set -e` must not abort on a non-zero rc here: --check deliberately exits 1
# when registrations are stale, and the report we want to show is on stdout.
rc=0
out=$(AURORA_GUEST_TIMEOUT="${AURORA_GUEST_TIMEOUT:-300}" "$HERE/guest-ps.sh" "$PS") || rc=$?
printf '%s\n' "$out"
# A repoint that prints nothing has NOT repointed anything -- it timed out or the
# ssh call died. Treat that as failure rather than letting the caller believe the
# registrations are correct and burn a boot on CM_PROB_DRIVER_FAILED_LOAD.
if [ -z "$out" ]; then
  echo "repoint-registrations: NO OUTPUT from the guest (timeout or ssh failure)" >&2
  exit 4
fi
if printf '%s' "$out" | grep -q "^ERROR:"; then exit 5; fi
exit $rc
