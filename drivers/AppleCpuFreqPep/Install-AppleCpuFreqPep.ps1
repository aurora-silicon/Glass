# SPDX-License-Identifier: MIT
<#
.SYNOPSIS
    Idempotent installer and legacy-service migrator for the unified
    AppleCpuFreqPep boot-start Windows Power Engine Plug-in (PEP).

.DESCRIPTION
    Installs or updates AppleCpuFreqPep.sys to %SystemRoot%\System32\drivers\
    and configures the unified boot-start service "AppleCpuFreqPep"
    (StartType = 0, ErrorControl = 1, LoadOrderGroup = Base).

    When a signed AppleCpuFreqPep.inf + AppleCpuFreqPep.cat pair is present,
    installs via pnputil (respecting PnpLockdown = 1 and treating exit codes 0,
    3010, and idempotent 259 cleanly without attempting to overwrite the
    PnP-locked binary in System32\drivers).

    When migrating from legacy per-board PEP service keys (e.g.
    AppleCpuFreqJ813Pep, AppleCpuFreqJ516cPep), prefers active keys (Start != 4)
    ahead of disabled keys, preserves operator-configured DWORD overrides
    (StandbyWakeDisable, FastDieEnable, VerboseTrace, MemFloorMode,
    MemFloorRest) into AppleCpuFreqPep without clobbering existing values, and
    disables legacy keys (Start = 4) ONLY after the unified service and binary
    are verified in place.

    AppleCpuFreqPep.sys reads its RegistryPath dynamically in DriverEntry and
    remains compatible with both unified AppleCpuFreqPep and legacy service keys.
#>
[CmdletBinding(SupportsShouldProcess = $true)]
param(
    [string]$PackageDir = $PSScriptRoot,
    [switch]$SkipPnpUtil
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$UnifiedServiceName = 'AppleCpuFreqPep'
$UnifiedDisplayName = 'Apple Silicon CPU Frequency and Power Management PEP'
$LegacyServiceRegex = '^(?i)AppleCpuFreq.+Pep$'
$PreservedDwordValues = @(
    'StandbyWakeDisable',
    'FastDieEnable',
    'VerboseTrace',
    'MemFloorMode',
    'MemFloorRest'
)

$resolvedPkg = (Resolve-Path -LiteralPath $PackageDir).Path
$srcSys = Join-Path $resolvedPkg 'AppleCpuFreqPep.sys'
$srcInf = Join-Path $resolvedPkg 'AppleCpuFreqPep.inf'
$srcCat = Join-Path $resolvedPkg 'AppleCpuFreqPep.cat'

if (-not (Test-Path -LiteralPath $srcSys -PathType Leaf)) {
    throw "Missing required driver binary: $srcSys"
}

$driversDir = Join-Path $env:SystemRoot 'System32\drivers'
$dstSys = Join-Path $driversDir 'AppleCpuFreqPep.sys'
$svcRoot = 'HKLM:\SYSTEM\CurrentControlSet\Services'
$unifiedKey = Join-Path $svcRoot $UnifiedServiceName

# 1. Stage via pnputil when signed INF + catalog are present (unless skipped).
$pnpInstalled = $false
if (-not $SkipPnpUtil -and (Test-Path -LiteralPath $srcInf -PathType Leaf) -and (Test-Path -LiteralPath $srcCat -PathType Leaf)) {
    if ($PSCmdlet.ShouldProcess($srcInf, 'pnputil /add-driver /install')) {
        $pnpOut = & pnputil.exe /add-driver $srcInf /install 2>&1
        $pnpRc = $LASTEXITCODE
        if ($pnpRc -eq 0 -or $pnpRc -eq 3010) {
            $pnpInstalled = $true
        } elseif ($pnpRc -eq 259) {
            # ERROR_NO_MORE_ITEMS: identical or newer INF already installed.
            if ((Test-Path -LiteralPath $dstSys -PathType Leaf) -and (Test-Path -LiteralPath $unifiedKey)) {
                $pnpInstalled = $true
            }
        } else {
            throw "pnputil failed (exit $pnpRc): $($pnpOut -join [Environment]::NewLine)"
        }
    }
}

# 2. Ensure %SystemRoot%\System32\drivers\AppleCpuFreqPep.sys matches PackageDir.
#    Skip direct Copy-Item when pnputil installed/staged the package because
#    PnpLockdown = 1 removes Write ACLs on %12%\AppleCpuFreqPep.sys.
if (-not $pnpInstalled) {
    $needCopy = $true
    if (Test-Path -LiteralPath $dstSys -PathType Leaf) {
        $srcHash = (Get-FileHash -LiteralPath $srcSys -Algorithm SHA256).Hash
        $dstHash = (Get-FileHash -LiteralPath $dstSys -Algorithm SHA256).Hash
        if ($srcHash -eq $dstHash) {
            $needCopy = $false
        }
    }
    if ($needCopy -and $PSCmdlet.ShouldProcess($dstSys, "Copy $srcSys")) {
        Copy-Item -LiteralPath $srcSys -Destination $dstSys -Force
    }
}

# 3. Create or update the unified boot-start AppleCpuFreqPep service key.
#    When pnputil already created the key, preserve SetupAPI's canonical ImagePath.
$unifiedExisted = Test-Path -LiteralPath $unifiedKey
if ($PSCmdlet.ShouldProcess($unifiedKey, 'Configure unified boot-start AppleCpuFreqPep service')) {
    if (-not $unifiedExisted) {
        New-Item -Path $unifiedKey -Force | Out-Null
    }
    if (-not ($pnpInstalled -and $unifiedExisted)) {
        New-ItemProperty -Path $unifiedKey -Name 'DisplayName' -Value $UnifiedDisplayName -PropertyType String -Force | Out-Null
        New-ItemProperty -Path $unifiedKey -Name 'ImagePath' -Value '\SystemRoot\System32\drivers\AppleCpuFreqPep.sys' -PropertyType ExpandString -Force | Out-Null
    }
    New-ItemProperty -Path $unifiedKey -Name 'Group' -Value 'Base' -PropertyType String -Force | Out-Null
    New-ItemProperty -Path $unifiedKey -Name 'Type' -Value 1 -PropertyType DWord -Force | Out-Null
    New-ItemProperty -Path $unifiedKey -Name 'Start' -Value 0 -PropertyType DWord -Force | Out-Null
    New-ItemProperty -Path $unifiedKey -Name 'ErrorControl' -Value 1 -PropertyType DWord -Force | Out-Null
}

# 4. Discover legacy per-board AppleCpuFreq*Pep service keys and migrate overrides.
#    Sort active legacy keys (Start != 4) ahead of disabled keys (Start == 4) so
#    stale values from disabled historical keys never shadow active overrides.
$legacyKeys = @()
if (Test-Path -LiteralPath $svcRoot) {
    $legacyKeys = @(
        Get-ChildItem -LiteralPath $svcRoot -ErrorAction SilentlyContinue |
            Where-Object {
                $_.PSChildName -match $LegacyServiceRegex -and
                $_.PSChildName -notlike $UnifiedServiceName
            } |
            Sort-Object @{
                Expression = {
                    $p = Get-ItemProperty -LiteralPath $_.PSPath -ErrorAction SilentlyContinue
                    if ($null -ne $p -and ($p.PSObject.Properties.Name -contains 'Start') -and [int]$p.Start -eq 4) {
                        1
                    } else {
                        0
                    }
                }
            }, PSChildName
    )
}

foreach ($lk in $legacyKeys) {
    $legacyPath = $lk.PSPath
    $props = Get-ItemProperty -LiteralPath $legacyPath -ErrorAction SilentlyContinue
    if ($null -eq $props) {
        continue
    }
    foreach ($valName in $PreservedDwordValues) {
        if ($props.PSObject.Properties.Name -contains $valName) {
            $existingUnified = Get-ItemProperty -LiteralPath $unifiedKey -Name $valName -ErrorAction SilentlyContinue
            if ($null -eq $existingUnified) {
                $val = [int]$props.$valName
                if ($PSCmdlet.ShouldProcess($unifiedKey, "Migrate $valName=$val from $($lk.PSChildName)")) {
                    New-ItemProperty -Path $unifiedKey -Name $valName -Value $val -PropertyType DWord -Force | Out-Null
                }
            }
        }
    }
}

# 5. Only after the unified binary and Start=0 service are verified, disable legacy keys.
if (-not $WhatIfPreference) {
    if (-not (Test-Path -LiteralPath $dstSys -PathType Leaf)) {
        throw "Refusing to disable legacy PEP services: $dstSys is missing"
    }
    $verifyProps = Get-ItemProperty -LiteralPath $unifiedKey -ErrorAction Stop
    if ([int]$verifyProps.Start -ne 0) {
        throw "Refusing to disable legacy PEP services: $UnifiedServiceName Start=$($verifyProps.Start) (expected 0)"
    }
}

$disabledLegacy = New-Object System.Collections.Generic.List[string]
foreach ($lk in $legacyKeys) {
    $props = Get-ItemProperty -LiteralPath $lk.PSPath -ErrorAction SilentlyContinue
    if ($null -ne $props -and ($props.PSObject.Properties.Name -contains 'Start') -and [int]$props.Start -ne 4) {
        if ($PSCmdlet.ShouldProcess($lk.PSChildName, 'Disable legacy per-board PEP service (Start=4)')) {
            Set-ItemProperty -Path $lk.PSPath -Name 'Start' -Value 4 -Type DWord
            [void]$disabledLegacy.Add($lk.PSChildName)
        }
    }
}

Write-Output "AppleCpuFreqPep unified boot-start service configured (disabled legacy: $(if ($disabledLegacy.Count -gt 0) { $disabledLegacy -join ', ' } else { 'none' })). Reboot to activate."
